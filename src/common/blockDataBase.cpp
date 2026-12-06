// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "blockDataBase.h"
#include "BC/script.h"
#include "dbengine/keyHash.h"
#include "dbengine/kvlayer.h"
#include "db/storage.h"
#include "common/file.h"
#include "common/fopen.h"
#include "common/parallelRunner.h"
#include "common/smallStream.h"
#include "common/utils.h"
#include <asyncio/asyncio.h>
#include <p2putils/coreTypes.h>
#include <p2putils/xmstream.h>
#include "loguru.hpp"
#include "thirdparty/ankerl/unordered_dense.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <limits>
#include <type_traits>
#include <deque>
#include <thread>

struct BlockPosition {
  uint32_t Offset;
  uint32_t Size;
};

// Record header of a block file, little-endian
struct CBlockFileRecord {
  uint32_t Magic;
  uint32_t Size;
};

// Maturity of the spent coin: a coinbase, and an MWEB peg-out, spent too early. meta is its coin
// word
static bool coinMature(uint32_t meta, uint32_t spendHeight, const BC::Common::ChainParams &chainParams)
{
  const uint32_t height = BC::DB::utxoMetaHeight(meta);
  const uint32_t depth = spendHeight - height;
  const uint8_t flags = BC::DB::utxoMetaFlags(meta);
  if ((flags & BC::DB::EUtxoCoinbase) && depth < BC::Common::coinbaseMaturity(chainParams, height))
    return false;
  if ((flags & BC::DB::EUtxoPegout) && depth < BC::DB::UtxoPegoutMaturity)
    return false;
  return true;
}

// Linked outputs keep what the coin was created with: the restored mark is a fact about the
// database at lookup time, and the same block must link to the same bytes on every node
static inline uint32_t linkedMeta(uint32_t meta)
{
  return meta & ~static_cast<uint32_t>(BC::DB::EUtxoRestored);
}

// Every input from the database, else from an output of this very block, against the state the
// block connects to. What a preparation left in the slots is not trusted: the cache's answer or a
// link into a segment that never connected says nothing about this state
static bool resolveBlockInputs(BC::Proto::CBlockLinkedOutputs &linkedOutputs, BC::Proto::CBlockValidationData &validationData, BC::Proto::CBlock &block, uint32_t height, const BC::DB::UTXODb &db)
{
  ankerl::unordered_dense::set<CUnspentOutputKey> removed;

  assert(validationData.TxIds.size() == block.Vtx.size());
  // A block linked alone: the pipeline may have left the topology unfilled, or filled it for a
  // segment that never connected
  BTC::fillLocalSpendTopology(block, validationData);
  // Built already when a run answered some of the inputs
  if (linkedOutputs.Tx.empty())
    linkedOutputs.build(block, sizeof(BC::Script::CUnspentOutputInfo));

  // The block-wide ordinal of every transaction's first output, where its parsed records are;
  // built at the first spend of an output of this block
  std::vector<size_t> outBase;

  bool resolved = true;
  size_t inOrdinal = 0;
  for (size_t txIdx = 1; txIdx < block.Vtx.size(); txIdx++) {
    BC::Proto::CTransaction &tx = block.Vtx[txIdx];
    auto &txLinked = linkedOutputs.Tx[txIdx];

    for (size_t txinIdx = 0; txinIdx < tx.TxIn.size(); txinIdx++, inOrdinal++) {
      const auto &txin = tx.TxIn[txinIdx];
      auto &txinLinked = txLinked.TxIn[txinIdx];
      uint32_t &meta = linkedOutputs.Meta[inOrdinal];

      txinLinked.resize(0);
      if (db.query(txin.PreviousOutputHash, txin.PreviousOutputIndex, txinLinked, meta)) {
        // Unspent output found
        meta = linkedMeta(meta);
      } else {
        // Try find in local block (topology precomputed in validation data)
        uint32_t localTxIdx = validationData.InputLocalTx[inOrdinal];
        if (localTxIdx != BC::Proto::CBlockValidationData::NoLocalTx) {
          BC::Proto::CTransaction &localReferencedTx = block.Vtx[localTxIdx];
          if (txin.PreviousOutputIndex >= localReferencedTx.TxOut.size()) {
            validationData.InputsResolved = false;
            return false;
          }
          CUnspentOutputKey key;
          key.Tx = txin.PreviousOutputHash;
          key.Index = txin.PreviousOutputIndex;
          if (!removed.insert(key).second) {
            validationData.InputsResolved = false;
            return false;
          }

          if (outBase.empty()) {
            outBase.resize(block.Vtx.size());
            size_t ordinal = 0;
            for (size_t i = 0; i < block.Vtx.size(); i++) {
              outBase[i] = ordinal;
              ordinal += block.Vtx[i].TxOut.size();
            }
          }

          // An empty record is an output that is no utxo: not there to spend
          size_t infoSize;
          const void *info = validationData.outputData(outBase[localTxIdx] + txin.PreviousOutputIndex, infoSize);
          if (!infoSize) {
            validationData.InputsResolved = false;
            return false;
          }
          txinLinked.resize(infoSize);
          memcpy(txinLinked.begin(), info, infoSize);
          meta = BC::DB::utxoMeta(height, BC::DB::utxoCreationFlags(localReferencedTx, localTxIdx, txin.PreviousOutputIndex));
        } else {
          resolved = false;
        }
      }
    }
  }
  assert(inOrdinal == validationData.InputLocalTx.size());

  validationData.InputsResolved = resolved;
  return resolved;
}

// The one point where the database holds the state the segment was built on. Everything the
// preparation could not answer is looked up here in one wave; an input that finds nothing makes
// its block invalid. The wave is the critical path, so it takes the pool before preparation
static void resolveSegmentResidual(CSegment &segment, const BC::DB::UTXODb &db, const BC::Common::ChainParams &chainParams, CParallelRunner &runner)
{
  // How many inputs ahead of a query the cache's tag words of its key are asked for; the slot
  // at half of it
  constexpr size_t ResidualAhead = 16;
  const CSegment::CInput *inputs = segment.Inputs.data();
  const size_t inputsCount = segment.Inputs.size();
  // A coin that is not there is the rare case: only then are the inputs walked again for the
  // blocks it fails. The walk is a memory miss per input, and this thread is the critical path
  std::atomic<bool> missing = false;

  runner.run(inputsCount, [inputs, inputsCount, &segment, &db, &chainParams, &missing](size_t begin, size_t end) {
    bool chunkMissing = false;
    for (size_t i = begin; i < end; i++) {
      if (i + ResidualAhead < inputsCount)
        db.prefetchTags(inputs[i + ResidualAhead].Tx, inputs[i + ResidualAhead].Index);
      if (i + ResidualAhead / 2 < inputsCount)
        db.prefetchSlot(inputs[i + ResidualAhead / 2].Tx, inputs[i + ResidualAhead / 2].Index);

      const CSegment::CInput &input = inputs[i];
      const CSegment::CObject &entry = segment.Blocks[input.Object];
      BC::Common::CIndexCacheObject *object = entry.Object.get();
      auto &slot = object->linkedOutputs().Tx[input.TxIdx].TxIn[input.InIdx];
      uint32_t &meta = object->linkedOutputs().Meta[input.Ordinal];
      BC::Proto::BlockHashTy txid;
      memcpy(txid.begin(), input.Tx, sizeof(input.Tx));
      // Emptied first: an empty slot is the only thing that means "the coin is not there", and a
      // block prepared twice still carries what an earlier wave found
      slot.resize(0);
      if (!db.query(txid, input.Index, slot, meta)) {
        chunkMissing = true;
        continue;
      }
      meta = linkedMeta(meta);
      // An immature coin is not there for this block either
      if (!coinMature(meta, entry.Index->Height, chainParams)) {
        LOG_F(ERROR,
              "Block %s (%u) spends immature coin %s:%u",
              entry.Index->Header.GetHash().getHexLE().c_str(),
              entry.Index->Height,
              txid.getHexLE().c_str(),
              input.Index);
        slot.resize(0);
        chunkMissing = true;
      }
    }
    if (chunkMissing)
      missing.store(true, std::memory_order_relaxed);
  }, /*priority=*/true);

  if (missing.load(std::memory_order_relaxed)) {
    for (const CSegment::CInput &input: segment.Inputs) {
      if (segment.Blocks[input.Object].Object.get()->linkedOutputs().Tx[input.TxIdx].TxIn[input.InIdx].empty())
        segment.Blocks[input.Object].Completable = false;
    }
  }

  for (CSegment::CObject &entry: segment.Blocks) {
    entry.Object.get()->validationData().InputsResolved = entry.Completable;
    entry.Object.get()->validationData().InputsInvalid = !entry.Completable;
  }
}

namespace {

CScriptCheckStats ScriptCheckStats;

// A block's share of a script wave: its transactions take [First, First + Vtx.size())
struct CScriptTarget {
  const BC::Common::BlockIndex *Index;
  const BC::Proto::CBlock *Block;
  const BC::Proto::CBlockLinkedOutputs *LinkedOutputs;
  const BC::Proto::CBlockValidationData *ValidationData;
  bool Signatures;
  // Transactions not to check (scriptTxSkipped), nullptr for none
  const uint64_t *Skip = nullptr;
  size_t First = 0;
};

// A block already in our files went through this node before, or through the node the files come
// from: its signatures are taken on trust unless every block is checked in full
CScriptTarget scriptTarget(EScriptCheck scriptCheck,
                           const BC::Common::BlockIndex *index,
                           const BC::Proto::CBlock &block,
                           const BC::Proto::CBlockLinkedOutputs &linkedOutputs,
                           const BC::Proto::CBlockValidationData &validationData)
{
  return {index, &block, &linkedOutputs, &validationData, scriptCheck == EScriptCheck::All || !index->blockStored(), nullptr};
}

}

const CScriptCheckStats &scriptCheckStats()
{
  return ScriptCheckStats;
}

// The scripts of blocks whose every input is linked and proved to exist: one wave over their
// transactions, a block handed to its coin in parts. A verdict needs the linked outputs alone,
// nothing of the chain state. False with *failedAt the first block that has an invalid input; no
// runner - on the calling thread. connect: the wave is on the critical path, it takes the pool first
static bool checkScripts(std::vector<CScriptTarget> &targets,
                         const BC::Common::ChainParams &chainParams,
                         CParallelRunner *runner,
                         bool connect,
                         size_t *failedAt)
{
  size_t count = 0;
  for (CScriptTarget &target: targets) {
    target.First = count;
    count += target.Block->Vtx.size();
  }

  std::atomic<size_t> firstFailed = targets.size();
  auto wave = [&targets, &chainParams, &firstFailed, connect](size_t begin, size_t end) {
    CScriptCheckResult result;
    size_t pos = std::upper_bound(targets.begin(), targets.end(), begin,
                                  [](size_t value, const CScriptTarget &target) { return value < target.First; }) - targets.begin() - 1;
    // Nothing above an invalid block connects
    for (; pos < targets.size() && targets[pos].First < end && pos <= firstFailed.load(std::memory_order_relaxed); pos++) {
      const CScriptTarget &target = targets[pos];
      const size_t firstTx = std::max(begin, target.First) - target.First;
      const size_t lastTx = std::min(end, target.First + target.Block->Vtx.size()) - target.First;
      if (BC::Common::checkBlockScripts(*target.Index, *target.Block, *target.LinkedOutputs, chainParams, firstTx, lastTx, target.Signatures, target.Skip, result))
        continue;

      size_t expected = firstFailed.load(std::memory_order_relaxed);
      while (pos < expected && !firstFailed.compare_exchange_weak(expected, pos, std::memory_order_relaxed))
        continue;
      LOG_F(ERROR,
            "Block %s (%u): transaction %s input %u fails its script: %s",
            target.Index->Header.GetHash().getHexLE().c_str(),
            target.Index->Height,
            target.ValidationData->TxIds[result.Tx].getHexLE().c_str(),
            result.Input,
            result.Error.c_str());
      break;
    }

    ScriptCheckStats.Inputs.fetch_add(result.Inputs, std::memory_order_relaxed);
    ScriptCheckStats.Signatures.fetch_add(result.Signatures, std::memory_order_relaxed);
    ScriptCheckStats.Unchecked.fetch_add(result.Unchecked, std::memory_order_relaxed);
    if (connect)
      ScriptCheckStats.AtConnect.fetch_add(result.Inputs, std::memory_order_relaxed);
  };

  if (runner)
    runner->run(count, wave, connect);
  else
    wave(0, count);

  if (firstFailed.load(std::memory_order_relaxed) == targets.size())
    return true;
  *failedAt = firstFailed.load(std::memory_order_relaxed);
  return false;
}

BC::Common::BlockIndex *rebaseChain(BC::Common::BlockIndex *newBest,
                                    BC::Common::BlockIndex *previousBest,
                                    std::vector<BC::Common::BlockIndex*> &forDisconnect)
{
  // New best block found
  if (newBest->Prev == previousBest) {
    return newBest;
  } else {
    // Rebuild chain from least common ancestor. The return is the first block
    // to CONNECT - the child of the ancestor on the new chain, never the
    // ancestor itself: previousBest is already applied, and replaying it
    // double-counts every delta-folded database
    BC::Common::BlockIndex *lb;
    BC::Common::BlockIndex *sb;
    if (newBest->Height >= previousBest->Height) {
      lb = newBest;
      sb = previousBest;
      BC::Common::BlockIndex *lbChild = nullptr;
      uint32_t sbHeight = sb->Height;
      while (lb->Height > sbHeight) {
        lbChild = lb;
        lb = lb->Prev;
      }
      while (sb != lb) {
        forDisconnect.push_back(sb);
        sb = sb->Prev;
        lbChild = lb;
        lb = lb->Prev;
      }

      return lbChild;
    } else {
      lb = previousBest;
      sb = newBest;
      BC::Common::BlockIndex *sbChild = nullptr;
      uint32_t sbHeight = sb->Height;
      while (lb->Height > sbHeight) {
        forDisconnect.push_back(lb);
        lb = lb->Prev;
      }
      while (sb != lb) {
        forDisconnect.push_back(lb);
        sbChild = sb;
        sb = sb->Prev;
        lb = lb->Prev;
      }

      // Null when newBest is an ancestor of previousBest: disconnect only
      return sbChild;
    }
  }
}

// Index bookkeeping of a connected block: the chain, the height index and the flags. The
// databases hear about it separately - one call per batch, not per block
static void markConnected(BC::Common::BlockIndex *index, BlockInMemoryIndex &blockIndex)
{
  index->Prev->Next = index;
  index->Flags.fetch_or(BFOnChain, std::memory_order_relaxed);
  blockIndex.setIndexByHeight(index->Height, index);
}

// Everything a connect changes; checks belong to the caller, so a segment can make them for all
// of its blocks before the first one lands
static void applyConnect(BC::Common::BlockIndex *index,
                         BC::Proto::CBlock &block,
                         BC::Proto::CBlockLinkedOutputs &linkedOutputs,
                         BC::Proto::CBlockValidationData &validationData,
                         BlockInMemoryIndex &blockIndex,
                         BC::DB::Storage &storage,
                         bool silent)
{
  if (!silent)
    LOG_F(INFO, "Connect block %s (%u)", index->Header.GetHash().getHexLE().c_str(), index->Height);
  markConnected(index, blockIndex);
  BC::DB::CBlockRef ref{index, &block, &linkedOutputs, &validationData};
  storage.connect(BC::DB::CBlockBatch(&ref, 1), blockIndex);
  blockIndex.setBest(index);
}

static bool ConnectBlock(BC::Common::BlockIndex *index,
                         BC::Proto::CBlock &block,
                         BC::Proto::CBlockLinkedOutputs &linkedOutputs,
                         BC::Proto::CBlockValidationData &validationData,
                         BC::Common::ChainParams &chainParams,
                         BlockInMemoryIndex &blockIndex,
                         BC::DB::Storage &storage,
                         EScriptCheck scriptCheck,
                         bool silent = true)
{
  // Inputs are resolved before the block gets here whenever the state to resolve them against
  // exists that early: by the run, or by the single block path. What was left - a block outside
  // any run, a run that could not open where it was built - is looked up now, against the state
  // the block connects to. An input still empty means the coin does not exist or is taken
  if (!validationData.InputsResolved &&
      (validationData.InputsInvalid ||
       !resolveBlockInputs(linkedOutputs, validationData, block, index->Height, storage.utxodb()))) {
    LOG_F(ERROR,
          "Block %s validation failed (non-existent utxo)",
          block.Header.GetHash().getHexLE().c_str());
    return false;
  }

  for (uint32_t meta: linkedOutputs.Meta) {
    if (!coinMature(meta, index->Height, chainParams)) {
      LOG_F(ERROR,
            "Block %s (%u) spends an immature coin",
            index->Header.GetHash().getHexLE().c_str(),
            index->Height);
      return false;
    }
  }

  std::string error;
  if (!BC::Common::checkBlockContextual(*index, block, validationData, linkedOutputs, chainParams, error)) {
    LOG_F(ERROR,
          "Block %s (%u) contextual check failed, error: %s",
          index->Header.GetHash().getHexLE().c_str(),
          index->Height,
          error.c_str());
    return false;
  }

  if (scriptCheck != EScriptCheck::Off) {
    std::vector<CScriptTarget> targets{scriptTarget(scriptCheck, index, block, linkedOutputs, validationData)};
    size_t failedAt;
    if (!checkScripts(targets, chainParams, nullptr, true, &failedAt))
      return false;
  }

  applyConnect(index, block, linkedOutputs, validationData, blockIndex, storage, silent);
  return true;
}

static void DisconnectBlock(BlockInMemoryIndex &blockIndex,
                            BC::Proto::CBlock &block,
                            BC::Proto::CBlockLinkedOutputs &linkedOutputs,
                            BC::Proto::CBlockValidationData &validationData,
                            BC::DB::Storage &storage,
                            BC::Common::BlockIndex *index,
    bool silent = true)
{
  if (!silent)
    LOG_F(INFO, "Disconnect block %s (%u)", index->Header.GetHash().getHexLE().c_str(), index->Height);
  index->Prev->Next = nullptr;
  index->Flags.fetch_and(~BFOnChain, std::memory_order_relaxed);
  blockIndex.setIndexByHeight(index->Height, nullptr);
  storage.disconnect(index, block, linkedOutputs, validationData, blockIndex);
  // The segment this block came in is broken from here: the disconnect put the hidden outputs
  // back, and every later connect of it must be plain. Only utxodb reads the marks, and it took
  // its half of the disconnect above, on this thread
  validationData.dropPairs();
}

intrusive_ptr<BC::Common::CIndexCacheObject> objectFromStoredBytes(BC::Common::BlockIndex *index,
                                                                   BC::Common::ChainParams &chainParams,
                                                                   const void *blockData,
                                                                   size_t blockSize,
                                                                   const void *linkedOutputsData,
                                                                   size_t linkedOutputsSize,
                                                                   CAllocationInfo *info)
{
  size_t unpackedSize = 0;
  xmstream blockStream(const_cast<void*>(blockData), blockSize);
  BC::Proto::CBlock *block = BC::unpack2<BC::Proto::CBlock>(blockStream, &unpackedSize);
  if (!block || blockStream.remaining() != 0) {
    operator delete(block);
    return nullptr;
  }

  // The serialized bytes are not kept: the block is on disk, and the caller owns the copy
  intrusive_ptr<BC::Common::CIndexCacheObject> object(
    new BC::Common::CIndexCacheObject(info, nullptr, blockSize, 0, block, unpackedSize));

  {
    xmstream stream(const_cast<void*>(linkedOutputsData), linkedOutputsSize);
    size_t size = 0;
    BC::Proto::CBlockLinkedOutputs *unpacked = BTC::unpack2<BC::Proto::CBlockLinkedOutputs>(stream, &size);
    if (!unpacked)
      return nullptr;
    object.get()->linkedOutputs().adopt(unpacked, size);
  }

  // Same invariant as a fresh block: validation data is filled before any connect/disconnect.
  // No contextual check runs here - the block passed one on its way into the block database -
  // so the exemptions come straight from the pinned list
  BC::Common::initializeValidationContext(*block, object.get()->validationData());
  BC::Common::fillChainContext(*index, chainParams, object.get()->validationData());
  object.get()->validationData().InputsResolved = true;
  object.get()->reaccount();

  return object;
}

intrusive_ptr<BC::Common::CIndexCacheObject> objectByIndex(BC::Common::BlockIndex *index,
                                                           BC::Common::ChainParams &chainParams,
                                                           BlockDatabase &blockDb)
{
  if (!index->ready())
    return nullptr;

  {
    intrusive_ptr<BC::Common::CIndexCacheObject> object(index->Serialized);
    if (object.get())
      return object;
  }

  // Load block data
  std::unique_ptr<uint8_t[]> serialized(new uint8_t[index->SerializedBlockSize]);
  std::unique_ptr<uint8_t[]> linkedOutputsData(new uint8_t[index->LinkedOutputsSerializedSize]);

  assert(index->blockStored());
  if (!blockDb.blockReader().read(index->FileNo,
                                  index->FileOffset + 8,
                                  serialized.get(),
                                  index->SerializedBlockSize))
    return nullptr;

  assert(index->indexStored());
  if (!blockDb.linkedOutputsReader().read(index->LinkedOutputsFileNo,
                                          index->LinkedOutputsFileOffset + 4,
                                          linkedOutputsData.get(),
                                          index->LinkedOutputsSerializedSize))
    return nullptr;

  return objectFromStoredBytes(index,
                               chainParams,
                               serialized.get(),
                               index->SerializedBlockSize,
                               linkedOutputsData.get(),
                               index->LinkedOutputsSerializedSize,
                               nullptr);
}

static intrusive_ptr<BC::Common::CIndexCacheObject> objectByIndexChecked(BC::Common::BlockIndex *index,
                                                                        BC::Common::ChainParams &chainParams,
                                                                        BlockDatabase &blockDb)
{
  auto object = objectByIndex(index, chainParams, blockDb);
  if (!object.get()) {
    LOG_F(ERROR, "Block index corrupted, failed to load block [%u]%s", index->Height, index->Header.GetHash().getHexLE().c_str());
    abort();
  }

  return object;
}

static bool switchTo(BC::Common::BlockIndex *newBest,
                     BC::Common::ChainParams &chainParams,
                     BlockInMemoryIndex &blockIndex,
                     BC::DB::Storage &storage,
                     EScriptCheck scriptCheck)
{
  BC::Common::BlockIndex *currentBest = blockIndex.best();

  // Rebuild chain from least common ancestor
  std::vector<BC::Common::BlockIndex*> newPath;
  BC::Common::BlockIndex *lb;
  BC::Common::BlockIndex *sb;
  if (newBest->Height >= currentBest->Height) {
    lb = newBest;
    sb = currentBest;
    uint32_t sbHeight = sb->Height;
    while (lb->Height > sbHeight) {
      newPath.push_back(lb);
      lb = lb->Prev;
    }
    while (sb != lb) {
      newPath.push_back(lb);
      auto object = objectByIndexChecked(sb, chainParams, storage.blockDb());
      DisconnectBlock(blockIndex, *object.get()->block(), object.get()->linkedOutputs(), object.get()->validationData(), storage, sb, false);
      sb = sb->Prev;
      lb = lb->Prev;
    }

  } else {
    lb = currentBest;
    sb = newBest;
    uint32_t sbHeight = sb->Height;
    while (lb->Height > sbHeight) {
      BC::Proto::CBlock diskBlock;
      auto object = objectByIndexChecked(lb, chainParams, storage.blockDb());
      DisconnectBlock(blockIndex, *object.get()->block(), object.get()->linkedOutputs(), object.get()->validationData(), storage, lb, false);
      lb = lb->Prev;
    }
    while (sb != lb) {
      BC::Proto::CBlock diskBlock;
      newPath.push_back(sb);
      auto object = objectByIndexChecked(lb, chainParams, storage.blockDb());
      DisconnectBlock(blockIndex, *object.get()->block(), object.get()->linkedOutputs(), object.get()->validationData(), storage, lb, false);
      sb = sb->Prev;
      lb = lb->Prev;
    }
  }

  // Connect blocks from new path
  for (auto I = newPath.rbegin(), IE = newPath.rend(); I != IE; ++I) {
    auto object = objectByIndexChecked(*I, chainParams, storage.blockDb());
    if (!ConnectBlock(*I, *object.get()->block(), object.get()->linkedOutputs(), object.get()->validationData(), chainParams, blockIndex, storage, scriptCheck, false)) {
      (*I)->Flags.fetch_or(BFInvalid, std::memory_order_relaxed);
      return false;
    }
  }

  return true;
}

// Linking of a whole segment. Every input and output is laid out by the shard of its txid, in
// chain order; one key never leaves its shard, so a shard replays the serial walk with a table of
// its own, and the shards run on the pool. Double spends, BIP30 repeats and the exact place to cut
// come out of that order. Nothing is looked up in the database here - that state does not exist
// yet. A pair inside the segment is marked on both sides and skipped by the databases, which holds
// only because the segment connects as one operation
namespace {
constexpr unsigned LinkShardBits = 10;
constexpr size_t LinkShards = size_t(1) << LinkShardBits;
// A layout chunk: its keys and the region they are scattered into, some 90 bytes an item, stay in
// the second level cache of the thread laying it out - four times bigger, the items were misses to
// memory. Still enough items to pay for the chunk's row of shard counters
constexpr size_t LinkChunkItems = 4096;

// Top bits of the stored key, the order a layer of the segment would be flushed in; a txid is
// uniform, and the outputs of one transaction share a shard
inline size_t linkShardIdx(const BC::Proto::TxHashTy &txid)
{
  const uint8_t *bytes = txid.begin();
  return ((static_cast<size_t>(bytes[0]) << 8) | bytes[1]) >> (16 - LinkShardBits);
}

// A slot with hash 0 is the free slot of a shard table
inline uint64_t outpointHash(const BC::Proto::TxHashTy &txid, uint32_t index)
{
  const uint64_t hash = dbengine::hashOutpoint(txid.begin(), index).H1;
  return hash ? hash : 1;
}

void markOrdinal(xvector<uint64_t> &bits, size_t ordinal, size_t count)
{
  if (bits.empty()) {
    bits.resize((count + 63) / 64);
    memset(bits.begin(), 0, bits.size() * sizeof(uint64_t));
  }

  bits[ordinal >> 6] |= 1ull << (ordinal & 63);
}

constexpr uint32_t LinkInputFlag = 0x80000000u;
// InputCreator: the segment-wide index of the output an input spends, or one of these
constexpr uint32_t LinkResidual = 0xFFFFFFFFu;
constexpr uint32_t LinkInvalid = 0xFFFFFFFEu;
// OutputSpender: the segment-wide index of the input spending the output, and a flag for an
// output that repeats a txid whose earlier copy was still there to spend
constexpr uint32_t LinkNoSpender = 0x7FFFFFFFu;
// How many inputs ahead of a spend its output's record is asked for
constexpr size_t LinkAhead = 16;
constexpr uint32_t LinkTwinInvalid = 0x80000000u;

// CScratchVector (blockPipeline.h) holds the scratch arrays: plain records only - BaseBlob copies
// by memcpy but declares it

// An input or an output of a block, taken while the block is still in the cache from its checks;
// the chunk lays these out instead of walking the decoded transactions again
struct CLinkKey {
  // A copy: by the time the chunk writes its keys out, its first blocks have left the cache
  BC::Proto::TxHashTy Txid;
  uint32_t Index;
  uint32_t TxIdx;      // | LinkInputFlag for an input
};

// An input or an output of the segment in its shard. The key is inline: a shard compares keys of
// the whole segment, and a pointer back to them is a miss each
struct CLinkItem {
  BC::Proto::TxHashTy Txid;
  uint32_t Index;
  uint32_t Pos;        // segment-wide output index, or input index | LinkInputFlag
  uint32_t BlockIdx;
  uint32_t TxIdx;
};

enum class ELinkSlot : uint32_t { Live, Spent, Tombstone };

struct CLinkSlot {
  uint64_t Hash;
  uint32_t ItemIdx;
  ELinkSlot State;
  uint32_t SpentBlockIdx;
};

// What a spend or the layer takes from an output, by its segment-wide index: one cache line
// instead of two arrays and the block's own offset table. DataSize zero is an output that is no
// utxo
struct CLinkOutput {
  uint32_t BlockIdx;
  uint32_t TxIdx;
  uint32_t DataOffset;
  uint32_t DataSize;
};

// A block in the segment-wide numbering; the next entry (a sentinel after the last block) closes
// its ranges
struct CLinkBlock {
  uint32_t FirstTxIdx;
  uint32_t FirstInputIdx;
  uint32_t FirstOutputIdx;
};

inline size_t linkBlockOfTx(const std::vector<CLinkBlock> &blocks, size_t segmentTxIdx)
{
  return std::upper_bound(blocks.begin(), blocks.end(), segmentTxIdx,
                          [](size_t value, const CLinkBlock &linkBlock) { return value < linkBlock.FirstTxIdx; }) - blocks.begin() - 1;
}
}

// Kept by the preparation thread between segments: the sizes repeat, warm memory
// One write of a segment's utxo layer before it lands: Seq is the walk order, the later write of
// a key wins, as it would in a layer filled one by one
struct CLayerEntry {
  uint64_t Prefix;
  CUnspentOutputKey Key;
  uint32_t Seq;
  uint32_t Flags;
  uint32_t InfoSize;
  uint32_t Meta;
  const void *Info;
};

struct CLinkScratch {
  std::vector<CLinkBlock> Blocks;
  // Layout chunks by their first block; a sentinel closes the last
  std::vector<uint32_t> ChunkFirstBlockIdx;
  // By chunk, LinkShards + 1 each: the piece of shard shardIdx the chunk laid out is
  // Items[row[shardIdx], row[shardIdx + 1])
  std::vector<uint32_t> ChunkShards;
  CScratchVector<CLinkItem> Items;
  // By segment-wide transaction index: block-wide ordinal of the transaction's first input
  CScratchVector<uint32_t> TxFirstInputOrdinal;
  // By segment-wide output index
  CScratchVector<CLinkOutput> Outputs;
  // By block: where its parsed output records start, what DataOffset counts from
  std::vector<const uint8_t*> BlockOutputData;
  CScratchVector<uint32_t> OutputSpender;
  // By segment-wide input index
  CScratchVector<uint32_t> InputCreator;
  // The parts the inputs are linked in, by their first transaction: where a part's residual
  // inputs start in segment.Inputs; a sentinel closes the last
  std::vector<uint32_t> PartFirstResidual;
  // By segment-wide transaction index: an input of it found no coin in the cache, its scripts
  // wait for the connect
  CScratchVector<uint8_t> TxScriptsLater;
  // By link shard, the utxo layer build: its writes in key order, one per key, and where they
  // split between two database shards
  std::vector<CLayerEntry> LayerEntries[LinkShards];
  uint32_t LayerSplit[LinkShards];
  uint32_t LayerFirstDbShard[LinkShards];
  size_t LayerBytes[LinkShards][2];
  uint32_t LayerIndex[LinkShards][2];
  size_t LayerOffset[LinkShards][2];
};

void CLinkScratchDeleter::operator()(CLinkScratch *scratch) const { delete scratch; }
CLinkScratchPtr makeLinkScratch() { return CLinkScratchPtr(new CLinkScratch); }

// The writes a link shard leaves in the segment's utxo layer: collected in walk order, sorted by
// key and folded into one per key, as the put/erase of a live layer would. Run by the shard's own
// replay, while its items and what it wrote for them are still in the cache
static void collectShardLayer(const CSegment &segment, CLinkScratch &scratch, size_t shardIdx, size_t dbShardsNum)
{
  using CUtxoLayer = dbengine::CLayer<CUnspentOutputKey>;
  const size_t chunksCount = scratch.ChunkFirstBlockIdx.size() - 1;
  std::vector<CLayerEntry> &entries = scratch.LayerEntries[shardIdx];
  entries.clear();
  for (size_t chunkIdx = 0; chunkIdx < chunksCount; chunkIdx++) {
    const uint32_t *row = &scratch.ChunkShards[chunkIdx * (LinkShards + 1)];
    for (uint32_t itemIdx = row[shardIdx]; itemIdx < row[shardIdx + 1]; itemIdx++) {
      const CLinkItem &item = scratch.Items[itemIdx];
      CLayerEntry entry;
      entry.Key.Tx = item.Txid;
      entry.Key.Index = item.Index;
      if (item.Pos & LinkInputFlag) {
        if (scratch.InputCreator[item.Pos & ~LinkInputFlag] != LinkResidual)
          continue;
        entry.Flags = dbengine::CGenRecord::TombstoneFlag;
        entry.InfoSize = 0;
        entry.Info = nullptr;
        entry.Meta = 0;
      } else {
        if ((scratch.OutputSpender[item.Pos] & ~LinkTwinInvalid) != LinkNoSpender)
          continue;
        const CLinkOutput output = scratch.Outputs[item.Pos];
        const size_t infoSize = output.DataSize;
        if (!infoSize)
          continue;
        const BC::Common::CIndexCacheObject *object = segment.Blocks[item.BlockIdx].Object.get();
        const BC::Proto::CBlockValidationData &validationData = object->validationDataConst();
        const void *info = validationData.OutputData.begin() + output.DataOffset;
        // A coinbase below BIP34 may repeat an earlier one and land on its live coin
        const BC::Proto::CTransaction &tx = object->block()->Vtx[item.TxIdx];
        const bool mayRepeat = item.TxIdx == 0 && (validationData.CoinbaseRepeat || validationData.CoinbaseMayRepeat);
        entry.Flags = mayRepeat ? dbengine::CGenRecord::MayExistBelowFlag : 0;
        entry.InfoSize = static_cast<uint32_t>(infoSize);
        entry.Info = info;
        entry.Meta = BC::DB::utxoMeta(segment.Blocks[item.BlockIdx].Index->Height, BC::DB::utxoCreationFlags(tx, item.TxIdx, item.Index));
      }
      entry.Prefix = CUtxoLayer::keyPrefix(entry.Key);
      entry.Seq = static_cast<uint32_t>(entries.size());
      entries.push_back(entry);
    }
  }

  std::sort(entries.begin(), entries.end(), [](const CLayerEntry &l, const CLayerEntry &r) {
    if (l.Prefix != r.Prefix)
      return l.Prefix < r.Prefix;
    const int cmp = memcmp(&l.Key, &r.Key, sizeof(CUnspentOutputKey));
    return cmp ? cmp < 0 : l.Seq < r.Seq;
  });

  // The fold: a tombstone survives the flush while the disk may hold the key - nothing before
  // it here, or a write that admitted layers below; a write inherits that admission
  size_t kept = 0;
  for (size_t i = 0; i < entries.size(); i++) {
    CLayerEntry entry = entries[i];
    if (kept && memcmp(&entries[kept - 1].Key, &entry.Key, sizeof(CUnspentOutputKey)) == 0) {
      const bool prevMeb = (entries[kept - 1].Flags & dbengine::CGenRecord::MayExistBelowFlag) != 0;
      if (prevMeb)
        entry.Flags |= dbengine::CGenRecord::MayExistBelowFlag;
      entries[kept - 1] = entry;
    } else {
      if (entry.Flags & dbengine::CGenRecord::TombstoneFlag)
        entry.Flags |= dbengine::CGenRecord::MayExistBelowFlag;
      entries[kept++] = entry;
    }
  }
  entries.resize(kept);

  // Where the shard splits between database shards, and what each part takes
  const uint32_t firstDbShard = static_cast<uint32_t>(dbengine::kvShardOf(entries.empty() ? CUnspentOutputKey{} : entries.front().Key, 0, dbShardsNum, true));
  size_t split = entries.size();
  size_t bytes[2] = {0, 0};
  for (size_t i = 0; i < entries.size(); i++) {
    if (split == entries.size() && dbengine::kvShardOf(entries[i].Key, 0, dbShardsNum, true) != firstDbShard)
      split = i;
    const size_t size = entries[i].Info ? BC::DB::UTXODb::segmentRecordSize(entries[i].InfoSize) : 0;
    bytes[i < split ? 0 : 1] += CUtxoLayer::sortedEntryBytes(size);
  }
  scratch.LayerFirstDbShard[shardIdx] = firstDbShard;
  scratch.LayerSplit[shardIdx] = static_cast<uint32_t>(split);
  scratch.LayerBytes[shardIdx][0] = bytes[0];
  scratch.LayerBytes[shardIdx][1] = bytes[1];
}

// The residual inputs are left in segment.Inputs, the verdicts in Completable. A residual input
// takes the utxo cache's answer into its slot when prefetch is on: it warms the cache for the
// existence wave and lets the scripts be checked here, with no authority over existence
static void linkSegment(CSegment &segment,
                        const BC::Common::ChainParams &chainParams,
                        const BC::DB::UTXODb &db,
                        bool prefetch,
                        bool collectLayer,
                        CParallelRunner &runner,
                        CLinkScratch &scratch)
{
  // A link shard is a txid prefix range: with the database sharded by the prefix too, its writes
  // in key order fall into at most two database shards, in order
  assert((!collectLayer || db.segmentShardByPrefix()) && "a sorted segment layer needs shards by key prefix");
  const size_t dbShardsNum = db.segmentShardsNum();
  const std::vector<CLinkBlock> &blocks = scratch.Blocks;
  const size_t blocksCount = segment.Blocks.size();
  const size_t txsCount = blocks[blocksCount].FirstTxIdx;
  const size_t chunksCount = scratch.ChunkFirstBlockIdx.size() - 1;
  assert(blocks.size() == blocksCount + 1);

  // 1. The layout is prepareSegmentBlocks'. 2. Every shard replays the serial walk over its keys. What it writes is by the index of its
  // own inputs and outputs, which no other shard has
  runner.run(LinkShards, [&](size_t firstShardIdx, size_t lastShardIdx) {
    static thread_local std::vector<CLinkSlot> table;
    const CLinkItem *items = scratch.Items.data();
    for (size_t shardIdx = firstShardIdx; shardIdx < lastShardIdx; shardIdx++) {
      size_t itemsCount = 0;
      for (size_t chunkIdx = 0; chunkIdx < chunksCount; chunkIdx++) {
        const uint32_t *row = &scratch.ChunkShards[chunkIdx * (LinkShards + 1)];
        itemsCount += row[shardIdx + 1] - row[shardIdx];
      }

      // Load factor 1/2
      size_t tableSize = 16;
      while (tableSize < itemsCount * 2)
        tableSize <<= 1;
      const size_t mask = tableSize - 1;
      table.assign(tableSize, CLinkSlot{});

      for (size_t chunkIdx = 0; chunkIdx < chunksCount; chunkIdx++) {
        const uint32_t *row = &scratch.ChunkShards[chunkIdx * (LinkShards + 1)];
        for (uint32_t itemIdx = row[shardIdx]; itemIdx < row[shardIdx + 1]; itemIdx++) {
          const CLinkItem &item = items[itemIdx];
          const uint64_t hash = outpointHash(item.Txid, item.Index);
          size_t slotIdx = hash & mask;
          for (; table[slotIdx].Hash; slotIdx = (slotIdx + 1) & mask) {
            if (table[slotIdx].Hash != hash)
              continue;
            const CLinkItem &other = items[table[slotIdx].ItemIdx];
            if (other.Index == item.Index && other.Txid == item.Txid)
              break;
          }
          CLinkSlot &slot = table[slotIdx];
          const bool found = slot.Hash != 0;

          if (item.Pos & LinkInputFlag) {
            const uint32_t inputIdx = item.Pos & ~LinkInputFlag;
            if (!found) {
              // A coin older than the segment: only the connect sees the state it lives in. The
              // tombstone stays, so a second spend of the same coin finds it
              slot = CLinkSlot{hash, itemIdx, ELinkSlot::Tombstone, 0};
              scratch.InputCreator[inputIdx] = LinkResidual;
            } else if (slot.State == ELinkSlot::Live) {
              const uint32_t outputIdx = items[slot.ItemIdx].Pos;
              slot.State = ELinkSlot::Spent;
              slot.SpentBlockIdx = item.BlockIdx;
              scratch.InputCreator[inputIdx] = outputIdx;
              scratch.OutputSpender[outputIdx] = (scratch.OutputSpender[outputIdx] & LinkTwinInvalid) | inputIdx;
            } else {
              // Taken already by an earlier input of the segment: this is the second spend
              scratch.InputCreator[inputIdx] = LinkInvalid;
            }
          } else {
            // The same txid again (BIP30): legal only while the earlier copy is gone at the start of
            // this block, as Core checks it, or for a pinned coinbase repeat that overwrites it.
            // Either way the newer output is the one a later spend takes
            if (found) {
              const bool unspent = slot.State == ELinkSlot::Live || (slot.State == ELinkSlot::Spent && slot.SpentBlockIdx == item.BlockIdx);
              if (unspent && !segment.Blocks[item.BlockIdx].Object.get()->validationDataConst().CoinbaseRepeat)
                scratch.OutputSpender[item.Pos] |= LinkTwinInvalid;
            }
            slot = CLinkSlot{hash, itemIdx, ELinkSlot::Live, 0};
          }
        }
      }

      if (collectLayer)
        collectShardLayer(segment, scratch, shardIdx, dbShardsNum);
    }
  }, false, 1);

  // 3. Every input, in parts of transactions: a block of a late segment is big enough to keep the
  // pool waiting if it went whole. What an input writes is its own - slot, coin word, verdict.
  // The parts are fixed ahead and their residual inputs counted, so that a part writes them in
  // chain order straight into their place in segment.Inputs
  const size_t partsCount = std::clamp<size_t>(txsCount / 64, 1, static_cast<size_t>(runner.threadsNum()) * 2);
  auto partFirstTx = [txsCount, partsCount](size_t part) { return txsCount * part / partsCount; };
  auto firstInputOfTx = [&](size_t segmentTxIdx) -> size_t {
    if (segmentTxIdx >= txsCount)
      return scratch.InputCreator.size();
    return blocks[linkBlockOfTx(blocks, segmentTxIdx)].FirstInputIdx + scratch.TxFirstInputOrdinal[segmentTxIdx];
  };
  scratch.PartFirstResidual.assign(partsCount + 1, 0);
  runner.run(partsCount, [&](size_t firstPart, size_t lastPart) {
    const uint32_t *creators = scratch.InputCreator.data();
    for (size_t part = firstPart; part < lastPart; part++) {
      uint32_t count = 0;
      for (size_t inputIdx = firstInputOfTx(partFirstTx(part)), end = firstInputOfTx(partFirstTx(part + 1)); inputIdx < end; inputIdx++)
        count += creators[inputIdx] == LinkResidual;
      scratch.PartFirstResidual[part + 1] = count;
    }
  }, false, 1);
  for (size_t part = 0; part < partsCount; part++)
    scratch.PartFirstResidual[part + 1] += scratch.PartFirstResidual[part];
  segment.Inputs.resize(scratch.PartFirstResidual[partsCount]);
  scratch.TxScriptsLater.assign(txsCount, 0);

  runner.run(partsCount, [&](size_t firstPart, size_t lastPart) {
   for (size_t part = firstPart; part < lastPart; part++) {
    const size_t firstSegmentTxIdx = partFirstTx(part);
    const size_t lastSegmentTxIdx = partFirstTx(part + 1);
    if (firstSegmentTxIdx == lastSegmentTxIdx)
      continue;
    size_t blockIdx = linkBlockOfTx(blocks, firstSegmentTxIdx);
    // The record of a spent output is a miss in another block of the segment, and the place it
    // is found by is one more: both are asked for ahead, within the inputs of this range
    const uint32_t *creators = scratch.InputCreator.data();
    const CLinkOutput *outputs = scratch.Outputs.data();
    const size_t endInputIdx = firstInputOfTx(lastSegmentTxIdx);
    CSegment::CInput *residual = segment.Inputs.data() + scratch.PartFirstResidual[part];

    // The cache's answer for a residual input is two or three misses of its own. It is asked
    // LinkAhead residual inputs later, the misses meanwhile: the tag words at once, the slot
    // half way
    struct CPrefill {
      const BC::Proto::CTxIn *TxIn;
      xvector<uint8_t> *Slot;
      uint32_t SegmentTxIdx;
    };
    CPrefill ring[LinkAhead];
    size_t pushed = 0;
    auto resolve = [&db, &scratch](const CPrefill &query) {
      uint32_t cacheMeta;
      if (!db.query(query.TxIn->PreviousOutputHash, query.TxIn->PreviousOutputIndex, *query.Slot, cacheMeta, /*cacheOnly=*/true))
        scratch.TxScriptsLater[query.SegmentTxIdx] = 1;
    };

    for (size_t segmentTxIdx = firstSegmentTxIdx; segmentTxIdx < lastSegmentTxIdx; segmentTxIdx++) {
      while (segmentTxIdx >= blocks[blockIdx + 1].FirstTxIdx)
        blockIdx++;
      const size_t txIdx = segmentTxIdx - blocks[blockIdx].FirstTxIdx;
      if (!txIdx)
        continue;

      BC::Common::CIndexCacheObject *object = segment.Blocks[blockIdx].Object.get();
      BC::Proto::CBlockValidationData &validationData = object->validationData();
      BC::Proto::CBlockLinkedOutputs &linkedOutputs = object->linkedOutputs();
      const BC::Proto::CTransaction &tx = object->block()->Vtx[txIdx];
      const uint32_t height = segment.Blocks[blockIdx].Index->Height;
      auto &txLinked = linkedOutputs.Tx[txIdx];
      size_t inOrdinal = scratch.TxFirstInputOrdinal[segmentTxIdx];

      for (size_t txinIdx = 0; txinIdx < tx.TxIn.size(); txinIdx++, inOrdinal++) {
        const auto &txin = tx.TxIn[txinIdx];
        auto &txinLinked = txLinked.TxIn[txinIdx];
        const size_t inputIdx = blocks[blockIdx].FirstInputIdx + inOrdinal;
        if (inputIdx + LinkAhead < endInputIdx) {
          const uint32_t farIdx = creators[inputIdx + LinkAhead];
          if (farIdx < LinkInvalid)
            dbengine::kvPrefetch(&outputs[farIdx]);
          const uint32_t nearIdx = creators[inputIdx + LinkAhead / 2];
          if (nearIdx < LinkInvalid) {
            const CLinkOutput &ahead = outputs[nearIdx];
            const uint8_t *record = scratch.BlockOutputData[ahead.BlockIdx] + ahead.DataOffset;
            dbengine::kvPrefetch(record);
            dbengine::kvPrefetch(record + ahead.DataSize);
          }
        }

        uint32_t &creatorIdx = scratch.InputCreator[inputIdx];
        validationData.InputLocalTx[inOrdinal] = BC::Proto::CBlockValidationData::NoLocalTx;

        if (creatorIdx == LinkInvalid)
          continue;
        if (creatorIdx == LinkResidual) {
          // Emptied first: a block prepared before still carries what an earlier lookup found
          txinLinked.resize(0);
          CSegment::CInput &out = *residual++;
          out.Object = static_cast<uint32_t>(blockIdx);
          out.TxIdx = static_cast<uint32_t>(txIdx);
          out.InIdx = static_cast<uint32_t>(txinIdx);
          out.Ordinal = static_cast<uint32_t>(inOrdinal);
          memcpy(out.Tx, txin.PreviousOutputHash.begin(), sizeof(out.Tx));
          out.Index = txin.PreviousOutputIndex;
          if (!prefetch) {
            scratch.TxScriptsLater[segmentTxIdx] = 1;
            continue;
          }

          db.prefetchTags(out.Tx, out.Index);
          if (pushed >= LinkAhead)
            resolve(ring[pushed % LinkAhead]);
          ring[pushed % LinkAhead] = CPrefill{&txin, &txinLinked, static_cast<uint32_t>(segmentTxIdx)};
          if (pushed >= LinkAhead / 2) {
            const CPrefill &mid = ring[(pushed - LinkAhead / 2) % LinkAhead];
            db.prefetchSlot(mid.TxIn->PreviousOutputHash.begin(), mid.TxIn->PreviousOutputIndex);
          }
          pushed++;
          continue;
        }

        const CLinkOutput creatorOutput = scratch.Outputs[creatorIdx];
        const uint32_t creatorBlockIdx = creatorOutput.BlockIdx;
        const uint32_t creatorTxIdx = creatorOutput.TxIdx;
        const BC::Common::CIndexCacheObject *creator = segment.Blocks[creatorBlockIdx].Object.get();
        const BC::Proto::CTransaction &creatorTx = creator->block()->Vtx[creatorTxIdx];

        // An empty record is an output that is no utxo: not there to spend
        const size_t infoSize = creatorOutput.DataSize;
        const void *info = scratch.BlockOutputData[creatorBlockIdx] + creatorOutput.DataOffset;
        if (!infoSize) {
          creatorIdx = LinkInvalid;
          continue;
        }

        txinLinked.resize(infoSize);
        memcpy(txinLinked.begin(), info, infoSize);
        uint32_t &meta = linkedOutputs.Meta[inOrdinal];
        meta = BC::DB::utxoMeta(segment.Blocks[creatorBlockIdx].Index->Height,
                                BC::DB::utxoCreationFlags(creatorTx, creatorTxIdx, txin.PreviousOutputIndex));
        if (!coinMature(meta, height, chainParams)) {
          creatorIdx = LinkInvalid;
          continue;
        }

        if (creatorBlockIdx == blockIdx)
          validationData.InputLocalTx[inOrdinal] = creatorTxIdx;
      }
    }

    for (size_t k = pushed > LinkAhead ? pushed - LinkAhead : 0; k < pushed; k++)
      resolve(ring[k % LinkAhead]);
    assert(residual == segment.Inputs.data() + scratch.PartFirstResidual[part + 1]);
   }
  }, false, 1);

  // 4. Verdicts and the marks of the pairs, block by block: the bits of one block share words
  // across transactions, so only the block's own task writes them
  runner.run(blocksCount, [&](size_t firstBlockIdx, size_t lastBlockIdx) {
    for (size_t blockIdx = firstBlockIdx; blockIdx < lastBlockIdx; blockIdx++) {
      BC::Proto::CBlockValidationData &validationData = segment.Blocks[blockIdx].Object.get()->validationData();
      const CLinkBlock &linkBlock = blocks[blockIdx];
      const CLinkBlock &nextBlock = blocks[blockIdx + 1];
      const size_t outputsCount = nextBlock.FirstOutputIdx - linkBlock.FirstOutputIdx;
      const size_t inputsCount = nextBlock.FirstInputIdx - linkBlock.FirstInputIdx;
      bool completable = true;

      memset(validationData.OutputSpentLocally.begin(), 0, validationData.OutputSpentLocally.size() * sizeof(uint64_t));
      for (size_t outOrdinal = 0; outOrdinal < outputsCount; outOrdinal++) {
        uint32_t spender = scratch.OutputSpender[linkBlock.FirstOutputIdx + outOrdinal];
        if (spender & LinkTwinInvalid)
          completable = false;
        spender &= ~LinkTwinInvalid;
        if (spender == LinkNoSpender)
          continue;
        if (spender >= linkBlock.FirstInputIdx && spender < nextBlock.FirstInputIdx)
          validationData.OutputSpentLocally[outOrdinal >> 6] |= 1ull << (outOrdinal & 63);
        else
          markOrdinal(validationData.OutputSpentInBatch, outOrdinal, outputsCount);
      }

      for (size_t inOrdinal = 0; inOrdinal < inputsCount; inOrdinal++) {
        const uint32_t creatorIdx = scratch.InputCreator[linkBlock.FirstInputIdx + inOrdinal];
        if (creatorIdx == LinkInvalid)
          completable = false;
        // Step 3 left the creator's transaction only where it is this block's
        else if (creatorIdx != LinkResidual && validationData.InputLocalTx[inOrdinal] == BC::Proto::CBlockValidationData::NoLocalTx)
          markOrdinal(validationData.InputSpendsInBatch, inOrdinal, inputsCount);
      }

      // A verdict of the segment, not a lookup that came too early
      segment.Blocks[blockIdx].Completable = completable;
      validationData.InputsInvalid = !completable;
    }
  });
}


// The utxo layer of the segment, built here rather than walked by the connect: what outlives
// the segment as puts, the spends of older coins as erases. A shard's items are in chain order, so
// the last write of a key wins as it would in the walk; the shards hold disjoint keys
static void buildSegmentUtxoLayer(CSegment &segment, CLinkScratch &scratch, const BC::DB::UTXODb &db, CParallelRunner &runner)
{
  using CUtxoLayer = dbengine::CLayer<CUnspentOutputKey>;
  const size_t dbShardsNum = db.segmentShardsNum();

  // 1. The writes of every link shard are collected by its replay in linkSegment

  // 2. Every part its place in its database shard's layer, in link shard order
  size_t count[dbengine::MaxShards] = {};
  size_t bytes[dbengine::MaxShards] = {};
  for (size_t shardIdx = 0; shardIdx < LinkShards; shardIdx++) {
    const size_t total = scratch.LayerEntries[shardIdx].size();
    const size_t split = scratch.LayerSplit[shardIdx];
    for (size_t part = 0; part < 2; part++) {
      const size_t dbShardIdx = std::min<size_t>(scratch.LayerFirstDbShard[shardIdx] + part, dbShardsNum - 1);
      scratch.LayerIndex[shardIdx][part] = static_cast<uint32_t>(count[dbShardIdx]);
      scratch.LayerOffset[shardIdx][part] = bytes[dbShardIdx];
      count[dbShardIdx] += part ? total - split : split;
      bytes[dbShardIdx] += scratch.LayerBytes[shardIdx][part];
    }
  }

  std::shared_ptr<BC::DB::CUtxoSegmentLayer> layer = db.newSortedSegmentLayer();
  CUtxoLayer *layers[dbengine::MaxShards];
  for (size_t dbShardIdx = 0; dbShardIdx < dbShardsNum; dbShardIdx++) {
    layers[dbShardIdx] = CUtxoLayer::makeSorted(count[dbShardIdx], bytes[dbShardIdx]);
    layer->Layers->setLayer(dbShardIdx, layers[dbShardIdx]);
  }

  // 3. The entries written in place, every link shard by itself
  runner.run(LinkShards, [&](size_t firstShardIdx, size_t lastShardIdx) {
    for (size_t shardIdx = firstShardIdx; shardIdx < lastShardIdx; shardIdx++) {
      const std::vector<CLayerEntry> &entries = scratch.LayerEntries[shardIdx];
      const size_t split = scratch.LayerSplit[shardIdx];
      for (size_t part = 0; part < 2; part++) {
        const size_t begin = part ? split : 0;
        const size_t end = part ? entries.size() : split;
        if (begin == end)
          continue;
        CUtxoLayer *target = layers[scratch.LayerFirstDbShard[shardIdx] + part];
        size_t index = scratch.LayerIndex[shardIdx][part];
        size_t offset = scratch.LayerOffset[shardIdx][part];
        for (size_t i = begin; i < end; i++, index++) {
          const CLayerEntry &entry = entries[i];
          const size_t size = entry.Info ? BC::DB::UTXODb::segmentRecordSize(entry.InfoSize) : 0;
          dbengine::CGenRecord *rec = target->sortedEntry(index, offset, entry.Key, entry.Flags, size);
          if (entry.Info)
            BC::DB::UTXODb::segmentRecord(rec + 1, entry.Info, entry.InfoSize, entry.Meta);
          offset += CUtxoLayer::sortedEntryBytes(size);
        }
      }
    }
  }, false, 8);
  runner.run(dbShardsNum, [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; i++)
      layers[i]->sealSorted();
  }, false, 1);

  segment.UtxoLayer = std::move(layer);
}

// A wave helper pays the proof of work of the blocks it takes; the context is per thread and
// lives as long as the pool does
static BC::Common::CheckConsensusCtx &waveConsensusCtx()
{
  static thread_local BC::Common::CheckConsensusCtx ctx;
  static thread_local bool initialized = false;
  if (!initialized) {
    BC::Common::checkConsensusInitialize(ctx);
    initialized = true;
  }

  return ctx;
}

// Proof of work of the whole segment: the check needs only the header, costs the same for every
// block, and here it spreads over the pool in groups a multi-way hash can take
static void checkSegmentWork(CSegment &segment,
                             BC::Common::ChainParams &chainParams,
                             CParallelRunner &runner)
{
  // Headers checked in one call: a multiple of the width a multi-way hash takes
  static constexpr size_t CheckWorkGroup = 64;

  runner.run(segment.Blocks.size(), [&segment, &chainParams](size_t begin, size_t end) {
    BC::Common::CheckConsensusCtx &ccCtx = waveConsensusCtx();
    const BC::Proto::CBlockHeader *headers[CheckWorkGroup];
    size_t positions[CheckWorkGroup];
    bool results[CheckWorkGroup];
    size_t num = 0;

    auto verify = [&]() {
      BC::Common::checkConsensusMulti(headers, num, ccCtx, chainParams, results);
      for (size_t i = 0; i < num; i++) {
        BC::Common::BlockIndex *index = segment.Blocks[positions[i]].Index;
        if (results[i]) {
          index->Flags.fetch_or(BFWorkChecked, std::memory_order_release);
        } else {
          segment.Blocks[positions[i]].Valid = false;
          LOG_F(ERROR,
                "Check Proof-Of-Work failed for block %s",
                index->Header.GetHash().getHexLE().c_str());
        }
      }
      num = 0;
    };

    for (size_t i = begin; i < end; i++) {
      CSegment::CObject &entry = segment.Blocks[i];
      if (entry.Index->hasFlags(BFWorkChecked))
        continue;

      headers[num] = &entry.Index->Header;
      positions[num] = i;
      if (++num == CheckWorkGroup)
        verify();
    }

    if (num)
      verify();
  });
}

// The objects of the segment and their sizes: where every block's transactions, inputs and
// outputs go in the segment-wide numbering, before anything is checked
static void loadSegmentBlocks(BC::Common::ChainParams &chainParams,
                              BC::DB::Storage &storage,
                              CSegment &segment,
                              CParallelRunner &runner,
                              CLinkScratch &scratch)
{
  std::vector<CLinkBlock> &blocks = scratch.Blocks;
  const size_t blocksCount = segment.Blocks.size();
  blocks.resize(blocksCount + 1);

  // A block is a sizeable task of its own: a late segment has a hundred of them
  runner.run(blocksCount, [&](size_t firstBlockIdx, size_t lastBlockIdx) {
    for (size_t blockIdx = firstBlockIdx; blockIdx < lastBlockIdx; blockIdx++) {
      CSegment::CObject &entry = segment.Blocks[blockIdx];
      // Sizes first, made into starts below
      CLinkBlock &sizes = blocks[blockIdx + 1];
      sizes = CLinkBlock{0, 0, 0};
      if (!entry.Valid)
        continue;

      intrusive_ptr<BC::Common::CIndexCacheObject> object(entry.Index->Serialized);
      if (!object.get()) {
        // Written to disk by an earlier connect and asked for again by a reorg
        object = objectByIndexChecked(entry.Index, chainParams, storage.blockDb());
        entry.Index->Serialized.reset(object.get());
      }
      entry.Relay = object.get()->relay();
      entry.Object = object;

      const BC::Proto::CBlock &block = *object.get()->block();
      const BC::Proto::CBlockValidationData &validationData = object.get()->validationDataConst();
      sizes.FirstTxIdx = static_cast<uint32_t>(block.Vtx.size());
      if (validationData.TxIds.size() == block.Vtx.size() && !validationData.OutputDataOffset.empty()) {
        // Counted when the block was decoded: its transactions are out of the cache by now
        sizes.FirstInputIdx = static_cast<uint32_t>(validationData.InputLocalTx.size());
        sizes.FirstOutputIdx = static_cast<uint32_t>(validationData.OutputDataOffset.size() - 1);
      } else {
        for (size_t txIdx = 0; txIdx < block.Vtx.size(); txIdx++) {
          if (txIdx)
            sizes.FirstInputIdx += static_cast<uint32_t>(block.Vtx[txIdx].TxIn.size());
          sizes.FirstOutputIdx += static_cast<uint32_t>(block.Vtx[txIdx].TxOut.size());
        }
      }
    }
  }, false, 1);

  blocks[0] = CLinkBlock{0, 0, 0};
  for (size_t blockIdx = 0; blockIdx < blocksCount; blockIdx++) {
    blocks[blockIdx + 1].FirstTxIdx += blocks[blockIdx].FirstTxIdx;
    blocks[blockIdx + 1].FirstInputIdx += blocks[blockIdx].FirstInputIdx;
    blocks[blockIdx + 1].FirstOutputIdx += blocks[blockIdx].FirstOutputIdx;
  }

  const size_t inputsCount = blocks[blocksCount].FirstInputIdx;
  const size_t outputsCount = blocks[blocksCount].FirstOutputIdx;
  scratch.TxFirstInputOrdinal.resize(blocks[blocksCount].FirstTxIdx);
  scratch.Outputs.resize(outputsCount);
  scratch.BlockOutputData.resize(blocksCount);
  scratch.OutputSpender.resize(outputsCount);
  scratch.InputCreator.resize(inputsCount);
  scratch.Items.resize(inputsCount + outputsCount);

  // Chunks of whole blocks, so that a chunk's items have their place from the sizes alone
  std::vector<uint32_t> &chunkFirstBlockIdx = scratch.ChunkFirstBlockIdx;
  chunkFirstBlockIdx.clear();
  chunkFirstBlockIdx.push_back(0);
  size_t nextItems = LinkChunkItems;
  for (size_t blockIdx = 1; blockIdx < blocksCount; blockIdx++) {
    const size_t firstItemIdx = blocks[blockIdx].FirstInputIdx + blocks[blockIdx].FirstOutputIdx;
    if (firstItemIdx >= nextItems) {
      chunkFirstBlockIdx.push_back(static_cast<uint32_t>(blockIdx));
      nextItems = firstItemIdx + LinkChunkItems;
    }
  }
  chunkFirstBlockIdx.push_back(static_cast<uint32_t>(blocksCount));
  scratch.ChunkShards.resize((chunkFirstBlockIdx.size() - 1) * (LinkShards + 1));
}

// What linking leaves in a block holds only for the segment it was linked in
static void resetLinking(BC::Proto::CBlockValidationData &validationData)
{
  validationData.InputsResolved = false;
  validationData.InputsInvalid = false;
  validationData.dropPairs();
}

void discardSegment(CSegment &segment)
{
  segment.UtxoLayer.reset();
  for (CSegment::CObject &entry: segment.Blocks) {
    if (entry.Object.get())
      resetLinking(entry.Object.get()->validationData());
  }
}

// Everything a block answers for itself; heights are already published by the index, so the
// contextual check is paid here too
static bool checkSegmentBlock(BC::Common::ChainParams &chainParams, CSegment::CObject &entry)
{
  BC::Common::BlockIndex *index = entry.Index;
  BC::Common::CIndexCacheObject *object = entry.Object.get();
  BC::Proto::CBlock *block = object->block();
  BC::Proto::CBlockValidationData &validationData = object->validationData();
  BC::Proto::CBlockLinkedOutputs &linkedOutputs = object->linkedOutputs();

  std::string error;
  // The same-block topology is the segment linker's here
  if (validationData.TxIds.size() != block->Vtx.size()) {
    BC::Common::initializeValidationContext(*block, validationData, /*isBatchPrepare=*/true);
    if (!BC::Common::checkBlockStandalone(*block, validationData, chainParams, error)) {
      LOG_F(WARNING, "block %s check failed, error: %s", block->Header.GetHash().getHexLE().c_str(), error.c_str());
      return false;
    }
  }

  if (!BC::Common::checkBlockContextual(*index, *block, validationData, linkedOutputs, chainParams, error)) {
    LOG_F(ERROR,
          "Block %s (%u) contextual check failed, error: %s",
          index->Header.GetHash().getHexLE().c_str(),
          index->Height,
          error.c_str());
    return false;
  }

  resetLinking(validationData);
  // Built already when the block was prepared before, or loaded with its links
  if (linkedOutputs.Tx.empty())
    linkedOutputs.build(*block, sizeof(BC::Script::CUnspentOutputInfo));
  return true;
}

// The block checks and the layout of the linker in one pass over chunks of whole blocks. A chunk
// takes the keys of every block it checks while the block is still in the cache, counts them by
// txid shard and writes each one at its place in the chunk's region. A shard is the chunk pieces
// in chunk order - chain order, with no thread waiting on another. A chunk with an invalid block
// lays nothing out: the segment is cut there
static void prepareSegmentBlocks(BC::Common::ChainParams &chainParams,
                                 CSegment &segment,
                                 CParallelRunner &runner,
                                 CLinkScratch &scratch)
{
  const std::vector<CLinkBlock> &blocks = scratch.Blocks;
  const std::vector<uint32_t> &chunkFirstBlockIdx = scratch.ChunkFirstBlockIdx;

  auto chunkProc = [&](size_t firstChunkIdx, size_t lastChunkIdx) {
    // A chunk's keys, a few hundred kilobytes: they stay in this thread's cache
    static thread_local CScratchVector<CLinkKey> keys;
    for (size_t chunkIdx = firstChunkIdx; chunkIdx < lastChunkIdx; chunkIdx++) {
      const size_t firstBlockIdx = chunkFirstBlockIdx[chunkIdx];
      const size_t lastBlockIdx = chunkFirstBlockIdx[chunkIdx + 1];
      uint32_t *row = &scratch.ChunkShards[chunkIdx * (LinkShards + 1)];
      keys.resize(blocks[lastBlockIdx].FirstInputIdx + blocks[lastBlockIdx].FirstOutputIdx -
                  blocks[firstBlockIdx].FirstInputIdx - blocks[firstBlockIdx].FirstOutputIdx);
      CLinkKey *key = keys.data();

      // Counts go one entry up, so the prefix sum below turns them into starts in place
      std::fill(row, row + LinkShards + 1, 0);
      bool valid = true;
      for (size_t blockIdx = firstBlockIdx; blockIdx < lastBlockIdx && valid; blockIdx++) {
        CSegment::CObject &entry = segment.Blocks[blockIdx];
        if (!entry.Valid || !checkSegmentBlock(chainParams, entry)) {
          entry.Valid = false;
          valid = false;
          break;
        }

        const BC::Proto::CBlock &block = *entry.Object.get()->block();
        const BC::Proto::CBlockValidationData &validationData = entry.Object.get()->validationDataConst();
        for (size_t txIdx = 0; txIdx < block.Vtx.size(); txIdx++) {
          const BC::Proto::CTransaction &tx = block.Vtx[txIdx];
          // The coinbase spends nothing
          if (txIdx) {
            for (const auto &txin: tx.TxIn) {
              *key++ = CLinkKey{txin.PreviousOutputHash, txin.PreviousOutputIndex, static_cast<uint32_t>(txIdx) | LinkInputFlag};
              row[linkShardIdx(txin.PreviousOutputHash) + 1]++;
            }
          }

          const BC::Proto::TxHashTy &txid = validationData.TxIds[txIdx];
          for (uint32_t index = 0; index < tx.TxOut.size(); index++)
            *key++ = CLinkKey{txid, index, static_cast<uint32_t>(txIdx)};
          row[linkShardIdx(txid) + 1] += static_cast<uint32_t>(tx.TxOut.size());
        }
      }
      if (!valid)
        continue;
      assert(key == keys.data() + keys.size());

      row[0] = blocks[firstBlockIdx].FirstInputIdx + blocks[firstBlockIdx].FirstOutputIdx;
      for (size_t shardIdx = 0; shardIdx < LinkShards; shardIdx++)
        row[shardIdx + 1] += row[shardIdx];

      // Keys come in chain order, a transaction's inputs before its outputs - it cannot spend its
      // own; every transaction has an output, so each one shows up
      uint32_t cursors[LinkShards];
      std::copy(row, row + LinkShards, cursors);
      CLinkItem *items = scratch.Items.data();
      key = keys.data();
      for (size_t blockIdx = firstBlockIdx; blockIdx < lastBlockIdx; blockIdx++) {
        const CLinkBlock &linkBlock = blocks[blockIdx];
        const CLinkBlock &nextBlock = blocks[blockIdx + 1];
        uint32_t inputIdx = linkBlock.FirstInputIdx;
        uint32_t outputIdx = linkBlock.FirstOutputIdx;
        uint32_t lastTxIdx = std::numeric_limits<uint32_t>::max();
        const BC::Proto::CBlockValidationData &blockData = segment.Blocks[blockIdx].Object.get()->validationDataConst();
        const uint32_t *dataOffset = blockData.OutputDataOffset.begin();
        scratch.BlockOutputData[blockIdx] = blockData.OutputData.begin();

        for (const CLinkKey *blockEnd = key + (nextBlock.FirstInputIdx - inputIdx) + (nextBlock.FirstOutputIdx - outputIdx); key != blockEnd; key++) {
          const uint32_t txIdx = key->TxIdx & ~LinkInputFlag;
          if (txIdx != lastTxIdx) {
            scratch.TxFirstInputOrdinal[linkBlock.FirstTxIdx + txIdx] = inputIdx - linkBlock.FirstInputIdx;
            lastTxIdx = txIdx;
          }

          CLinkItem &item = items[cursors[linkShardIdx(key->Txid)]++];
          if (key->TxIdx & LinkInputFlag) {
            item = CLinkItem{key->Txid, key->Index, inputIdx++ | LinkInputFlag, static_cast<uint32_t>(blockIdx), txIdx};
          } else {
            item = CLinkItem{key->Txid, key->Index, outputIdx, static_cast<uint32_t>(blockIdx), txIdx};
            const uint32_t *offset = dataOffset + (outputIdx - linkBlock.FirstOutputIdx);
            scratch.Outputs[outputIdx] = CLinkOutput{static_cast<uint32_t>(blockIdx), txIdx, offset[0], offset[1] - offset[0]};
            scratch.OutputSpender[outputIdx] = LinkNoSpender;
            outputIdx++;
          }
        }
        assert(lastTxIdx + 1 == nextBlock.FirstTxIdx - linkBlock.FirstTxIdx);
        assert(inputIdx == nextBlock.FirstInputIdx);
        assert(outputIdx == nextBlock.FirstOutputIdx);
      }
    }
  };

  runner.run(chunkFirstBlockIdx.size() - 1, chunkProc, false, 1);
}

// The block that failed and the blocks of the segment above it, its descendants, are invalid.
// The segment keeps them: it is dropped whole, and the pipeline knows it by its last block
static void markInvalidFrom(CSegment &segment, size_t failed, const char *reason)
{
  const size_t count = segment.Blocks.size();
  LOG_F(ERROR,
        "Block pipeline: block %s (%u) %s, %zu blocks above it dropped",
        segment.Blocks[failed].Index->Header.GetHash().getHexLE().c_str(),
        segment.Blocks[failed].Index->Height,
        reason,
        count - failed - 1);

  for (size_t i = failed; i < count; i++)
    segment.Blocks[i].Index->Flags.fetch_or(BFInvalid, std::memory_order_relaxed);
}

// The scripts of every transaction whose spent outputs the preparation knows: its own block's, an
// earlier block's of the segment, or the utxo cache's. Existence stays the connect wave's, but an
// outpoint never changes its output, so a verdict made on it here is final. False with *failedAt
// the first block with an invalid input
static bool prepareSegmentScripts(CSegment &segment,
                                  const BC::Common::ChainParams &chainParams,
                                  CParallelRunner &runner,
                                  EScriptCheck scriptCheck,
                                  const CLinkScratch &scratch,
                                  size_t *failedAt)
{
  // Unknown first, inverted below into what was checked. The link wave marked the transactions
  // that have an input the cache did not answer: their scripts wait for the connect
  const uint8_t *later = scratch.TxScriptsLater.data();
  for (size_t blockIdx = 0; blockIdx < segment.Blocks.size(); blockIdx++) {
    CSegment::CObject &entry = segment.Blocks[blockIdx];
    const size_t firstTx = scratch.Blocks[blockIdx].FirstTxIdx;
    const size_t txCount = scratch.Blocks[blockIdx + 1].FirstTxIdx - firstTx;
    entry.ScriptsChecked.assign((txCount + 63) / 64, 0);
    for (size_t txIdx = 0; txIdx < txCount; txIdx++) {
      if (later[firstTx + txIdx])
        entry.ScriptsChecked[txIdx >> 6] |= 1ull << (txIdx & 63);
    }
  }

  std::vector<CScriptTarget> targets;
  targets.reserve(segment.Blocks.size());
  for (CSegment::CObject &entry: segment.Blocks) {
    BC::Common::CIndexCacheObject *object = entry.Object.get();
    targets.push_back(scriptTarget(scriptCheck, entry.Index, *object->block(), object->linkedOutputs(), object->validationDataConst()));
    targets.back().Skip = entry.ScriptsChecked.data();
  }
  if (!checkScripts(targets, chainParams, &runner, false, failedAt))
    return false;

  for (CSegment::CObject &entry: segment.Blocks) {
    for (uint64_t &word: entry.ScriptsChecked)
      word = ~word;
  }
  return true;
}

bool prepareSegment(BC::Common::ChainParams &chainParams,
                    BC::DB::Storage &storage,
                    CParallelRunner &runner,
                    CLinkScratch &linkScratch,
                    CSegment &segment,
                    bool prefetch,
                    EScriptCheck scriptCheck)
{
  if (segment.Blocks.empty())
    return false;

  checkSegmentWork(segment, chainParams, runner);
  loadSegmentBlocks(chainParams, storage, segment, runner, linkScratch);
  prepareSegmentBlocks(chainParams, segment, runner, linkScratch);

  // Prepared whole or not at all: a failing block cuts the chain there, and segments cut after
  // this one continue a chain that will not happen. The caller takes them all back - the rejected
  // block is invalid now, so the next cut stops before it and the good part comes back
  {
    size_t valid = 0;
    while (valid < segment.Blocks.size() && segment.Blocks[valid].Valid)
      valid++;
    if (valid < segment.Blocks.size()) {
      markInvalidFrom(segment, valid, "rejected by its own checks");
      return false;
    }
  }

  // Several blocks land as a utxo layer built here and published whole by the connect. A single
  // block goes through the live era instead - a layer per block would be a flush per block
  const bool utxoLayer = segment.Blocks.size() > 1;
  linkSegment(segment, chainParams, storage.utxodb(), prefetch, utxoLayer, runner, linkScratch);

  // Everything the blocks of this segment will hold until they connect is built now
  // A wave: the sizes summed are cold by now, and the loop alone cost 5% of the preparation
  auto reaccount = [&segment, &runner]() {
    runner.run(segment.Blocks.size(), [&segment](size_t begin, size_t end) {
      for (size_t i = begin; i < end; i++) {
        if (segment.Blocks[i].Object.get())
          segment.Blocks[i].Object.get()->reaccount();
      }
    });
  };

  {
    size_t completable = 0;
    while (completable < segment.Blocks.size() && segment.Blocks[completable].Completable)
      completable++;
    if (completable < segment.Blocks.size()) {
      reaccount();
      markInvalidFrom(segment, completable, "spends what it may not");
      return false;
    }
  }

  const bool scripts = scriptCheck != EScriptCheck::Off;
  if (scripts) {
    size_t failedAt = 0;
    if (!prepareSegmentScripts(segment, chainParams, runner, scriptCheck, linkScratch, &failedAt)) {
      reaccount();
      markInvalidFrom(segment, failedAt, "fails its scripts");
      return false;
    }
  } else {
    for (CSegment::CObject &entry: segment.Blocks)
      entry.ScriptsChecked.clear();
  }

  if (utxoLayer)
    buildSegmentUtxoLayer(segment, linkScratch, storage.utxodb(), runner);

  reaccount();
  return true;
}

bool connectSegment(BlockInMemoryIndex &blockIndex,
                    BC::Common::ChainParams &chainParams,
                    BC::DB::Storage &storage,
                    CParallelRunner &runner,
                    CSegment &segment,
                    EScriptCheck scriptCheck)
{
  size_t failedAt = 0;
  bool result = true;
  BC::Common::BlockIndex *head = segment.Blocks.front().Index;

  // The chain may stand elsewhere than when the segment was cut: only disconnects are
  // needed here; the new path is the segment itself.
  if (head->Prev != blockIndex.best()) {
    // A block of the new path failing is invalid (switchTo marks it), the segment above it too;
    // the chain stays at the last block connected
    if (!switchTo(head->Prev, chainParams, blockIndex, storage, scriptCheck)) {
      markInvalidFrom(segment, 0, "has no valid chain under it");
      return false;
    }
  }

  // Only now does the database hold the state the segment was built on
  resolveSegmentResidual(segment, storage.utxodb(), chainParams, runner);

  for (size_t i = 0; i < segment.Blocks.size(); i++) {
    if (!segment.Blocks[i].Completable) {
      failedAt = i;
      result = false;
      break;
    }
  }

  // Every spent output is known from here on, and the scripts the preparation could not check are
  // the last verdict before the segment lands
  if (result && scriptCheck != EScriptCheck::Off) {
    std::vector<CScriptTarget> targets;
    targets.reserve(segment.Blocks.size());
    for (const CSegment::CObject &entry: segment.Blocks) {
      BC::Common::CIndexCacheObject *object = entry.Object.get();
      targets.push_back(scriptTarget(scriptCheck, entry.Index, *object->block(), object->linkedOutputs(), object->validationDataConst()));
      if (!entry.ScriptsChecked.empty())
        targets.back().Skip = entry.ScriptsChecked.data();
    }
    result = checkScripts(targets, chainParams, &runner, true, &failedAt);
  }

  if (result) {
    // The segment reaches the databases as one batch - the same unit it was prepared and
    // judged as. The index bookkeeping stays per block and goes first: it is what makes
    // these blocks the chain the databases are about to be told about
    std::vector<BC::DB::CBlockRef> batch;
    batch.reserve(segment.Blocks.size());
    for (CSegment::CObject &entry: segment.Blocks) {
      BC::Common::CIndexCacheObject *object = entry.Object.get();
      markConnected(entry.Index, blockIndex);
      batch.push_back(BC::DB::CBlockRef{entry.Index, object->block(), &object->linkedOutputs(), &object->validationData()});
    }

    storage.connect(batch, blockIndex, segment.UtxoLayer.get(), &runner);
    segment.UtxoLayer.reset();
    blockIndex.setBest(segment.Blocks.back().Index);
  } else {
    markInvalidFrom(segment, failedAt, "rejected by the chain state");
  }

  return result;
}


// The predecessor is already known for every block of a continuous run, and that is the whole
// reindex: look before allocating, or the stub costs an allocation per block
static BC::Common::BlockIndex *findOrCreateStub(BlockInMemoryIndex &blockIndex,
                                              const BC::Proto::BlockHashTy &hash)
{
  auto existing = blockIndex.blockIndex().find(hash);
  if (existing != blockIndex.blockIndex().end())
    return existing->second;

  BC::Common::BlockIndex *stub = BC::Common::BlockIndex::create();
  auto [it, inserted] = blockIndex.blockIndex().insert(std::pair(hash, stub));
  if (inserted)
    return stub;

  delete stub;
  return it->second;
}

// Builder actions, not BlockFlags: a parent's data phase may still need local DataDone.
enum ChainEvent : uint32_t {
  CEBuildHeader      = 1u << 0, // compute Height/ChainWork, then publish HeaderReady
  CEParentDataReady  = 1u << 1, // meet DataDone to elect the data-path builder
  CEPublishDataReady = 1u << 2  // addBlock has already won that election
};

static BC::Common::BlockIndex *successorHead(uintptr_t state)
{
  static_assert(alignof(BC::Common::BlockIndex) > SPReady);
  return reinterpret_cast<BC::Common::BlockIndex*>(state & ~uintptr_t(SPReady));
}

static uint32_t successorEvents(uintptr_t phases)
{
  return ((phases & SPHeaderReady) ? uint32_t(CEBuildHeader) : 0u) |
         ((phases & SPDataReady) ? uint32_t(CEParentDataReady) : 0u);
}

// Each event has one owner; concurrent header/data builders publish disjoint Ready bits.
static void buildChain(BC::Common::ChainParams &chainParams,
                       CBlockPipeline &pipeline,
                       BC::Common::BlockIndex *index,
                       uint32_t initialEvents)
{
  if (!initialEvents)
    return;

  constexpr uint32_t readyMask = BFHeaderReady | BFDataReady;
  std::deque<std::pair<BC::Common::BlockIndex*, uint32_t>> queue{{index, initialEvents}};
  BC::Common::BlockIndex *best = nullptr;
  while (!queue.empty()) {
    const auto [current, events] = queue.front();
    queue.pop_front();
    uint32_t ready = 0;

    if (events & CEBuildHeader) {
      auto *prev = current->Prev;
      current->Height = prev->Height + 1;
      current->ChainWork = prev->ChainWork + BC::Common::GetBlockProof(current->Header, chainParams);
      ready |= BFHeaderReady;
    }
    if (events & CEPublishDataReady)
      ready |= BFDataReady;
    if ((events & CEParentDataReady) &&
        (current->Flags.fetch_or(BFParentDataReady, std::memory_order_acq_rel) & BFDataDone))
      ready |= BFDataReady;
    // Invalid data stops only the data phase; headers can still acquire their height/work.
    if ((ready & BFDataReady) &&
        (current->hasFlags(BFInvalid) || current->Prev->hasFlags(BFInvalid)))
      ready &= ~BFDataReady;
    if (!ready)
      continue;

    uint32_t flags = current->Flags.fetch_or(ready, std::memory_order_acq_rel);
    assert(!(flags & ready)); // Each Ready bit has exactly one publisher.
    if (((flags | ready) & readyMask) == readyMask &&
        (!best || current->ChainWork > best->ChainWork))
      best = current;

    uintptr_t phases = ((ready & BFHeaderReady) ? uintptr_t(SPHeaderReady) : 0u) |
                       ((ready & BFDataReady) ? uintptr_t(SPDataReady) : 0u);
    uintptr_t head = current->Successors.fetch_or(phases, std::memory_order_acq_rel);
    uint32_t childEvents = successorEvents(phases);
    for (auto *child = successorHead(head); child; child = child->SuccessorNext)
      queue.emplace_back(child, childEvents);
  }

  if (best)
    pipeline.submit(best);
}

// Insert once, retaining the list for both phases. Insertion before a phase's fetch_or
// belongs to that snapshot; insertion after it inherits the phase here instead.
static uint32_t addSuccessor(BC::Common::BlockIndex *index)
{
  auto &successors = index->Prev->Successors;
  uintptr_t head = successors.load(std::memory_order_acquire);
  do {
    index->SuccessorNext = successorHead(head);
  } while (!successors.compare_exchange_weak(head, reinterpret_cast<uintptr_t>(index) | (head & SPReady),
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire));
  return successorEvents(head);
}

// A duplicate returns immediately; its Header/Prev may still be under construction
// by the elected writer. A caller's successful PoW check is recorded even for a duplicate.
BC::Common::BlockIndex *addHeader(BlockInMemoryIndex &blockIndex,
                                 BC::Common::ChainParams &chainParams,
                                 CBlockPipeline &pipeline,
                                 const BC::Proto::CBlockHeader &header,
                                 bool workChecked)
{
  // Header batches need the parent's stub to order downloads, even for a duplicate.
  auto *prev = findOrCreateStub(blockIndex, header.HashPrevBlock);
  auto *index = findOrCreateStub(blockIndex, header.GetHash());
  uint32_t bits = BFHeaderWriteStarted;
  if (workChecked)
    bits |= BFWorkChecked;
  uint32_t flags = index->Flags.fetch_or(bits, std::memory_order_acq_rel);
  if (flags & BFHeaderWriteStarted)
    return index;

  index->Prev = prev;
  index->Header = header;
  index->Flags.fetch_or(BFHeaderDone, std::memory_order_release);
  uint32_t events = addSuccessor(index);
  buildChain(chainParams, pipeline, index, events);
  return index;
}

EBlockDataResult addBlock(BlockInMemoryIndex &blockIndex,
                         BC::Common::ChainParams &chainParams,
                         CBlockPipeline &pipeline,
                         const intrusive_ptr<BC::Common::CIndexCacheObject> &object,
                         uint32_t fileNo,
                         uint32_t fileOffset,
                         BC::Common::BlockIndex **accepted)
{
  auto *block = object.get() ? object.get()->block() : nullptr;
  if (!block)
    return EBlockDataResult::Invalid;

  const auto &header = block->Header;
  auto *index = findOrCreateStub(blockIndex, header.GetHash());
  if (accepted)
    *accepted = index;
  if (index->Flags.fetch_or(BFDataWriteStarted, std::memory_order_acq_rel) & BFDataWriteStarted)
    return EBlockDataResult::Duplicate;

  index->FileNo = fileNo;
  index->FileOffset = fileOffset;
  index->SerializedBlockSize = static_cast<uint32_t>(object.get()->blockData().size());
  index->Serialized.reset(object.get());

  uint32_t events = 0;
  bool writeHeader = !(index->Flags.fetch_or(BFHeaderWriteStarted, std::memory_order_acq_rel) & BFHeaderWriteStarted);
  if (writeHeader) {
    index->Prev = findOrCreateStub(blockIndex, header.HashPrevBlock);
    index->Header = header;
    // Publish both together so a ready parent starts only one traversal.
    index->Flags.fetch_or(BFHeaderDone | BFDataDone, std::memory_order_release);
    events = addSuccessor(index);
  } else if (index->Flags.fetch_or(BFDataDone, std::memory_order_acq_rel) & BFParentDataReady) {
    events = CEPublishDataReady;
  }
  buildChain(chainParams, pipeline, index, events);
  return EBlockDataResult::Accepted;
}

BC::Common::BlockIndex *bestReadyBlock(BlockInMemoryIndex &blockIndex)
{
  BC::Common::BlockIndex *best = blockIndex.best();
  for (const auto &entry: blockIndex.blockIndex()) {
    BC::Common::BlockIndex *index = entry.second;
    if (!index->ready() ||
        index->hasFlags(BFInvalid) ||
        (best && !(index->ChainWork > best->ChainWork)))
      continue;

    BC::Common::BlockIndex *ancestor = index;
    while (ancestor && ancestor != blockIndex.genesis()) {
      if (!ancestor->ready() ||
          ancestor->hasFlags(BFInvalid))
        break;
      ancestor = ancestor->Prev;
    }
    if (ancestor == blockIndex.genesis())
      best = index;
  }
  return best;
}


static bool decodeIndexRange(BlockInMemoryIndex &blockIndex,
                             const std::vector<size_t> &blockFileSizes,
                             const uint8_t *fileData,
                             const BlockPosition *positions,
                             size_t count,
                             BC::Common::BlockIndex **output,
                             const char *path)
{
  for (size_t i = 0; i < count; i++) {
    BC::Common::BlockIndex *index = BC::Common::BlockIndex::create();
    xmstream stream(const_cast<uint8_t*>(fileData) + positions[i].Offset, positions[i].Size);
    if (!BTC::unserializeAndCheck(stream, *index) || stream.remaining() != 0) {
      delete index;
      LOG_F(ERROR, "Can't read index data from %s", path);
      return false;
    }

    index->Flags.store(BFHeaderWriteStarted | BFHeaderDone | BFDataWriteStarted | BFDataDone |
                       BFWorkChecked | BFHeaderReady | BFDataReady | BFParentDataReady,
                       std::memory_order_relaxed);
    index->Successors.store(SPReady, std::memory_order_relaxed);

    bool blockPresent = index->FileNo < blockFileSizes.size();
    if (blockPresent) {
      const size_t fileSize = blockFileSizes[index->FileNo];
      const size_t offset = index->FileOffset;
      blockPresent = offset <= fileSize && fileSize - offset >= 8 &&
                     index->SerializedBlockSize <= fileSize - offset - 8;
    }
    if (!blockPresent) {
      LOG_F(ERROR,
            "Index loader: no block data on disk for %s",
            index->Header.GetHash().getHexLE().c_str());
      delete index;
      return false;
    }

    const BC::Proto::BlockHashTy hash = index->Header.GetHash();
    auto [it, inserted] = blockIndex.blockIndex().insert(std::pair(hash, index));
    if (!inserted) {
      LOG_F(ERROR, "Duplicate block %s in %s", hash.getHexLE().c_str(), path);
      delete index;
      return false;
    }
    output[i] = index;
  }

  return true;
}

bool loadingBlockIndex(BlockInMemoryIndex &blockIndex,
                       const std::filesystem::path &blockPath,
                       const std::filesystem::path &indexPath)
{
  LOG_F(INFO, "Loading block index...");

  char fileName[64];
  std::vector<size_t> blockFileSizes;

  for (uint32_t fileNo = 0; ; fileNo++) {
    snprintf(fileName, sizeof(fileName), "blk%05u.dat", fileNo);
    std::filesystem::path path = blockPath / fileName;
    if (!std::filesystem::exists(path))
      break;
    blockFileSizes.push_back(std::filesystem::file_size(path));
  }

  const unsigned threadsNum = std::thread::hardware_concurrency() ? std::thread::hardware_concurrency() : 2;
  CParallelRunner runner;
  runner.start(threadsNum > 1 ? threadsNum - 1 : 0);

  std::vector<BlockPosition> positions;
  std::vector<BC::Common::BlockIndex*> allIndexes;
  for (uint32_t fileNo = 0; ; fileNo++) {
    snprintf(fileName, sizeof(fileName), "index%05u.dat", fileNo);
    std::filesystem::path path = indexPath / fileName;
    if (!std::filesystem::exists(path))
      break;

    const std::string pathUtf8 = pathToUtf8(path);
    const size_t indexFileSize = std::filesystem::file_size(path);
    if (indexFileSize > std::numeric_limits<uint32_t>::max()) {
      LOG_F(ERROR, "Index file %s is too large", pathUtf8.c_str());
      return false;
    }
    std::unique_ptr<uint8_t[]> data(new uint8_t[indexFileSize]);

    if (indexFileSize) {
      std::unique_ptr<FILE, std::function<void(FILE*)>> hFile(fopen_path(path, "rb"), [](FILE *f) { fclose(f); });
      if (!hFile) {
        LOG_F(ERROR, "Can't open index file %s", pathUtf8.c_str());
        return false;
      }
      if (fread(data.get(), 1, indexFileSize, hFile.get()) != indexFileSize) {
        LOG_F(ERROR, "Can't read index file %s", pathUtf8.c_str());
        return false;
      }
    }

    positions.clear();
    xmstream stream(data.get(), indexFileSize);
    while (stream.remaining()) {
      if (stream.remaining() < sizeof(uint32_t)) {
        LOG_F(ERROR, "Truncated index record in %s", pathUtf8.c_str());
        return false;
      }
      uint32_t size = 0;
      BTC::unserialize(stream, size);
      if (!size || size > stream.remaining()) {
        LOG_F(ERROR, "Invalid index size %u detected in file %s", size, pathUtf8.c_str());
        return false;
      }

      positions.push_back(BlockPosition{static_cast<uint32_t>(stream.offsetOf()), size});
      stream.seek<uint8_t>(size);
    }

    const size_t first = allIndexes.size();
    allIndexes.resize(first + positions.size());
    std::atomic<bool> decodeFailed = false;
    runner.run(positions.size(), [&](size_t begin, size_t end) {
      if (!decodeIndexRange(blockIndex,
                            blockFileSizes,
                            data.get(),
                            positions.data() + begin,
                            end - begin,
                            allIndexes.data() + first + begin,
                            pathUtf8.c_str()))
        decodeFailed.store(true, std::memory_order_relaxed);
    });
    if (decodeFailed.load(std::memory_order_relaxed))
      return false;
  }

  std::atomic<bool> linkFailed = false;
  runner.run(allIndexes.size(), [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; i++) {
      BC::Common::BlockIndex *index = allIndexes[i];
      auto prev = blockIndex.blockIndex().find(index->Header.HashPrevBlock);
      if (prev == blockIndex.blockIndex().end()) {
        LOG_F(ERROR,
              "Index loader: previous block is missing for %s",
              index->Header.GetHash().getHexLE().c_str());
        linkFailed.store(true, std::memory_order_relaxed);
      } else {
        index->Prev = prev->second;
      }
    }
  });
  if (linkFailed.load(std::memory_order_relaxed))
    return false;

  BC::Common::BlockIndex *bestIndex = blockIndex.genesis();
  for (BC::Common::BlockIndex *index: allIndexes) {
    if (index->ChainWork > bestIndex->ChainWork)
      bestIndex = index;
  }

  LOG_F(INFO, "Loaded %zu blocks", allIndexes.size());

  LOG_F(INFO, "Found best index: %s (%u)", bestIndex->Header.GetHash().getHexLE().c_str(), bestIndex->Height);
  LOG_F(INFO, "Restore best chain...");

  BC::Common::BlockIndex *index = bestIndex;
  while (index->Prev) {
    if (index->Prev->Height != index->Height-1) {
      LOG_F(ERROR,
            "Index loader: block %s (%u) have invalid previous block %s with height %u",
            index->Header.GetHash().getHexLE().c_str(),
            index->Height,
            index->Prev->Header.GetHash().getHexLE().c_str(),
            index->Prev->Height);
      return false;
    }

    blockIndex.setIndexByHeight(index->Height, index);
    index->Prev->Next = index;
    // Loaded indexes hold the whole tree; on chain are those the restore walk passes
    index->Flags.fetch_or(BFOnChain, std::memory_order_relaxed);
    index = index->Prev;
  }

  index->Flags.fetch_or(BFOnChain, std::memory_order_relaxed);
  blockIndex.setIndexByHeight(index->Height, index);
  if (index != blockIndex.genesis()) {
    LOG_F(ERROR, "Index for [%u]%s is broken (breaks at [%u]%s",
          bestIndex->Height,
          bestIndex->Header.GetHash().getHexLE().c_str(),
          index->Height,
          index->Header.GetHash().getHexLE().c_str());
    return false;
  }

  blockIndex.setBest(bestIndex);
  LOG_F(INFO, "Loading index done");
  return true;
}


static bool processBlockRange(BlockInMemoryIndex &blockIndex,
                              BC::Common::ChainParams &chainParams,
                              BC::DB::Storage &storage,
                              CBlockPipeline &pipeline,
                              const uint8_t *fileData,
                              const BlockPosition *positions,
                              size_t count,
                              uint32_t fileNo)
{
  for (size_t i = 0; i < count; i++) {
    const BlockPosition &position = positions[i];
    size_t unpackedSize = 0;
    xmstream stream(const_cast<uint8_t*>(fileData) + position.Offset + 8, position.Size);
    BC::Proto::CBlock *block = BC::unpack2<BC::Proto::CBlock>(stream, &unpackedSize);
    if (!block || stream.remaining() != 0) {
      operator delete(block);
      return false;
    }

    // The serialized bytes remain in the block file. Only the decoded block is cached; its
    // index is the durable reference back to disk.
    intrusive_ptr<BC::Common::CIndexCacheObject> object(
      new BC::Common::CIndexCacheObject(&storage.cache(), nullptr, position.Size, 0,
                                        block, unpackedSize));

    // The context-free checks run here, off the preparation thread: the reader waits on the
    // pipeline anyway. A failure leaves TxIds empty, and the preparation repeats it with its verdict
    {
      BC::Proto::CBlockValidationData &validationData = object.get()->validationData();
      std::string error;
      BC::Common::initializeValidationContext(*block, validationData, /*isBatchPrepare=*/true);
      if (!BC::Common::checkBlockStandalone(*block, validationData, chainParams, error))
        validationData.TxIds.resize(0);
      object.get()->reaccount();
    }

    if (addBlock(blockIndex, chainParams, pipeline, object, fileNo, position.Offset, nullptr) == EBlockDataResult::Invalid)
      return false;
  }
  return true;
}

bool reindex(BlockInMemoryIndex &blockIndex,
             const std::filesystem::path &blockPath,
             BC::Common::ChainParams &chainParams,
             BC::DB::Storage &storage,
             CBlockPipeline &pipeline)
{
  char blockFileName[64];
  uint32_t fileNo = 0;
  size_t totalBlockCount = 0;
  uint64_t totalBytesRead = 0;
  const auto startTime = std::chrono::steady_clock::now();
  const unsigned hardwareThreads = std::thread::hardware_concurrency() ? std::thread::hardware_concurrency() : 2;
  std::vector<BlockPosition> positions;

  // One pool for the whole run: a fresh thread per block file costs more than the decode of a
  // small file, and there are thousands of files. At a low priority: the decode runs ahead of
  // the pipeline, whose waves are the critical path and want the same processors
  CParallelRunner runner;
  runner.start(hardwareThreads > 1 ? hardwareThreads - 1 : 0, true);

  pipeline.setMode(EBlockPipelineMode::Sync);
  for (;;) {
    snprintf(blockFileName, sizeof(blockFileName), "blk%05u.dat", fileNo);
    const std::filesystem::path path = blockPath / blockFileName;
    if (!std::filesystem::exists(path))
      break;

    while (pipeline.throttled())
      std::this_thread::sleep_for(std::chrono::milliseconds(1));

    const std::string pathUtf8 = pathToUtf8(path);
    const size_t fileSize = std::filesystem::file_size(path);
    LOG_F(INFO, "Loading block file %s ...", pathUtf8.c_str());

    // The file is decoded where the page cache holds it, without the copy a read makes
    const CFileMap map(path, fileSize);
    const uint8_t *fileData = map.data();
    if (fileSize && !fileData) {
      LOG_F(ERROR, "Can't map block file %s", pathUtf8.c_str());
      return false;
    }

    // First pass is deliberately serial: it reads the record headers alone, not the blocks, and
    // only finds the record boundaries. The second pass splits the records over all threads
    positions.clear();
    for (size_t offset = 0; offset < fileSize;) {
      const size_t remaining = fileSize - offset;
      // A copy, not a cast: a header lies at any offset, and the cast would be unaligned
      CBlockFileRecord header = {};
      memcpy(&header, fileData + offset, std::min(remaining, sizeof(header)));
      header.Size = xletoh(header.Size);

      // Core pads a file with zeros. A record is never empty, so a zero size is padding even for
      // a coin whose magic is zero too
      if (!header.Size && !fileData[offset]) {
        while (offset < fileSize && !fileData[offset])
          offset++;
        continue;
      }

      if (remaining < sizeof(header) || xletoh(header.Magic) != chainParams.magic || !header.Size ||
          header.Size > remaining - sizeof(header)) {
        LOG_F(ERROR, "Can't parse block file %s (invalid record at %zu)", pathUtf8.c_str(), offset);
        return false;
      }

      positions.push_back(BlockPosition{static_cast<uint32_t>(offset), header.Size});
      offset += sizeof(header) + header.Size;
    }

    std::atomic<bool> decodeFailed = false;
    runner.run(positions.size(), [&](size_t begin, size_t end) {
      if (!processBlockRange(blockIndex, chainParams, storage, pipeline, fileData, positions.data() + begin, end - begin, fileNo))
        decodeFailed.store(true, std::memory_order_relaxed);
    }, false, 1);

    if (decodeFailed.load(std::memory_order_relaxed)) {
      LOG_F(ERROR, "Can't parse block file %s (invalid block structure)", pathUtf8.c_str());
      return false;
    }
    LOG_F(INFO,
          "%u blocks decoded from %s; cache: %.3lfM best: [%u]%s",
          static_cast<unsigned>(positions.size()),
          pathUtf8.c_str(),
          storage.cache().size() / 1048576.0f,
          blockIndex.best()->Height,
          blockIndex.best()->Header.GetHash().getHexLE().c_str());

    totalBlockCount += positions.size();
    totalBytesRead += fileSize;
    fileNo++;
  }

  // Leaving the sync mode cuts the only deliberately short segment: the final tail.
  pipeline.setMode(EBlockPipelineMode::Live);
  pipeline.waitAll();
  while (!storage.queue().empty())
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

  BC::Common::BlockIndex *best = blockIndex.best();
  LOG_F(INFO, "%zu blocks loaded from disk", totalBlockCount);
  LOG_F(INFO, "Best block is %s (%u)", best->Header.GetHash().getHexLE().c_str(), best->Height);

  const double elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - startTime).count() / 1000.0;
  const double megabytes = totalBytesRead / 1048576.0;
  LOG_F(INFO, "Reindex speed: %.2lf MB/s (%.1lf MB in %.1lf seconds)",
        elapsed > 0.0 ? megabytes / elapsed : 0.0, megabytes, elapsed);
  LOG_F(INFO, "Scripts: %llu inputs (%llu at connect), %llu signatures verified, %llu inputs taken unchecked",
        static_cast<unsigned long long>(ScriptCheckStats.Inputs.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(ScriptCheckStats.AtConnect.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(ScriptCheckStats.Signatures.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(ScriptCheckStats.Unchecked.load(std::memory_order_relaxed)));
  return true;
}


bool BlockDatabase::init(const std::filesystem::path &blocksDir,
                         const std::filesystem::path &indexDir,
                         BC::Common::ChainParams &chainParams)
{
  Magic_ = chainParams.magic;
  BlocksDir_ = blocksDir;
  IndexDir_= indexDir;

  if (!BlockStorage_.init(blocksDir, "blk%05u.dat", BC::Configuration::BlocksFileLimit))
    return false;
  if (!IndexStorage_.init(indexDir, "index%05u.dat", BC::Configuration::BlocksFileLimit))
    return false;
  if (!LinkedOutputsStorage_.init(indexDir, "linkedoutput%05u.dat", BC::Configuration::BlocksFileLimit))
    return false;

  if (BlockStorage_.empty()) {
    // Store genesis block to disk (for compatibility with core clients)
    // Serialize block using storage format:
    //   <magic>:4 <blockSize>:4 <block>
    std::pair<uint32_t, uint32_t> position;
    xmstream stream;
    BC::serialize(stream, chainParams.GenesisBlock);
    uint32_t prefix[2] = {chainParams.magic, static_cast<uint32_t>(stream.sizeOf())};
    if (!BlockStorage_.append2(prefix, sizeof(prefix), stream.data(), static_cast<uint32_t>(stream.sizeOf()), position) ||
        !BlockStorage_.flush())
      return false;
  }

  return true;
}

// Linked outputs are the engine's own form, written and read by their io in BTC/proto.h whatever
// the coin is
void BlockDatabase::serializeLinkedOutputs(const BC::Common::BlockIndex *index, xmstream &out)
{
  BTC::serialize(out, index->Serialized.get()->linkedOutputs());
}

bool BlockDatabase::writeBlockIndex(BC::Common::BlockIndex *index, std::pair<uint32_t, uint32_t> linkedPosition, uint32_t linkedOutputsSize)
{
  assert(index->blockStored() && !index->indexStored());
  index->LinkedOutputsFileNo = linkedPosition.first;
  index->LinkedOutputsFileOffset = linkedPosition.second;
  index->LinkedOutputsSerializedSize = linkedOutputsSize;

  SmallStream<1024> data;
  BTC::serialize(data, *index);
  uint32_t serializedSize = static_cast<uint32_t>(data.sizeOf());
  std::pair<uint32_t, uint32_t> position;
  return IndexStorage_.append2(&serializedSize, sizeof(serializedSize), data.data(), serializedSize, position);
}

bool BlockDatabase::writeBlock(BC::Common::BlockIndex *index, bool *needFlush, const void *linkedOutputs, uint32_t linkedOutputsSize)
{
  if (index->indexStored())
    return true;

  std::pair<uint32_t, uint32_t> position;
  BC::Common::CIndexCacheObject *serialized = index->Serialized.get();
  bool blockStored = index->blockStored();

  if (!blockStored) {
    // Skip blocks loaded from disk
    uint32_t prefix[2] = { Magic_, index->SerializedBlockSize };
    if (!BlockStorage_.append2(prefix, sizeof(prefix), serialized->blockData().data(), static_cast<uint32_t>(serialized->blockData().size()), position))
      return false;
    index->FileNo = position.first;
    index->FileOffset = position.second;
  }

  uint32_t serializedSize;
  SmallStream<1024> data;
  if (!linkedOutputs) {
    serializeLinkedOutputs(index, data);
    linkedOutputs = data.data();
    linkedOutputsSize = static_cast<uint32_t>(data.sizeOf());
  }
  serializedSize = linkedOutputsSize;
  if (!LinkedOutputsStorage_.append2(&serializedSize, sizeof(serializedSize), const_cast<void*>(linkedOutputs), linkedOutputsSize, position))
    return false;

  index->LinkedOutputsFileNo = position.first;
  index->LinkedOutputsFileOffset = position.second;
  index->LinkedOutputsSerializedSize = serializedSize;
  data.reset();
  BTC::serialize(data, *index);
  serializedSize = static_cast<uint32_t>(data.sizeOf());
  if (!IndexStorage_.append2(&serializedSize, sizeof(serializedSize), data.data(), static_cast<uint32_t>(data.sizeOf()), position))
    return false;

  if ((!blockStored && BlockStorage_.bufferEmpty()) || LinkedOutputsStorage_.bufferEmpty() || IndexStorage_.bufferEmpty())
    *needFlush = true;

  return true;
}


BlockSearcher::BlockSearcher(BlockDatabase &blockDb, std::function<void(void*, size_t)> handler, std::function<void()> errorHandler) :
  BlockDb_(blockDb), Handler_(handler), ErrorHandler_(errorHandler)
{
  blocksDirectory = blockDb.blocksDir();
}

BlockSearcher::~BlockSearcher()
{
  fetchPending();
}

BC::Common::BlockIndex *BlockSearcher::add(BlockInMemoryIndex &blockIndex, const BC::Proto::BlockHashTy &hash)
{
  auto It = blockIndex.blockIndex().find(hash);
  if (It != blockIndex.blockIndex().end()) {
    return add(It->second);
  } else {
    return nullptr;
  }
}

BC::Common::BlockIndex *BlockSearcher::add(BC::Common::BlockIndex *index)
{
  if (!index->hasFlags(BFDataDone))
    return nullptr;

  intrusive_ptr<BC::Common::CIndexCacheObject> serializedPtr(index->Serialized);
  if (const BC::Common::CIndexCacheObject *serialized = serializedPtr.get()) {
    fetchPending();
    fileNo = std::numeric_limits<uint32_t>::max();
    Handler_(serialized->blockData().data(), serialized->blockData().size());
  } else if (index->FileNo != std::numeric_limits<uint32_t>::max() &&
             index->FileOffset != std::numeric_limits<uint32_t>::max() &&
             index->SerializedBlockSize != std::numeric_limits<uint32_t>::max()) {

    if (fileNo == std::numeric_limits<uint32_t>::max()) {
      fileNo = index->FileNo;
      fileOffsetBegin = index->FileOffset;
      fileOffsetCurrent = fileOffsetBegin + index->SerializedBlockSize + 8;
    } else if (fileNo == index->FileNo && fileOffsetCurrent == index->FileOffset) {
      fileOffsetCurrent = index->FileOffset + index->SerializedBlockSize + 8;
    } else {
      fetchPending();
      fileNo = index->FileNo;
      fileOffsetBegin = index->FileOffset;
      fileOffsetCurrent = fileOffsetBegin + index->SerializedBlockSize + 8;
    }

    ExpectedBlockSizes_.push_back(index->SerializedBlockSize);
  } else {
    return nullptr;
  }

  return index;
}

void BlockSearcher::fetchPending()
{
  stream.reset();
  uint32_t size = fileOffsetCurrent - fileOffsetBegin;
  if (fileNo != std::numeric_limits<uint32_t>::max() && size && !BlockDb_.blockReader().read(fileNo, fileOffsetBegin, stream.reserve(size), size)) {
    LOG_F(ERROR, "Can't read data from %s (offset = %u, size = %u)", BlockDb_.blockReader().getFilePath(fileNo).c_str(), fileOffsetBegin, size);
    ErrorHandler_();
  }

  stream.seekSet(0);
  unsigned expectedIndex = 0;
  while (stream.remaining()) {
    uint32_t magic;
    uint32_t blockSize;
    BTC::unserialize(stream, magic);
    BTC::unserialize(stream, blockSize);
    void *data = stream.seek<uint8_t>(blockSize);
    if (magic != BlockDb_.magic() || stream.eof()) {
      char fileName[64];
      snprintf(fileName, sizeof(fileName), "blk%05u.dat", fileNo);
      std::filesystem::path path = blocksDirectory / fileName;
      LOG_F(ERROR, "Invalid block data in file %s", pathToUtf8(path).c_str());
      ErrorHandler_();
      return;
    }

    if (blockSize != ExpectedBlockSizes_[expectedIndex]) {
      char fileName[64];
      snprintf(fileName, sizeof(fileName), "blk%05u.dat", fileNo);
      std::filesystem::path path = blocksDirectory / fileName;
      LOG_F(ERROR, "Invalid block data in file %s: mismatch block size in index(%u) and data file(%u)", pathToUtf8(path).c_str(), ExpectedBlockSizes_[expectedIndex], blockSize);
      ErrorHandler_();
      return;
    }

    expectedIndex++;
    Handler_(data, blockSize);
  }

  ExpectedBlockSizes_.clear();
}

// One read per contiguous run: the walk and the block database are both in chain order, so a
// whole batch is usually one or two reads
CReplayReader::CReplayReader(BlockDatabase &blockDb,
                               BC::Common::ChainParams &chainParams,
                               CAllocationInfo &allocationInfo,
                               BC::Common::BlockIndex *first,
                               size_t batchSizeLimit,
                               size_t batchBlocksLimit,
                               unsigned waveThreads) :
  BlockDb_(blockDb),
  ChainParams_(chainParams),
  AllocationInfo_(allocationInfo),
  Cursor_(first),
  BatchSizeLimit_(batchSizeLimit),
  BatchBlocksLimit_(batchBlocksLimit)
{
  if (!waveThreads)
    waveThreads = std::thread::hardware_concurrency() ? std::thread::hardware_concurrency() : 2;
  Runner_.start(waveThreads > 1 ? waveThreads - 1 : 0);
}

bool CReplayReader::readRecords(LinearDataStorage &storage, const std::vector<CRecord> &records, void *destination)
{
  uint8_t *out = static_cast<uint8_t*>(destination);
  size_t i = 0;

  while (i < records.size()) {
    uint32_t size = records[i].Size;
    size_t j = i + 1;
    while (j < records.size() &&
           records[j].FileNo == records[i].FileNo &&
           records[j].Offset == records[i].Offset + size) {
      size += records[j].Size;
      j++;
    }

    if (!storage.read(records[i].FileNo, records[i].Offset, out, size)) {
      LOG_F(ERROR,
            "Can't read data from %s (offset = %u, size = %u)",
            storage.getFilePath(records[i].FileNo).c_str(),
            records[i].Offset,
            size);
      return false;
    }

    out += size;
    i = j;
  }

  return true;
}

std::unique_ptr<CSegment> CReplayReader::next()
{
  if (Failed_)
    return nullptr;

  Indexes_.clear();
  BlockRecords_.clear();
  LinkedOutputsRecords_.clear();
  size_t blockBytes = 0;
  size_t linkedOutputsBytes = 0;
  size_t rawBytes = 0;

  for (; Cursor_; Cursor_ = Cursor_->Next) {
    BC::Common::BlockIndex *index = Cursor_;
    if (!index->blockStored() || !index->indexStored()) {
      LOG_F(ERROR,
            "Block %s (%u) is on the chain but not in the block database",
            index->Header.GetHash().getHexLE().c_str(),
            index->Height);
      Failed_ = true;
      return nullptr;
    }

    // Records are read whole, with their <magic>:4 <size>:4 (blocks) and <size>:4 (linked
    // outputs) prefixes, so that neighbours stay contiguous
    const uint32_t blockRecord = index->SerializedBlockSize + 8;
    const uint32_t linkedOutputsRecord = index->LinkedOutputsSerializedSize + 4;

    // Cut before the block that would overflow the batch, never after it
    if (!BlockRecords_.empty() &&
        (rawBytes + index->SerializedBlockSize > BatchSizeLimit_ ||
         BlockRecords_.size() >= BatchBlocksLimit_))
      break;

    BlockRecords_.push_back(CRecord{index->FileNo, index->FileOffset, blockRecord});
    LinkedOutputsRecords_.push_back(CRecord{index->LinkedOutputsFileNo, index->LinkedOutputsFileOffset, linkedOutputsRecord});
    Indexes_.push_back(index);
    blockBytes += blockRecord;
    linkedOutputsBytes += linkedOutputsRecord;
    rawBytes += index->SerializedBlockSize;
  }

  if (Indexes_.empty())
    return nullptr;

  std::unique_ptr<uint8_t[]> blockBlob(new uint8_t[blockBytes]);
  std::unique_ptr<uint8_t[]> linkedOutputsBlob(new uint8_t[linkedOutputsBytes]);
  if (!readRecords(BlockDb_.blockReader(), BlockRecords_, blockBlob.get()) ||
      !readRecords(BlockDb_.linkedOutputsReader(), LinkedOutputsRecords_, linkedOutputsBlob.get())) {
    Failed_ = true;
    return nullptr;
  }

  struct CStoredView {
    const void *BlockData;
    const void *LinkedOutputsData;
    uint32_t BlockSize;
    uint32_t LinkedOutputsSize;
  };

  auto segment = std::make_unique<CSegment>();
  segment->Size = rawBytes;
  segment->Blocks.resize(Indexes_.size());
  std::vector<CStoredView> views(Indexes_.size());
  uint8_t *blockData = blockBlob.get();
  uint8_t *linkedOutputsData = linkedOutputsBlob.get();

  for (size_t i = 0; i < Indexes_.size(); i++) {
    BC::Common::BlockIndex *index = Indexes_[i];
    CSegment::CObject &entry = segment->Blocks[i];
    entry.Index = index;

    uint32_t magic = 0;
    uint32_t blockSize = 0;
    uint32_t linkedOutputsSize = 0;
    {
      xmstream stream(blockData, 8);
      BTC::unserialize(stream, magic);
      BTC::unserialize(stream, blockSize);
    }
    {
      xmstream stream(linkedOutputsData, 4);
      BTC::unserialize(stream, linkedOutputsSize);
    }

    // What the index says the record is must be what the record says it is
    if (magic != BlockDb_.magic() ||
        blockSize != index->SerializedBlockSize ||
        linkedOutputsSize != index->LinkedOutputsSerializedSize) {
      LOG_F(ERROR,
            "Stored block %s (%u) does not match its index entry",
            index->Header.GetHash().getHexLE().c_str(),
            index->Height);
      Failed_ = true;
      return nullptr;
    }

    views[i] = CStoredView{blockData + 8, linkedOutputsData + 4, blockSize, linkedOutputsSize};
    blockData += blockSize + 8;
    linkedOutputsData += linkedOutputsSize + 4;
  }

  std::atomic<bool> decodeFailed = false;
  Runner_.run(segment->Blocks.size(), [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; i++) {
      CSegment::CObject &entry = segment->Blocks[i];
      const CStoredView &view = views[i];
      entry.Object = objectFromStoredBytes(entry.Index,
                                           ChainParams_,
                                           view.BlockData,
                                           view.BlockSize,
                                           view.LinkedOutputsData,
                                           view.LinkedOutputsSize,
                                           &AllocationInfo_);
      if (!entry.Object.get()) {
        LOG_F(ERROR,
              "Can't rebuild stored block %s (%u), block database is damaged",
              entry.Index->Header.GetHash().getHexLE().c_str(),
              entry.Index->Height);
        decodeFailed.store(true, std::memory_order_relaxed);
      }
    }
  });

  if (decodeFailed.load(std::memory_order_relaxed)) {
    Failed_ = true;
    return nullptr;
  }

  Indexes_.clear();
  return segment;
}

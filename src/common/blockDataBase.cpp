// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "blockDataBase.h"
#include "BC/script.h"
#include "db/storage.h"
#include "db/sync.h"
#include "common/file.h"
#include "common/fopen.h"
#include "common/parallelRunner.h"
#include "common/utxoBatchValidation.h"
#include "common/smallStream.h"
#include "common/utils.h"
#include <asyncio/asyncio.h>
#include <p2putils/coreTypes.h>
#include <p2putils/xmstream.h>
#include "loguru.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <limits>
#include <optional>
#include <type_traits>
#include <deque>
#include <future>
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

namespace {

CScriptCheckStats ScriptCheckStats;

// A block's share of a script wave: its transactions take [First, First + Vtx.size())
struct CScriptTarget {
  const BC::Common::BlockIndex *Index;
  const BC::Proto::CBlock *Block;
  const BC::Proto::CBlockLinkedOutputs *LinkedOutputs;
  const BC::Proto::CBlockValidationData *ValidationData;
  bool Signatures;
  size_t First;
};

}

const CScriptCheckStats &scriptCheckStats()
{
  return ScriptCheckStats;
}

// A block is handed to its coin in parts. A verdict needs the linked outputs alone, nothing of
// the chain state. The wave is the connect's critical path: it takes the pool first
bool checkSegmentScripts(const CSegment &segment,
                         const BC::Common::ChainParams &chainParams,
                         CParallelRunner &runner,
                         EScriptCheck scriptCheck,
                         size_t *failedAt)
{
  std::vector<CScriptTarget> targets;
  targets.reserve(segment.Blocks.size());
  size_t count = 0;
  for (const CSegment::CObject &entry: segment.Blocks) {
    BC::Common::CIndexCacheObject *object = entry.Object.get();
    // A block already in our files went through this node before, or through the node the files
    // come from: its signatures are taken on trust unless every block is checked in full
    const bool signatures = scriptCheck == EScriptCheck::All || !entry.Index->blockStored();
    targets.push_back({entry.Index, object->block(), &object->linkedOutputs(), &object->validationDataConst(), signatures, count});
    count += object->block()->Vtx.size();
  }

  std::atomic<size_t> firstFailed = targets.size();
  runner.run(count, [&targets, &chainParams, &firstFailed](size_t begin, size_t end) {
    CScriptCheckResult result;
    size_t pos = std::upper_bound(targets.begin(), targets.end(), begin,
                                  [](size_t value, const CScriptTarget &target) { return value < target.First; }) - targets.begin() - 1;
    // Nothing above an invalid block connects
    for (; pos < targets.size() && targets[pos].First < end && pos <= firstFailed.load(std::memory_order_relaxed); pos++) {
      const CScriptTarget &target = targets[pos];
      const size_t firstTx = std::max(begin, target.First) - target.First;
      const size_t lastTx = std::min(end, target.First + target.Block->Vtx.size()) - target.First;
      if (BC::Common::checkBlockScripts(*target.Index, *target.Block, *target.LinkedOutputs, chainParams, firstTx, lastTx, target.Signatures, result))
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
  }, true);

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

intrusive_ptr<BC::Common::CIndexCacheObject> objectByIndexChecked(BC::Common::BlockIndex *index,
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

// Disconnects the chain down to the last block it shares with the path to target; that block
// becomes the best one. Returns the blocks that lead from it up to target, in chain order
static std::vector<BC::Common::BlockIndex*> disconnectTo(BC::Common::BlockIndex *target,
                                                         BC::Common::ChainParams &chainParams,
                                                         BlockInMemoryIndex &blockIndex,
                                                         BC::DB::Storage &storage)
{
  std::vector<BC::Common::BlockIndex*> path;
  BC::Common::BlockIndex *chain = blockIndex.best();
  BC::Common::BlockIndex *branch = target;
  // The higher side steps down until both stand on one block
  while (chain != branch) {
    if (branch->Height > chain->Height) {
      path.push_back(branch);
      branch = branch->Prev;
    } else {
      auto object = objectByIndexChecked(chain, chainParams, storage.blockDb());
      DisconnectBlock(blockIndex, *object.get()->block(), object.get()->linkedOutputs(), object.get()->validationData(), storage, chain, false);
      chain = chain->Prev;
    }
  }

  blockIndex.setBest(chain);
  std::reverse(path.begin(), path.end());
  return path;
}

// The block that failed and the blocks of the segment above it, its descendants, are invalid.
// The segment keeps them: it is dropped whole, and the pipeline knows it by its last block
void markInvalidFrom(CSegment &segment, size_t failed, const char *reason)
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

bool connectSegment(BlockInMemoryIndex &blockIndex,
                    BC::Common::ChainParams &chainParams,
                    BC::DB::Storage &storage,
                    CParallelRunner &runner,
                    CSegment &segment,
                    EScriptCheck scriptCheck)
{
  BC::Common::BlockIndex *head = segment.Blocks.front().Index;

  // The chain may stand elsewhere than when the segment was cut. It comes down to the last block
  // it shares with the path to the segment; the blocks that lead from there to the segment
  // connect as a segment of their own, the same way - their parent is the best block by then
  if (head->Prev != blockIndex.best()) {
    CSegment below;
    for (BC::Common::BlockIndex *index: disconnectTo(head->Prev, chainParams, blockIndex, storage)) {
      below.Blocks.emplace_back();
      below.Blocks.back().Index = index;
    }

    if (!below.Blocks.empty()) {
      below.Layout = makeLinkLayout();
      if (!prepareSegment(chainParams, storage, runner, below) ||
          !connectSegment(blockIndex, chainParams, storage, runner, below, scriptCheck)) {
        markInvalidFrom(segment, 0, "has no valid chain under it");
        return false;
      }
    }
  }

  // Only now does the database hold the state the segment was built on
  BC::DB::CUtxoSegmentRecords *utxoChanges = nullptr;
  if (!linkSegment(blockIndex, chainParams, storage, runner, segment, scriptCheck, utxoChanges))
    return false;

  // The segment reaches the databases as one batch - the same unit it was prepared and judged
  // as. The index bookkeeping stays per block and goes first: it is what makes these blocks the
  // chain the databases are about to be told about
  std::vector<BC::DB::CBlockRef> batch;
  batch.reserve(segment.Blocks.size());
  for (CSegment::CObject &entry: segment.Blocks) {
    BC::Common::CIndexCacheObject *object = entry.Object.get();
    markConnected(entry.Index, blockIndex);
    batch.push_back(BC::DB::CBlockRef{entry.Index, object->block(), &object->linkedOutputs(), &object->validationData()});
  }

  storage.connect(batch, *utxoChanges, runner);
  blockIndex.setBest(segment.Blocks.back().Index);
  return true;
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

// The work a block adds to the chain. A coin whose work depends on the blocks before it (DigiByte
// weighs a block against the other algorithms) declares the overload taking the index, set up to
// Prev and Height; the rest weigh the header alone
template<typename Index>
static UInt<256> blockProof(const Index &index, const BC::Common::ChainParams &chainParams)
{
  if constexpr (requires { BC::Common::GetBlockProof(index, chainParams); })
    return BC::Common::GetBlockProof(index, chainParams);
  else
    return BC::Common::GetBlockProof(index.Header, chainParams);
}

// Each event has one owner; concurrent header/data builders publish disjoint Ready bits.
static void buildChain(BC::Common::ChainParams &chainParams,
                       CBlockPipeline &pipeline,
                       BC::Common::BlockIndex *index,
                       uint32_t initialEvents)
{
  if (!initialEvents)
    return;

  // Headers handled ahead of their parent wait in its successors, and the one that readies the parent
  // builds them all here: millions of them after a fast producer. The pipeline gets the best block
  // as the walk goes, or the blocks already downloaded wait for the whole walk and fill the cache
  constexpr size_t WalkEventsPerSubmit = 4096;
  constexpr uint32_t readyMask = BFHeaderReady | BFDataReady;
  std::deque<std::pair<BC::Common::BlockIndex*, uint32_t>> queue{{index, initialEvents}};
  BC::Common::BlockIndex *best = nullptr;
  BC::Common::BlockIndex *submitted = nullptr;
  size_t walked = 0;
  while (!queue.empty()) {
    if (++walked % WalkEventsPerSubmit == 0 && best != submitted) {
      pipeline.submit(best);
      submitted = best;
    }

    const auto [current, events] = queue.front();
    queue.pop_front();
    uint32_t ready = 0;

    if (events & CEBuildHeader) {
      auto *prev = current->Prev;
      current->Height = prev->Height + 1;
      current->ChainWork = prev->ChainWork + blockProof(*current, chainParams);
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

  if (best != submitted)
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


// A block file in memory with its records found
struct CBlockFile {
  CLoadedFile File;
  std::string Path;
  std::vector<BlockPosition> Positions;
  // False past the last file of the chain
  bool Exists = false;
  bool Valid = false;
  // Every block of it was in the index before the run: not read at all
  bool Known = false;
};

// The records of a file the index already has, by offset
using CKnownRecords = std::vector<BlockPosition>;

static std::vector<CKnownRecords> knownRecords(BlockInMemoryIndex &blockIndex)
{
  std::vector<CKnownRecords> files;
  for (const auto &entry: blockIndex.blockIndex()) {
    const BC::Common::BlockIndex *index = entry.second;
    if (!index->indexStored() || !index->blockStored())
      continue;
    if (index->FileNo >= files.size())
      files.resize(index->FileNo + 1);
    files[index->FileNo].push_back(BlockPosition{index->FileOffset, index->SerializedBlockSize});
  }
  for (CKnownRecords &records: files)
    std::sort(records.begin(), records.end(), [](const BlockPosition &l, const BlockPosition &r) { return l.Offset < r.Offset; });
  return files;
}

// The known records lie one after another from the start, and there is no record after them
static bool wholeFileKnown(const std::filesystem::path &path, const CKnownRecords &known)
{
  uint64_t end = 0;
  for (const BlockPosition &record: known) {
    if (record.Offset != end)
      return false;
    end += sizeof(CBlockFileRecord) + record.Size;
  }

  std::unique_ptr<FILE, std::function<void(FILE*)>> hFile(fopen_path(path, "rb"), [](FILE *f) { fclose(f); });
  CBlockFileRecord next = {};
  if (!end || !hFile || fseek(hFile.get(), static_cast<long>(end), SEEK_SET) != 0)
    return false;
  return fread(&next, 1, sizeof(next), hFile.get()) == 0 || !next.Size;
}

static void loadBlockFile(const std::filesystem::path &path, uint32_t magic, CBlockFile &file)
{
  file.Valid = false;
  file.Exists = std::filesystem::exists(path);
  if (!file.Exists)
    return;

  file.Path = pathToUtf8(path);
  LOG_F(INFO, "Loading block file %s ...", file.Path.c_str());
  if (!file.File.load(path)) {
    LOG_F(ERROR, "Can't read block file %s", file.Path.c_str());
    return;
  }

  // The pass is serial by nature: a record is found only through the one before it. It reads the
  // record headers alone, not the blocks
  const uint8_t *fileData = file.File.data();
  const size_t fileSize = file.File.size();
  file.Positions.clear();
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

    if (remaining < sizeof(header) || xletoh(header.Magic) != magic || !header.Size ||
        header.Size > remaining - sizeof(header)) {
      LOG_F(ERROR, "Can't parse block file %s (invalid record at %zu)", file.Path.c_str(), offset);
      return;
    }

    file.Positions.push_back(BlockPosition{static_cast<uint32_t>(offset), header.Size});
    offset += sizeof(header) + header.Size;
  }

  file.Valid = true;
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

    // The checks a block answers for itself run here, off the preparation thread. A block that
    // fails goes on without the mark: the preparation repeats the check and gives the verdict
    {
      BC::Proto::CBlockValidationData &validationData = object.get()->validationData();
      std::string error;
      BC::Common::initializeValidationContext(*block, validationData);
      validationData.OwnChecksPassed = BC::Common::checkBlockStandalone(*block, validationData, chainParams, error);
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
             CBlockPipeline &pipeline,
             const std::atomic<bool> &interrupted)
{
  size_t totalBlockCount = 0;
  uint64_t totalBytesRead = 0;
  const auto startTime = std::chrono::steady_clock::now();
  const unsigned hardwareThreads = std::thread::hardware_concurrency() ? std::thread::hardware_concurrency() : 2;

  // One pool for the whole run: a fresh pool per block file costs more than the decode of a
  // small file, and there are thousands of files. At a low priority: the decode runs ahead of
  // the pipeline, whose waves are the critical path and want the same processors
  CParallelRunner runner;
  runner.start(hardwareThreads > 1 ? hardwareThreads - 1 : 0, true);

  // Two files in memory: while the pool decodes one, the disk reads the next and its records
  // are found. The disk and the serial pass this way take no time of the pool
  CBlockFile files[2];
  const std::vector<CKnownRecords> known = knownRecords(blockIndex);
  auto loadFile = [&](uint32_t fileNo) {
    char fileName[64];
    snprintf(fileName, sizeof(fileName), "blk%05u.dat", fileNo);
    CBlockFile &file = files[fileNo % 2];
    file.Known = fileNo < known.size() && wholeFileKnown(blockPath / fileName, known[fileNo]);
    if (file.Known) {
      file.Exists = true;
      file.Valid = true;
      return;
    }

    loadBlockFile(blockPath / fileName, chainParams.magic, file);
    if (file.Exists && file.Valid && fileNo < known.size()) {
      std::erase_if(file.Positions, [&](const BlockPosition &position) {
        return std::binary_search(known[fileNo].begin(), known[fileNo].end(), position,
                                  [](const BlockPosition &l, const BlockPosition &r) { return l.Offset < r.Offset; });
      });
    }
  };

  storage.holdCompaction();
  pipeline.setMode(EBlockPipelineMode::Sync);
  loadFile(0);
  uint32_t knownFiles = 0;
  for (uint32_t fileNo = 0; files[fileNo % 2].Exists; fileNo++) {
    const CBlockFile &file = files[fileNo % 2];
    if (!file.Valid)
      return false;
    if (interrupted.load(std::memory_order_relaxed)) {
      LOG_F(INFO, "Reindex is interrupted at block file %u", fileNo);
      break;
    }
    if (file.Known) {
      knownFiles++;
      loadFile(fileNo + 1);
      continue;
    }
    if (knownFiles) {
      LOG_F(INFO, "%u block files are in the index already", knownFiles);
      knownFiles = 0;
    }
    std::future<void> nextFile = std::async(std::launch::async, loadFile, fileNo + 1);

    while (pipeline.throttled())
      std::this_thread::sleep_for(std::chrono::milliseconds(1));

    std::atomic<bool> decodeFailed = false;
    runner.run(file.Positions.size(), [&](size_t begin, size_t end) {
      if (!processBlockRange(blockIndex, chainParams, storage, pipeline, file.File.data(), file.Positions.data() + begin, end - begin, fileNo))
        decodeFailed.store(true, std::memory_order_relaxed);
    }, false, 1);
    nextFile.wait();

    if (decodeFailed.load(std::memory_order_relaxed)) {
      LOG_F(ERROR, "Can't parse block file %s (invalid block structure)", file.Path.c_str());
      return false;
    }
    LOG_F(INFO,
          "%u blocks decoded from %s; cache: %.3lfM best: [%u]%s",
          static_cast<unsigned>(file.Positions.size()),
          file.Path.c_str(),
          storage.cache().size() / 1048576.0f,
          blockIndex.best()->Height,
          blockIndex.best()->Header.GetHash().getHexLE().c_str());

    totalBlockCount += file.Positions.size();
    totalBytesRead += file.File.size();
  }

  // Leaving the sync mode cuts the only deliberately short segment: the final tail.
  pipeline.setMode(EBlockPipelineMode::Live);
  pipeline.waitAll();
  storage.drain();

  BC::Common::BlockIndex *best = blockIndex.best();
  LOG_F(INFO, "%zu blocks loaded from disk", totalBlockCount);
  LOG_F(INFO, "Best block is %s (%u)", best->Header.GetHash().getHexLE().c_str(), best->Height);

  // The indexes and the compaction belong to the end of the chain
  if (interrupted.load(std::memory_order_relaxed))
    return true;

  // The same end the replay has, inside the measure below
  if (!BC::DB::dbFinishSync(storage, true))
    return false;

  const double elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - startTime).count() / 1000.0;
  const double megabytes = totalBytesRead / 1048576.0;
  LOG_F(INFO, "Reindex speed: %.2lf MB/s (%.1lf MB in %.1lf seconds)",
        elapsed > 0.0 ? megabytes / elapsed : 0.0, megabytes, elapsed);
  LOG_F(INFO, "Scripts: %llu inputs, %llu signatures verified, %llu inputs taken unchecked",
        static_cast<unsigned long long>(ScriptCheckStats.Inputs.load(std::memory_order_relaxed)),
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
    } else if (fileNo == index->FileNo && fileOffsetCurrent == index->FileOffset &&
               fileOffsetCurrent + index->SerializedBlockSize + 8 - fileOffsetBegin <= MaxIoSize) {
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
  BatchBlocksLimit_(batchBlocksLimit),
  BlockFiles_(blockDb.blockReader()),
  LinkedOutputsFiles_(blockDb.linkedOutputsReader())
{
  if (!waveThreads)
    waveThreads = std::thread::hardware_concurrency() ? std::thread::hardware_concurrency() : 2;
  Runner_.start(waveThreads > 1 ? waveThreads - 1 : 0);
}

void CReplayReader::CStoredFiles::startBatch()
{
  for (auto &file: Files_)
    file->Needed = false;
}

void CReplayReader::CStoredFiles::need(uint32_t fileNo)
{
  for (auto &file: Files_) {
    if (file->Loaded && file->FileNo == fileNo) {
      file->Needed = true;
      return;
    }
  }
  if (std::find(Wanted_.begin(), Wanted_.end(), fileNo) == Wanted_.end())
    Wanted_.push_back(fileNo);
}

void CReplayReader::CStoredFiles::collect(std::vector<CStoredFile*> &toLoad)
{
  // Only now: until every block of the batch has spoken, a file in memory may still be needed
  for (auto &file: Files_) {
    if (!file->Needed)
      file->Loaded = false;
  }

  for (uint32_t fileNo: Wanted_) {
    CStoredFile *place = nullptr;
    for (auto &file: Files_) {
      if (!file->Needed) {
        place = file.get();
        break;
      }
    }
    if (!place)
      place = Files_.emplace_back(new CStoredFile).get();
    place->FileNo = fileNo;
    place->Needed = true;
    place->Path = Storage_.getFilePath(fileNo);
    toLoad.push_back(place);
  }
  Wanted_.clear();
}

const uint8_t *CReplayReader::CStoredFiles::record(uint32_t fileNo, uint32_t offset, uint32_t size) const
{
  for (const auto &file: Files_) {
    if (file->Loaded && file->FileNo == fileNo)
      return static_cast<uint64_t>(offset) + size <= file->Bytes.size() ? file->Bytes.data() + offset : nullptr;
  }
  return nullptr;
}

std::unique_ptr<CSegment> CReplayReader::next()
{
  if (Failed_)
    return nullptr;

  Indexes_.clear();
  BlockFiles_.startBatch();
  LinkedOutputsFiles_.startBatch();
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

    // Cut before the block that would overflow the batch, never after it
    if (!Indexes_.empty() &&
        (rawBytes + index->SerializedBlockSize > BatchSizeLimit_ ||
         Indexes_.size() >= BatchBlocksLimit_))
      break;

    Indexes_.push_back(index);
    BlockFiles_.need(index->FileNo);
    LinkedOutputsFiles_.need(index->LinkedOutputsFileNo);
    rawBytes += index->SerializedBlockSize;
  }

  if (Indexes_.empty())
    return nullptr;

  // The disk reads the files of both storages side by side
  ToLoad_.clear();
  BlockFiles_.collect(ToLoad_);
  LinkedOutputsFiles_.collect(ToLoad_);
  Runner_.run(ToLoad_.size(), [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; i++)
      ToLoad_[i]->Loaded = ToLoad_[i]->Bytes.load(ToLoad_[i]->Path);
  }, false, 1);
  for (const CStoredFile *file: ToLoad_) {
    if (!file->Loaded) {
      LOG_F(ERROR, "Can't read data from %s", pathToUtf8(file->Path).c_str());
      Failed_ = true;
      return nullptr;
    }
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

  for (size_t i = 0; i < Indexes_.size(); i++) {
    BC::Common::BlockIndex *index = Indexes_[i];
    CSegment::CObject &entry = segment->Blocks[i];
    entry.Index = index;

    // A record lies with its prefix: <magic>:4 <size>:4 for a block, <size>:4 for linked outputs
    const uint8_t *blockRecord = BlockFiles_.record(index->FileNo, index->FileOffset, index->SerializedBlockSize + 8);
    const uint8_t *linkedOutputsRecord = LinkedOutputsFiles_.record(index->LinkedOutputsFileNo,
                                                                    index->LinkedOutputsFileOffset,
                                                                    index->LinkedOutputsSerializedSize + 4);
    CBlockFileRecord header = {};
    uint32_t linkedOutputsSize = 0;
    if (blockRecord && linkedOutputsRecord) {
      memcpy(&header, blockRecord, sizeof(header));
      memcpy(&linkedOutputsSize, linkedOutputsRecord, sizeof(linkedOutputsSize));
    }

    // What the index says the record is must be what the record says it is
    if (!blockRecord || !linkedOutputsRecord ||
        xletoh(header.Magic) != BlockDb_.magic() ||
        xletoh(header.Size) != index->SerializedBlockSize ||
        xletoh(linkedOutputsSize) != index->LinkedOutputsSerializedSize) {
      LOG_F(ERROR,
            "Stored block %s (%u) does not match its index entry",
            index->Header.GetHash().getHexLE().c_str(),
            index->Height);
      Failed_ = true;
      return nullptr;
    }

    views[i] = CStoredView{blockRecord + 8, linkedOutputsRecord + 4, index->SerializedBlockSize, index->LinkedOutputsSerializedSize};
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

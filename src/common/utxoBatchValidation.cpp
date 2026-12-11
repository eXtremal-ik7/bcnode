// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "utxoBatchValidation.h"
#include "BC/script.h"
#include "dbengine/keyHash.h"
#include "db/storage.h"
#include "common/parallelRunner.h"
#include "common/shardLists.h"
#include "common/smallStream.h"
#include "loguru.hpp"
#include "thirdparty/ankerl/unordered_dense.h"
#include <algorithm>

// The linking of a segment: which coin every input spends. A transaction and the inputs that
// spend its outputs go to one shard - the shard of its txid - in chain order, so a shard replays
// the serial walk with a table of its own. Double spends, BIP30 repeats and the block to cut at come
// out of that order. The preparation lays the segment out by shards and stops there: what cannot
// be finished without the chain state is not started, a part of it done early is work done twice.
// The connect links: the utxo database holds the state right before the segment then, so a coin
// older than the segment is looked up on the spot. A pair inside the segment never gets into its
// utxo layer, which holds only because the segment connects as one operation
namespace {
// Link shards in all: the table of a shard stays in the second level cache of its thread
constexpr size_t LinkShardsNum = 1024;
// CLinkOutput::Spender of an output no input of the segment spends
constexpr uint32_t LinkUnspent = 0x7FFFFFFFu;
// Headers checked in one call: a multiple of the width a multi-way hash takes
constexpr size_t CheckWorkGroup = 64;
// Parts the layout of a segment is cut into. The layout is bound by memory, so more parts cost
// more processor time than they save: just enough to keep the preparation ahead of the connect
constexpr size_t LayoutParts = 4;

// An input or a transaction of the segment in its shard: the shard of the txid, which is the
// transaction's own or the one the input spends. The txid stays where the block keeps it
struct CLinkItem {
  const BC::Proto::TxHashTy *Txid;
  union {
    // An input: its slot in the linked outputs of its block, where the record of its coin goes
    xvector<uint8_t> *LinkedOutput;
    // A transaction: itself
    const BC::Proto::CTransaction *Tx;
  };
  // An input: the output of Txid it spends. A transaction: how many outputs it has
  uint32_t Index;
  // In chain order: the number of the input, or of the first output of the transaction
  uint32_t Number : 31;
  uint32_t IsInput : 1;
  // A transaction: the coin word its first output is created with, and that of the rest
  uint32_t MetaFirst;
  uint32_t MetaRest;
};

// Where the coin an input spends is, relative to the segment
enum class ECoinLocation : uint32_t {
  // Nowhere: no such coin, or an earlier input of the segment has taken it
  NotFound = 0,
  // Inside: an output of a transaction of the segment
  Internal,
  // Outside: in the utxo database; the lookup has put the record in the input's slot
  External
};

// What the linking found for an input, by its number
struct CLinkInput {
  // The transaction whose output it spends, of an internal coin
  const BC::Proto::CTransaction *Parent;
  // The coin word of its coin
  uint32_t Meta;
  ECoinLocation Location;
};

// An output by its number
struct CLinkOutput {
  // The number of the input that spends it, or LinkUnspent
  uint32_t Spender : 31;
  // On a transaction's first output: the transaction violates BIP30
  uint32_t BIP30Violation : 1;
};

// Where the inputs and outputs of a block start in the numbering; the next entry (a sentinel
// after the last block) closes its ranges
struct CLinkBlock {
  uint32_t FirstInput;
  uint32_t FirstOutput;
};

struct CLinkTxidHash {
  uint64_t operator()(const BC::Proto::TxHashTy *txid) const noexcept { return dbengine::hashOutpoint(txid->begin(), 0).H1; }
};

struct CLinkTxidEqual {
  bool operator()(const BC::Proto::TxHashTy *l, const BC::Proto::TxHashTy *r) const noexcept { return *l == *r; }
};

struct CLinkOutpointHash {
  uint64_t operator()(const CLinkItem *item) const noexcept { return dbengine::hashOutpoint(item->Txid->begin(), item->Index).H1; }
};

struct CLinkOutpointEqual {
  bool operator()(const CLinkItem *l, const CLinkItem *r) const noexcept {
    return l->Index == r->Index && *l->Txid == *r->Txid;
  }
};

// The transactions of a shard walked so far, by txid: the latest one of a repeated txid
using CLinkTxTable = ankerl::unordered_dense::map<const BC::Proto::TxHashTy*, const CLinkItem*, CLinkTxidHash, CLinkTxidEqual>;
// The coins older than the segment that the inputs of a shard have taken, each named by the input
using CLinkCoinSet = ankerl::unordered_dense::set<const CLinkItem*, CLinkOutpointHash, CLinkOutpointEqual>;

// The block an output of the segment is in
inline size_t blockOfOutput(const std::vector<CLinkBlock> &blocks, uint32_t number)
{
  return std::upper_bound(blocks.begin(), blocks.end(), number,
                          [](uint32_t value, const CLinkBlock &block) { return value < block.FirstOutput; }) - blocks.begin() - 1;
}

// A wave helper pays the proof of work of the blocks it takes; the context is per thread and
// lives as long as the pool does
BC::Common::CheckConsensusCtx &waveConsensusCtx()
{
  static thread_local BC::Common::CheckConsensusCtx ctx;
  static thread_local bool initialized = false;
  if (!initialized) {
    BC::Common::checkConsensusInitialize(ctx);
    initialized = true;
  }

  return ctx;
}

// Linked outputs keep what the coin was created with: the restored mark is a fact about the
// database at lookup time, and the same block must link to the same bytes on every node
uint32_t linkedMeta(uint32_t meta)
{
  return meta & ~static_cast<uint32_t>(BC::DB::EUtxoRestored);
}

// The first block that failed its checks, or the size of the segment when none did
size_t firstInvalidBlock(const CSegment &segment)
{
  size_t blockIdx = 0;
  while (blockIdx < segment.Blocks.size() && segment.Blocks[blockIdx].Valid)
    blockIdx++;
  return blockIdx;
}

// Everything a block answers for itself; heights are already published by the index, so the
// contextual check is paid here too
bool checkSegmentBlock(BC::Common::ChainParams &chainParams, CSegment::CObject &entry)
{
  BC::Common::BlockIndex *index = entry.Index;
  BC::Common::CIndexCacheObject *object = entry.Object.get();
  BC::Proto::CBlock *block = object->block();
  BC::Proto::CBlockValidationData &validationData = object->validationData();
  BC::Proto::CBlockLinkedOutputs &linkedOutputs = object->linkedOutputs();

  std::string error;
  if (!validationData.OwnChecksPassed) {
    BC::Common::initializeValidationContext(*block, validationData);
    if (!BC::Common::checkBlockStandalone(*block, validationData, chainParams, error)) {
      LOG_F(WARNING, "block %s check failed, error: %s", block->Header.GetHash().getHexLE().c_str(), error.c_str());
      return false;
    }
    validationData.OwnChecksPassed = true;
  }

  if (!BC::Common::checkBlockContextual(*index, *block, validationData, linkedOutputs, chainParams, error)) {
    LOG_F(ERROR,
          "Block %s (%u) contextual check failed, error: %s",
          index->Header.GetHash().getHexLE().c_str(),
          index->Height,
          error.c_str());
    return false;
  }

  // Built already when the block was prepared before, or loaded with its links
  if (linkedOutputs.Tx.empty())
    linkedOutputs.build(*block, sizeof(BC::Script::CUnspentOutputInfo));
  return true;
}
}

struct CLinkLayout {
  std::vector<CLinkBlock> Blocks;
  // By link shard: its inputs and transactions in chain order
  CShardLists<CLinkItem> Items;
  // By input number
  std::vector<CLinkInput> Inputs;
  // By output number
  std::vector<CLinkOutput> Outputs;
  // By link shard: what the segment changes in the utxo database
  BC::DB::CUtxoSegmentRecords UtxoChanges;
};

void CLinkLayoutDeleter::operator()(CLinkLayout *layout) const { delete layout; }
CLinkLayoutPtr makeLinkLayout() { return CLinkLayoutPtr(new CLinkLayout); }

bool prepareSegment(BC::Common::ChainParams &chainParams,
                    BC::DB::Storage &storage,
                    CParallelRunner &runner,
                    CSegment &segment)
{
  if (segment.Blocks.empty())
    return false;

  const size_t blocksCount = segment.Blocks.size();
  const size_t shardsNum = LinkShardsNum;

  CLinkLayout &layout = *segment.Layout;
  std::vector<CLinkBlock> &blocks = layout.Blocks;
  std::vector<CLinkInput> &inputs = layout.Inputs;
  std::vector<CLinkOutput> &outputs = layout.Outputs;

  // Prepared whole or not at all: a failing block cuts the chain there, and segments cut after
  // this one continue a chain that will not happen. The caller takes them all back - the rejected
  // block is invalid now, so the next cut stops before it and the good part comes back

  // ---------------------------------------------------------------------------------------------
  // Stage 1, parallel by block: proof of work. The check needs only the header and costs the same
  // for every block; headers go in groups a multi-way hash can take
  // ---------------------------------------------------------------------------------------------
  runner.run(blocksCount, [&segment, &chainParams](size_t begin, size_t end) {
    BC::Common::CheckConsensusCtx &ccCtx = waveConsensusCtx();
    const BC::Proto::CBlockHeader *headers[CheckWorkGroup];
    size_t positions[CheckWorkGroup];
    bool results[CheckWorkGroup];
    size_t num = 0;

    auto verify = [&]() {
      BC::Common::checkConsensusMulti(headers, num, ccCtx, chainParams, results);
      for (size_t i = 0; i < num; i++) {
        if (results[i])
          segment.Blocks[positions[i]].Index->Flags.fetch_or(BFWorkChecked, std::memory_order_release);
        else
          segment.Blocks[positions[i]].Valid = false;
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

  if (const size_t failed = firstInvalidBlock(segment); failed < blocksCount) {
    markInvalidFrom(segment, failed, "fails its proof of work");
    return false;
  }

  // ---------------------------------------------------------------------------------------------
  // Stage 2, parallel by block: the object of every block, the checks it answers for itself and
  // how many inputs and outputs it has
  // ---------------------------------------------------------------------------------------------
  blocks.resize(blocksCount + 1);
  runner.run(blocksCount, [&](size_t firstBlockIdx, size_t lastBlockIdx) {
    for (size_t blockIdx = firstBlockIdx; blockIdx < lastBlockIdx; blockIdx++) {
      CSegment::CObject &entry = segment.Blocks[blockIdx];
      intrusive_ptr<BC::Common::CIndexCacheObject> object(entry.Index->Serialized);
      if (!object.get()) {
        // Written to disk by an earlier connect and asked for again by a reorg
        object = objectByIndexChecked(entry.Index, chainParams, storage.blockDb());
        entry.Index->Serialized.reset(object.get());
      }
      entry.Relay = object.get()->relay();
      entry.Object = object;
      entry.Valid = checkSegmentBlock(chainParams, entry);

      // Counts here, made into starts by the next stage. The linked outputs hold a coin word per
      // input
      uint32_t outputsNum = 0;
      for (const BC::Proto::CTransaction &tx: object.get()->block()->Vtx)
        outputsNum += static_cast<uint32_t>(tx.TxOut.size());
      blocks[blockIdx + 1].FirstInput = static_cast<uint32_t>(object.get()->linkedOutputs().Meta.size());
      blocks[blockIdx + 1].FirstOutput = outputsNum;

      // What the block holds has changed size: the block cache is told
      object.get()->reaccount();
    }
  }, false, 1);

  if (const size_t failed = firstInvalidBlock(segment); failed < blocksCount) {
    markInvalidFrom(segment, failed, "rejected by its own checks");
    return false;
  }

  // ---------------------------------------------------------------------------------------------
  // Stage 3, sequential: the numbers of the inputs and of the outputs, in chain order, and the
  // parts of the layout - runs of blocks with about the same number of inputs and outputs
  // ---------------------------------------------------------------------------------------------
  blocks[0] = CLinkBlock{0, 0};
  for (size_t blockIdx = 0; blockIdx < blocksCount; blockIdx++) {
    blocks[blockIdx + 1].FirstInput += blocks[blockIdx].FirstInput;
    blocks[blockIdx + 1].FirstOutput += blocks[blockIdx].FirstOutput;
  }
  inputs.resize(blocks[blocksCount].FirstInput);
  outputs.assign(blocks[blocksCount].FirstOutput, CLinkOutput{LinkUnspent, 0});

  const size_t partsNum = std::min(LayoutParts, blocksCount);
  size_t partFirstBlock[LayoutParts + 1];
  const uint64_t itemsNum = static_cast<uint64_t>(inputs.size()) + outputs.size();
  for (size_t part = 0; part < partsNum; part++) {
    const uint64_t itemsBefore = itemsNum * part / partsNum;
    partFirstBlock[part] = std::partition_point(blocks.begin(), blocks.begin() + blocksCount, [itemsBefore](const CLinkBlock &block) {
      return static_cast<uint64_t>(block.FirstInput) + block.FirstOutput < itemsBefore;
    }) - blocks.begin();
  }
  partFirstBlock[partsNum] = blocksCount;

  // ---------------------------------------------------------------------------------------------
  // Stage 4, parallel by part: every input and every transaction to the shard of its txid, in
  // chain order - the inputs of a transaction before the transaction, it cannot spend its own
  // outputs. One item stands for all the outputs of a transaction: they share the txid, so the
  // shard too
  // ---------------------------------------------------------------------------------------------
  layout.Items.reset(partsNum, shardsNum);
  runner.run(partsNum, [&](size_t firstPart, size_t lastPart) {
    for (size_t part = firstPart; part < lastPart; part++) {
      for (size_t blockIdx = partFirstBlock[part]; blockIdx < partFirstBlock[part + 1]; blockIdx++) {
        const CSegment::CObject &entry = segment.Blocks[blockIdx];
        const BC::Proto::CBlock &block = *entry.Object.get()->block();
        const BC::Proto::CBlockValidationData &validationData = entry.Object.get()->validationDataConst();
        BC::Proto::CBlockLinkedOutputs &linkedOutputs = entry.Object.get()->linkedOutputs();
        const uint32_t height = entry.Index->Height;
        uint32_t inputNumber = blocks[blockIdx].FirstInput;
        uint32_t outputNumber = blocks[blockIdx].FirstOutput;

        for (size_t txIdx = 0; txIdx < block.Vtx.size(); txIdx++) {
          const BC::Proto::CTransaction &tx = block.Vtx[txIdx];
          CLinkItem item = {};
          // The coinbase spends nothing
          if (txIdx) {
            item.IsInput = true;
            for (size_t txinIdx = 0; txinIdx < tx.TxIn.size(); txinIdx++) {
              item.Txid = &tx.TxIn[txinIdx].PreviousOutputHash;
              item.LinkedOutput = &linkedOutputs.Tx[txIdx].TxIn[txinIdx];
              item.Index = tx.TxIn[txinIdx].PreviousOutputIndex;
              item.Number = inputNumber++;
              layout.Items.push(part, BC::DB::UTXODb::segmentChangesShard(*item.Txid, shardsNum), item);
            }
          }

          item.IsInput = false;
          item.Txid = &validationData.TxIds[txIdx];
          item.Tx = &tx;
          item.Index = static_cast<uint32_t>(tx.TxOut.size());
          item.Number = outputNumber;
          // The flags tell the first output from the rest and no more (utxoCreationFlags)
          item.MetaFirst = BC::DB::utxoMeta(height, BC::DB::utxoCreationFlags(tx, txIdx, 0));
          item.MetaRest = BC::DB::utxoMeta(height, BC::DB::utxoCreationFlags(tx, txIdx, 1));
          layout.Items.push(part, BC::DB::UTXODb::segmentChangesShard(*item.Txid, shardsNum), item);
          outputNumber += item.Index;
        }
        assert(inputNumber == blocks[blockIdx + 1].FirstInput);
        assert(outputNumber == blocks[blockIdx + 1].FirstOutput);
      }
    }
  }, false, 1);

  return true;
}

bool linkSegment(BlockInMemoryIndex &blockIndex,
                 BC::Common::ChainParams &chainParams,
                 BC::DB::Storage &storage,
                 CParallelRunner &runner,
                 CSegment &segment,
                 EScriptCheck scriptCheck,
                 BC::DB::CUtxoSegmentRecords *&utxoChanges)
{
  const size_t blocksCount = segment.Blocks.size();
  const BC::DB::UTXODb &utxodb = storage.utxodb();

  CLinkLayout &layout = *segment.Layout;
  const std::vector<CLinkBlock> &blocks = layout.Blocks;
  std::vector<CLinkInput> &inputs = layout.Inputs;
  std::vector<CLinkOutput> &outputs = layout.Outputs;
  const size_t shardsNum = layout.Items.shardsNum();

  // The connect is the critical path: every wave here takes the pool first

  // ---------------------------------------------------------------------------------------------
  // Stage 1, parallel by shard: a shard replays the serial walk over its transactions and the
  // inputs that spend them. An input that finds no transaction of the segment asks the utxo
  // database, which holds the state right before the segment. What a shard writes goes by the
  // numbers of its own inputs and outputs, which no other shard has. Its outpoints are final
  // then, so its changes of the utxo database follow
  // ---------------------------------------------------------------------------------------------
  layout.UtxoChanges.Shards.resize(shardsNum);

  runner.run(shardsNum, [&](size_t firstShardIdx, size_t lastShardIdx) {
    static thread_local CLinkTxTable transactions;
    static thread_local CLinkCoinSet utxoCoins;
    for (size_t shardIdx = firstShardIdx; shardIdx < lastShardIdx; shardIdx++) {
      transactions.clear();
      utxoCoins.clear();
      layout.Items.forEach(shardIdx, [&](const CLinkItem &item) {
        if (item.IsInput) {
          CLinkInput &input = inputs[item.Number];
          input.Location = ECoinLocation::NotFound;
          auto parent = transactions.find(item.Txid);
          if (parent != transactions.end()) {
            // An output of the segment, unless the transaction has none such or an earlier
            // input has taken it
            const CLinkItem &tx = *parent->second;
            if (item.Index < tx.Index && outputs[tx.Number + item.Index].Spender == LinkUnspent) {
              outputs[tx.Number + item.Index].Spender = item.Number;
              input.Parent = tx.Tx;
              input.Meta = item.Index ? tx.MetaRest : tx.MetaFirst;
              input.Location = ECoinLocation::Internal;
            }
          } else if (utxoCoins.insert(&item).second) {
            // The coin is in the utxo database or nowhere; a second spend of it finds the first
            if (utxodb.query(*item.Txid, item.Index, *item.LinkedOutput, input.Meta))
              input.Location = ECoinLocation::External;
          }
        } else {
          auto [slot, isNew] = transactions.try_emplace(item.Txid, &item);
          if (isNew)
            return;

          // The same txid again (BIP30): legal only while every output of the earlier copy is
          // gone at the start of this block, as Core checks it, or for a pinned coinbase repeat
          // that overwrites it. Either way the newer transaction is the one a later spend takes
          const CLinkItem &earlier = *slot->second;
          const size_t blockIdx = blockOfOutput(blocks, item.Number);
          for (uint32_t index = 0; index < earlier.Index; index++) {
            const uint32_t spender = outputs[earlier.Number + index].Spender;
            const bool unspent = spender == LinkUnspent ||
                                 (spender >= blocks[blockIdx].FirstInput && spender < blocks[blockIdx + 1].FirstInput);
            if (unspent && !segment.Blocks[blockIdx].Object.get()->validationDataConst().CoinbaseRepeat)
              outputs[item.Number].BIP30Violation = true;
          }
          slot->second = &item;
        }
      });


      // What the shard changes in the utxo database: the spends of older coins as erases, the
      // outputs that outlive the segment as puts
      BC::DB::CUtxoSegmentRecords::CShard &changes = layout.UtxoChanges.Shards[shardIdx];
      changes.clear();
      layout.Items.forEach(shardIdx, [&](const CLinkItem &item) {
        if (item.IsInput) {
          if (inputs[item.Number].Location == ECoinLocation::External)
            changes.erase(*item.Txid, item.Index);
          return;
        }

        // A coinbase below BIP34 may repeat an earlier one and land on its live coin
        bool mayRepeat = false;
        if (BC::DB::utxoMetaFlags(item.MetaFirst) & BC::DB::EUtxoCoinbase) {
          const BC::Proto::CBlockValidationData &validationData =
            segment.Blocks[blockOfOutput(blocks, item.Number)].Object.get()->validationDataConst();
          mayRepeat = validationData.CoinbaseRepeat || validationData.CoinbaseMayRepeat;
        }

        for (uint32_t index = 0; index < item.Index; index++) {
          if (outputs[item.Number + index].Spender == LinkUnspent)
            changes.put(*item.Txid, *item.Tx, index, index ? item.MetaRest : item.MetaFirst, mayRepeat);
        }
      });
    }
  }, true, 1);

  // ---------------------------------------------------------------------------------------------
  // Stage 2, parallel by block: what the shards found, taken to the block - the records of the
  // coins its inputs spend and the verdict. A coin created inside the segment has no record yet:
  // it is made here from the output, straight into the slot of the input that spends it
  // ---------------------------------------------------------------------------------------------
  // The block at a height on the chain under a block of the segment, for BIP68: the segment
  // itself, below it the best chain, which ends at its parent
  const BC::Common::BlockIndex *head = segment.Blocks.front().Index;
  const std::function<const BC::Common::BlockIndex*(uint32_t)> ancestorAt = [&](uint32_t height) -> const BC::Common::BlockIndex* {
    return height >= head->Height ? segment.Blocks[height - head->Height].Index : blockIndex.indexByHeight(height);
  };

  runner.run(blocksCount, [&](size_t firstBlockIdx, size_t lastBlockIdx) {
    SmallStream<1024> record;
    for (size_t blockIdx = firstBlockIdx; blockIdx < lastBlockIdx; blockIdx++) {
      CSegment::CObject &entry = segment.Blocks[blockIdx];
      BC::Common::CIndexCacheObject *object = entry.Object.get();
      const BC::Proto::CBlock &block = *object->block();
      BC::Proto::CBlockLinkedOutputs &linkedOutputs = object->linkedOutputs();
      const CLinkBlock &linkBlock = blocks[blockIdx];
      const CLinkBlock &nextBlock = blocks[blockIdx + 1];

      // The log gets the first thing the block may not do
      bool valid = true;
      auto refuse = [&](const char *side, size_t ordinal, const char *reason) {
        if (valid) {
          LOG_F(ERROR,
                "Block %s (%u): %s %zu %s",
                entry.Index->Header.GetHash().getHexLE().c_str(),
                entry.Index->Height,
                side,
                ordinal,
                reason);
        }
        valid = false;
      };

      for (uint32_t number = linkBlock.FirstOutput; number < nextBlock.FirstOutput; number++) {
        if (outputs[number].BIP30Violation)
          refuse("output", number - linkBlock.FirstOutput, "repeats a transaction whose earlier copy is not spent");
      }

      // Its inputs, in the order the layout numbered them
      size_t inOrdinal = 0;
      for (size_t txIdx = 1; txIdx < block.Vtx.size(); txIdx++) {
        const BC::Proto::CTransaction &tx = block.Vtx[txIdx];
        xvector<xvector<uint8_t>> &linkedTx = linkedOutputs.Tx[txIdx].TxIn;
        for (size_t txinIdx = 0; txinIdx < linkedTx.size(); txinIdx++, inOrdinal++) {
          const CLinkInput &input = inputs[linkBlock.FirstInput + inOrdinal];
          if (input.Location == ECoinLocation::NotFound) {
            refuse("input", inOrdinal, "spends a coin that is not there");
            continue;
          }

          uint32_t meta;
          if (input.Location == ECoinLocation::External) {
            meta = linkedMeta(input.Meta);
          } else {
            record.reset();
            if (!BC::Script::appendOutputData(*input.Parent, tx.TxIn[txinIdx].PreviousOutputIndex, record)) {
              refuse("input", inOrdinal, "spends an output that is no coin");
              continue;
            }

            linkedTx[txinIdx].resize(record.offsetOf());
            memcpy(linkedTx[txinIdx].begin(), record.data(), record.offsetOf());
            meta = input.Meta;
          }

          linkedOutputs.Meta[inOrdinal] = meta;
        }
      }
      assert(inOrdinal == nextBlock.FirstInput - linkBlock.FirstInput);

      // Every spent coin known now: the rules of the chain state - maturity, locks, the money
      std::string error;
      if (valid && !BC::Common::checkBlockChainstate(*entry.Index, block, object->validationDataConst(), linkedOutputs, ancestorAt, chainParams, error)) {
        LOG_F(ERROR,
              "Block %s (%u) chainstate check failed, error: %s",
              entry.Index->Header.GetHash().getHexLE().c_str(),
              entry.Index->Height,
              error.c_str());
        valid = false;
      }

      entry.Valid = valid;
      // What the block holds has changed size: the block cache is told
      object->reaccount();
    }
  }, true, 1);

  // ---------------------------------------------------------------------------------------------
  // Stage 3, sequential: the verdict of the linking
  // ---------------------------------------------------------------------------------------------
  if (const size_t failed = firstInvalidBlock(segment); failed < blocksCount) {
    markInvalidFrom(segment, failed, "fails its chainstate checks");
    return false;
  }

  // ---------------------------------------------------------------------------------------------
  // Stage 4, parallel by transaction: the scripts. Every spent output is known by now
  // ---------------------------------------------------------------------------------------------
  if (scriptCheck != EScriptCheck::Off) {
    size_t failedAt = 0;
    if (!checkSegmentScripts(segment, chainParams, runner, scriptCheck, &failedAt)) {
      markInvalidFrom(segment, failedAt, "fails its scripts");
      return false;
    }
  }

  utxoChanges = &layout.UtxoChanges;
  return true;
}

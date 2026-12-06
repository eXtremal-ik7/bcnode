// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "BC/bc.h"
#include "common/blockPipeline.h"
#include "common/linearDataStorage.h"
#include "dbengine/swmrarray.h"
#include <tbb/concurrent_unordered_map.h>
#include <filesystem>
#include <functional>
#include <memory>

struct BCNodeContext;
struct asyncBase;
struct aioUserEvent;

namespace BC {
namespace DB {
class Storage;
}
}

class BlockInMemoryIndex;
class BlockDatabase;

BC::Common::BlockIndex *rebaseChain(BC::Common::BlockIndex *newBest,
                                    BC::Common::BlockIndex *previousBest,
                                    std::vector<BC::Common::BlockIndex*> &forDisconnect);

// Does not wait for a concurrent writer. Read Header/Prev only after BFHeaderDone.
// Does not check PoW; pass workChecked only if the caller has already verified it.
// The best of the blocks the header makes ready goes to the pipeline
BC::Common::BlockIndex *addHeader(BlockInMemoryIndex &blockIndex,
                                 BC::Common::ChainParams &chainParams,
                                 CBlockPipeline &pipeline,
                                 const BC::Proto::CBlockHeader &header,
                                 bool workChecked = false);

enum class EBlockDataResult {
  Accepted,
  Duplicate,
  Invalid
};

// Publish a decoded block. The index owns a reference to object after Accepted; file coordinates
// are present for disk blocks and absent for network blocks. Accepted need not mean HeaderDone:
// a concurrent header writer will finish publication without making this caller wait.
// The best of the blocks it makes ready goes to the pipeline
EBlockDataResult addBlock(BlockInMemoryIndex &blockIndex,
                         BC::Common::ChainParams &chainParams,
                         CBlockPipeline &pipeline,
                         const intrusive_ptr<BC::Common::CIndexCacheObject> &object,
                         uint32_t fileNo,
                         uint32_t fileOffset,
                         BC::Common::BlockIndex **accepted);

// Rare path after a rejected candidate: find the strongest fully data-reachable branch with no
// invalid ancestor.
BC::Common::BlockIndex *bestReadyBlock(BlockInMemoryIndex &blockIndex);

// The segment linker's buffers, kept by the preparation thread from one segment to the next: the sizes
// repeat, and fresh memory of that size is paid for in page faults
struct CLinkScratch;
struct CLinkScratchDeleter { void operator()(CLinkScratch *scratch) const; };
using CLinkScratchPtr = std::unique_ptr<CLinkScratch, CLinkScratchDeleter>;
CLinkScratchPtr makeLinkScratch();

// Everything a segment needs before the chain state matters: proof of work, standalone and
// contextual checks in parallel waves, then the linking of its inputs - what a block of the
// segment answers for itself, what an earlier block of the segment answers, and what only the
// state right before the segment can answer (the residual list, tried in the utxo cache). Then
// the scripts of every transaction whose spent outputs are all known. A block that fails is
// marked invalid with the blocks of the segment above it, and the segment fails whole
bool prepareSegment(BC::Common::ChainParams &chainParams,
                    BC::DB::Storage &storage,
                    CParallelRunner &runner,
                    CLinkScratch &linkScratch,
                    CSegment &segment,
                    bool prefetch,
                    EScriptCheck scriptCheck);

// Connect of a prepared segment: rebase if needed, the existence wave over the residual inputs,
// the script wave over the transactions the preparation left, then apply block by block. Every
// verdict is made before the first block lands - a segment reaches the chain whole or not at
// all. On failure the block the chain stops at is marked invalid, as in the preparation
bool connectSegment(BlockInMemoryIndex &blockIndex,
                    BC::Common::ChainParams &chainParams,
                    BC::DB::Storage &storage,
                    CParallelRunner &runner,
                    CSegment &segment,
                    EScriptCheck scriptCheck);

// A segment that will not connect: what its preparation left in the blocks holds only for this
// segment connecting whole, so a later connect of them starts clean
void discardSegment(CSegment &segment);

// What the script checks of blocks went through since the start; relaxed counters
struct CScriptCheckStats {
  std::atomic<uint64_t> Inputs = 0;
  std::atomic<uint64_t> Signatures = 0;
  std::atomic<uint64_t> Unchecked = 0;
  // Inputs whose scripts waited for the connect: the preparation did not know every output their
  // transaction spends
  std::atomic<uint64_t> AtConnect = 0;
};

const CScriptCheckStats &scriptCheckStats();

bool loadingBlockIndex(BlockInMemoryIndex &blockIndex,
                       const std::filesystem::path &blockPath,
                       const std::filesystem::path &indexPath);

bool reindex(BlockInMemoryIndex &blockIndex,
             const std::filesystem::path &blockPath,
             BC::Common::ChainParams &chainParams,
             BC::DB::Storage &storage,
             CBlockPipeline &pipeline);


class BlockInMemoryIndex {
public:
  BlockInMemoryIndex() {}

  // A best pointer publishes the complete index record it names (in particular Height and
  // ChainWork). Network and API threads may immediately dereference the returned pointer.
  BC::Common::BlockIndex *best() { return BestIndex_.load(std::memory_order_acquire); }
  BC::Common::BlockIndex *genesis() { return GenesisIndex_; }
  BC::Proto::CBlock &genesisBlock() { return GenesisBlock_; }
  void setBest(BC::Common::BlockIndex *index) { BestIndex_.store(index, std::memory_order_release); }
  void setGenesis(BC::Common::BlockIndex *index, const BC::Proto::CBlock &block) {
    GenesisIndex_ = index;
    GenesisBlock_ = block;
  }

  BC::Common::BlockIndex *indexByHash(const BC::Proto::BlockHashTy &hash) {
    auto It = BlockIndex_.find(hash);
    return It != BlockIndex_.end() ? It->second : nullptr;
  }

  // The best chain by height; any thread
  BC::Common::BlockIndex *indexByHeight(uint32_t height) { return BlockHeightIndex_.get(height); }
  // One writer at a time: the index loader at startup, then the pipeline's connect thread
  void setIndexByHeight(uint32_t height, BC::Common::BlockIndex *index) { BlockHeightIndex_.set(height, index); }

  auto &blockIndex() { return BlockIndex_; }

private:
  tbb::concurrent_unordered_map<BC::Proto::BlockHashTy, BC::Common::BlockIndex*, std::hash<BC::Proto::BlockHashTy>> BlockIndex_;
  CSwmrArray<BC::Common::BlockIndex*> BlockHeightIndex_;
  std::atomic<BC::Common::BlockIndex*> BestIndex_ = nullptr;
  BC::Common::BlockIndex *GenesisIndex_ = nullptr;
  BC::Proto::CBlock GenesisBlock_;
};

class BlockDatabase {
public:
  BlockDatabase() {}
  bool init(const std::filesystem::path &blocksDir,
            const std::filesystem::path &indexDir,
            BC::Common::ChainParams &chainParams);

  const std::filesystem::path &blocksDir() const { return BlocksDir_; }
  const std::filesystem::path &indexDir() const { return IndexDir_; }
  LinearDataStorage &blockReader() { return BlockStorage_; }
  LinearDataStorage &linkedOutputsReader() { return LinkedOutputsStorage_; }

  // linkedOutputs: the block's linked outputs serialized already (serializeLinkedOutputs) by a
  // caller that did a batch of them in parallel; nullptr to have it done here
  bool writeBlock(BC::Common::BlockIndex *index, bool *needFlush, const void *linkedOutputs = nullptr, uint32_t linkedOutputsSize = 0);
  static void serializeLinkedOutputs(const BC::Common::BlockIndex *index, xmstream &out);
  // The two halves of writeBlock for blocks already on the disk, a batch at a time: the linked
  // outputs of the batch as runs of records - each its size, then its bytes - written by the
  // runner, then every block's index entry with the place of its record
  bool writeLinkedRuns(LinearDataStorage::CRun *runs, size_t count, CParallelRunner *runner) { return LinkedOutputsStorage_.appendRuns(runs, count, runner); }
  bool writeBlockIndex(BC::Common::BlockIndex *index, std::pair<uint32_t, uint32_t> linkedPosition, uint32_t linkedOutputsSize);
  bool flush() { return BlockStorage_.flush() && IndexStorage_.flush() && LinkedOutputsStorage_.flush(); }
  uint32_t magic() { return Magic_; }

  // TODO: remove
  LinearDataStorage &indexStorage() { return IndexStorage_; }
  LinearDataStorage &linkedOutputsStorage() { return LinkedOutputsStorage_; }

private:
  LinearDataStorage BlockStorage_;
  LinearDataStorage IndexStorage_;
  LinearDataStorage LinkedOutputsStorage_;
  std::filesystem::path BlocksDir_;
  std::filesystem::path IndexDir_;
  // NOTE: bitcoin core compatibility
  uint32_t Magic_;
};

class BlockSearcher {
private:
  static constexpr unsigned MaxIoSize = 4*1048576;

private:
  BlockDatabase &BlockDb_;
  uint32_t fileNo = std::numeric_limits<uint32_t>::max();
  uint32_t fileOffsetBegin = std::numeric_limits<uint32_t>::max();
  uint32_t fileOffsetCurrent = std::numeric_limits<uint32_t>::max();

  xmstream stream;
  std::filesystem::path blocksDirectory;
  std::function<void(void*, size_t)> Handler_;
  std::function<void()> ErrorHandler_;
  std::vector<uint32_t> ExpectedBlockSizes_;

  void fetchPending();

public:
  BlockSearcher(BlockDatabase &blockDb, std::function<void(void*, size_t)> handler, std::function<void()> errorHandler);
  ~BlockSearcher();
  BC::Common::BlockIndex *add(BC::Common::BlockIndex *index);
  BC::Common::BlockIndex *add(BlockInMemoryIndex &blockIndex, const BC::Proto::BlockHashTy &hash);
};

intrusive_ptr<BC::Common::CIndexCacheObject> objectByIndex(BC::Common::BlockIndex *index,
                                                           BC::Common::ChainParams &chainParams,
                                                           BlockDatabase &blockDb);

// The single definition of what a stored block must become before a database may connect or
// disconnect it: linked outputs and validation data (txids, consensus exemptions) filled in.
// objectByIndex reads the bytes itself, the replay reader brings them from a combined
// read. 'info' accounts the result, null for a block nobody budgets for
intrusive_ptr<BC::Common::CIndexCacheObject> objectFromStoredBytes(BC::Common::BlockIndex *index,
                                                                   BC::Common::ChainParams &chainParams,
                                                                   const void *blockData,
                                                                   size_t blockSize,
                                                                   const void *linkedOutputsData,
                                                                   size_t linkedOutputsSize,
                                                                   CAllocationInfo *info);

// Reads blocks back in chain order for a database that is behind, a batch at a time: a block
// and its linked outputs come from one combined read, then a persistent worker pool decodes the
// whole wave before the batch enters the ordered pipeline stage.
class CReplayReader {
public:
  // batchSizeLimit/batchBlocksLimit cut the batch, same meaning as the segment limits of the
  // pipeline; the disk read stays combined across whatever piece of it is contiguous
  CReplayReader(BlockDatabase &blockDb,
                 BC::Common::ChainParams &chainParams,
                 CAllocationInfo &allocationInfo,
                 BC::Common::BlockIndex *first,
                 size_t batchSizeLimit,
                 size_t batchBlocksLimit,
                 unsigned waveThreads);

  // Null at the end of the chain, and when the block database does not hold what the index
  // says it holds - failed() tells the two apart
  std::unique_ptr<CSegment> next();
  bool failed() const { return Failed_; }

private:
  // One stored record with its prefix: what a single read covers
  struct CRecord {
    uint32_t FileNo;
    uint32_t Offset;
    uint32_t Size;
  };

  static bool readRecords(LinearDataStorage &storage, const std::vector<CRecord> &records, void *destination);

private:
  BlockDatabase &BlockDb_;
  BC::Common::ChainParams &ChainParams_;
  CAllocationInfo &AllocationInfo_;
  CParallelRunner Runner_;
  BC::Common::BlockIndex *Cursor_ = nullptr;
  size_t BatchSizeLimit_ = 0;
  size_t BatchBlocksLimit_ = 0;
  bool Failed_ = false;

  std::vector<BC::Common::BlockIndex*> Indexes_;
  std::vector<CRecord> BlockRecords_;
  std::vector<CRecord> LinkedOutputsRecords_;
};

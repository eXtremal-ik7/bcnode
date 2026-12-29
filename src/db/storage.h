// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "db/utxodb.h"
#include "common/parallelRunner.h"
#include <tbb/concurrent_queue.h>
#include <atomic>
#include <functional>
#include <semaphore>
#include <thread>

struct asyncBase;
struct aioUserEvent;
class BlockDatabase;

namespace BC {
namespace DB {

class Archive;

enum ActionTy {
  Connect = 0,
  Disconnect,
  WriteData,
  Drain,
  FinishSync
};

struct Task {
  ActionTy Type = Connect;
  BC::Common::BlockIndex *Index = nullptr;
  // Last block of the batch the mutator handed over: where the storage thread cuts its own
  bool BatchEnd = false;
  Task() {};
  Task(ActionTy type, BC::Common::BlockIndex *index, bool batchEnd = false) :
    Type(type), Index(index), BatchEnd(batchEnd) {}
};


class Storage {
public:
  ~Storage();
  void init(BlockDatabase &blockDb, BlockInMemoryIndex &blockIndex, BC::Common::ChainParams &chainParams, Archive &archive) {
    BlockDb_ = &blockDb;
    BlockIndex_ = &blockIndex;
    ChainParams_ = &chainParams;
    Archive_ = &archive;
  }

  // Where the node keeps what is no database: mempool.dat
  void setDataDir(const std::filesystem::path &path) { DataDir_ = path; }
  const std::filesystem::path &dataDir() const { return DataDir_; }

  // The start is to go on with an unfinished reindex: the blocks of the index are not all there is
  void setBlockFilesUnread(bool unread) { BlockFilesUnread_ = unread; }
  bool blockFilesUnread() const { return BlockFilesUnread_; }

  bool run(std::function<void()> errorHandler);

  // Both take utxodb here, on the caller's thread, and reach the archive databases
  // through the queue. A connect is a run - a block connected on its own is a batch
  // of one; a disconnect walks a fork down and comes a block at a time
  // utxoChanges: what the batch changes in the utxo database, found by its linking
  void connect(CBlockBatch batch, const CUtxoSegmentRecords &utxoChanges, CParallelRunner &runner);

  void disconnect(BC::Common::BlockIndex *index,
                  const BC::Proto::CBlock &block,
                  const BC::Proto::CBlockLinkedOutputs &linkedOutputs,
                  const BC::Proto::CBlockValidationData &validationData,
                  BlockInMemoryIndex &blockIndex);

  // The storage thread takes what connect and disconnect have queued for the archive databases
  void wakeUp();
  // Returns once the storage thread has applied everything queued before the call
  void drain();

  // Activated on the caller's thread after every utxo connect and disconnect, once the new
  // revision is published: the mempool follows it. Set and cleared while the chain stands still
  void setUtxoEvent(aioUserEvent *event) { UtxoEvent_ = event; }

  BlockDatabase &blockDb() { return *BlockDb_; }
  Archive &archive() { return *Archive_; }
  UTXODb &utxodb() { return UTXODb_; }
  CAllocationInfo &cache() { return BlockCache; }
  void flush();

  // Compaction in the archive databases is off over a sync (reindex, startup catch-up, the first
  // sync of a run from the network): a file written then spans the whole key range, so merging
  // files as they come rewrites a base over and over. What is read all along the sync keeps it on,
  // the utxo database and addrdb with its indexes: over a pile of unmerged files every lookup of
  // an old key goes through all of them
  void holdCompaction();
  // Starts it again and does not wait for it
  void releaseCompaction();
  // The sync from the network is over, once in a run: the storage thread starts the compaction and
  // builds the indexes put off. Blocks that come meanwhile wait in the queue
  void finishSync();

private:
  static void timerCb(aioUserEvent*, void *arg) { static_cast<Storage*>(arg)->onTimer(); }
  static void newTaskCb(aioUserEvent*, void *arg) { static_cast<Storage*>(arg)->onQueuePush(); }

  void onTimer();
  void onQueuePush();
  void applyBatch();

private:
  bool Initialized_ = false;
  std::filesystem::path DataDir_;
  bool BlockFilesUnread_ = false;
  BlockDatabase *BlockDb_ = nullptr;
  BlockInMemoryIndex *BlockIndex_ = nullptr;
  // A block reloaded from disk for a task learns its consensus exemptions from here
  BC::Common::ChainParams *ChainParams_ = nullptr;
  Archive *Archive_ = nullptr;
  asyncBase *Base_ = nullptr;
  aioUserEvent *NewTaskEvent_ = nullptr;
  aioUserEvent *TimerEvent_ = nullptr;
  aioUserEvent *UtxoEvent_ = nullptr;
  std::thread Thread_;
  std::function<void()> ErrorHandler_;
  tbb::concurrent_queue<Task> Queue_;
  std::binary_semaphore Drained_{0};

  // Storage thread only: the connect batch being collected off the queue. The objects hold the
  // parsed block data the refs point into, so both live exactly as long as the batch does
  std::vector<CBlockRef> Batch_;
  std::vector<intrusive_ptr<BC::Common::CIndexCacheObject>> BatchObjects_;
  static constexpr size_t MaxBatchMemory = 1024u << 20;
  size_t BatchMemory_ = 0;

  // Linked outputs take their stored form on this pool, a batch at a time: one thread doing it
  // fell thousands of blocks behind the connects, and the blocks it had not written yet filled
  // the block cache the readers are throttled by
  // A block's record in the stream of the thread that serialized it - its size, then its bytes -
  // and the run of such records it is written to the file with
  struct CLinkedBytes {
    xmstream *Stream;
    size_t Offset;
    uint32_t Size;
    uint32_t Run;
    uint32_t RunOffset;
  };
  CParallelRunner WriteRunner_;
  std::vector<CLinkedBytes> BatchLinked_;
  std::vector<LinearDataStorage::CRun> BatchRuns_;
  uint64_t BatchNo_ = 0;

  std::vector<BC::Common::BlockIndex*> CachedBlocks_;
  std::chrono::time_point<std::chrono::steady_clock> LastFlushTime_ = std::chrono::steady_clock::now();

  CAllocationInfo BlockCache;
  UTXODb UTXODb_;
};

}
}

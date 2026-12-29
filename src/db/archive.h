// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "db/common.h"
#include "db/queries.h"
#include "db/sync.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

class BlockDatabase;

namespace BC {
namespace DB {

class Archive {
public:
  // One batch on its way to every database. The refs belong to the submitter:
  // a worker only reads them and drops Pending when done, so the submitter may
  // reuse the storage once wait() has returned. Segment, when set, is the data
  // behind those refs: each worker owns a share and drops it as it finishes
  struct CConnectTask {
    CBlockBatch Batch;
    BlockInMemoryIndex *BlockIndex = nullptr;
    BlockDatabase *BlockDb = nullptr;
    CSegment *Segment = nullptr;
    uint32_t FirstHeight = 0;
    size_t Pending = 0;   // ConnectMutex_
    // Filled by submit() when a database reads address touches: the touches by block, and the
    // refs that point at them - Batch is these from there on
    std::vector<std::vector<CAddrTouch>> AddrTouches;
    std::vector<CBlockRef> Refs;
  };

  ~Archive();

  bool init(BlockInMemoryIndex &blockIndex,
            BC::Common::ChainParams &chainParams,
            BC::DB::Storage &storage,
            CBlockPipeline &pipeline,
            CParallelRunner &runner,
            const CBlockPipeline::CParams &params,
            const std::filesystem::path &dataDir,
            const std::filesystem::path &utxoPath,
            bool archiveEnabled,
            config4cpp::Configuration *cfg);

  // Removes the databases of the config; txInfoErased: txinfo goes too, and with it every database
  // that refers to transactions by number, enabled or not
  bool purge(config4cpp::Configuration *cfg, std::filesystem::path &dataDir, bool txInfoErased);

  // A coin whose chain state does not end with the utxo set keeps the rest in databases of its
  // own (X::coinDatabases). They are part of the chain, not of the archive's menu: no config
  // turns them off, so the archive is initialized for them even when it is disabled
  static bool hasCoinDatabases();

  // A database by its name, the coin's own included: how the coin reaches what it added
  BaseInterface *database(const std::string &name) const {
    for (const auto &db: AllDb_) {
      if (db->name() == name)
        return db.get();
    }
    return nullptr;
  }

  // The databases are independent over one read-only batch (each writes only
  // its own engine), so the batch fans out to a thread per database. Post and
  // wait: the caller has nothing else to do, and the batch dies with it
  bool connect(CBlockBatch batch, BlockInMemoryIndex &blockIndex, BlockDatabase &blockDb);

  // The same fan-out for a feeder that has work of its own while the databases
  // chew - the catch-up prepares the next batch between these two calls. False when the numbers of
  // the transactions could not be written: no database gets this batch or any after it
  bool submit(CConnectTask &task);
  void wait(CConnectTask &task);
  // The same pair over the archive's own task, for a feeder with one batch in flight
  bool submit(CBlockBatch batch, BlockInMemoryIndex &blockIndex, BlockDatabase &blockDb);
  void wait() { wait(ConnectTask_); }

  // Where a database wakes up: everything below is already in it, so it gets
  // the tail of the batch and nothing else. UINT32_MAX skips it entirely, and
  // zero - the state once everyone is caught up - takes every batch whole
  void setConnectFrom(size_t index, uint32_t height) { ConnectFromHeight_[index] = height; }
  size_t databasesNum() const { return AllDb_.size(); }

  void disconnect(const BC::Common::BlockIndex *index,
                  const BC::Proto::CBlock &block,
                  const BC::Proto::CBlockLinkedOutputs &linkedOutputs,
                  const BC::Proto::CBlockValidationData &validationData,
                  BlockInMemoryIndex &blockIndex,
                  BlockDatabase &blockDb) {
    // The databases stand where the numbers ended, below this block
    if (TxInfoFailed_)
      return;
    for (auto &db: AllDb_)
      db->disconnect(index, block, linkedOutputs, validationData, blockIndex, blockDb);
  }

  void flush() {
    for (auto &db: AllDb_)
      db->flush();
  }

  // What a database put off until it had the data - rank indexes today. In
  // parallel: each one scans only its own shards
  bool finishInitialBuild() {
    std::atomic<bool> ok = true;
    std::vector<std::thread> workers;
    for (auto &db: AllDb_) {
      BC::DB::BaseInterface *base = db.get();
      workers.emplace_back([base, &ok]() {
        if (!base->finishInitialBuild())
          ok = false;
      });
    }
    for (auto &worker: workers)
      worker.join();
    return ok;
  }

  // Databases settle in parallel - each one waits on its own debt, and they
  // share the background pool anyway
  void settle() {
    std::vector<std::thread> workers;
    for (auto &db: AllDb_) {
      BC::DB::BaseInterface *base = db.get();
      workers.emplace_back([base]() { base->flush(); base->settle(); });
    }
    for (auto &worker: workers)
      worker.join();
  }

  void setAutoCompaction(bool enabled) {
    for (auto &db: AllDb_)
      db->setAutoCompaction(enabled);
  }

  // Off by default: a node a few blocks behind must not compact its whole
  // archive at startup. Benchmarks and rescans turn it on to see honest numbers
  bool compactAfterSync() const { return CompactAfterSync_; }

  // Any engine over its admission limit: the pipeline stops taking work while
  // the storage thread keeps draining its queue and the flushers catch up
  bool pipelineFull() const {
    for (const auto &db: AllDb_) {
      if (db->pipelineFull())
        return true;
    }
    return false;
  }

private:
  void startConnectWorkers();
  void connectWorker(size_t slot);
  void connectSlot(size_t slot, CConnectTask &task);
  // What the databases share is built once, before any of them takes the batch
  void buildAddrTouches(CConnectTask &task);
  // Gives numbers to the transactions of the blocks that have none yet and writes their rows
  bool appendTxInfo(const CConnectTask &task);
  // Whether the numbers a database holds are those of txinfo: every block below the first one it
  // needs must have them, and the rows of the last such block must be its own.
  // firstWithoutNumbers: null when every block of the chain has them
  bool checkTxInfo(BaseInterface &db,
                   BC::Common::BlockIndex *firstNeeded,
                   BC::Common::BlockIndex *firstWithoutNumbers,
                   BlockInMemoryIndex &blockIndex,
                   BC::Common::ChainParams &chainParams,
                   BlockDatabase &blockDb);

private:
  std::vector<std::unique_ptr<BC::DB::BaseInterface>> AllDb_;

  // A worker per database, alive from init() to the destructor. Nobody else
  // ever connects: a database is always mutated by the same thread, which is
  // what the engines expect of a single mutator. Everything the storage thread
  // still does itself (disconnect, flush) is ordered after a wait()
  std::vector<std::thread> ConnectWorkers_;
  std::vector<std::deque<CConnectTask*>> ConnectQueues_;
  std::vector<uint32_t> ConnectFromHeight_;
  std::mutex ConnectMutex_;
  std::condition_variable ConnectStartCv_;
  std::condition_variable ConnectDoneCv_;
  bool ConnectStop_ = false;
  bool CompactAfterSync_ = false;

  // The pool of the waves: the common work here and the segment layers of the databases
  CParallelRunner *Runner_ = nullptr;
  bool NeedAddrTouches_ = false;
  bool NeedTxInfo_ = false;
  bool TxInfoFailed_ = false;
  // The task of connect(): kept, so the touches of a batch reuse the memory of the previous one
  CConnectTask ConnectTask_;

public:
  // Handlers
  ITransactionDb *TransactionDb_ = nullptr;
  IAddrHistoryDb *AddrHistoryDb_ = nullptr;
  IAddrDb *AddrDb_ = nullptr;
  ISpentDb *SpentDb_ = nullptr;
  IBlockStatsDb *BlockStatsDb_ = nullptr;
};

}
}

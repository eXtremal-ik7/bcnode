// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "archive.h"
#include "addrdb.h"
#include "addrHistoryDb.h"
#include "blockStatsDb.h"
#include "spentdb.h"
#include "txdb.h"
#include "storage.h"

#include "common/parallelRunner.h"
#include "thirdparty/ankerl/unordered_dense.h"

namespace BC {
namespace DB {

Archive::~Archive()
{
  if (!ConnectWorkers_.empty()) {
    {
      std::lock_guard lock(ConnectMutex_);
      ConnectStop_ = true;
    }
    ConnectStartCv_.notify_all();
    for (std::thread &thread: ConnectWorkers_)
      thread.join();
  }
}

void Archive::startConnectWorkers()
{
  for (size_t i = 0; i < AllDb_.size(); i++)
    ConnectWorkers_.emplace_back([this, i]() { connectWorker(i); });
}

bool Archive::connect(CBlockBatch batch, BlockInMemoryIndex &blockIndex, BlockDatabase &blockDb)
{
  if (batch.empty())
    return true;

  if (!submit(batch, blockIndex, blockDb))
    return false;
  wait();
  return true;
}

bool Archive::submit(CBlockBatch batch, BlockInMemoryIndex &blockIndex, BlockDatabase &blockDb)
{
  CConnectTask &task = ConnectTask_;
  task.Batch = batch;
  task.BlockIndex = &blockIndex;
  task.BlockDb = &blockDb;
  task.FirstHeight = batch.front().Index->Height;
  return submit(task);
}

// The touches of one block, appended in transaction order. An address a transaction meets again
// folds into the touch it already has: the databases count a transaction once per address
static void blockAddrTouches(const CBlockRef &ref, std::vector<CAddrTouch> &touches)
{
  const BC::Proto::CBlock &block = *ref.Block;
  const BC::Proto::CBlockLinkedOutputs &linkedOutputs = *ref.LinkedOutputs;
  const BC::Proto::CBlockValidationData &validationData = *ref.ValidationData;
  if (block.Vtx.empty())
    return;
  assert(linkedOutputs.Tx.size() == block.Vtx.size());

  // The record of an output, made on the spot; none for an output that is not a utxo
  xmstream outputRecord;
  auto outputInfoOf = [&outputRecord](const auto &tx, size_t outIndex) -> const BC::Script::CUnspentOutputInfo* {
    outputRecord.reset();
    return BC::Script::appendOutputData(tx, outIndex, outputRecord) ? outputRecord.data<BC::Script::CUnspentOutputInfo>() : nullptr;
  };

  // A transaction of a few addresses looks its touches through; a big one keeps a map of them
  constexpr size_t LookThrough = 8;
  static thread_local ankerl::unordered_dense::map<BC::Script::CAddress, uint32_t> touchIndex;
  size_t txFirstTouch = 0;
  bool indexed = false;

  auto touchOf = [&](const BC::Script::CAddress &address, uint32_t txIndex) -> CAddrTouch& {
    if (!indexed) {
      for (size_t i = txFirstTouch; i < touches.size(); i++) {
        if (touches[i].Address == address)
          return touches[i];
      }
      if (touches.size() - txFirstTouch == LookThrough) {
        for (size_t i = txFirstTouch; i < touches.size(); i++)
          touchIndex.emplace(touches[i].Address, static_cast<uint32_t>(i));
        indexed = true;
      }
    }
    if (indexed) {
      auto [it, inserted] = touchIndex.try_emplace(address, static_cast<uint32_t>(touches.size()));
      if (!inserted)
        return touches[it->second];
    }

    CAddrTouch &touch = touches.emplace_back();
    touch.Address = address;
    touch.TxIndex = txIndex;
    touch.InCount = 0;
    touch.OutCount = 0;
    touch.Received = BC::Proto::BalanceType{};
    touch.Sent = BC::Proto::BalanceType{};
    return touch;
  };

  auto endTx = [&]() {
    if (indexed)
      touchIndex.clear();
    indexed = false;
    txFirstTouch = touches.size();
  };

  txFirstTouch = touches.size();
  BC::Script::CAddress address;
  for (size_t i = 0; i < block.Vtx.size(); i++) {
    const auto &tx = block.Vtx[i];
    const bool coinbase = i == 0;

    if (!coinbase) {
      const auto &linkedTx = linkedOutputs.Tx[i];
      assert(linkedTx.TxIn.size() == tx.TxIn.size());
      for (size_t j = 0; j < tx.TxIn.size(); j++) {
        const auto &linkedTxin = linkedTx.TxIn[j];
        assert(linkedTxin.size() >= sizeof(BC::Script::CUnspentOutputInfo));
        const BC::Script::CUnspentOutputInfo *outputInfo = (const BC::Script::CUnspentOutputInfo*)linkedTxin.data();
        if (BC::Script::extractAddress(*outputInfo, address)) {
          CAddrTouch &touch = touchOf(address, static_cast<uint32_t>(i));
          touch.Sent += BC::Proto::BalanceType(unsignedAmount(outputInfo->Value));
          touch.InCount++;
        }
      }
    }

    for (size_t j = 0; j < tx.TxOut.size(); j++) {
      const BC::Script::CUnspentOutputInfo *outputInfo = outputInfoOf(tx, j);
      if (outputInfo && BC::Script::extractAddress(*outputInfo, address)) {
        CAddrTouch &touch = touchOf(address, static_cast<uint32_t>(i));
        // A BIP30 repeat replaces the twin's coins with identical ones and only one of the two
        // can ever be spent: the address is touched, the money and the outputs are not counted
        if (!coinbase || !validationData.CoinbaseRepeat) {
          touch.Received += BC::Proto::BalanceType(unsignedAmount(outputInfo->Value));
          touch.OutCount++;
        }
      }
    }

    endTx();
  }
}

void Archive::buildAddrTouches(CConnectTask &task)
{
  const size_t blocksNum = task.Batch.size();
  task.Refs.assign(task.Batch.begin(), task.Batch.end());
  task.AddrTouches.clear();
  task.AddrTouches.resize(blocksNum);

  auto build = [&task](size_t begin, size_t end) {
    for (size_t i = begin; i < end; i++) {
      blockAddrTouches(task.Refs[i], task.AddrTouches[i]);
      task.Refs[i].AddrTouches = task.AddrTouches[i];
    }
  };

  if (Runner_)
    Runner_->run(blocksNum, build, false, 1);
  else
    build(0, blocksNum);
  task.Batch = task.Refs;
}

// The rows of one block, in transaction order
static void blockTxInfo(const CBlockRef &ref, CTxInfo *rows)
{
  const BC::Proto::CBlock &block = *ref.Block;
  const BC::Proto::CBlockLinkedOutputs &linkedOutputs = *ref.LinkedOutputs;
  const BC::Proto::CBlockValidationData &validationData = *ref.ValidationData;
  const size_t txCount = block.Vtx.size();
  assert(validationData.TxIds.size() == txCount);
  assert(linkedOutputs.Tx.size() == txCount);

  // The numbers of the block are given all the same: without its place a transaction reads as
  // corrupted, and the rest of the chain is fine
  const bool layoutKnown = txLayoutMatchesStored(block, validationData.TxLayout, ref.Index->SerializedBlockSize);
  if (!layoutKnown) {
    LOG_F(ERROR,
          "txinfo: transaction layout of block %s does not add up to its stored size",
          ref.Index->Header.GetHash().getHexLE().c_str());
  }

  // The record starts with the number of transactions (CBlockLinkedOutputs::io)
  size_t linkedOffset = BTC::getSerializedVarSizeSize(txCount);
  for (size_t i = 0; i < txCount; i++) {
    CTxInfo &row = rows[i];
    row.Height = ref.Index->Height;
    row.TxIndex = static_cast<uint32_t>(i);
    row.Tx = layoutKnown ? validationData.TxLayout[i] : CDataSpan32{0, 0};
    row.LinkedOutputs.Offset = static_cast<uint32_t>(linkedOffset);
    row.LinkedOutputs.Size = static_cast<uint32_t>(BTC::getSerializedSize(linkedOutputs.Tx[i]));
    row.TxId = validationData.TxIds[i];
    linkedOffset += row.LinkedOutputs.Size;
  }
}

bool Archive::appendTxInfo(const CConnectTask &task)
{
  CTxInfoStorage &txInfo = task.BlockDb->txInfo();

  // A block of a branch the chain has come back to keeps the numbers it had
  std::vector<const CBlockRef*> refs;
  std::vector<CTxInfoBlock> blocks;
  const uint64_t firstTxNum = txInfo.rowsNum();
  uint64_t txNum = firstTxNum;
  for (const CBlockRef &ref: task.Batch) {
    if (ref.Index->FirstTxNum.load(std::memory_order_relaxed) != std::numeric_limits<uint64_t>::max())
      continue;
    refs.push_back(&ref);
    blocks.push_back(CTxInfoBlock{ref.Index->Header.GetHash(), txNum, ref.Block->Vtx.size()});
    txNum += ref.Block->Vtx.size();
  }
  if (refs.empty())
    return true;

  // Raw memory: the pool is the first to touch it
  const size_t rowsNum = txNum - firstTxNum;
  std::unique_ptr<uint8_t[]> memory(new uint8_t[rowsNum * sizeof(CTxInfo)]);
  CTxInfo *rows = reinterpret_cast<CTxInfo*>(memory.get());
  Runner_->run(refs.size(), [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; i++)
      blockTxInfo(*refs[i], rows + (blocks[i].FirstTxNum - firstTxNum));
  }, false, 1);

  if (!txInfo.append(rows, rowsNum, blocks.data(), blocks.size()))
    return false;
  for (size_t i = 0; i < refs.size(); i++)
    // release: who sees the number may read the rows
    refs[i]->Index->FirstTxNum.store(blocks[i].FirstTxNum, std::memory_order_release);
  return true;
}

bool Archive::checkTxInfo(BaseInterface &db,
                          BC::Common::BlockIndex *firstNeeded,
                          BC::Common::BlockIndex *firstWithoutNumbers,
                          BlockInMemoryIndex &blockIndex,
                          BC::Common::ChainParams &chainParams,
                          BlockDatabase &blockDb)
{
  BC::Common::BlockIndex *last = firstNeeded ? firstNeeded->Prev : blockIndex.best();
  if (!last || (last == blockIndex.genesis() && !chainParams.ConnectGenesis))
    return true;

  bool valid = !firstWithoutNumbers || firstWithoutNumbers->Height > last->Height;
  if (valid) {
    auto object = objectByIndex(last, chainParams, blockDb);
    if (!object.get())
      return false;
    const CBlockRef ref{last, object.get()->block(), &object.get()->linkedOutputs(), &object.get()->validationDataConst()};
    const size_t txCount = ref.Block->Vtx.size();
    std::vector<CTxInfo> expected(txCount);
    std::vector<CTxInfo> stored(txCount);
    blockTxInfo(ref, expected.data());
    valid = blockDb.txInfo().read(last->FirstTxNum.load(std::memory_order_relaxed), stored.data(), txCount) &&
            memcmp(expected.data(), stored.data(), txCount * sizeof(CTxInfo)) == 0;
  }

  if (!valid) {
    LOG_F(ERROR,
          "%s does not match txinfo at block %u: delete %s and all of txdb, addrhistorydb and spentdb, they are built again from the blocks",
          db.name().c_str(),
          last->Height,
          pathToUtf8(blockDb.indexDir() / "txinfo").c_str());
  }
  return valid;
}

bool Archive::submit(CConnectTask &task)
{
  // A database must not step over a block whose transactions have no numbers
  if (NeedTxInfo_ && (TxInfoFailed_ || !appendTxInfo(task))) {
    TxInfoFailed_ = true;
    return false;
  }

  if (NeedAddrTouches_)
    buildAddrTouches(task);

  // Before init() started them: same work, this thread doing all of it
  if (ConnectWorkers_.empty()) {
    for (size_t i = 0; i < AllDb_.size(); i++)
      connectSlot(i, task);
    return true;
  }

  {
    std::lock_guard lock(ConnectMutex_);
    task.Pending = AllDb_.size();
    // A share of the data for every worker, taken before they can see the task
    if (task.Segment)
      task.Segment->shareAdd(AllDb_.size());
    for (auto &queue: ConnectQueues_)
      queue.push_back(&task);
  }
  ConnectStartCv_.notify_all();
  return true;
}

void Archive::wait(CConnectTask &task)
{
  std::unique_lock lock(ConnectMutex_);
  ConnectDoneCv_.wait(lock, [&task]() { return task.Pending == 0; });
  // Kept for the next batch, every slot would grow to the largest block it ever had: gigabytes
  task.AddrTouches.clear();
}

// The database's own tail of the batch. Heights inside a batch are contiguous,
// so the wake-up height turns straight into the number of blocks to skip
void Archive::connectSlot(size_t slot, CConnectTask &task)
{
  const uint32_t from = ConnectFromHeight_[slot];
  const size_t skip = from > task.FirstHeight ? from - task.FirstHeight : 0;
  if (skip >= task.Batch.size())
    return;
  AllDb_[slot]->connect(task.Batch.subspan(skip), *task.BlockIndex, *task.BlockDb);
}

void Archive::connectWorker(size_t slot)
{
  loguru::set_thread_name((AllDb_[slot]->name() + ".connect").c_str());

  for (;;) {
    CConnectTask *task = nullptr;
    {
      std::unique_lock lock(ConnectMutex_);
      ConnectStartCv_.wait(lock, [this, slot]() { return ConnectStop_ || !ConnectQueues_[slot].empty(); });
      if (ConnectQueues_[slot].empty())
        return;
      task = ConnectQueues_[slot].front();
      ConnectQueues_[slot].pop_front();
    }

    connectSlot(slot, *task);

    // Done reading the batch: nothing below may touch Batch or Segment again
    if (task->Segment)
      CSegment::shareRelease(task->Segment);

    bool done;
    {
      std::lock_guard lock(ConnectMutex_);
      done = (--task->Pending == 0);
    }
    if (done)
      ConnectDoneCv_.notify_all();
  }
}

template<typename IInterface>
IInterface* setupHandler(config4cpp::Configuration *cfg,
                         const char *name,
                         EInterfaceTy type,
                         const std::unordered_map<std::string, uint32_t> &dbMap,
                         const std::vector<std::unique_ptr<BC::DB::BaseInterface>> &allDb)
{
  const char *handler = cfg->lookupString("archive.queries", name, nullptr);
  if (handler == nullptr)
    return nullptr;

  auto It = dbMap.find(handler);
  if (It == dbMap.end()) {
    LOG_F(ERROR, "Database %s is handler for %s, but it not present", handler, name);
    exit(1);
  }

  IInterface *result = static_cast<IInterface*>(allDb[It->second]->interface(type));
  if (!result) {
    LOG_F(ERROR, "Invalid database for query type %s", name);
    exit(1);
  }

  return result;
}

// The coin's databases, if its X has any: static void coinDatabases(std::vector<std::unique_ptr<BaseInterface>>&)
template<typename T>
concept HasCoinDatabases = requires(std::vector<std::unique_ptr<BaseInterface>> &databases) {
  T::coinDatabases(databases);
};

bool Archive::hasCoinDatabases()
{
  return HasCoinDatabases<BC::X>;
}

// A template, so that the call is dropped for a coin without them
template<typename T = BC::X>
static void addCoinDatabases(std::vector<std::unique_ptr<BaseInterface>> &databases)
{
  if constexpr (HasCoinDatabases<T>)
    T::coinDatabases(databases);
}

bool Archive::init(BlockInMemoryIndex &blockIndex,
                   BC::Common::ChainParams &chainParams,
                   BC::DB::Storage &storage,
                   CBlockPipeline &pipeline,
                   CParallelRunner &runner,
                   const CBlockPipeline::CParams &params,
                   const std::filesystem::path &dataDir,
                   const std::filesystem::path &utxoPath,
                   bool archiveEnabled,
                   config4cpp::Configuration *cfg)
{
  std::unordered_map<std::string, uint32_t> dbIndexMap;
  config4cpp::StringVector enabledDatabases;
  // With the archive disabled only the coin's own databases are here
  if (archiveEnabled)
    cfg->lookupList("archive", "databases", enabledDatabases, config4cpp::StringVector());
  CompactAfterSync_ = cfg->lookupBoolean("archive", "compactAfterSync", false);

  for (int i = 0; i < enabledDatabases.length(); i++) {
    if (!dbIndexMap.insert(std::make_pair(enabledDatabases[i], i)).second) {
      LOG_F(ERROR, "Duplicate database type: %s", enabledDatabases[i]);
      return false;
    }

    if (strcmp(enabledDatabases[i], "addrhistorydb") == 0) {
      AllDb_.emplace_back(new AddrHistoryDb());
    } else if (strcmp(enabledDatabases[i], "addrhistorydb.denorm") == 0) {
      AllDb_.emplace_back(new AddrHistoryDenormDb());
    } else if (strcmp(enabledDatabases[i], "addrdb") == 0) {
      AllDb_.emplace_back(new AddrDb());
    } else if (strcmp(enabledDatabases[i], "txdb") == 0) {
      AllDb_.emplace_back(new TxDb());
    } else if (strcmp(enabledDatabases[i], "spentdb") == 0) {
      AllDb_.emplace_back(new SpentDb());
    } else if (strcmp(enabledDatabases[i], "spentdb.denorm") == 0) {
      AllDb_.emplace_back(new SpentDenormDb());
    } else if (strcmp(enabledDatabases[i], "blockstatsdb") == 0) {
      if (!CBlockFactsOf<BC::Configuration>::Known) {
        LOG_F(ERROR, "blockstatsdb: this coin does not count the money of its blocks yet");
        return false;
      }
      AllDb_.emplace_back(new BlockStatsDb(chainParams));
    } else {
      LOG_F(ERROR, "Unknown database type: %s", enabledDatabases[i]);
      return false;
    }
  }

  // After the configured ones, which keep their indexes for the query routing
  addCoinDatabases(AllDb_);

  // The waves of the archive: the common work here and the segment layers of the databases
  Runner_ = &runner;
  for (const auto &db: AllDb_) {
    db->setSegmentRunner(Runner_);
    NeedAddrTouches_ |= db->needsAddrTouches();
    NeedTxInfo_ |= db->needsTxInfo();
  }

  // Sized before anything can connect; the workers themselves start below
  ConnectQueues_.resize(AllDb_.size());
  ConnectFromHeight_.assign(AllDb_.size(), 0);

  // Route queries
  if (archiveEnabled) {
    TransactionDb_ = setupHandler<ITransactionDb>(cfg, "tx", EIQueryTransaction, dbIndexMap, AllDb_);
    AddrHistoryDb_ = setupHandler<IAddrHistoryDb>(cfg, "addrhistory", EIQueryAddrHistory, dbIndexMap, AllDb_);
    AddrDb_ = setupHandler<IAddrDb>(cfg, "addr", EIQueryAddr, dbIndexMap, AllDb_);
    SpentDb_ = setupHandler<ISpentDb>(cfg, "spent", EIQuerySpent, dbIndexMap, AllDb_);
    // One database answers it: nothing to route
    if (BaseInterface *db = database("blockstatsdb"))
      BlockStatsDb_ = static_cast<IBlockStatsDb*>(db->interface(EIQueryBlockStats));
  }

  BC::Common::BlockIndex *utxoFirstBlock = nullptr;
  std::vector<BC::Common::BlockIndex*> utxoDisconnect;
  std::vector<std::vector<BC::Common::BlockIndex*>> archiveDisconnect;
  std::vector<BC::Common::BlockIndex*> archiveFirstBlocks;
  archiveDisconnect.resize(AllDb_.size());
  archiveFirstBlocks.resize(AllDb_.size());

  // Initialize all databases
  if (!storage.utxodb().initialize(blockIndex, utxoPath, cfg, &utxoFirstBlock, utxoDisconnect))
    return false;
  for (size_t i = 0; i < AllDb_.size(); i++) {
    // Get custom database path from config
    std::string scope = "archive." + AllDb_[i]->name();
    const char *p = cfg->lookupString(scope.c_str(), "path", nullptr);
    std::filesystem::path dbPath = p ? p : dataDir / AllDb_[i]->name();

    if (!AllDb_[i]->initialize(blockIndex, dbPath, cfg, &archiveFirstBlocks[i], archiveDisconnect[i]))
      return false;
  }

  // Blocks that came while nothing needed txinfo have no numbers: the catch-up below starts at the
  // first of them, reading a block once for txinfo and for the databases
  if (NeedTxInfo_) {
    BlockDatabase &blockDb = storage.blockDb();
    if (!blockDb.txInfo().init(blockDb.indexDir() / "txinfo", blockIndex, runner))
      return false;

    BC::Common::BlockIndex *firstWithoutNumbers = chainParams.ConnectGenesis ? blockIndex.genesis() : blockIndex.genesis()->Next;
    while (firstWithoutNumbers && firstWithoutNumbers->FirstTxNum.load(std::memory_order_relaxed) != std::numeric_limits<uint64_t>::max())
      firstWithoutNumbers = firstWithoutNumbers->Next;

    for (size_t i = 0; i < AllDb_.size(); i++) {
      if (AllDb_[i]->needsTxInfo() &&
          !checkTxInfo(*AllDb_[i], archiveFirstBlocks[i], firstWithoutNumbers, blockIndex, chainParams, blockDb))
        return false;
    }
    archiveFirstBlocks.push_back(firstWithoutNumbers);
  }

  // The hours of the block statistics, before the disconnects and the catch-up below move them
  if (BaseInterface *db = database("blockstatsdb")) {
    if (!static_cast<BlockStatsDb*>(db)->loadHours(blockIndex))
      return false;
  }

  // The catch-up below already fans out over these; the disconnect walks above
  // it run on this thread while every queue is empty
  startConnectWorkers();

  // Disconnect UTXO
  if (!dbDisconnectBlocks(storage.utxodb(), blockIndex, chainParams, storage, utxoDisconnect))
    return false;

  // Disconnect archive
  for (size_t i = 0; i < AllDb_.size(); i++) {
    if (!dbDisconnectBlocks(*AllDb_[i], blockIndex, chainParams, storage, archiveDisconnect[i]))
      return false;
  }

  // Connect. The databases wake up at different heights, so the catch-up feeds
  // one batch to all of them and each takes the tail that is new to it
  for (size_t i = 0; i < AllDb_.size(); i++) {
    setConnectFrom(i, archiveFirstBlocks[i] ? archiveFirstBlocks[i]->Height
                                            : std::numeric_limits<uint32_t>::max());
  }

  bool connected = dbConnectBlocks(storage.utxodb(), utxoFirstBlock, archiveFirstBlocks, this,
                                   blockIndex, chainParams, storage, pipeline, params,
                                   "utxo & archive databases");

  // Everyone is level from here on: a batch goes to every database whole
  for (size_t i = 0; i < AllDb_.size(); i++)
    setConnectFrom(i, 0);

  return connected;
}

bool Archive::purge(config4cpp::Configuration *cfg, std::filesystem::path &dataDir, bool txInfoErased)
{
  config4cpp::StringVector enabledDatabases;
  cfg->lookupList("archive", "databases", enabledDatabases, config4cpp::StringVector());

  std::vector<std::string> names;
  for (int i = 0; i < enabledDatabases.length(); i++)
    names.emplace_back(enabledDatabases[i]);
  // The coin's own go too: they are built from the blocks like the utxo set
  std::vector<std::unique_ptr<BaseInterface>> coinDatabases;
  addCoinDatabases(coinDatabases);
  for (const auto &db: coinDatabases)
    names.push_back(db->name());
  // The transactions get new numbers: a database that holds the old ones must not be there when
  // the config turns it on again
  if (txInfoErased)
    names.insert(names.end(), {"txdb", "addrhistorydb", "spentdb"});

  for (const std::string &name: names) {
    std::string scope = "archive." + name;
    const char *p = cfg->lookupString(scope.c_str(), "path", nullptr);

    std::filesystem::path dbPath = p ? p : dataDir / name;
    std::error_code ec;
    std::filesystem::remove_all(dbPath, ec);
    if (ec) {
      LOG_F(ERROR, "Failed to remove database %s", name.c_str());
      return false;
    }
  }

  return true;
}

}
}

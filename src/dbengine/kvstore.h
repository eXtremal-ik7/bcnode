// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

// The database half of the engine: shards, column families, base configuration
// and the position stamp - everything CKvEngine deliberately does not know, and
// nothing at all about what the records mean. The stamp is opaque here: bytes
// read back at open and written down at every flush. Who turns them into a
// place in a chain is chaindb.h, one level up.
//
// A mutation takes a CKvWriter over the active eras and ends with commit(),
// which publishes the unit as one revision; what a layer becomes on disk is the
// family fold below - CKvBase is the KV one (last write wins), merge and array
// bring their own.

#include "common/utils.h"
#include "dbengine/kvview.h"

#include "config4cpp/Configuration.h"
#include <rocksdb/cache.h>
#include <rocksdb/filter_policy.h>
#include <rocksdb/merge_operator.h>
#include <rocksdb/slice_transform.h>
#include <rocksdb/sst_file_writer.h>
#include <rocksdb/table.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

class CParallelRunner;

namespace dbengine {

// One cache for every database of the process. A function and not a static
// inside the store: that one is a member of a class template, so each key type
// would get a cache of its own.
// HyperClockCache and not NewLRUCache: the clock table is what rocksdb picks
// by default, and the legacy LRU shards behind a mutex
inline std::shared_ptr<rocksdb::Cache> kvBlockCache(config4cpp::Configuration *cfg) {
  static std::shared_ptr<rocksdb::Cache> cache =
    rocksdb::HyperClockCacheOptions(static_cast<size_t>(cfg->lookupInt("rocksdb", "blockCacheMb", 32)) << 20, 0).MakeSharedCache();
  return cache;
}

// The shape of the tables. Their index and filters stay on the heap, a full archive has billions
// of keys, so the shape is what the memory of a node goes to
inline rocksdb::BlockBasedTableOptions kvTableOptions(const std::shared_ptr<rocksdb::Cache> &blockCache) {
  rocksdb::BlockBasedTableOptions options;
  options.block_cache = blockCache;
  options.block_size = 8192;
  options.index_block_restart_interval = 16;
  options.filter_policy.reset(rocksdb::NewBloomFilterPolicy(10));
  return options;
}

// The pool compaction runs on, set once for every database of the process
static constexpr rocksdb::CpuPriority CompactionPriority = rocksdb::CpuPriority::kLow;

#pragma pack(push, 1)
struct CBaseCfg {
  uint32_t Version;
  uint32_t ShardsNum;
};
#pragma pack(pop)

template<typename CKey>
class CKvStore : public IKvSegmentWriter<CKey> {
public:
  using KeyType = CKey;

  CKvStore(const std::string &name) : Name_(name) {}

  // Shutdown order: the engine waits out the readers still inside a call, the
  // handles of the named families go next, and the shards close with this object
  ~CKvStore() override {
    Engine_.shutdown();
    for (size_t i = 0; i < ColumnFamilies_.size(); i++) {
      for (auto &entry: ColumnFamilies_[i])
        OnDiskStorage_[i]->DestroyColumnFamilyHandle(entry.second);
    }
  }

  // What open() found on disk. The stamp is not interpreted here - the caller
  // knows what those bytes stand for
  struct COpenResult {
    // Some shard carried no stamp: this database has no position at all
    bool Fresh = false;
    // The position every shard agreed on; meaningless when Fresh
    BaseBlob<256> Stamp;
  };

  // Empty name keeps rocksdb's own default; an unknown one is a config typo
  // and must not silently fall back to something else
  static rocksdb::CompressionType compressionByName(config4cpp::Configuration *cfg, const char *key,
                                                    rocksdb::CompressionType defaultValue) {
    const char *name = cfg->lookupString("rocksdb", key, nullptr);
    if (!name || !*name)
      return defaultValue;
    if (strcmp(name, "none") == 0) return rocksdb::kNoCompression;
    if (strcmp(name, "snappy") == 0) return rocksdb::kSnappyCompression;
    if (strcmp(name, "zstd") == 0) return rocksdb::kZSTD;
    if (strcmp(name, "lz4") == 0) return rocksdb::kLZ4Compression;
    LOG_F(ERROR, "unknown rocksdb.%s '%s', using the default", key, name);
    return defaultValue;
  }

  // Opens every shard, checks the base configuration against this build, reads
  // back the stamp the last flush left and starts the engine over the result
  bool open(const std::filesystem::path &dbPath, config4cpp::Configuration *cfg, COpenResult &result) {
    BaseCfg_.ShardsNum = static_cast<unsigned>(cfg->lookupInt(Name_.c_str(), "shardsNum", 1));
    BaseCfg_.Version = version();
    // A segment's layer is a flush of hundreds of thousands of records: files beat the memtable
    // there, a live block's few records stay in it
    DirectSstMinRecords_ = static_cast<size_t>(std::max(cfg->lookupInt(Name_.c_str(), "directSstMinRecords", 65536), 0));

    OnDiskStorage_.resize(BaseCfg_.ShardsNum);
    ColumnFamilies_.resize(BaseCfg_.ShardsNum);

    // Open all shards
    BaseBlob<256> stamp;
    std::vector<rocksdb::DB*> shards;
    for (size_t i = 0; i < BaseCfg_.ShardsNum; i++) {
      auto shardPath = dbPath / std::to_string(i);
      std::filesystem::create_directories(shardPath);
      removeUningestedFiles(shardPath);

      rocksdb::DB *db;
      rocksdb::Options options;
      options.create_if_missing = true;
      options.keep_log_file_num = 4;
      options.merge_operator.reset(mergeOperator());

      // Flush batches arrive pre-sorted (the folds below), a single insert
      // location hint turns the memtable fill into an append; the hint is only
      // honored without concurrent memtable writers, and one flusher thread
      // writes a shard anyway
      options.memtable_insert_with_hint_prefix_extractor.reset(rocksdb::NewCappedPrefixTransform(0));
      options.allow_concurrent_memtable_write = false;

      // Point lookups dominate: bloom filters cut dead probes of SST files
      // and of the memtable on Get. The bottom level goes without: nearly all of the keys are
      // there, and so is nearly every key asked for
      options.optimize_filters_for_hits = true;

      // rocksdb's own default size, until there is a measurement that asks for
      // another: a catch-up leaves the cache empty from end to end - its reads
      // are answered by the bloom filters, which live outside it
      std::shared_ptr<rocksdb::Cache> blockCache = kvBlockCache(cfg);
      options.table_factory.reset(rocksdb::NewBlockBasedTableFactory(kvTableOptions(blockCache)));
      options.memtable_prefix_bloom_size_ratio = 0.05;
      options.memtable_whole_key_filtering = true;

      // L0 files live until the first compaction only: skip compressing them.
      // Below it compression is the single biggest cost of compaction, while
      // almost all of the data ends up on the bottom level - hence two knobs,
      // the transit levels and the floor they settle on. lz4 rather than zstd:
      // address hashes barely compress, so zstd buys 7% of space for 60% of
      // speed. These two settle it: a non-empty compression_per_level is what
      // rocksdb reads, and options.compression is never consulted again
      options.compression_per_level = {rocksdb::kNoCompression,
                                       compressionByName(cfg, "compression", rocksdb::kLZ4Compression)};
      options.bottommost_compression = compressionByName(cfg, "bottommostCompression", rocksdb::kDisableCompressionOption);
      options.max_write_buffer_number = 4;

      // A batch of these families spreads over the whole key range, so every
      // compaction runs full width and a byte is rewritten once per level it
      // passes. A base level four times rocksdb's own removes one of those
      // levels: 15% less compaction on a catch-up of the address history
      options.max_bytes_for_level_base = static_cast<uint64_t>(cfg->lookupInt("rocksdb", "levelBaseMb", 1024)) << 20;

      // A compaction of level 0 rewrites the whole level under it, so the files it waits for
      // is how often that happens; 0 leaves rocksdb's own 4
      if (int trigger = cfg->lookupInt("rocksdb", "level0Trigger", 0)) {
        options.level0_file_num_compaction_trigger = trigger;
        options.level0_slowdown_writes_trigger = std::max(20, trigger * 4);
        options.level0_stop_writes_trigger = std::max(36, trigger * 6);
      }

      // One background pool serves every database, so this is a machine-wide
      // setting: a bulk catch-up owes tens of GB of compaction and rocksdb
      // throttles the writer until it is paid, while most of a big box idles.
      // Its last waves owe a debt nothing overlaps any more, and one compaction
      // of a base level this size is seconds of wall on a single thread -
      // splitting those is what makes the bigger base level pay off
      unsigned cores = std::max(std::thread::hardware_concurrency(), 4u);
      options.max_background_jobs = cfg->lookupInt("rocksdb", "backgroundJobs", std::clamp(cores / 4, 4u, 16u));
      options.max_subcompactions = cfg->lookupInt("rocksdb", "subcompactions", std::clamp(cores / 8, 1u, 8u));
      // Compaction takes the processors the pipeline leaves: it is paid in the background, and
      // a write stall is what tells the pipeline it fell behind
      rocksdb::Env::Default()->LowerThreadPoolCPUPriority(rocksdb::Env::LOW, CompactionPriority);

      // Nothing here is journalled: only a joint flush keeps a batch spanning
      // families from surviving in one of them and being lost in another
      options.atomic_flush = usesColumnFamilies();

      // Which named families this database wants is known after configure()
      // only - whatever is on disk is opened as it is found, and initializeImpl
      // creates and drops from there
      std::string shardPathUtf8 = pathToUtf8(shardPath);
      BlockCache_ = blockCache;
      BaseCfOptions_ = rocksdb::ColumnFamilyOptions(options);
      std::vector<std::string> cfNames;
      rocksdb::DB::ListColumnFamilies(options, shardPathUtf8, &cfNames);
      if (cfNames.empty())
        cfNames.push_back(rocksdb::kDefaultColumnFamilyName);
      std::vector<rocksdb::ColumnFamilyDescriptor> descriptors;
      for (const std::string &name: cfNames)
        descriptors.emplace_back(name, columnFamilyOptionsFor(name));

      std::vector<rocksdb::ColumnFamilyHandle*> handles;
      rocksdb::Status status = rocksdb::DB::Open(options, shardPathUtf8, descriptors, &handles, &db);
      if (!status.ok()) {
        LOG_F(ERROR, "Can't open or create %s database at %s", Name_.c_str(), shardPathUtf8.c_str());
        return false;
      }

      OnDiskStorage_[i].reset(db);
      shards.push_back(db);
      for (size_t h = 0; h < handles.size(); h++)
        ColumnFamilies_[i][cfNames[h]] = handles[h];

      bool isEmpty = false;

      {
        // Check base configuration (shards num)
        rocksdb::Slice key("basecfg");
        std::string value;
        if (db->Get(rocksdb::ReadOptions(), key, &value).ok() && value.size() >= sizeof(CBaseCfg)) {
          const CBaseCfg *storedCfg = reinterpret_cast<const CBaseCfg*>(value.data());
          if (storedCfg->Version != BaseCfg_.Version) {
            LOG_F(ERROR, "database '%s' uses version %u, but found %u, restart with --reindex=%s",
                  Name_.c_str(), BaseCfg_.Version, storedCfg->Version, Name_.c_str());
            return false;
          }

          if (storedCfg->ShardsNum != BaseCfg_.ShardsNum) {
            LOG_F(ERROR, "database '%s configured with %u shards, found database with %u shards, restart with --reindex=%s",
                  Name_.c_str(), BaseCfg_.ShardsNum, storedCfg->ShardsNum, Name_.c_str());
            return false;
          }
        } else {
          // DB not have base configuration, write current to it
          rocksdb::Slice value(reinterpret_cast<char*>(&BaseCfg_), sizeof(BaseCfg_));
          db->Put(rocksdb::WriteOptions(), key, value);
          isEmpty = true;
        }
      }

      // Check stamp (last known block)
      std::string stampData;
      if (!isEmpty && db->Get(rocksdb::ReadOptions(), rocksdb::Slice("stamp"), &stampData).ok()) {
        if (stampData.size() != sizeof(BaseBlob<256>)) {
          LOG_F(ERROR, "%s is corrupted: invalid stamp size (%s)", Name_.c_str(), shardPathUtf8.c_str());
          return false;
        }

        FreshAtOpen_ = false;
        BaseBlob<256> shardStamp;
        memcpy(shardStamp.begin(), stampData.data(), sizeof(BaseBlob<256>));
        if (i == 0) {
          stamp = shardStamp;
          result.Stamp = shardStamp;

          // flushAll() stamps every shard with it, so the position must be
          // known right after open, before any unit is written
          Stamp_ = shardStamp;
        } else if (shardStamp != stamp) {
          LOG_F(ERROR, "%s is corrupted: shard %zu has different stamp", Name_.c_str(), i);
          return false;
        }
      } else {
        // nothing stored yet: whoever opened this has to fill it from scratch
        result.Fresh = true;
      }
    }

    configure(cfg);

    // Before the engine takes its initial snapshots: initializeImpl writes to
    // the shards directly (the merge family rebuilds index rows), and a write
    // landing after a snapshot stays invisible to reads until the first flush
    if (!initializeImpl(cfg))
      return false;

    typename CKvEngine<CKey>::CConfig engineCfg;
    engineCfg.Name = Name_;
    engineCfg.EraBytes = static_cast<size_t>(cfg->lookupInt(Name_.c_str(), "eraSizeMb", 256)) << 20;
    engineCfg.FlushMinLayers = static_cast<size_t>(std::max(cfg->lookupInt(Name_.c_str(), "flushMinLayers", 1), 1));
    engineOptions(engineCfg);
    return Engine_.initialize(engineCfg, shards, this, Stamp_);
  }

  // Frozen eras waiting for the flusher: the commit cannot refuse, so the
  // pipeline stops admitting work on this instead (blockPipeline throttled())
  bool pipelineFull() const { return Engine_.isPipelineFull(); }

  // Checkpoint: everything attached reaches the disk, then every shard is
  // stamped - including untouched ones, open() rejects disagreeing stamps
  void flush() { Engine_.flushAll(Stamp_); }

  // Waits for the automatic compaction to work off the debt, and not a forced
  // CompactRange: the run owes the levels it dirtied, not a rewrite of a
  // bottom level it never touched. flush() must have run first - what sits in
  // a memtable is not the backend's to compact
  void settle() {
    for (auto &shard: OnDiskStorage_) {
      rocksdb::WaitForCompactOptions options;
      options.flush = true;
      options.wait_for_purge = true;
      rocksdb::Status status = shard->WaitForCompact(options);
      if (!status.ok())
        LOG_F(ERROR, "%s: waiting for compaction failed: %s", Name_.c_str(), status.ToString().c_str());
    }
  }

  const std::string &name() const { return Name_; }

  virtual uint32_t version() = 0;
  // Family-level knobs, read before initializeImpl - the leaves override that one
  virtual void configure(config4cpp::Configuration*) {}
  // What a database asks of the engine beyond the defaults: shard layout, flusher threads
  virtual void engineOptions(typename CKvEngine<CKey>::CConfig&) {}

  // Whether this database splits its key space into column families at all -
  // what a batch has to be made atomic across
  virtual bool usesColumnFamilies() { return false; }

  // What a named family wants that the database-wide options do not give it.
  // Called both at open and at create, so a family is the same however it came
  // to be. The default one carries the service keys beside the data, so a prefix extractor has to
  // take keys shorter than its prefix
  virtual void columnFamilyOptions(const std::string&, rocksdb::ColumnFamilyOptions&,
                                   const std::shared_ptr<rocksdb::Cache>&) {}
  virtual bool initializeImpl(config4cpp::Configuration *cfg) = 0;

  // Only the families whose fold needs one (merge, array) return an operator
  virtual rocksdb::MergeOperator *mergeOperator() { return nullptr; }

  // Second half of open, run once the startup catch-up is over: what a database
  // is better off building from the finished data than maintaining unit by unit
  virtual bool finishInitialBuild() { return true; }

  // Every family there is, and the ones created later
  void setAutoCompaction(bool enabled) {
    BaseCfOptions_.disable_auto_compactions = !enabled;
    for (size_t i = 0; i < OnDiskStorage_.size(); i++) {
      std::vector<rocksdb::ColumnFamilyHandle*> handles;
      for (const auto &entry: ColumnFamilies_[i])
        handles.push_back(entry.second);
      if (enabled) {
        OnDiskStorage_[i]->EnableAutoCompaction(handles);
      } else {
        for (rocksdb::ColumnFamilyHandle *handle: handles)
          OnDiskStorage_[i]->SetOptions(handle, {{"disable_auto_compactions", "true"}});
      }
    }
  }

  // The pool a database builds its segment layers on; without one every connect fills the live era
  void setSegmentRunner(CParallelRunner *runner) { SegmentRunner_ = runner; }

protected:
  CParallelRunner *SegmentRunner_ = nullptr;

  // A write set over the active eras. Ends at commit() or it never happened -
  // an uncommitted writer discards its records on destruction
  CKvWriter<CKey> liveWriter() { return Engine_.liveWriter(); }

  // Tail of every mutation: the position moves to where the operation left the
  // database, and the unit is published as one revision; 'seq' rides along
  // for an owner that numbers its operations
  void commit(CKvWriter<CKey> &writer, const BaseBlob<256> &stamp, uint64_t seq = 0) {
    Stamp_ = stamp;
    Engine_.commitLive(writer, stamp, seq);
  }

  // A segment's writes built away from the mutator, then published whole by it, like commit()
  // How the engine shards, for a caller that builds a segment layer shard by shard
  size_t engineShardsNum() const { return Engine_.shardsNum(); }
  bool engineShardByPrefix() const { return Engine_.shardByPrefix(); }
  void commitSegment(CKvSegmentLayers<CKey> &layers, const BaseBlob<256> &stamp, uint64_t seq = 0) {
    Stamp_ = stamp;
    Engine_.commitSegment(layers, stamp, seq);
  }

  // Every batch carries the stamp: without WAL a crash rolls data and position
  // back together
  static void putStamp(rocksdb::WriteBatch &batch, const BaseBlob<256> &stamp) {
    batch.Put(rocksdb::Slice("stamp"), rocksdb::Slice(reinterpret_cast<const char*>(stamp.begin()), sizeof(BaseBlob<256>)));
  }

  static void writeBatch(rocksdb::DB *db, rocksdb::WriteBatch &batch) {
    rocksdb::WriteOptions writeOptions;
    writeOptions.disableWAL = true;
    db->Write(writeOptions, &batch);
  }

  // A flush of at least this many records goes to the disk as files of its own, ingested, instead
  // of through the memtable; zero keeps every flush in the memtable
  size_t DirectSstMinRecords_ = 0;

  // Where the rows of a flush go: a write batch into the memtable, or - for a flush big enough to
  // be worth it - an SST per column family written beside the shard, all of them ingested at
  // once. That skips the skiplist inserts, the flusher's biggest cost, and leaves the merge to the
  // compaction, which runs on the background pool. A file takes the rows of its family in key
  // order and a key once, so that is how they are given here, the families in any order
  class CSortedSink {
  public:
    CSortedSink(CKvStore &store, rocksdb::DB *db, size_t records, size_t bytesBound, const BaseBlob<256> &stamp) :
        Store_(store), Db_(db), Default_(db->DefaultColumnFamily()), Stamp_(&stamp) {
      if (!store.DirectSstMinRecords_ || records < store.DirectSstMinRecords_) {
        Batch_.reset(new rocksdb::WriteBatch(bytesBound));
        putStamp(*Batch_, stamp);
      }
    }

    // Files that leave the stamp where it is: rows derived from what the disk already holds.
    // A build writes a family's worth of them at once, so they are compressed like its bottom
    CSortedSink(CKvStore &store, rocksdb::DB *db) :
        Store_(store), Db_(db), Default_(db->DefaultColumnFamily()), Compressed_(true), StampWritten_(true) {}

    void put(const rocksdb::Slice &key, const rocksdb::Slice &value) { put(Default_, key, value); }
    void merge(const rocksdb::Slice &key, const rocksdb::Slice &operand) { merge(Default_, key, operand); }
    void del(const rocksdb::Slice &key) { del(Default_, key); }

    void put(rocksdb::ColumnFamilyHandle *cf, const rocksdb::Slice &key, const rocksdb::Slice &value) {
      if (Batch_)
        Batch_->Put(cf, key, value);
      else
        check(file(cf, key).Put(key, value));
    }

    void merge(rocksdb::ColumnFamilyHandle *cf, const rocksdb::Slice &key, const rocksdb::Slice &operand) {
      if (Batch_)
        Batch_->Merge(cf, key, operand);
      else
        check(file(cf, key).Merge(key, operand));
    }

    void del(rocksdb::ColumnFamilyHandle *cf, const rocksdb::Slice &key) {
      if (Batch_)
        Batch_->Delete(cf, key);
      else
        check(file(cf, key).Delete(key));
    }

    void finish() {
      if (Batch_) {
        writeBatch(Db_, *Batch_);
        return;
      }

      // The stamp is a row of a file, so data and position land as one ingestion
      if (!StampWritten_)
        writeStamp();
      std::vector<rocksdb::IngestExternalFileArg> args;
      for (CFile &file: Files_) {
        check(file.Writer->Finish());
        rocksdb::IngestExternalFileArg &arg = args.emplace_back();
        arg.column_family = file.Cf;
        arg.external_files.push_back(file.Path);
        arg.options.move_files = true;
      }
      check(Db_->IngestExternalFiles(args));
    }

  private:
    struct CFile {
      rocksdb::ColumnFamilyHandle *Cf;
      std::unique_ptr<rocksdb::SstFileWriter> Writer;
      std::string Path;
    };

    // The file of a family for a row with this key. The stamp is a row like any other of the
    // default family: it goes where its key sorts
    rocksdb::SstFileWriter &file(rocksdb::ColumnFamilyHandle *cf, const rocksdb::Slice &key) {
      if (cf == Default_ && !StampWritten_ && rocksdb::Slice(StampKey).compare(key) < 0)
        writeStamp();
      return file(cf);
    }

    // Opened at the first row of the family
    rocksdb::SstFileWriter &file(rocksdb::ColumnFamilyHandle *cf) {
      for (CFile &file: Files_) {
        if (file.Cf == cf)
          return *file.Writer;
      }

      // An ingested file goes to the top of the tree and lives until the first compaction, like
      // a flushed memtable: not compressed, the same as level 0
      rocksdb::Options options = Db_->GetOptions(cf);
      if (!Compressed_) {
        options.compression = rocksdb::kNoCompression;
        options.compression_per_level.clear();
        options.bottommost_compression = rocksdb::kDisableCompressionOption;
      }
      CFile &file = Files_.emplace_back();
      file.Cf = cf;
      // The pages stay in the cache of the OS: the compaction that takes the file reads them back
      file.Writer.reset(new rocksdb::SstFileWriter(rocksdb::EnvOptions(), options, cf, /*invalidate_page_cache=*/false));
      file.Path = Db_->GetName() + "/" + UningestedFilePrefix +
                  std::to_string(Store_.SstSeq_.fetch_add(1, std::memory_order_relaxed)) + ".sst";
      check(file.Writer->Open(file.Path));
      return *file.Writer;
    }

    void writeStamp() {
      StampWritten_ = true;
      check(file(Default_).Put(rocksdb::Slice(StampKey), rocksdb::Slice(reinterpret_cast<const char*>(Stamp_->begin()), sizeof(BaseBlob<256>))));
    }

    void check(const rocksdb::Status &status) {
      if (!status.ok())
        LOG_F(FATAL, "%s: direct SST write failed: %s", Store_.Name_.c_str(), status.ToString().c_str());
    }

    static constexpr const char *StampKey = "stamp";
    CKvStore &Store_;
    rocksdb::DB *Db_;
    rocksdb::ColumnFamilyHandle *Default_;
    const BaseBlob<256> *Stamp_ = nullptr;
    std::unique_ptr<rocksdb::WriteBatch> Batch_;
    std::vector<CFile> Files_;
    bool Compressed_ = false;
    bool StampWritten_ = false;
  };

  // Named families of a shard: what exists, what has to appear, what is gone.
  // Names alone are the on-disk inventory - a family that is there and a family
  // this database still wants are two different questions
  rocksdb::ColumnFamilyHandle *columnFamily(size_t shardIndex, const std::string &name) const {
    auto It = ColumnFamilies_[shardIndex].find(name);
    return It != ColumnFamilies_[shardIndex].end() ? It->second : nullptr;
  }

  void columnFamilyNames(size_t shardIndex, std::vector<std::string> &names) const {
    for (const auto &entry: ColumnFamilies_[shardIndex])
      names.push_back(entry.first);
  }

  rocksdb::ColumnFamilyHandle *createColumnFamily(size_t shardIndex, const std::string &name) {
    rocksdb::ColumnFamilyHandle *handle = columnFamily(shardIndex, name);
    if (handle)
      return handle;
    rocksdb::Status status =
      OnDiskStorage_[shardIndex]->CreateColumnFamily(columnFamilyOptionsFor(name), name, &handle);
    if (!status.ok()) {
      LOG_F(ERROR, "%s: can't create column family '%s': %s", Name_.c_str(), name.c_str(), status.ToString().c_str());
      return nullptr;
    }
    ColumnFamilies_[shardIndex][name] = handle;
    return handle;
  }

  bool dropColumnFamily(size_t shardIndex, const std::string &name) {
    rocksdb::ColumnFamilyHandle *handle = columnFamily(shardIndex, name);
    if (!handle)
      return true;
    rocksdb::DB *db = OnDiskStorage_[shardIndex].get();
    ColumnFamilies_[shardIndex].erase(name);
    // The files go away with the last handle, so the order is drop then destroy
    bool ok = db->DropColumnFamily(handle).ok();
    db->DestroyColumnFamilyHandle(handle);
    return ok;
  }

  // Every family of the shard, at once: atomic_flush is what makes a batch
  // spanning them durable as one, and a per-family flush is not that
  bool flushColumnFamilies(size_t shardIndex) {
    std::vector<rocksdb::ColumnFamilyHandle*> handles;
    for (const auto &entry: ColumnFamilies_[shardIndex])
      handles.push_back(entry.second);
    return OnDiskStorage_[shardIndex]->Flush(rocksdb::FlushOptions(), handles).ok();
  }

private:
  // The files of a flush the process died over before ingesting them
  static void removeUningestedFiles(const std::filesystem::path &shardPath) {
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (const auto &entry: std::filesystem::directory_iterator(shardPath, ec)) {
      if (entry.path().filename().string().rfind(UningestedFilePrefix, 0) == 0)
        files.push_back(entry.path());
    }
    for (const auto &file: files)
      std::filesystem::remove(file, ec);
  }

  rocksdb::ColumnFamilyOptions columnFamilyOptionsFor(const std::string &name) {
    rocksdb::ColumnFamilyOptions cfOptions = BaseCfOptions_;
    columnFamilyOptions(name, cfOptions, BlockCache_);
    return cfOptions;
  }

protected:
  std::string Name_;

  // Where the last committed unit left this database. Opaque bytes: what they
  // point at is the caller's business
  BaseBlob<256> Stamp_;

  // Configuration
  CBaseCfg BaseCfg_;

  // No shard carried a stamp at open: the database is being built from
  // nothing by this very process, and what is not yet flushed is not on disk
  bool FreshAtOpen_ = true;

  // Owned here, handed to the engine as raw pointers: must outlive it
  std::vector<std::unique_ptr<rocksdb::DB>> OnDiskStorage_;

  // Per shard, by name, the default one included. Handles are destroyed by
  // hand in the destructor - they belong to a database still open at that point
  std::vector<std::map<std::string, rocksdb::ColumnFamilyHandle*>> ColumnFamilies_;
  rocksdb::ColumnFamilyOptions BaseCfOptions_;
  std::shared_ptr<rocksdb::Cache> BlockCache_;

  // Names the files of a flush until rocksdb takes them over under names of its own
  static constexpr const char *UningestedFilePrefix = "ingest-";
  std::atomic<uint64_t> SstSeq_{0};

  CKvEngine<CKey> Engine_;
};

}

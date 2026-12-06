// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

// The plain key-value fold over the store: the newest record of a key wins, a
// lookup stops at the first layer that has it. Merge and array replace this
// one half with their own.
//
// CValueCodec, when given, is the form of a value on disk: pack() on the way
// into rocksdb, unpack() on the way out; the layers above hold values as they
// were put. Its interface:
//   static void pack(const void *data, size_t size, xmstream &out);
//   static bool unpack(const void *data, size_t size, xvector<uint8_t> &out);

#include "dbengine/kvstore.h"
#include "common/xvector.h"
#include "p2putils/xmstream.h"
#include <rocksdb/sst_file_writer.h>
#include <type_traits>

namespace dbengine {

template<typename CKey, typename CValueCodec = void>
class CKvBase : public CKvStore<CKey> {
public:
  CKvBase(const std::string &name) : CKvStore<CKey>(name) {}

  // The flusher dispatches the folds implemented at this level: stop it
  // while the dispatch is still valid (~CKvStore's shutdown is a no-op then)
  ~CKvBase() override { this->Engine_.shutdown(); }

protected:
  // A flush batch of at least this many records goes to the disk as an SST of its own, ingested,
  // instead of through the memtable; zero keeps every batch in the memtable
  size_t DirectSstMinRecords_ = 0;

  // Where a fold's rows go, in memcmp order: a write batch into the memtable, or - for a batch
  // big enough to be worth a file - an SST written beside the shard and ingested whole. That skips
  // the skiplist inserts, the flusher's biggest cost, and leaves the merge to the compaction,
  // which runs on the background pool
  class CSortedSink {
  public:
    CSortedSink(CKvBase &base, rocksdb::DB *db, size_t records, size_t bytesBound, const BaseBlob<256> &stamp) :
        Base_(base), Db_(db), Stamp_(stamp) {
      if (!base.DirectSstMinRecords_ || records < base.DirectSstMinRecords_) {
        Batch_.reset(new rocksdb::WriteBatch(bytesBound));
        Base_.putStamp(*Batch_, stamp);
        return;
      }

      // An ingested file goes to the top of the tree and lives until the first compaction, like
      // a flushed memtable: not compressed, the same as level 0
      rocksdb::Options options = db->GetOptions();
      options.compression = rocksdb::kNoCompression;
      options.compression_per_level.clear();
      options.bottommost_compression = rocksdb::kDisableCompressionOption;
      Sst_.reset(new rocksdb::SstFileWriter(rocksdb::EnvOptions(), options));
      Path_ = db->GetName() + "/ingest-" + std::to_string(base.SstSeq_.fetch_add(1, std::memory_order_relaxed)) + ".sst";
      check(Sst_->Open(Path_));
    }

    void put(const rocksdb::Slice &key, const rocksdb::Slice &value) {
      if (Batch_) {
        Batch_->Put(key, value);
      } else {
        stampBefore(key);
        check(Sst_->Put(key, value));
      }
    }

    void del(const rocksdb::Slice &key) {
      if (Batch_) {
        Batch_->Delete(key);
      } else {
        stampBefore(key);
        check(Sst_->Delete(key));
      }
    }

    void finish() {
      if (Batch_) {
        Base_.writeBatch(Db_, *Batch_);
        return;
      }
      if (!StampWritten_)
        writeStamp();
      check(Sst_->Finish());
      // The file carries the stamp, so data and position land as one ingestion
      rocksdb::IngestExternalFileOptions options;
      options.move_files = true;
      options.allow_global_seqno = true;
      options.allow_blocking_flush = true;
      check(Db_->IngestExternalFile({Path_}, options));
    }

  private:
    // The stamp is a row like any other in a file: it goes where its key sorts
    void stampBefore(const rocksdb::Slice &key) {
      if (!StampWritten_ && rocksdb::Slice(StampKey).compare(key) < 0)
        writeStamp();
    }

    void writeStamp() {
      check(Sst_->Put(rocksdb::Slice(StampKey), rocksdb::Slice(reinterpret_cast<const char*>(Stamp_.begin()), sizeof(BaseBlob<256>))));
      StampWritten_ = true;
    }

    void check(const rocksdb::Status &status) {
      if (!status.ok())
        LOG_F(FATAL, "%s: direct SST write failed: %s", Base_.Name_.c_str(), status.ToString().c_str());
    }

    static constexpr const char *StampKey = "stamp";
    CKvBase &Base_;
    rocksdb::DB *Db_;
    const BaseBlob<256> &Stamp_;
    std::unique_ptr<rocksdb::WriteBatch> Batch_;
    std::unique_ptr<rocksdb::SstFileWriter> Sst_;
    std::string Path_;
    bool StampWritten_ = false;
  };

  std::atomic<uint64_t> SstSeq_{0};

  // The published revision and nothing else. One guard per call for now: the
  // wave and the prefetch each holding one per pass is a pipeline change
  template<typename F>
  bool find(const CKey &key, F &&callback) const {
    CKvGuard<CKey> guard = this->Engine_.guard();
    if constexpr (std::is_void_v<CValueCodec>) {
      return this->Engine_.find(guard, key, callback, callback);
    } else {
      return this->Engine_.find(guard, key, callback, [this, &callback](const void *data, size_t size) {
        static thread_local xvector<uint8_t> value;
        if (!CValueCodec::unpack(data, size, value))
          LOG_F(FATAL, "%s: a value on disk does not unpack", this->Name_.c_str());
        callback(value.data(), value.size());
      });
    }
  }

  // One sealed layer, one batch, in memcmp order of keys (what the memtable
  // insert hint wants): the newest record per key goes as a Put, a tombstone
  // that may exist below as a Delete, a pair born and died here not at all
  void writeLayer(rocksdb::DB *db, size_t shardIndex, const CLayer<CKey> *layer, const BaseBlob<256> &stamp) final {
    layer->buildScattered();

    CSortedSink sink(*this, db, layer->used(), layer->BatchBytesBound + 64, stamp);
    xmstream packed;

    size_t written = 0;
    size_t annihilated = 0;
    for (size_t b = 0; b < KvScatterBuckets && !layer->Scattered.empty(); b++) {
      if (!layer->sorted()) // a sorted layer is in order already, and its readers search Scattered
        kvSortBucket(layer->Scattered, layer->Bounds, b);
      const uint32_t total = static_cast<uint32_t>(layer->Scattered.size());
      for (uint32_t k = b ? layer->Bounds[b - 1] : 0, end = layer->Bounds[b]; k < end; k++) {
        if (k + KvPrefetchDistance < total) {
          const CKvSortedRef<CKey> &ahead = layer->Scattered[k + KvPrefetchDistance];
          kvPrefetch(ahead.Entry);
          kvPrefetch(ahead.Key);
        }
        const CKvSortedRef<CKey> &ref = layer->Scattered[k];
        const CGenRecord *rec = static_cast<const CGenRecord*>(ref.Entry);

        rocksdb::Slice keySlice(reinterpret_cast<const char*>(ref.Key), sizeof(CKey));
        if (!rec->tombstone()) {
          if constexpr (std::is_void_v<CValueCodec>) {
            sink.put(keySlice, rocksdb::Slice(static_cast<const char*>(rec->payload()), rec->size()));
          } else {
            packed.reset();
            CValueCodec::pack(rec->payload(), rec->size(), packed);
            sink.put(keySlice, rocksdb::Slice(packed.data<const char>(), packed.sizeOf()));
          }
          written++;
        } else if (rec->mayExistBelow()) {
          sink.del(keySlice);
          written++;
        } else {
          // born and died without the disk ever hearing about it
          annihilated++;
        }
      }
    }

    sink.finish();
    LOG_F(1, "%s: shard %zu flushed %zu records, %zu pairs annihilated, %zu MB",
          this->Name_.c_str(), shardIndex, written, annihilated, layer->Bytes >> 20);
  }

  // Several sealed layers, oldest first, as one batch: bucket by bucket, a merge of their sorted
  // runs. The newest version of a key decides; a tombstone reaches the disk only when the oldest
  // version in the window admits the key below it - the rule of one layer, stretched over the
  // window, so a pair made in one layer and ended in a later one costs nothing
  void writeLayers(rocksdb::DB *db, size_t shardIndex, const CLayer<CKey> *const *layers, size_t count) final {
    if (count == 1) {
      writeLayer(db, shardIndex, layers[0], layers[0]->Stamp);
      return;
    }

    size_t bound = 64;
    for (size_t k = 0; k < count; k++) {
      layers[k]->buildScattered();
      bound += layers[k]->BatchBytesBound;
    }
    size_t records = 0;
    for (size_t k = 0; k < count; k++)
      records += layers[k]->used();
    CSortedSink sink(*this, db, records, bound, layers[count - 1]->Stamp);
    xmstream packed;

    struct CRun {
      const CKvSortedRef<CKey> *It;
      const CKvSortedRef<CKey> *End;
    };
    std::vector<CRun> runs(count);
    size_t written = 0;
    size_t annihilated = 0;
    for (size_t b = 0; b < KvScatterBuckets; b++) {
      for (size_t k = 0; k < count; k++) {
        const CLayer<CKey> *layer = layers[k];
        if (layer->Scattered.empty()) {
          runs[k] = CRun{nullptr, nullptr};
          continue;
        }
        if (!layer->sorted())
          kvSortBucket(layer->Scattered, layer->Bounds, b);
        runs[k] = CRun{layer->Scattered.data() + (b ? layer->Bounds[b - 1] : 0), layer->Scattered.data() + layer->Bounds[b]};
      }

      for (;;) {
        // The smallest key at the heads; the oldest and the newest layer holding it
        const CKvSortedRef<CKey> *head = nullptr;
        for (size_t k = 0; k < count; k++) {
          if (runs[k].It == runs[k].End)
            continue;
          const CKvSortedRef<CKey> *ref = runs[k].It;
          if (!head || ref->Prefix < head->Prefix || (ref->Prefix == head->Prefix && memcmp(ref->Key, head->Key, sizeof(CKey)) < 0))
            head = ref;
        }
        if (!head)
          break;

        const CGenRecord *oldest = nullptr;
        const CGenRecord *newest = nullptr;
        const CKey *key = head->Key;
        const uint64_t prefix = head->Prefix;
        for (size_t k = 0; k < count; k++) {
          const CKvSortedRef<CKey> *ref = runs[k].It;
          if (ref == runs[k].End || ref->Prefix != prefix || memcmp(ref->Key, key, sizeof(CKey)) != 0)
            continue;
          const CGenRecord *rec = static_cast<const CGenRecord*>(ref->Entry);
          if (!oldest)
            oldest = rec;
          newest = rec;
          runs[k].It++;
          if (runs[k].It + KvPrefetchDistance < runs[k].End) {
            kvPrefetch(runs[k].It[KvPrefetchDistance].Entry);
            kvPrefetch(runs[k].It[KvPrefetchDistance].Key);
          }
        }

        rocksdb::Slice keySlice(reinterpret_cast<const char*>(key), sizeof(CKey));
        if (!newest->tombstone()) {
          if constexpr (std::is_void_v<CValueCodec>) {
            sink.put(keySlice, rocksdb::Slice(static_cast<const char*>(newest->payload()), newest->size()));
          } else {
            packed.reset();
            CValueCodec::pack(newest->payload(), newest->size(), packed);
            sink.put(keySlice, rocksdb::Slice(packed.data<const char>(), packed.sizeOf()));
          }
          written++;
        } else if (oldest->mayExistBelow()) {
          sink.del(keySlice);
          written++;
        } else {
          annihilated++;
        }
      }
    }

    sink.finish();
    LOG_F(1, "%s: shard %zu flushed %zu layers, %zu records, %zu pairs annihilated",
          this->Name_.c_str(), shardIndex, count, written, annihilated);
  }
};

}

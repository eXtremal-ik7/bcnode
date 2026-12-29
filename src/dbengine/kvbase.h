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

#include "dbengine/kvsegment.h"
#include "dbengine/kvstore.h"
#include "common/xvector.h"
#include "p2putils/xmstream.h"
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
  using CSortedSink = typename CKvStore<CKey>::CSortedSink;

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

  // See CKvEngine::findRun
  template<typename F>
  bool findRun(const std::vector<CKey> &keys, size_t prefixSize, F &&callback) const requires std::is_void_v<CValueCodec> {
    CKvGuard<CKey> guard = this->Engine_.guard();
    return this->Engine_.findRun(guard, keys.data(), keys.size(), prefixSize, callback);
  }

  void writeLayer(rocksdb::DB *db, size_t shardIndex, const CLayer<CKey> *layer, const BaseBlob<256> &stamp) final {
    writeFolded(db, shardIndex, &layer, 1, stamp);
  }

  void writeLayers(rocksdb::DB *db, size_t shardIndex, const CLayer<CKey> *const *layers, size_t count) final {
    writeFolded(db, shardIndex, layers, count, layers[count - 1]->Stamp);
  }

private:
  // Sealed layers, oldest first, as one batch in memcmp order of keys - what the memtable insert
  // hint and a file want. The newest version of a key decides: a Put, or for a tombstone a Delete
  // - but only when the oldest version here admits the key below it, so a pair made in one layer
  // and ended in a later one costs nothing
  void writeFolded(rocksdb::DB *db, size_t shardIndex, const CLayer<CKey> *const *layers, size_t count, const BaseBlob<256> &stamp) {
    size_t records = 0;
    size_t bound = 64;
    for (size_t k = 0; k < count; k++) {
      layers[k]->buildScattered();
      records += layers[k]->used();
      bound += layers[k]->BatchBytesBound;
    }
    CSortedSink sink(*this, db, records, bound, stamp);
    xmstream packed;

    size_t written = 0;
    size_t annihilated = 0;
    kvForEachKey(layers, count, [&](const CKey *key, const CGenRecord *const *recs, size_t n) {
      const CGenRecord *oldest = recs[0];
      const CGenRecord *newest = recs[n - 1];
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
        // born and died without the disk ever hearing about it
        annihilated++;
      }
    });

    sink.finish();
    LOG_F(1, "%s: shard %zu flushed %zu layers, %zu records, %zu pairs annihilated",
          this->Name_.c_str(), shardIndex, count, written, annihilated);
  }
};

// The segment layers of a key-value store whose values are plain records of one size. The sink
// has the verbs of CKvWriter, so one walk of a block fills either the live era or a segment
template<typename CKey, typename CValue>
class CKvSegmentWrites {
public:
  struct COp {
    uint32_t Flags;
    CValue Value;
  };
  using CBuilder = CKvSegmentBuilder<CKey, COp>;

  class CSink {
  public:
    explicit CSink(typename CBuilder::CSink &sink) : Sink_(sink) {}
    void putNew(const CKey &key, const void *data, size_t size) { put(key, data, size, 0); }
    void putRestore(const CKey &key, const void *data, size_t size) { put(key, data, size, CGenRecord::MayExistBelowFlag); }
    void erase(const CKey &key) {
      COp op;
      op.Flags = CGenRecord::TombstoneFlag;
      memset(static_cast<void*>(&op.Value), 0, sizeof(CValue));
      Sink_.add(key, op);
    }

  private:
    void put(const CKey &key, const void *data, [[maybe_unused]] size_t size, uint32_t flags) {
      assert(size == sizeof(CValue));
      COp op;
      op.Flags = flags;
      memcpy(static_cast<void*>(&op.Value), data, sizeof(CValue));
      Sink_.add(key, op);
    }

    typename CBuilder::CSink &Sink_;
  };

  // The last write of a key wins. May-exist-below as the live era keeps it: a tombstone with
  // nothing before it here, or any write that admitted layers below
  struct CFold {
    using CRef = typename CBuilder::CRef;
    static size_t size(const CRef *run, size_t count) {
      return (run[count - 1].Entry->Op.Flags & CGenRecord::TombstoneFlag) ? 0 : sizeof(CValue);
    }
    static uint32_t flags(const CRef *run, size_t count) {
      bool mayExistBelow = (run[0].Entry->Op.Flags & CGenRecord::TombstoneFlag) != 0;
      for (size_t i = 0; i < count; i++)
        mayExistBelow |= (run[i].Entry->Op.Flags & CGenRecord::MayExistBelowFlag) != 0;
      return (run[count - 1].Entry->Op.Flags & CGenRecord::TombstoneFlag) | (mayExistBelow ? CGenRecord::MayExistBelowFlag : 0);
    }
    static void write(void *dst, const CRef *run, size_t count) {
      const COp &last = run[count - 1].Entry->Op;
      if (!(last.Flags & CGenRecord::TombstoneFlag))
        memcpy(dst, &last.Value, sizeof(CValue));
    }
  };

  // walk(unit, sink): the writes of a unit; weight(unit): its share of the walk
  template<std::invocable<size_t> CWeight, std::invocable<size_t, CSink&> CWalk>
  std::unique_ptr<CKvSegmentLayers<CKey>> build(CParallelRunner &runner, size_t unitsNum, size_t shardsNum, bool shardByPrefix,
                                               CWeight &&weight, CWalk &&walk) {
    return Builder_.build(runner, unitsNum, shardsNum, shardByPrefix, 0, weight,
                          [&walk](size_t unit, typename CBuilder::CSink &raw) {
      CSink sink(raw);
      walk(unit, sink);
    }, CFold());
  }

private:
  CBuilder Builder_;
};

// The same for values of any size: the walk copies a value to the bytes of its chunk
template<typename CKey>
class CKvSegmentBlobWrites {
public:
  struct COp {
    const void *Data;
    uint32_t Size;
    uint32_t Flags;
  };
  using CBuilder = CKvSegmentBuilder<CKey, COp>;

  class CSink {
  public:
    explicit CSink(typename CBuilder::CSink &sink) : Sink_(sink) {}
    void putNew(const CKey &key, const void *data, size_t size) { put(key, data, size, 0); }
    void putRestore(const CKey &key, const void *data, size_t size) { put(key, data, size, CGenRecord::MayExistBelowFlag); }
    void erase(const CKey &key) { Sink_.add(key, COp{nullptr, 0, CGenRecord::TombstoneFlag}); }

  private:
    void put(const CKey &key, const void *data, size_t size, uint32_t flags) {
      void *copy = Sink_.alloc(size);
      memcpy(copy, data, size);
      Sink_.add(key, COp{copy, static_cast<uint32_t>(size), flags});
    }

    typename CBuilder::CSink &Sink_;
  };

  // As CKvSegmentWrites::CFold: the last write wins
  struct CFold {
    using CRef = typename CBuilder::CRef;
    static size_t size(const CRef *run, size_t count) { return run[count - 1].Entry->Op.Size; }
    static uint32_t flags(const CRef *run, size_t count) {
      bool mayExistBelow = (run[0].Entry->Op.Flags & CGenRecord::TombstoneFlag) != 0;
      for (size_t i = 0; i < count; i++)
        mayExistBelow |= (run[i].Entry->Op.Flags & CGenRecord::MayExistBelowFlag) != 0;
      return (run[count - 1].Entry->Op.Flags & CGenRecord::TombstoneFlag) | (mayExistBelow ? CGenRecord::MayExistBelowFlag : 0);
    }
    static void write(void *dst, const CRef *run, size_t count) {
      const COp &last = run[count - 1].Entry->Op;
      memcpy(dst, last.Data, last.Size);
    }
  };

  // walk(unit, sink): the writes of a unit; weight(unit): its share of the walk
  template<std::invocable<size_t> CWeight, std::invocable<size_t, CSink&> CWalk>
  std::unique_ptr<CKvSegmentLayers<CKey>> build(CParallelRunner &runner, size_t unitsNum, size_t shardsNum, bool shardByPrefix,
                                               CWeight &&weight, CWalk &&walk) {
    return Builder_.build(runner, unitsNum, shardsNum, shardByPrefix, 0, weight,
                          [&walk](size_t unit, typename CBuilder::CSink &raw) {
      CSink sink(raw);
      walk(unit, sink);
    }, CFold());
  }

private:
  CBuilder Builder_;
};

}

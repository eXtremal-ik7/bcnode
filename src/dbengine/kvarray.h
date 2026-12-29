// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

// Fixed-size element array with a running aggregate: every element carries in
// its Aggregate field the fold of all elements up to and including it, so a
// range read returns ready prefix sums (address history with the balance
// after each tx).
//
// A key's layer state is normalized to "trim below, then append":
//     final = below[0 : belowCount - BaseTrim] ++ Items[0 : Count]
// so a reorg that truncates the durable end and appends an alternate branch
// is an ordinary pair of operations, no rollback needed. Per layer the tail
// lives in one contiguous buffer with vector-style growth; the generation
// records are small descriptors, cumulative for the layer, so a read takes
// the newest one at its watermark and has the whole composed state - no
// replay, no per-element pointer chase. Buffers and descriptors die with the
// layer (the arena frees nothing), which keeps every pinned reader valid.
//
// CItem requirements: trivially copyable, fixed size, public Aggregate field
// with the semantics above - additive, default state is the zero.

#include "dbengine/keyfilter.h"
#include "dbengine/kvsegment.h"
#include "dbengine/kvstore.h"

#include "thirdparty/ankerl/unordered_dense.h"

#include <deque>

namespace dbengine {

// What the walk of an array database writes to: the elements of keys, in the order they are appended
template<typename T, typename CKey, typename CItem>
concept KvArraySink = requires(T &sink, const CKey &key, const CItem &item) { sink.append(key, item); };

template<typename CKey, typename CItem>
class CKvArrayBase : public CKvStore<CKey> {
private:
  using CAggregate = decltype(CItem::Aggregate);

#pragma pack(push, 1)
  // Layer-state descriptor, one generation record each: cumulative within the
  // layer, so the newest record at a watermark is the whole composed state.
  // Slots past Count belong to newer generations; a truncate caps Capacity so
  // they are never overwritten under an older reader
  struct CHeader {
    uint64_t BaseTrim;   // elements dropped from what lies below this layer
    uint64_t Count;      // elements in Items, layer-relative running Aggregate
    uint64_t Capacity;   // Items slots; Count == Capacity forbids in-place append
    CItem *Items;        // the layer's contiguous tail of this key
  };

  struct CChunkKey {
    CKey Key;
    uint32_t Index;
  };

  // Per-key metadata row: element count plus the aggregate of the last durable
  // element - the rebase point for the unflushed windows. Written only once the
  // array outgrows a chunk; below that the chunk answers both (flushComposed)
  struct CMetadata {
    int64_t Count;
    CAggregate Aggregate;
  };
#pragma pack(pop)

  // One layer's surviving tail piece in a composed read
  struct CTailSegment {
    const CItem *Items;
    uint64_t Count;
  };

  static rocksdb::Slice slice(const CChunkKey &key) {
    return rocksdb::Slice(reinterpret_cast<const char*>(&key), sizeof(CChunkKey));
  }

  class MergeOperator : public rocksdb::MergeOperator {
    virtual bool FullMerge(const rocksdb::Slice&,
                           const rocksdb::Slice *existing_value,
                           const std::deque<std::string> &operand_list,
                           std::string *new_value,
                           rocksdb::Logger*) const override {
      if (existing_value)
        new_value->assign(existing_value->data(), existing_value->data() + existing_value->size());
      else
        new_value->clear();
      for (const auto &operand: operand_list) {
        assert(operand.size() >= 8);

        uint64_t offset = *reinterpret_cast<const uint64_t*>(operand.data());
        uint64_t requiredSize = offset + operand.size() - sizeof(uint64_t);
        if (new_value->size() < requiredSize)
          new_value->resize(requiredSize);

        memcpy(new_value->data() + offset, operand.data() + sizeof(uint64_t), operand.size() - sizeof(uint64_t));
      }
      return true;
    }

    virtual bool PartialMerge(const rocksdb::Slice&,
                              const rocksdb::Slice &left,
                              const rocksdb::Slice &right,
                              std::string *out,
                              rocksdb::Logger*) const override {
      assert(left.size() >= 8);
      assert(right.size() >= 8);
      const uint64_t leftChunkOffset = *reinterpret_cast<const uint64_t*>(left.data());
      const uint64_t rightChunkOffset = *reinterpret_cast<const uint64_t*>(right.data());
      const size_t leftBytes = left.size() - sizeof(uint64_t);
      const size_t rightBytes = right.size() - sizeof(uint64_t);
      // The right one continues the left or, after a trim, starts inside it and overwrites its
      // end: one operand then, the bytes FullMergeV2 would leave. Anything else stays stacked
      if (rightChunkOffset < leftChunkOffset || rightChunkOffset > leftChunkOffset + leftBytes)
        return false;

      const size_t at = sizeof(uint64_t) + static_cast<size_t>(rightChunkOffset - leftChunkOffset);
      out->assign(left.data(), left.data() + left.size());
      if (out->size() < at + rightBytes)
        out->resize(at + rightBytes);
      memcpy(out->data() + at, right.data() + sizeof(uint64_t), rightBytes);
      return true;
    }

    // Recorded in the SST files of every existing database - the name of the
    // class that is gone, and it stays that way: renaming it means a reindex
    virtual const char* Name() const override {
      return "CBaseArrayAggregated";
    }
  };

public:
  CKvArrayBase(const std::string &name, size_t chunkSize) :
    CKvStore<CKey>(name), ChunkSize_(chunkSize) {}

  // The flusher dispatches the folds implemented at this level: stop it
  // while the dispatch is still valid (~CKvStore's shutdown is a no-op then)
  ~CKvArrayBase() override { this->Engine_.shutdown(); }

  rocksdb::MergeOperator *mergeOperator() final { return new MergeOperator(); }

  void configure(config4cpp::Configuration *cfg) final {
    // A map per shard, as a flusher is: the cap is shared out evenly
    MetaCaches_.resize(this->BaseCfg_.ShardsNum);
    MetaCacheCapBytes_ = (static_cast<size_t>(cfg->lookupInt(this->Name_.c_str(), "metaCacheMb", 4096)) << 20) / this->BaseCfg_.ShardsNum;
    if (!this->FreshAtOpen_)
      dropMetaCache();
  }

  // The compaction is held for as long as a sync goes, and the cache is for the sync alone: it
  // takes gigabytes, and the live blocks are flushed once in days
  void setAutoCompaction(bool enabled) {
    if (enabled) {
      // The flushers are idle after it: the caller is the one who feeds them
      this->flush();
      dropMetaCache();
    } else {
      UseMetaCache_.store(true, std::memory_order_relaxed);
    }
    CKvStore<CKey>::setAutoCompaction(enabled);
  }

  // Fill cursor of a tail: elements arrive carrying their delta in Aggregate and
  // land folded into the layer-relative running sum, rebased to absolute values
  // at flush. Holds that sum, so the caller hands over one element at a time
  class CTailWriter {
  public:
    CTailWriter() = default;
    CTailWriter(CItem *cursor, const CAggregate &running) : Cursor_(cursor), Running_(running) {}

    void append(const CItem &item) {
      Running_ += item.Aggregate;
      *Cursor_ = item;
      Cursor_->Aggregate = Running_;
      Cursor_++;
    }

  private:
    CItem *Cursor_ = nullptr;
    CAggregate Running_{};
  };

  // The key's tail elements of this unit, appended to the layer's contiguous
  // buffer: in place while the capacity lasts - the slots past the committed
  // Count are invisible to every reader - or into a doubled buffer with the
  // prefix copied, the outgrown one stays behind for pinned readers. Filling
  // the elements after the call is legal: the generation is uncommitted
  CTailWriter allocTail(CKvWriter<CKey> &writer, const CKey &key, size_t count) {
    const size_t hash = writer.hashOf(key);
    // A second tail for one key would drop the elements of the first: the
    // descriptor of an uncommitted unit is replaced, not chained over
    assert(!writer.findOwn(key, hash) && "key already has a tail in this unit");
    CItem *cursor = nullptr;
    CAggregate running{};
    writer.putWith(key, hash, sizeof(CHeader), [&](void *dst, const CGenRecord *prevRec) {
      CHeader *header = static_cast<CHeader*>(dst);
      const CHeader *prev = prevRec ? static_cast<const CHeader*>(prevRec->payload()) : nullptr;
      const uint64_t prevCount = prev ? prev->Count : 0;
      header->BaseTrim = prev ? prev->BaseTrim : 0;
      header->Count = prevCount + count;
      if (prev && header->Count <= prev->Capacity) {
        header->Capacity = prev->Capacity;
        header->Items = prev->Items;
      } else {
        // Exact on first touch - the unit's count is known up front - then
        // doubled, so the copies stay amortized O(1) per element
        header->Capacity = std::max<uint64_t>(header->Count, 2 * (prev ? prev->Capacity : 0));
        header->Items = static_cast<CItem*>(writer.allocRaw(key, hash, header->Capacity * sizeof(CItem)));
        if (prevCount)
          memcpy(static_cast<void*>(header->Items), prev->Items, prevCount * sizeof(CItem));
      }
      cursor = header->Items + prevCount;
      if (prevCount)
        running = header->Items[prevCount - 1].Aggregate;
    });
    return CTailWriter(cursor, running);
  }

  // The segment side of allocTail(): a layer built by waves. A key's elements arrive one by one
  // in chain order, each carrying its delta in Aggregate; its tail lies right after its descriptor
  using CSegmentBuilder = CKvSegmentBuilder<CKey, CItem>;

  class CSegmentSink {
  public:
    explicit CSegmentSink(typename CSegmentBuilder::CSink &sink) : Sink_(sink) {}
    void append(const CKey &key, const CItem &item) { Sink_.add(key, item); }

  private:
    typename CSegmentBuilder::CSink &Sink_;
  };

  struct CSegmentFold {
    using CRef = typename CSegmentBuilder::CRef;
    static size_t size(const CRef*, size_t count) { return sizeof(CHeader) + count * sizeof(CItem); }
    static uint32_t flags(const CRef*, size_t) { return 0; }
    static void write(void *dst, const CRef *run, size_t count) {
      CHeader *header = static_cast<CHeader*>(dst);
      header->BaseTrim = 0;
      header->Count = count;
      header->Capacity = count;
      header->Items = reinterpret_cast<CItem*>(header + 1);
      CTailWriter tail(header->Items, CAggregate{});
      for (size_t i = 0; i < count; i++)
        tail.append(run[i].Entry->Op);
    }
  };

  // walk(unit, sink): the elements of a unit; weight(unit): its share of the walk
  template<std::invocable<size_t> CWeight, std::invocable<size_t, CSegmentSink&> CWalk>
  std::unique_ptr<CKvSegmentLayers<CKey>> buildSegmentLayers(CParallelRunner &runner, size_t unitsNum, unsigned prefixSkipBits,
                                                            CWeight &&weight, CWalk &&walk) {
    return SegmentBuilder_.build(runner, unitsNum, this->engineShardsNum(), this->engineShardByPrefix(), prefixSkipBits, weight,
                                 [&walk](size_t unit, typename CSegmentBuilder::CSink &raw) {
      CSegmentSink sink(raw);
      walk(unit, sink);
    }, CSegmentFold());
  }

  // Drop the last count elements. The layer's tail goes first, only what is
  // left over is charged to what lies below the layer. No copy: the new
  // descriptor sees a shorter prefix of the same buffer
  void truncate(CKvWriter<CKey> &writer, const CKey &key, size_t count) {
    const size_t hash = writer.hashOf(key);
    writer.putWith(key, hash, sizeof(CHeader), [count](void *dst, const CGenRecord *prevRec) {
      CHeader *header = static_cast<CHeader*>(dst);
      const CHeader *prev = prevRec ? static_cast<const CHeader*>(prevRec->payload()) : nullptr;
      const uint64_t prevCount = prev ? prev->Count : 0;
      const uint64_t fromTail = std::min<uint64_t>(count, prevCount);
      header->BaseTrim = (prev ? prev->BaseTrim : 0) + (count - fromTail);
      header->Count = prevCount - fromTail;
      // The dropped slots stay visible to older generations: cap the buffer,
      // the next append reallocates instead of overwriting them
      header->Capacity = header->Count;
      header->Items = prev ? prev->Items : nullptr;
    });
  }

  bool query(const CKey &key, size_t from, size_t count, xmstream &result, size_t *totalCount) {
    return query(this->Engine_.guard(), key, from, count, result, totalCount);
  }

  // Several reads under one guard see the same array
  bool query(const CKvGuard<CKey> &guard, const CKey &key, size_t from, size_t count, xmstream &result, size_t *totalCount) {
    if (count == 0)
      return false;

    const size_t hash = std::hash<CKey>()(key);
    const auto &shard = this->Engine_.shard(guard, fastrange(hash, this->BaseCfg_.ShardsNum));
    rocksdb::DB *storage = shard.Disk.get()->Db;

    // The layers of this revision composed into surviving segments, oldest
    // first: below them is exactly what its snapshot holds
    std::vector<CTailSegment> segments;
    uint64_t baseTrim = 0;
    const uint64_t tailCount = compose(shard, key, hash, baseTrim, segments);

    size_t firstChunk = from / ChunkSize_;
    size_t lastChunk = (from + count - 1) / ChunkSize_;

    // Metadata, data chunks and the boundary chunk come from the revision's
    // snapshot, the same one the layers above were chosen against
    rocksdb::ReadOptions readOptions;
    readOptions.snapshot = shard.Disk.get()->Snapshot;
    bool ok = true;

    // An array of one chunk carries no metadata row: chunk 0 describes itself,
    // so a page starting past it still has to be told how long the array is
    const bool needChunkZero = firstChunk != 0;

    std::vector<std::string> readResult;
    {
      std::vector<CChunkKey> chunkKeys;
      std::vector<rocksdb::Slice> allKeySlices;

      // add metadata key
      allKeySlices.push_back(rocksdb::Slice(reinterpret_cast<const char*>(&key), sizeof(CKey)));
      // add keys for all chunks
      for (size_t chunkId = firstChunk; chunkId <= lastChunk; chunkId++) {
        CChunkKey &k = chunkKeys.emplace_back();
        k.Key = key;
        k.Index = xhtobe<uint32_t>(static_cast<uint32_t>(chunkId));
      }
      if (needChunkZero) {
        CChunkKey &k = chunkKeys.emplace_back();
        k.Key = key;
        k.Index = xhtobe<uint32_t>(0);
      }
      for (const auto &k: chunkKeys)
        allKeySlices.push_back(slice(k));

      auto metadataReadResult = storage->MultiGet(readOptions, allKeySlices, &readResult);
      for (const rocksdb::Status &status: metadataReadResult) {
        if (!status.ok() && !status.IsNotFound()) {
          LOG_F(ERROR, "%s: can't read an array: %s", this->Name_.c_str(), status.ToString().c_str());
          return false;
        }
      }
      // Missing metadata is not an error: the key may live only in the windows
      if (!metadataReadResult[0].ok())
        readResult[0].clear();
    }

    int64_t durableCount = 0;
    CAggregate durableAggregate{};
    if (readResult[0].size() == sizeof(CMetadata)) {
      const CMetadata *meta = reinterpret_cast<const CMetadata*>(readResult[0].data());
      durableCount = meta->Count;
      durableAggregate = meta->Aggregate;
    } else {
      const std::string &chunkZero = readResult[needChunkZero ? readResult.size() - 1 : 1];
      if (chunkZero.size() >= sizeof(CItem)) {
        durableCount = chunkZero.size() / sizeof(CItem);
        durableAggregate = reinterpret_cast<const CItem*>(chunkZero.data())[durableCount - 1].Aggregate;
      }
    }

    const int64_t baseCount = durableCount - static_cast<int64_t>(baseTrim);
    CAggregate baseAggregate = durableAggregate;

    if (baseCount < 0) {
      LOG_F(ERROR, "%s: window trims %llu elements of an array holding %lld", this->Name_.c_str(),
            static_cast<unsigned long long>(baseTrim), static_cast<long long>(durableCount));
      ok = false;
    } else if (baseTrim) {
      // The durable end moved: the rebase point is the element that survived
      baseAggregate = CAggregate{};
      if (baseCount > 0 && !aggregateAt(storage, readOptions, key, baseCount - 1, baseAggregate)) {
        LOG_F(ERROR, "%s: can't read back the aggregate of element %lld", this->Name_.c_str(),
              static_cast<long long>(baseCount - 1));
        ok = false;
      }
    }

    if (ok) {
      // Disk range, bounded by the surviving prefix and not by the durable
      // count: after a trim the last chunk keeps stale bytes past the end
      int64_t onDiskAvailable = std::min((int64_t)(from + count), baseCount) - static_cast<int64_t>(from);
      int64_t inMemoryOffset = std::max(static_cast<int64_t>(from) - baseCount, (int64_t)0);
      int64_t remaining = count;
      *totalCount = static_cast<size_t>(baseCount) + tailCount;

      if (onDiskAvailable > 0) {
        int64_t chunkOffset = from % ChunkSize_;
        int64_t diskRemaining = onDiskAvailable;
        for (size_t chunkId = firstChunk, index = 1; chunkId <= lastChunk && diskRemaining > 0; chunkId++, index++) {
          const char *chunkData = readResult[index].data();
          int64_t elementsNum = readResult[index].size() / sizeof(CItem);
          int64_t available = elementsNum - chunkOffset;
          if (available <= 0)
            break;
          int64_t needToRead = std::min(available, diskRemaining);

          memcpy(result.reserve(needToRead * sizeof(CItem)), chunkData + chunkOffset * sizeof(CItem), needToRead * sizeof(CItem));
          diskRemaining -= needToRead;
          remaining -= needToRead;
          chunkOffset = 0;
        }
      }

      // Composed tail: segment sums are layer-relative, each segment rebased
      // onto the last element surviving below it
      int64_t skip = inMemoryOffset;
      CAggregate segmentBase = baseAggregate;
      for (const CTailSegment &seg: segments) {
        if (remaining <= 0)
          break;
        const CAggregate last = seg.Items[seg.Count - 1].Aggregate;
        if (skip >= static_cast<int64_t>(seg.Count)) {
          skip -= seg.Count;
          segmentBase += last;
          continue;
        }
        const int64_t needToRead = std::min<int64_t>(seg.Count - skip, remaining);
        CItem *items = static_cast<CItem*>(result.reserve(needToRead * sizeof(CItem)));
        memcpy(static_cast<void*>(items), seg.Items + skip, needToRead * sizeof(CItem));
        for (int64_t i = 0; i < needToRead; i++)
          items[i].Aggregate += segmentBase;
        remaining -= needToRead;
        segmentBase += last;
        skip = 0;
      }
    }

    return ok;
  }

protected:
  void writeLayer(rocksdb::DB *db, size_t shardIndex, const CLayer<CKey> *layer, const BaseBlob<256> &stamp) final {
    flushLayers(db, shardIndex, &layer, 1, stamp);
  }

  void writeLayers(rocksdb::DB *db, size_t shardIndex, const CLayer<CKey> *const *layers, size_t count) final {
    flushLayers(db, shardIndex, layers, count, layers[count - 1]->Stamp);
  }

private:
  // Sealed layers, oldest first, as one flush: the descriptors of a key composed the way a read
  // composes them. The key of one layer gives its buffer where it lies; the pieces of a key of
  // several are poured into one tail, the running sums carried from piece to piece
  void flushLayers(rocksdb::DB *db, size_t shardIndex, const CLayer<CKey> *const *layers, size_t count, const BaseBlob<256> &stamp) {
    std::vector<const CKey*> keys;
    std::vector<uint64_t> trims;
    std::vector<const CItem*> tails;
    std::vector<uint64_t> counts;
    // The poured tails, and which keys they belong to: the buffer moves while it grows
    std::vector<CItem> joined;
    std::vector<std::pair<size_t, size_t>> joinedAt;
    std::vector<CTailSegment> segments;
    kvForEachKey(layers, count, [&](const CKey *key, const CGenRecord *const *recs, size_t n) {
      uint64_t trim = 0;
      segments.clear();
      for (size_t i = 0; i < n; i++)
        composeLayer(static_cast<const CHeader*>(recs[i]->payload()), trim, segments);
      uint64_t tailCount = 0;
      for (const CTailSegment &segment: segments)
        tailCount += segment.Count;

      keys.push_back(key);
      trims.push_back(trim);
      counts.push_back(tailCount);
      if (segments.size() < 2) {
        tails.push_back(segments.empty() ? nullptr : segments[0].Items);
        return;
      }

      joinedAt.emplace_back(tails.size(), joined.size());
      tails.push_back(nullptr);
      CAggregate base{};
      for (const CTailSegment &segment: segments) {
        const size_t at = joined.size();
        joined.resize(at + segment.Count);
        rebase(joined.data() + at, segment.Items, segment.Count, base);
        base = joined.back().Aggregate;
      }
    });
    for (const auto &[index, offset]: joinedAt)
      tails[index] = joined.data() + offset;

    flushComposed(db, shardIndex, stamp, keys, trims, tails, counts);
  }

  // Disk half of the flush: one composed trim-and-append per key, in key order
  void flushComposed(rocksdb::DB *db,
                     size_t shardIndex,
                     const BaseBlob<256> &stamp,
                     const std::vector<const CKey*> &allKeys,
                     const std::vector<uint64_t> &allTrims,
                     const std::vector<const CItem*> &allTails,
                     const std::vector<uint64_t> &allTailCount) {
    // The flusher is the only writer of the metadata rows, so what the map holds is exact. On a
    // database born empty it starts as every key there is, and a miss proves absence; {0,0} ≡
    // NotFound. Once full it keeps the keys written last, a filter of every key ever written
    // answers for the new ones, and only the rest go to the disk. A database that had rows before
    // this run has no such filter: there every miss is a read
    const bool useCache = UseMetaCache_.load(std::memory_order_relaxed);
    constexpr size_t metaEntryBytes = sizeof(std::pair<CKey, CMetadata>) + 16;
    CMetaCache &cache = MetaCaches_[shardIndex];
    const size_t capKeys = MetaCacheCapBytes_ / metaEntryBytes;
    if (useCache && cache.Complete && cache.Map.size() + allKeys.size() > capKeys) {
      LOG_F(INFO, "%s: metadata map of shard %zu is full at %zu keys", this->Name_.c_str(), shardIndex, cache.Map.size());
      cache.Complete = false;
      // The map stops being every key of the shard; the filter takes the proof of absence over
      for (const auto &entry: cache.Map)
        cache.Known.insert(KeyHash()(entry.first));
    }
    const bool complete = useCache && cache.Complete;
    // No rehash mid-batch: the value pointers in durable survive the inserts. In steps: a
    // reserve to the exact size would move the whole map on every batch
    if (complete && cache.Map.size() + allKeys.size() > cache.Map.values().capacity())
      cache.Map.reserve(std::max(cache.Map.size() + allKeys.size(), std::min(capKeys, 2 * cache.Map.values().capacity())));
    std::vector<CMetadata*> durable(allKeys.size(), nullptr);
    std::vector<uint32_t> missIndex;
    std::vector<rocksdb::Slice> missSlices;
    // A miss asks for chunk 0, not for the row: it answers both questions at
    // once and costs the same one key. Only a chunk 0 filled to the brim leaves
    // the count open, and those keys - 0.5% - are asked about in a second round
    std::vector<CChunkKey> missChunkKeys;
    missChunkKeys.reserve(allKeys.size());
    // Keys the filter has never been given are new: nothing to read, an empty array to append to
    std::vector<CMetadata> absent;
    absent.reserve(allKeys.size());
    // Keys the full map does not hold: they enter it after the batch, in place of its oldest
    std::vector<uint32_t> uncached;
    for (size_t i = 0; i < allKeys.size(); i++) {
      if (complete) {
        auto [it, inserted] = cache.Map.try_emplace(*allKeys[i], CMetadata{});
        durable[i] = &it->second;
        continue;
      }
      if (useCache) {
        auto it = cache.Map.find(*allKeys[i]);
        if (it != cache.Map.end()) {
          durable[i] = &it->second;
          continue;
        }
        uncached.push_back(static_cast<uint32_t>(i));
        if (cache.KnowsAll) {
          const uint64_t hash = KeyHash()(*allKeys[i]);
          if (!cache.Known.mayContain(hash)) {
            cache.Known.insert(hash);
            durable[i] = &absent.emplace_back();
            continue;
          }
        }
      }
      missIndex.push_back(static_cast<uint32_t>(i));
      CChunkKey &chunkKey = missChunkKeys.emplace_back();
      chunkKey.Key = *allKeys[i];
      chunkKey.Index = xhtobe<uint32_t>(0);
      missSlices.push_back(slice(chunkKey));
    }

    // The chunks read here and the boundary chunks of trimmed keys are one
    // consistent view. The keys leave kvSortBucket in memcmp order - the
    // comparator's own, kept by the filtering above - so sorted_input spares
    // rocksdb its per-call sort
    std::vector<rocksdb::PinnableSlice> chunkZero(missSlices.size());
    std::vector<rocksdb::Status> chunkZeroStatus(missSlices.size());
    rocksdb::ReadOptions readOptions;
    readOptions.snapshot = db->GetSnapshot();
    if (!missSlices.empty())
      readCold(db, readOptions, missSlices.size(), missSlices.data(), chunkZero.data(), chunkZeroStatus.data());

    std::vector<CMetadata> scratchMeta(missIndex.size());
    std::vector<uint32_t> spilled;   // chunk 0 full: the count lives in a row after all
    for (size_t m = 0; m < missIndex.size(); m++) {
      CMetadata &slot = scratchMeta[m];
      slot = {};
      if (chunkZeroStatus[m].ok() && chunkZero[m].size() >= sizeof(CItem)) {
        slot.Count = chunkZero[m].size() / sizeof(CItem);
        slot.Aggregate = reinterpret_cast<const CItem*>(chunkZero[m].data())[slot.Count - 1].Aggregate;
        if (slot.Count == static_cast<int64_t>(ChunkSize_))
          spilled.push_back(static_cast<uint32_t>(m));
      }
      durable[missIndex[m]] = &slot;
    }

    if (!spilled.empty()) {
      std::vector<rocksdb::Slice> rowSlices;
      rowSlices.reserve(spilled.size());
      for (uint32_t m: spilled)
        rowSlices.emplace_back((const char*)allKeys[missIndex[m]], sizeof(CKey));
      std::vector<rocksdb::PinnableSlice> rows(rowSlices.size());
      std::vector<rocksdb::Status> rowStatus(rowSlices.size());
      readCold(db, readOptions, rowSlices.size(), rowSlices.data(), rows.data(), rowStatus.data());
      for (size_t r = 0; r < spilled.size(); r++) {
        // No row means the array ends exactly at the chunk boundary
        if (rowStatus[r].ok() && rows[r].size() == sizeof(CMetadata))
          scratchMeta[spilled[r]] = *reinterpret_cast<const CMetadata*>(rows[r].data());
      }
    }

    // Reserved once: without it the batch string of a whole layer doubles
    // its way up through a few hundred MB of memcpy
    size_t batchBound = 64;
    for (size_t i = 0; i < allKeys.size(); i++) {
      batchBound += sizeof(CKey) + sizeof(CMetadata) + 16
                  + allTailCount[i] * sizeof(CItem)
                  + (allTailCount[i] / ChunkSize_ + 2) * (sizeof(CChunkKey) + 24);
    }
    // Rows leave the loop below in key order: the row of a key, then its chunks by index
    typename CKvStore<CKey>::CSortedSink sink(*this, db, allKeys.size(), batchBound, stamp);

    // Absolute aggregates are built here and never written into a published
    // window: a query running concurrently keeps reading window-relative sums
    std::vector<uint8_t> scratch;

    for (size_t i = 0; i < allKeys.size(); i++) {
      const uint64_t headerBaseTrim = allTrims[i];
      const CItem *tailItems = allTails[i];
      const uint64_t headerTailCount = allTailCount[i];

      const int64_t durableCount = durable[i]->Count;
      const CAggregate durableAggregate = durable[i]->Aggregate;

      const int64_t baseCount = durableCount - static_cast<int64_t>(headerBaseTrim);
      const int64_t newCount = baseCount + static_cast<int64_t>(headerTailCount);

      // Fail closed: a batch that trims more than the array holds means the
      // operations reaching this database no longer describe one chain, and
      // clamping it would silently write an array nobody can rebuild
      if (baseCount < 0) {
        LOG_F(ERROR, "%s: shard %zu, window trims %llu elements of an array holding %lld",
              this->Name_.c_str(), shardIndex,
              static_cast<unsigned long long>(headerBaseTrim), static_cast<long long>(durableCount));
        abort();
      }

      // The rebase point of the batch: the aggregate of the last element that
      // survived the trim, read back from its chunk when the trim moved it
      CAggregate baseAggregate = durableAggregate;
      if (headerBaseTrim) {
        baseAggregate = CAggregate{};
        if (baseCount > 0 && !aggregateAt(db, readOptions, *allKeys[i], baseCount - 1, baseAggregate)) {
          LOG_F(ERROR, "%s: shard %zu, can't read back the aggregate of element %lld",
                this->Name_.c_str(), shardIndex, static_cast<long long>(baseCount - 1));
          abort();
        }
      }

      const CAggregate newAggregate = headerTailCount
        ? baseAggregate + tailItems[headerTailCount - 1].Aggregate : baseAggregate;

      // Metadata update, the resident copy in step with the batch. The row is
      // written only for an array that outgrew one chunk: below that the chunk
      // describes itself - length is the count, last element the aggregate -
      // and 99% of the keys never leave it
      const bool wantRow = newCount > static_cast<int64_t>(ChunkSize_);
      const bool hadRow = durableCount > static_cast<int64_t>(ChunkSize_);
      {
        rocksdb::Slice keySlice(reinterpret_cast<const char*>(allKeys[i]), sizeof(CKey));
        CMetadata &cached = *durable[i];
        cached.Count = newCount;
        cached.Aggregate = newCount ? newAggregate : CAggregate{};
        if (wantRow)
          sink.put(keySlice, rocksdb::Slice(reinterpret_cast<const char*>(&cached), sizeof(cached)));
        else if (hadRow)
          sink.del(keySlice);
      }

      // A trim leaves bytes past the end of the last chunk, harmless while a
      // row caps the count - but here the length is the count, so the chunk is
      // rewritten whole. Merge operands can only extend. Disconnects are rare
      if (headerBaseTrim && newCount > 0 && !wantRow) {
        CChunkKey chunkKey;
        chunkKey.Key = *allKeys[i];
        chunkKey.Index = xhtobe<uint32_t>(0);

        scratch.resize(static_cast<size_t>(newCount) * sizeof(CItem));
        if (baseCount) {
          std::string chunkData;
          if (!db->Get(readOptions, slice(chunkKey), &chunkData).ok() ||
              chunkData.size() < static_cast<size_t>(baseCount) * sizeof(CItem)) {
            LOG_F(ERROR, "%s: shard %zu, can't read back the surviving %lld elements",
                  this->Name_.c_str(), shardIndex, static_cast<long long>(baseCount));
            abort();
          }
          memcpy(scratch.data(), chunkData.data(), static_cast<size_t>(baseCount) * sizeof(CItem));
        }
        if (headerTailCount)
          rebase(scratch.data() + static_cast<size_t>(baseCount) * sizeof(CItem), tailItems, headerTailCount, baseAggregate);
        sink.put(slice(chunkKey), rocksdb::Slice(reinterpret_cast<const char*>(scratch.data()), scratch.size()));
      } else if (headerTailCount) {
        size_t remaining = headerTailCount;
        size_t taken = 0;
        int64_t offset = baseCount;

        // A partial chunk at the boundary is patched in place by an offset
        // merge operand, whole chunks are written outright: past the boundary
        // the new branch overwrites the trimmed one element for element
        if (offset % static_cast<int64_t>(ChunkSize_)) {
          size_t writeSize = std::min(remaining, ChunkSize_ - static_cast<size_t>(offset % ChunkSize_));
          uint64_t chunkOffset = sizeof(CItem) * static_cast<uint64_t>(offset % ChunkSize_);
          scratch.resize(sizeof(uint64_t) + writeSize * sizeof(CItem));
          memcpy(scratch.data(), &chunkOffset, sizeof(chunkOffset));
          rebase(scratch.data() + sizeof(uint64_t), tailItems + taken, writeSize, baseAggregate);

          CChunkKey chunkKey;
          chunkKey.Key = *allKeys[i];
          chunkKey.Index = xhtobe<uint32_t>(static_cast<uint32_t>(offset / ChunkSize_));
          sink.merge(slice(chunkKey), rocksdb::Slice(reinterpret_cast<const char*>(scratch.data()), scratch.size()));

          taken += writeSize;
          remaining -= writeSize;
          offset += writeSize;
        }

        while (remaining) {
          size_t writeSize = std::min(remaining, ChunkSize_);
          scratch.resize(writeSize * sizeof(CItem));
          rebase(scratch.data(), tailItems + taken, writeSize, baseAggregate);

          CChunkKey chunkKey;
          chunkKey.Key = *allKeys[i];
          chunkKey.Index = xhtobe<uint32_t>(static_cast<uint32_t>(offset / ChunkSize_));
          sink.put(slice(chunkKey), rocksdb::Slice(reinterpret_cast<const char*>(scratch.data()), scratch.size()));

          taken += writeSize;
          remaining -= writeSize;
          offset += writeSize;
        }
      }

      // Chunks entirely past the new end die whole; the last one keeps the
      // bytes past newCount, they are unreachable through the metadata count
      // and overwritten by the next append
      for (int64_t chunkIdx = chunksFor(newCount); chunkIdx < chunksFor(durableCount); chunkIdx++) {
        CChunkKey chunkKey;
        chunkKey.Key = *allKeys[i];
        chunkKey.Index = xhtobe<uint32_t>(static_cast<uint32_t>(chunkIdx));
        sink.del(slice(chunkKey));
      }
    }

    db->ReleaseSnapshot(readOptions.snapshot);
    sink.finish();

    for (uint32_t i: uncached) {
      if (cache.Map.size() >= capKeys && !cache.Map.empty()) {
        if (cache.EvictAt >= cache.Map.size())
          cache.EvictAt = 0;
        cache.Map.erase(cache.Map.begin() + static_cast<std::ptrdiff_t>(cache.EvictAt++));
      }
      if (capKeys)
        cache.Map.emplace(*allKeys[i], *durable[i]);
    }
    LOG_F(1, "%s: shard %zu flushed %zu keys (%zu disk reads, %zu resident)",
          this->Name_.c_str(), shardIndex, allKeys.size(), missSlices.size(), cache.Map.size());
  }

  // Keys the map does not hold, in key order. Each read is a wait for the disk, so the waits
  // go side by side
  static void readCold(rocksdb::DB *db, const rocksdb::ReadOptions &options, size_t count,
                       const rocksdb::Slice *keys, rocksdb::PinnableSlice *values, rocksdb::Status *statuses) {
    constexpr size_t MinKeysPerThread = 256;
    constexpr size_t MaxThreads = 8;
    auto read = [&](size_t begin, size_t end) {
      db->MultiGet(options, db->DefaultColumnFamily(), end - begin, keys + begin, values + begin, statuses + begin,
                   /*sorted_input=*/true);
    };
    const size_t threadsNum = std::clamp<size_t>(count / MinKeysPerThread, 1, MaxThreads);
    std::vector<std::thread> threads;
    for (size_t i = 1; i < threadsNum; i++)
      threads.emplace_back(read, count * i / threadsNum, count * (i + 1) / threadsNum);
    read(0, count / threadsNum);
    for (std::thread &thread: threads)
      thread.join();
  }

  // One more layer over what the layers below it composed into: its trim eats the accumulated
  // segments from the back first, the leftover reaches past the layers into the disk
  static void composeLayer(const CHeader *header, uint64_t &baseTrim, std::vector<CTailSegment> &segments) {
    uint64_t trim = header->BaseTrim;
    while (trim && !segments.empty()) {
      CTailSegment &back = segments.back();
      const uint64_t cut = std::min<uint64_t>(trim, back.Count);
      back.Count -= cut;
      trim -= cut;
      if (back.Count == 0)
        segments.pop_back();
    }
    baseTrim += trim;
    if (header->Count)
      segments.push_back({header->Items, header->Count});
  }

  // The revision's layers for one key, oldest first, the last one - the live
  // era - cut at the revision's watermark, each contributing its newest
  // descriptor. Returns the composed tail length
  static uint64_t compose(const typename CKvView<CKey>::CShardView &shard,
                          const CKey &key,
                          size_t hash,
                          uint64_t &baseTrim,
                          std::vector<CTailSegment> &segments) {
    for (size_t j = 0; j < shard.Layers.size(); j++) {
      const uint32_t watermark = j + 1 == shard.Layers.size() ? shard.Watermark : UINT32_MAX;
      const CGenRecord *rec = shard.Layers[j].get()->find(key, hash, watermark);
      if (!rec)
        continue;
      composeLayer(static_cast<const CHeader*>(rec->payload()), baseTrim, segments);
    }

    uint64_t tailCount = 0;
    for (const auto &seg: segments)
      tailCount += seg.Count;
    return tailCount;
  }

  int64_t chunksFor(int64_t count) const {
    return count / static_cast<int64_t>(ChunkSize_) + (count % static_cast<int64_t>(ChunkSize_) != 0);
  }

  // Absolute copy of a piece of the Tail; the published windows keep their
  // window-relative sums
  static void rebase(void *dst, const CItem *items, size_t count, const CAggregate &base) {
    CItem *out = static_cast<CItem*>(dst);
    memcpy(dst, items, count * sizeof(CItem));
    for (size_t i = 0; i < count; i++)
      out[i].Aggregate += base;
  }

  bool aggregateAt(rocksdb::DB *storage, const rocksdb::ReadOptions &readOptions, const CKey &key, int64_t index, CAggregate &aggregate) const {
    CChunkKey chunkKey;
    chunkKey.Key = key;
    chunkKey.Index = xhtobe<uint32_t>(static_cast<uint32_t>(index / static_cast<int64_t>(ChunkSize_)));
    size_t offsetInChunk = static_cast<size_t>(index % static_cast<int64_t>(ChunkSize_));

    std::string chunkData;
    if (!storage->Get(readOptions, slice(chunkKey), &chunkData).ok() ||
        chunkData.size() < (offsetInChunk + 1) * sizeof(CItem))
      return false;

    aggregate = reinterpret_cast<const CItem*>(chunkData.data())[offsetInChunk].Aggregate;
    return true;
  }

private:
  size_t ChunkSize_ = 0;
  // Resident metadata rows, flusher-private; exactness argument in flushComposed
  using KeyHash = ankerl::unordered_dense::hash<CKey>;
  struct CMetaCache {
    ankerl::unordered_dense::map<CKey, CMetadata> Map;
    // Every key of the shard is in the map, so a miss proves absence. Over once the map is full:
    // from then on it holds the keys written last, and absence is the filter's to prove
    bool Complete = true;
    // Every key of the shard went through this cache: Known can prove absence
    bool KnowsAll = true;
    CKeyFilter Known;
    // The next resident to give its place up; an erase moves the newest one into it
    size_t EvictAt = 0;
  };
  void dropMetaCache() {
    UseMetaCache_.store(false, std::memory_order_relaxed);
    for (CMetaCache &cache: MetaCaches_) {
      cache = CMetaCache();
      cache.Complete = false;
      cache.KnowsAll = false;
    }
  }

  std::vector<CMetaCache> MetaCaches_;
  // Off outside a sync. What the map holds goes stale while it is off, so off is also empty
  std::atomic<bool> UseMetaCache_ = true;
  size_t MetaCacheCapBytes_ = 0;   // a shard's part of metaCacheMb
  CSegmentBuilder SegmentBuilder_;
};

}

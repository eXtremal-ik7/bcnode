// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

// The writes of a segment as sorted layers, built by waves instead of one mutator filling the
// live era. A database gives the walk - what operations a block makes - and its family gives the
// fold: what the operations of one key become in a layer.
//
// Three waves: the walk scatters operations into partitions, a partition is a range of the key
// inside a database shard; a partition is ordered by key and folded; the folded entries are
// written to their place in the shard's layer. Operations of one key keep the order of the walk.

#include "dbengine/kvview.h"
#include "common/parallelRunner.h"
#include <concepts>

namespace dbengine {

// Bytes an operation points to, for what does not fit a plain record: blocks that never move,
// kept between segments like the rest of the scratch
class CKvSegmentBytes {
public:
  void reset() {
    Block_ = 0;
    Used_ = 0;
  }

  void *alloc(size_t size) {
    while (Block_ != Blocks_.size() && Used_ + size > Blocks_[Block_].size()) {
      Block_++;
      Used_ = 0;
    }
    if (Block_ == Blocks_.size())
      Blocks_.emplace_back(std::max(size, BlockBytes));
    void *ptr = Blocks_[Block_].data() + Used_;
    Used_ += size;
    return ptr;
  }

private:
  static constexpr size_t BlockBytes = size_t(1) << 20;
  std::vector<CScratchVector<uint8_t>> Blocks_;
  size_t Block_ = 0;
  size_t Used_ = 0;
};

// What a run of one key's operations becomes in a layer: the payload bytes, the CGenRecord flags
// and the payload itself
template<typename T, typename CRef>
concept KvSegmentFold = requires(const T &fold, const CRef *run, size_t count, void *dst) {
  { fold.size(run, count) } -> std::convertible_to<size_t>;
  { fold.flags(run, count) } -> std::convertible_to<uint32_t>;
  fold.write(dst, run, count);
};

// COp: a plain record, the operation in the family's own form
template<typename CKey, typename COp>
class CKvSegmentBuilder {
public:
  static constexpr unsigned BucketBits = 10;
  static constexpr size_t Buckets = size_t(1) << BucketBits;

  struct CEntry {
    uint64_t Prefix;
    uint32_t Partition;
    CKey Key;
    COp Op;
  };

  // An entry of a partition in key order; the entries of one key stay in walk order
  struct CRef {
    uint64_t Prefix;
    const CEntry *Entry;
  };

  // What the walk of a chunk writes to
  class CSink {
  public:
    void add(const CKey &key, const COp &op) {
      CEntry &entry = Walked_.emplace_back();
      entry.Prefix = CLayer<CKey>::keyPrefix(key);
      // The bucket must follow the key order, so the bits skipped have to be zero
      assert(PrefixSkipBits_ == 0 || (entry.Prefix >> (64 - PrefixSkipBits_)) == 0);
      const size_t shard = kvShardOf(key, ShardByPrefix_ ? 0 : std::hash<CKey>()(key), ShardsNum_, ShardByPrefix_);
      const size_t bucket = (entry.Prefix << PrefixSkipBits_) >> (64 - BucketBits);
      entry.Partition = static_cast<uint32_t>(shard * Buckets + bucket);
      entry.Key = key;
      entry.Op = op;
      First_[entry.Partition + 1]++;
    }

    // Bytes that live as long as the operations of this build
    void *alloc(size_t size) { return Bytes_.alloc(size); }

  private:
    friend class CKvSegmentBuilder;
    CSink(CScratchVector<CEntry> &walked, CKvSegmentBytes &bytes, std::vector<uint32_t> &first, size_t shardsNum, bool shardByPrefix, unsigned prefixSkipBits) :
      Walked_(walked), Bytes_(bytes), First_(first), ShardsNum_(shardsNum), ShardByPrefix_(shardByPrefix), PrefixSkipBits_(prefixSkipBits) {}

    CScratchVector<CEntry> &Walked_;
    CKvSegmentBytes &Bytes_;
    // Counts while the walk goes, a partition's count one slot ahead of it
    std::vector<uint32_t> &First_;
    size_t ShardsNum_;
    bool ShardByPrefix_;
    unsigned PrefixSkipBits_;
  };

  // weight(unit): how much of the walk a unit is, the chunks are cut equal by it
  // walk(unit, sink): the operations of a unit, in the order they apply
  // fold: what a run of one key's operations becomes
  // prefixSkipBits: top bits of the key that are zero in every key, not worth a bucket
  template<std::invocable<size_t> CWeight, std::invocable<size_t, CSink&> CWalk, KvSegmentFold<CRef> CFold>
  std::unique_ptr<CKvSegmentLayers<CKey>> build(CParallelRunner &runner,
                                               size_t unitsNum,
                                               size_t shardsNum,
                                               bool shardByPrefix,
                                               unsigned prefixSkipBits,
                                               CWeight &&weight,
                                               CWalk &&walk,
                                               const CFold &fold) {
    const size_t partitionsNum = shardsNum * Buckets;

    // Chunks are fixed ranges of units and not what a thread happened to take: the layer does
    // not depend on the schedule, and a partition read chunk by chunk is in walk order
    const size_t chunksNum = std::min<size_t>(unitsNum, 4 * static_cast<size_t>(runner.threadsNum()));
    if (Chunks_.size() < chunksNum)
      Chunks_.resize(chunksNum);
    ChunkFirstUnit_.assign(chunksNum + 1, static_cast<uint32_t>(unitsNum));
    {
      uint64_t total = 0;
      for (size_t unit = 0; unit < unitsNum; unit++)
        total += weight(unit) + 1;
      uint64_t passed = 0;
      size_t chunkIdx = 0;
      for (size_t unit = 0; unit < unitsNum; unit++) {
        while (chunkIdx < chunksNum && passed * chunksNum >= total * chunkIdx)
          ChunkFirstUnit_[chunkIdx++] = static_cast<uint32_t>(unit);
        passed += weight(unit) + 1;
      }
    }

    // 1. The walk; the entries stay where it left them, and their refs go by partition: placing
    // an entry is a write of all of it to a random line, a ref is a quarter of a line
    runner.run(chunksNum, [&](size_t begin, size_t end) {
      static thread_local std::vector<uint32_t> cursor;
      for (size_t chunkIdx = begin; chunkIdx < end; chunkIdx++) {
        CChunk &chunk = Chunks_[chunkIdx];
        chunk.Walked.clear();
        chunk.Bytes.reset();
        chunk.First.assign(partitionsNum + 1, 0);
        CSink sink(chunk.Walked, chunk.Bytes, chunk.First, shardsNum, shardByPrefix, prefixSkipBits);
        for (size_t unit = ChunkFirstUnit_[chunkIdx]; unit < ChunkFirstUnit_[chunkIdx + 1]; unit++)
          walk(unit, sink);

        for (size_t i = 0; i < partitionsNum; i++)
          chunk.First[i + 1] += chunk.First[i];
        cursor.assign(chunk.First.begin(), chunk.First.end() - 1);
        chunk.Placed.resize(chunk.Walked.size());
        for (const CEntry &entry: chunk.Walked)
          chunk.Placed[cursor[entry.Partition]++] = CRef{entry.Prefix, &entry};
      }
    }, false, 1);

    // 2. A partition in key order, folded into a blob of its own: sized and written in one go,
    // while its entries are still in the processor's cache
    if (Partitions_.size() < partitionsNum)
      Partitions_.resize(partitionsNum);
    runner.run(partitionsNum, [&](size_t begin, size_t end) {
      for (size_t partitionIdx = begin; partitionIdx < end; partitionIdx++) {
        CPartition &partition = Partitions_[partitionIdx];
        partition.Refs.clear();
        for (size_t chunkIdx = 0; chunkIdx < chunksNum; chunkIdx++) {
          const CChunk &chunk = Chunks_[chunkIdx];
          partition.Refs.insert(partition.Refs.end(),
                                chunk.Placed.begin() + chunk.First[partitionIdx],
                                chunk.Placed.begin() + chunk.First[partitionIdx + 1]);
        }

        // By the prefix alone: the sort never leaves the refs. Two keys with one prefix are a
        // rarity that the pass below puts right
        std::stable_sort(partition.Refs.begin(), partition.Refs.end(), [](const CRef &l, const CRef &r) {
          return l.Prefix < r.Prefix;
        });
        orderEqualPrefixes(partition.Refs);

        size_t keys = 0;
        size_t bytes = 0;
        forEachRun(partition.Refs, [&](const CRef *run, size_t count) {
          keys++;
          bytes += CLayer<CKey>::sortedEntryBytes(fold.size(run, count));
        });

        partition.Bytes = bytes;
        partition.Blob.reset(bytes ? new uint64_t[bytes / 8] : nullptr);
        partition.Sorted.resize(keys);
        uint8_t *dst = reinterpret_cast<uint8_t*>(partition.Blob.get());
        CKvSortedRef<CKey> *sorted = partition.Sorted.data();
        forEachRun(partition.Refs, [&](const CRef *run, size_t count) {
          const size_t size = fold.size(run, count);
          assert(size <= CGenRecord::SizeMask);
          CGenRecord *rec = CLayer<CKey>::sortedEntryAt(dst, run->Entry->Key, fold.flags(run, count), size);
          fold.write(rec + 1, run, count);
          *sorted++ = CKvSortedRef<CKey>{run->Prefix, reinterpret_cast<const CKey*>(dst), rec};
          dst += CLayer<CKey>::sortedEntryBytes(size);
        });
      }
    }, false, 4);

    // 3. A layer per shard takes the blobs of its partitions; bucket order is key order
    auto layers = std::make_unique<CKvSegmentLayers<CKey>>(shardsNum, shardByPrefix);
    CLayer<CKey> *shardLayers[MaxShards];
    for (size_t shardIdx = 0; shardIdx < shardsNum; shardIdx++) {
      size_t keys = 0;
      for (size_t bucket = 0; bucket < Buckets; bucket++) {
        CPartition &partition = Partitions_[shardIdx * Buckets + bucket];
        partition.FirstIndex = keys;
        keys += partition.Sorted.size();
      }
      shardLayers[shardIdx] = CLayer<CKey>::makeSorted(keys);
      layers->setLayer(shardIdx, shardLayers[shardIdx]);
      for (size_t bucket = 0; bucket < Buckets; bucket++) {
        CPartition &partition = Partitions_[shardIdx * Buckets + bucket];
        if (partition.Bytes)
          shardLayers[shardIdx]->adoptSortedBlob(std::move(partition.Blob), partition.Bytes);
      }
    }

    // 4. The refs of a shard as one array, then its bucket bounds
    runner.run(partitionsNum, [&](size_t begin, size_t end) {
      for (size_t partitionIdx = begin; partitionIdx < end; partitionIdx++) {
        const CPartition &partition = Partitions_[partitionIdx];
        if (!partition.Sorted.empty()) {
          memcpy(static_cast<void*>(shardLayers[partitionIdx / Buckets]->Scattered.data() + partition.FirstIndex),
                 partition.Sorted.data(), partition.Sorted.size() * sizeof(CKvSortedRef<CKey>));
        }
      }
    }, false, 64);

    runner.run(shardsNum, [&](size_t begin, size_t end) {
      for (size_t shardIdx = begin; shardIdx < end; shardIdx++)
        shardLayers[shardIdx]->sealSorted();
    }, false, 1);

    return layers;
  }

private:
  struct CChunk {
    // In walk order, and the refs to them by partition; First closes the last partition with a
    // sentinel
    CScratchVector<CEntry> Walked;
    CScratchVector<CRef> Placed;
    std::vector<uint32_t> First;
    CKvSegmentBytes Bytes;
  };

  struct CPartition {
    CScratchVector<CRef> Refs;
    // Its folded entries: the blob, and the refs to them in key order
    std::unique_ptr<uint64_t[]> Blob;
    CKvSortedRefs<CKey> Sorted;
    size_t Bytes = 0;
    size_t FirstIndex = 0;
  };

  // Refs sorted by prefix into key order: a group of one prefix that holds different keys is
  // sorted by the key, the entries of one key staying in walk order
  static void orderEqualPrefixes(CScratchVector<CRef> &refs) {
    constexpr size_t Ahead = 16;
    CRef *group = refs.data();
    CRef *end = group + refs.size();
    while (group != end) {
      if (static_cast<size_t>(end - group) > Ahead) {
        kvPrefetch(group[Ahead].Entry);
        if (sizeof(CEntry) > 64)
          kvPrefetch(reinterpret_cast<const char*>(group[Ahead].Entry) + 64);
      }
      CRef *next = group + 1;
      bool sameKey = true;
      while (next != end && next->Prefix == group->Prefix) {
        sameKey &= memcmp(&next->Entry->Key, &group->Entry->Key, sizeof(CKey)) == 0;
        next++;
      }
      if (!sameKey) {
        std::stable_sort(group, next, [](const CRef &l, const CRef &r) {
          return memcmp(&l.Entry->Key, &r.Entry->Key, sizeof(CKey)) < 0;
        });
      }
      group = next;
    }
  }

  // fn(run, count) for every run of one key. The entries of a partition lie all over the
  // chunks, and their addresses are known ahead
  template<typename F>
  static void forEachRun(const CScratchVector<CRef> &refs, F &&fn) {
    constexpr size_t Ahead = 8;
    const CRef *run = refs.data();
    const CRef *end = run + refs.size();
    while (run != end) {
      if (static_cast<size_t>(end - run) > Ahead)
        kvPrefetch(run[Ahead].Entry);
      const CRef *next = run + 1;
      while (next != end && next->Prefix == run->Prefix && memcmp(&next->Entry->Key, &run->Entry->Key, sizeof(CKey)) == 0)
        next++;
      fn(run, static_cast<size_t>(next - run));
      run = next;
    }
  }

  // Kept between segments: the sizes repeat, warm memory
  std::vector<CChunk> Chunks_;
  std::vector<uint32_t> ChunkFirstUnit_;
  std::vector<CPartition> Partitions_;
};

}

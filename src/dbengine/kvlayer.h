// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

// One in-memory layer of the engine: one growing arena plus one hash map, an
// era absorbing many units of connect. tearOff() per unit publishes a
// watermark, and that integer IS an O(1) snapshot: a reader pinning W accepts
// a record iff Gen <= W; versions hang off record headers and die whole with
// the arena. Single mutator, reads wait-free under it - a reader left on an
// outgrown table misses only keys inserted after the swap, all above any
// watermark it can hold.

#include "libpow/baseBlob.h"
#include "dbengine/arena.h"
#include "dbengine/rawvector.h"
#include "dbengine/swmrhashmap.h"

#include <p2putils/strExtras.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace dbengine {

// One version of one key: payload follows the header, the offset of the
// previous version - when one exists - precedes it. An offset and not a
// pointer, so the map slot and the chain speak the same language and a record
// can be reached from either without a reverse lookup. It keeps the whole unit
// the pointer took, which is what holds the payload on its 8-byte alignment
struct CGenRecord {
  static constexpr uint32_t MayExistBelowFlag = 0x80000000u;
  static constexpr uint32_t TombstoneFlag = 0x40000000u;
  static constexpr uint32_t HasPrevFlag = 0x20000000u;
  static constexpr uint32_t SizeMask = 0x1FFFFFFFu;

  uint32_t Gen;
  uint32_t SizeAndFlags;

  size_t size() const { return SizeAndFlags & SizeMask; }
  bool mayExistBelow() const { return (SizeAndFlags & MayExistBelowFlag) != 0; }
  bool tombstone() const { return (SizeAndFlags & TombstoneFlag) != 0; }
  const void *payload() const { return this + 1; }

  uint32_t prevRef() const {
    if (!(SizeAndFlags & HasPrevFlag))
      return 0;
    uint32_t ref;
    memcpy(&ref, reinterpret_cast<const char*>(this) - sizeof(uint64_t), sizeof(ref));
    return ref;
  }
};

// A layer record for the flush fold: key prefix for cheap ordering, key and
// entry living in the layer itself
template<typename CKey>
struct CKvSortedRef {
  uint64_t Prefix;      // big-endian head of the key
  const CKey *Key;      // points into the sealed map slot
  const void *Entry;    // CGenRecord*, the newest version of the key
};

// Assigned whole before they are read - by the builders of a sorted layer, by the counting sort
// of a scattered one - so sized without the pass that would value-initialize them
template<typename CKey> using CKvSortedRefs = CScratchVector<CKvSortedRef<CKey>>;

// Scatter geometry shared by the layers and the folds: buckets by the top
// bits of the big-endian prefix, so bucket order is memcmp order of keys.
// Key heads are uniform (txids), and one bucket of a whole flush stays small
// enough to sort cache-hot
static constexpr size_t KvScatterBucketBits = 11;
static constexpr size_t KvScatterBuckets = size_t(1) << KvScatterBucketBits;

// Sort of one scatter bucket into memcmp order of keys, the flush-side half:
// bucket order itself already follows the top bits of the prefix
template<typename CKey>
inline void kvSortBucket(CKvSortedRefs<CKey> &scattered, const std::vector<uint32_t> &bounds, size_t b) {
  const uint32_t begin = b ? bounds[b - 1] : 0;
  std::sort(scattered.begin() + begin, scattered.begin() + bounds[b],
            [](const CKvSortedRef<CKey> &l, const CKvSortedRef<CKey> &r) {
    if (l.Prefix != r.Prefix)
      return l.Prefix < r.Prefix;
    return memcmp(l.Key, r.Key, sizeof(CKey)) < 0;
  });
}

// Counting sort of scattered refs into the prefix buckets, in place: after it
// Bounds[i] is the end of bucket i - the ranges the fold reads
template<typename CKey>
inline void kvScatterSort(CKvSortedRefs<CKey> &scattered, std::vector<uint32_t> &bounds) {
  static thread_local CKvSortedRefs<CKey> scratch;
  scratch.resize(scattered.size());
  bounds.assign(KvScatterBuckets, 0);
  for (const auto &ref: scattered)
    bounds[ref.Prefix >> (64 - KvScatterBucketBits)]++;
  uint32_t sum = 0;
  for (size_t i = 0; i < KvScatterBuckets; i++) {
    const uint32_t n = bounds[i];
    bounds[i] = sum;
    sum += n;
  }
  for (const auto &ref: scattered)
    scratch[bounds[ref.Prefix >> (64 - KvScatterBucketBits)]++] = ref;
  scattered.swap(scratch);
}

// The fold walks the refs in key order while the records they point at lie in
// the arena in insertion order: every entry is a miss to memory, and the next
// addresses are known a dozen iterations ahead
inline void kvPrefetch(const void *p) {
#ifdef _MSC_VER
  _mm_prefetch(static_cast<const char*>(p), _MM_HINT_T0);
#else
  __builtin_prefetch(p);
#endif
}

static constexpr uint32_t KvPrefetchDistance = 8;

// Never reset, never reused - a layer dies whole, when the last view or
// reader lets go of it, so a reader chasing an arena pointer can never meet a
// writer rewinding that arena
template<typename CKey>
class CLayer {
public:
  CLayer(size_t arenaBytes, size_t mapCapacity) : Arena_(arenaBytes), Map_(mapCapacity) {}

  // A layer built whole and in key order elsewhere - the writes of a segment. No map and no
  // records chained by generation: keys and records lie in blobs, entry by entry, and the
  // flush-side scatter is the build's own. Every builder of a key range writes its entries into a
  // blob of its own with sortedEntryAt(); the layer takes the blobs over, the refs go into
  // Scattered in key order, then sealSorted()
  static constexpr size_t SortedKeyBytes = (sizeof(CKey) + 7) & ~size_t(7);
  static size_t sortedEntryBytes(size_t size) { return SortedKeyBytes + sizeof(CGenRecord) + ((size + 7) & ~size_t(7)); }

  static CLayer *makeSorted(size_t count) {
    CLayer *layer = new CLayer(0, 4);
    layer->Sorted_ = true;
    layer->Scattered.resize(count);
    return layer;
  }

  static CGenRecord *sortedEntryAt(void *dst, const CKey &key, uint32_t flags, size_t size) {
    uint8_t *base = static_cast<uint8_t*>(dst);
    memcpy(base, &key, sizeof(CKey));
    CGenRecord *rec = reinterpret_cast<CGenRecord*>(base + SortedKeyBytes);
    rec->Gen = 0;
    rec->SizeAndFlags = static_cast<uint32_t>(size) | flags;
    return rec;
  }

  void adoptSortedBlob(std::unique_ptr<uint64_t[]> blob, size_t bytes) {
    SortedBlobs_.push_back(std::move(blob));
    SortedBytes_ += bytes;
  }

  void sealSorted() {
    Bounds.assign(KvScatterBuckets, 0);
    for (const auto &ref: Scattered)
      Bounds[ref.Prefix >> (64 - KvScatterBucketBits)]++;
    uint32_t sum = 0;
    for (size_t i = 0; i < KvScatterBuckets; i++) {
      sum += Bounds[i];
      Bounds[i] = sum;
    }
    BatchBytesBound = Scattered.size() * (sizeof(CKey) + 12) + SortedBytes_;
  }

  bool sorted() const { return Sorted_; }

  static uint64_t keyPrefix(const CKey &key) {
    uint64_t prefix = 0;
    memcpy(&prefix, &key, std::min(sizeof(prefix), sizeof(CKey)));
    return xhtobe(prefix);
  }

  // Writer side: one mutator thread ---------------------------------------

  // A generation record; the committed previous version stays on the chain
  // for its readers, an uncommitted one is replaced. The fold keeps
  // may-exist-below monotonic - what the replaced version knew about the
  // layers below cannot be taken back
  void put(const CKey &key, size_t hash, const void *data, size_t size, bool mayExistBelow) {
    putRecord(key, hash, data, size, nullptr, 0, mayExistBelow);
  }

  // Two pieces glued straight in the arena - a "payload plus a few bytes of
  // metadata" caller would otherwise stage and copy the record twice
  void put(const CKey &key, size_t hash, const void *data, size_t size, const void *suffix, size_t suffixSize, bool mayExistBelow) {
    putRecord(key, hash, data, size, suffix, suffixSize, mayExistBelow);
  }

  // The family fold at insert: the new version's payload is computed from the
  // one it replaces (merge sums its delta into the replaced cumulative
  // there). fill(dst, prev) writes exactly size bytes; prev may be null.
  // Legal because the generation is uncommitted: no reader sees the gap
  template<typename F>
  void putWith(const CKey &key, size_t hash, size_t size, F &&fill) {
    Map_.updateWith(key, hash, [&](CArena::CRef prevRef) -> CArena::CRef {
      const CGenRecord *prev = record(prevRef);
      CArena::CRef ref = 0;
      CGenRecord *rec = writeRecord(chainOf(prev, prevRef), 0, nullptr, size, ref);
      fill(rec + 1, prev);
      return ref;
    });
  }

  void erase(const CKey &key, size_t hash) {
    Map_.updateWith(key, hash, [&](CArena::CRef prevRef) -> CArena::CRef {
      const CGenRecord *prev = record(prevRef);
      // No version in this layer, or one that admits layers below: the disk
      // may hold the key and the tombstone must survive the flush. A value
      // born here dies with its pair - a tombstone without the flag
      const bool meb = !prev || prev->mayExistBelow();
      CArena::CRef ref = 0;
      writeRecord(chainOf(prev, prevRef), CGenRecord::TombstoneFlag | (meb ? CGenRecord::MayExistBelowFlag : 0), nullptr, 0, ref);
      return ref;
    });
  }

  // Raw arena bytes with the layer's lifetime, for family payloads that
  // outgrow one record (array tail buffers). 8-aligned like the records
  void *allocRaw(size_t size) {
    return Arena_.alloc((size + 7) & ~static_cast<size_t>(7));
  }

  // The abort path of a unit: every head its generation wrote is popped back
  // to the committed version - out of the map when the key was born here.
  // The records stay behind as arena garbage; the generation was never torn
  // off, so no reader ever met them. Live era only, mutator thread
  void discardUncommitted() {
    Map_.replaceEach([this](CArena::CRef ref) -> CArena::CRef {
      const CGenRecord *rec = record(ref);
      if (!rec || rec->Gen != Gen_)
        return ref;
      return rec->prevRef();
    });
  }

  // The snapshot: the generation being filled becomes visible to whoever is
  // handed this number. In the engine the revision swap is what publishes it;
  // the release here only keeps standalone readers safe
  uint32_t tearOff() {
    const uint32_t gen = Gen_++;
    Watermark_.store(gen, std::memory_order_release);
    return gen;
  }

  uint32_t watermark() const { return Watermark_.load(std::memory_order_acquire); }

  // Reader side -------------------------------------------------------------

  // Wait-free at any time: the newest version of the key at watermark W.
  // nullptr = nothing this layer knew at W - fall through to the layer below.
  // A tombstone is a result like any other
  const CGenRecord *find(const CKey &key, size_t hash, uint32_t watermark) const {
    if (Sorted_)
      return findSorted(key);
    const CGenRecord *rec = record(Map_.find(key, hash));
    while (rec && rec->Gen > watermark)
      rec = record(rec->prevRef());
    return rec;
  }

  // The uncommitted generation's own write for the key, mutator side: the
  // head only while it is this generation - an older head belongs to a
  // committed unit below and is not the caller's to touch
  const CGenRecord *findOwn(const CKey &key, size_t hash) const {
    const CGenRecord *rec = record(Map_.find(key, hash));
    return rec && rec->Gen == Gen_ ? rec : nullptr;
  }

  // Live scan at a watermark, legal under the mutator (rank index folds read
  // the active era this way): per key, the newest record at or below W. A key
  // inserted during the walk is missed - it carries a generation above any
  // watermark the caller can hold, so the answer is exact for W
  template<typename F>
  void forEachAt(uint32_t watermark, F &&fn) const {
    // A sorted layer holds one record per key and is visible whole
    if (Sorted_) {
      for (const CKvSortedRef<CKey> &ref: Scattered)
        fn(*ref.Key, *static_cast<const CGenRecord*>(ref.Entry));
      return;
    }
    Map_.forEachConcurrent([this, watermark, &fn](const CKey &key, CArena::CRef ref) {
      const CGenRecord *rec = record(ref);
      while (rec && rec->Gen > watermark)
        rec = record(rec->prevRef());
      if (rec)
        fn(key, *rec);
    });
  }

  size_t used() const { return Sorted_ ? Scattered.size() : Map_.used(); }

  // A sealed layer walked by several threads: each takes a range of map slots, fn(key, record)
  // for the newest record of every key in it
  size_t slotsCount() const { return Sorted_ ? Scattered.size() : Map_.capacity(); }
  template<typename F>
  void forEachSealed(size_t beginSlot, size_t endSlot, F &&fn) const {
    if (Sorted_) {
      for (size_t i = beginSlot; i < endSlot && i < Scattered.size(); i++)
        fn(*Scattered[i].Key, *static_cast<const CGenRecord*>(Scattered[i].Entry));
      return;
    }
    Map_.forEachCurrentRange(beginSlot, endSlot, [this, &fn](const CKey &key, CArena::CRef ref) {
      if (const CGenRecord *rec = record(ref))
        fn(key, *rec);
    });
  }

  // forEachSealed that also names the entries the caller comes to `distance` and `distance / 2` slots later:
  // ahead(key, record, halfway) is where it asks for the memory they will take. A sorted layer only
  template<typename A, typename F>
  void forEachSealedAhead(size_t beginSlot, size_t endSlot, size_t distance, A &&ahead, F &&fn) const {
    if (!Sorted_) {
      forEachSealed(beginSlot, endSlot, fn);
      return;
    }
    const size_t size = Scattered.size();
    for (size_t i = beginSlot; i < endSlot && i < size; i++) {
      if (i + distance < size)
        ahead(*Scattered[i + distance].Key, *static_cast<const CGenRecord*>(Scattered[i + distance].Entry), false);
      if (i + distance / 2 < size)
        ahead(*Scattered[i + distance / 2].Key, *static_cast<const CGenRecord*>(Scattered[i + distance / 2].Entry), true);
      fn(*Scattered[i].Key, *static_cast<const CGenRecord*>(Scattered[i].Entry));
    }
  }

  // What this layer holds - the backpressure currency
  size_t bytes() { return Arena_.size() + SortedBytes_; }

  // The layer in the engine -------------------------------------------------

  // intrusive_ptr contract, then what the commit and the freeze fill in: the
  // tip this layer ends at and its sealed size. The flusher meets a layer
  // only through a published revision, so none of it is atomic
  mutable std::atomic<uintptr_t> Refs_{0};
  uintptr_t ref_fetch_add(uintptr_t n) const { return Refs_.fetch_add(n, std::memory_order_relaxed); }
  uintptr_t ref_fetch_sub(uintptr_t n) const { return Refs_.fetch_sub(n, std::memory_order_acq_rel); }

  BaseBlob<256> Stamp;
  size_t Bytes = 0;

  // The freeze handshake: zero while the layer is the live era, its place in
  // the freeze order once sealed. The flusher walks published stacks that
  // still hold the era, so the store is the release its contents ride on
  std::atomic<uint64_t> Seq{0};

  // The layer's records scattered into prefix buckets, built once by the
  // flusher on a sealed layer. The fold sorts bucket by bucket, so the whole
  // batch never sorts as one pile; BatchBytesBound sizes the write batch
  // without a headers walk
  void buildScattered() const {
    if (!Scattered.empty() || Map_.used() == 0)
      return;
    Scattered.reserve(Map_.used());
    Map_.forEachCurrent([this](const CKey &key, CArena::CRef ref) {
      // a discarded unit popped the key out of the map
      if (!ref)
        return;
      uint64_t prefix = 0;
      memcpy(&prefix, &key, std::min(sizeof(prefix), sizeof(CKey)));
      Scattered.push_back({xhtobe(prefix), &key, record(ref)});
    });

    // Key + record framing per entry, values at most what the arena holds:
    // a bound, not a headers walk
    BatchBytesBound = Map_.used() * (sizeof(CKey) + 12) + Bytes;
    kvScatterSort(Scattered, Bounds);
  }

  mutable CKvSortedRefs<CKey> Scattered;
  mutable std::vector<uint32_t> Bounds;
  mutable size_t BatchBytesBound = 0;

private:
  // A committed previous version may still have a reader and goes on the
  // chain; an uncommitted one is replaced and links past itself
  CArena::CRef chainOf(const CGenRecord *prev, CArena::CRef prevRef) const {
    if (!prev)
      return 0;
    return prev->Gen != Gen_ ? prevRef : prev->prevRef();
  }

  const CGenRecord *record(CArena::CRef ref) const {
    return ref ? static_cast<const CGenRecord*>(Arena_.resolve(ref)) : nullptr;
  }

  CGenRecord *writeRecord(CArena::CRef chain, uint32_t flags, const void *data, size_t size, CArena::CRef &ref) {
    // A whole unit for the back link, so the header - and with it the payload -
    // stays 8-aligned whether the record chains or not
    const size_t prefix = chain ? sizeof(uint64_t) : 0;
    const CArena::CRef allocated = Arena_.allocRef(prefix + sizeof(CGenRecord) + size);
    uint8_t *base = static_cast<uint8_t*>(Arena_.resolve(allocated));
    ref = allocated + static_cast<CArena::CRef>(prefix >> CArena::UnitBits);
    if (chain) {
      memcpy(base, &chain, sizeof(chain));
      base += sizeof(uint64_t);
      flags |= CGenRecord::HasPrevFlag;
    }
    CGenRecord *rec = reinterpret_cast<CGenRecord*>(base);
    rec->Gen = Gen_;
    rec->SizeAndFlags = static_cast<uint32_t>(size) | flags;
    // null data = the caller fills the payload itself (putWith): legal while
    // the generation is uncommitted, no reader can hold a watermark this high
    if (size && data)
      memcpy(rec + 1, data, size);
    return rec;
  }

  void putRecord(const CKey &key, size_t hash, const void *data, size_t size, const void *suffix, size_t suffixSize, bool mayExistBelow) {
    Map_.updateWith(key, hash, [&](CArena::CRef prevRef) -> CArena::CRef {
      const CGenRecord *prev = record(prevRef);
      // A born-dead tombstone adds nothing - that pair lived and died here
      const bool meb = mayExistBelow || (prev && prev->mayExistBelow());
      CArena::CRef ref = 0;
      CGenRecord *rec = writeRecord(chainOf(prev, prevRef), meb ? CGenRecord::MayExistBelowFlag : 0, nullptr, size + suffixSize, ref);
      uint8_t *value = reinterpret_cast<uint8_t*>(rec + 1);
      memcpy(value, data, size);
      if (suffixSize)
        memcpy(value + size, suffix, suffixSize);
      return ref;
    });
  }

  // The bucket by the prefix, then a binary search in it
  const CGenRecord *findSorted(const CKey &key) const {
    const uint64_t prefix = keyPrefix(key);
    const size_t b = prefix >> (64 - KvScatterBucketBits);
    size_t lo = b ? Bounds[b - 1] : 0;
    size_t hi = Bounds[b];
    while (lo < hi) {
      const size_t mid = (lo + hi) / 2;
      const CKvSortedRef<CKey> &ref = Scattered[mid];
      const int cmp = ref.Prefix != prefix ? (ref.Prefix < prefix ? -1 : 1) : memcmp(ref.Key, &key, sizeof(CKey));
      if (cmp == 0)
        return static_cast<const CGenRecord*>(ref.Entry);
      if (cmp < 0)
        lo = mid + 1;
      else
        hi = mid;
    }
    return nullptr;
  }

  CArena Arena_;
  CSwmrHashMap<CKey> Map_;
  bool Sorted_ = false;
  std::vector<std::unique_ptr<uint64_t[]>> SortedBlobs_;
  size_t SortedBytes_ = 0;

  // The mutator's own copy of "the generation being filled": the watermark is
  // what readers pair with, the writer never pays an atomic load
  uint32_t Gen_ = 1;
  std::atomic<uint32_t> Watermark_{0};
};

// The keys of sealed layers in memcmp order: fn(key, recs, n) once per key, recs being its record
// in every layer that holds it, the oldest layer first. Bucket by bucket, a merge of the layers'
// sorted runs
template<typename CKey, typename F>
void kvForEachKey(const CLayer<CKey> *const *layers, size_t count, F &&fn) {
  struct CRun {
    const CKvSortedRef<CKey> *It;
    const CKvSortedRef<CKey> *End;
  };
  std::vector<CRun> runs(count);
  std::vector<const CGenRecord*> recs(count);
  for (size_t k = 0; k < count; k++)
    layers[k]->buildScattered();

  for (size_t b = 0; b < KvScatterBuckets; b++) {
    for (size_t k = 0; k < count; k++) {
      const CLayer<CKey> *layer = layers[k];
      if (layer->Scattered.empty()) {
        runs[k] = CRun{nullptr, nullptr};
        continue;
      }
      if (!layer->sorted()) // a sorted layer is in order already, and its readers search Scattered
        kvSortBucket(layer->Scattered, layer->Bounds, b);
      runs[k] = CRun{layer->Scattered.data() + (b ? layer->Bounds[b - 1] : 0), layer->Scattered.data() + layer->Bounds[b]};
    }

    for (;;) {
      // The smallest key at the heads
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

      const CKey *key = head->Key;
      const uint64_t prefix = head->Prefix;
      size_t n = 0;
      for (size_t k = 0; k < count; k++) {
        const CKvSortedRef<CKey> *ref = runs[k].It;
        if (ref == runs[k].End || ref->Prefix != prefix || memcmp(ref->Key, key, sizeof(CKey)) != 0)
          continue;
        recs[n++] = static_cast<const CGenRecord*>(ref->Entry);
        runs[k].It++;
        if (runs[k].It + KvPrefetchDistance < runs[k].End) {
          kvPrefetch(runs[k].It[KvPrefetchDistance].Entry);
          kvPrefetch(runs[k].It[KvPrefetchDistance].Key);
        }
      }
      fn(key, recs.data(), n);
    }
  }
}

}

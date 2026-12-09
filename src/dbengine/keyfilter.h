#pragma once

#include "dbengine/keyHash.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace dbengine {

// The keys a database was given, by their hashes: "absent" is a proof, "present" is a maybe.
// A key sets a few bits of one cache line; a part that fills up is followed by a twice bigger one
class CKeyFilter {
public:
  void insert(uint64_t hash) {
    if (Parts_.empty() || Parts_.back().Keys == Parts_.back().Capacity)
      Parts_.emplace_back(Parts_.empty() ? FirstCapacity : Parts_.back().Capacity * 2);
    CPart &part = Parts_.back();
    uint64_t *block = part.block(mix(hash));
    uint64_t bits = mix(hash + BitsSeed);
    for (unsigned i = 0; i < Probes; i++, bits >>= 9)
      block[(bits >> 6) & 7] |= uint64_t(1) << (bits & 63);
    part.Keys++;
  }

  bool mayContain(uint64_t hash) const {
    // The newest part is the biggest: most keys are there
    for (size_t i = Parts_.size(); i-- > 0;) {
      const uint64_t *block = Parts_[i].block(mix(hash));
      uint64_t bits = mix(hash + BitsSeed);
      bool all = true;
      for (unsigned j = 0; j < Probes && all; j++, bits >>= 9)
        all = (block[(bits >> 6) & 7] >> (bits & 63)) & 1;
      if (all)
        return true;
    }
    return false;
  }

private:
  // 12 bits per key: about one false "present" in a hundred
  static constexpr size_t FirstCapacity = size_t(1) << 22;
  static constexpr size_t BlockBits = 512;
  static constexpr size_t BitsPerKey = 12;
  static constexpr unsigned Probes = 6;
  static constexpr uint64_t BitsSeed = 0x9E3779B97F4A7C15ull;

  // The caller's hash also picks the shard, by its top bits: the block and the bits inside it
  // are taken from two mixes of it, not from the hash itself
  static uint64_t mix(uint64_t x) {
    x ^= x >> 33;
    x *= 0xFF51AFD7ED558CCDull;
    x ^= x >> 33;
    x *= 0xC4CEB9FE1A85EC53ull;
    x ^= x >> 33;
    return x;
  }

  struct CPart {
    explicit CPart(size_t capacity) :
        Capacity(capacity), BlocksNum(capacity * BitsPerKey / BlockBits), Blocks(new uint64_t[BlocksNum * 8]()) {}
    uint64_t *block(uint64_t hash) const {
      return Blocks.get() + 8 * fastrange(hash, BlocksNum);
    }
    size_t Capacity;
    size_t BlocksNum;
    size_t Keys = 0;
    std::unique_ptr<uint64_t[]> Blocks;
  };
  std::vector<CPart> Parts_;
};

}

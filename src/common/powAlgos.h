// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "BC/bc.h"
#include <iterator>

// The proof of work algorithms of a coin. Most coins are mined by one and declare nothing. A coin
// mined by several gives its Configuration a class PowAlgos:
//   static constexpr const char *Names[]   the algorithms as the API names them
//   static unsigned of(const CBlockHeader&) the index in Names of the block's own
//   static double work(const CBlockHeader&) the hashes of that algorithm the block took, expected
// and the chain statistics keep the blocks, difficulty and hashrate of each apart. Optional:
//   static uint32_t requiredBits(const BlockIndex *last, unsigned algo, const BlockIndex *lastOfAlgo,
//                                const ChainParams&)
// the bits the algorithm's next block needs after `last`, its own last block given; 0 where the
// coin can't tell. An algorithm's difficulty moves with the others' blocks: without it, an hour
// with none of its blocks has no difficulty. Optional too:
//   static bool enabled(const BlockIndex *last, unsigned algo, const ChainParams&)
// whether a block of the algorithm may follow `last`; where it may not, the algorithm has neither
// a difficulty nor a hashrate, not 0. Without it every algorithm always may
struct CSinglePowAlgo {
  static constexpr unsigned Count = 1;
  template<typename Header> static unsigned of(const Header&) { return 0; }
  template<typename Header> static double work(const Header&) { return 0; }
  static const char *name(unsigned) { return ""; }
};

template<typename Config> struct CPowAlgosOf {
  using Type = CSinglePowAlgo;
};

template<typename Config> requires requires { typename Config::PowAlgos; }
struct CPowAlgosOf<Config> {
  struct Type: public Config::PowAlgos {
    static constexpr unsigned Count = std::size(Config::PowAlgos::Names);
    static const char *name(unsigned index) { return Config::PowAlgos::Names[index]; }
  };
};

using CPowAlgos = CPowAlgosOf<BC::Configuration>::Type;

// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "libpow/uint.h"
#include <stdint.h>

// What a block did, as its connect found it: counts and the money, every spent coin known. Summed
// over the blocks of an hour too: a few thousand of them hold no more than these
struct CBlockFacts {
  uint32_t Transactions = 0;
  uint32_t Inputs = 0;
  uint32_t Outputs = 0;
  // Outputs that joined the utxo set: one that can never be spent does not, nor a coinbase repeat
  // (BIP30), which replaces its twin
  uint32_t Coins = 0;
  // What the coinbase pays
  int64_t Reward = 0;
  int64_t Fees = 0;
  // Money out of circulation: the outputs that are no coins, and the twin a coinbase repeat replaced
  int64_t Burned = 0;

  void add(const CBlockFacts &facts) {
    Transactions += facts.Transactions;
    Inputs += facts.Inputs;
    Outputs += facts.Outputs;
    Coins += facts.Coins;
    Reward += facts.Reward;
    Fees += facts.Fees;
    Burned += facts.Burned;
  }

  void subtract(const CBlockFacts &facts) {
    Transactions -= facts.Transactions;
    Inputs -= facts.Inputs;
    Outputs -= facts.Outputs;
    Coins -= facts.Coins;
    Reward -= facts.Reward;
    Fees -= facts.Fees;
    Burned -= facts.Burned;
  }
};

// Facts summed over many blocks: counts past 32 bits, money past 64 - Dogecoin has issued more than
// an int64 holds. The money of a block is never negative, the connect has checked it
struct CFactsSum {
  uint64_t Transactions = 0;
  uint64_t Inputs = 0;
  uint64_t Outputs = 0;
  uint64_t Coins = 0;
  UInt<128> Reward;
  UInt<128> Fees;
  UInt<128> Burned;

  void add(const CBlockFacts &facts) {
    Transactions += facts.Transactions;
    Inputs += facts.Inputs;
    Outputs += facts.Outputs;
    Coins += facts.Coins;
    Reward += static_cast<uint64_t>(facts.Reward);
    Fees += static_cast<uint64_t>(facts.Fees);
    Burned += static_cast<uint64_t>(facts.Burned);
  }

  void add(const CFactsSum &sum) {
    Transactions += sum.Transactions;
    Inputs += sum.Inputs;
    Outputs += sum.Outputs;
    Coins += sum.Coins;
    Reward += sum.Reward;
    Fees += sum.Fees;
    Burned += sum.Burned;
  }

  void subtract(const CBlockFacts &facts) {
    Transactions -= facts.Transactions;
    Inputs -= facts.Inputs;
    Outputs -= facts.Outputs;
    Coins -= facts.Coins;
    Reward -= static_cast<uint64_t>(facts.Reward);
    Fees -= static_cast<uint64_t>(facts.Fees);
    Burned -= static_cast<uint64_t>(facts.Burned);
  }

  // The coins of the utxo set and their value, the facts summed from the genesis block
  uint64_t utxoCount() const { return Coins - Inputs; }
  UInt<128> supply() const { return Reward - Fees - Burned; }
};

// A coin that knows the money of its blocks gives its Configuration a class BlockFacts:
//   template<...> static CBlockFacts of(const CBlock&, const CBlockValidationData&, const CBlockLinkedOutputs&)
//     the facts, every spent coin linked and the money checked (checkBlockChainstate)
//   template<...> static uint64_t id(const CBlockHeader&)
//     what tells the facts of a block from those of another one at its height
//   template<...> static CBlockFacts genesis(const ChainParams&)
//     those of a genesis block the coin does not connect, which no database has
// The block statistics database keeps the facts of the blocks the connect took
template<typename Config> struct CBlockFactsOf {
  static constexpr bool Known = false;
  template<typename... Args> static CBlockFacts of(const Args&...) { return CBlockFacts(); }
  template<typename HeaderTy> static uint64_t id(const HeaderTy&) { return 0; }
  template<typename ParamsTy> static CBlockFacts genesis(const ParamsTy&) { return CBlockFacts(); }
};

template<typename Config> requires requires { typename Config::BlockFacts; }
struct CBlockFactsOf<Config> {
  static constexpr bool Known = true;
  template<typename BlockTy, typename ValidationTy, typename LinkedTy>
  static CBlockFacts of(const BlockTy &block, const ValidationTy &validation, const LinkedTy &linkedOutputs) {
    return Config::BlockFacts::of(block, validation, linkedOutputs);
  }
  template<typename HeaderTy> static uint64_t id(const HeaderTy &header) { return Config::BlockFacts::id(header); }
  template<typename ParamsTy> static CBlockFacts genesis(const ParamsTy &chainParams) { return Config::BlockFacts::genesis(chainParams); }
};

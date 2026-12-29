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
  // Money out of circulation: the outputs that are no coins, and the twin a coinbase repeat replaced.
  // Hathor's: what its transactions take in beyond what they pay out, negative where they put
  // money back (a melt returns its deposit, a contract pays out)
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
// an int64 holds. Money is two's complement, as UInt<128> wraps: a sum of Hathor's burned may be
// negative
struct CFactsSum {
  uint64_t Transactions = 0;
  uint64_t Inputs = 0;
  uint64_t Outputs = 0;
  uint64_t Coins = 0;
  UInt<128> Reward;
  UInt<128> Fees;
  UInt<128> Burned;

  static void addMoney(UInt<128> &sum, int64_t value) {
    if (value >= 0)
      sum += static_cast<uint64_t>(value);
    else
      sum -= 0 - static_cast<uint64_t>(value);
  }

  static void subtractMoney(UInt<128> &sum, int64_t value) {
    if (value >= 0)
      sum -= static_cast<uint64_t>(value);
    else
      sum += 0 - static_cast<uint64_t>(value);
  }

  void add(const CBlockFacts &facts) {
    Transactions += facts.Transactions;
    Inputs += facts.Inputs;
    Outputs += facts.Outputs;
    Coins += facts.Coins;
    addMoney(Reward, facts.Reward);
    addMoney(Fees, facts.Fees);
    addMoney(Burned, facts.Burned);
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
    subtractMoney(Reward, facts.Reward);
    subtractMoney(Fees, facts.Fees);
    subtractMoney(Burned, facts.Burned);
  }

  void subtract(const CFactsSum &sum) {
    Transactions -= sum.Transactions;
    Inputs -= sum.Inputs;
    Outputs -= sum.Outputs;
    Coins -= sum.Coins;
    Reward -= sum.Reward;
    Fees -= sum.Fees;
    Burned -= sum.Burned;
  }

  // The sum of a few blocks, as an hour has it
  CBlockFacts narrow() const {
    CBlockFacts facts;
    facts.Transactions = static_cast<uint32_t>(Transactions);
    facts.Inputs = static_cast<uint32_t>(Inputs);
    facts.Outputs = static_cast<uint32_t>(Outputs);
    facts.Coins = static_cast<uint32_t>(Coins);
    facts.Reward = static_cast<int64_t>(Reward.data()[0]);
    facts.Fees = static_cast<int64_t>(Fees.data()[0]);
    facts.Burned = static_cast<int64_t>(Burned.data()[0]);
    return facts;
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

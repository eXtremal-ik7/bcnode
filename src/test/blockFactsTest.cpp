// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The facts of a block, and the chainstate rules of Core's ConnectBlock on it: the money, the
// maturity, the locktime and BIP68 - a block refused for each rule it breaks

#include "BC/bc.h"
#include "BTC/script.h"
#include "BTC/validation.h"
#include "db/coinWord.h"
#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace {

using Info = BTC::Script::CUnspentOutputInfo;
using CFacts = BTC::CBlockFactsTy<BTC::Configuration>;
using BTC::Common::BlockIndex;
constexpr int64_t Coin = 100000000;
constexpr uint32_t Final = 0xFFFFFFFF;
constexpr uint32_t FirstTime = 1500000000;
// Main: CSV at 419328, the subsidy 12.5 between 420000 and 630000
constexpr uint32_t BeforeCsv = 419000;
constexpr uint32_t AfterCsv = 500000;

std::vector<uint8_t> payToKeyHash()
{
  std::vector<uint8_t> script(25, 0x33);
  script[0] = 0x76;
  script[1] = 0xa9;
  script[2] = 0x14;
  script[23] = 0x88;
  script[24] = 0xac;
  return script;
}

// The blocks under the one checked, a block every ten minutes: as many as its median time past
// and the coins it spends need
class CChain {
public:
  CChain(uint32_t first, uint32_t tip) : First_(first) {
    for (uint32_t height = first; height <= tip; height++) {
      BlockIndex *index = BlockIndex::create();
      index->Height = height;
      index->Header.Time = time(height);
      index->Prev = Blocks_.empty() ? nullptr : Blocks_.back().get();
      Blocks_.emplace_back(index);
    }
    AncestorAt_ = [this](uint32_t height) -> const BlockIndex* {
      return height >= First_ && height - First_ < Blocks_.size() ? Blocks_[height - First_].get() : nullptr;
    };
  }

  static uint32_t time(uint32_t height) { return FirstTime + 600 * height; }
  const BlockIndex &tip() const { return *Blocks_.back(); }
  const std::function<const BlockIndex*(uint32_t)> &ancestorAt() const { return AncestorAt_; }

private:
  uint32_t First_;
  std::vector<std::unique_ptr<BlockIndex>> Blocks_;
  std::function<const BlockIndex*(uint32_t)> AncestorAt_;
};

// A coin a transaction spends
struct CCoin {
  int64_t Value;
  uint32_t Height = 0;
  bool Coinbase = false;
  uint32_t Sequence = Final;
};

class CBuilder {
public:
  CBuilder() {
    BTC::Proto::CTransaction &coinbase = Block.Vtx.emplace_back();
    coinbase.Version = 1;
    coinbase.LockTime = 0;
    coinbase.TxIn.resize(1);
    coinbase.TxIn[0].Sequence = Final;
  }

  // A transaction spending these coins
  BTC::Proto::CTransaction &tx(const std::vector<CCoin> &coins, int32_t version = 1, uint32_t lockTime = 0) {
    BTC::Proto::CTransaction &tx = Block.Vtx.emplace_back();
    tx.Version = version;
    tx.LockTime = lockTime;
    tx.TxIn.resize(coins.size());
    for (size_t i = 0; i < coins.size(); i++)
      tx.TxIn[i].Sequence = coins[i].Sequence;
    Coins_.insert(Coins_.end(), coins.begin(), coins.end());
    return tx;
  }

  // An output of the last transaction, the coinbase before any other
  void out(int64_t value, bool opReturn = false) {
    auto &txOut = Block.Vtx.back().TxOut.emplace_back();
    txOut.Value = value;
    const std::vector<uint8_t> script = opReturn ? std::vector<uint8_t>{0x6a, 0x04, 'f', 'a', 'c', 't'} : payToKeyHash();
    txOut.PkScript.resize(script.size());
    memcpy(txOut.PkScript.data(), script.data(), script.size());
  }

  // The coins linked as the link stage leaves them: a record and a coin word per input
  const BTC::Proto::CBlockLinkedOutputs &linked() {
    if (!Linked_.Tx.empty())
      return Linked_;
    Linked_.build(Block, sizeof(Info));
    size_t ordinal = 0;
    for (size_t i = 1; i < Block.Vtx.size(); i++) {
      for (size_t j = 0; j < Block.Vtx[i].TxIn.size(); j++, ordinal++) {
        const CCoin &coin = Coins_[ordinal];
        Info info = {};
        info.Type = Info::EPubKeyHash;
        info.Value = coin.Value;
        Linked_.Tx[i].TxIn[j].resize(sizeof(Info));
        memcpy(Linked_.Tx[i].TxIn[j].data(), &info, sizeof(info));
        Linked_.Meta[ordinal] = BC::DB::utxoMeta(coin.Height, coin.Coinbase ? BC::DB::EUtxoCoinbase : 0);
      }
    }
    return Linked_;
  }

  CBlockFacts facts() { return CFacts::of(Block, Validation, linked()); }

  // The chainstate check at the tip of a chain up to height
  bool check(uint32_t height, std::string &error) {
    BTC::Common::ChainParams params;
    BTC::Common::setupChainParams(&params, "main");
    // Deep enough for the median times: the parent's, and that of the block under a coin a time
    // lock counts from
    uint32_t first = height - 20;
    for (const CCoin &coin: Coins_) {
      if (!(coin.Sequence & (1u << 31)) && (coin.Sequence & (1u << 22)))
        first = std::min(first, coin.Height - 12);
    }
    CChain chain(first, height);
    return BTC::Common::checkBlockChainstate(chain.tip(), Block, Validation, linked(), chain.ancestorAt(), params, error);
  }

  BTC::Proto::CBlock Block;
  BTC::Proto::CBlockValidationData Validation;

private:
  std::vector<CCoin> Coins_;
  BTC::Proto::CBlockLinkedOutputs Linked_;
};

}

TEST(BlockFacts, CountsAndMoney)
{
  CBuilder block;
  block.out(50 * Coin + 90000);
  block.out(0, true);
  block.tx({{1 * Coin}, {2 * Coin}});
  block.out(3 * Coin - 50000);
  block.out(10000, true);
  block.tx({{Coin / 2}});
  block.out(Coin / 2 - 50000);
  // The fees: 40000 and 50000

  const CBlockFacts facts = block.facts();
  EXPECT_EQ(facts.Transactions, 3u);
  EXPECT_EQ(facts.Inputs, 3u);
  EXPECT_EQ(facts.Outputs, 5u);
  EXPECT_EQ(facts.Coins, 3u);
  EXPECT_EQ(facts.Reward, 50 * Coin + 90000);
  EXPECT_EQ(facts.Fees, 90000);
  EXPECT_EQ(facts.Burned, 10000);
}

// A coinbase that repeats an earlier one (BIP30) overwrites its twin's coins: no coin is added, and
// the value of one of the two is gone
TEST(BlockFacts, CoinbaseRepeat)
{
  CBuilder block;
  block.Validation.CoinbaseRepeat = true;
  block.out(50 * Coin);
  block.tx({{Coin}});
  block.out(Coin);

  const CBlockFacts facts = block.facts();
  EXPECT_EQ(facts.Coins, 1u);
  EXPECT_EQ(facts.Reward, 50 * Coin);
  EXPECT_EQ(facts.Burned, 50 * Coin);
}

// A genesis block the coin does not connect pays nothing into the utxo set
TEST(BlockFacts, Genesis)
{
  BTC::Common::ChainParams params;
  params.GenesisBlock.Vtx.emplace_back().TxOut.emplace_back().Value = 50 * Coin;
  const CBlockFacts facts = CFacts::genesis(params);
  EXPECT_EQ(facts.Transactions, 1u);
  EXPECT_EQ(facts.Outputs, 1u);
  EXPECT_EQ(facts.Coins, 0u);
  EXPECT_EQ(facts.Reward, 50 * Coin);
  EXPECT_EQ(facts.Burned, 50 * Coin);
}

// The coinbase takes the subsidy of its height and the fees, not a unit more
TEST(BlockChainstate, CoinbaseAmount)
{
  for (int64_t extra: {0, 1}) {
    CBuilder block;
    block.out(25 * Coin + 1000 + extra);
    block.tx({{Coin, 100}});
    block.out(Coin - 1000);

    std::string error;
    // 25 coins up to 420000, 12.5 from it
    EXPECT_EQ(block.check(BeforeCsv, error), extra == 0) << error;
    EXPECT_FALSE(block.check(AfterCsv, error));
    EXPECT_EQ(error, "bad-cb-amount");
  }
}

TEST(BlockChainstate, PaysMoreThanSpends)
{
  CBuilder block;
  block.out(Coin);
  block.tx({{Coin, 100}});
  block.out(Coin + 1);

  std::string error;
  EXPECT_FALSE(block.check(AfterCsv, error));
  EXPECT_EQ(error, "bad-txns-in-belowout");
}

TEST(BlockChainstate, InputValuesOutOfRange)
{
  for (const std::vector<CCoin> &coins: {std::vector<CCoin>{{-1, 100}},
                                         std::vector<CCoin>{{BTC::Configuration::MaxMoney + 1, 100}},
                                         std::vector<CCoin>{{BTC::Configuration::MaxMoney, 100}, {1, 100}}}) {
    CBuilder block;
    block.out(Coin);
    block.tx(coins);
    block.out(0);

    std::string error;
    EXPECT_FALSE(block.check(AfterCsv, error));
    EXPECT_EQ(error, "bad-txns-inputvalues-outofrange");
  }
}

// Each fee is in range, their sum is not
TEST(BlockChainstate, AccumulatedFees)
{
  CBuilder block;
  block.out(Coin);
  block.tx({{BTC::Configuration::MaxMoney, 100}});
  block.out(0);
  block.tx({{BTC::Configuration::MaxMoney, 100}});
  block.out(0);

  std::string error;
  EXPECT_FALSE(block.check(AfterCsv, error));
  EXPECT_EQ(error, "bad-txns-accumulated-fee-outofrange");
}

// A coinbase output waits 100 blocks
TEST(BlockChainstate, CoinbaseMaturity)
{
  for (uint32_t depth: {99u, 100u}) {
    CBuilder block;
    block.out(Coin);
    block.tx({{Coin, AfterCsv - depth, true}});
    block.out(Coin);

    std::string error;
    EXPECT_EQ(block.check(AfterCsv, error), depth == 100) << error;
    if (depth == 99) {
      EXPECT_EQ(error, "bad-txns-premature-spend-of-coinbase");
    }
  }
}

// A height locktime counts against the height of the block, for the coinbase as well
TEST(BlockChainstate, LockTimeHeight)
{
  for (bool coinbase: {false, true}) {
    for (uint32_t lockTime: {AfterCsv - 1, AfterCsv}) {
      CBuilder block;
      block.out(Coin);
      if (coinbase) {
        block.Block.Vtx[0].LockTime = lockTime;
        block.Block.Vtx[0].TxIn[0].Sequence = 0;
      } else {
        block.tx({{Coin, 100, false, 0}}, 1, lockTime);
        block.out(Coin);
      }

      std::string error;
      EXPECT_EQ(block.check(AfterCsv, error), lockTime < AfterCsv) << error;
      if (lockTime == AfterCsv) {
        EXPECT_EQ(error, "bad-txns-nonfinal");
      }
    }
  }
}

// A time locktime counts against the block's own time before CSV, its median time past from it on
TEST(BlockChainstate, LockTimeMedianTimePast)
{
  for (uint32_t height: {BeforeCsv, AfterCsv}) {
    // The median time past of the parent is that of the block six below
    const uint32_t lockTime = CChain::time(height) - 1800;
    CBuilder block;
    block.out(Coin);
    block.tx({{Coin, 100, false, 0}}, 1, lockTime);
    block.out(Coin);

    std::string error;
    EXPECT_EQ(block.check(height, error), height == BeforeCsv) << error;
    // Sequences all final: the locktime does not matter
    block.Block.Vtx[1].TxIn[0].Sequence = Final;
    EXPECT_TRUE(block.check(height, error)) << error;
  }
}

// BIP68 in blocks: the coin's height plus the lock, only from CSV on and from version 2
TEST(BlockChainstate, SequenceLockHeight)
{
  for (uint32_t height: {BeforeCsv, AfterCsv}) {
    for (int32_t version: {1, 2}) {
      for (uint32_t age: {9u, 10u}) {
        CBuilder block;
        block.out(Coin);
        block.tx({{Coin, height - age, false, 10}}, version);
        block.out(Coin);

        std::string error;
        const bool locked = height == AfterCsv && version == 2 && age < 10;
        EXPECT_EQ(block.check(height, error), !locked) << height << " " << version << " " << age << " " << error;
        if (locked) {
          EXPECT_EQ(error, "bad-txns-nonfinal");
        }
      }
    }
  }
}

// BIP68 in time: from the median time past of the block below the coin's, in units of 512 seconds
TEST(BlockChainstate, SequenceLockTime)
{
  constexpr uint32_t TypeFlag = 1u << 22;
  // The median times past advance by 600 seconds a block: a coin 20 blocks old is 12000 seconds
  // old. 23 units are 11776 seconds, 24 are 12288
  for (uint32_t units: {23u, 24u}) {
    CBuilder block;
    block.out(Coin);
    block.tx({{Coin, AfterCsv - 20, false, TypeFlag | units}}, 2);
    block.out(Coin);

    std::string error;
    EXPECT_EQ(block.check(AfterCsv, error), units == 23) << error;
    if (units == 24) {
      EXPECT_EQ(error, "bad-txns-nonfinal");
    }
  }
}

// The disable flag turns the lock off
TEST(BlockChainstate, SequenceLockDisabled)
{
  CBuilder block;
  block.out(Coin);
  block.tx({{Coin, AfterCsv, false, (1u << 31) | 10}}, 2);
  block.out(Coin);

  std::string error;
  EXPECT_TRUE(block.check(AfterCsv, error)) << error;
}

// Hathor's burned goes below zero where a transaction puts money back: the sums stay exact
TEST(BlockFacts, NegativeBurnedSums)
{
  CBlockFacts deposit;
  deposit.Reward = 64 * Coin;
  deposit.Burned = 5 * Coin;
  CBlockFacts melt;
  melt.Reward = 64 * Coin;
  melt.Burned = -3 * Coin;

  CFactsSum sum;
  sum.add(melt);
  EXPECT_TRUE(sum.Burned.isNegative());
  EXPECT_EQ(sum.supply(), UInt<128>(static_cast<uint64_t>(67 * Coin)));
  sum.add(deposit);
  EXPECT_EQ(sum.Burned, UInt<128>(static_cast<uint64_t>(2 * Coin)));
  EXPECT_EQ(sum.supply(), UInt<128>(static_cast<uint64_t>(126 * Coin)));
  sum.subtract(deposit);
  sum.subtract(melt);
  EXPECT_TRUE(sum.Burned.isZero());
  EXPECT_TRUE(sum.Reward.isZero());
}

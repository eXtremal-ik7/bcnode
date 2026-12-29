// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The hour table kept up block by block, through reorganizations, against one built at once
// from the chain it ends on

#include "common/chainStats.h"
#include "common/blockDataBase.h"
#include "common/jsonSerializer.h"
#include "common/utils.h"
#include "db/queries.h"
#include "p2putils/xmstream.h"
#include "rapidjson/document.h"

#include <gtest/gtest.h>

#include <memory>
#include <random>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using BC::Common::BlockIndex;

// A chain in memory with what the statistics read of a block: time, bits, size, chain work. The
// height index changes as the engine changes it - a disconnect clears the height first
class CChain {
public:
  explicit CChain(uint32_t seed) : Random_(seed) {
    BlockIndex *genesis = make(nullptr, Time0_);
    Index.setGenesis(genesis, BC::Proto::CBlock());
    Index.setIndexByHeight(0, genesis);
    Index.setBest(genesis);
  }

  ~CChain() {
    for (BlockIndex *block: Owned_)
      delete block;
  }

  // Blocks on top of the best one, about ten minutes apart, out of order by up to half an hour
  // and now and then hours apart, so hours come empty and blocks go back in time
  void extend(size_t count) {
    for (size_t i = 0; i < count; i++) {
      BlockIndex *best = Index.best();
      uint32_t time = Clock_ + 600;
      if (Random_() % 50 == 0)
        time += 3600 * (1 + Random_() % 5);
      Clock_ = time;
      const int32_t jitter = static_cast<int32_t>(Random_() % 3600) - 1800;
      BlockIndex *block = make(best, static_cast<uint32_t>(static_cast<int64_t>(time) + jitter));
      Index.setIndexByHeight(block->Height, block);
      Index.setBest(block);
    }
  }

  // Back to the block at this height, its clock too, then another branch of `count` blocks
  void reorganize(uint32_t forkHeight, size_t count) {
    BlockIndex *best = Index.best();
    while (best->Height > forkHeight) {
      Index.setIndexByHeight(best->Height, nullptr);
      best = best->Prev;
    }
    Index.setBest(best);
    Clock_ = std::max(Time0_, best->Header.Time);
    extend(count);
  }

  BlockInMemoryIndex Index;
  BC::Common::ChainParams Params;

private:
  BlockIndex *make(BlockIndex *prev, uint32_t time) {
    BlockIndex *block = BlockIndex::create();
    Owned_.push_back(block);
    block->Prev = prev;
    block->Height = prev ? prev->Height + 1 : 0;
    block->Header.Time = time;
    // Difficulty that moves a little, sizes from tiny to a megabyte
    block->Header.Bits = 0x1B000000 | (0x8000 + Random_() % 0x40000);
    block->SerializedBlockSize = 200 + Random_() % 1000000;
    const uint64_t work = 1000000 + Random_() % 1000000;
    block->ChainWork = prev ? prev->ChainWork + UInt<256>(work) : UInt<256>(work);
    block->Flags.store(BFHeaderDone | BFHeaderReady | BFDataReady | BFOnChain);
    return block;
  }

  std::mt19937 Random_;
  const uint32_t Time0_ = 1600000000;
  uint32_t Clock_ = Time0_;
  std::vector<BlockIndex*> Owned_;
};

// The block statistics database as its connects and disconnects leave it: the facts of each block
// by the block, so one a reorganization replaced is never taken for the block now at its height,
// and the hours kept as the database keeps them. follow() takes it to the best chain, no higher
// than Height
class CFactsDb : public BC::DB::IBlockStatsDb {
public:
  explicit CFactsDb(CChain &chain) : Chain_(chain) {
    Hours.load(chain.Index.genesis()->Header.Time / CFactsHours::HourSeconds, std::vector<CBlockFacts>(), nullptr, 0);
    Hours.publish();
  }

  bool queryBlockFacts(const BlockIndex &index, CBlockFacts &facts) const override {
    if (!Connected_.count(&index))
      return false;
    facts = Facts.at(&index);
    return true;
  }

  CFactsHours::CSnapshotRef factsHours() const override { return Hours.current(); }

  // A disconnect a block, as far back as the best chain, then the connects: each publishes
  void follow() {
    const BlockIndex *tip = Hours.tip();
    while (tip && Chain_.Index.indexByHeight(tip->Height) != tip) {
      Hours.remove(Facts.at(tip), tip->Prev ? TimeMax_.at(tip->Prev) : 0);
      Hours.publish();
      Connected_.erase(tip);
      tip = tip->Prev;
    }
    const BlockIndex *best = Chain_.Index.best();
    for (uint32_t height = tip ? tip->Height + 1 : 0; height <= std::min(best->Height, Height); height++) {
      const BlockIndex *block = Chain_.Index.indexByHeight(height);
      const uint32_t timeMax = std::max(tip ? TimeMax_.at(tip) : 0, block->Header.Time);
      TimeMax_[block] = timeMax;
      ASSERT_TRUE(Hours.add(block, timeMax, factsOf(block)));
      Hours.publish();
      Connected_.insert(block);
      tip = block;
    }
  }

  // The sum of the facts of the best chain up to this height
  CFactsSum sum(uint32_t height) const {
    CFactsSum sum;
    for (uint32_t i = 0; i <= height; i++)
      sum.add(Facts.at(Chain_.Index.indexByHeight(i)));
    return sum;
  }

  // The utxo set and the money only grow
  const CBlockFacts &factsOf(const BlockIndex *block) {
    auto it = Facts.find(block);
    if (it != Facts.end())
      return it->second;
    CBlockFacts facts;
    facts.Transactions = 1 + Random_() % 3000;
    facts.Inputs = Random_() % 5000;
    facts.Outputs = facts.Inputs + 1 + Random_() % 200;
    facts.Coins = facts.Outputs - Random_() % 2;
    facts.Fees = Random_() % 100000;
    facts.Reward = 5000000000LL + facts.Fees;
    facts.Burned = Random_() % 1000;
    return Facts[block] = facts;
  }

  CFactsHours Hours;
  std::unordered_map<const BlockIndex*, CBlockFacts> Facts;
  uint32_t Height = UINT32_MAX;

private:
  CChain &Chain_;
  std::unordered_map<const BlockIndex*, uint32_t> TimeMax_;
  std::unordered_set<const BlockIndex*> Connected_;
  std::mt19937 Random_{11};
};

void expectSameSum(const CFactsSum &a, const CFactsSum &b)
{
  EXPECT_EQ(a.Transactions, b.Transactions);
  EXPECT_EQ(a.Inputs, b.Inputs);
  EXPECT_EQ(a.Outputs, b.Outputs);
  EXPECT_EQ(a.Coins, b.Coins);
  EXPECT_EQ(a.Reward.getDecimal(), b.Reward.getDecimal());
  EXPECT_EQ(a.Fees.getDecimal(), b.Fees.getDecimal());
  EXPECT_EQ(a.Burned.getDecimal(), b.Burned.getDecimal());
}

std::vector<CBlockFacts> hoursOf(const CFactsHours::CSnapshot &hours)
{
  std::vector<CBlockFacts> result;
  for (uint32_t i = 0; i < hours.hours(); i++)
    result.push_back(hours.hour(i));
  return result;
}

void expectSameHours(const std::vector<CBlockFacts> &a, const std::vector<CBlockFacts> &b)
{
  ASSERT_EQ(a.size(), b.size());
  for (size_t i = 0; i < a.size(); i++) {
    ASSERT_EQ(a[i].Transactions, b[i].Transactions) << "hour " << i;
    ASSERT_EQ(a[i].Inputs, b[i].Inputs) << "hour " << i;
    ASSERT_EQ(a[i].Outputs, b[i].Outputs) << "hour " << i;
    ASSERT_EQ(a[i].Coins, b[i].Coins) << "hour " << i;
    ASSERT_EQ(a[i].Reward, b[i].Reward) << "hour " << i;
    ASSERT_EQ(a[i].Fees, b[i].Fees) << "hour " << i;
    ASSERT_EQ(a[i].Burned, b[i].Burned) << "hour " << i;
  }
}

std::string money(const UInt<128> &value)
{
  return FormatMoney(value, BC::Configuration::RationalPartSize);
}

rapidjson::Document writeChain(CChain &chain, const CChainStats::CSnapshot &table, const CChainStats::CRange &range)
{
  xmstream stream;
  CChainStats::writeChain(stream, chain.Index, table, range, chain.Params);
  rapidjson::Document reply;
  reply.Parse(static_cast<const char*>(stream.data()), stream.sizeOf());
  EXPECT_FALSE(reply.HasParseError());
  return reply;
}

// Every point of a reply against the database: one with facts has those of its blocks and the utxo
// set after its last block, all of them blocks the database has. A point of blocks up to `known`
// must have them; one without blocks says nothing
void expectFacts(const rapidjson::Document &reply, CChain &chain, CFactsDb &db, uint32_t factsHeight, uint32_t known)
{
  uint32_t next = reply["first_height"].GetUint();
  for (uint32_t i = 0; i < reply["count"].GetUint(); i++) {
    const uint32_t blocks = reply["blocks"][i].GetUint();
    next += blocks;
    if (reply["tx_count"][i].IsNull()) {
      EXPECT_TRUE(reply["utxo_count"][i].IsNull()) << "point " << i;
      EXPECT_TRUE(reply["supply"][i].IsNull()) << "point " << i;
      EXPECT_TRUE(!blocks || next - 1 > known) << "point " << i << " ends at block " << next - 1;
      continue;
    }
    ASSERT_GT(next, 0u) << "point " << i;
    ASSERT_LE(next - 1, factsHeight) << "point " << i;
    CFactsSum own;
    for (uint32_t h = next - blocks; h < next; h++)
      own.add(db.Facts.at(chain.Index.indexByHeight(h)));
    const CFactsSum upTo = db.sum(next - 1);
    EXPECT_EQ(reply["tx_count"][i].GetUint64(), own.Transactions) << "point " << i;
    EXPECT_EQ(reply["inputs"][i].GetUint64(), own.Inputs) << "point " << i;
    EXPECT_EQ(reply["outputs"][i].GetUint64(), own.Outputs) << "point " << i;
    EXPECT_EQ(reply["reward"][i].GetString(), money(own.Reward)) << "point " << i;
    EXPECT_EQ(reply["fees"][i].GetString(), money(own.Fees)) << "point " << i;
    EXPECT_EQ(reply["burned"][i].GetString(), money(own.Burned)) << "point " << i;
    EXPECT_EQ(reply["utxo_count"][i].GetUint64(), upTo.utxoCount()) << "point " << i;
    EXPECT_EQ(reply["supply"][i].GetString(), money(upTo.supply())) << "point " << i;
  }
}

// The hours of the chain as a database that connected each block of it once has them
std::vector<CBlockFacts> hoursFromScratch(CChain &chain, CFactsDb &db)
{
  CFactsHours hours;
  hours.load(chain.Index.genesis()->Header.Time / CFactsHours::HourSeconds, std::vector<CBlockFacts>(), nullptr, 0);
  uint32_t timeMax = 0;
  for (uint32_t height = 0; height <= chain.Index.best()->Height; height++) {
    const BlockIndex *block = chain.Index.indexByHeight(height);
    timeMax = std::max(timeMax, block->Header.Time);
    hours.add(block, timeMax, db.factsOf(block));
  }
  hours.publish();
  return hoursOf(*hours.current().get());
}

void expectSame(const CChainStats::CSnapshot &kept, const CChainStats::CSnapshot &built)
{
  ASSERT_EQ(kept.tip(), built.tip());
  ASSERT_EQ(kept.firstHour(), built.firstHour());
  ASSERT_EQ(kept.hours(), built.hours());
  EXPECT_EQ(kept.chainBytes(), built.chainBytes());
  for (uint32_t i = 0; i < built.hours(); i++) {
    const CChainStats::CHour &a = kept.hour(i);
    const CChainStats::CHour &b = built.hour(i);
    ASSERT_EQ(a.FirstHeight, b.FirstHeight) << "hour " << i;
    ASSERT_EQ(a.Blocks, b.Blocks) << "hour " << i;
    ASSERT_EQ(a.Bytes, b.Bytes) << "hour " << i;
    ASSERT_EQ(a.Work, b.Work) << "hour " << i;
    ASSERT_EQ(a.Difficulty, b.Difficulty) << "hour " << i;
    ASSERT_EQ(a.Required, b.Required) << "hour " << i;
  }
  for (uint32_t i = 0; i <= built.hours(); i++) {
    const CChainStats::CSum a = kept.before(i);
    const CChainStats::CSum b = built.before(i);
    ASSERT_EQ(a.Bytes, b.Bytes) << "hour " << i;
    ASSERT_EQ(a.Work.Sum, b.Work.Sum) << "hour " << i;
    ASSERT_EQ(a.Work.Rest, b.Work.Rest) << "hour " << i;
    ASSERT_EQ(a.Difficulty.Sum, b.Difficulty.Sum) << "hour " << i;
    ASSERT_EQ(a.Difficulty.Rest, b.Difficulty.Rest) << "hour " << i;
  }
}

// What the table says against the blocks themselves: every block in the hour of its time made
// monotonic, the work of an hour is that of its blocks, an hour without them required what the
// block after it had
void expectMatchesChain(const CChainStats::CSnapshot &table, CChain &chain)
{
  const BlockIndex *best = chain.Index.best();
  uint32_t timeMax = 0;
  uint64_t bytes = 0;
  std::vector<uint32_t> blocks(table.hours());
  for (uint32_t height = 0; height <= best->Height; height++) {
    const BlockIndex *block = chain.Index.indexByHeight(height);
    timeMax = std::max(timeMax, block->Header.Time);
    const uint32_t hour = timeMax / CChainStats::HourSeconds - table.firstHour();
    ASSERT_LT(hour, table.hours());
    blocks[hour]++;
    bytes += block->SerializedBlockSize;
    EXPECT_LE(table.hour(hour).FirstHeight, height);
  }
  EXPECT_EQ(table.chainBytes(), bytes);
  double work = 0;
  unsigned empty = 0;
  for (uint32_t i = 0; i < table.hours(); i++) {
    const CChainStats::CHour &hour = table.hour(i);
    EXPECT_EQ(hour.Blocks, blocks[i]) << "hour " << i;
    EXPECT_DOUBLE_EQ(table.before(i + 1).Work.since(table.before(i).Work), hour.Work) << "hour " << i;
    EXPECT_DOUBLE_EQ(table.before(i + 1).Difficulty.since(table.before(i).Difficulty), hour.Difficulty) << "hour " << i;
    EXPECT_EQ(table.before(i + 1).Bytes - table.before(i).Bytes, hour.Bytes) << "hour " << i;
    work += hour.Work;
    if (hour.Blocks || i + 1 == table.hours()) {
      EXPECT_EQ(hour.Required, 0) << "hour " << i;
      continue;
    }
    const BlockIndex *next = chain.Index.indexByHeight(hour.FirstHeight);
    EXPECT_EQ(hour.Required, BC::Common::GetDifficulty(next->Header, chain.Params)) << "hour " << i;
    empty++;
  }
  EXPECT_GT(empty, 0u);
  EXPECT_NEAR(work, best->ChainWork.getDouble(), best->ChainWork.getDouble() * 1e-12);
}

}

// An algorithm that lost its miners: its difficulty is far below the precision of the sum
TEST(ChainStats, RunningSumKeepsSmallAfterLarge)
{
  CChainStats::CRunningSum sum;
  for (int i = 0; i < 100000; i++)
    sum.add(1234567.891 + i);
  const CChainStats::CRunningSum before = sum;
  for (int i = 0; i < 24; i++)
    sum.add(0.000244140625 / 3);
  EXPECT_NEAR(sum.since(before), 0.000244140625 * 8, 1e-15);
}

TEST(ChainStats, BuildMatchesChain)
{
  CChain chain(1);
  chain.extend(5000);
  CChainStats stats;
  CChainStats::CSnapshotRef table = stats.current(chain.Index, chain.Params);
  expectMatchesChain(*table.get(), chain);
}

TEST(ChainStats, BlockByBlockMatchesBuild)
{
  CChain chain(2);
  CChainStats kept;
  for (int i = 0; i < 3000; i++) {
    chain.extend(1 + i % 3);
    kept.current(chain.Index, chain.Params);
  }
  CChainStats built;
  expectSame(*kept.current(chain.Index, chain.Params).get(), *built.current(chain.Index, chain.Params).get());
}

TEST(ChainStats, ReorganizationsMatchBuild)
{
  CChain chain(3);
  chain.extend(2000);
  CChainStats kept;
  kept.current(chain.Index, chain.Params);
  std::mt19937 random(4);
  for (int i = 0; i < 400; i++) {
    // Mostly a block or two back, now and then a day of blocks, once in a while from the genesis
    const uint32_t height = chain.Index.best()->Height;
    uint32_t depth = 1 + random() % 3;
    if (i % 10 == 0)
      depth = 1 + random() % 200;
    if (i % 97 == 0)
      depth = height;
    // The new branch shorter than the old one at times: the heights above it are cleared
    const int count = std::max(1, static_cast<int>(depth) + static_cast<int>(random() % 5) - 2);
    chain.reorganize(height - std::min(depth, height), count);
    CChainStats::CSnapshotRef table = kept.current(chain.Index, chain.Params);
    CChainStats built;
    expectSame(*table.get(), *built.current(chain.Index, chain.Params).get());
    chain.extend(random() % 4);
  }
}

// A snapshot taken before a reorganization keeps reading what it read: the hours it shares are
// never written under it
TEST(ChainStats, OldSnapshotStaysPut)
{
  CChain chain(5);
  chain.extend(3000);
  CChainStats stats;
  CChainStats::CSnapshotRef before = stats.current(chain.Index, chain.Params);
  std::vector<CChainStats::CHour> copy;
  for (uint32_t i = 0; i < before.get()->hours(); i++)
    copy.push_back(before.get()->hour(i));

  chain.reorganize(chain.Index.best()->Height - 500, 700);
  stats.current(chain.Index, chain.Params);
  chain.extend(300);
  stats.current(chain.Index, chain.Params);

  for (uint32_t i = 0; i < before.get()->hours(); i++) {
    const CChainStats::CHour &hour = before.get()->hour(i);
    ASSERT_EQ(hour.FirstHeight, copy[i].FirstHeight);
    ASSERT_EQ(hour.Blocks, copy[i].Blocks);
    ASSERT_EQ(hour.Bytes, copy[i].Bytes);
    ASSERT_EQ(hour.Work, copy[i].Work);
  }
}

TEST(ChainStats, RecentDay)
{
  CChain chain(6);
  chain.extend(1000);
  const BlockIndex *tip = chain.Index.best();
  const CChainStats::CRecent day = CChainStats::recent(chain.Index, tip, 86400);
  // Blocks are ten minutes apart with gaps: the day before the tip has at most 144 and some
  EXPECT_GT(day.Blocks, 100u);
  EXPECT_LE(day.Blocks, 150u);
  const BlockIndex *base = chain.Index.indexByHeight(tip->Height - day.Blocks);
  EXPECT_DOUBLE_EQ(day.Work, (tip->ChainWork - base->ChainWork).getDouble());
}

// A point a block where the range holds few enough of them: the blocks whose time made monotonic is
// in the range, in height order, with their own sizes and times, and what comes before them
TEST(ChainStats, BlockPointsMatchChain)
{
  CChain chain(7);
  chain.extend(3000);
  CChainStats stats;
  CChainStats::CSnapshotRef table = stats.current(chain.Index, chain.Params);
  const BlockIndex *best = chain.Index.best();

  std::vector<uint32_t> times;
  uint32_t timeMax = 0;
  for (uint32_t height = 0; height <= best->Height; height++) {
    timeMax = std::max(timeMax, chain.Index.indexByHeight(height)->Header.Time);
    times.push_back(timeMax);
  }
  // A day in the middle of the chain, from a time inside an hour
  const uint64_t from = times[1000] + 1234;
  const uint64_t to = from + 86400;

  CChainStats::CRange range;
  ASSERT_EQ(CChainStats::chainRange(*table.get(), 0, std::nullopt, from, to, range), "");
  ASSERT_TRUE(range.Blocks);
  xmstream stream;
  CChainStats::writeChain(stream, chain.Index, *table.get(), range, chain.Params);
  rapidjson::Document reply;
  reply.Parse(static_cast<const char*>(stream.data()), stream.sizeOf());
  ASSERT_FALSE(reply.HasParseError());

  uint32_t first = 0;
  while (times[first] < from)
    first++;
  uint32_t end = first;
  uint64_t bytesBefore = 0;
  for (uint32_t height = 0; height < first; height++)
    bytesBefore += chain.Index.indexByHeight(height)->SerializedBlockSize;
  while (end <= best->Height && times[end] < to)
    end++;
  ASSERT_GT(end - first, 50u);

  EXPECT_EQ(reply["step"].GetUint64(), 0u);
  EXPECT_EQ(reply["first_height"].GetUint(), first);
  EXPECT_EQ(reply["size_before"].GetUint64(), bytesBefore);
  EXPECT_EQ(reply["time_before"].GetUint(), times[first - 1]);
  ASSERT_EQ(reply["count"].GetUint(), end - first);
  const rapidjson::Value &time = reply["time"];
  const rapidjson::Value &bytes = reply["bytes"];
  const rapidjson::Value &blocks = reply["blocks"];
  ASSERT_EQ(time.Size(), end - first);
  for (uint32_t i = 0; i < end - first; i++) {
    const BlockIndex *block = chain.Index.indexByHeight(first + i);
    EXPECT_EQ(time[i].GetUint(), block->Header.Time) << "block " << first + i;
    EXPECT_EQ(bytes[i].GetUint64(), block->SerializedBlockSize) << "block " << first + i;
    EXPECT_EQ(blocks[i].GetUint(), 1u);
  }

  // The whole chain has more blocks than that: hours
  CChainStats::CRange wide;
  ASSERT_EQ(CChainStats::chainRange(*table.get(), 0, std::nullopt, std::nullopt, std::nullopt, wide), "");
  EXPECT_FALSE(wide.Blocks);
  EXPECT_EQ(wide.Step, CChainStats::HourSeconds);
}

// A tip stamped before a block under it still ends the range up to it, given by span or by `to` at
// its own time: both go up to the tip, a point a block and an hour a point
TEST(ChainStats, RangeReachesTipStampedEarlier)
{
  CChain chain(9);
  chain.extend(1000);
  uint32_t timeMax = 0;
  for (uint32_t height = 0; height < chain.Index.best()->Height; height++)
    timeMax = std::max(timeMax, chain.Index.indexByHeight(height)->Header.Time);
  while (chain.Index.best()->Header.Time >= timeMax) {
    timeMax = chain.Index.best()->Header.Time;
    chain.extend(1);
  }
  const BlockIndex *best = chain.Index.best();
  CChainStats stats;
  CChainStats::CSnapshotRef table = stats.current(chain.Index, chain.Params);

  for (std::optional<uint64_t> to: {std::optional<uint64_t>(), std::optional<uint64_t>(best->Header.Time + 1)}) {
    CChainStats::CRange range;
    ASSERT_EQ(CChainStats::chainRange(*table.get(), 0, 86400, std::nullopt, to, range), "");
    ASSERT_TRUE(range.Blocks);
    xmstream stream;
    CChainStats::writeChain(stream, chain.Index, *table.get(), range, chain.Params);
    rapidjson::Document reply;
    reply.Parse(static_cast<const char*>(stream.data()), stream.sizeOf());
    ASSERT_FALSE(reply.HasParseError());
    EXPECT_EQ(reply["first_height"].GetUint() + reply["count"].GetUint(), best->Height + 1);
    EXPECT_EQ(reply["tip_time_monotonic"].GetUint(), timeMax);

    CChainStats::CRange hours;
    ASSERT_EQ(CChainStats::chainRange(*table.get(), CChainStats::HourSeconds, 86400, std::nullopt, to, hours), "");
    EXPECT_GT(hours.From + hours.Count * CChainStats::HourSeconds, timeMax);
  }
}

// By heights: the blocks of [from, to) exactly, ties of time or not
TEST(ChainStats, BlockPointsByHeight)
{
  CChain chain(8);
  chain.extend(3000);
  CChainStats stats;
  CChainStats::CSnapshotRef table = stats.current(chain.Index, chain.Params);

  CChainStats::CRange range;
  ASSERT_EQ(CChainStats::blockRange(*table.get(), 1234, 1734, range), "");
  xmstream stream;
  CChainStats::writeChain(stream, chain.Index, *table.get(), range, chain.Params);
  rapidjson::Document reply;
  reply.Parse(static_cast<const char*>(stream.data()), stream.sizeOf());
  ASSERT_FALSE(reply.HasParseError());

  uint64_t bytesBefore = 0;
  uint32_t timeBefore = 0;
  for (uint32_t height = 0; height < 1234; height++) {
    bytesBefore += chain.Index.indexByHeight(height)->SerializedBlockSize;
    timeBefore = std::max(timeBefore, chain.Index.indexByHeight(height)->Header.Time);
  }
  EXPECT_TRUE(reply["by_height"].GetBool());
  EXPECT_EQ(reply["first_height"].GetUint(), 1234u);
  EXPECT_EQ(reply["size_before"].GetUint64(), bytesBefore);
  EXPECT_EQ(reply["time_before"].GetUint(), timeBefore);
  ASSERT_EQ(reply["count"].GetUint(), 500u);
  for (uint32_t i = 0; i < 500; i++) {
    const BlockIndex *block = chain.Index.indexByHeight(1234 + i);
    EXPECT_EQ(reply["time"][i].GetUint(), block->Header.Time);
    EXPECT_EQ(reply["bytes"][i].GetUint64(), block->SerializedBlockSize);
  }

  CChainStats::CRange tooMany;
  EXPECT_NE(CChainStats::blockRange(*table.get(), 0, CChainStats::MaxBlockPoints + 1, tooMany), "");
}

// The facts of the database in a reply: an hour each, a block each, past the tip
TEST(ChainStats, FactsMatchDatabase)
{
  CChain chain(10);
  chain.extend(5000);
  CFactsDb db(chain);
  db.follow();
  CChainStats stats;
  stats.build(chain.Index, chain.Params, &db);
  CChainStats::CSnapshotRef table = stats.current(chain.Index, chain.Params);
  const uint32_t tip = chain.Index.best()->Height;
  expectSameSum(db.Hours.current().get()->total(), db.sum(tip));

  CChainStats::CRange range;
  ASSERT_EQ(CChainStats::chainRange(*table.get(), CChainStats::HourSeconds, std::nullopt, std::nullopt, std::nullopt, range), "");
  expectFacts(writeChain(chain, *table.get(), range), chain, db, tip, tip);
  CChainStats::CRange days;
  ASSERT_EQ(CChainStats::chainRange(*table.get(), 86400, 10 * 86400, std::nullopt, std::nullopt, days), "");
  expectFacts(writeChain(chain, *table.get(), days), chain, db, tip, tip);

  CChainStats::CRange blocks;
  ASSERT_EQ(CChainStats::blockRange(*table.get(), 1234, 1734, blocks), "");
  rapidjson::Document reply = writeChain(chain, *table.get(), blocks);
  ASSERT_EQ(reply["count"].GetUint(), 500u);
  expectFacts(reply, chain, db, tip, tip);

  // Past the tip the utxo set is not known yet
  CChainStats::CRange future;
  const uint64_t end = (static_cast<uint64_t>(table.get()->firstHour()) + table.get()->hours() + 3) * CChainStats::HourSeconds;
  ASSERT_EQ(CChainStats::chainRange(*table.get(), CChainStats::HourSeconds, 86400, std::nullopt, end, future), "");
  reply = writeChain(chain, *table.get(), future);
  EXPECT_TRUE(reply["utxo_count"][future.Count - 1].IsNull());
  EXPECT_FALSE(reply["supply"][0].IsNull());
  expectFacts(reply, chain, db, tip, tip);
}

// A database behind the chain holds back its facts alone: the blocks, the work and the sizes go up
// to the tip
TEST(ChainStats, FactsBehindTable)
{
  CChain chain(12);
  chain.extend(3000);
  CFactsDb db(chain);
  db.Height = 2000;
  db.follow();
  CChainStats stats;
  stats.build(chain.Index, chain.Params, &db);
  CChainStats::CSnapshotRef table = stats.current(chain.Index, chain.Params);
  ASSERT_EQ(table.get()->tip(), chain.Index.best());

  CChainStats::CRange range;
  ASSERT_EQ(CChainStats::chainRange(*table.get(), CChainStats::HourSeconds, std::nullopt, std::nullopt, std::nullopt, range), "");
  rapidjson::Document reply = writeChain(chain, *table.get(), range);
  uint64_t blocks = 0;
  for (uint64_t i = 0; i < range.Count; i++)
    blocks += reply["blocks"][i].GetUint();
  EXPECT_EQ(blocks, chain.Index.best()->Height + 1u);
  EXPECT_TRUE(reply["tx_count"][range.Count - 1].IsNull());
  EXPECT_FALSE(reply["work"][range.Count - 1].IsNull());
  expectFacts(reply, chain, db, 2000, 1900);

  CChainStats::CRange blockRange;
  ASSERT_EQ(CChainStats::blockRange(*table.get(), 1800, 2200, blockRange), "");
  reply = writeChain(chain, *table.get(), blockRange);
  expectFacts(reply, chain, db, 2000, 2000);
  EXPECT_FALSE(reply["tx_count"][200].IsNull());
  EXPECT_TRUE(reply["tx_count"][201].IsNull());

  xmstream stream;
  {
    JSON::Object object(stream);
    CChainStats::writeSummary(object, chain.Index, table.get(), chain.Params);
  }
  rapidjson::Document summary;
  summary.Parse(static_cast<const char*>(stream.data()), stream.sizeOf());
  ASSERT_FALSE(summary.HasParseError());
  EXPECT_EQ(summary["facts_height"].GetUint(), 2000u);
  EXPECT_EQ(summary["txs_total"].GetUint64(), db.sum(2000).Transactions);
  EXPECT_EQ(summary["circulating_supply"].GetString(), money(db.sum(2000).supply()));

  db.Height = UINT32_MAX;
  db.follow();
  reply = writeChain(chain, *table.get(), range);
  expectFacts(reply, chain, db, chain.Index.best()->Height, chain.Index.best()->Height);
}

// The hours of the database through reorganizations against the ones of a database that connected
// the chain once; a snapshot taken before keeps reading what it read
TEST(ChainStats, FactsThroughReorganizations)
{
  CChain chain(13);
  chain.extend(2000);
  CFactsDb db(chain);
  db.follow();
  std::mt19937 random(14);
  for (int i = 0; i < 300; i++) {
    const uint32_t height = chain.Index.best()->Height;
    uint32_t depth = 1 + random() % 3;
    if (i % 10 == 0)
      depth = 1 + random() % 200;
    if (i % 97 == 0)
      depth = height;
    const int count = std::max(1, static_cast<int>(depth) + static_cast<int>(random() % 5) - 2);

    CFactsHours::CSnapshotRef before = db.Hours.current();
    const std::vector<CBlockFacts> kept = hoursOf(*before.get());
    chain.reorganize(height - std::min(depth, height), count);
    db.follow();
    expectSameHours(hoursOf(*db.Hours.current().get()), hoursFromScratch(chain, db));
    expectSameSum(db.Hours.current().get()->total(), db.sum(chain.Index.best()->Height));
    expectSameHours(hoursOf(*before.get()), kept);
    chain.extend(random() % 4);
    db.follow();
  }
}

// The database on a branch the chain left: the hours from the one of the fork have none of its
// facts until it follows
TEST(ChainStats, FactsOffTheChain)
{
  CChain chain(16);
  chain.extend(3000);
  CFactsDb db(chain);
  db.follow();
  CChainStats stats;
  stats.build(chain.Index, chain.Params, &db);
  chain.reorganize(2800, 250);
  CChainStats::CSnapshotRef table = stats.current(chain.Index, chain.Params);

  CChainStats::CRange range;
  ASSERT_EQ(CChainStats::chainRange(*table.get(), CChainStats::HourSeconds, 10 * 86400, std::nullopt, std::nullopt, range), "");
  rapidjson::Document reply = writeChain(chain, *table.get(), range);
  // Below the fork the facts are the same on either branch
  expectFacts(reply, chain, db, 2800, 2700);
  EXPECT_TRUE(reply["tx_count"][range.Count - 1].IsNull());

  db.follow();
  reply = writeChain(chain, *table.get(), range);
  expectFacts(reply, chain, db, chain.Index.best()->Height, chain.Index.best()->Height);
}

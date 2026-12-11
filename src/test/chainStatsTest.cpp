// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The hour table kept up block by block, through reorganizations, against one built at once
// from the chain it ends on

#include "common/chainStats.h"
#include "common/blockDataBase.h"
#include "p2putils/xmstream.h"
#include "rapidjson/document.h"

#include <gtest/gtest.h>

#include <memory>
#include <random>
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

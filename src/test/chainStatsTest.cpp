// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The hour table kept up block by block, through reorganizations, against one built at once
// from the chain it ends on

#include "common/chainStats.h"
#include "common/blockDataBase.h"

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

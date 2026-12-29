// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "BC/bc.h"
#include "common/factsHours.h"
#include "common/intrusive_ptr.h"
#include "common/powAlgos.h"

#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class BlockInMemoryIndex;
class xmstream;
namespace BC {
namespace DB {
class IBlockStatsDb;
}
}
namespace JSON {
class Object;
}

// The best chain hour by hour, from the block index alone: the time, the bits, the size and the
// chain work of every block are in memory, so neither a database nor a block file is read. A block
// counts in the hour of its time made monotonic - one stamped earlier than a block before it goes
// to that block's hour - so every hour is a run of heights.
//
// Published as snapshots, wait-free for readers. The past hours are shared by the snapshots and
// only appended to, the current one is in each snapshot. A request that finds the chain moved
// updates the table unless another one is at it already, in which case it takes the snapshot there
// is: it stays behind by the blocks of the update under way.
//
// The facts of the blocks (transactions, the money) are the block statistics database's, by the
// hour as well: a reply takes them from it, as far as the database has the blocks
class CChainStats {
public:
  static constexpr uint32_t HourSeconds = 3600;
  // The algorithms counted apart: none for a coin mined by one, its totals say it all
  static constexpr unsigned AlgoSlots = CPowAlgos::Count > 1 ? CPowAlgos::Count : 0;
  // The last block of each algorithm: a retarget starts from it
  using CLastOfAlgo = std::array<const BC::Common::BlockIndex*, AlgoSlots>;

  // The blocks of one algorithm: its own work, from its own difficulty
  struct CAlgoHour {
    uint32_t Blocks = 0;
    // Whether a block of it could follow the end of the hour (CPowAlgos::enabled): one not yet
    // introduced or locked out has neither a difficulty nor a hashrate
    bool Enabled = true;
    double Work = 0;
    double Difficulty = 0;
    // With none of its blocks in the hour, the difficulty its next block needed at the end of it,
    // as the coin's retarget gives it (CPowAlgos::requiredBits); 0 where it gives none
    double Required = 0;
  };

  // A running sum and what rounding took from it: a difference of two stays exact where the
  // difficulty of an hour is a billionth of the sum, as after a chain or an algorithm lost its miners
  struct CRunningSum {
    double Sum = 0;
    double Rest = 0;

    void add(double value) {
      const double next = Sum + value;
      const double added = next - Sum;
      Rest += (Sum - (next - added)) + (value - added);
      Sum = next;
    }

    double since(const CRunningSum &before) const { return (Sum - before.Sum) + (Rest - before.Rest); }
  };

  // What the hours before one add up to
  struct CAlgoSum {
    uint32_t Blocks = 0;
    CRunningSum Work;
    CRunningSum Difficulty;
  };

  struct CSum {
    uint64_t Bytes = 0;
    CRunningSum Work;
    CRunningSum Difficulty;
    [[no_unique_address]] std::array<CAlgoSum, AlgoSlots> Algos;
  };

  struct CHour {
    // From the genesis block to the start of the hour: any run of hours is one subtraction
    CSum Before;
    // The first block of the hour; for an hour without blocks, the first one after it
    uint32_t FirstHeight = 0;
    uint32_t Blocks = 0;
    uint64_t Bytes = 0;
    // The proofs of the blocks, and the sum of their difficulties
    double Work = 0;
    double Difficulty = 0;
    // An hour without blocks: the difficulty of the block after it, which is what the hour required
    double Required = 0;
    [[no_unique_address]] std::array<CAlgoHour, AlgoSlots> Algos;
  };

  using CHourStore = CHourChunks<CHour>;

  // Aligned for the reference count atomic_intrusive_ptr keeps in the low bits of the pointer
  class alignas(512) CSnapshot {
  public:
    // Hours from the one of the genesis block, the last one is the current
    uint32_t hours() const { return Closed_ + 1; }
    const CHour &hour(uint32_t index) const;
    // Every hour before this one summed, all of them for hours()
    CSum before(uint32_t hour) const;
    // The unix hour (time / HourSeconds) of hour 0
    uint32_t firstHour() const { return FirstHour_; }
    uint64_t chainBytes() const { return ChainBytes_; }
    const BC::Common::BlockIndex *tip() const { return Tip_; }
    // The database of the facts of the blocks, null without one
    const BC::DB::IBlockStatsDb *factsDb() const { return FactsDb_; }

    uintptr_t ref_fetch_add(uintptr_t count) const { return Refs_.fetch_add(count); }
    uintptr_t ref_fetch_sub(uintptr_t count) const { return Refs_.fetch_sub(count); }

  private:
    mutable std::atomic<uintptr_t> Refs_ = 0;
    intrusive_ptr<CHourStore> Store_;
    uint32_t FirstHour_ = 0;
    // Hours [0, Closed_) are in the store, hour Closed_ is Open_
    uint32_t Closed_ = 0;
    CHour Open_;
    // The block time made monotonic, at the tip
    uint32_t TimeMax_ = 0;
    // The last block before the open hour, null when the open hour is the first
    const BC::Common::BlockIndex *BeforeOpen_ = nullptr;
    const BC::Common::BlockIndex *Tip_ = nullptr;
    // Up to the tip: an algorithm out of use has it millions of blocks back
    [[no_unique_address]] CLastOfAlgo LastOfAlgo_ = {};
    uint64_t ChainBytes_ = 0;
    const BC::DB::IBlockStatsDb *FactsDb_ = nullptr;

    friend class CChainStats;
  };

  using CSnapshotRef = intrusive_ptr<CSnapshot>;

  // The blocks of the day before the best block and their work: what a summary reports as the
  // block rate and the hashrate. A count, so no table is needed
  struct CRecent {
    uint32_t Blocks = 0;
    double Work = 0;
    // From the block before the first of them to the best block
    uint32_t Seconds = 0;
  };

  // The points stats/chain replies with: Count of them, Step seconds each from From; with Blocks,
  // a point for each block of [From, To), heights with ByHeight
  struct CRange {
    uint64_t From = 0;
    uint64_t To = 0;
    uint64_t Step = 0;
    uint64_t Count = 0;
    bool Blocks = false;
    bool ByHeight = false;
  };

  // A chart is a few hundred points: the limit keeps a reply in tens of kilobytes
  static constexpr uint64_t MaxPoints = 5000;
  // Step 0 asks for the finest points there are: a block each up to this many in the range, an
  // hour each above. A block point of a coin of several algorithms has a difficulty of each
  static constexpr uint64_t MaxBlockPoints = 2000;

  CChainStats();
  ~CChainStats();

  // Any thread: the table up to the best block, null only while the first build is under way
  CSnapshotRef current(BlockInMemoryIndex &blockIndex, const BC::Common::ChainParams &chainParams);
  // The whole chain once, before a request may come: later ones only add the new blocks. The
  // replies take the facts of the blocks from the database, when there is one
  void build(BlockInMemoryIndex &blockIndex, const BC::Common::ChainParams &chainParams, const BC::DB::IBlockStatsDb *factsDb);
  static CRecent recent(BlockInMemoryIndex &blockIndex, const BC::Common::BlockIndex *tip, uint32_t seconds);

  // The API of an HTTP server, whichever coin's it is. stats/chain: the range ends at the best
  // block unless `to` says otherwise and starts `span` seconds before its end, or at `from`, or at
  // the genesis block, aligned to the step; step 0 for the finest points. Empty, or why the step
  // makes no range
  static std::string chainRange(const CSnapshot &table,
                                uint64_t step,
                                std::optional<uint64_t> span,
                                std::optional<uint64_t> from,
                                std::optional<uint64_t> to,
                                CRange &range);
  // stats/chain by heights: a point for each block of [from, to), no more than MaxBlockPoints. A
  // chart by height moves by whole blocks, which times can't say: blocks out of time order share one
  static std::string blockRange(const CSnapshot &table, uint64_t from, uint64_t to, CRange &range);
  // Points of a block each are computed here, from the hour that holds the start of the range
  static void writeChain(xmstream &stream,
                         BlockInMemoryIndex &blockIndex,
                         const CSnapshot &table,
                         const CRange &range,
                         const BC::Common::ChainParams &chainParams);
  // The fields of system/summary on the chain: difficulty, hashrate, blocks a day and size
  static void writeSummary(JSON::Object &object,
                           BlockInMemoryIndex &blockIndex,
                           const CSnapshot *table,
                           const BC::Common::ChainParams &chainParams);

private:
  // A point of a reply: the sums of its hours, or of its one block
  struct CPoint {
    uint32_t Blocks = 0;
    uint64_t Bytes = 0;
    double Work = 0;
    double Difficulty = 0;
    // Of the last hour of the point: what its end required
    double Required = 0;
    [[no_unique_address]] std::array<CAlgoHour, AlgoSlots> Algos;
    // Known where the database has every block of the point, and the point has an hour of the table
    CFactsSum Facts;
    bool HasFacts = false;
  };

  // What comes before the points: the first block of them, the bytes and the facts before it and
  // the time of the block before it, made monotonic
  struct CBefore {
    uint32_t Height = 0;
    uint64_t Bytes = 0;
    uint32_t Time = 0;
    CFactsSum Facts;
  };

  // The facts of the database as a reply sees them: its hours, and how many of the table's they
  // have whole
  struct CFacts {
    CFactsHours::CSnapshotRef Hours;
    uint32_t Whole = 0;
  };

  // The hours of the table whose every block the facts have: they may be behind the table, or a few
  // blocks off its chain while the database follows a reorganization
  static CFacts factsOf(BlockInMemoryIndex &blockIndex, const CSnapshot &table);
  static CBefore hourPoints(const CSnapshot &table, const CFacts &facts, const CRange &range, std::vector<CPoint> &points);
  static CBefore blockPoints(BlockInMemoryIndex &blockIndex,
                             const CSnapshot &table,
                             const CFacts &facts,
                             const CRange &range,
                             const BC::Common::ChainParams &chainParams,
                             std::vector<CPoint> &points,
                             std::vector<uint32_t> &times);

  // The hour and everything before it
  static CSum sumAfter(const CHour &hour);
  void update(CSnapshot &snapshot, BlockInMemoryIndex &blockIndex, const BC::Common::ChainParams &chainParams);
  // Back to the start of the hour that holds this block: the hours from there are counted again
  void rewind(CSnapshot &snapshot, const BC::Common::BlockIndex *fork);
  static void openHour(CSnapshot &snapshot, const CSum before, uint32_t firstHeight);
  // The open hour is over: its last block is given, and the difficulty of the block after it
  void closeHour(CSnapshot &snapshot,
                 const BC::Common::BlockIndex *last,
                 uint32_t nextHeight,
                 double nextDifficulty,
                 const BC::Common::ChainParams &chainParams);
  // The difficulties of the algorithms without a block in an hour, or a block, after its last block
  static void requireAlgos(const CLastOfAlgo &lastOfAlgo,
                           std::array<CAlgoHour, AlgoSlots> &algos,
                           const BC::Common::BlockIndex *last,
                           const BC::Common::ChainParams &chainParams);

  atomic_intrusive_ptr<CSnapshot> Current_;
  // Whether a request is updating the table: the only one that writes
  std::atomic<bool> Updating_ = false;
  const BC::DB::IBlockStatsDb *FactsDb_ = nullptr;
};

// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "common/chainStats.h"
#include "common/blockDataBase.h"
#include "common/jsonSerializer.h"
#include "common/utils.h"
#include "db/queries.h"
#include "loguru.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <vector>

namespace {

// The proofs of the blocks after `from` up to `to`; from null means from the genesis block on
double workBetween(const BC::Common::BlockIndex *from, const BC::Common::BlockIndex *to)
{
  return from ? (to->ChainWork - from->ChainWork).getDouble() : to->ChainWork.getDouble();
}

// The time of a block: Time in a bitcoin-like header, Timestamp in Hathor's
template<typename Header> uint32_t blockTime(const Header &header)
{
  if constexpr (requires { header.Time; })
    return header.Time;
  else
    return header.Timestamp;
}

// A power of ten over the value, in steps a double holds exactly
double scale10(double value, int power)
{
  static constexpr int MaxPower = 22;
  static constexpr double Pow10[MaxPower + 1] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                                 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
  for (; power > MaxPower; power -= MaxPower)
    value *= Pow10[MaxPower];
  for (; power < -MaxPower; power += MaxPower)
    value /= Pow10[MaxPower];
  return power >= 0 ? value * Pow10[power] : value / Pow10[-power];
}

// A float for statistics as "%.6g" prints it: six significant digits, more than a chart or a tile
// shows. JSON has no inf or nan, those go as null. The method of jsonWriteDouble of idltool; printf
// was most of the time of a chart of floats
void formatNumber(char (&buffer)[32], double value)
{
  static constexpr int Digits = 6;
  if (!std::isfinite(value)) {
    memcpy(buffer, "null", 5);
    return;
  }

  char *out = buffer;
  if (std::signbit(value)) {
    *out++ = '-';
    value = -value;
  }
  if (value == 0) {
    memcpy(out, "0", 2);
    return;
  }

  // The decimal exponent out of the binary one, one short at times
  int binary;
  std::frexp(value, &binary);
  int exponent = static_cast<int>(std::floor((binary - 1) * 0.30102999566398119));
  double scaled = scale10(value, Digits - 1 - exponent);
  if (scaled >= 1e6) {
    exponent++;
    scaled = scale10(value, Digits - 1 - exponent);
  }
  uint32_t number = static_cast<uint32_t>(std::llrint(scaled));
  if (number >= 1000000) {
    number /= 10;
    exponent++;
  }

  char digits[Digits];
  for (int i = Digits - 1; i >= 0; i--) {
    digits[i] = static_cast<char>('0' + number % 10);
    number /= 10;
  }
  int count = Digits;
  while (count > 1 && digits[count - 1] == '0')
    count--;

  auto put = [&](int from, int to) {
    memcpy(out, digits + from, to - from);
    out += to - from;
  };
  if (exponent < -4 || exponent >= Digits) {
    put(0, 1);
    if (count > 1) {
      *out++ = '.';
      put(1, count);
    }
    *out++ = 'e';
    *out++ = exponent < 0 ? '-' : '+';
    int rest = std::abs(exponent);
    if (rest >= 100) {
      *out++ = static_cast<char>('0' + rest / 100);
      rest %= 100;
    }
    *out++ = static_cast<char>('0' + rest / 10);
    *out++ = static_cast<char>('0' + rest % 10);
  } else if (exponent < 0) {
    *out++ = '0';
    *out++ = '.';
    for (int i = -1; i > exponent; i--)
      *out++ = '0';
    put(0, count);
  } else {
    // Six digits, exponent under six: the zeros cut off the end come back up to the point
    put(0, exponent + 1);
    if (count > exponent + 1) {
      *out++ = '.';
      put(exponent + 1, count);
    }
  }
  *out = 0;
}

void addNumber(JSON::Object &object, const char *name, double value)
{
  char buffer[32];
  formatNumber(buffer, value);
  object.addCustom(name, buffer);
}

void addNumber(JSON::Array &array, double value)
{
  char buffer[32];
  formatNumber(buffer, value);
  array.addCustom(buffer);
}

// Money as the API gives it everywhere: a decimal string of the coin's units, signed (CFactsSum)
std::string formatMoney(const UInt<128> &value)
{
  if (value.isNegative())
    return "-" + FormatMoney(-value, BC::Configuration::RationalPartSize);
  return FormatMoney(value, BC::Configuration::RationalPartSize);
}

// A point's difficulty: the mean of its blocks', or the one its end required
void addDifficulty(JSON::Array &array, uint32_t blocks, double sum, double required)
{
  if (blocks)
    addNumber(array, sum / blocks);
  else if (required > 0)
    addNumber(array, required);
  else
    array.addNull();
}

// The coin gives a difficulty of a header: the bits a retarget asks for, in one like its block
template<typename Header> double bitsDifficulty(Header header, uint32_t bits, const BC::Common::ChainParams &chainParams)
{
  header.Bits = bits;
  return BC::Common::GetDifficulty(header, chainParams);
}

// Whether a block of the algorithm may follow `last`; a coin that does not say has them all always
template<typename Algos> bool algoEnabled([[maybe_unused]] const BC::Common::BlockIndex *last,
                                          [[maybe_unused]] unsigned algo,
                                          [[maybe_unused]] const BC::Common::ChainParams &chainParams)
{
  if constexpr (requires { Algos::enabled(last, algo, chainParams); })
    return Algos::enabled(last, algo, chainParams);
  else
    return true;
}

// The difficulty the algorithm's next block needs after `last`, where the coin's retarget tells
template<typename Algos> double requiredDifficulty([[maybe_unused]] const BC::Common::BlockIndex *last,
                                                   [[maybe_unused]] unsigned algo,
                                                   [[maybe_unused]] const BC::Common::BlockIndex *lastOfAlgo,
                                                   [[maybe_unused]] const BC::Common::ChainParams &chainParams)
{
  if constexpr (requires { Algos::requiredBits(last, algo, lastOfAlgo, chainParams); }) {
    if (const uint32_t bits = Algos::requiredBits(last, algo, lastOfAlgo, chainParams))
      return bitsDifficulty(last->Header, bits, chainParams);
  }
  return 0;
}

}

const CChainStats::CHour &CChainStats::CSnapshot::hour(uint32_t index) const
{
  return index < Closed_ ? Store_.get()->get(index) : Open_;
}

CChainStats::CSum CChainStats::CSnapshot::before(uint32_t hour) const
{
  return hour < hours() ? this->hour(hour).Before : sumAfter(Open_);
}

CChainStats::CSum CChainStats::sumAfter(const CHour &hour)
{
  CSum sum = hour.Before;
  sum.Bytes += hour.Bytes;
  sum.Work.add(hour.Work);
  sum.Difficulty.add(hour.Difficulty);
  for (unsigned a = 0; a < AlgoSlots; a++) {
    sum.Algos[a].Blocks += hour.Algos[a].Blocks;
    sum.Algos[a].Work.add(hour.Algos[a].Work);
    sum.Algos[a].Difficulty.add(hour.Algos[a].Difficulty);
  }
  return sum;
}

CChainStats::CChainStats() = default;
CChainStats::~CChainStats() = default;

CChainStats::CSnapshotRef CChainStats::current(BlockInMemoryIndex &blockIndex, const BC::Common::ChainParams &chainParams)
{
  CSnapshotRef snapshot(Current_);
  if (snapshot.get() && snapshot.get()->Tip_ == blockIndex.best())
    return snapshot;
  if (Updating_.exchange(true, std::memory_order_acquire))
    return snapshot;

  CSnapshot *fresh = new CSnapshot;
  fresh->FactsDb_ = FactsDb_;
  if (const CSnapshot *last = snapshot.get()) {
    fresh->Store_ = last->Store_;
    fresh->FirstHour_ = last->FirstHour_;
    fresh->Closed_ = last->Closed_;
    fresh->Open_ = last->Open_;
    fresh->TimeMax_ = last->TimeMax_;
    fresh->BeforeOpen_ = last->BeforeOpen_;
    fresh->Tip_ = last->Tip_;
    fresh->LastOfAlgo_ = last->LastOfAlgo_;
    fresh->ChainBytes_ = last->ChainBytes_;
  } else {
    fresh->Store_ = intrusive_ptr<CHourStore>(new CHourStore);
    fresh->FirstHour_ = blockTime(blockIndex.genesis()->Header) / HourSeconds;
    fresh->TimeMax_ = fresh->FirstHour_ * HourSeconds - 1;
  }

  update(*fresh, blockIndex, chainParams);
  CSnapshotRef result(fresh);
  Current_.reset(fresh);
  Updating_.store(false, std::memory_order_release);
  return result;
}

void CChainStats::update(CSnapshot &snapshot, BlockInMemoryIndex &blockIndex, const BC::Common::ChainParams &chainParams)
{
  if (snapshot.Tip_ && blockIndex.indexByHeight(snapshot.Tip_->Height) != snapshot.Tip_) {
    const BC::Common::BlockIndex *fork = snapshot.Tip_;
    while (fork && blockIndex.indexByHeight(fork->Height) != fork)
      fork = fork->Prev;
    rewind(snapshot, fork);
  }

  const BC::Common::BlockIndex *best = blockIndex.best();
  const BC::Common::BlockIndex *prev = snapshot.Tip_;
  for (uint32_t height = prev ? prev->Height + 1 : 0; height <= best->Height; height++) {
    const BC::Common::BlockIndex *block = blockIndex.indexByHeight(height);
    // The chain is being reorganized under the scan: the rest is for the next update
    if (!block || block->Prev != prev)
      break;
    const uint32_t time = std::max(snapshot.TimeMax_, blockTime(block->Header));
    const uint32_t hour = time / HourSeconds - snapshot.FirstHour_;
    if (hour >= CHourStore::Capacity)
      break;
    const double difficulty = BC::Common::GetDifficulty(block->Header, chainParams);
    while (snapshot.Closed_ < hour)
      closeHour(snapshot, prev, height, difficulty, chainParams);
    snapshot.TimeMax_ = time;
    snapshot.Open_.Blocks++;
    snapshot.Open_.Bytes += block->SerializedBlockSize;
    snapshot.Open_.Difficulty += difficulty;
    if constexpr (AlgoSlots > 0) {
      const unsigned index = CPowAlgos::of(block->Header);
      CAlgoHour &algo = snapshot.Open_.Algos[index];
      algo.Blocks++;
      algo.Work += CPowAlgos::work(block->Header);
      algo.Difficulty += difficulty;
      snapshot.LastOfAlgo_[index] = block;
    }
    snapshot.ChainBytes_ += block->SerializedBlockSize;
    prev = block;
  }

  snapshot.Tip_ = prev;
  if (prev) {
    snapshot.Open_.Work = workBetween(snapshot.BeforeOpen_, prev);
    requireAlgos(snapshot.LastOfAlgo_, snapshot.Open_.Algos, prev, chainParams);
  }
}

void CChainStats::rewind(CSnapshot &snapshot, const BC::Common::BlockIndex *fork)
{
  const uint32_t height = fork ? fork->Height : 0;
  if (!fork || height < snapshot.Open_.FirstHeight) {
    // A past hour, the last one that starts at or below the fork (hour 0 starts at the genesis
    // block, so there is one). The hours before it go to a store of their own: older snapshots
    // still read the old one
    uint32_t hour = 0;
    if (fork) {
      uint32_t low = 0, high = snapshot.Closed_;
      while (low < high) {
        const uint32_t middle = (low + high) / 2;
        if (snapshot.Store_.get()->get(middle).FirstHeight <= height)
          low = middle + 1;
        else
          high = middle;
      }
      hour = low - 1;
    }

    intrusive_ptr<CHourStore> store(new CHourStore);
    for (uint32_t i = 0; i < hour; i++)
      store.get()->set(i, snapshot.Store_.get()->get(i));
    openHour(snapshot, fork ? snapshot.Store_.get()->get(hour).Before : CSum(), fork ? snapshot.Store_.get()->get(hour).FirstHeight : 0);
    snapshot.Store_ = store;
    snapshot.Closed_ = hour;
  } else {
    openHour(snapshot, snapshot.Open_.Before, snapshot.Open_.FirstHeight);
  }
  snapshot.ChainBytes_ = snapshot.Open_.Before.Bytes;

  // Every block before the open hour has an earlier time made monotonic
  snapshot.TimeMax_ = (snapshot.FirstHour_ + snapshot.Closed_) * HourSeconds - 1;
  const BC::Common::BlockIndex *before = fork;
  while (before && before->Height >= snapshot.Open_.FirstHeight)
    before = before->Prev;
  snapshot.BeforeOpen_ = before;
  snapshot.Tip_ = before;

  // The ones past the new tip went with the branch: back from it to the algorithm's block before
  for (unsigned a = 0; a < AlgoSlots; a++) {
    const BC::Common::BlockIndex *&last = snapshot.LastOfAlgo_[a];
    if (!last || (before && last->Height <= before->Height))
      continue;
    last = before;
    while (last && CPowAlgos::of(last->Header) != a)
      last = last->Prev;
  }
}

void CChainStats::closeHour(CSnapshot &snapshot,
                            const BC::Common::BlockIndex *last,
                            uint32_t nextHeight,
                            double nextDifficulty,
                            const BC::Common::ChainParams &chainParams)
{
  snapshot.Open_.Work = workBetween(snapshot.BeforeOpen_, last);
  // On a main network a retarget reads the blocks before a block, not its own time: the block after
  // an hour without blocks needed what the hour did
  if (!snapshot.Open_.Blocks)
    snapshot.Open_.Required = nextDifficulty;
  requireAlgos(snapshot.LastOfAlgo_, snapshot.Open_.Algos, last, chainParams);
  snapshot.Store_.get()->set(snapshot.Closed_, snapshot.Open_);
  snapshot.Closed_++;
  snapshot.BeforeOpen_ = last;
  openHour(snapshot, sumAfter(snapshot.Open_), nextHeight);
}

void CChainStats::openHour(CSnapshot &snapshot, const CSum before, uint32_t firstHeight)
{
  snapshot.Open_ = CHour();
  snapshot.Open_.Before = before;
  snapshot.Open_.FirstHeight = firstHeight;
}

void CChainStats::requireAlgos([[maybe_unused]] const CLastOfAlgo &lastOfAlgo,
                               [[maybe_unused]] std::array<CAlgoHour, AlgoSlots> &algos,
                               [[maybe_unused]] const BC::Common::BlockIndex *last,
                               [[maybe_unused]] const BC::Common::ChainParams &chainParams)
{
  if constexpr (AlgoSlots > 0) {
    for (unsigned a = 0; a < AlgoSlots; a++) {
      CAlgoHour &algo = algos[a];
      algo.Enabled = algo.Blocks || algoEnabled<CPowAlgos>(last, a, chainParams);
      algo.Required = !algo.Blocks && algo.Enabled && last ? requiredDifficulty<CPowAlgos>(last, a, lastOfAlgo[a], chainParams) : 0;
    }
  }
}

CChainStats::CRecent CChainStats::recent(BlockInMemoryIndex &blockIndex, const BC::Common::BlockIndex *tip, uint32_t seconds)
{
  CRecent result;
  if (!tip || tip->Height == 0)
    return result;

  // The first block after the start of the window. Block times go up but for a slack of hours,
  // which a search by height tolerates
  const uint32_t tipTime = blockTime(tip->Header);
  const uint32_t since = tipTime > seconds ? tipTime - seconds : 0;
  uint32_t low = 1, high = tip->Height;
  while (low < high) {
    const uint32_t middle = (low + high) / 2;
    const BC::Common::BlockIndex *block = blockIndex.indexByHeight(middle);
    if (block && blockTime(block->Header) > since)
      high = middle;
    else
      low = middle + 1;
  }

  const BC::Common::BlockIndex *base = blockIndex.indexByHeight(low - 1);
  if (!base)
    return result;
  result.Blocks = tip->Height - base->Height;
  result.Work = workBetween(base, tip);
  const uint32_t baseTime = blockTime(base->Header);
  result.Seconds = tipTime > baseTime ? tipTime - baseTime : 0;
  return result;
}

void CChainStats::build(BlockInMemoryIndex &blockIndex, const BC::Common::ChainParams &chainParams, const BC::DB::IBlockStatsDb *factsDb)
{
  auto started = std::chrono::steady_clock::now();
  FactsDb_ = factsDb;
  CSnapshotRef stats = current(blockIndex, chainParams);
  const CSnapshot &table = *stats.get();
  CLOG_F(INFO, "Chain statistics: {} hours up to block {} in {:.3f} seconds",
         table.hours(),
         table.tip() ? table.tip()->Height : 0,
         std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
}

std::string CChainStats::chainRange(const CSnapshot &table,
                                    uint64_t step,
                                    std::optional<uint64_t> span,
                                    std::optional<uint64_t> from,
                                    std::optional<uint64_t> to,
                                    CRange &range)
{
  if (step != 0 && (step < HourSeconds || step % HourSeconds != 0))
    return "0 or a multiple of " + std::to_string(HourSeconds) + " expected";

  // Blocks count at their time made monotonic: stamped before a block under it, the tip goes past
  // its own time, and a range reaching that time ends after the tip
  const uint64_t tipTime = table.tip() ? blockTime(table.tip()->Header) : 0;
  uint64_t end = to ? *to : tipTime + 1;
  if (table.tip() && end > tipTime)
    end = std::max<uint64_t>(end, static_cast<uint64_t>(table.TimeMax_) + 1);
  uint64_t begin = static_cast<uint64_t>(table.firstHour()) * HourSeconds;
  if (span)
    begin = end > *span ? end - *span : 0;
  else if (from)
    begin = *from;

  if (step == 0) {
    // A block a point where the hours of the range hold few enough of them, all of an hour at its
    // ends: the blocks of the range itself are no more
    const int64_t top = static_cast<int64_t>(table.hours()) - 1;
    const int64_t firstHour = std::clamp<int64_t>(static_cast<int64_t>(begin / HourSeconds) - table.firstHour(), 0, top);
    const int64_t lastHour = std::clamp<int64_t>(static_cast<int64_t>((end ? end - 1 : 0) / HourSeconds) - table.firstHour(), 0, top);
    uint64_t blocks = 0;
    for (int64_t i = firstHour; i <= lastHour && blocks <= MaxBlockPoints; i++)
      blocks += table.hour(i).Blocks;
    if (blocks <= MaxBlockPoints) {
      range.Blocks = true;
      range.From = begin;
      range.To = end;
      return std::string();
    }
    step = HourSeconds;
  }

  range.Step = step;
  range.From = begin / step * step;
  range.Count = end > range.From ? (end - range.From + step - 1) / step : 0;
  if (range.Count > MaxPoints)
    return "more than " + std::to_string(MaxPoints) + " points";
  return std::string();
}

CChainStats::CFacts CChainStats::factsOf(BlockInMemoryIndex &blockIndex, const CSnapshot &table)
{
  CFacts facts;
  if (!table.factsDb())
    return facts;
  facts.Hours = table.factsDb()->factsHours();
  const CFactsHours::CSnapshot *hours = facts.Hours.get();
  const BC::Common::BlockIndex *tip = table.tip();
  if (!hours || !hours->tip() || !tip)
    return facts;

  // The last block of the facts on the chain of the table
  const BC::Common::BlockIndex *common = hours->tip();
  while (common && (common->Height > tip->Height || blockIndex.indexByHeight(common->Height) != common))
    common = common->Prev;
  if (!common)
    return facts;

  // The hour that holds it, the last one to start at or below it. The hours before are whole, and
  // so is that one when it ends with the block and the facts have nothing past it: the blocks of a
  // branch the database still follows count from the hour of the fork on
  uint32_t low = 0, high = table.hours();
  while (low < high) {
    const uint32_t middle = (low + high) / 2;
    if (table.hour(middle).FirstHeight <= common->Height)
      low = middle + 1;
    else
      high = middle;
  }
  const uint32_t hour = low - 1;
  const uint32_t next = hour + 1 < table.hours() ? table.hour(hour + 1).FirstHeight : tip->Height + 1;
  facts.Whole = std::min(hours->tip() == common && next == common->Height + 1 ? hour + 1 : hour, hours->hours());
  return facts;
}

std::string CChainStats::blockRange(const CSnapshot &table, uint64_t from, uint64_t to, CRange &range)
{
  const uint64_t end = std::min<uint64_t>(to, table.tip() ? table.tip()->Height + 1 : 0);
  if (from >= end)
    return "no blocks between the heights";
  if (end - from > MaxBlockPoints)
    return "more than " + std::to_string(MaxBlockPoints) + " blocks";
  range.Blocks = true;
  range.ByHeight = true;
  range.From = from;
  range.To = end;
  return std::string();
}

CChainStats::CBefore CChainStats::hourPoints(const CSnapshot &table, const CFacts &facts, const CRange &range, std::vector<CPoint> &points)
{
  // Hours of the table from the unix hour; the ones out of it have no blocks
  const int64_t hours = table.hours();
  const uint64_t hoursPerPoint = range.Step / HourSeconds;
  const int64_t firstIndex = static_cast<int64_t>(range.From / HourSeconds) - static_cast<int64_t>(table.firstHour());
  CBefore before;
  // Everything up to the start of a point, and then up to its end
  CSum sum = table.before(static_cast<uint32_t>(std::clamp<int64_t>(firstIndex, 0, hours)));
  before.Bytes = sum.Bytes;
  // A point has the facts of its hours when every one of them is whole, and then so are the ones before
  const CFactsHours::CSnapshot *factsHours = facts.Hours.get();
  if (factsHours && firstIndex <= static_cast<int64_t>(facts.Whole))
    before.Facts = factsHours->before(static_cast<uint32_t>(std::max<int64_t>(firstIndex, 0)));
  CFactsSum factsSum = before.Facts;
  if (firstIndex >= hours)
    before.Height = table.tip() ? table.tip()->Height + 1 : 0;
  else if (firstIndex > 0)
    before.Height = table.hour(firstIndex).FirstHeight;

  points.resize(range.Count);
  for (uint64_t p = 0; p < range.Count; p++) {
    CPoint &point = points[p];
    const int64_t begin = firstIndex + static_cast<int64_t>(p * hoursPerPoint);
    const int64_t end = begin + static_cast<int64_t>(hoursPerPoint);
    const int64_t first = std::max<int64_t>(begin, 0);
    const int64_t last = std::min<int64_t>(end, hours);
    if (first >= last)
      continue;

    if (factsHours && last <= static_cast<int64_t>(facts.Whole)) {
      const CFactsSum factsNext = factsHours->before(static_cast<uint32_t>(last));
      point.HasFacts = true;
      point.Facts = factsNext;
      point.Facts.subtract(factsSum);
      factsSum = factsNext;
    }

    const CSum next = table.before(static_cast<uint32_t>(last));
    const CHour &lastHour = table.hour(static_cast<uint32_t>(last - 1));
    const uint32_t nextHeight = last < hours ? table.hour(static_cast<uint32_t>(last)).FirstHeight : lastHour.FirstHeight + lastHour.Blocks;
    point.Blocks = nextHeight - table.hour(static_cast<uint32_t>(first)).FirstHeight;
    point.Bytes = next.Bytes - sum.Bytes;
    point.Work = next.Work.since(sum.Work);
    point.Difficulty = next.Difficulty.since(sum.Difficulty);
    point.Required = lastHour.Required;
    for (unsigned a = 0; a < AlgoSlots; a++) {
      point.Algos[a].Blocks = next.Algos[a].Blocks - sum.Algos[a].Blocks;
      point.Algos[a].Work = next.Algos[a].Work.since(sum.Algos[a].Work);
      point.Algos[a].Difficulty = next.Algos[a].Difficulty.since(sum.Algos[a].Difficulty);
      point.Algos[a].Required = lastHour.Algos[a].Required;
      point.Algos[a].Enabled = lastHour.Algos[a].Enabled;
    }
    sum = next;
  }
  return before;
}

CChainStats::CBefore CChainStats::blockPoints(BlockInMemoryIndex &blockIndex,
                                              const CSnapshot &table,
                                              const CFacts &facts,
                                              const CRange &range,
                                              const BC::Common::ChainParams &chainParams,
                                              std::vector<CPoint> &points,
                                              std::vector<uint32_t> &times)
{
  // From the first block of the hour that holds the start: the blocks before it have earlier times
  // made monotonic, so there a block's time is its own or the start of the hour
  int64_t hour = std::clamp<int64_t>(static_cast<int64_t>(range.From / HourSeconds) - table.firstHour(), 0, table.hours() - 1);
  if (range.ByHeight) {
    // The last hour that starts at or below the height
    uint32_t low = 0, high = table.hours();
    while (low < high) {
      const uint32_t middle = (low + high) / 2;
      if (table.hour(middle).FirstHeight <= range.From)
        low = middle + 1;
      else
        high = middle;
    }
    hour = low ? low - 1 : 0;
  }
  CBefore before;
  before.Bytes = table.hour(hour).Before.Bytes;
  // The facts block by block from the database, from those of the hours before when they are whole;
  // known up to the first block the database has not
  bool factsKnown = facts.Hours.get() && hour <= static_cast<int64_t>(facts.Whole);
  if (factsKnown)
    before.Facts = facts.Hours.get()->before(static_cast<uint32_t>(hour));
  uint32_t timeMax = static_cast<uint32_t>((table.firstHour() + hour) * HourSeconds - 1);
  uint32_t height = table.hour(hour).FirstHeight;
  const BC::Common::BlockIndex *prev = height ? blockIndex.indexByHeight(height - 1) : nullptr;

  // An algorithm that may be mined has a retarget from its last block, which may be years back:
  // the hours say which one holds it
  [[maybe_unused]] CLastOfAlgo lastOfAlgo = {};
  if constexpr (AlgoSlots > 0) {
    for (unsigned a = 0; a < AlgoSlots && prev; a++) {
      if (!algoEnabled<CPowAlgos>(prev, a, chainParams))
        continue;
      for (int64_t i = hour - 1; i >= 0; i--) {
        if (!table.hour(i).Algos[a].Blocks)
          continue;
        for (uint32_t k = table.hour(i).FirstHeight, end = table.hour(i + 1).FirstHeight; k < end; k++) {
          const BC::Common::BlockIndex *block = blockIndex.indexByHeight(k);
          if (block && CPowAlgos::of(block->Header) == a)
            lastOfAlgo[a] = block;
        }
        break;
      }
    }
  }

  const BC::Common::BlockIndex *tip = table.tip();
  before.Height = height;
  for (; tip && height <= tip->Height && points.size() < MaxBlockPoints; height++) {
    const BC::Common::BlockIndex *block = blockIndex.indexByHeight(height);
    // The chain is being reorganized under the walk: the rest is for the next request
    if (!block || block->Prev != prev)
      break;
    const uint32_t time = std::max(timeMax, blockTime(block->Header));
    if ((range.ByHeight ? height : time) >= range.To)
      break;
    CBlockFacts blockFacts;
    if (factsKnown && !table.factsDb()->queryBlockFacts(*block, blockFacts))
      factsKnown = false;
    if ((range.ByHeight ? height : time) < range.From) {
      before.Bytes += block->SerializedBlockSize;
      if (factsKnown)
        before.Facts.add(blockFacts);
      before.Height = height + 1;
    } else {
      if (points.empty())
        before.Time = timeMax;
      CPoint &point = points.emplace_back();
      point.Blocks = 1;
      point.Bytes = block->SerializedBlockSize;
      if (factsKnown) {
        point.Facts.add(blockFacts);
        point.HasFacts = true;
      }
      point.Work = workBetween(prev, block);
      point.Difficulty = BC::Common::GetDifficulty(block->Header, chainParams);
      times.push_back(blockTime(block->Header));
      if constexpr (AlgoSlots > 0) {
        CAlgoHour &own = point.Algos[CPowAlgos::of(block->Header)];
        own.Blocks = 1;
        own.Work = CPowAlgos::work(block->Header);
        own.Difficulty = point.Difficulty;
      }
    }
    if constexpr (AlgoSlots > 0) {
      lastOfAlgo[CPowAlgos::of(block->Header)] = block;
      if ((range.ByHeight ? height : time) >= range.From)
        requireAlgos(lastOfAlgo, points.back().Algos, block, chainParams);
    }
    timeMax = time;
    prev = block;
  }
  return before;
}

void CChainStats::writeChain(xmstream &stream,
                             BlockInMemoryIndex &blockIndex,
                             const CSnapshot &table,
                             const CRange &range,
                             const BC::Common::ChainParams &chainParams)
{
  std::vector<CPoint> points;
  std::vector<uint32_t> times;
  const CFacts facts = factsOf(blockIndex, table);
  const CBefore before = range.Blocks ? blockPoints(blockIndex, table, facts, range, chainParams, points, times)
                                      : hourPoints(table, facts, range, points);

  JSON::Object reply(stream);
  reply.addInt("from", range.From);
  reply.addInt("step", range.Step);
  reply.addInt("count", points.size());
  reply.addInt("now", time(nullptr));
  reply.addInt("tip_height", table.tip() ? table.tip()->Height : 0);
  reply.addInt("tip_time", table.tip() ? blockTime(table.tip()->Header) : 0);
  // Where the points end: the last hour is the one of this time, past the tip's own at times
  reply.addInt("tip_time_monotonic", table.tip() ? table.TimeMax_ : 0);
  reply.addInt("first_height", before.Height);
  reply.addInt("size_before", before.Bytes);
  addNumber(reply, "hashrate_scale", BC::Common::hashrateScale(chainParams));
  reply.addString("hashrate_unit", BC::Common::hashrateUnit());
  // A point a block: the end asked for, a time or a height, the blocks' own times - a range of times
  // counts them made monotonic, from the time of the block before them on
  if (range.Blocks) {
    reply.addBoolean("by_height", range.ByHeight);
    reply.addInt("to", range.To);
    reply.addInt("time_before", before.Time);
    reply.addField("time");
    JSON::Array array(stream);
    for (uint32_t time: times)
      array.addInt(time);
  }
  reply.addField("blocks");
  {
    JSON::Array array(stream);
    for (const CPoint &point: points)
      array.addInt(point.Blocks);
  }
  reply.addField("bytes");
  {
    JSON::Array array(stream);
    for (const CPoint &point: points)
      array.addInt(point.Bytes);
  }
  reply.addField("work");
  {
    JSON::Array array(stream);
    for (const CPoint &point: points)
      addNumber(array, point.Work);
  }
  // The mean over the blocks of the point; a point without blocks has what its end required, and
  // null only where nothing is known: out of the chain, or an algorithm that can't be mined
  reply.addField("difficulty");
  {
    JSON::Array array(stream);
    for (const CPoint &point: points)
      addDifficulty(array, point.Blocks, point.Difficulty, point.Required);
  }

  // The facts of the blocks of a point, and the utxo set at its end: null where the database has
  // not every block of it, or the point is out of the chain
  if (table.factsDb()) {
    auto addCounts = [&](const char *name, uint64_t CFactsSum::*field) {
      reply.addField(name);
      JSON::Array array(stream);
      for (const CPoint &point: points) {
        if (point.HasFacts)
          array.addInt(point.Facts.*field);
        else
          array.addNull();
      }
    };
    auto addMoneys = [&](const char *name, UInt<128> CFactsSum::*field) {
      reply.addField(name);
      JSON::Array array(stream);
      for (const CPoint &point: points) {
        if (point.HasFacts)
          array.addString(formatMoney(point.Facts.*field));
        else
          array.addNull();
      }
    };
    addCounts("tx_count", &CFactsSum::Transactions);
    addCounts("inputs", &CFactsSum::Inputs);
    addCounts("outputs", &CFactsSum::Outputs);
    addMoneys("reward", &CFactsSum::Reward);
    addMoneys("fees", &CFactsSum::Fees);
    addMoneys("burned", &CFactsSum::Burned);

    auto addTotals = [&](const char *name, auto &&write) {
      reply.addField(name);
      JSON::Array array(stream);
      CFactsSum total = before.Facts;
      for (const CPoint &point: points) {
        total.add(point.Facts);
        if (point.HasFacts)
          write(array, total);
        else
          array.addNull();
      }
    };
    addTotals("utxo_count", [](JSON::Array &array, const CFactsSum &total) { array.addInt(total.utxoCount()); });
    addTotals("supply", [](JSON::Array &array, const CFactsSum &total) { array.addString(formatMoney(total.supply())); });
  }

  // A coin mined by several algorithms: the same series for each, its blocks alone. The totals
  // above mix work and difficulties no single algorithm has
  if constexpr (AlgoSlots > 0) {
    reply.addField("algos");
    JSON::Array algos(stream);
    for (unsigned a = 0; a < AlgoSlots; a++) {
      algos.addField();
      JSON::Object algo(stream);
      algo.addString("name", CPowAlgos::name(a));
      algo.addField("blocks");
      {
        JSON::Array array(stream);
        for (const CPoint &point: points)
          array.addInt(point.Algos[a].Blocks);
      }
      // Null where the algorithm could not be mined: there is no hashrate to be 0
      algo.addField("work");
      {
        JSON::Array array(stream);
        for (const CPoint &point: points) {
          if (point.Algos[a].Blocks || point.Algos[a].Enabled)
            addNumber(array, point.Algos[a].Work);
          else
            array.addNull();
        }
      }
      algo.addField("difficulty");
      {
        JSON::Array array(stream);
        for (const CPoint &point: points)
          addDifficulty(array, point.Algos[a].Blocks, point.Algos[a].Difficulty, point.Algos[a].Required);
      }
    }
  }
}

void CChainStats::writeSummary(JSON::Object &object,
                               BlockInMemoryIndex &blockIndex,
                               const CSnapshot *table,
                               const BC::Common::ChainParams &chainParams)
{
  const BC::Common::BlockIndex *best = blockIndex.best();
  const CRecent day = recent(blockIndex, best, 86400);
  addNumber(object, "difficulty", BC::Common::GetDifficulty(best->Header, chainParams));
  // The day before the best block
  if (day.Seconds)
    addNumber(object, "hashrate", day.Work / day.Seconds * BC::Common::hashrateScale(chainParams));
  else
    object.addNull("hashrate");
  object.addString("hashrate_unit", BC::Common::hashrateUnit());
  object.addInt("blocks_24h", day.Blocks);
  if (table)
    object.addInt("chain_size_bytes", table->chainBytes());
  else
    object.addNull("chain_size_bytes");
  // The utxo set and the transactions at the block the database is at, a few behind the best one at
  // times
  CFactsHours::CSnapshotRef facts;
  if (table && table->factsDb())
    facts = table->factsDb()->factsHours();
  if (facts.get() && facts.get()->tip()) {
    const CFactsSum &total = facts.get()->total();
    object.addInt("facts_height", facts.get()->tip()->Height);
    object.addString("circulating_supply", formatMoney(total.supply()));
    object.addInt("utxo_count", total.utxoCount());
    object.addInt("txs_total", total.Transactions);
  } else {
    object.addNull("circulating_supply");
    object.addNull("txs_total");
  }

  // Each algorithm over the same day: its blocks, the hashrate of its own work and the difficulty
  // of its last block. One the day has no block of has hashrate 0 and the difficulty its next block
  // needs at the tip of the table, and neither where it can't be mined
  if constexpr (AlgoSlots > 0) {
    std::array<CAlgoHour, AlgoSlots> algos;
    const BC::Common::BlockIndex *block = best;
    for (uint32_t i = 0; i < day.Blocks && block; i++, block = block->Prev) {
      CAlgoHour &algo = algos[CPowAlgos::of(block->Header)];
      if (!algo.Blocks)
        algo.Difficulty = BC::Common::GetDifficulty(block->Header, chainParams);
      algo.Blocks++;
      algo.Work += CPowAlgos::work(block->Header);
    }

    object.addField("algos");
    JSON::Array array(object.stream());
    for (unsigned a = 0; a < AlgoSlots; a++) {
      array.addField();
      JSON::Object item(object.stream());
      item.addString("name", CPowAlgos::name(a));
      item.addInt("blocks_24h", algos[a].Blocks);
      if (algos[a].Blocks) {
        addNumber(item, "difficulty", algos[a].Difficulty);
        if (day.Seconds)
          addNumber(item, "hashrate", algos[a].Work / day.Seconds * BC::Common::hashrateScale(chainParams));
        else
          item.addNull("hashrate");
      } else {
        const CAlgoHour *tip = table && table->hours() ? &table->hour(table->hours() - 1).Algos[a] : nullptr;
        if (tip && tip->Required > 0)
          addNumber(item, "difficulty", tip->Required);
        else
          item.addNull("difficulty");
        if (day.Seconds && (!tip || tip->Enabled))
          addNumber(item, "hashrate", 0);
        else
          item.addNull("hashrate");
      }
    }
  }
}

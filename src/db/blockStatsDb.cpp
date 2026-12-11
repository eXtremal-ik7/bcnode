// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "blockStatsDb.h"
#include "common/parallelRunner.h"
#include "config4cpp/Configuration.h"

#include <chrono>

namespace BC {
namespace DB {

using CCoinBlockFacts = CBlockFactsOf<BC::Configuration>;

bool BlockStatsDb::readValue(uint32_t height, CValue &value) const
{
  bool found = false;
  this->find(CHeightKey::of(height), [&](const void *data, size_t size) {
    // A record of another width belongs to a database built by another version
    if (size != sizeof(CValue))
      return;
    memcpy(&value, data, sizeof(value));
    found = true;
  });
  return found;
}

bool BlockStatsDb::queryBlockFacts(const BC::Common::BlockIndex &index, CBlockFacts &facts) const
{
  // A genesis block the coin does not connect is in no database
  if (index.Height == 0 && !ChainParams_.ConnectGenesis) {
    facts = CCoinBlockFacts::genesis(ChainParams_);
    return true;
  }
  CValue value;
  if (!readValue(index.Height, value) || value.BlockId != CCoinBlockFacts::id(index.Header))
    return false;
  facts = value.Facts;
  return true;
}

bool BlockStatsDb::initializeImpl(config4cpp::Configuration*)
{
  return true;
}

bool BlockStatsDb::loadHours(BlockInMemoryIndex &blockIndex)
{
  auto started = std::chrono::steady_clock::now();
  const BC::Common::BlockIndex *genesis = blockIndex.genesis();
  const uint32_t firstHour = CFactsHours::blockTime(genesis->Header) / CFactsHours::HourSeconds;
  auto hourOf = [firstHour](uint32_t time) { return time / CFactsHours::HourSeconds - firstHour; };

  std::vector<CBlockFacts> hours;
  const BC::Common::BlockIndex *tip = nullptr;
  uint32_t timeMax = 0;
  // A genesis block the coin does not connect is in no database: the hours start with it
  if (!ChainParams_.ConnectGenesis) {
    hours.push_back(CCoinBlockFacts::genesis(ChainParams_));
    tip = genesis;
    timeMax = CFactsHours::blockTime(genesis->Header);
  }

  // Where the database is: the block of its stamp, none for a fresh one. Nothing has connected
  // since the open, so the disk holds all of it
  dbengine::CKvGuard<CHeightKey> guard = this->Engine_.guard();
  const BC::Common::BlockIndex *top = nullptr;
  auto It = blockIndex.blockIndex().find(guard.view()->Stamp);
  if (It != blockIndex.blockIndex().end())
    top = It->second;
  const uint32_t first = ChainParams_.ConnectGenesis ? 0 : 1;

  if (top && top->Height >= first) {
    for (size_t s = 0; s < engineShardsNum(); s++) {
      for (const auto &layer: this->Engine_.shard(guard, s).Layers) {
        if (layer.get() && layer.get()->used()) {
          LOG_F(ERROR, "%s: records above the disk at the start", name().c_str());
          return false;
        }
      }
    }

    // A piece of heights, in order across the shards, summed by the hour: the hours of the pieces
    // follow one another, and one two pieces share has the sums of both
    struct CPiece {
      uint32_t FirstHour = 0;
      std::vector<CBlockFacts> Hours;
      uint32_t LastTimeMax = 0;
      uint64_t LastId = 0;
      uint32_t Missing = UINT32_MAX;
      bool Foreign = false;
    };
    const uint32_t count = top->Height - first + 1;
    std::vector<CPiece> pieces((count + ScanPieceHeights - 1) / ScanPieceHeights);
    auto scanPiece = [&](size_t index) {
      CPiece &piece = pieces[index];
      const uint32_t from = first + static_cast<uint32_t>(index) * ScanPieceHeights;
      const uint32_t to = std::min(top->Height + 1, from + ScanPieceHeights);
      std::vector<CValue> values(to - from);
      std::vector<uint8_t> present(to - from, 0);
      const CHeightKey fromKey = CHeightKey::of(from);
      for (size_t s = 0; s < engineShardsNum(); s++) {
        const auto &shard = this->Engine_.shard(guard, s);
        rocksdb::ReadOptions options;
        options.snapshot = shard.Disk.get()->Snapshot;
        options.fill_cache = false;
        options.readahead_size = 2u << 20;
        std::unique_ptr<rocksdb::Iterator> it(shard.Disk.get()->Db->NewIterator(options));
        for (it->Seek(rocksdb::Slice(reinterpret_cast<const char*>(fromKey.Bytes), sizeof(fromKey.Bytes))); it->Valid(); it->Next()) {
          // The stamp shares the family
          if (it->key().size() != sizeof(CHeightKey))
            continue;
          CHeightKey key;
          memcpy(key.Bytes, it->key().data(), sizeof(key.Bytes));
          const uint32_t height = key.height();
          if (height >= to)
            break;
          if (it->value().size() != sizeof(CValue)) {
            piece.Foreign = true;
            return;
          }
          memcpy(static_cast<void*>(&values[height - from]), it->value().data(), sizeof(CValue));
          present[height - from] = 1;
        }
        if (!it->status().ok()) {
          piece.Foreign = true;
          return;
        }
      }

      for (uint32_t i = 0; i < to - from; i++) {
        if (!present[i]) {
          piece.Missing = from + i;
          return;
        }
        const uint32_t hour = hourOf(values[i].TimeMax);
        if (piece.Hours.empty())
          piece.FirstHour = hour;
        if (hour < piece.FirstHour || values[i].TimeMax < piece.LastTimeMax) {
          piece.Foreign = true;
          return;
        }
        if (hour - piece.FirstHour >= piece.Hours.size())
          piece.Hours.resize(hour - piece.FirstHour + 1);
        piece.Hours[hour - piece.FirstHour].add(values[i].Facts);
        piece.LastTimeMax = values[i].TimeMax;
        piece.LastId = values[i].BlockId;
      }
    };

    if (SegmentRunner_) {
      SegmentRunner_->run(pieces.size(), [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; i++)
          scanPiece(i);
      }, false, 1);
    } else {
      for (size_t i = 0; i < pieces.size(); i++)
        scanPiece(i);
    }

    for (const CPiece &piece: pieces) {
      if (piece.Foreign) {
        LOG_F(ERROR, "%s: records of another build; remove the database to rebuild it", name().c_str());
        return false;
      }
      if (piece.Missing != UINT32_MAX) {
        LOG_F(ERROR, "%s: block %u is missing; remove the database to rebuild it", name().c_str(), piece.Missing);
        return false;
      }
      if (hours.size() < piece.FirstHour + piece.Hours.size())
        hours.resize(piece.FirstHour + piece.Hours.size());
      for (size_t k = 0; k < piece.Hours.size(); k++)
        hours[piece.FirstHour + k].add(piece.Hours[k]);
    }
    if (pieces.back().LastId != CCoinBlockFacts::id(top->Header)) {
      LOG_F(ERROR, "%s: the last record is not of block %u the database is at", name().c_str(), top->Height);
      return false;
    }
    tip = top;
    timeMax = pieces.back().LastTimeMax;
  }

  const size_t hoursNum = hours.size();
  if (!Hours_.load(firstHour, std::move(hours), tip, timeMax)) {
    LOG_F(ERROR, "%s: more hours than the table holds", name().c_str());
    return false;
  }
  TimeMax_ = timeMax;
  Hours_.publish();
  LOG_F(INFO, "%s: %zu hours up to block %d in %.3f seconds",
        name().c_str(),
        hoursNum,
        tip ? static_cast<int>(tip->Height) : -1,
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
  return true;
}

void BlockStatsDb::countBlock(const CBlockRef &ref, CValue &value)
{
  value.Facts = CCoinBlockFacts::of(*ref.Block, *ref.ValidationData, *ref.LinkedOutputs);
  value.BlockId = CCoinBlockFacts::id(ref.Index->Header);
}

void BlockStatsDb::countHours(CBlockBatch batch)
{
  if (HoursStopped_)
    return;
  for (size_t i = 0; i < batch.size(); i++) {
    if (batch[i].Index->Prev != Hours_.tip() || !Hours_.add(batch[i].Index, Values_[i].TimeMax, Values_[i].Facts)) {
      LOG_F(ERROR, "%s: the hours stop before block %u", name().c_str(), batch[i].Index->Height);
      HoursStopped_ = true;
      break;
    }
  }
  Hours_.publish();
}

void BlockStatsDb::connect(CBlockBatch batch, BlockInMemoryIndex&, BlockDatabase&)
{
  // The times made monotonic go block after block, the walk that counts the facts in parallel
  Values_.resize(batch.size());
  for (size_t i = 0; i < batch.size(); i++) {
    memset(static_cast<void*>(&Values_[i]), 0, sizeof(CValue));
    TimeMax_ = std::max(TimeMax_, CFactsHours::blockTime(batch[i].Index->Header));
    Values_[i].TimeMax = TimeMax_;
  }

  auto walk = [this, batch](size_t i, auto &sink) {
    countBlock(batch[i], Values_[i]);
    sink.putNew(CHeightKey::of(batch[i].Index->Height), &Values_[i], sizeof(CValue));
  };

  if (segmentBatch(batch) && SegmentRunner_) {
    auto layers = SegmentWrites_.build(*SegmentRunner_, batch.size(), engineShardsNum(), engineShardByPrefix(),
                                       [batch](size_t i) { return walkWeight(batch[i]); }, walk);
    commitSegment(*layers, batch.back().Index->Header.GetHash());
  } else {
    dbengine::CKvWriter<CHeightKey> writer = liveWriter();
    for (size_t i = 0; i < batch.size(); i++)
      walk(i, writer);
    commit(writer, batch.back().Index->Header.GetHash());
  }
  countHours(batch);
}

void BlockStatsDb::disconnect(const BC::Common::BlockIndex *index,
                              const BC::Proto::CBlock&,
                              const BC::Proto::CBlockLinkedOutputs&,
                              const BC::Proto::CBlockValidationData&,
                              BlockInMemoryIndex&,
                              BlockDatabase&)
{
  // The facts to take off the hours, and the time made monotonic the chain goes back to
  CValue value;
  const bool known = readValue(index->Height, value) && value.BlockId == CCoinBlockFacts::id(index->Header);
  uint32_t prevTimeMax = 0;
  bool prevKnown = true;
  if (const BC::Common::BlockIndex *prev = index->Prev) {
    CValue prevValue = {};
    if (prev->Height == 0 && !ChainParams_.ConnectGenesis) {
      prevTimeMax = CFactsHours::blockTime(prev->Header);
    } else {
      prevKnown = readValue(prev->Height, prevValue);
      prevTimeMax = prevValue.TimeMax;
    }
  }

  dbengine::CKvWriter<CHeightKey> writer = liveWriter();
  writer.erase(CHeightKey::of(index->Height));
  commit(writer, index->Header.HashPrevBlock);
  TimeMax_ = prevTimeMax;

  if (HoursStopped_)
    return;
  if (!known || !prevKnown || Hours_.tip() != index) {
    LOG_F(ERROR, "%s: the hours stop at block %u", name().c_str(), index->Height);
    HoursStopped_ = true;
    return;
  }
  Hours_.remove(value.Facts, prevTimeMax);
  Hours_.publish();
}

}
}

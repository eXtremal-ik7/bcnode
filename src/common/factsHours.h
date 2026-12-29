// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "BC/bc.h"
#include "common/blockFacts.h"
#include "common/hourChunks.h"
#include "common/intrusive_ptr.h"

#include <atomic>
#include <vector>

// The facts of a chain hour by hour, kept by the block statistics database as it connects and
// disconnects blocks. Hour 0 is the one of the genesis block, and a block counts in the hour of its
// time made monotonic, as in CChainStats: an hour of either table holds the same blocks.
//
// The thread that connects is the only writer; it publishes snapshots, wait-free for readers. A
// block goes to the last hour or a later one. A disconnect takes it off its hour, and when that hour
// is in the store already, the hours from it are copied out first: older snapshots still read them
class CFactsHours {
public:
  static constexpr uint32_t HourSeconds = 3600;
  // For each hour, everything from the genesis block to its end: the facts of any run of hours are
  // one subtraction
  using CStore = CHourChunks<CFactsSum>;

  // Aligned for the reference count atomic_intrusive_ptr keeps in the low bits of the pointer
  class alignas(512) CSnapshot {
  public:
    // From the hour of the genesis block to the one of the tip
    uint32_t hours() const { return Closed_ + static_cast<uint32_t>(Open_.size()); }
    CBlockFacts hour(uint32_t index) const;
    // Every hour before this one summed
    CFactsSum before(uint32_t hour) const;
    // The last block counted, null before any
    const BC::Common::BlockIndex *tip() const { return Tip_; }
    // Every hour summed
    const CFactsSum &total() const { return Total_; }

    uintptr_t ref_fetch_add(uintptr_t count) const { return Refs_.fetch_add(count); }
    uintptr_t ref_fetch_sub(uintptr_t count) const { return Refs_.fetch_sub(count); }

  private:
    mutable std::atomic<uintptr_t> Refs_ = 0;
    intrusive_ptr<CStore> Store_;
    // Hours [0, Closed_) are in the store, the rest here: the one of the tip, and the ones before
    // it a disconnect reopened
    uint32_t Closed_ = 0;
    std::vector<CBlockFacts> Open_;
    const BC::Common::BlockIndex *Tip_ = nullptr;
    // The block time made monotonic, at the tip
    uint32_t TimeMax_ = 0;
    CFactsSum Total_;

    friend class CFactsHours;
  };

  using CSnapshotRef = intrusive_ptr<CSnapshot>;

  // The time of a block: Time in a bitcoin-like header, Timestamp in Hathor's
  template<typename Header> static uint32_t blockTime(const Header &header) {
    if constexpr (requires { header.Time; })
      return header.Time;
    else
      return header.Timestamp;
  }

  CFactsHours();

  // Any thread: null until the writer publishes the first time
  CSnapshotRef current() const { return CSnapshotRef(Current_); }

  // The writer. Hours summed already, from the one of the genesis block (unix hour firstHour) up to
  // the one of the tip; empty, and the table starts with no block
  bool load(uint32_t firstHour, std::vector<CBlockFacts> &&hours, const BC::Common::BlockIndex *tip, uint32_t timeMax);
  // The block after the tip, at its time made monotonic; false past the capacity of the hours
  bool add(const BC::Common::BlockIndex *block, uint32_t timeMax, const CBlockFacts &facts);
  // The tip off the table: its facts, and the time made monotonic at the block before it
  void remove(const CBlockFacts &facts, uint32_t prevTimeMax);
  // What the readers see from now on
  void publish();

  const BC::Common::BlockIndex *tip() const { return Work_.Tip_; }
  uint32_t timeMax() const { return Work_.TimeMax_; }

private:
  uint32_t hourOf(uint32_t time) const { return time / HourSeconds - FirstHour_; }
  // Hours from this one on go to the open ones, copied: a snapshot may read them in the store
  void reopen(uint32_t hour);

  mutable atomic_intrusive_ptr<CSnapshot> Current_;
  // The table as the writer has it, published by copy
  CSnapshot Work_;
  uint32_t FirstHour_ = 0;
};

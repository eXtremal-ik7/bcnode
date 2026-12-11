// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "common/factsHours.h"

CFactsHours::CFactsHours()
{
  Work_.Store_ = intrusive_ptr<CStore>(new CStore);
}

bool CFactsHours::load(uint32_t firstHour, std::vector<CBlockFacts> &&hours, const BC::Common::BlockIndex *tip, uint32_t timeMax)
{
  if (hours.size() > CStore::Capacity)
    return false;
  FirstHour_ = firstHour;
  intrusive_ptr<CStore> store(new CStore);
  CFactsSum total;
  const uint32_t closed = hours.empty() ? 0 : static_cast<uint32_t>(hours.size() - 1);
  for (uint32_t i = 0; i < closed; i++)
    store.get()->set(i, hours[i]);
  for (const CBlockFacts &hour: hours)
    total.add(hour);

  Work_.Store_ = store;
  Work_.Closed_ = closed;
  Work_.Open_.assign(hours.begin() + closed, hours.end());
  Work_.Tip_ = tip;
  Work_.TimeMax_ = timeMax;
  Work_.Total_ = total;
  return true;
}

bool CFactsHours::add(const BC::Common::BlockIndex *block, uint32_t timeMax, const CBlockFacts &facts)
{
  const uint32_t hour = hourOf(timeMax);
  if (hour >= CStore::Capacity)
    return false;
  // A later hour: the open ones go to the store, the ones without blocks between them too
  if (hour >= Work_.hours()) {
    CStore &store = *Work_.Store_.get();
    for (const CBlockFacts &open: Work_.Open_)
      store.set(Work_.Closed_++, open);
    while (Work_.Closed_ < hour)
      store.set(Work_.Closed_++, CBlockFacts());
    Work_.Open_.assign(1, CBlockFacts());
  }
  Work_.Open_[hour - Work_.Closed_].add(facts);
  Work_.Total_.add(facts);
  Work_.Tip_ = block;
  Work_.TimeMax_ = timeMax;
  return true;
}

void CFactsHours::remove(const CBlockFacts &facts, uint32_t prevTimeMax)
{
  // The hours after the one of the block before had the tip alone
  const uint32_t hour = hourOf(Work_.TimeMax_);
  const uint32_t last = Work_.Tip_->Prev ? hourOf(prevTimeMax) : 0;
  reopen(last);
  Work_.Open_[hour - Work_.Closed_].subtract(facts);
  Work_.Open_.resize(Work_.Tip_->Prev ? last + 1 - Work_.Closed_ : 0);
  Work_.Total_.subtract(facts);
  Work_.Tip_ = Work_.Tip_->Prev;
  Work_.TimeMax_ = Work_.Tip_ ? prevTimeMax : 0;
}

void CFactsHours::reopen(uint32_t hour)
{
  if (hour >= Work_.Closed_)
    return;
  const CStore &old = *Work_.Store_.get();
  intrusive_ptr<CStore> store(new CStore);
  for (uint32_t i = 0; i < hour; i++)
    store.get()->set(i, old.get(i));
  std::vector<CBlockFacts> open;
  open.reserve(Work_.Closed_ - hour + Work_.Open_.size());
  for (uint32_t i = hour; i < Work_.Closed_; i++)
    open.push_back(old.get(i));
  open.insert(open.end(), Work_.Open_.begin(), Work_.Open_.end());
  Work_.Store_ = store;
  Work_.Closed_ = hour;
  Work_.Open_ = std::move(open);
}

void CFactsHours::publish()
{
  CSnapshot *snapshot = new CSnapshot;
  snapshot->Store_ = Work_.Store_;
  snapshot->Closed_ = Work_.Closed_;
  snapshot->Open_ = Work_.Open_;
  snapshot->Tip_ = Work_.Tip_;
  snapshot->TimeMax_ = Work_.TimeMax_;
  snapshot->Total_ = Work_.Total_;
  Current_.reset(snapshot);
}

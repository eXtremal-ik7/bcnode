// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "common/mempool.h"
#include "BC/script.h"
#include "BTC/policy.h"
#include "BTC/scriptVerify.h"
#include "common/blockDataBase.h"
#include "common/file.h"
#include "common/parallelRunner.h"
#include "common/smallStream.h"
#include "db/storage.h"
#include "config4cpp/Configuration.h"
#include "loguru.hpp"
#include <algorithm>
#include <ctime>
#include <random>

namespace BC {
namespace Mempool {

using TxId = BC::Proto::TxHashTy;

namespace {

// Core's numbers (validation.h, net_processing.cpp)
constexpr size_t AncestorLimit = 25;
constexpr size_t DescendantLimit = 25;
constexpr uint64_t AncestorSizeLimit = 101000;
constexpr uint64_t DescendantSizeLimit = 101000;
constexpr int64_t Expiry = 336 * 3600;
// Core 31 bounds the cluster a transaction joins (Bitcoin); the other coins' nodes, its ancestors
// and descendants
struct CClusterLimits {
  size_t Count = 0;
  uint64_t Size = 0;
};

template<typename C> constexpr CClusterLimits clusterLimits()
{
  if constexpr (requires { C::MempoolClusterLimit; })
    return {C::MempoolClusterLimit, C::MempoolClusterSizeLimit};
  else
    return {};
}

constexpr CClusterLimits ClusterLimits = clusterLimits<BC::Configuration>();

// BIP431 (TRUC) holds where the policy takes version 3 transactions
constexpr int32_t TrucVersion = 3;
constexpr uint32_t TrucMaxVSize = 10000;
constexpr uint32_t TrucChildMaxVSize = 1000;

template<typename C> constexpr bool trucPolicy()
{
  if constexpr (requires { C::MaxStandardTxVersion; })
    return C::MaxStandardTxVersion >= TrucVersion;
  else
    return false;
}

constexpr bool TrucPolicy = trucPolicy<BC::Configuration>();

// A longer way from the base to the utxo revision is not walked block by block
constexpr size_t MaxSyncBlocks = 100;
// What the client hears of after a jump or a reset: as deep as its filter of the confirmed
constexpr size_t RecentBlocks = 10;
constexpr size_t MinGenerationCapacity = 1024;
// The API's transactions waiting for the writer, by the memory they hold
constexpr size_t MaxSubmitQueuedBytes = 16 << 20;
// Transactions waiting for the base to catch up
constexpr size_t MaxWaiting = 5000;
constexpr uint64_t MaxWaitingBytes = 32 << 20;

// mempool.dat: magic, version, the base's hash and height, the count; then a transaction after its
// parents: the time it was received, its length, its bytes as the network carries them
constexpr uint32_t FileMagic = 0x4C504D42;
constexpr uint32_t FileVersion = 1;
constexpr size_t SaveChunkBytes = 16 << 20;

// A transaction of mempool.dat on its way in
struct CLoaded {
  int64_t Time = 0;
  const uint8_t *Data = nullptr;
  uint32_t Size = 0;
  BC::Proto::CTransaction *Tx = nullptr;
  TxId Id;
  CPrecheck Precheck;
};

template<typename T> constexpr bool HasHogEx = requires(const T &tx) { tx.HogEx; };
template<typename T> constexpr bool HasMweb = requires(const T &tx) { tx.MwebTx; };
template<typename T> constexpr bool HasShielded = requires(const T &tx) { tx.JoinSplits; };

// MWEB's HogEx closes the extension block: a block's own transaction, as the coinbase
template<typename T> bool isHogEx(const T &tx)
{
  if constexpr (HasHogEx<T>)
    return tx.HogEx;
  else
    return false;
}

// Parts the mempool cannot hold: what they spend is not in utxo, what they conflict with is not
// tracked, and a shielded value balance is not in the fee
template<typename T> bool hasMweb(const T &tx)
{
  if constexpr (HasMweb<T>)
    return tx.hasMweb();
  else
    return false;
}

template<typename T> bool hasShielded(const T &tx)
{
  if constexpr (HasShielded<T>)
    return !tx.JoinSplits.empty() || !tx.ShieldedSpends.empty() || !tx.ShieldedOutputs.empty();
  else
    return false;
}

using CTxSet = ankerl::unordered_dense::set<TxId, CTxIdHash>;

// The writer and every view on a generation hold a reference
void release(CGeneration *generation)
{
  if (--generation->Refs == 0)
    delete generation;
}

// Core's GetMedianTimePast: the median of the last 11 block times
int64_t medianTimePast(const BC::Common::BlockIndex *index)
{
  std::vector<int64_t> times;
  for (; index && times.size() < 11; index = index->Prev)
    times.push_back(index->Header.Time);
  std::sort(times.begin(), times.end());
  return times.empty() ? 0 : times[times.size() / 2];
}

// The records of the outputs a transaction spends, one to an input: what the script checks take
using CSpentRecords = std::vector<xvector<uint8_t>>;

// An output of a transaction in the mempool as the rules see it: it counts as the next block.
// record - its utxo record, for the scripts
void parentPrevout(const BC::Proto::CTransaction &parent, uint32_t index, uint32_t spendHeight, BTC::CPrevout &prevout, xvector<uint8_t> *record)
{
  const BC::Proto::CTxOut &out = parent.TxOut[index];
  prevout = {out.Value, BC::Script::classify(out.PkScript.data(), out.PkScript.size()), spendHeight, false, false,
             BC::Script::sigOpCount(out.PkScript.data(), out.PkScript.data() + out.PkScript.size(), true)};
  if (record) {
    SmallStream<128> stream;
    BC::Script::parseTransactionOutput(parent, index, stream);
    record->resize(stream.sizeOf());
    memcpy(record->data(), stream.data(), stream.sizeOf());
  }
}

// The same of a utxo record and its coin word; restored: put back by a disconnect
void utxoPrevout(const xvector<uint8_t> &record, uint32_t meta, BTC::CPrevout &prevout, bool &restored)
{
  const BC::Script::CUnspentOutputInfo *info = reinterpret_cast<const BC::Script::CUnspentOutputInfo*>(record.data());
  const uint8_t flags = BC::DB::utxoMetaFlags(meta);
  prevout = {info->Value, info->Type, BC::DB::utxoMetaHeight(meta), (flags & BC::DB::EUtxoCoinbase) != 0, (flags & BC::DB::EUtxoPegout) != 0,
             BC::Script::sigOpCount(*info)};
  restored = (flags & BC::DB::EUtxoRestored) != 0;
}

// The scripts under the coin's mempool flags, the outcome into the precheck
void checkScripts(const BC::Proto::CTransaction &tx, const CSpentRecords &records, CPrecheck &precheck)
{
  std::vector<const BC::Script::CUnspentOutputInfo*> spent(records.size());
  for (size_t i = 0; i < records.size(); i++)
    spent[i] = reinterpret_cast<const BC::Script::CUnspentOutputInfo*>(records[i].data());

  BTC::CScriptCount count;
  precheck.Refusal = BC::Common::checkPolicyScripts(tx, spent, precheck.Reason, count);
  if (precheck.Refusal == BTC::EScriptRefusal::None) {
    precheck.Scripts = CPrecheck::EPassed;
    precheck.Unchecked = count.Unchecked != 0;
  } else {
    precheck.Scripts = CPrecheck::ERefused;
    precheck.Refused = true;
  }
}

}

struct CMempool::CMessage {
  CMessage *Next = nullptr;
  EMessage Type;
  // One unpack2 allocation, owned until the writer takes it
  BC::Proto::CTransaction *Tx = nullptr;
  size_t Bytes = 0;
  CPrecheck Precheck;
  CReply Reply;

  ~CMessage() { operator delete(Tx); }
};

// What acceptance found, nothing changed yet: apply() carries it out
struct CMempool::CDecision {
  enum EOutcome {
    EAccept,
    EReject,
    EMissingInputs,
    EWait
  };

  EOutcome Outcome = EReject;
  std::string Reason;
  // Reject: by the scripts, and how
  BTC::EScriptRefusal Refusal = BTC::EScriptRefusal::None;
  // Accept: what the entry is made of
  int64_t Fee = 0;
  BTC::CTxCost Cost;
  // Accept: every input went through a script check; not so for a coin without them
  bool Verified = false;
  // Wait: the utxo change sequence the base has to reach
  uint64_t Seq = 0;
  std::vector<TxId> MissingParents;
};

// Any thread

CMempool::CMempool()
{
  std::random_device random;
  CTxIdHash::Salt = (static_cast<uint64_t>(random()) << 32) | random();
}

CMempool::~CMempool()
{
  stop();
}

bool CMempool::start(BlockInMemoryIndex &blockIndex,
                     BC::Common::ChainParams &chainParams,
                     BC::DB::Storage &storage,
                     config4cpp::Configuration *cfg,
                     CMempoolClient *client)
{
  Loop_ = createAsyncBase(amOSDefault, 1);
  if (!Loop_) {
    LOG_F(ERROR, "Can't create asyncio base for mempool");
    return false;
  }

  BlockIndex_ = &blockIndex;
  ChainParams_ = &chainParams;
  Storage_ = &storage;
  Utxo_ = &storage.utxodb();
  Client_ = client;
  MaxBytes_ = static_cast<uint64_t>(cfg->lookupInt("mempool", "maxSizeMb", 300)) << 20;
  if (!storage.dataDir().empty())
    FilePath_ = storage.dataDir() / "mempool.dat";
  Generation_ = new CGeneration(MinGenerationCapacity);
  load();

  WakeEvent_ = newUserEvent(Loop_, 0, wakeCb, this);
  eventIncrementReference(WakeEvent_, 1);
  TimerEvent_ = newUserEvent(Loop_, 0, timerCb, WakeEvent_);
  eventSetDestructorCb(TimerEvent_, timerGone, WakeEvent_);
  storage.setUtxoEvent(WakeEvent_);
  Thread_ = std::thread([](asyncBase *base) {
    loguru::set_thread_name("mempool");
    asyncLoop(base);
  }, Loop_);
  return true;
}

void CMempool::stop()
{
  if (!Loop_)
    return;

  Storage_->setUtxoEvent(nullptr);
  postQuitOperation(Loop_);
  Thread_.join();
  // After the writer: it arms the timer up to its last pass
  deleteUserEvent(TimerEvent_);
  deleteUserEvent(WakeEvent_);
  TimerEvent_ = nullptr;
  WakeEvent_ = nullptr;
  Loop_ = nullptr;

  // Sent after the writer stopped: nobody took them
  for (CMessage *message = Inbox_.take(); message; ) {
    CMessage *next = message->Next;
    delete message;
    message = next;
  }

  // The writer's structures are this thread's now. With a base the mempool is what the file
  // brought or what came since; without one nothing was loaded and the file stays
  if (BaseIndex_)
    save();

  // The readers are gone by now: the last view comes back to be freed, then the generations go
  Current_.reset();
  recycle();
  release(Generation_);
  Generation_ = nullptr;
  Entries_.clear();
  Spent_.clear();
  for (auto &waiting: Waiting_)
    operator delete(waiting.Tx);
  Waiting_.clear();
  WaitingSeq_.clear();
  WaitingBytes_ = 0;
}

void CMempool::activate()
{
  if (!Loop_ || ActivationSent_.exchange(true))
    return;
  CMessage *message = new CMessage;
  message->Type = EMessage::Activate;
  send(message);
}

bool CMempool::submit(BC::Proto::CTransaction *tx, size_t size, CPrecheck precheck, CReply reply)
{
  const size_t bytes = sizeof(CMessage) + size;
  if (SubmitBytes_.fetch_add(bytes, std::memory_order_relaxed) + bytes > MaxSubmitQueuedBytes) {
    SubmitBytes_.fetch_sub(bytes, std::memory_order_relaxed);
    operator delete(tx);
    return false;
  }

  CMessage *message = new CMessage;
  message->Type = EMessage::Submit;
  message->Tx = tx;
  message->Bytes = bytes;
  message->Precheck = std::move(precheck);
  message->Reply = std::move(reply);
  send(message);
  return true;
}

// Reads utxo and the block index, open to any thread, and touches nothing of the writer's
template<typename CParent>
CPrecheck CMempool::precheckAt(const BC::Proto::CTransaction &tx, const BC::Common::BlockIndex *base, CParent &&parent) const
{
  CPrecheck result;
  // What the writer refuses whole: it says why
  if (BTC::isCoinbase(tx) || isHogEx(tx) || hasMweb(tx) || hasShielded(tx))
    return result;

  std::string error;
  if (!BC::Common::checkTransactionStandalone(tx, *ChainParams_, error)) {
    result.Refused = true;
    result.Reason = error;
    return result;
  }
  BTC::measureTx(tx, result.Cost);
  if (!BC::Common::checkPolicyStandalone(tx, result.Cost, error)) {
    result.Refused = true;
    result.Reason = error;
    return result;
  }
  result.Standalone = true;

  // The spent outputs: a parent not in the chain yet, otherwise utxo as it is. Whether they
  // are there to spend at the base is the writer's to say; what they hold is the outpoint's
  if (!base)
    return result;
  const uint32_t spendHeight = base->Height + 1;
  const size_t inputs = tx.TxIn.size();
  std::vector<BTC::CPrevout> prevouts(inputs);
  CSpentRecords records(inputs);
  for (size_t i = 0; i < inputs; i++) {
    const auto &in = tx.TxIn[i];
    if (const BC::Proto::CTransaction *parentTx = parent(in.PreviousOutputHash)) {
      if (in.PreviousOutputIndex >= parentTx->TxOut.size())
        return result;
      parentPrevout(*parentTx, in.PreviousOutputIndex, spendHeight, prevouts[i], &records[i]);
    } else {
      uint32_t meta = 0;
      bool restored;
      if (!Utxo_->query(in.PreviousOutputHash, in.PreviousOutputIndex, records[i], meta))
        return result;
      utxoPrevout(records[i], meta, prevouts[i], restored);
    }
  }

  // The cheap checks ahead of the scripts, as Core orders them against CPU exhaustion. A refusal
  // here may be the base's (maturity, locks), so it is the writer's to give: the scripts are only
  // not run on this thread
  BTC::CTxContext context;
  context.Height = spendHeight;
  context.BlockTime = time(nullptr);
  context.MedianTimePast = medianTimePast(base);
  context.MedianTimePastAt = [this, base](uint32_t height) {
    const BC::Common::BlockIndex *index = BlockIndex_->indexByHeight(height);
    if (!index) {
      index = base;
      while (index && index->Height > height)
        index = index->Prev;
    }
    return medianTimePast(index);
  };
  int64_t fee = 0;
  BTC::CTxCost cost = result.Cost;
  if (!BC::Common::checkTransactionContextual(tx, prevouts.data(), context, *ChainParams_, fee, error))
    return result;
  BTC::measureInputs(tx, prevouts.data(), cost);
  if (!BC::Common::checkPolicyContextual(tx, prevouts.data(), context, cost, fee, error))
    return result;

  checkScripts(tx, records, result);
  Stats_.ScriptsPrechecked.fetch_add(1, std::memory_order_relaxed);
  if (result.Refused)
    Stats_.ScriptsRefused.fetch_add(1, std::memory_order_relaxed);
  return result;
}

// The receiving thread's part: the parents are those of the published view
CPrecheck CMempool::precheck(const BC::Proto::CTransaction &tx) const
{
  CViewRef current = view();
  // Not active: the writer says so
  if (!current.get())
    return CPrecheck();
  return precheckAt(tx, BlockIndex_->indexByHash(current.get()->BaseHash), [&current](const TxId &txid) -> const BC::Proto::CTransaction* {
    const CRecord *parent = current.get()->find(txid);
    return parent ? parent->Body->Tx : nullptr;
  });
}

void CMempool::send(CMessage *message)
{
  Inbox_.push(message);
  userEventActivate(WakeEvent_);
}

// The writer thread

// One pass: the chain, the messages, the client. Messages and utxo changes that came while the
// writer was busy coalesce into one pass
void CMempool::onWake()
{
  Stats_.Wakeups.fetch_add(1, std::memory_order_relaxed);
  recycle();
  // The probes of acceptance are compared against the base: it goes first
  if (Active_)
    sync();

  for (CMessage *message = Inbox_.take(); message; ) {
    Stats_.Messages.fetch_add(1, std::memory_order_relaxed);
    switch (message->Type) {
      case EMessage::Activate :
        onActivate();
        break;
      case EMessage::Submit : {
        SubmitBytes_.fetch_sub(message->Bytes, std::memory_order_relaxed);
        BC::Proto::CTransaction *tx = message->Tx;
        message->Tx = nullptr;
        accept(tx, tx->getTxId(), message->Precheck, std::move(message->Reply));
        break;
      }
    }
    CMessage *next = message->Next;
    delete message;
    message = next;
  }

  if (Client_)
    Client_->onWake();
  armTimer();
  if (Active_ && Dirty_)
    publish();
}

void CMempool::onActivate()
{
  sync();
  // No base: the next activate() tries again
  if (!BaseIndex_) {
    ActivationSent_.store(false);
    return;
  }
  Active_ = true;
  publish();
  LOG_F(INFO, "mempool: active at %s (%u)", BaseIndex_->Header.GetHash().getHexLE().c_str(), BaseIndex_->Height);
}

// Acceptance

void CMempool::accept(BC::Proto::CTransaction *tx, const TxId &txid, const CPrecheck &precheck, CReply reply)
{
  CDecision decision;
  if (!Active_)
    decision.Reason = "mempool-inactive";
  else
    decision = decide(*tx, txid, precheck);
  apply(tx, txid, decision, precheck, std::move(reply));
}

bool CMempool::contains(const TxId &txid) const
{
  return Entries_.contains(txid) || waiting(txid);
}

// Carries a decision out: the entry, the waiting list, the counters, the verdict, the client. The
// transaction is ours from here
void CMempool::apply(BC::Proto::CTransaction *tx, const TxId &txid, CDecision &decision, const CPrecheck &precheck, CReply &&reply, int64_t receivedTime)
{
  CVerdict verdict;
  verdict.TxId = txid;
  switch (decision.Outcome) {
    case CDecision::EAccept :
      insert(tx, txid, decision.Fee, decision.Cost, decision.Verified, receivedTime);
      Stats_.Accepted.fetch_add(1, std::memory_order_relaxed);
      verdict.Result = CVerdict::EAccepted;
      reply(verdict);
      if (Client_)
        Client_->transactionAdded(txid);
      break;

    case CDecision::EReject :
      Stats_.Rejected.fetch_add(1, std::memory_order_relaxed);
      verdict.Result = CVerdict::ERejected;
      verdict.Reason = decision.Reason;
      verdict.Refusal = decision.Refusal;
      reply(verdict);
      operator delete(tx);
      break;

    case CDecision::EMissingInputs :
      Stats_.MissingInputs.fetch_add(1, std::memory_order_relaxed);
      verdict.Result = CVerdict::EMissingInputs;
      verdict.Reason = "bad-txns-inputs-missingorspent";
      verdict.MissingParents = std::move(decision.MissingParents);
      verdict.Tx = tx;
      reply(verdict);
      operator delete(verdict.Tx);
      break;

    case CDecision::EWait :
      Stats_.Waiting.fetch_add(1, std::memory_order_relaxed);
      // The precheck stays with it: scripts that passed are not run again
      Waiting_.push_back({tx, txid, std::move(reply), decision.Seq, decision.Cost.Size, precheck});
      WaitingSeq_[txid] = decision.Seq;
      WaitingBytes_ += decision.Cost.Size;
      break;
  }
}

// Every acceptance check: the module's own - duplicates, a block's own transactions, parts it cannot
// hold, the inputs and the age rule - and around them the coin's consensus and policy
CMempool::CDecision CMempool::decide(const BC::Proto::CTransaction &tx, const TxId &txid, const CPrecheck &precheck) const
{
  CDecision decision;
  auto reject = [&decision](std::string reason) {
    decision.Outcome = CDecision::EReject;
    decision.Reason = std::move(reason);
    return decision;
  };
  // The waiting list is bounded: full, it refuses, and the base moving on clears the refusal
  auto wait = [this, &decision, &reject](uint64_t seq) {
    if (Waiting_.size() >= MaxWaiting || WaitingBytes_ + decision.Cost.Size > MaxWaitingBytes)
      return reject("mempool-waiting-full");
    decision.Outcome = CDecision::EWait;
    decision.Seq = seq;
    return decision;
  };

  if (contains(txid))
    return reject("txn-already-in-mempool");
  if (BTC::isCoinbase(tx))
    return reject("coinbase");
  if (isHogEx(tx))
    return reject("hogex");
  if (hasMweb(tx))
    return reject("mweb-unsupported");
  if (hasShielded(tx))
    return reject("shielded-unsupported");

  // Refused by the thread that received it: the transaction alone or its scripts, the same at
  // any base
  if (precheck.Refused) {
    decision.Refusal = precheck.Refusal;
    return reject(precheck.Reason);
  }

  // The transaction alone, unless that thread has checked
  std::string error;
  if (precheck.Standalone) {
    decision.Cost = precheck.Cost;
  } else {
    if (!BC::Common::checkTransactionStandalone(tx, *ChainParams_, error))
      return reject(error);
    BTC::measureTx(tx, decision.Cost);
    if (!BC::Common::checkPolicyStandalone(tx, decision.Cost, error))
      return reject(error);
  }

  // Inputs: a parent in the mempool, otherwise the utxo database read as it is. A parent in
  // the mempool counts as the next block
  const uint32_t spendHeight = BaseIndex_->Height + 1;
  const size_t inputs = tx.TxIn.size();
  std::vector<BTC::CPrevout> prevouts(inputs);
  std::vector<uint8_t> probed(inputs, 0);
  std::vector<uint8_t> found(inputs, 0);
  std::vector<uint8_t> restored(inputs, 0);
  // The scripts are the writer's when the precheck could not run them: it keeps the records then
  const bool ownScripts = precheck.Scripts != CPrecheck::EPassed;
  CSpentRecords records(ownScripts ? inputs : 0);
  xvector<uint8_t> data;
  for (size_t i = 0; i < inputs; i++) {
    const COutpoint outpoint{tx.TxIn[i].PreviousOutputHash, tx.TxIn[i].PreviousOutputIndex};
    // First seen wins: no replacement
    if (Spent_.contains(outpoint))
      return reject("txn-mempool-conflict");

    if (auto parent = Entries_.find(outpoint.Tx); parent != Entries_.end()) {
      const BC::Proto::CTransaction &parentTx = *parent->second->Tx;
      if (outpoint.Index >= parentTx.TxOut.size())
        return reject("bad-txns-inputs-missingorspent");
      parentPrevout(parentTx, outpoint.Index, spendHeight, prevouts[i], ownScripts ? &records[i] : nullptr);
      found[i] = 1;
      continue;
    }

    // Behind a parent that waits for the chain
    if (auto parent = WaitingSeq_.find(outpoint.Tx); parent != WaitingSeq_.end())
      return wait(parent->second);

    probed[i] = 1;
    uint32_t meta = 0;
    xvector<uint8_t> &record = ownScripts ? records[i] : data;
    if (Utxo_->query(outpoint.Tx, outpoint.Index, record, meta)) {
      bool isRestored;
      utxoPrevout(record, meta, prevouts[i], isRestored);
      restored[i] = isRestored;
      found[i] = 1;
    }
  }

  // One load after all probes: how many steps utxo may have moved from the base under them. A
  // found output without the Restored mark and no higher than r - L was there at the base
  const uint64_t lag = Utxo_->changeSeq() - BaseSeq_;
  const int64_t oldestSafe = static_cast<int64_t>(BaseIndex_->Height) - static_cast<int64_t>(lag);
  bool allFound = true;
  bool unresolved = false;
  for (size_t i = 0; i < inputs; i++) {
    if (!probed[i])
      continue;
    if (!found[i]) {
      allFound = false;
      unresolved |= lag != 0;
    } else if (restored[i]) {
      unresolved |= lag != 0;
    } else {
      unresolved |= static_cast<int64_t>(prevouts[i].Height) > oldestSafe;
    }
  }

  if (unresolved)
    return wait(BaseSeq_ + lag);

  if (!allFound) {
    // Missing at the base and not in the mempool. Outputs of its own in utxo: it is in
    // the chain already. The cache only, as Core's HaveCoinInCache: no read per output, none
    // without the cache
    for (uint32_t i = 0; Utxo_->cacheEnabled() && i < tx.TxOut.size(); i++) {
      uint32_t meta = 0;
      if (Utxo_->query(txid, i, data, meta, true))
        return reject("txn-already-known");
    }
    for (size_t i = 0; i < inputs; i++) {
      if (!probed[i] || found[i])
        continue;
      const TxId &parent = tx.TxIn[i].PreviousOutputHash;
      if (std::find(decision.MissingParents.begin(), decision.MissingParents.end(), parent) == decision.MissingParents.end())
        decision.MissingParents.push_back(parent);
    }
    decision.Outcome = CDecision::EMissingInputs;
    return decision;
  }

  // With the inputs, for the block the transaction would enter
  BTC::CTxContext context;
  context.Height = spendHeight;
  context.BlockTime = time(nullptr);
  context.MedianTimePast = medianTimePast(BaseIndex_);
  context.MedianTimePastAt = [this](uint32_t height) { return medianTimePast(baseAncestor(height)); };
  if (!BC::Common::checkTransactionContextual(tx, prevouts.data(), context, *ChainParams_, decision.Fee, error))
    return reject(error);
  BTC::measureInputs(tx, prevouts.data(), decision.Cost);
  if (!BC::Common::checkPolicyContextual(tx, prevouts.data(), context, decision.Cost, decision.Fee, error))
    return reject(error);

  // The mempool's own limits
  if (!limitsPass(tx, decision.Cost.vsize(), error))
    return reject(error);
  if (Bytes_ + decision.Cost.Size > MaxBytes_)
    return reject("mempool full");

  // The scripts last, as in Core. The thread that received the transaction has them checked,
  // unless a spent output was not known there: an orphan tried again, a parent not yet published,
  // a transaction that waited for the base
  decision.Verified = !precheck.Unchecked;
  if (ownScripts) {
    CPrecheck own;
    checkScripts(tx, records, own);
    Stats_.ScriptsOnWriter.fetch_add(1, std::memory_order_relaxed);
    if (own.Refused) {
      Stats_.ScriptsRefused.fetch_add(1, std::memory_order_relaxed);
      decision.Refusal = own.Refusal;
      return reject(own.Reason);
    }
    decision.Verified = !own.Unchecked;
  }

  decision.Outcome = CDecision::EAccept;
  return decision;
}

// The base's block at a height. Deep below the base the best chain's height index has it: another
// block in the slot means B - height + 1 disconnects first, each step begun before that slot store,
// so the sequence loaded after the slot counts them; a cleared slot reads null. Near the
// base, a short walk
const BC::Common::BlockIndex *CMempool::baseAncestor(uint32_t height) const
{
  const BC::Common::BlockIndex *index = BlockIndex_->indexByHeight(height);
  const uint64_t lag = Utxo_->changeSeq() - BaseSeq_;
  if (index && static_cast<int64_t>(height) < static_cast<int64_t>(BaseIndex_->Height) - static_cast<int64_t>(lag))
    return index;

  index = BaseIndex_;
  while (index && index->Height > height)
    index = index->Prev;
  return index;
}

// Ancestors and descendants by walking the links: the union of the ancestors, then for
// each of them the descendants it would have with the new transaction
bool CMempool::limitsPass(const BC::Proto::CTransaction &tx, uint32_t vsize, std::string &error) const
{
  if (ClusterLimits.Count) {
    if (!clusterPass(tx, vsize)) {
      error = "too-large-cluster";
      return false;
    }
  } else if (!chainPass(tx, vsize)) {
    error = "too-long-mempool-chain";
    return false;
  }
  if (TrucPolicy && !trucPass(tx, vsize)) {
    error = "TRUC-violation";
    return false;
  }
  return true;
}

bool CMempool::chainPass(const BC::Proto::CTransaction &tx, uint32_t vsize) const
{
  CTxSet ancestors;
  std::vector<TxId> stack;
  for (const auto &in: tx.TxIn) {
    if (Entries_.contains(in.PreviousOutputHash) && ancestors.insert(in.PreviousOutputHash).second)
      stack.push_back(in.PreviousOutputHash);
  }

  uint64_t ancestorSize = vsize;
  while (!stack.empty()) {
    TxId txid = stack.back();
    stack.pop_back();
    const CTxBody *body = Entries_.at(txid);
    ancestorSize += body->VSize;
    if (ancestors.size() + 1 > AncestorLimit || ancestorSize > AncestorSizeLimit)
      return false;
    for (const auto &in: body->Tx->TxIn) {
      if (Entries_.contains(in.PreviousOutputHash) && ancestors.insert(in.PreviousOutputHash).second)
        stack.push_back(in.PreviousOutputHash);
    }
  }

  std::vector<TxId> descendants;
  for (const TxId &ancestor: ancestors) {
    descendants.clear();
    collectDescendants(ancestor, descendants);
    uint64_t size = Entries_.at(ancestor)->VSize + vsize;
    for (const TxId &txid: descendants)
      size += Entries_.at(txid)->VSize;
    // The ancestor, its descendants and the new one
    if (descendants.size() + 2 > DescendantLimit || size > DescendantSizeLimit)
      return false;
  }

  return true;
}

// The clusters of the parents merge with the new transaction: everything linked to them, parents
// and children alike
bool CMempool::clusterPass(const BC::Proto::CTransaction &tx, uint32_t vsize) const
{
  CTxSet cluster;
  std::vector<TxId> stack;
  for (const auto &in: tx.TxIn) {
    if (Entries_.contains(in.PreviousOutputHash) && cluster.insert(in.PreviousOutputHash).second)
      stack.push_back(in.PreviousOutputHash);
  }

  uint64_t size = vsize;
  while (!stack.empty()) {
    const TxId txid = stack.back();
    stack.pop_back();
    const CTxBody *body = Entries_.at(txid);
    size += body->VSize;
    if (cluster.size() + 1 > ClusterLimits.Count || size > ClusterLimits.Size)
      return false;
    for (const auto &in: body->Tx->TxIn) {
      if (Entries_.contains(in.PreviousOutputHash) && cluster.insert(in.PreviousOutputHash).second)
        stack.push_back(in.PreviousOutputHash);
    }
    for (uint32_t i = 0; i < body->Tx->TxOut.size(); i++) {
      auto child = Spent_.find(COutpoint{txid, i});
      if (child != Spent_.end() && cluster.insert(child->second).second)
        stack.push_back(child->second);
    }
  }

  return true;
}

// Core's SingleTRUCChecks: unconfirmed, a version 3 transaction is a lone parent or its only child,
// and the two kinds do not spend each other. First seen wins: no sibling eviction
bool CMempool::trucPass(const BC::Proto::CTransaction &tx, uint32_t vsize) const
{
  const bool truc = tx.Version == TrucVersion;
  CTxSet parents;
  for (const auto &in: tx.TxIn) {
    auto parent = Entries_.find(in.PreviousOutputHash);
    if (parent == Entries_.end())
      continue;
    if ((parent->second->Tx->Version == TrucVersion) != truc)
      return false;
    parents.insert(in.PreviousOutputHash);
  }
  if (!truc)
    return true;
  if (vsize > TrucMaxVSize)
    return false;
  if (parents.empty())
    return true;
  if (parents.size() > 1 || vsize > TrucChildMaxVSize)
    return false;

  // The parent has no unconfirmed parent and no other child
  const TxId &parentId = *parents.begin();
  const BC::Proto::CTransaction &parentTx = *Entries_.at(parentId)->Tx;
  for (const auto &in: parentTx.TxIn) {
    if (Entries_.contains(in.PreviousOutputHash))
      return false;
  }
  for (uint32_t i = 0; i < parentTx.TxOut.size(); i++) {
    if (Spent_.contains(COutpoint{parentId, i}))
      return false;
  }
  return true;
}

void CMempool::insert(BC::Proto::CTransaction *tx, const TxId &txid, int64_t fee, const BTC::CTxCost &cost, bool verified, int64_t receivedTime)
{
  CTxBody *body = new CTxBody;
  body->Flags = verified ? ERecordVerified : 0;
  body->Size = cost.Size;
  body->VSize = cost.vsize();
  body->SigOpsCost = cost.SigOpsCost;
  body->Fee = fee;
  body->Time = receivedTime ? receivedTime : time(nullptr);
  body->Sequence = ++Sequence_;
  body->TxId = txid;
  body->WTxId = tx->getWTxid();
  body->Tx = tx;

  if (Generation_->full())
    compact(2 * (Entries_.size() + 1));
  Generation_->put(body, Revision_ + 1, body->Flags);

  Entries_[txid] = body;
  for (const auto &in: body->Tx->TxIn)
    Spent_[COutpoint{in.PreviousOutputHash, in.PreviousOutputIndex}] = txid;
  Bytes_ += body->Size;
  Fees_ += fee;
  Unverified_ += !verified;
  Dirty_ = true;
}

// After a synchronization that brought the base to what they waited for
void CMempool::retryWaiting()
{
  std::vector<CWaiting> waitingNow;
  waitingNow.swap(Waiting_);
  WaitingSeq_.clear();
  WaitingBytes_ = 0;
  for (CWaiting &entry: waitingNow) {
    if (entry.Seq > BaseSeq_) {
      WaitingSeq_[entry.Id] = entry.Seq;
      WaitingBytes_ += entry.Size;
      Waiting_.push_back(std::move(entry));
      continue;
    }
    CDecision decision = decide(*entry.Tx, entry.Id, entry.Precheck);
    apply(entry.Tx, entry.Id, decision, entry.Precheck, std::move(entry.Reply));
  }
}

bool CMempool::waiting(const TxId &txid) const
{
  return WaitingSeq_.contains(txid);
}

// Removal

void CMempool::collectDescendants(const TxId &txid, std::vector<TxId> &result) const
{
  CTxSet seen;
  std::vector<TxId> stack{txid};
  while (!stack.empty()) {
    TxId current = stack.back();
    stack.pop_back();
    const CTxBody *body = Entries_.at(current);
    for (uint32_t i = 0; i < body->Tx->TxOut.size(); i++) {
      auto child = Spent_.find(COutpoint{current, i});
      if (child != Spent_.end() && seen.insert(child->second).second) {
        result.push_back(child->second);
        stack.push_back(child->second);
      }
    }
  }
}

// This entry alone: its children keep their inputs, now in the chain or gone with them
void CMempool::erase(const TxId &txid)
{
  auto it = Entries_.find(txid);
  if (it == Entries_.end())
    return;
  CTxBody *body = it->second;
  for (const auto &in: body->Tx->TxIn)
    Spent_.erase(COutpoint{in.PreviousOutputHash, in.PreviousOutputIndex});
  Bytes_ -= body->Size;
  Fees_ -= body->Fee;
  Unverified_ -= !(body->Flags & ERecordVerified);
  Generation_->erase(txid, Revision_ + 1);
  Entries_.erase(it);
  Dirty_ = true;
}

void CMempool::eraseWithDescendants(const TxId &txid)
{
  if (!Entries_.contains(txid))
    return;
  std::vector<TxId> doomed{txid};
  collectDescendants(txid, doomed);
  for (const TxId &id: doomed)
    erase(id);
}

// The chain

// The base catches up with the published utxo revision, block by block from the index and
// the block objects; it jumps when there is nothing to apply the blocks to
void CMempool::sync()
{
  const BC::DB::UTXODb::CRevision revision = Utxo_->revision();
  if (BaseIndex_ && revision.Seq == BaseSeq_)
    return;

  BC::Common::BlockIndex *position = BlockIndex_->indexByHash(revision.Stamp);
  if (!position) {
    // A published revision always stands at a block of the index
    LOG_F(ERROR, "mempool: utxo revision %s is not in the block index", revision.Stamp.getHexLE().c_str());
    return;
  }

  // The fork: up from the higher of the two, then from both. Prev and Height never change
  std::vector<BC::Common::BlockIndex*> connects;
  size_t disconnects = 0;
  if (BaseIndex_) {
    BC::Common::BlockIndex *from = BaseIndex_;
    BC::Common::BlockIndex *to = position;
    while (from->Height > to->Height) {
      from = from->Prev;
      disconnects++;
    }
    while (to->Height > from->Height) {
      connects.push_back(to);
      to = to->Prev;
    }
    while (from != to) {
      from = from->Prev;
      disconnects++;
      connects.push_back(to);
      to = to->Prev;
    }
  }

  // Forward and not far: block by block, an empty mempool too, for the client to hear of every
  // block. Otherwise a jump, starting over if there are entries (the waiting stay either way);
  // a disconnect is not walked yet
  const bool walk = BaseIndex_ && !disconnects && connects.size() <= MaxSyncBlocks;
  if (walk) {
    for (auto it = connects.rbegin(); it != connects.rend(); ++it)
      connectBlock(*it);
  } else if (!BaseIndex_ || Entries_.empty()) {
    Stats_.Jumps.fetch_add(1, std::memory_order_relaxed);
  } else {
    reset(disconnects ? "disconnect" : "long way");
  }

  BaseIndex_ = position;
  BaseSeq_ = revision.Seq;
  Dirty_ = true;
  if (Client_)
    Client_->baseChanged(disconnects != 0);
  if (!walk)
    recentBlocks(position);

  expire();
  retryWaiting();
  // Removed records pile up in an append-only generation
  if (Generation_->used() > MinGenerationCapacity && Generation_->used() > 2 * Entries_.size())
    compact(2 * Entries_.size());
}

// A block connected: confirmed entries leave and their children stay; entries spending what the block spent
// leave with all their descendants. The statistics are the main check of the stand
void CMempool::connectBlock(BC::Common::BlockIndex *index)
{
  intrusive_ptr<BC::Common::CIndexCacheObject> object = objectByIndex(index, *ChainParams_, Storage_->blockDb());
  if (!object.get()) {
    LOG_F(ERROR, "mempool: can't load block %s (%u)", index->Header.GetHash().getHexLE().c_str(), index->Height);
    reset("unreadable block");
    return;
  }

  const BC::Proto::CBlock &block = *object.get()->block();
  const BC::Proto::CBlockValidationData &validation = object.get()->validationDataConst();

  std::vector<TxId> confirmed;
  for (size_t i = 1; i < block.Vtx.size(); i++) {
    const TxId &txid = validation.TxIds[i];
    confirmed.push_back(txid);
    if (Entries_.contains(txid)) {
      erase(txid);
      Stats_.Confirmed.fetch_add(1, std::memory_order_relaxed);
    }
  }

  // Whatever still spends an outpoint the block spent conflicts with it
  size_t beforeConflicts = Entries_.size();
  for (size_t i = 1; i < block.Vtx.size(); i++) {
    for (const auto &in: block.Vtx[i].TxIn) {
      auto spender = Spent_.find(COutpoint{in.PreviousOutputHash, in.PreviousOutputIndex});
      if (spender != Spent_.end())
        eraseWithDescendants(TxId(spender->second));
    }
  }
  Stats_.Conflicted.fetch_add(beforeConflicts - Entries_.size(), std::memory_order_relaxed);

  if (Client_)
    Client_->blockConnected(index, block, confirmed);
}

// After the base change, so that a disconnect clearing the client's filters comes first
void CMempool::recentBlocks(BC::Common::BlockIndex *position)
{
  if (!Client_)
    return;
  std::vector<BC::Common::BlockIndex*> recent;
  for (BC::Common::BlockIndex *index = position; index && recent.size() < RecentBlocks; index = index->Prev)
    recent.push_back(index);

  for (auto it = recent.rbegin(); it != recent.rend(); ++it) {
    intrusive_ptr<BC::Common::CIndexCacheObject> object = objectByIndex(*it, *ChainParams_, Storage_->blockDb());
    if (!object.get())
      continue;
    const BC::Proto::CBlock &block = *object.get()->block();
    const BC::Proto::CBlockValidationData &validation = object.get()->validationDataConst();
    std::vector<TxId> txids;
    for (size_t i = 1; i < block.Vtx.size(); i++)
      txids.push_back(validation.TxIds[i]);
    Client_->blockConnected(*it, block, txids);
  }
}

// The waiting transactions stay: they are tried against the new base right after
void CMempool::reset(const char *why)
{
  LOG_F(WARNING, "mempool: reset (%s): %zu txs dropped", why, Entries_.size());
  Stats_.Resets.fetch_add(1, std::memory_order_relaxed);

  replaceGeneration(new CGeneration(MinGenerationCapacity));
  Entries_.clear();
  Spent_.clear();
  Bytes_ = 0;
  Fees_ = 0;
  Unverified_ = 0;
}

// Core's 336 hours by acceptance time: the generation lists entries in that order
void CMempool::expire()
{
  const int64_t cutoff = time(nullptr) - Expiry;
  std::vector<TxId> expired;
  for (size_t i = 0; i < Generation_->used(); i++) {
    const CRecord &record = Generation_->record(i);
    if (record.Body->Time >= cutoff)
      break;
    if (record.Dead.load(std::memory_order_relaxed) == RevisionInfinity)
      expired.push_back(record.Body->TxId);
  }

  for (const TxId &txid: expired) {
    size_t before = Entries_.size();
    eraseWithDescendants(txid);
    Stats_.Expired.fetch_add(before - Entries_.size(), std::memory_order_relaxed);
  }
}

// One-shot timer for the client's nearest deadline, only while it has one
void CMempool::armTimer()
{
  int64_t deadline = Client_ ? Client_->deadline() : 0;
  if (!deadline || deadline == TimerDeadline_)
    return;
  TimerDeadline_ = deadline;
  int64_t delay = std::max<int64_t>(deadline - steadySeconds(), 1);
  userEventStartTimer(TimerEvent_, delay * 1000000, 1);
}

// mempool.dat

// Before the writer and the network start: the chain stands still and the mempool is this thread's.
// The scripts on every core, then acceptance in the file's order at the position of utxo
void CMempool::load()
{
  std::error_code ec;
  const uintmax_t size = FilePath_.empty() ? 0 : std::filesystem::file_size(FilePath_, ec);
  if (ec || !size)
    return;
  const auto start = std::chrono::steady_clock::now();
  CFileMap map(FilePath_, size);
  if (!map.data()) {
    LOG_F(WARNING, "mempool: can't read mempool.dat");
    return;
  }

  // Checked whole before anything of it is taken: a file cut short or not ours is left alone
  xmstream file(const_cast<uint8_t*>(map.data()), size);
  const uint32_t magic = file.readle<uint32_t>();
  const uint32_t version = file.readle<uint32_t>();
  BC::Proto::BlockHashTy savedHash;
  BC::unserialize(file, savedHash);
  const uint32_t savedHeight = file.readle<uint32_t>();
  const uint64_t total = file.readle<uint64_t>();
  if (file.eof() || magic != FileMagic || version != FileVersion) {
    LOG_F(WARNING, "mempool: mempool.dat ignored: not a file of this version");
    return;
  }
  const int64_t now = time(nullptr);
  std::vector<CLoaded> loaded;
  uint64_t expired = 0;
  for (uint64_t i = 0; i < total && !file.eof(); i++) {
    const int64_t received = file.readle<int64_t>();
    const uint32_t length = file.readle<uint32_t>();
    const uint8_t *data = file.seek(length);
    if (received < now - Expiry) {
      expired++;
    } else if (data) {
      CLoaded &item = loaded.emplace_back();
      item.Time = std::min(received, now);
      item.Data = data;
      item.Size = length;
    }
  }
  if (file.eof() || file.remaining()) {
    LOG_F(WARNING, "mempool: mempool.dat ignored: its records do not fill the file");
    return;
  }

  const BC::DB::UTXODb::CRevision revision = Utxo_->revision();
  BC::Common::BlockIndex *base = BlockIndex_->indexByHash(revision.Stamp);
  if (!base || !total)
    return;
  // Activation brings the base to the chain as it does for a mempool that fell behind
  BaseIndex_ = base;
  BaseSeq_ = revision.Seq;

  const unsigned threads = std::thread::hardware_concurrency();
  CParallelRunner runner(threads > 1 ? threads - 1 : 0);
  runner.run(loaded.size(), [&loaded](size_t begin, size_t end) {
    for (size_t i = begin; i < end; i++) {
      CLoaded &item = loaded[i];
      xmstream raw(const_cast<uint8_t*>(item.Data), item.Size);
      size_t unpackedSize = 0;
      item.Tx = BC::unpack2<BC::Proto::CTransaction>(raw, &unpackedSize);
      if (item.Tx && raw.remaining()) {
        operator delete(item.Tx);
        item.Tx = nullptr;
      }
      if (item.Tx)
        item.Id = item.Tx->getTxId();
    }
  });

  // A child's scripts need the outputs of its parent, which is in the file too
  ankerl::unordered_dense::map<TxId, const BC::Proto::CTransaction*, CTxIdHash> parents;
  for (const CLoaded &item: loaded) {
    if (item.Tx)
      parents.emplace(item.Id, item.Tx);
  }
  runner.run(loaded.size(), [this, &loaded, &parents, base](size_t begin, size_t end) {
    for (size_t i = begin; i < end; i++) {
      if (!loaded[i].Tx)
        continue;
      loaded[i].Precheck = precheckAt(*loaded[i].Tx, base, [&parents](const TxId &txid) -> const BC::Proto::CTransaction* {
        auto parent = parents.find(txid);
        return parent != parents.end() ? parent->second : nullptr;
      });
    }
  }, false, 1);

  // What was confirmed or spent before the stop falls away here
  for (CLoaded &item: loaded) {
    if (!item.Tx)
      continue;
    CDecision decision = decide(*item.Tx, item.Id, item.Precheck);
    apply(item.Tx, item.Id, decision, item.Precheck, [](CVerdict&) {}, item.Time);
  }
  // The client's filter of the confirmed, as after a jump of the base
  recentBlocks(BaseIndex_);

  const double elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count() / 1000.0;
  LOG_F(INFO, "mempool: %zu of %llu transactions of mempool.dat (saved at %u) accepted, %llu expired (%.2lf seconds)",
        Entries_.size(), static_cast<unsigned long long>(total), savedHeight,
        static_cast<unsigned long long>(expired), elapsed);
}

// The order the transactions came in is the order of the generation. Written beside the file and
// renamed over it: a stop cut short leaves the file of the stop before
void CMempool::save()
{
  if (FilePath_.empty())
    return;
  const auto start = std::chrono::steady_clock::now();
  std::filesystem::path tmpPath = FilePath_;
  tmpPath += ".tmp";
  std::error_code ec;
  std::filesystem::remove(tmpPath, ec);

  FileDescriptor file;
  bool written = file.open(tmpPath);
  size_t offset = 0;
  xmstream stream;
  auto flush = [&]() {
    written = written && file.write(stream.data(), offset, stream.sizeOf(), false) == static_cast<ssize_t>(stream.sizeOf());
    offset += stream.sizeOf();
    stream.reset();
  };

  stream.writele<uint32_t>(FileMagic);
  stream.writele<uint32_t>(FileVersion);
  BC::serialize(stream, BaseIndex_->Header.GetHash());
  stream.writele<uint32_t>(BaseIndex_->Height);
  stream.writele<uint64_t>(Entries_.size());
  xmstream raw;
  for (size_t i = 0; i < Generation_->used(); i++) {
    const CRecord &record = Generation_->record(i);
    if (record.Dead.load(std::memory_order_relaxed) != RevisionInfinity)
      continue;
    raw.reset();
    BC::serialize(raw, *record.Body->Tx);
    stream.writele<int64_t>(record.Body->Time);
    stream.writele<uint32_t>(static_cast<uint32_t>(raw.sizeOf()));
    stream.write(raw.data(), raw.sizeOf());
    if (stream.sizeOf() >= SaveChunkBytes)
      flush();
  }
  flush();
  written = written && file.sync();
  if (file.isOpened())
    file.close();
  if (written) {
    std::filesystem::rename(tmpPath, FilePath_, ec);
    written = !ec;
  }

  if (!written) {
    std::filesystem::remove(tmpPath, ec);
    LOG_F(WARNING, "mempool: mempool.dat is not saved");
    return;
  }
  const double elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count() / 1000.0;
  LOG_F(INFO, "mempool: %zu transactions saved to mempool.dat (%.2lf seconds)", Entries_.size(), elapsed);
}

// Publication

void CMempool::publish()
{
  CView *view = new CView;
  view->Retired = &RetiredViews_;
  view->Generation = Generation_;
  Generation_->Refs++;
  view->Revision = ++Revision_;
  view->RecordEnd = Generation_->used();
  view->BaseHash = BaseIndex_->Header.GetHash();
  view->BaseHeight = BaseIndex_->Height;
  view->TxCount = Entries_.size();
  view->Bytes = Bytes_;
  view->Fees = Fees_;
  view->Unverified = Unverified_;
  view->PublishedTime = time(nullptr);
  Current_.reset(view);
  Dirty_ = false;
}

// A fresh generation with the live records in their order
void CMempool::compact(size_t capacity)
{
  CGeneration *next = new CGeneration(std::max({capacity, Entries_.size() + 1, MinGenerationCapacity}));
  for (size_t i = 0; i < Generation_->used(); i++) {
    const CRecord &record = Generation_->record(i);
    if (record.Dead.load(std::memory_order_relaxed) == RevisionInfinity)
      next->put(record.Body, 0, record.Flags);
  }
  replaceGeneration(next);
}

// Views of the old generation keep it until they are gone
void CMempool::replaceGeneration(CGeneration *next)
{
  release(Generation_);
  Generation_ = next;
  Dirty_ = true;
}

// Views whose last reader left: each held its generation
void CMempool::recycle()
{
  for (CView *view = RetiredViews_.take(); view; ) {
    CView *next = view->Next;
    release(view->Generation);
    delete view;
    view = next;
  }
}

}
}

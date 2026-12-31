// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "blockPipeline.h"
#include "blockDataBase.h"
#include "common/utxoBatchValidation.h"
#include "db/archive.h"
#include "db/storage.h"
#include "loguru.hpp"

#include <algorithm>
#include <cassert>

void CChainPath::restart(BC::Common::BlockIndex *frontier)
{
  Frontier = Tip = frontier;
  Blocks.clear();
  Bytes = 0;
}

void CChainPath::newTip(BC::Common::BlockIndex *tip)
{
  if (tip->ChainWork <= Tip->ChainWork)
    return;

  // Down from the tip to a block that is known: the old tip when the path grows, the frontier
  // or a connected block when the tip is on another branch. A ready tip has every block down to
  // the chain, and readiness publishes immutable Prev and ChainWork. A normal extension visits
  // one block
  const size_t known = Blocks.size();
  size_t bytes = 0;
  BC::Common::BlockIndex *index = tip;
  for (; index != Tip && index != Frontier && !index->hasFlags(BFOnChain); index = index->Prev) {
    if (index->hasFlags(BFInvalid)) {
      Blocks.resize(known);
      return;
    }
    Blocks.push_back(index);
    bytes += index->SerializedBlockSize;
  }

  // The blocks added came top-down: put them in chain order
  std::reverse(Blocks.begin() + known, Blocks.end());
  if (index == Tip) {
    Bytes += bytes;
  } else {
    // Another branch: its blocks are the whole path
    Blocks.erase(Blocks.begin(), Blocks.begin() + known);
    Bytes = bytes;
  }
  Tip = tip;
}

std::unique_ptr<CSegment> CChainPath::cut(size_t blocksLimit, size_t sizeLimit)
{
  auto segment = std::make_unique<CSegment>();
  segment->Base = Frontier;
  do {
    BC::Common::BlockIndex *index = Blocks.front();
    Blocks.pop_front();
    segment->Blocks.emplace_back().Index = index;
    segment->Size += index->SerializedBlockSize;
  } while (!Blocks.empty() && segment->Blocks.size() < blocksLimit &&
           segment->Size + Blocks.front()->SerializedBlockSize <= sizeLimit);

  Bytes -= segment->Size;
  Frontier = segment->Blocks.back().Index;
  return segment;
}

void CBlockPipeline::CWorker::give(CEvent *event)
{
  assert(State.load(std::memory_order_relaxed) == EState::Empty);
  Busy = true;
  Job = event;
  State.store(EState::Job, std::memory_order_release);
  State.notify_one();
}

CBlockPipeline::CEvent *CBlockPipeline::CWorker::take()
{
  State.wait(EState::Empty, std::memory_order_acquire);
  return State.exchange(EState::Empty, std::memory_order_acquire) == EState::Job ? Job : nullptr;
}

void CBlockPipeline::CWorker::stop()
{
  State.store(EState::End, std::memory_order_release);
  State.notify_one();
  Thread.join();
}

void CBlockPipeline::start(BlockInMemoryIndex &blockIndex,
                           BC::Common::ChainParams &chainParams,
                           BC::DB::Storage &storage,
                           CParallelRunner &runner,
                           const CParams &params)
{
  BlockIndex_ = &blockIndex;
  ChainParams_ = &chainParams;
  Storage_ = &storage;
  Runner_ = &runner;
  Params_ = params;
  Path_.restart(blockIndex.best());

  const unsigned threadsNum = Runner_->threadsNum();

  CLOG_F(INFO,
         "Block pipeline: {} wave threads, segment {:.1f}Mb ({} blocks), "
         "sync minimum {:.1f}Mb ({} blocks), prepared {:.1f}Mb, scripts: {}",
         threadsNum,
         Params_.SegmentSizeLimit / 1048576.0, Params_.SegmentBlocksLimit,
         Params_.SegmentMinSize / 1048576.0, Params_.SegmentMinBlocks,
         Params_.PreparedSizeLimit / 1048576.0,
         Params_.ScriptCheck == EScriptCheck::Off ? "off" :
         Params_.ScriptCheck == EScriptCheck::All ? "all" : "new");

  ConnectWorker_.Thread = std::thread([this]() { connectWorker(); });
  PrepareWorker_.Thread = std::thread([this]() { prepareWorker(); });
}

void CBlockPipeline::stop()
{
  // Not started, or stopped already
  if (!ConnectWorker_.Thread.joinable())
    return;

  // Nothing is posted any more, so after the wait both threads are free and stay so
  waitAll();
  PrepareWorker_.stop();
  ConnectWorker_.stop();
  CLinkLayoutPtr(SpareLayout_.exchange(nullptr, std::memory_order_acq_rel));
}

void CBlockPipeline::submit(BC::Common::BlockIndex *tip)
{
  assert(tip->ready());
  auto *event = new CEvent(CEvent::EType::NewIncomingBlock);
  event->Tip = tip;
  post(event);
}

void CBlockPipeline::setMode(EBlockPipelineMode mode)
{
  auto *event = new CEvent(CEvent::EType::ModeSwitchRequested);
  event->Mode = mode;
  post(event);
}

void CBlockPipeline::submitReplaySegment(std::unique_ptr<CSegment> segment)
{
  assert(!segment->Blocks.empty());
  auto *event = new CEvent(CEvent::EType::ReplaySegmentSubmitted);
  event->Segment = std::move(segment);
  post(event);
}

bool CBlockPipeline::throttled() const
{
  return databasesFull() || Storage_->cache().size() >= Params_.PreparedSizeLimit;
}

bool CBlockPipeline::databasesFull() const
{
  return Storage_->utxodb().pipelineFull() || Storage_->archive().pipelineFull();
}

void CBlockPipeline::waitAll()
{
  while (uint32_t unfinished = Unfinished_.load(std::memory_order_acquire))
    Unfinished_.wait(unfinished, std::memory_order_acquire);
}

// Any thread. Whoever finds the role of the combiner free takes it
void CBlockPipeline::post(CEvent *event)
{
  // Counted before anybody sees it: waitAll() does not return from here on
  Unfinished_.fetch_add(1, std::memory_order_relaxed);
  Combiner_.push(event);
  if (Combiner_.tryAcquire())
    combiner();
}

// One thread at a time, while there are events: CInbox gives them in the order they were posted
void CBlockPipeline::combiner()
{
  do {
    // Whether the count holds one for what is in work: nobody else changes that between passes
    const bool wasWorking = !idle();

    // A worker returns the event it was given, so the next one is read before handle() can give
    // this one away again
    uint32_t handled = 0;
    CEvent *list = Combiner_.take();
    while (list) {
      CEvent *next = list->Next;
      handle(std::unique_ptr<CEvent>(list));
      list = next;
      handled++;
    }

    // Events only change the state. Work is handed out here, once for all that came together
    if (canStartConnect())
      startConnect();
    if (canStartPreparation())
      startPreparation();

    // The events handled leave the count. What they left in work stays in it as one; nothing in
    // work means that nothing can start either
    const uint32_t finished = handled + wasWorking - !idle();
    if (Unfinished_.fetch_sub(finished, std::memory_order_release) == finished)
      Unfinished_.notify_all();
  } while (Combiner_.release());
}

void CBlockPipeline::handle(std::unique_ptr<CEvent> event)
{
  switch (event->Type) {
    case CEvent::EType::NewIncomingBlock:
      Path_.newTip(event->Tip);
      break;
    case CEvent::EType::ModeSwitchRequested:
      Mode_ = event->Mode;
      break;
    case CEvent::EType::ReplaySegmentSubmitted:
      // Already prepared. The sender has waited for the pipeline to finish the previous one
      assert(!Prepared_);
      event->Segment->Replay = true;
      Prepared_ = std::move(event);
      break;
    case CEvent::EType::SegmentPrepared:
      PrepareWorker_.Busy = false;
      // A segment whose end the frontier has left is dropped: the path was restarted meanwhile,
      // the segment continues a chain that will not be
      if (event->Segment->Blocks.back().Index == Path_.Frontier) {
        if (event->Ok) {
          Prepared_ = std::move(event);
        } else {
          // A block of the segment failed its checks. What was cut before the segment goes on,
          // the path starts over where it was cut from
          restartPath(event->Segment->Base);
        }
      }
      break;
    case CEvent::EType::SegmentConnected:
      ConnectWorker_.Busy = false;
      if (!event->Ok) {
        // The segment cut after this one continues a chain that will not be: prepared, it is
        // dropped here; in preparation - when it comes back to a restarted path
        Prepared_.reset();
        restartPath(BlockIndex_->best());
      }
      break;
  }
}

// Nothing is prepared and waits, nothing is in work
bool CBlockPipeline::idle() const
{
  return !Prepared_ && !PrepareWorker_.Busy && !ConnectWorker_.Busy;
}

// A segment is prepared and the connect thread is free
bool CBlockPipeline::canStartConnect() const
{
  return !ConnectWorker_.Busy && Prepared_;
}

void CBlockPipeline::startConnect()
{
  CEvent *event = Prepared_.release();
  // The job comes back as this event
  event->Type = CEvent::EType::SegmentConnected;
  ConnectWorker_.give(event);
}

// Any block is enough in the live mode; the sync mode holds a short path until either minimum
// is reached
bool CBlockPipeline::enoughBlocksForSegment() const
{
  return !Path_.Blocks.empty() &&
         (Mode_ == EBlockPipelineMode::Live ||
          Path_.Blocks.size() >= Params_.SegmentMinBlocks ||
          Path_.Bytes >= Params_.SegmentMinSize);
}

// One segment is prepared at a time, and the next one only when the connect thread has taken
// it. Blocks stay on the path meanwhile: the next segment takes all that came
bool CBlockPipeline::canStartPreparation() const
{
  if (PrepareWorker_.Busy || Prepared_ || !enoughBlocksForSegment())
    return false;
  // A switch to another branch waits for the connect of the old one to finish
  return !Path_.switchesBranch() || !ConnectWorker_.Busy;
}

void CBlockPipeline::startPreparation()
{
  // The job comes back as this event
  auto *event = new CEvent(CEvent::EType::SegmentPrepared);
  event->Segment = Path_.cut(Params_.SegmentBlocksLimit, Params_.SegmentSizeLimit);
  PrepareWorker_.give(event);
}

// The invalid block is marked by now, so the search for the best ready tip goes around it
void CBlockPipeline::restartPath(BC::Common::BlockIndex *from)
{
  Path_.restart(from);
  Path_.newTip(bestReadyBlock(*BlockIndex_));
}

void CBlockPipeline::prepareWorker()
{
  loguru::set_thread_name("prepare");
  for (;;) {
    CEvent *event = PrepareWorker_.take();
    if (!event)
      return;

    // The buffers of a connected segment serve this one: the sizes repeat
    event->Segment->Layout.reset(SpareLayout_.exchange(nullptr, std::memory_order_acq_rel));
    if (!event->Segment->Layout)
      event->Segment->Layout = makeLinkLayout();
    event->Ok = prepareSegment(*ChainParams_, *Storage_, *Runner_, *event->Segment);
    post(event);
  }
}

void CBlockPipeline::connectWorker()
{
  loguru::set_thread_name("connect");
  for (;;) {
    CEvent *event = ConnectWorker_.take();
    if (!event)
      return;

    if (event->Segment->Replay) {
      assert(ReplaySink_);
      ReplaySink_(std::move(event->Segment));
    } else {
      event->Ok = connectSegment(*BlockIndex_, *ChainParams_, *Storage_, *Runner_,
                                 *event->Segment, Params_.ScriptCheck);
      // Its layout goes to the next preparation; an older spare is freed
      CLinkLayoutPtr(SpareLayout_.exchange(event->Segment->Layout.release(), std::memory_order_acq_rel));
      // One wake-up per segment: the storage thread takes what the connect, and a branch switch
      // before it, have queued for the archive databases
      Storage_->wakeUp();
      if (event->Ok && RelayCallback_) {
        std::vector<BC::Common::BlockIndex*> relay;
        for (const auto &entry: event->Segment->Blocks) {
          if (entry.Relay)
            relay.push_back(entry.Index);
        }
        if (!relay.empty())
          RelayCallback_(relay);
      }
    }
    post(event);
  }
}

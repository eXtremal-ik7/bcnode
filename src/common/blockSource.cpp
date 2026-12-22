// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "blockSource.h"
#include "common/thread.h"


intrusive_ptr<BlockSource> BlockSource::getOrCreateBlockSource(atomic_intrusive_ptr<BlockSource> &blockSource,
                                                               unsigned threadsNum,
                                                               bool createNew,
                                                               bool &newSourceCreated)
{
  newSourceCreated = false;
  // Insertion point follows the walk: a new source goes where the chain ends, not into the starting slot.
  // The starting slot is advanced past its finished prefix by a best-effort CAS (helping pattern) once the
  // walk finds the active source. The slot is never set to null: a null store is the only way a concurrent
  // tail append can become unreachable, so releasing a source is reduced to marking it finished.
  intrusive_ptr<BlockSource> first;
  intrusive_ptr<BlockSource> parent;
  atomic_intrusive_ptr<BlockSource> *slot = &blockSource;
  for (;;) {
    intrusive_ptr<BlockSource> current(*slot);
    if (current.get() == nullptr) {
      if (!createNew)
        return current;

      BlockSource *newValue = new BlockSource(threadsNum);
      if (slot->compare_and_exchange(nullptr, newValue)) {
        newSourceCreated = true;
        intrusive_ptr<BlockSource> result(newValue);
        // 'first' and 'result' keep both CAS arguments alive: no ABA on the expected pointer
        if (first.get() != nullptr)
          blockSource.compare_and_exchange(first.get(), newValue);
        return result;
      }

      // Lost the race; compare_and_exchange already deleted newValue. Re-read the filled slot.
      continue;
    }

    if (!current.get()->DownloadingFinished_) {
      if (first.get() != nullptr)
        blockSource.compare_and_exchange(first.get(), current.get());
      return current;
    }

    if (slot == &blockSource)
      first = current;

    // Keeps the node alive: slot points into its Next_
    parent = current;
    slot = &parent.get()->Next_;
  }
}

void BlockSource::processTask(Task *task)
{
  if (task->Type == Task::Batch && !task->Indexes.empty()) {
    if ((!LastKnownIndex_ && task->Prev && task->Prev->hasFlags(BFOnChain)) || LastKnownIndex_ == task->Prev) {
      for (auto index: task->Indexes)
        DownloadQueue_.push(index);
      LastKnownIndex_ = task->Indexes.back();

      decltype(EnqueuedTasks_)::iterator I;
      while ( (I = EnqueuedTasks_.find(LastKnownIndex_)) != EnqueuedTasks_.end()) {
        std::vector<BC::Common::BlockIndex*> &indexes = I->second;
        for (auto index: indexes)
          DownloadQueue_.push(index);
        LastKnownIndex_ = indexes.back();
        EnqueuedTasks_.erase(I);
      }
    } else {
      EnqueuedTasks_.emplace(task->Prev, std::move(task->Indexes));
    }
  } else if (task->Type == Task::LastPortion) {
    HeadersLastPortion_ = true;
  }

  // Headers are over when the marker is processed and nothing is left in flight. Only the combiner
  // decrements, so whoever reaches zero sets the flag: the marker or a batch that overtook it
  if (task->Counted)
    HeadersInFlight_.fetch_sub(1);
  if (HeadersLastPortion_ && HeadersInFlight_.load() == 0)
    HeadersFinished_ = true;
}

void BlockSource::processTask(TaskHP *task)
{
  if (task->TaskType == TaskHP::ProcessStalledBlocks && HighPriorityDownloadQueue_.empty()) {
    // Anchor: max of the dequeue slots and the received frontier. Slots alone fail: a retry
    // dequeue drags them below the holes, and a fresh source after a restart has none at all
    BC::Common::BlockIndex *index = task->Frontier;
    for (unsigned i = 0; i < ThreadsNum_; i++) {
      if (LastDequeued_[i] && LastDequeued_[i]->hasFlags(BFHeaderReady) &&
          (!index || LastDequeued_[i]->knownHeight() > index->knownHeight()))
        index = LastDequeued_[i];
    }

    // Collect stalled blocks: anchor down to first on-chain block. A block never asked for is
    // stalled too - its queue entry died with the old source, nobody else will ask
    auto now = std::chrono::steady_clock::now();
    std::vector<BC::Common::BlockIndex*> stalledBlocks;
    while (index && !index->hasFlags(BFOnChain)) {
      // Data being attached is not a stalled download, even before DataDone is published; the
      // same test as in dequeue, or a block passed over there is collected again and again
      if ((index->Flags.load(std::memory_order_acquire) & (BFHeaderDone | BFDataWriteStarted | BFInvalid)) == BFHeaderDone &&
          (index->DownloadingStartTime == std::chrono::time_point<std::chrono::steady_clock>::max() ||
           std::chrono::duration_cast<std::chrono::seconds>(now-index->DownloadingStartTime).count() >= RetryIntervalInSeconds))
        stalledBlocks.push_back(index);
      index = index->Prev;
    }

    std::reverse(stalledBlocks.begin(), stalledBlocks.end());
    if (!stalledBlocks.empty())
      LOG_F(INFO, "Retry download %zu blocks in range %s(%u): %s(%u)",
            stalledBlocks.size(),
            stalledBlocks.front()->Header.GetHash().getHexLE().c_str(),
            stalledBlocks.front()->knownHeight(),
            stalledBlocks.back()->Header.GetHash().getHexLE().c_str(),
            stalledBlocks.back()->knownHeight());

    for (auto index: stalledBlocks)
      HighPriorityDownloadQueue_.push(index);
  }
}

void BlockSource::setHeadersDownloadingFinished(bool counted)
{
  Task *task = new Task;
  task->Owner = this;
  task->Type = Task::LastPortion;
  task->Counted = counted;
  Combiner_.call(task, [this](Task *task) { processTask(task); });
}

void BlockSource::cancelHeadersMessage()
{
  Task *task = new Task;
  task->Owner = this;
  task->Type = Task::Cancel;
  task->Counted = true;
  Combiner_.call(task, [this](Task *task) { processTask(task); });
}

BlockSource::EStall BlockSource::stalled(uint32_t bestHeight,
                                        bool pipelineBusy,
                                        BC::Common::BlockIndex *frontier,
                                        std::chrono::time_point<std::chrono::steady_clock> now)
{
  // Chain moved, headers moved or blocks left the queue - all three stand still only if the source
  // does
  BC::Common::BlockIndex *lastKnown = LastKnownIndex_;
  size_t queueSize = DownloadQueue_.unsafe_size();
  if (ProgressTime_ == std::chrono::time_point<std::chrono::steady_clock>::max() || pipelineBusy ||
      bestHeight != ProgressBestHeight_ || lastKnown != ProgressLastKnown_ || queueSize != ProgressQueueSize_) {
    ProgressTime_ = now;
    ProgressBestHeight_ = bestHeight;
    ProgressLastKnown_ = lastKnown;
    ProgressQueueSize_ = queueSize;
    StallRetried_ = false;
    return EStall::None;
  }

  if (std::chrono::duration_cast<std::chrono::seconds>(now - ProgressTime_).count() < StallTimeoutInSeconds)
    return EStall::None;

  // The known headers stay: only the blocks asked for and lost are asked again, a minute more given
  if (HeadersFinished_ && !StallRetried_) {
    StallRetried_ = true;
    ProgressTime_ = now;
    processStalledBlocks(frontier);
    return EStall::RetryBlocks;
  }

  return EStall::Restart;
}

bool BlockSource::downloadFinished()
{
  if (DownloadingFinished_)
    return true;
  if (HeadersFinished_ && (!LastKnownIndex_ || LastKnownIndex_->hasFlags(BFOnChain)))
    return true;
  return false;
}

void BlockSource::enqueue(std::vector<BC::Common::BlockIndex*> &&indexes,
                          BC::Common::BlockIndex *prev, bool counted)
{
  Task *task = new Task;
  task->Owner = this;
  task->Type = Task::Batch;
  task->Counted = counted;
  task->Indexes = std::move(indexes);
  task->Prev = prev;
  Combiner_.call(task, [this](Task *task) { processTask(task); });
}

void BlockSource::enqueueHighPriority(std::vector<BC::Common::BlockIndex*> &&indexes)
{
  for (auto index: indexes)
    HighPriorityDownloadQueue_.push(index);
}

void BlockSource::processStalledBlocks(BC::Common::BlockIndex *frontier)
{
  TaskHP *task = new TaskHP;
  task->TaskType = TaskHP::ProcessStalledBlocks;
  task->Owner = this;
  task->Frontier = frontier;
  CombinerHP_.call(task, [this](TaskHP *task) { processTask(task); });
}

bool BlockSource::dequeue(std::vector<BC::Common::BlockIndex*> &indexes, size_t indexesNum, bool highPriorityOnly)
{
  // Taken: no data yet and not asked for a moment ago. Stamped right here: popped and not yet
  // stamped, a block looks never asked for to the collector
  auto now = std::chrono::steady_clock::now();
  BC::Common::BlockIndex *last = nullptr;
  auto take = [&indexes, &last, now](BC::Common::BlockIndex *index) {
    last = index;
    // HeaderDone makes the hash readable; DataWriteStarted only suppresses duplicate downloads
    if ((index->Flags.load(std::memory_order_acquire) & (BFHeaderDone | BFDataWriteStarted | BFInvalid)) != BFHeaderDone)
      return;
    if (index->DownloadingStartTime != std::chrono::time_point<std::chrono::steady_clock>::max() &&
        std::chrono::duration_cast<std::chrono::seconds>(now - index->DownloadingStartTime).count() < RetryIntervalInSeconds)
      return;
    index->DownloadingStartTime = now;
    indexes.push_back(index);
  };

  BC::Common::BlockIndex *index;
  while (indexes.size() < indexesNum && HighPriorityDownloadQueue_.try_pop(index))
    take(index);

  if (indexes.empty() && !highPriorityOnly) {
    while (indexes.size() < indexesNum && DownloadQueue_.try_pop(index)) {
      // A competing header writer may still own this stub. Keep its download queued;
      // return to the event loop instead of waiting for that writer.
      if (!index->hasFlags(BFHeaderDone)) {
        DownloadQueue_.push(index);
        break;
      }
      take(index);
    }
  }

  if (last)
    LastDequeued_[GetWorkerThreadId()] = last;
  return !indexes.empty();
}

intrusive_ptr<BlockSource> BlockSource::next(unsigned threadsNum, bool createNew, bool &newSourceCreated)
{
  return getOrCreateBlockSource(Next_, threadsNum, createNew, newSourceCreated);
}

intrusive_ptr<BlockSource> BlockSourceList::head(unsigned threadsNum, bool createNew, bool &newSourceCreated)
{
  return BlockSource::getOrCreateBlockSource(Head_, threadsNum, createNew, newSourceCreated);
}

void BlockSourceList::releaseBlockSource(BlockSource *source)
{
  // Walkers in getOrCreateBlockSource route around finished sources and advance the head past
  // them themselves, so releasing is reduced to marking: no CAS on Head_ here means no way to
  // lose a concurrently appended source.
  source->HeadersFinished_ = true;
  source->DownloadingFinished_ = true;
}

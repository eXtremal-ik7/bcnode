// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "storage.h"
#include "common/blockDataBase.h"
#include "db/archive.h"
#include <asyncio/asyncio.h>
#include <chrono>

namespace BC {
namespace DB {


Storage::~Storage()
{
  if (Initialized_) {
    deleteUserEvent(NewTaskEvent_);
    deleteUserEvent(TimerEvent_);
    postQuitOperation(Base_);
    Thread_.join();

    assert(Queue_.empty());

    UTXODb_.flush();
    // Quiescent point right after the final flush: the dump stamp matches
    // the database stamp written above
    UTXODb_.saveCache();
    Archive_->flush();
    flush();
  }
}

bool Storage::run(std::function<void()> errorHandler)
{
  ErrorHandler_ = errorHandler;

  Base_ = createAsyncBase(amOSDefault, 1);
  if (!Base_) {
    CLOG_F(ERROR, "Can't create asyncio base for storage");
    return false;
  }

  const unsigned hardwareThreads = std::thread::hardware_concurrency();
  WriteRunner_.start(hardwareThreads > 4 ? hardwareThreads / 4 : 1);
  NewTaskEvent_ = newUserEvent(Base_, 0, newTaskCb, this);
  TimerEvent_ = newUserEvent(Base_, 0, timerCb, this);

  std::thread thread([](asyncBase *base) {
    loguru::set_thread_name("storage");
    asyncLoop(base);
  }, Base_);

  Thread_ = std::move(thread);
  Initialized_ = true;
  userEventStartTimer(TimerEvent_, 10*1000000, 1);
  return true;
}

void Storage::connect(CBlockBatch batch, const CUtxoSegmentRecords &utxoChanges, CParallelRunner &runner)
{
  if (batch.empty())
    return;

  UTXODb_.connectSegment(batch, utxoChanges, runner);
  if (UtxoEvent_)
    userEventActivate(UtxoEvent_);

  // The archive databases get the same unit, the mark on the last block telling the
  // storage thread where it ends
  for (size_t i = 0; i < batch.size(); i++)
    Queue_.emplace(Connect, batch[i].Index, i + 1 == batch.size());
}

void Storage::disconnect(BC::Common::BlockIndex *index,
                         const BC::Proto::CBlock &block,
                         const BC::Proto::CBlockLinkedOutputs &linkedOutputs,
                         const BC::Proto::CBlockValidationData &validationData,
                         BlockInMemoryIndex &blockIndex)
{
  UTXODb_.disconnect(index, block, linkedOutputs, validationData, blockIndex, *BlockDb_);
  if (UtxoEvent_)
    userEventActivate(UtxoEvent_);

  Queue_.emplace(Disconnect, index);
}

void Storage::wakeUp()
{
  if (Initialized_)
    userEventActivate(NewTaskEvent_);
}

void Storage::drain()
{
  Queue_.emplace(Drain, nullptr);
  wakeUp();
  Drained_.acquire();
}

void Storage::onTimer()
{
  // Flush all data to disk if no new block within minute; a full cache is
  // flushed right away - the reindex loader is throttled on it
  auto now = std::chrono::steady_clock::now();
  if (BlockCache.overflow() ||
      std::chrono::duration_cast<std::chrono::seconds>(now - LastFlushTime_).count() >= 60)
    flush();
  userEventStartTimer(TimerEvent_, 10*1000000, 1);
}

// The queue side of one connect: the archive databases take the unit whole, then the
// block data of every block in it goes to disk
void Storage::applyBatch()
{
  if (Batch_.empty())
    return;

  // The archive databases chew the batch on their own threads while this one serializes its
  // block data and puts it on the disk: both only read the batch
  if (!Archive_->submit(Batch_, *BlockIndex_, *BlockDb_))
    ErrorHandler_();

  // A thread strings the blocks it serializes into one stream of its own, emptied when it meets
  // a new batch; the bytes stay put until the loop below has written them
  const uint64_t batchNo = ++BatchNo_;
  BatchLinked_.resize(Batch_.size());
  WriteRunner_.run(Batch_.size(), [this, batchNo](size_t begin, size_t end) {
    static thread_local xmstream stream;
    static thread_local uint64_t streamBatchNo = 0;
    if (streamBatchNo != batchNo) {
      stream.reset();
      streamBatchNo = batchNo;
    }
    for (size_t i = begin; i < end; i++) {
      CLinkedBytes &linked = BatchLinked_[i];
      linked.Stream = &stream;
      linked.Offset = stream.sizeOf();
      linked.Size = 0;
      if (!Batch_[i].Index->indexStored()) {
        // The record as the file holds it: the size ahead of the bytes
        uint32_t size = 0;
        stream.write(&size, sizeof(size));
        BlockDatabase::serializeLinkedOutputs(Batch_[i].Index, stream);
        linked.Size = static_cast<uint32_t>(stream.sizeOf() - linked.Offset);
        size = linked.Size - sizeof(size);
        memcpy(stream.data<uint8_t>() + linked.Offset, &size, sizeof(size));
      }
    }
  }, false, 1);

  // A block that came from the network owes its own bytes to the block files too: such a batch
  // goes block by block
  bool stored = true;
  for (const CBlockRef &ref: Batch_)
    stored &= ref.Index->blockStored();

  bool needFlush = false;
  if (stored) {
    // The records a thread serialized in a row are one piece of its stream: written as they
    // lie, by the pool. A run is cut short enough for a file to end without much unused
    constexpr uint32_t MaxRunSize = 4u << 20;
    BatchRuns_.clear();
    const uint8_t *runEnd = nullptr;
    for (CLinkedBytes &linked: BatchLinked_) {
      if (!linked.Size)
        continue;
      const uint8_t *record = linked.Stream->data<uint8_t>() + linked.Offset;
      if (BatchRuns_.empty() || record != runEnd || BatchRuns_.back().Size + linked.Size > MaxRunSize)
        BatchRuns_.push_back(LinearDataStorage::CRun{record, 0, {}});
      linked.Run = static_cast<uint32_t>(BatchRuns_.size() - 1);
      linked.RunOffset = BatchRuns_.back().Size;
      BatchRuns_.back().Size += linked.Size;
      runEnd = record + linked.Size;
    }

    if (!BatchRuns_.empty() && !BlockDb_->writeLinkedRuns(BatchRuns_.data(), BatchRuns_.size(), &WriteRunner_))
      ErrorHandler_();
    Archive_->wait();
    for (size_t i = 0; i < Batch_.size(); i++) {
      const CLinkedBytes &linked = BatchLinked_[i];
      if (linked.Size) {
        const LinearDataStorage::CRun &run = BatchRuns_[linked.Run];
        if (!BlockDb_->writeBlockIndex(Batch_[i].Index, {run.Position.first, run.Position.second + linked.RunOffset},
                                      linked.Size - static_cast<uint32_t>(sizeof(uint32_t))))
          ErrorHandler_();
      }
      CachedBlocks_.push_back(Batch_[i].Index);
    }
    needFlush = !BatchRuns_.empty();
  } else {
    Archive_->wait();
    for (size_t i = 0; i < Batch_.size(); i++) {
      const CBlockRef &ref = Batch_[i];
      const CLinkedBytes &linked = BatchLinked_[i];
      const uint32_t size = linked.Size ? linked.Size - static_cast<uint32_t>(sizeof(uint32_t)) : 0;
      if (!BlockDb_->writeBlock(ref.Index, &needFlush, linked.Stream->data<uint8_t>() + linked.Offset + sizeof(uint32_t), size))
        ErrorHandler_();
      CachedBlocks_.push_back(ref.Index);
    }
  }

  // The refs point into the objects, so both go together; the cache still holds every block
  // written above, and flush() lets them go on the pool
  Batch_.clear();
  BatchObjects_.clear();
  BatchMemory_ = 0;

  if (needFlush)
    flush();
}

void Storage::onQueuePush()
{
  Task task;
  while (Queue_.try_pop(task)) {
    // Anything that is not a connect ends the batch being collected: the queue is the
    // order the chain moved in
    if (task.Type != Connect) {
      applyBatch();
      bool needFlush = false;
      if (task.Type == Disconnect) {
        intrusive_ptr<BC::Common::CIndexCacheObject> object = objectByIndex(task.Index, *ChainParams_, *BlockDb_);
        assert(object.get());
        Archive_->disconnect(task.Index, *object.get()->block(), object.get()->linkedOutputs(), object.get()->validationDataConst(), *BlockIndex_, *BlockDb_);
      } else if (task.Type == Drain) {
        Drained_.release();
      } else if (task.Type == FinishSync) {
        releaseCompaction();
        if (!Archive_->finishInitialBuild())
          ErrorHandler_();
      } else {
        if (!BlockDb_->writeBlock(task.Index, &needFlush))
          ErrorHandler_();
        CachedBlocks_.push_back(task.Index);
      }

      if (needFlush)
        flush();
      continue;
    }

    intrusive_ptr<BC::Common::CIndexCacheObject> object = objectByIndex(task.Index, *ChainParams_, *BlockDb_);
    assert(object.get());
    Batch_.push_back(CBlockRef{task.Index, object.get()->block(), &object.get()->linkedOutputs(), &object.get()->validationDataConst()});
    BatchObjects_.push_back(object);
    BatchMemory_ += object.get()->blockData().memorySize();

    // Behind, the thread takes the next batch into this one: a batch pays for its syncs whatever
    // its size, and small batches kept it behind. The limit is what one batch may hold of the cache
    if (task.BatchEnd && (Queue_.empty() || BatchMemory_ >= MaxBatchMemory))
      applyBatch();
  }

  // Ran dry mid-batch: the mutator is still pushing, and what is here is a chain
  // position all the same - a prefix of the unit, ending at a block boundary
  applyBatch();

  // A full cache is released only by flush; the throttled loaders wait on it
  if (BlockCache.overflow())
    flush();
}

void Storage::holdCompaction()
{
  CLOG_F(INFO, "Sync started: compaction is held in the archive databases");
  Archive_->setAutoCompaction(false);
}

void Storage::releaseCompaction()
{
  CLOG_F(INFO, "Sync is over: compaction runs again");
  Archive_->setAutoCompaction(true);
}

void Storage::finishSync()
{
  Queue_.emplace(FinishSync, nullptr);
  wakeUp();
}

void Storage::flush()
{
  if (!BlockDb_->flush())
    ErrorHandler_();

  // A block object is a dozen allocations made by the decoding threads: freed here one by one
  // they were a third of this thread's time
  WriteRunner_.run(CachedBlocks_.size(), [this](size_t begin, size_t end) {
    for (size_t i = begin; i < end; i++)
      CachedBlocks_[i]->Serialized.reset();
  }, false, 16);

  CachedBlocks_.clear();
  LastFlushTime_ = std::chrono::steady_clock::now();
}

}
}

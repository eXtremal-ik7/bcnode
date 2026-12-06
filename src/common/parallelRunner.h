// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>
#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

// One pool serving short parallel waves the callers wait for. Several waves run at a time by
// design: the segment preparation and the waves of the connect, and the connect is the
// critical path - hence the priority flag, whoever is free takes its chunks first. The caller
// takes a share of its own wave instead of only waiting for the helpers. Lock-free: a mutex here
// cost 13% of the reindex cycles in convoys on every chunk
class CParallelRunner {
public:
  typedef std::function<void(size_t, size_t)> CRangeProc;

  CParallelRunner() {}
  explicit CParallelRunner(unsigned threadsNum) { start(threadsNum); }
  ~CParallelRunner() { stop(); }

  // lowPriority: the helpers yield the processor to the pools ahead of them on the critical path.
  // Linux alone, where a thread has a priority of its own
  void start(unsigned threadsNum, bool lowPriority = false) {
    Stopped_.store(false, std::memory_order_relaxed);
    for (unsigned i = 0; i < threadsNum; i++)
      Threads_.emplace_back([this, lowPriority]() {
#ifdef __linux__
        if (lowPriority)
          setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), LowPriority);
#else
        (void)lowPriority;
#endif
        worker();
      });
  }

  void stop() {
    if (Threads_.empty())
      return;
    Stopped_.store(true, std::memory_order_seq_cst);
    Gen_.fetch_add(1, std::memory_order_seq_cst);
    Gen_.notify_all();
    for (auto &thread: Threads_)
      thread.join();
    Threads_.clear();
  }

  unsigned threadsNum() const { return static_cast<unsigned>(Threads_.size()) + 1; }

  // Calls proc with disjoint [begin, end) ranges covering [0, count) and returns once every one
  // of them is done. minPerPart is the fewest indices a range takes; 1 when an index is a sizeable
  // task of its own
  void run(size_t count, const CRangeProc &proc, bool priority = false, size_t minPerPart = MinPerPart) {
    if (!count)
      return;

    size_t parts = Threads_.size() + 1;
    if (parts == 1 || count < 2*minPerPart) {
      proc(0, count);
      return;
    }

    // A nested or crowded caller with no slot left does the wave itself
    CSlot *slot = nullptr;
    for (CSlot &candidate: Slots_) {
      bool expected = false;
      if (!candidate.Owned.load(std::memory_order_relaxed) &&
          candidate.Owned.compare_exchange_strong(expected, true, std::memory_order_acquire)) {
        slot = &candidate;
        break;
      }
    }
    if (!slot) {
      proc(0, count);
      return;
    }

    CWave wave;
    wave.Proc = &proc;
    wave.Count = count;
    wave.Chunk = std::max(minPerPart, (count + 2*parts - 1) / (2*parts));
    wave.Chunks = static_cast<uint32_t>((count + wave.Chunk - 1) / wave.Chunk);
    wave.Priority = priority;

    slot->Wave.store(&wave, std::memory_order_seq_cst);
    Gen_.fetch_add(1, std::memory_order_seq_cst);
    Gen_.notify_all();

    // The caller serves its own wave only: it must not disappear into somebody else's work
    consume(wave);
    for (uint32_t done; (done = wave.Done.load(std::memory_order_acquire)) != wave.Chunks;)
      wave.Done.wait(done, std::memory_order_acquire);

    // A helper may hold the wave's address it read before the slot was cleared; the wave lives on
    // this stack frame, so wait for every helper that entered the slot to leave it
    slot->Wave.store(nullptr, std::memory_order_seq_cst);
    for (uint32_t users; (users = slot->Users.load(std::memory_order_seq_cst)) != 0;)
      slot->Users.wait(users, std::memory_order_seq_cst);
    slot->Owned.store(false, std::memory_order_release);
  }

private:
  // Chunks are half a share each, so a helper that wakes late still finds work
  static constexpr size_t MinPerPart = 64;
  static constexpr size_t SlotsNum = 16;
  // What setpriority() is given for a low priority helper: 0 is the default, 19 the lowest
  static constexpr int LowPriority = 10;

  struct CWave {
    const CRangeProc *Proc = nullptr;
    size_t Count = 0;
    size_t Chunk = 0;
    uint32_t Chunks = 0;
    bool Priority = false;
    std::atomic<size_t> Next = 0;
    std::atomic<uint32_t> Done = 0;
  };

  struct alignas(64) CSlot {
    std::atomic<CWave*> Wave = nullptr;
    std::atomic<uint32_t> Users = 0;
    std::atomic<bool> Owned = false;
  };

  // Takes chunks until the wave runs out of them
  static void consume(CWave &wave) {
    for (;;) {
      size_t begin = wave.Next.fetch_add(wave.Chunk, std::memory_order_relaxed);
      if (begin >= wave.Count)
        return;
      (*wave.Proc)(begin, std::min(begin + wave.Chunk, wave.Count));
      if (wave.Done.fetch_add(1, std::memory_order_acq_rel) + 1 == wave.Chunks)
        wave.Done.notify_all();
    }
  }

  // Enters a slot holding a wave with chunks left; a wave on the critical path wins
  bool serveOne(bool priorityOnly) {
    for (CSlot &slot: Slots_) {
      if (!slot.Wave.load(std::memory_order_relaxed))
        continue;
      // seq_cst pairs with the caller's clear-then-check: either it sees this helper or the
      // helper sees the cleared slot
      slot.Users.fetch_add(1, std::memory_order_seq_cst);
      CWave *wave = slot.Wave.load(std::memory_order_seq_cst);
      bool served = false;
      if (wave && (!priorityOnly || wave->Priority) && wave->Next.load(std::memory_order_relaxed) < wave->Count) {
        consume(*wave);
        served = true;
      }
      if (slot.Users.fetch_sub(1, std::memory_order_seq_cst) == 1 && !slot.Wave.load(std::memory_order_seq_cst))
        slot.Users.notify_all();
      if (served)
        return true;
    }
    return false;
  }

  void worker() {
    for (;;) {
      const uint32_t gen = Gen_.load(std::memory_order_seq_cst);
      if (Stopped_.load(std::memory_order_seq_cst))
        return;
      bool served = false;
      while (serveOne(true) || serveOne(false))
        served = true;
      if (!served)
        Gen_.wait(gen, std::memory_order_seq_cst);
    }
  }

private:
  std::vector<std::thread> Threads_;
  std::atomic<bool> Stopped_ = false;
  // Bumped on every new wave and on stop: a helper sleeps on the value it read before looking
  std::atomic<uint32_t> Gen_ = 0;
  CSlot Slots_[SlotsNum];
};

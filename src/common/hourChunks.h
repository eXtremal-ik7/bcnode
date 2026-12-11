// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include <atomic>
#include <memory>
#include <stdint.h>

// Hours in chunks that never move: a reader holds no lock while the one writer appends past what the
// published snapshots hold. Shared by the snapshots, reference counted for intrusive_ptr
template<typename T>
class CHourChunks {
public:
  static constexpr unsigned ChunkLog2 = 12;
  static constexpr uint32_t ChunkSize = 1u << ChunkLog2;
  // 2^20 hours, 119 years after the genesis block
  static constexpr uint32_t ChunksNum = 256;
  static constexpr uint32_t Capacity = ChunkSize * ChunksNum;

  const T &get(uint32_t index) const { return Chunks_[index >> ChunkLog2][index & (ChunkSize - 1)]; }

  // The writer only, at an index no snapshot holds yet
  void set(uint32_t index, const T &hour) {
    std::unique_ptr<T[]> &chunk = Chunks_[index >> ChunkLog2];
    if (!chunk)
      chunk.reset(new T[ChunkSize]);
    chunk[index & (ChunkSize - 1)] = hour;
  }

  uintptr_t ref_fetch_add(uintptr_t count) const { return Refs_.fetch_add(count); }
  uintptr_t ref_fetch_sub(uintptr_t count) const { return Refs_.fetch_sub(count); }

private:
  mutable std::atomic<uintptr_t> Refs_ = 0;
  std::unique_ptr<T[]> Chunks_[ChunksNum];
};

// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "BC/bc.h"
#include "common/blockLayout.h"
#include "common/file.h"
#include <filesystem>
#include <memory>
#include <type_traits>
#include <vector>

class BlockInMemoryIndex;
class CParallelRunner;

// The number of a transaction in txinfo as the databases store it: 38 bits are in use (FilesLimit),
// the two above them are free for the database
#pragma pack(push, 1)
class CTxNum {
public:
  static constexpr unsigned Bits = 38;

  CTxNum() = default;
  explicit CTxNum(uint64_t value) : Low_(static_cast<uint32_t>(value)), High_(static_cast<uint8_t>(value >> 32)) {}
  uint64_t get() const { return Low_ | static_cast<uint64_t>(High_) << 32; }

private:
  uint32_t Low_;
  uint8_t High_;
};
#pragma pack(pop)

static_assert(sizeof(CTxNum) == 5);

// Where one transaction lies: in its block and in the linked outputs record of the block. Written
// to the disk as it is
struct CTxInfo {
  uint32_t Height;
  uint32_t TxIndex;
  CDataSpan32 Tx;
  CDataSpan32 LinkedOutputs;
  BC::Proto::TxHashTy TxId;
};

// The rows of one block: they lie in a run, in transaction order
struct CTxInfoBlock {
  BC::Proto::BlockHashTy Hash;
  uint64_t FirstTxNum;
  uint64_t TxCount;
};

static_assert(sizeof(CTxInfo) == 56 && std::is_standard_layout_v<CTxInfo>);
static_assert(sizeof(CTxInfoBlock) == 48 && std::is_standard_layout_v<CTxInfoBlock>);

// A row for every transaction, by its number. Rows belong to blocks and not to the chain, as the
// linked outputs do: they are only appended, and a reorganization leaves them where they are. So a
// number a database holds always has its row, and readers need no synchronization with the writer
class CTxInfoStorage {
public:
  // Creates the storage or opens it and gives the blocks of the index their numbers back
  bool init(const std::filesystem::path &directory, BlockInMemoryIndex &blockIndex, CParallelRunner &runner);

  // The number the next appended row takes
  uint64_t rowsNum() const { return RowsNum_; }
  // One writer. The rows are on the disk before the records of their blocks, and both before the
  // return: a number goes to a database after that
  bool append(const CTxInfo *rows, size_t rowsNum, const CTxInfoBlock *blocks, size_t blocksNum);
  // Any thread
  bool read(uint64_t firstTxNum, CTxInfo *rows, size_t rowsNum);
  // A hint of a read() to come
  void prefetch(uint64_t firstTxNum, size_t rowsNum);
  // Rows from different places: all that are not in memory are announced to the system before the
  // first of them is read. A number that repeats the one before it is read once
  bool read(const std::vector<uint64_t> &txNums, std::vector<CTxInfo> &rows);

private:
  // A row is found by a shift and a mask; a full file is 940 MB
  static constexpr unsigned FileRowsLog2 = 24;
  static constexpr uint64_t FileRows = 1ull << FileRowsLog2;
  static constexpr uint64_t FilesLimit = 16384;
  static_assert(FileRows * FilesLimit == 1ull << CTxNum::Bits);

  bool readCached(uint64_t txNum, CTxInfo &row);
  std::filesystem::path rowsPath(uint64_t fileNo) const;
  bool loadBlocks(uint64_t storedRows, BlockInMemoryIndex &blockIndex, CParallelRunner &runner);

private:
  std::filesystem::path Directory_;
  std::unique_ptr<FileDescriptor[]> RowsFiles_;
  FileDescriptor BlocksFile_;
  uint64_t RowsNum_ = 0;
  uint64_t BlocksNum_ = 0;
};

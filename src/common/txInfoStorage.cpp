// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "common/txInfoStorage.h"
#include "common/blockDataBase.h"
#include "common/parallelRunner.h"
#include "common/utils.h"
#include "loguru.hpp"
#include <algorithm>
#include <system_error>
#include <vector>

static bool writeWhole(FileDescriptor &file, const void *data, size_t offset, size_t size)
{
  const ssize_t result = file.write(data, offset, size, false);
  return result >= 0 && static_cast<size_t>(result) == size && file.sync();
}

static bool readWhole(FileDescriptor &file, void *data, size_t offset, size_t size)
{
  const ssize_t result = file.read(data, offset, size);
  return result >= 0 && static_cast<size_t>(result) == size;
}

std::filesystem::path CTxInfoStorage::rowsPath(uint64_t fileNo) const
{
  char fileName[64];
  snprintf(fileName, sizeof(fileName), "txinfo%05u.dat", static_cast<unsigned>(fileNo));
  return Directory_ / fileName;
}

bool CTxInfoStorage::init(const std::filesystem::path &directory, BlockInMemoryIndex &blockIndex, CParallelRunner &runner)
{
  Directory_ = directory;
  RowsFiles_.reset(new FileDescriptor[FilesLimit]);

  std::error_code errorCode;
  std::filesystem::create_directories(Directory_, errorCode);
  if (errorCode) {
    LOG_F(ERROR, "Can't create directory %s (%s)", pathToUtf8(Directory_).c_str(), errorCode.message().c_str());
    return false;
  }

  // Rows count up to the first file that is not full
  uint64_t storedRows = 0;
  for (uint64_t fileNo = 0; fileNo < FilesLimit; fileNo++) {
    const std::filesystem::path path = rowsPath(fileNo);
    if (!std::filesystem::exists(path))
      break;
    if (!RowsFiles_[fileNo].open(path)) {
      LOG_F(ERROR, "Can't open %s", pathToUtf8(path).c_str());
      return false;
    }
    const uint64_t rows = std::min<uint64_t>(RowsFiles_[fileNo].size() / sizeof(CTxInfo), FileRows);
    storedRows += rows;
    if (rows < FileRows)
      break;
  }

  const std::filesystem::path blocksPath = Directory_ / "blocks.dat";
  if (!BlocksFile_.open(blocksPath)) {
    LOG_F(ERROR, "Can't open %s", pathToUtf8(blocksPath).c_str());
    return false;
  }
  return loadBlocks(storedRows, blockIndex, runner);
}

bool CTxInfoStorage::loadBlocks(uint64_t storedRows, BlockInMemoryIndex &blockIndex, CParallelRunner &runner)
{
  const uint64_t fileSize = BlocksFile_.size();
  const uint64_t storedBlocks = fileSize / sizeof(CTxInfoBlock);
  constexpr uint64_t PortionBlocks = 1u << 20;
  std::vector<CTxInfoBlock> blocks(std::min(storedBlocks, PortionBlocks));

  bool valid = true;
  while (valid && BlocksNum_ < storedBlocks) {
    size_t count = std::min(storedBlocks - BlocksNum_, PortionBlocks);
    if (!readWhole(BlocksFile_, blocks.data(), BlocksNum_ * sizeof(CTxInfoBlock), count * sizeof(CTxInfoBlock))) {
      LOG_F(ERROR, "Can't read the blocks of txinfo");
      return false;
    }

    // The runs of the blocks follow each other without a gap and all lie in the rows files. What
    // comes after a record that breaks this is as good as not written
    for (size_t i = 0; i < count; i++) {
      const CTxInfoBlock &block = blocks[i];
      if (block.FirstTxNum != RowsNum_ || !block.TxCount || block.TxCount > storedRows - RowsNum_) {
        valid = false;
        count = i;
        break;
      }
      RowsNum_ += block.TxCount;
    }

    // A block numbered twice was lost by the index in between: the later number is the valid one
    runner.run(count, [&blocks, &blockIndex](size_t begin, size_t end) {
      for (size_t i = begin; i < end; i++) {
        BC::Common::BlockIndex *index = blockIndex.indexByHash(blocks[i].Hash);
        if (!index)
          continue;
        uint64_t current = index->FirstTxNum.load(std::memory_order_relaxed);
        while ((current == std::numeric_limits<uint64_t>::max() || current < blocks[i].FirstTxNum) &&
               !index->FirstTxNum.compare_exchange_weak(current, blocks[i].FirstTxNum, std::memory_order_relaxed)) {}
      }
    });
    BlocksNum_ += count;
  }

  if (BlocksNum_ * sizeof(CTxInfoBlock) != fileSize) {
    LOG_F(WARNING, "txinfo: %llu of %llu block records are valid, the rest is dropped",
          static_cast<unsigned long long>(BlocksNum_),
          static_cast<unsigned long long>(storedBlocks));
    if (!BlocksFile_.truncate(BlocksNum_ * sizeof(CTxInfoBlock)) || !BlocksFile_.sync()) {
      LOG_F(ERROR, "Can't truncate the blocks of txinfo");
      return false;
    }
  }

  LOG_F(INFO, "txinfo: %llu transactions of %llu blocks",
        static_cast<unsigned long long>(RowsNum_),
        static_cast<unsigned long long>(BlocksNum_));
  return true;
}

bool CTxInfoStorage::append(const CTxInfo *rows, size_t rowsNum, const CTxInfoBlock *blocks, size_t blocksNum)
{
  uint64_t txNum = RowsNum_;
  const uint64_t end = txNum + rowsNum;
  while (txNum != end) {
    const uint64_t fileNo = txNum >> FileRowsLog2;
    const uint64_t row = txNum & (FileRows - 1);
    const uint64_t count = std::min(end - txNum, FileRows - row);
    if (fileNo >= FilesLimit) {
      LOG_F(ERROR, "txinfo is full");
      return false;
    }
    if ((!RowsFiles_[fileNo].isOpened() && !RowsFiles_[fileNo].open(rowsPath(fileNo))) ||
        !writeWhole(RowsFiles_[fileNo], rows, row * sizeof(CTxInfo), count * sizeof(CTxInfo))) {
      LOG_F(ERROR, "Can't write data to %s", pathToUtf8(rowsPath(fileNo)).c_str());
      return false;
    }
    rows += count;
    txNum += count;
  }

  if (!writeWhole(BlocksFile_, blocks, BlocksNum_ * sizeof(CTxInfoBlock), blocksNum * sizeof(CTxInfoBlock))) {
    LOG_F(ERROR, "Can't write the blocks of txinfo");
    return false;
  }

  RowsNum_ = end;
  BlocksNum_ += blocksNum;
  return true;
}

bool CTxInfoStorage::read(uint64_t firstTxNum, CTxInfo *rows, size_t rowsNum)
{
  while (rowsNum) {
    const uint64_t fileNo = firstTxNum >> FileRowsLog2;
    const uint64_t row = firstTxNum & (FileRows - 1);
    const size_t count = std::min<uint64_t>(rowsNum, FileRows - row);
    if (fileNo >= FilesLimit || !RowsFiles_[fileNo].isOpened() ||
        !readWhole(RowsFiles_[fileNo], rows, row * sizeof(CTxInfo), count * sizeof(CTxInfo))) {
      LOG_F(ERROR, "txinfo: can't read row %llu", static_cast<unsigned long long>(firstTxNum));
      return false;
    }
    rows += count;
    firstTxNum += count;
    rowsNum -= count;
  }
  return true;
}

void CTxInfoStorage::prefetch(uint64_t firstTxNum, size_t rowsNum)
{
  // Rows past the end of the file are left without the hint
  const uint64_t fileNo = firstTxNum >> FileRowsLog2;
  const uint64_t row = firstTxNum & (FileRows - 1);
  if (fileNo < FilesLimit && RowsFiles_[fileNo].isOpened())
    RowsFiles_[fileNo].prefetch(row * sizeof(CTxInfo), std::min<uint64_t>(rowsNum, FileRows - row) * sizeof(CTxInfo));
}

bool CTxInfoStorage::readCached(uint64_t txNum, CTxInfo &row)
{
  const uint64_t fileNo = txNum >> FileRowsLog2;
  return fileNo < FilesLimit && RowsFiles_[fileNo].isOpened() &&
    RowsFiles_[fileNo].readCached(&row, (txNum & (FileRows - 1)) * sizeof(CTxInfo), sizeof(CTxInfo));
}

bool CTxInfoStorage::read(const std::vector<uint64_t> &txNums, std::vector<CTxInfo> &rows)
{
  rows.resize(txNums.size());
  if (txNums.size() == 1)
    return read(txNums[0], &rows[0], 1);

  std::vector<size_t> missing;
  for (size_t i = 0; i < txNums.size(); i++) {
    if ((i && txNums[i] == txNums[i - 1]) || readCached(txNums[i], rows[i]))
      continue;
    prefetch(txNums[i], 1);
    missing.push_back(i);
  }
  for (size_t i: missing) {
    if (!read(txNums[i], &rows[i], 1))
      return false;
  }

  for (size_t i = 1; i < txNums.size(); i++) {
    if (txNums[i] == txNums[i - 1])
      rows[i] = rows[i - 1];
  }
  return true;
}

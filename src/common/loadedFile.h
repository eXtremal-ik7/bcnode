// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "common/file.h"
#include <filesystem>
#include <optional>

// A whole file in memory, by the cheaper of two ways. A file the system holds in its cache is
// used where it lies: no copy, nothing from the disk. One it does not hold is read from the disk
// past that cache: a file read once, in order, gains nothing from the cache, and a map of it
// would come from the disk page by page
class CLoadedFile {
public:
  // False when the file could not be read. What was loaded before is gone either way
  bool load(const std::filesystem::path &path) {
    Data_ = nullptr;
    Size_ = 0;
    Map_.reset();

    std::error_code ec;
    const size_t size = std::filesystem::file_size(path, ec);
    if (ec)
      return false;

    Map_.emplace(path, size);
    if (Map_->cached()) {
      Data_ = Map_->data();
    } else {
      Map_.reset();
      if (!Reader_.read(path, size))
        return false;
      Data_ = Reader_.data();
    }

    Size_ = size;
    return true;
  }

  const uint8_t *data() const { return Data_; }
  size_t size() const { return Size_; }

private:
  std::optional<CFileMap> Map_;
  // Its buffer is kept between files: the next one of about the same size asks for no memory
  CFileReader Reader_;
  const uint8_t *Data_ = nullptr;
  size_t Size_ = 0;
};

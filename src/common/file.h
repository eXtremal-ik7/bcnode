// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include <filesystem>
#include <stddef.h>
#include <stdint.h>
#ifdef WIN32
typedef void* HANDLE;
#if defined(_MSC_VER)
#include <BaseTsd.h>
typedef SSIZE_T ssize_t;
#endif
#endif

class FileDescriptor {
public:
  FileDescriptor();
  bool open(const std::filesystem::path &path);
  void close();
  size_t size();
  ssize_t read(void *data, size_t offset, size_t size);
  // sync false leaves the data to a later sync(): a batch written in pieces syncs once
  ssize_t write(const void *data, size_t offset, size_t size, bool sync = true);
  bool sync();
  bool truncate(size_t size);

  bool isOpened();
private:
#ifndef _WIN32
  int Fd_;
#else
  static thread_local HANDLE Event_;
  HANDLE Fd_;
  HANDLE event();
#endif
};

// A file mapped for reading: the bytes are taken where the page cache holds them, without the
// copy a read makes. data() is null when the file could not be mapped
class CFileMap {
public:
  CFileMap(const std::filesystem::path &path, size_t size);
  ~CFileMap();
  CFileMap(const CFileMap&) = delete;
  CFileMap &operator=(const CFileMap&) = delete;
  const uint8_t *data() const { return Data_; }

private:
  const uint8_t *Data_ = nullptr;
  size_t Size_ = 0;
};

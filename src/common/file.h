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
  // The bytes if the system holds all of them in memory; false when they are to come from the disk,
  // and always where there is no such way to ask
  bool readCached(void *data, size_t offset, size_t size);
  // A hint to the system that the bytes are about to be read; does nothing where there is none
  void prefetch(size_t offset, size_t size);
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

// A file mapped for reading: the bytes are taken where the cache of the system holds them,
// without the copy a read makes. data() is null when the file could not be mapped
class CFileMap {
public:
  CFileMap(const std::filesystem::path &path, size_t size);
  ~CFileMap();
  CFileMap(const CFileMap&) = delete;
  CFileMap &operator=(const CFileMap&) = delete;
  const uint8_t *data() const { return Data_; }
  // The system holds the whole file in memory: reading the map takes nothing from the disk
  bool cached() const;

private:
  const uint8_t *Data_ = nullptr;
  size_t Size_ = 0;
};

// A whole file read from the disk, past the cache of the system where the file system allows
// it. A file read once, in order, gains nothing from that cache and only pushes other pages out
// of it; a map of such a file would take it from the disk page by page. The buffer is kept
// between files: the next one of about the same size asks the system for no memory
class CFileReader {
public:
  CFileReader() = default;
  ~CFileReader();
  CFileReader(const CFileReader&) = delete;
  CFileReader &operator=(const CFileReader&) = delete;
  // False when the file could not be read whole
  bool read(const std::filesystem::path &path, size_t size);
  const uint8_t *data() const { return Data_; }

private:
  // A read past the cache goes by whole blocks: the address, the offset, the size of a request
  static constexpr size_t BlockSize = 4096;
  // Room for size bytes in whole blocks; what the buffer held is gone
  size_t reserve(size_t size);

  uint8_t *Data_ = nullptr;
  size_t Capacity_ = 0;
};

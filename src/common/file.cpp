// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "file.h"
#include <algorithm>
#include <new>
#include <vector>

#ifndef _WIN32 // POSIX implementation
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

static_assert(sizeof(off_t) == 8, "off_t is 32 bit");

FileDescriptor::FileDescriptor()
{
  Fd_ = -1;
}

bool FileDescriptor::open(const std::filesystem::path &path)
{
  if (Fd_ > 0)
    ::close(Fd_);
  Fd_ = ::open(path.c_str(), O_CREAT | O_RDWR, S_IRUSR | S_IWUSR);
  return Fd_ > 0;
}

void FileDescriptor::close()
{
  ::close(Fd_);
  Fd_ = -1;
}

size_t FileDescriptor::size()
{
  struct stat st;
  fstat(Fd_, &st);
  return st.st_size;
}

ssize_t FileDescriptor::read(void *data, size_t offset, size_t size)
{
  uint8_t *ptr = static_cast<uint8_t*>(data);
  size_t remaining = size;
  ssize_t pread64ReturnValue;
  while ( (pread64ReturnValue = pread(Fd_, ptr, remaining, offset)) > 0) {
    remaining -= pread64ReturnValue;
    ptr += pread64ReturnValue;
    offset += pread64ReturnValue;
    if (remaining == 0)
      return ptr - static_cast<uint8_t*>(data);
  }

  return pread64ReturnValue == 0 ? ptr - static_cast<uint8_t*>(data) : -1;
}

bool FileDescriptor::readCached([[maybe_unused]] void *data, [[maybe_unused]] size_t offset, [[maybe_unused]] size_t size)
{
#ifdef RWF_NOWAIT
  const iovec request = {data, size};
  const ssize_t result = preadv2(Fd_, &request, 1, offset, RWF_NOWAIT);
  return result >= 0 && static_cast<size_t>(result) == size;
#else
  return false;
#endif
}

void FileDescriptor::prefetch([[maybe_unused]] size_t offset, [[maybe_unused]] size_t size)
{
#ifdef POSIX_FADV_WILLNEED
  posix_fadvise(Fd_, offset, size, POSIX_FADV_WILLNEED);
#endif
}

ssize_t FileDescriptor::write(const void *data, size_t offset, size_t size, bool sync)
{
  const uint8_t *ptr = static_cast<const uint8_t*>(data);
  size_t remaining = size;
  ssize_t pread64ReturnValue;
  while ( (pread64ReturnValue = pwrite(Fd_, ptr, remaining, offset)) > 0) {
    remaining -= pread64ReturnValue;
    ptr += pread64ReturnValue;
    offset += pread64ReturnValue;
    if (remaining == 0) {
      if (sync)
        fsync(Fd_);
      return ptr - static_cast<const uint8_t*>(data);
    }
  }

  if (sync)
    fsync(Fd_);
  return pread64ReturnValue == 0 ? ptr - static_cast<const uint8_t*>(data) : -1;
}

bool FileDescriptor::sync()
{
  return fsync(Fd_) == 0;
}

bool FileDescriptor::truncate(size_t size)
{
  return ftruncate(Fd_, size) == 0;
}

bool FileDescriptor::isOpened()
{
  return Fd_ > 0;
}

// The file through one way of opening it. The last request runs past the end of the file and
// comes back short
static bool readWhole(const std::filesystem::path &path, int flags, uint8_t *data, size_t size, size_t requestsSize)
{
  const int fd = ::open(path.c_str(), flags);
  if (fd < 0)
    return false;
#ifdef F_NOCACHE
  fcntl(fd, F_NOCACHE, 1);
#endif
  size_t offset = 0;
  while (offset < size) {
    const ssize_t result = pread(fd, data + offset, requestsSize - offset, offset);
    if (result <= 0)
      break;
    offset += result;
  }
  ::close(fd);
  return offset >= size;
}

bool CFileReader::read(const std::filesystem::path &path, size_t size)
{
  const size_t requestsSize = reserve(size);
#ifdef O_DIRECT
  // Not every file system reads past the cache
  if (readWhole(path, O_RDONLY | O_DIRECT, Data_, size, requestsSize))
    return true;
#endif
  return readWhole(path, O_RDONLY, Data_, size, requestsSize);
}

CFileMap::CFileMap(const std::filesystem::path &path, size_t size)
{
  if (!size)
    return;
  int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return;
  void *data = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
  ::close(fd);
  if (data == MAP_FAILED)
    return;
  Data_ = static_cast<const uint8_t*>(data);
  Size_ = size;
}

CFileMap::~CFileMap()
{
  if (Data_)
    munmap(const_cast<uint8_t*>(Data_), Size_);
}

bool CFileMap::cached() const
{
  if (!Data_)
    return false;
  const size_t pageSize = sysconf(_SC_PAGESIZE);
  // A byte per page, the low bit set for a page in memory
#ifdef __APPLE__
  std::vector<char> pages((Size_ + pageSize - 1) / pageSize);
#else
  std::vector<unsigned char> pages((Size_ + pageSize - 1) / pageSize);
#endif
  if (mincore(const_cast<uint8_t*>(Data_), Size_, pages.data()) != 0)
    return false;
  return std::all_of(pages.begin(), pages.end(), [](auto page) { return page & 1; });
}

#else // Win32 implementation

#include <Windows.h>

thread_local HANDLE FileDescriptor::Event_ = INVALID_HANDLE_VALUE;

HANDLE FileDescriptor::event()
{
  if (Event_ == INVALID_HANDLE_VALUE)
    Event_ = CreateEvent(NULL, FALSE, FALSE, NULL);
  return Event_;
}

FileDescriptor::FileDescriptor()
{
  Fd_ = INVALID_HANDLE_VALUE;
}

bool FileDescriptor::open(const std::filesystem::path& path)
{
  Fd_ = CreateFileW(path.wstring().c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, NULL);
  return isOpened();
}

void FileDescriptor::close()
{
  CloseHandle(Fd_);
}

uint64_t FileDescriptor::size()
{
  DWORD fileSizeHigh = 0;
  DWORD fileSizeLow = GetFileSize(Fd_, &fileSizeHigh);
  return (static_cast<uint64_t>(fileSizeHigh) << 32) | fileSizeLow;
}

ssize_t FileDescriptor::read(void *data, size_t offset, size_t size)
{
  size_t remaining = size;
  while (remaining) {
    BOOL result;
    size_t currentReadSize = std::min(remaining, static_cast<size_t>(std::numeric_limits<DWORD>::max()));

    OVERLAPPED ov = { 0 };
    ov.hEvent = event();
    ov.Offset = static_cast<DWORD>(offset);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    result = ReadFile(Fd_, data, static_cast<DWORD>(currentReadSize), NULL, &ov);
    if (result == FALSE && GetLastError() != ERROR_IO_PENDING)
      return -1;

    DWORD bytesTransferred = 0;
    result = GetOverlappedResult(Fd_, &ov, &bytesTransferred, TRUE);

    remaining -= bytesTransferred;
    offset += bytesTransferred;

    if (result == FALSE)
      return -1;
    if (bytesTransferred != currentReadSize)
      break;
  }

  return size - remaining;
}

bool FileDescriptor::readCached(void*, size_t, size_t)
{
  return false;
}

void FileDescriptor::prefetch(size_t, size_t)
{
}

// write() does not sync here, so there is nothing a later sync() owes
bool FileDescriptor::sync()
{
  return true;
}

ssize_t FileDescriptor::write(const void *data, size_t offset, size_t size, bool)
{
  size_t remaining = size;
  while (remaining) {
    BOOL result;
    size_t currentReadSize = std::min(remaining, static_cast<size_t>(std::numeric_limits<DWORD>::max()));

    OVERLAPPED ov = { 0 };
    ov.hEvent = event();
    ov.Offset = static_cast<DWORD>(offset);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    result = WriteFile(Fd_, data, static_cast<DWORD>(currentReadSize), NULL, &ov);
    if (result == FALSE && GetLastError() != ERROR_IO_PENDING)
      return -1;

    DWORD bytesTransferred = 0;
    result = GetOverlappedResult(Fd_, &ov, &bytesTransferred, TRUE);

    remaining -= bytesTransferred;
    offset += bytesTransferred;

    if (result == FALSE)
      return -1;
    if (bytesTransferred != currentReadSize)
      break;
  }

  return size - remaining;
}

bool FileDescriptor::truncate(size_t size)
{
  LONG hiWord = size >> 32;
  SetFilePointer(Fd_, static_cast<LONG>(size), &hiWord, FILE_BEGIN);
  return SetEndOfFile(Fd_);
}

bool FileDescriptor::isOpened()
{
  return Fd_ != INVALID_HANDLE_VALUE;
}

CFileMap::CFileMap(const std::filesystem::path &path, size_t size)
{
  if (!size)
    return;
  // Shared for writing too: the block storage may hold the same file open
  HANDLE file = CreateFileW(path.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (file == INVALID_HANDLE_VALUE)
    return;
  // The view keeps the mapping alive and the mapping keeps the file: both handles end here
  HANDLE mapping = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
  CloseHandle(file);
  if (!mapping)
    return;
  void *data = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, size);
  CloseHandle(mapping);
  if (!data)
    return;
  Data_ = static_cast<const uint8_t*>(data);
  Size_ = size;
}

CFileMap::~CFileMap()
{
  if (Data_)
    UnmapViewOfFile(Data_);
}

// The system does not tell what its cache holds: a file is taken as it always was here
bool CFileMap::cached() const
{
  return Data_ != nullptr;
}

bool CFileReader::read(const std::filesystem::path &path, size_t size)
{
  const size_t requestsSize = reserve(size);
  // Shared for writing too: the block storage may hold the same file open
  HANDLE file = CreateFileW(path.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                            FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
  if (file == INVALID_HANDLE_VALUE)
    return false;

  // The last request runs past the end of the file and comes back short
  constexpr size_t MaxRequest = 64u << 20;
  size_t offset = 0;
  while (offset < size) {
    const DWORD request = static_cast<DWORD>(requestsSize - offset < MaxRequest ? requestsSize - offset : MaxRequest);
    DWORD done = 0;
    if (!ReadFile(file, Data_ + offset, request, &done, NULL) || !done)
      break;
    offset += done;
  }
  CloseHandle(file);
  return offset >= size;
}
#endif

CFileReader::~CFileReader()
{
  ::operator delete(Data_, std::align_val_t(BlockSize));
}

size_t CFileReader::reserve(size_t size)
{
  const size_t blocksSize = (size + BlockSize - 1) / BlockSize * BlockSize;
  if (Capacity_ < blocksSize) {
    ::operator delete(Data_, std::align_val_t(BlockSize));
    Data_ = static_cast<uint8_t*>(::operator new(blocksSize, std::align_val_t(BlockSize)));
    Capacity_ = blocksSize;
  }
  return blocksSize;
}

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "kv/status.h"

namespace kv {

// An open file. All engine I/O goes through File and Env so that tests can
// substitute a filesystem that injects errors and simulates power loss.
class File {
 public:
  virtual ~File() = default;

  // Appends all of `data`, or returns an error. After an error, any prefix of
  // `data` may have been written.
  virtual Status Append(std::string_view data) = 0;

  // Reads up to `n` bytes. `*bytes_read` is less than `n` only at end of file.
  virtual Status ReadAt(uint64_t offset, size_t n, char* out, size_t* bytes_read) const = 0;

  virtual Status Truncate(uint64_t size) = 0;
  virtual Status SyncData() = 0;  // fdatasync: contents and size
  virtual Status Sync() = 0;      // fsync: contents and all metadata
  virtual Status Size(uint64_t* size) const = 0;
};

// Holds an exclusive lock until destroyed.
class FileLock {
 public:
  virtual ~FileLock() = default;
};

class Env {
 public:
  enum class OpenMode {
    kCreate,     // read-write; creates the file, or empties an existing one
    kReadWrite,  // read-write; the file must exist
    kReadOnly,   // the file must exist
  };

  virtual ~Env() = default;

  virtual Status OpenFile(const std::string& path, OpenMode mode, std::unique_ptr<File>* out) = 0;
  virtual Status FileExists(const std::string& path, bool* exists) = 0;
  virtual Status ListDir(const std::string& path, std::vector<std::string>* names) = 0;
  virtual Status CreateDir(const std::string& path) = 0;
  virtual Status SyncDir(const std::string& path) = 0;
  virtual Status Rename(const std::string& from, const std::string& to) = 0;
  virtual Status Remove(const std::string& path) = 0;

  // Returns Busy if the lock is already held, by this process or another.
  virtual Status LockFile(const std::string& path, std::unique_ptr<FileLock>* out) = 0;

  // Monotonic clock.
  virtual std::chrono::nanoseconds Now() = 0;

  // The real filesystem. Never destroyed.
  static Env* Default();
};

}  // namespace kv

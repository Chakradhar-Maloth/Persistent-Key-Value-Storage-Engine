#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "kv/options.h"
#include "kv/status.h"

namespace kv {

inline constexpr size_t kMaxKeySize = 64u << 10;    // 64 KiB
inline constexpr size_t kMaxValueSize = 16u << 20;  // 16 MiB

struct Stats {
  uint64_t live_keys = 0;
  uint64_t segments = 0;    // including the active one
  uint64_t disk_bytes = 0;  // all segments, including headers
  uint64_t live_bytes = 0;  // records reachable through the index
  uint64_t next_seq = 0;

  // What the last Open found.
  uint64_t recovered_records = 0;
  uint64_t dropped_tail_bytes = 0;
  uint64_t removed_orphans = 0;

  uint64_t rotations = 0;
  uint64_t compactions = 0;
  // An automatic compaction that fails harmlessly does not fail the write that
  // triggered it. Its error is reported here instead.
  Status last_auto_compaction;
};

// An embedded, crash-safe key-value store. Not thread-safe: callers must
// serialise access to a DB object. Only one DB may have a path open at a time.
//
// A write is acknowledged when its call returns Ok. If a write returns IOError
// its outcome is unknown until the database is reopened. After an error that
// leaves the on-disk state uncertain, writes return ReadOnly; reads continue.
class DB {
 public:
  static Status Open(const std::string& path, const Options& options, std::unique_ptr<DB>* out);

  ~DB();  // closes the database, ignoring errors; call Close to see them
  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;

  Status Put(std::string_view key, std::string_view value);
  Status Get(std::string_view key, std::string* value) const;
  Status Delete(std::string_view key);  // Ok if the key does not exist

  // Makes every acknowledged write durable.
  Status Sync();

  // Rewrites all data, keeping only the newest value of each live key.
  Status Compact();

  // Syncs and releases everything. Later calls on this object fail.
  Status Close();

  Stats GetStats() const;

 private:
  class Impl;
  explicit DB(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace kv

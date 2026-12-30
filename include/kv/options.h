#pragma once

#include <chrono>
#include <cstdint>

namespace kv {

class Env;

enum class SyncMode {
  kAlways,    // sync before every write is acknowledged
  kInterval,  // sync at most once per sync_interval; recent writes can be lost
              // on power failure, but not when only the process crashes
};

struct Options {
  SyncMode sync_mode = SyncMode::kAlways;

  // kInterval only. Checked during writes; there is no background thread.
  std::chrono::milliseconds sync_interval{100};

  // Target size of a segment file. A single record larger than this is stored
  // in a segment of its own.
  uint64_t segment_size = 64ull << 20;

  // Compact after a rotation once this fraction of sealed bytes is dead.
  // Must be in (0, 1].
  double compaction_garbage_ratio = 0.5;
  bool auto_compact = true;

  // If false, Open returns NotFound when there is no database at the path.
  bool create_if_missing = true;

  // Filesystem to use. nullptr means Env::Default().
  Env* env = nullptr;
};

}  // namespace kv

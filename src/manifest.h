#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "kv/options.h"
#include "kv/status.h"

namespace kv {

struct ManifestSegment {
  uint64_t id = 0;
  bool sealed = false;
  uint64_t size = 0;  // exact file size; sealed segments only

  bool operator==(const ManifestSegment&) const = default;
};

// The authoritative list of live segments, oldest data first, active last.
struct Manifest {
  SyncMode sync_mode = SyncMode::kAlways;
  uint64_t next_segment_id = 1;
  uint64_t next_seq = 1;
  std::vector<ManifestSegment> segments;

  bool operator==(const Manifest&) const = default;
};

std::string EncodeManifest(const Manifest& manifest);
Status DecodeManifest(std::string_view text, Manifest* out);

}  // namespace kv

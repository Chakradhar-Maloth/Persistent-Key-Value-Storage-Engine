#include "manifest.h"

#include <charconv>
#include <cstdio>
#include <set>

#include "crc32c.h"
#include "segment.h"

namespace kv {
namespace {

// Consumes `prefix` from the front of `*in`.
bool Take(std::string_view* in, std::string_view prefix) {
  if (!in->starts_with(prefix)) return false;
  in->remove_prefix(prefix.size());
  return true;
}

bool TakeNumber(std::string_view* in, uint64_t* out) {
  const auto [end, ec] = std::from_chars(in->data(), in->data() + in->size(), *out);
  if (ec != std::errc()) return false;
  in->remove_prefix(static_cast<size_t>(end - in->data()));
  return true;
}

bool ParseBody(std::string_view in, Manifest* m) {
  if (!Take(&in, "KVMANIFEST 1\nsync_mode ")) return false;
  if (Take(&in, "always\n")) {
    m->sync_mode = SyncMode::kAlways;
  } else if (Take(&in, "interval\n")) {
    m->sync_mode = SyncMode::kInterval;
  } else {
    return false;
  }
  if (!Take(&in, "next_segment_id ") || !TakeNumber(&in, &m->next_segment_id)) return false;
  if (!Take(&in, "\nnext_seq ") || !TakeNumber(&in, &m->next_seq) || !Take(&in, "\n")) return false;

  std::set<uint64_t> ids;
  while (!in.empty()) {
    if (!m->segments.empty() && !m->segments.back().sealed) return false;  // active must be last
    ManifestSegment seg;
    if (!Take(&in, "segment ") || !TakeNumber(&in, &seg.id)) return false;
    if (Take(&in, " sealed ")) {
      seg.sealed = true;
      if (!TakeNumber(&in, &seg.size) || seg.size < kSegmentHeaderSize) return false;
    } else if (!Take(&in, " active")) {
      return false;
    }
    if (!Take(&in, "\n")) return false;
    if (seg.id >= m->next_segment_id || !ids.insert(seg.id).second) return false;
    m->segments.push_back(seg);
  }
  return !m->segments.empty() && !m->segments.back().sealed;
}

}  // namespace

std::string EncodeManifest(const Manifest& m) {
  std::string out = "KVMANIFEST 1\n";
  out += m.sync_mode == SyncMode::kAlways ? "sync_mode always\n" : "sync_mode interval\n";
  out += "next_segment_id " + std::to_string(m.next_segment_id) + "\n";
  out += "next_seq " + std::to_string(m.next_seq) + "\n";
  for (const ManifestSegment& seg : m.segments) {
    out += "segment " + std::to_string(seg.id);
    out += seg.sealed ? " sealed " + std::to_string(seg.size) + "\n" : " active\n";
  }
  char crc[24];
  std::snprintf(crc, sizeof(crc), "crc32c %08x\n", Crc32c(out));
  return out + crc;
}

Status DecodeManifest(std::string_view text, Manifest* out) {
  constexpr size_t kCrcLineSize = 16;  // "crc32c xxxxxxxx\n"
  if (text.size() < kCrcLineSize) return Status::Corruption("MANIFEST: too short");
  const std::string_view body = text.substr(0, text.size() - kCrcLineSize);
  char crc[24];
  std::snprintf(crc, sizeof(crc), "crc32c %08x\n", Crc32c(body));
  if (text.substr(body.size()) != crc) return Status::Corruption("MANIFEST: checksum mismatch");
  Manifest m;
  if (!ParseBody(body, &m)) return Status::Corruption("MANIFEST: malformed or unsupported version");
  *out = std::move(m);
  return Status::Ok();
}

}  // namespace kv

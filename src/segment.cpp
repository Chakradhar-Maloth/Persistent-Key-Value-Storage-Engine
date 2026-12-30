#include "segment.h"

#include <algorithm>
#include <charconv>
#include <cstring>

#include "coding.h"
#include "crc32c.h"

namespace kv {
namespace {

constexpr char kMagic[] = "KVSEGMNT";
constexpr uint32_t kFormatVersion = 1;
constexpr size_t kWindowSize = 256u << 10;

}  // namespace

std::string EncodeSegmentHeader(uint64_t id) {
  std::string h(kSegmentHeaderSize, '\0');
  std::memcpy(h.data(), kMagic, 8);
  EncodeU32(h.data() + 8, kFormatVersion);
  EncodeU64(h.data() + 16, id);
  EncodeU32(h.data() + 28, Crc32c(std::string_view(h).substr(0, 28)));
  return h;
}

Status CheckSegmentHeader(const File& file, uint64_t id) {
  char buf[kSegmentHeaderSize];
  size_t n = 0;
  if (Status s = file.ReadAt(0, sizeof(buf), buf, &n); !s.ok()) return s;
  const std::string name = SegmentFileName(id);
  if (n != sizeof(buf)) return Status::Corruption(name + ": incomplete segment header");
  if (std::memcmp(buf, kMagic, 8) != 0) return Status::Corruption(name + ": not a segment file");
  if (DecodeU32(buf + 28) != Crc32c({buf, 28})) {
    return Status::Corruption(name + ": segment header checksum mismatch");
  }
  if (std::string_view(buf, sizeof(buf)) != EncodeSegmentHeader(id)) {
    return Status::Corruption(name + ": unsupported version or wrong segment id");
  }
  return Status::Ok();
}

std::string SegmentFileName(uint64_t id) {
  std::string digits = std::to_string(id);
  if (digits.size() < 6) digits.insert(0, 6 - digits.size(), '0');
  return digits + ".seg";
}

bool ParseSegmentFileName(std::string_view name, uint64_t* id) {
  if (!name.ends_with(".seg")) return false;
  const auto [end, ec] = std::from_chars(name.data(), name.data() + name.size() - 4, *id);
  // Comparing with the canonical name rejects variants such as "1.seg".
  return ec == std::errc() && name == SegmentFileName(*id);
}

bool SegmentScanner::Fetch(uint64_t offset, size_t n, std::string_view* out) {
  if (offset < window_start_ || offset + n > window_start_ + window_.size()) {
    const size_t want =
        static_cast<size_t>(std::min<uint64_t>(std::max(n, kWindowSize), end_ - offset));
    window_.resize(want);
    window_start_ = offset;
    size_t got = 0;
    status_ = file_.ReadAt(offset, want, window_.data(), &got);
    if (status_.ok() && got != want) status_ = Status::IOError("segment shrank while being read");
    if (!status_.ok()) {
      window_.clear();
      return false;
    }
  }
  *out = std::string_view(window_).substr(static_cast<size_t>(offset - window_start_), n);
  return true;
}

SegmentScanner::Result SegmentScanner::ReadRecordAt(uint64_t offset) {
  if (end_ - offset < kRecordHeaderSize) return Result::kInvalid;
  std::string_view bytes;
  if (!Fetch(offset, kRecordHeaderSize, &bytes)) return Result::kError;
  // The size is checked against both the limits and the file before anything
  // is allocated for it.
  if (!DecodeRecordHeader(bytes.data(), &header_)) return Result::kInvalid;
  if (header_.record_size() > end_ - offset) return Result::kInvalid;
  if (!Fetch(offset, header_.record_size(), &bytes)) return Result::kError;
  if (!VerifyRecord(bytes)) return Result::kInvalid;
  record_ = bytes;
  return Result::kRecord;
}

SegmentScanner::Result SegmentScanner::Next() {
  offset_ += record_.size();
  record_ = {};
  if (offset_ == end_) return Result::kEnd;
  return ReadRecordAt(offset_);
}

Status SegmentScanner::FindLaterRecord(uint64_t min_seq, bool* found) {
  *found = false;
  for (uint64_t at = offset_ + 1; at < end_ && end_ - at >= kRecordHeaderSize; ++at) {
    const Result r = ReadRecordAt(at);
    if (r == Result::kError) return status_;
    if (r == Result::kRecord && header_.seq > min_seq) {
      *found = true;
      break;
    }
  }
  return Status::Ok();
}

}  // namespace kv

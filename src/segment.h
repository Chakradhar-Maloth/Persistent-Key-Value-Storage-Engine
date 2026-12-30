#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "kv/env.h"
#include "record.h"

namespace kv {

inline constexpr size_t kSegmentHeaderSize = 32;

std::string EncodeSegmentHeader(uint64_t id);
Status CheckSegmentHeader(const File& file, uint64_t id);

std::string SegmentFileName(uint64_t id);
bool ParseSegmentFileName(std::string_view name, uint64_t* id);

// Reads records in order from a segment through a sliding window.
class SegmentScanner {
 public:
  enum class Result {
    kRecord,   // a valid record is available
    kEnd,      // reached the end exactly
    kInvalid,  // the bytes at offset() are not a complete, valid record
    kError,    // reading failed; see status()
  };

  // Scans [offset, end). `file` must outlive the scanner.
  SegmentScanner(const File& file, uint64_t offset, uint64_t end)
      : file_(file), offset_(offset), end_(end) {}

  // Advances past the current record, if any, and reads the next one.
  Result Next();

  // Valid after kRecord, until the next call.
  const RecordHeader& header() const { return header_; }
  std::string_view record() const { return record_; }
  std::string_view key() const { return record_.substr(kRecordHeaderSize, header_.key_len); }

  // Start of the current record, or of the invalid bytes.
  uint64_t offset() const { return offset_; }
  const Status& status() const { return status_; }

  // After kInvalid: looks at every later byte offset for a valid record whose
  // sequence number exceeds `min_seq`. Ends the scan.
  Status FindLaterRecord(uint64_t min_seq, bool* found);

 private:
  Result ReadRecordAt(uint64_t offset);
  // Points `*out` at bytes [offset, offset + n), which must lie before end_.
  bool Fetch(uint64_t offset, size_t n, std::string_view* out);

  const File& file_;
  uint64_t offset_;
  const uint64_t end_;
  RecordHeader header_;
  std::string_view record_;
  Status status_;
  std::string window_;
  uint64_t window_start_ = 0;
};

}  // namespace kv

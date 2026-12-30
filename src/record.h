#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace kv {

// Layout: crc u32 | type u8 | reserved u8[3] | seq u64 | key_len u32 |
// value_len u32 | key | value. The crc covers everything after itself.
inline constexpr size_t kRecordHeaderSize = 24;

enum class RecordType : uint8_t { kPut = 1, kTombstone = 2 };

struct RecordHeader {
  uint32_t crc = 0;
  RecordType type = RecordType::kPut;
  uint64_t seq = 0;
  uint32_t key_len = 0;
  uint32_t value_len = 0;

  size_t record_size() const { return kRecordHeaderSize + key_len + value_len; }
};

// Appends one encoded record to `*out`.
void EncodeRecord(RecordType type, uint64_t seq, std::string_view key, std::string_view value,
                  std::string* out);

// Decodes kRecordHeaderSize bytes. Returns false if any field is impossible, so
// record_size() of an accepted header is always safe to allocate. Does not
// check the crc.
bool DecodeRecordHeader(const char* data, RecordHeader* out);

// Checks the crc of a complete encoded record.
bool VerifyRecord(std::string_view record);

}  // namespace kv

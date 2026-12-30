#include "record.h"

#include "coding.h"
#include "crc32c.h"
#include "kv/db.h"

namespace kv {

void EncodeRecord(RecordType type, uint64_t seq, std::string_view key, std::string_view value,
                  std::string* out) {
  const size_t start = out->size();
  char header[kRecordHeaderSize] = {};
  header[4] = static_cast<char>(type);
  EncodeU64(header + 8, seq);
  EncodeU32(header + 16, static_cast<uint32_t>(key.size()));
  EncodeU32(header + 20, static_cast<uint32_t>(value.size()));
  out->append(header, sizeof(header));
  out->append(key);
  out->append(value);
  EncodeU32(out->data() + start, Crc32c(std::string_view(*out).substr(start + 4)));
}

bool DecodeRecordHeader(const char* data, RecordHeader* out) {
  const auto type = static_cast<unsigned char>(data[4]);
  if (type != 1 && type != 2) return false;
  if (data[5] != 0 || data[6] != 0 || data[7] != 0) return false;
  out->crc = DecodeU32(data);
  out->type = static_cast<RecordType>(type);
  out->seq = DecodeU64(data + 8);
  out->key_len = DecodeU32(data + 16);
  out->value_len = DecodeU32(data + 20);
  if (out->seq == 0) return false;
  if (out->key_len == 0 || out->key_len > kMaxKeySize) return false;
  if (out->value_len > kMaxValueSize) return false;
  if (out->type == RecordType::kTombstone && out->value_len != 0) return false;
  return true;
}

bool VerifyRecord(std::string_view record) {
  return record.size() >= kRecordHeaderSize && DecodeU32(record.data()) == Crc32c(record.substr(4));
}

}  // namespace kv

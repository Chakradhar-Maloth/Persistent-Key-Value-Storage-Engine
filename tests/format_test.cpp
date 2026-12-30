// Fixes the on-disk format byte for byte.
#include "coding.h"
#include "crc32c.h"
#include "manifest.h"
#include "record.h"
#include "segment.h"
#include "test_util.h"

namespace kv::test {
namespace {

std::string FromHex(std::string_view hex) {
  std::string out;
  for (size_t i = 0; i + 1 < hex.size(); i += 3) {
    out += static_cast<char>(std::stoi(std::string(hex.substr(i, 2)), nullptr, 16));
  }
  return out;
}

TEST(Crc32c, KnownValues) {
  EXPECT_EQ(Crc32c(""), 0u);
  EXPECT_EQ(Crc32c("123456789"), 0xE3069283u);
  EXPECT_EQ(Crc32c(std::string(32, '\0')), 0x8A9136AAu);  // RFC 3720, B.4
  EXPECT_EQ(Crc32c(std::string(32, '\xff')), 0x62A8AB43u);
}

TEST(Crc32c, HardwareAndPortableVersionsAgree) {
  std::mt19937 rng(1);
  std::string data;
  for (int i = 0; i < 300; ++i) {
    ASSERT_EQ(Crc32c(data), Crc32cPortable(data)) << i;
    data += static_cast<char>(rng());
  }
}

TEST(Record, PutMatchesDesignDocument) {
  std::string out;
  EncodeRecord(RecordType::kPut, 1, "user:101", "Chakradhar", &out);
  EXPECT_EQ(out, FromHex("3d c2 1d c2 01 00 00 00 01 00 00 00 00 00 00 00 "
                         "08 00 00 00 0a 00 00 00 75 73 65 72 3a 31 30 31 "
                         "43 68 61 6b 72 61 64 68 61 72"));
}

TEST(Record, TombstoneMatchesDesignDocument) {
  std::string out;
  EncodeRecord(RecordType::kTombstone, 2, "user:101", "", &out);
  EXPECT_EQ(out, FromHex("2c 71 b2 12 02 00 00 00 02 00 00 00 00 00 00 00 "
                         "08 00 00 00 00 00 00 00 75 73 65 72 3a 31 30 31"));
}

TEST(Record, RoundTrip) {
  std::string out;
  EncodeRecord(RecordType::kPut, 0x0102030405060708, "k", std::string("\0v\n", 3), &out);
  RecordHeader h;
  ASSERT_TRUE(DecodeRecordHeader(out.data(), &h));
  EXPECT_TRUE(VerifyRecord(out));
  EXPECT_EQ(h.seq, 0x0102030405060708u);
  EXPECT_EQ(h.record_size(), out.size());
}

TEST(Record, RejectsImpossibleHeaders) {
  std::string good;
  EncodeRecord(RecordType::kPut, 1, "key", "value", &good);
  RecordHeader h;
  const auto rejected = [&](size_t offset, uint32_t value) {
    std::string bad = good;
    EncodeU32(bad.data() + offset, value);
    return !DecodeRecordHeader(bad.data(), &h);
  };
  EXPECT_TRUE(rejected(4, 0));      // type 0
  EXPECT_TRUE(rejected(4, 3));      // unknown type
  EXPECT_TRUE(rejected(4, 0x101));  // reserved byte set
  EXPECT_TRUE(rejected(4, 2));      // tombstone with a value
  EXPECT_TRUE(rejected(8, 0));      // sequence number 0
  EXPECT_TRUE(rejected(16, 0));     // empty key
  EXPECT_TRUE(rejected(16, kMaxKeySize + 1));
  EXPECT_TRUE(rejected(20, kMaxValueSize + 1));
  EXPECT_FALSE(DecodeRecordHeader(std::string(kRecordHeaderSize, '\0').data(), &h));
}

TEST(Record, ChecksumDetectsEveryFlippedBit) {
  std::string record;
  EncodeRecord(RecordType::kPut, 7, "key", "value", &record);
  for (size_t bit = 0; bit < record.size() * 8; ++bit) {
    record[bit / 8] ^= static_cast<char>(1 << (bit % 8));
    EXPECT_FALSE(VerifyRecord(record)) << bit;
    record[bit / 8] ^= static_cast<char>(1 << (bit % 8));
  }
}

TEST(SegmentHeader, MatchesDesignDocument) {
  EXPECT_EQ(EncodeSegmentHeader(1), FromHex("4b 56 53 45 47 4d 4e 54 01 00 00 00 00 00 00 00 "
                                            "01 00 00 00 00 00 00 00 00 00 00 00 c6 a9 53 c0"));
}

TEST(SegmentFileName, RoundTripAndRejection) {
  EXPECT_EQ(SegmentFileName(7), "000007.seg");
  EXPECT_EQ(SegmentFileName(12345678), "12345678.seg");
  uint64_t id = 0;
  EXPECT_TRUE(ParseSegmentFileName("000007.seg", &id));
  EXPECT_EQ(id, 7u);
  for (const char* name : {"7.seg", "0000007.seg", "00000x.seg", "000007.seg.bak", ".seg", "LOCK",
                           "99999999999999999999999.seg"}) {
    EXPECT_FALSE(ParseSegmentFileName(name, &id)) << name;
  }
}

const Manifest kExample{.sync_mode = SyncMode::kAlways,
                        .next_segment_id = 8,
                        .next_seq = 1042,
                        .segments = {{7, true, 41943040}, {6, false, 0}}};

TEST(ManifestFormat, MatchesDesignDocument) {
  EXPECT_EQ(EncodeManifest(kExample),
            "KVMANIFEST 1\nsync_mode always\nnext_segment_id 8\nnext_seq 1042\n"
            "segment 7 sealed 41943040\nsegment 6 active\ncrc32c 29372889\n");
}

TEST(ManifestFormat, RoundTrip) {
  Manifest m;
  ASSERT_OK(DecodeManifest(EncodeManifest(kExample), &m));
  EXPECT_EQ(m, kExample);
}

TEST(ManifestFormat, RejectsAnyChangeOrTruncation) {
  const std::string text = EncodeManifest(kExample);
  Manifest m;
  for (size_t i = 0; i < text.size(); ++i) {
    std::string bad = text;
    bad[i] ^= 1;
    EXPECT_FALSE(DecodeManifest(bad, &m).ok()) << i;
    EXPECT_FALSE(DecodeManifest(text.substr(0, i), &m).ok()) << i;
  }
}

TEST(ManifestFormat, RejectsInconsistentSegments) {
  const auto decodes = [](std::vector<ManifestSegment> segments) {
    Manifest m = kExample;
    m.segments = std::move(segments);
    return DecodeManifest(EncodeManifest(m), &m).ok();
  };
  EXPECT_TRUE(decodes({{6, false, 0}}));
  EXPECT_FALSE(decodes({}));
  EXPECT_FALSE(decodes({{6, true, 100}}));                 // no active segment
  EXPECT_FALSE(decodes({{5, false, 0}, {6, false, 0}}));   // two active segments
  EXPECT_FALSE(decodes({{6, true, 100}, {6, false, 0}}));  // duplicate id
  EXPECT_FALSE(decodes({{8, false, 0}}));                  // id not yet allocated
  EXPECT_FALSE(decodes({{5, true, 10}, {6, false, 0}}));   // smaller than a header
}

}  // namespace
}  // namespace kv::test

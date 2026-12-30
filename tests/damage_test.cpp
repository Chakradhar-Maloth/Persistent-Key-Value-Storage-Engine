// Damaged files: truncated tails, flipped bytes, missing pieces.
#include "record.h"
#include "test_util.h"

namespace kv::test {
namespace {

using Code = Status::Code;
constexpr uint64_t kKeys = 4;

class DamageTest : public ::testing::TestWithParam<SyncMode> {
 protected:
  void SetUp() override {
    options_.sync_mode = GetParam();
    options_.auto_compact = false;
  }
  Status Open() {
    db_.reset();
    return DB::Open(dir_.db(), options_, &db_);
  }
  Model State() {
    Model m;
    EXPECT_OK(Dump(*db_, kKeys, &m));
    return m;
  }
  std::string File(const std::string& name) const { return dir_.db() + "/" + name; }

  TempDir dir_;
  Options options_;
  std::unique_ptr<DB> db_;
};

INSTANTIATE_TEST_SUITE_P(Modes, DamageTest,
                         ::testing::Values(SyncMode::kAlways, SyncMode::kInterval),
                         [](const auto& param_info) {
                           return param_info.param == SyncMode::kAlways ? "Always" : "Interval";
                         });

TEST_P(DamageTest, LastRecordCutAtEveryByte) {
  ASSERT_OK(Open());
  ASSERT_OK(db_->Put("key0", "first"));
  ASSERT_OK(db_->Put("key1", "second"));
  const Model before = State();
  const uint64_t keep = db_->GetStats().disk_bytes;
  ASSERT_OK(db_->Put("key0", "replacement"));
  ASSERT_OK(db_->Close());
  const std::string full = ReadFile(File("000001.seg"));

  for (uint64_t size = keep; size < full.size(); ++size) {
    SCOPED_TRACE(size);
    WriteFile(File("000001.seg"), full.substr(0, size));
    ASSERT_OK(Open());
    EXPECT_EQ(State(), before);
    EXPECT_EQ(db_->GetStats().dropped_tail_bytes, size - keep);
    // New writes must work on top of the repaired file.
    ASSERT_OK(db_->Put("key2", "after"));
    ASSERT_OK(Open());
    EXPECT_EQ(State().at("key2"), "after");
    EXPECT_EQ(db_->GetStats().dropped_tail_bytes, 0u);
    ASSERT_OK(db_->Close());
  }
}

TEST_P(DamageTest, TailOfZerosIsDropped) {
  ASSERT_OK(Open());
  ASSERT_OK(db_->Put("key0", "value"));
  const Model before = State();
  ASSERT_OK(db_->Close());
  WriteFile(File("000001.seg"), ReadFile(File("000001.seg")) + std::string(4096, '\0'));
  ASSERT_OK(Open());
  EXPECT_EQ(State(), before);
  EXPECT_EQ(db_->GetStats().dropped_tail_bytes, 4096u);
}

TEST_P(DamageTest, DamageInTheMiddleOfTheActiveSegment) {
  ASSERT_OK(Open());
  ASSERT_OK(db_->Put("key0", "first"));
  const uint64_t second = db_->GetStats().disk_bytes;
  ASSERT_OK(db_->Put("key1", "second"));
  ASSERT_OK(db_->Put("key2", "third"));
  ASSERT_OK(db_->Close());
  std::string data = ReadFile(File("000001.seg"));
  data[second + kRecordHeaderSize] ^= 1;
  WriteFile(File("000001.seg"), data);

  if (GetParam() == SyncMode::kAlways) {
    // Every record had been synced, so this cannot be an interrupted write.
    EXPECT_EQ(Open().code(), Code::kCorruption);
    EXPECT_EQ(ReadFile(File("000001.seg")), data) << "the evidence must not be modified";
  } else {
    ASSERT_OK(Open());
    EXPECT_EQ(State(), (Model{{"key0", "first"}}));
  }
}

// Flips every byte of every file in turn. The database must refuse to open or
// return correct data. The one exception is the final record of the active
// segment, where damage looks the same as an interrupted write.
TEST_P(DamageTest, EveryByteOfEveryFileFlipped) {
  options_.segment_size = 150;
  ASSERT_OK(Open());
  std::vector<Model> history{{}};
  const std::vector<Op> ops = GenerateOps(5, 24, kKeys, 30);
  for (const Op& op : ops) {
    if (op.type == Op::kCompact) continue;
    const uint64_t seq = db_->GetStats().next_seq;
    ASSERT_OK(ApplyToDb(op, db_.get()));
    if (db_->GetStats().next_seq != seq) history.push_back(State());
  }
  const uint64_t sealed = db_->GetStats().segments - 1;
  ASSERT_GE(sealed, 2u);
  ASSERT_OK(db_->Close());

  std::map<std::string, std::string> files;
  for (const auto& entry : std::filesystem::directory_iterator(dir_.db())) {
    files[entry.path().filename()] = ReadFile(entry.path());
  }
  size_t refused = 0;
  size_t opened = 0;
  for (const auto& [name, data] : files) {
    for (size_t i = 0; i < data.size(); ++i) {
      SCOPED_TRACE(name + " byte " + std::to_string(i));
      std::string bad = data;
      bad[i] ^= 0x41;
      WriteFile(File(name), bad);
      const Status s = Open();
      if (s.ok()) {
        ++opened;
        const Model state = State();
        if (GetParam() == SyncMode::kAlways) {
          EXPECT_TRUE(state == history.back() || state == history[history.size() - 2]);
        } else {
          EXPECT_NE(std::find(history.begin(), history.end(), state), history.end());
        }
      } else {
        ++refused;
        EXPECT_EQ(s.code(), Code::kCorruption) << s.ToString();
      }
      db_.reset();
      for (const auto& [n, original] : files) WriteFile(File(n), original);
    }
  }
  EXPECT_GT(refused, 0u);
  EXPECT_GT(opened, 0u);
}

TEST_P(DamageTest, DamageWhileOpenIsReportedByGet) {
  ASSERT_OK(Open());
  ASSERT_OK(db_->Put("key0", "value"));
  std::fstream f(File("000001.seg"), std::ios::in | std::ios::out | std::ios::binary);
  f.seekp(32 + 24 + 4);
  f.put('X');
  f.close();
  std::string value;
  EXPECT_EQ(db_->Get("key0", &value).code(), Code::kCorruption);
}

TEST_P(DamageTest, MissingOrShortenedFiles) {
  options_.segment_size = 100;
  ASSERT_OK(Open());
  for (uint64_t i = 0; i < 4; ++i) ASSERT_OK(db_->Put(KeyName(i), std::string(40, 'v')));
  ASSERT_OK(db_->Close());
  const std::string manifest = ReadFile(File("MANIFEST"));
  const std::string segment = ReadFile(File("000001.seg"));

  std::filesystem::remove(File("MANIFEST"));
  EXPECT_EQ(Open().code(), Code::kCorruption);
  WriteFile(File("MANIFEST"), manifest);

  // A sealed segment cut exactly between records is still noticed.
  WriteFile(File("000001.seg"), segment.substr(0, 32));
  EXPECT_EQ(Open().code(), Code::kCorruption);

  std::filesystem::remove(File("000001.seg"));
  EXPECT_EQ(Open().code(), Code::kCorruption);

  WriteFile(File("000001.seg"), segment);
  ASSERT_OK(Open());
  EXPECT_EQ(State().size(), 4u);
}

TEST_P(DamageTest, CompactionStopsAtDamageAndKeepsTheOldFiles) {
  options_.segment_size = 100;
  ASSERT_OK(Open());
  for (uint64_t i = 0; i < 4; ++i) ASSERT_OK(db_->Put(KeyName(i), std::string(40, 'v')));
  std::string segment = ReadFile(File("000002.seg"));
  segment.back() ^= 1;
  std::fstream f(File("000002.seg"), std::ios::in | std::ios::out | std::ios::binary);
  f << segment;
  f.close();

  EXPECT_EQ(db_->Compact().code(), Code::kCorruption);
  std::string value;
  EXPECT_OK(db_->Get("key0", &value));
  EXPECT_EQ(db_->Get("key1", &value).code(), Code::kCorruption);
  EXPECT_OK(db_->Put("key1", "rewritten"));  // the engine is still usable
  EXPECT_TRUE(std::filesystem::exists(File("000001.seg")));
}

}  // namespace
}  // namespace kv::test

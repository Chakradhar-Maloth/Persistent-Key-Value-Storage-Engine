// Behaviour of the public API, mostly on the real filesystem.
#include "kv/env.h"
#include "sim_env.h"
#include "test_util.h"

namespace kv::test {
namespace {

using Code = Status::Code;

class DbTest : public ::testing::Test {
 protected:
  void Open() { ASSERT_OK(DB::Open(dir_.db(), options_, &db_)); }
  void Reopen() {
    ASSERT_OK(db_->Close());
    db_.reset();
    Open();
  }
  std::string Get(const std::string& key) {
    std::string value;
    const Status s = db_->Get(key, &value);
    return s.ok() ? value : s.ToString();
  }

  TempDir dir_;
  Options options_;
  std::unique_ptr<DB> db_;
};

TEST_F(DbTest, PutGetOverwriteDelete) {
  Open();
  EXPECT_EQ(Get("user:101"), "NotFound");
  EXPECT_OK(db_->Put("user:101", "Chakradhar"));
  EXPECT_EQ(Get("user:101"), "Chakradhar");
  EXPECT_OK(db_->Put("user:101", "new"));
  EXPECT_EQ(Get("user:101"), "new");
  EXPECT_OK(db_->Delete("user:101"));
  EXPECT_EQ(Get("user:101"), "NotFound");
}

TEST_F(DbTest, StateSurvivesReopen) {
  Open();
  EXPECT_OK(db_->Put("a", "1"));
  EXPECT_OK(db_->Put("b", "2"));
  EXPECT_OK(db_->Put("a", "3"));
  EXPECT_OK(db_->Delete("b"));
  Reopen();
  EXPECT_EQ(Get("a"), "3");
  EXPECT_EQ(Get("b"), "NotFound");
  EXPECT_EQ(db_->GetStats().recovered_records, 4u);
  EXPECT_EQ(db_->GetStats().next_seq, 5u);
}

TEST_F(DbTest, ArbitraryBytesAndEmptyValues) {
  Open();
  const std::string key("\0k\n\xff", 4);
  const std::string value("\0\0v", 3);
  EXPECT_OK(db_->Put(key, value));
  EXPECT_OK(db_->Put("empty", ""));
  Reopen();
  EXPECT_EQ(Get(key), value);
  EXPECT_EQ(Get("empty"), "");
}

TEST_F(DbTest, SizeLimits) {
  Open();
  const std::string max_key(kMaxKeySize, 'k');
  const std::string max_value(kMaxValueSize, 'v');
  EXPECT_OK(db_->Put(max_key, max_value));
  EXPECT_EQ(db_->Put("", "v").code(), Code::kInvalidArgument);
  EXPECT_EQ(db_->Put(max_key + "k", "v").code(), Code::kInvalidArgument);
  EXPECT_EQ(db_->Put("k", max_value + "v").code(), Code::kInvalidArgument);
  Reopen();
  EXPECT_EQ(Get(max_key), max_value);
  EXPECT_EQ(db_->GetStats().live_keys, 1u);
}

TEST_F(DbTest, DeletingAMissingKeyWritesNothing) {
  Open();
  const uint64_t before = db_->GetStats().disk_bytes;
  EXPECT_OK(db_->Delete("missing"));
  EXPECT_EQ(db_->GetStats().disk_bytes, before);
}

TEST_F(DbTest, InvalidOptions) {
  const auto code = [&](Options o) { return DB::Open(dir_.db(), o, &db_).code(); };
  EXPECT_EQ(code({.segment_size = 32}), Code::kInvalidArgument);
  EXPECT_EQ(code({.compaction_garbage_ratio = 0}), Code::kInvalidArgument);
  EXPECT_EQ(code({.compaction_garbage_ratio = 1.1}), Code::kInvalidArgument);
  EXPECT_EQ(code({.sync_interval = std::chrono::milliseconds(-1)}), Code::kInvalidArgument);
  EXPECT_EQ(DB::Open("", {}, &db_).code(), Code::kInvalidArgument);
}

TEST_F(DbTest, CreateIfMissing) {
  options_.create_if_missing = false;
  EXPECT_TRUE(DB::Open(dir_.db(), options_, &db_).IsNotFound());
  EXPECT_FALSE(std::filesystem::exists(dir_.db()));
  options_.create_if_missing = true;
  Open();
  options_.create_if_missing = false;
  Reopen();
}

TEST_F(DbTest, SecondOpenIsBusy) {
  Open();
  std::unique_ptr<DB> second;
  EXPECT_EQ(DB::Open(dir_.db(), options_, &second).code(), Code::kBusy);
  ASSERT_OK(db_->Close());
  EXPECT_OK(DB::Open(dir_.db() + "/", options_, &second));
}

TEST_F(DbTest, UseAfterClose) {
  Open();
  EXPECT_OK(db_->Put("k", "v"));
  EXPECT_OK(db_->Close());
  EXPECT_OK(db_->Close());
  std::string value;
  EXPECT_EQ(db_->Put("k", "v").code(), Code::kInvalidArgument);
  EXPECT_EQ(db_->Get("k", &value).code(), Code::kInvalidArgument);
  EXPECT_EQ(db_->Delete("k").code(), Code::kInvalidArgument);
  EXPECT_EQ(db_->Sync().code(), Code::kInvalidArgument);
  EXPECT_EQ(db_->Compact().code(), Code::kInvalidArgument);
}

TEST_F(DbTest, SyncModeCanChangeBetweenOpens) {
  Open();
  EXPECT_OK(db_->Put("a", "1"));
  options_.sync_mode = SyncMode::kInterval;
  Reopen();
  EXPECT_NE(ReadFile(dir_.db() + "/MANIFEST").find("sync_mode interval"), std::string::npos);
  EXPECT_OK(db_->Put("b", "2"));
  options_.sync_mode = SyncMode::kAlways;
  Reopen();
  EXPECT_NE(ReadFile(dir_.db() + "/MANIFEST").find("sync_mode always"), std::string::npos);
  EXPECT_EQ(Get("a"), "1");
  EXPECT_EQ(Get("b"), "2");
}

TEST_F(DbTest, RotationKeepsEverythingReadable) {
  options_.segment_size = 200;
  options_.auto_compact = false;
  Open();
  for (int i = 0; i < 50; ++i) EXPECT_OK(db_->Put(KeyName(i), std::to_string(i)));
  EXPECT_GT(db_->GetStats().segments, 5u);
  Reopen();
  for (int i = 0; i < 50; ++i) EXPECT_EQ(Get(KeyName(i)), std::to_string(i));
}

TEST_F(DbTest, RecordLargerThanASegment) {
  options_.segment_size = 100;
  Open();
  const std::string big(5000, 'x');
  EXPECT_OK(db_->Put("a", big));
  EXPECT_OK(db_->Put("b", "small"));
  EXPECT_OK(db_->Compact());
  Reopen();
  EXPECT_EQ(Get("a"), big);
  EXPECT_EQ(Get("b"), "small");
}

TEST_F(DbTest, CompactionReclaimsSpace) {
  options_.auto_compact = false;
  Open();
  for (int i = 0; i < 100; ++i) EXPECT_OK(db_->Put("k", std::string(1000, 'a')));
  EXPECT_OK(db_->Put("gone", "x"));
  EXPECT_OK(db_->Delete("gone"));
  EXPECT_OK(db_->Compact());
  const Stats s = db_->GetStats();
  EXPECT_EQ(s.segments, 2u);
  EXPECT_EQ(s.live_bytes, 24u + 1 + 1000);
  EXPECT_EQ(s.disk_bytes, s.live_bytes + 2 * 32);
  Reopen();
  EXPECT_EQ(Get("k"), std::string(1000, 'a'));
  EXPECT_EQ(Get("gone"), "NotFound");
}

TEST_F(DbTest, CompactingToNothingKeepsSequenceNumbers) {
  Open();
  EXPECT_OK(db_->Put("k", "v"));
  EXPECT_OK(db_->Delete("k"));
  EXPECT_OK(db_->Compact());
  EXPECT_EQ(db_->GetStats().segments, 1u);
  Reopen();
  EXPECT_EQ(db_->GetStats().live_keys, 0u);
  EXPECT_EQ(db_->GetStats().next_seq, 3u);
}

TEST_F(DbTest, DeletedKeyDoesNotReturnAfterCompaction) {
  options_.segment_size = 100;
  options_.auto_compact = false;
  Open();
  EXPECT_OK(db_->Put("k", "old"));
  for (int i = 0; i < 10; ++i) EXPECT_OK(db_->Put(KeyName(i), "filler"));
  EXPECT_OK(db_->Delete("k"));
  EXPECT_OK(db_->Compact());
  EXPECT_OK(db_->Compact());
  Reopen();
  EXPECT_EQ(Get("k"), "NotFound");
}

TEST_F(DbTest, AutomaticCompactionBoundsDiskUse) {
  options_.segment_size = 4096;
  options_.sync_mode = SyncMode::kInterval;
  Open();
  for (int i = 0; i < 5000; ++i) EXPECT_OK(db_->Put(KeyName(i % 10), std::string(100, 'v')));
  EXPECT_GT(db_->GetStats().compactions, 10u);
  EXPECT_LT(db_->GetStats().disk_bytes, 5 * options_.segment_size);
}

TEST_F(DbTest, OrphanFilesAreRemovedAndOthersLeftAlone) {
  Open();
  EXPECT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->Close());
  WriteFile(dir_.db() + "/000099.seg", "left over from a compaction");
  WriteFile(dir_.db() + "/MANIFEST.tmp", "partial");
  WriteFile(dir_.db() + "/notes.txt", "mine");
  Open();
  EXPECT_EQ(db_->GetStats().removed_orphans, 2u);
  EXPECT_FALSE(std::filesystem::exists(dir_.db() + "/000099.seg"));
  EXPECT_TRUE(std::filesystem::exists(dir_.db() + "/notes.txt"));
  EXPECT_EQ(Get("k"), "v");
}

// Long random runs with reopens, compared with std::map after every step.
class ModelTest : public ::testing::TestWithParam<SyncMode> {};

TEST_P(ModelTest, MatchesReferenceModel) {
  constexpr uint64_t kKeys = 20;
  for (uint64_t seed = 1; seed <= 10; ++seed) {
    SCOPED_TRACE("seed=" + std::to_string(seed));
    TempDir dir;
    Options options;
    options.sync_mode = GetParam();
    options.segment_size = 2000;
    std::unique_ptr<DB> db;
    ASSERT_OK(DB::Open(dir.db(), options, &db));
    Model model;
    std::mt19937_64 rng(seed);
    for (const Op& op : GenerateOps(seed, 1000, kKeys, 200)) {
      ASSERT_OK(ApplyToDb(op, db.get()));
      ApplyToModel(op, &model);
      if (rng() % 50 == 0) {
        db.reset();
        ASSERT_OK(DB::Open(dir.db(), options, &db));
      }
      Model seen;
      ASSERT_OK(Dump(*db, kKeys, &seen));
      ASSERT_EQ(seen, model);
    }
    EXPECT_GT(db->GetStats().next_seq, 500u);
  }
}

INSTANTIATE_TEST_SUITE_P(Modes, ModelTest,
                         ::testing::Values(SyncMode::kAlways, SyncMode::kInterval),
                         [](const auto& param_info) {
                           return param_info.param == SyncMode::kAlways ? "Always" : "Interval";
                         });

TEST(FailedState, WritesStopAndReadsContinue) {
  SimEnv env(1);
  Options options;
  options.env = &env;
  std::unique_ptr<DB> db;
  ASSERT_OK(DB::Open("/db", options, &db));
  ASSERT_OK(db->Put("k", "v1"));
  env.FailCall(env.calls() + 2);  // the sync that follows the append
  EXPECT_EQ(db->Put("k", "v2").code(), Code::kIOError);
  EXPECT_EQ(db->Put("k", "v3").code(), Code::kReadOnly);
  EXPECT_EQ(db->Delete("k").code(), Code::kReadOnly);
  EXPECT_EQ(db->Sync().code(), Code::kReadOnly);
  EXPECT_EQ(db->Compact().code(), Code::kReadOnly);
  std::string value;
  ASSERT_OK(db->Get("k", &value));
  EXPECT_EQ(value, "v1");
  EXPECT_EQ(db->Close().code(), Code::kIOError);  // reports the original error
}

}  // namespace
}  // namespace kv::test

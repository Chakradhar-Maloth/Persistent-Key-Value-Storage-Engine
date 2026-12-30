// Crashes and I/O errors at every filesystem call, on a simulated filesystem.
#include <memory>
#include <set>

#include "crash_checker.h"
#include "sim_env.h"
#include "test_util.h"

namespace kv::test {
namespace {

// Seeds are divided between shards so that ctest can run them in parallel.
constexpr uint64_t kShards = 4;

struct Param {
  SyncMode mode;
  bool power_loss;
  uint64_t shard;
};

std::vector<Param> AllParams() {
  std::vector<Param> params;
  for (SyncMode mode : {SyncMode::kAlways, SyncMode::kInterval}) {
    for (bool power_loss : {true, false}) {
      for (uint64_t shard = 1; shard <= kShards; ++shard)
        params.push_back({mode, power_loss, shard});
    }
  }
  return params;
}

class CrashTest : public ::testing::TestWithParam<Param> {};

TEST_P(CrashTest, EveryCallInTheWorkload) {
  uint64_t cases = 0;
  for (uint64_t seed = GetParam().shard; seed <= 20; seed += kShards) {
    const uint64_t calls = CountCalls(seed, GetParam().mode);
    for (uint64_t at = 0; at <= calls; ++at) {
      const CrashCase c{.seed = seed,
                        .mode = GetParam().mode,
                        .power_loss = GetParam().power_loss,
                        .crash_at = at};
      ASSERT_EQ(RunCrashCase(c), "") << c.ToString();
      ++cases;
    }
  }
  std::cout << "crash cases: " << cases << "\n";
}

TEST_P(CrashTest, CrashAgainDuringRecovery) {
  uint64_t cases = 0;
  for (uint64_t seed = GetParam().shard; seed <= 4; seed += kShards) {
    const uint64_t calls = CountCalls(seed, GetParam().mode);
    for (uint64_t at = 1; at <= calls; ++at) {
      for (uint64_t recovery = 1; recovery <= 8; ++recovery) {
        const CrashCase c{.seed = seed,
                          .mode = GetParam().mode,
                          .power_loss = GetParam().power_loss,
                          .crash_at = at,
                          .recovery_crash = recovery};
        ASSERT_EQ(RunCrashCase(c), "") << c.ToString();
        ++cases;
      }
    }
  }
  std::cout << "crash cases: " << cases << "\n";
}

TEST_P(CrashTest, NothingIsLostAfterClose) {
  for (uint64_t seed = GetParam().shard; seed <= 200; seed += kShards) {
    const CrashCase c{.seed = seed,
                      .mode = GetParam().mode,
                      .power_loss = GetParam().power_loss,
                      .close_first = true};
    ASSERT_EQ(RunCrashCase(c), "") << c.ToString();
  }
}

INSTANTIATE_TEST_SUITE_P(
    Modes, CrashTest, ::testing::ValuesIn(AllParams()), [](const auto& param_info) {
      return std::string(param_info.param.mode == SyncMode::kAlways ? "Always" : "Interval") +
             (param_info.param.power_loss ? "PowerLoss" : "ProcessKill") + "Shard" +
             std::to_string(param_info.param.shard);
    });

// One filesystem call fails, and the program carries on. Reads must stay
// correct, and after power loss each key must hold its last acknowledged value
// or one whose write returned an error after that.
class IoErrorTest : public ::testing::TestWithParam<uint64_t> {};

TEST_P(IoErrorTest, EveryCallInTheWorkload) {
  constexpr uint64_t kKeys = 6;
  uint64_t read_only_runs = 0;
  uint64_t recovered_runs = 0;
  for (uint64_t seed = GetParam(); seed <= 20; seed += kShards) {
    const std::vector<Op> ops = GenerateOps(seed, 60, kKeys, 700);
    for (uint64_t at = 1;; ++at) {
      SCOPED_TRACE("seed=" + std::to_string(seed) + " fail_at=" + std::to_string(at));
      SimEnv env(seed * 1000003 + at);
      Options options;
      options.env = &env;
      options.segment_size = 1500;
      env.FailCall(at);

      constexpr char kAbsent[] = "<absent>";
      std::map<std::string, std::set<std::string>> allowed;
      for (uint64_t i = 0; i < kKeys; ++i) allowed[KeyName(i)] = {kAbsent};
      Model acked;
      std::unique_ptr<DB> db;
      if (DB::Open("/db", options, &db).ok()) {
        bool read_only = false;
        for (const Op& op : ops) {
          const Status s = ApplyToDb(op, db.get());
          const std::string value = op.type == Op::kPut ? op.value : kAbsent;
          if (s.ok()) {
            ASSERT_FALSE(read_only && op.type == Op::kPut) << "write accepted after a failure";
            ApplyToModel(op, &acked);
            if (!op.key.empty()) allowed[op.key] = {value};
          } else if (s.code() == Status::Code::kReadOnly) {
            read_only = true;
          } else {
            ASSERT_EQ(s.code(), Status::Code::kIOError) << s.ToString();
            if (!op.key.empty()) allowed[op.key].insert(value);
          }
          Model seen;
          ASSERT_OK(Dump(*db, kKeys, &seen));
          ASSERT_EQ(seen, acked);
        }
        if (env.fault_fired()) ++(read_only ? read_only_runs : recovered_runs);
      }
      db.reset();
      const bool done = !env.fault_fired();
      env.PowerLoss();
      ASSERT_OK(DB::Open("/db", options, &db));
      Model state;
      ASSERT_OK(Dump(*db, kKeys, &state));
      for (const auto& [key, values] : allowed) {
        const auto it = state.find(key);
        ASSERT_TRUE(values.contains(it == state.end() ? kAbsent : it->second)) << key;
      }
      if (done) break;
    }
  }
  // Make sure both kinds of error handling were exercised.
  EXPECT_GT(read_only_runs, 0u);
  EXPECT_GT(recovered_runs, 0u);
  std::cout << "became read-only: " << read_only_runs << ", carried on: " << recovered_runs << "\n";
}

INSTANTIATE_TEST_SUITE_P(Shards, IoErrorTest, ::testing::Range<uint64_t>(1, kShards + 1));

}  // namespace
}  // namespace kv::test

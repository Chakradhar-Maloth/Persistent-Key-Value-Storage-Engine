// Tests the crash tests. Each sync in the engine is disabled in turn, and the
// crash checker must find a violation. If it does not, either the sync is
// unnecessary or the checker has a blind spot.
#include <string>

#include "crash_checker.h"
#include "sync_point.h"
#include "test_util.h"

namespace kv::test {
namespace {

// Returns a description of the first violation found, or "".
std::string FindViolation(uint64_t seeds) {
  for (uint64_t seed = 1; seed <= seeds; ++seed) {
    for (SyncMode mode : {SyncMode::kAlways, SyncMode::kInterval}) {
      for (bool power_loss : {true, false}) {
        CrashCase c{.seed = seed, .mode = mode, .power_loss = power_loss, .close_first = true};
        if (std::string e = RunCrashCase(c); !e.empty()) return c.ToString() + ": " + e;
        c.close_first = false;
        const uint64_t calls = CountCalls(seed, mode);
        for (c.crash_at = 0; c.crash_at <= calls; ++c.crash_at) {
          if (std::string e = RunCrashCase(c); !e.empty()) return c.ToString() + ": " + e;
        }
      }
    }
  }
  return "";
}

class MutationTest : public ::testing::TestWithParam<std::string_view> {
 protected:
  void TearDown() override { internal::skipped_sync_point = {}; }
};

TEST_P(MutationTest, MissingSyncIsDetected) {
  internal::skipped_sync_point = GetParam();
  const std::string violation = FindViolation(40);
  EXPECT_NE(violation, "") << "no crash case fails without this sync";
  std::cout << violation << "\n";
}

INSTANTIATE_TEST_SUITE_P(SyncPoints, MutationTest, ::testing::ValuesIn(internal::kSyncPoints),
                         [](const auto& param_info) {
                           std::string name(param_info.param);
                           for (char& c : name) {
                             if (c == '.') c = '_';
                           }
                           return name;
                         });

TEST(MutationBaseline, UnmodifiedEnginePasses) { EXPECT_EQ(FindViolation(3), ""); }

}  // namespace
}  // namespace kv::test

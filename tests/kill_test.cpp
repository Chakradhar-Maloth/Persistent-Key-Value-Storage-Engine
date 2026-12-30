// Kills a real process with SIGKILL while it writes to the real filesystem.
// This checks behaviour when a process dies. It says nothing about power loss,
// because the page cache survives; crash_test covers that.
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <thread>

#include "test_util.h"

namespace kv::test {
namespace {

constexpr uint64_t kKeys = 50;
constexpr size_t kOpsPerRound = 20000;

class KillTest : public ::testing::TestWithParam<SyncMode> {};

TEST_P(KillTest, AcknowledgedWritesSurviveSigkill) {
  TempDir dir;
  Options options;
  options.sync_mode = GetParam();
  options.segment_size = 16 << 10;
  Model model;
  std::mt19937_64 rng(42);
  uint64_t total_acked = 0;
  uint64_t dropped_tails = 0;

  for (uint64_t round = 1; round <= 60; ++round) {
    SCOPED_TRACE("round=" + std::to_string(round));
    const std::vector<Op> ops = GenerateOps(round, kOpsPerRound, kKeys, 300);
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
      ::close(fds[0]);
      std::unique_ptr<DB> db;
      if (!DB::Open(dir.db(), options, &db).ok()) ::_exit(1);
      for (size_t i = 0;; ++i) {
        // Wait to be killed if the operations run out.
        if (i == ops.size()) ::pause();
        if (!ApplyToDb(ops[i], db.get()).ok()) ::_exit(2);
        const char ack = 1;
        if (::write(fds[1], &ack, 1) != 1) ::_exit(3);
      }
    }
    ::close(fds[1]);

    // Drain acknowledgements until a random moment, then kill.
    size_t acked = 0;
    char buf[4096];
    std::thread killer([&, delay = std::chrono::microseconds(2000 + rng() % 40000)] {
      std::this_thread::sleep_for(delay);
      ::kill(child, SIGKILL);
    });
    for (ssize_t n; (n = ::read(fds[0], buf, sizeof(buf))) > 0;) acked += static_cast<size_t>(n);
    killer.join();
    ::close(fds[0]);
    int wstatus = 0;
    ASSERT_EQ(::waitpid(child, &wstatus, 0), child);
    ASSERT_TRUE(WIFSIGNALED(wstatus)) << "child exited with " << WEXITSTATUS(wstatus);

    std::unique_ptr<DB> db;
    ASSERT_OK(DB::Open(dir.db(), options, &db));
    dropped_tails += db->GetStats().dropped_tail_bytes > 0;
    Model state;
    ASSERT_OK(Dump(*db, kKeys, &state));
    for (size_t i = 0; i < acked; ++i) ApplyToModel(ops[i], &model);
    if (state != model) {
      // The operation in flight may also have been applied.
      ASSERT_LT(acked, ops.size());
      ApplyToModel(ops[acked], &model);
      ASSERT_EQ(state, model) << "after " << acked << " acknowledged operations";
    }
    total_acked += acked;
  }
  EXPECT_GT(total_acked, 0u);
  std::cout << "acknowledged operations checked: " << total_acked
            << ", rounds with a dropped tail: " << dropped_tails << "\n";
}

INSTANTIATE_TEST_SUITE_P(Modes, KillTest, ::testing::Values(SyncMode::kAlways, SyncMode::kInterval),
                         [](const auto& param_info) {
                           return param_info.param == SyncMode::kAlways ? "Always" : "Interval";
                         });

}  // namespace
}  // namespace kv::test

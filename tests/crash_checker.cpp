#include "crash_checker.h"

#include <algorithm>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "kv/db.h"
#include "sim_env.h"
#include "test_util.h"

namespace kv::test {
namespace {

constexpr uint64_t kKeys = 6;
constexpr size_t kOpCount = 60;
constexpr auto kTick = std::chrono::milliseconds(10);
constexpr size_t kTicksPerSync = 8;

// Small segments make the workload rotate and compact many times.
Options MakeOptions(SimEnv* env, SyncMode mode) {
  Options o;
  o.env = env;
  o.sync_mode = mode;
  o.sync_interval = kTick * kTicksPerSync;
  o.segment_size = 1500;
  return o;
}

// Generating operations costs more than running them, and every crash point of
// a seed uses the same ones.
const std::vector<Op>& CachedOps(uint64_t seed, size_t count) {
  static std::map<std::pair<uint64_t, size_t>, std::vector<Op>> cache;
  std::vector<Op>& ops = cache[{seed, count}];
  // Values up to 700 bytes span several sectors, so records can be torn.
  if (ops.empty()) ops = GenerateOps(seed, count, kKeys, 700);
  return ops;
}

struct Progress {
  size_t acked = 0;    // operations that returned Ok
  size_t durable = 0;  // operations guaranteed to survive power loss
  bool closed = false;
};

Progress RunWorkload(SimEnv* env, const Options& options, const std::vector<Op>& ops, bool close) {
  Progress p;
  std::unique_ptr<DB> db;
  if (!DB::Open("/db", options, &db).ok()) return p;
  for (size_t i = 0; i < ops.size(); ++i) {
    env->AdvanceClock(kTick);
    if (!ApplyToDb(ops[i], db.get()).ok()) return p;
    p.acked = i + 1;
    const Op::Type type = ops[i].type;
    if (options.sync_mode == SyncMode::kAlways || type == Op::kSync || type == Op::kCompact) {
      p.durable = p.acked;
    } else if (type == Op::kPut && p.acked > kTicksPerSync) {
      // A put syncs if the interval has passed, so once it returns, anything
      // older than the interval must be durable.
      p.durable = std::max(p.durable, p.acked - kTicksPerSync);
    }
  }
  if (close && db->Close().ok()) {
    p.closed = true;
    p.durable = p.acked;
  }
  return p;
}

std::string Show(const Model& m) {
  std::string out = "{";
  for (const auto& [k, v] : m) out += k + "=" + v.substr(0, v.find(':')) + " ";
  return out + "}";
}

std::string OpenAndDump(const Options& options, std::unique_ptr<DB>* db, Model* state) {
  if (Status s = DB::Open("/db", options, db); !s.ok()) return "open failed: " + s.ToString();
  if (Status s = Dump(**db, kKeys, state); !s.ok()) return "read failed: " + s.ToString();
  return "";
}

}  // namespace

std::string CrashCase::ToString() const {
  return "seed=" + std::to_string(seed) +
         (mode == SyncMode::kAlways ? " mode=always" : " mode=interval") +
         (power_loss ? " power_loss" : " process_kill") + " crash_at=" + std::to_string(crash_at) +
         " recovery_crash=" + std::to_string(recovery_crash) + (close_first ? " close_first" : "");
}

std::string RunCrashCase(const CrashCase& c) {
  const std::vector<Op>& ops = CachedOps(c.seed, kOpCount);
  SimEnv env(c.seed * 1000003 + c.crash_at * 31 + c.recovery_crash);
  const Options options = MakeOptions(&env, c.mode);

  env.CrashAtCall(c.crash_at);
  const Progress progress = RunWorkload(&env, options, ops, c.close_first);
  const auto crash = [&] { c.power_loss ? env.PowerLoss() : env.ProcessKill(); };
  crash();

  std::unique_ptr<DB> db;
  if (c.recovery_crash != 0) {
    env.CrashAtCall(env.calls() + c.recovery_crash);
    (void)DB::Open("/db", options, &db);
    db.reset();
    crash();
  }

  Model state;
  if (std::string e = OpenAndDump(options, &db, &state); !e.empty()) return e;

  // The state must equal the result of the first n operations, where n covers
  // everything guaranteed and at most the one operation in flight.
  const size_t min_n = c.power_loss ? progress.durable : progress.acked;
  const size_t max_n = std::min(progress.acked + (progress.closed ? 0 : 1), ops.size());
  Model expected;
  bool matched = min_n == 0 && state == expected;
  for (size_t n = 1; n <= max_n && !matched; ++n) {
    ApplyToModel(ops[n - 1], &expected);
    matched = n >= min_n && state == expected;
  }
  if (!matched) {
    return "recovered " + Show(state) + " which matches no state from operation " +
           std::to_string(min_n) + " to " + std::to_string(max_n) + "; last is " + Show(expected);
  }

  // Whatever recovery returned must itself survive power loss.
  db.reset();
  env.PowerLoss();
  Model again;
  if (std::string e = OpenAndDump(options, &db, &again); !e.empty()) return "second " + e;
  if (again != state) return "state changed after a second crash: " + Show(again);

  // The database must still be fully usable.
  for (const Op& op : CachedOps(c.seed + 1, 15)) {
    if (Status s = ApplyToDb(op, db.get()); !s.ok()) return "write failed: " + s.ToString();
    ApplyToModel(op, &state);
  }
  if (Status s = db->Sync(); !s.ok()) return "sync failed: " + s.ToString();
  db.reset();
  env.PowerLoss();
  if (std::string e = OpenAndDump(options, &db, &again); !e.empty()) return "third " + e;
  if (again != state) return "writes after recovery were lost: " + Show(again);
  return "";
}

uint64_t CountCalls(uint64_t seed, SyncMode mode) {
  SimEnv env(seed);
  RunWorkload(&env, MakeOptions(&env, mode), CachedOps(seed, kOpCount), false);
  return env.calls();
}

}  // namespace kv::test

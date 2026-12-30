#pragma once

#include <cstdint>
#include <string>

#include "kv/options.h"

namespace kv::test {

struct CrashCase {
  uint64_t seed = 1;
  SyncMode mode = SyncMode::kAlways;
  bool power_loss = true;       // false: only the process dies
  uint64_t crash_at = 0;        // filesystem call to die in; 0 = after the workload
  uint64_t recovery_crash = 0;  // also die in this call of the first recovery; 0 = do not
  bool close_first = false;     // with crash_at 0: close the database normally first

  std::string ToString() const;
};

// Runs a workload, crashes it as described, recovers, and checks every
// guarantee. Returns an empty string on success, or what went wrong.
std::string RunCrashCase(const CrashCase& c);

// Number of state-changing filesystem calls in the workload when nothing fails.
uint64_t CountCalls(uint64_t seed, SyncMode mode);

}  // namespace kv::test

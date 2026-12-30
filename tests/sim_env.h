#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "kv/env.h"

namespace kv::test {

// An in-memory filesystem that separates what processes see from what would
// survive power loss:
//   - file contents become durable when the file is synced;
//   - names (create, rename, remove) become durable when the containing
//     directory is synced;
//   - on power loss, any subset of unsynced changes may survive, with file
//     writes torn at 512-byte sector boundaries.
// This is deliberately harsher than most real filesystems.
class SimEnv final : public Env {
 public:
  explicit SimEnv(uint64_t seed);
  ~SimEnv() override;

  // --- Fault control ---

  // Calls that change the filesystem, including syncs, are numbered from 1.
  uint64_t calls() const { return calls_; }
  // The process dies during call number `n`: it may take partial effect, and
  // every later call fails.
  void CrashAtCall(uint64_t n) { crash_at_ = n; }
  // Call number `n` returns an error; later calls work. A failed sync loses
  // the unsynced data for good, as on Linux.
  void FailCall(uint64_t n) { fail_at_ = n; }
  bool crashed() const { return crashed_; }
  bool fault_fired() const { return fault_fired_; }

  // Ends the current process. Unsynced data stays visible, since the page cache
  // outlives a process. Destroy the DB before calling this or PowerLoss.
  void ProcessKill() { Restart(); }
  // Loses a random subset of everything that was not synced.
  void PowerLoss();

  void AdvanceClock(std::chrono::nanoseconds d) { now_ += d; }

  // --- Env ---
  Status OpenFile(const std::string& path, OpenMode mode, std::unique_ptr<File>* out) override;
  Status FileExists(const std::string& path, bool* exists) override;
  Status ListDir(const std::string& path, std::vector<std::string>* names) override;
  Status CreateDir(const std::string& path) override;
  Status SyncDir(const std::string& path) override;
  Status Rename(const std::string& from, const std::string& to) override;
  Status Remove(const std::string& path) override;
  Status LockFile(const std::string& path, std::unique_ptr<FileLock>* out) override;
  std::chrono::nanoseconds Now() override { return now_; }

 private:
  struct Change {  // to a file's contents
    bool truncate = false;
    uint64_t offset = 0;
    std::string data;
  };
  struct Node {
    bool is_dir = false;
    std::string data;
    std::string durable_data;
    std::vector<Change> pending;
  };
  using NodePtr = std::shared_ptr<Node>;
  using Tree = std::map<std::string, NodePtr>;
  struct NameChange {  // removes `from` if set, then adds `to` if set
    std::string from;
    std::string to;
    NodePtr node;
  };
  enum class Fate { kNormal, kFail, kDying, kDead };
  class SimFile;
  class SimLock;

  Fate NextCall();
  Status Dead() const { return Status::IOError("simulated crash"); }
  bool Coin() { return rng_() % 2 == 0; }
  void ApplyName(const NameChange& change, Tree* tree);
  Status ChangeName(const std::string& dir, NameChange change);
  void Restart();

  std::mt19937_64 rng_;
  Tree visible_;
  Tree durable_;
  std::map<std::string, std::vector<NameChange>> pending_names_;  // by directory
  std::set<std::string> locks_;
  std::chrono::nanoseconds now_{0};
  uint64_t calls_ = 0;
  uint64_t crash_at_ = 0;
  uint64_t fail_at_ = 0;
  bool crashed_ = false;
  bool fault_fired_ = false;
};

}  // namespace kv::test

#include "sim_env.h"

#include <algorithm>
#include <cstring>

namespace kv::test {
namespace {

constexpr uint64_t kSectorSize = 512;

std::string DirOf(const std::string& path) {
  const size_t slash = path.rfind('/');
  return slash == 0 ? "/" : path.substr(0, slash);
}

}  // namespace

class SimEnv::SimFile final : public File {
 public:
  SimFile(SimEnv* env, NodePtr node, bool writable)
      : env_(env), node_(std::move(node)), writable_(writable) {}

  Status Append(std::string_view data) override {
    if (!writable_) return Status::IOError("file is read-only");
    const Fate fate = env_->NextCall();
    if (fate == Fate::kDead) return env_->Dead();
    // An interrupted or failed write leaves an arbitrary prefix.
    if (fate != Fate::kNormal) data = data.substr(0, env_->rng_() % (data.size() + 1));
    if (!data.empty()) {
      node_->pending.push_back({.offset = node_->data.size(), .data = std::string(data)});
      node_->data += data;
    }
    return fate == Fate::kNormal ? Status::Ok() : Status::IOError("simulated write error");
  }

  Status ReadAt(uint64_t offset, size_t n, char* out, size_t* bytes_read) const override {
    *bytes_read = 0;
    if (env_->crashed_) return env_->Dead();
    if (offset >= node_->data.size()) return Status::Ok();
    *bytes_read = std::min<size_t>(n, node_->data.size() - offset);
    std::memcpy(out, node_->data.data() + offset, *bytes_read);
    return Status::Ok();
  }

  Status Truncate(uint64_t size) override {
    if (!writable_) return Status::IOError("file is read-only");
    const Fate fate = env_->NextCall();
    if (fate == Fate::kDead) return env_->Dead();
    if (fate == Fate::kNormal || (fate == Fate::kDying && env_->Coin())) {
      node_->pending.push_back({.truncate = true, .offset = size});
      node_->data.resize(size);
    }
    return fate == Fate::kNormal ? Status::Ok() : Status::IOError("simulated truncate error");
  }

  Status SyncData() override { return Sync(); }

  Status Sync() override {
    const Fate fate = env_->NextCall();
    if (fate == Fate::kDead) return env_->Dead();
    if (fate == Fate::kNormal) {
      node_->durable_data = node_->data;
      node_->pending.clear();
      return Status::Ok();
    }
    // A failed fsync marks the pages clean without writing them. A crash during
    // fsync leaves them pending, so PowerLoss keeps an arbitrary subset.
    if (fate == Fate::kFail) node_->pending.clear();
    return Status::IOError("simulated sync error");
  }

  Status Size(uint64_t* size) const override {
    if (env_->crashed_) return env_->Dead();
    *size = node_->data.size();
    return Status::Ok();
  }

 private:
  SimEnv* const env_;
  const NodePtr node_;
  const bool writable_;
};

class SimEnv::SimLock final : public FileLock {
 public:
  SimLock(SimEnv* env, std::string path) : env_(env), path_(std::move(path)) {}
  ~SimLock() override { env_->locks_.erase(path_); }

 private:
  SimEnv* const env_;
  const std::string path_;
};

SimEnv::SimEnv(uint64_t seed) : rng_(seed) {
  auto root = std::make_shared<Node>();
  root->is_dir = true;
  visible_["/"] = durable_["/"] = root;
}

SimEnv::~SimEnv() = default;

SimEnv::Fate SimEnv::NextCall() {
  if (crashed_) return Fate::kDead;
  ++calls_;
  if (calls_ == crash_at_) {
    crashed_ = fault_fired_ = true;
    return Fate::kDying;
  }
  if (calls_ == fail_at_) {
    fault_fired_ = true;
    return Fate::kFail;
  }
  return Fate::kNormal;
}

void SimEnv::Restart() {
  crashed_ = false;
  crash_at_ = 0;
  fail_at_ = 0;
  locks_.clear();
}

void SimEnv::ApplyName(const NameChange& change, Tree* tree) {
  if (!change.from.empty()) tree->erase(change.from);
  if (!change.to.empty()) (*tree)[change.to] = change.node;
}

Status SimEnv::ChangeName(const std::string& dir, NameChange change) {
  const Fate fate = NextCall();
  if (fate == Fate::kDead) return Dead();
  if (fate == Fate::kNormal || (fate == Fate::kDying && Coin())) {
    ApplyName(change, &visible_);
    pending_names_[dir].push_back(std::move(change));
  }
  return fate == Fate::kNormal ? Status::Ok() : Status::IOError("simulated directory error");
}

void SimEnv::PowerLoss() {
  // Vary how much survives, including the extremes of nothing and everything.
  const uint64_t keep_percent = (rng_() % 5) * 25;
  const auto keep = [&] { return rng_() % 100 < keep_percent; };

  for (auto& [dir, changes] : pending_names_) {
    for (const NameChange& change : changes) {
      if (keep()) ApplyName(change, &durable_);
    }
  }
  pending_names_.clear();
  std::erase_if(durable_,
                [&](const auto& entry) { return !durable_.contains(DirOf(entry.first)); });

  std::set<NodePtr> nodes;
  for (const auto& [path, node] : durable_) nodes.insert(node);
  for (const NodePtr& node : nodes) {
    for (const Change& change : node->pending) {
      if (change.truncate) {
        if (keep()) node->durable_data.resize(change.offset);
        continue;
      }
      for (uint64_t i = 0; i < change.data.size();) {
        const uint64_t at = change.offset + i;
        const uint64_t n = std::min(change.data.size() - i, kSectorSize - at % kSectorSize);
        const bool data_kept = keep();
        // A file can also grow without its data arriving, leaving zeros.
        if ((data_kept || keep()) && node->durable_data.size() < at + n) {
          node->durable_data.resize(at + n, '\0');
        }
        if (data_kept) node->durable_data.replace(at, n, change.data, i, n);
        i += n;
      }
    }
    node->pending.clear();
    node->data = node->durable_data;
  }
  visible_ = durable_;
  Restart();
}

Status SimEnv::OpenFile(const std::string& path, OpenMode mode, std::unique_ptr<File>* out) {
  if (crashed_) return Dead();
  const auto it = visible_.find(path);
  NodePtr node = it == visible_.end() ? nullptr : it->second;
  if (node != nullptr && node->is_dir) return Status::IOError("is a directory: " + path);
  if (mode == OpenMode::kCreate) {
    if (node == nullptr) {
      if (!visible_.contains(DirOf(path))) return Status::IOError("no such directory: " + path);
      node = std::make_shared<Node>();
      if (Status s = ChangeName(DirOf(path), {.to = path, .node = node}); !s.ok()) return s;
    } else if (!node->data.empty()) {
      if (Status s = SimFile(this, node, true).Truncate(0); !s.ok()) return s;
    }
  }
  if (node == nullptr) return Status::IOError("no such file: " + path);
  *out = std::make_unique<SimFile>(this, node, mode != OpenMode::kReadOnly);
  return Status::Ok();
}

Status SimEnv::FileExists(const std::string& path, bool* exists) {
  if (crashed_) return Dead();
  *exists = visible_.contains(path);
  return Status::Ok();
}

Status SimEnv::ListDir(const std::string& path, std::vector<std::string>* names) {
  if (crashed_) return Dead();
  names->clear();
  for (const auto& [name, node] : visible_) {
    if (name != "/" && DirOf(name) == path) names->push_back(name.substr(name.rfind('/') + 1));
  }
  return Status::Ok();
}

Status SimEnv::CreateDir(const std::string& path) {
  auto node = std::make_shared<Node>();
  node->is_dir = true;
  return ChangeName(DirOf(path), {.to = path, .node = node});
}

Status SimEnv::SyncDir(const std::string& path) {
  const Fate fate = NextCall();
  if (fate == Fate::kDead) return Dead();
  if (fate == Fate::kNormal) {
    for (const NameChange& change : pending_names_[path]) ApplyName(change, &durable_);
  }
  if (fate != Fate::kDying) pending_names_[path].clear();
  return fate == Fate::kNormal ? Status::Ok() : Status::IOError("simulated directory sync error");
}

Status SimEnv::Rename(const std::string& from, const std::string& to) {
  const auto it = visible_.find(from);
  if (it == visible_.end()) return crashed_ ? Dead() : Status::IOError("no such file: " + from);
  return ChangeName(DirOf(to), {.from = from, .to = to, .node = it->second});
}

Status SimEnv::Remove(const std::string& path) {
  if (!visible_.contains(path)) return crashed_ ? Dead() : Status::IOError("no such file: " + path);
  return ChangeName(DirOf(path), {.from = path});
}

Status SimEnv::LockFile(const std::string& path, std::unique_ptr<FileLock>* out) {
  if (crashed_) return Dead();
  if (!locks_.insert(path).second) return Status::Busy("database is already open: " + path);
  *out = std::make_unique<SimLock>(this, path);
  return Status::Ok();
}

}  // namespace kv::test

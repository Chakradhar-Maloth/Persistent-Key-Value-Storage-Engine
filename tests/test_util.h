#pragma once

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "kv/db.h"

namespace kv::test {

#define ASSERT_OK(expr)                    \
  do {                                     \
    const ::kv::Status s_ = (expr);        \
    ASSERT_TRUE(s_.ok()) << s_.ToString(); \
  } while (0)
#define EXPECT_OK(expr)                    \
  do {                                     \
    const ::kv::Status s_ = (expr);        \
    EXPECT_TRUE(s_.ok()) << s_.ToString(); \
  } while (0)

// A directory on the real filesystem, deleted at the end of the test.
class TempDir {
 public:
  TempDir() {
    std::string t = (std::filesystem::temp_directory_path() / "kvtest-XXXXXX").string();
    if (::mkdtemp(t.data()) == nullptr) throw std::runtime_error("mkdtemp failed");
    path_ = t;
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  std::string db() const { return path_ + "/db"; }

 private:
  std::string path_;
};

inline std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

inline void WriteFile(const std::string& path, const std::string& data) {
  std::ofstream(path, std::ios::binary | std::ios::trunc) << data;
}

using Model = std::map<std::string, std::string>;

struct Op {
  enum Type { kPut, kDelete, kSync, kCompact } type = kPut;
  std::string key;
  std::string value;
};

inline std::string KeyName(uint64_t i) { return "key" + std::to_string(i); }

// The same seed always gives the same operations. Every value is unique, so a
// stale value can never be mistaken for the current one.
inline std::vector<Op> GenerateOps(uint64_t seed, size_t count, uint64_t keys, size_t max_value) {
  std::mt19937_64 rng(seed);
  std::vector<Op> ops;
  for (size_t i = 0; i < count; ++i) {
    Op op;
    const uint64_t dice = rng() % 100;
    op.type = dice < 68 ? Op::kPut : dice < 92 ? Op::kDelete : dice < 97 ? Op::kSync : Op::kCompact;
    if (op.type == Op::kPut || op.type == Op::kDelete) op.key = KeyName(rng() % keys);
    if (op.type == Op::kPut) {
      op.value = std::to_string(i) + ":";
      const size_t extra = rng() % (max_value + 1);
      while (op.value.size() < extra) op.value += static_cast<char>(rng());
    }
    ops.push_back(std::move(op));
  }
  return ops;
}

inline void ApplyToModel(const Op& op, Model* model) {
  if (op.type == Op::kPut) (*model)[op.key] = op.value;
  if (op.type == Op::kDelete) model->erase(op.key);
}

inline Status ApplyToDb(const Op& op, DB* db) {
  switch (op.type) {
    case Op::kPut: return db->Put(op.key, op.value);
    case Op::kDelete: return db->Delete(op.key);
    case Op::kSync: return db->Sync();
    case Op::kCompact: return db->Compact();
  }
  return Status::Ok();
}

// Reads KeyName(0) to KeyName(keys - 1). Fails on any error but NotFound, and
// if the database holds keys outside that range.
inline Status Dump(const DB& db, uint64_t keys, Model* out) {
  out->clear();
  for (uint64_t i = 0; i < keys; ++i) {
    std::string value;
    const Status s = db.Get(KeyName(i), &value);
    if (s.ok()) {
      (*out)[KeyName(i)] = value;
    } else if (!s.IsNotFound()) {
      return s;
    }
  }
  if (out->size() != db.GetStats().live_keys) return Status::Corruption("unexpected extra keys");
  return Status::Ok();
}

}  // namespace kv::test

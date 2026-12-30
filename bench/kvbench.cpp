// Benchmarks. Prints Markdown tables. Usage: kvbench DIR [SECTION...]
// Sections: write read recovery compaction memory (default: all).
//
// Every measurement is repeated kRuns times on a fresh database. Tables show
// the median run, with the range of the headline number in brackets.
#include <fcntl.h>
#include <malloc.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "kv/db.h"

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr int kRuns = 5;
std::string g_dir;

void Check(const kv::Status& s) {
  if (s.ok()) return;
  std::cerr << "benchmark failed: " << s.ToString() << "\n";
  std::exit(1);
}

double Micros(Clock::duration d) { return std::chrono::duration<double, std::micro>(d).count(); }

std::string Key(uint64_t i) {  // always 16 bytes
  char buf[32];
  std::snprintf(buf, sizeof(buf), "key%013llu", static_cast<unsigned long long>(i));
  return buf;
}

std::string RandomValue(size_t size) {
  static std::mt19937_64 rng(1);
  std::string v(size, '\0');
  for (char& c : v) c = static_cast<char>(rng());
  return v;
}

std::string Num(double v) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), v >= 100 ? "%.0f" : v >= 10 ? "%.1f" : "%.2f", v);
  return buf;
}

struct Summary {
  double median, min, max;
  std::string ToString() const { return Num(median) + " [" + Num(min) + "–" + Num(max) + "]"; }
};

Summary Summarize(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return {v[v.size() / 2], v.front(), v.back()};
}

double Percentile(std::vector<double>& sorted, double p) {
  return sorted[std::min(sorted.size() - 1,
                         static_cast<size_t>(p * static_cast<double>(sorted.size())))];
}

// Collects one latency list per run and prints a row.
class LatencyRow {
 public:
  void AddRun(std::vector<double> micros, double seconds) {
    std::sort(micros.begin(), micros.end());
    ops_.push_back(static_cast<double>(micros.size()) / seconds);
    p50_.push_back(Percentile(micros, 0.50));
    p95_.push_back(Percentile(micros, 0.95));
    p99_.push_back(Percentile(micros, 0.99));
    max_.push_back(micros.back());
  }
  void Print(const std::string& label) const {
    std::cout << "| " << label << " | " << Summarize(ops_).ToString() << " | "
              << Num(Summarize(p50_).median) << " | " << Num(Summarize(p95_).median) << " | "
              << Num(Summarize(p99_).median) << " | " << Num(Summarize(max_).median) << " |"
              << std::endl;
  }

 private:
  std::vector<double> ops_, p50_, p95_, p99_, max_;
};

constexpr char kLatencyColumns[] = " ops/s | p50 µs | p95 µs | p99 µs | max µs |\n";

std::string FreshPath() {
  const std::string path = g_dir + "/kvbench-db";
  fs::remove_all(path);
  return path;
}

std::unique_ptr<kv::DB> Open(const std::string& path, const kv::Options& options) {
  std::unique_ptr<kv::DB> db;
  Check(kv::DB::Open(path, options, &db));
  return db;
}

kv::Options FastLoad() {
  kv::Options o;
  o.sync_mode = kv::SyncMode::kInterval;
  o.auto_compact = false;
  return o;
}

void Load(const std::string& path, uint64_t count, size_t value_size) {
  auto db = Open(path, FastLoad());
  const std::string value = RandomValue(value_size);
  for (uint64_t i = 0; i < count; ++i) Check(db->Put(Key(i), value));
  Check(db->Close());
}

// Asks the kernel to forget cached file contents. They must be synced already.
void DropCache(const std::string& path) {
  for (const auto& entry : fs::directory_iterator(path)) {
    const int fd = ::open(entry.path().c_str(), O_RDONLY);
    if (fd < 0) continue;
    ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    ::close(fd);
  }
}

std::string SizeName(size_t n) {
  return n >= 1024 ? std::to_string(n / 1024) + " KiB" : std::to_string(n) + " B";
}

constexpr size_t kValueSizes[] = {100, 1024, 16384};

void BenchWrite() {
  std::cout << "\n## Writes: what does durability cost?\n\n"
               "New 16-byte keys, automatic compaction off.\n\n"
               "| Sync mode | Value |"
            << kLatencyColumns << "|---|---:|---:|---:|---:|---:|---:|\n";
  for (const bool always : {true, false}) {
    for (const size_t size : kValueSizes) {
      const uint64_t count = always ? 1000 : std::min<uint64_t>(200000, (64u << 20) / size);
      const std::string value = RandomValue(size);
      LatencyRow row;
      for (int run = 0; run < kRuns; ++run) {
        kv::Options o;
        o.sync_mode = always ? kv::SyncMode::kAlways : kv::SyncMode::kInterval;
        o.auto_compact = false;
        const std::string path = FreshPath();
        auto db = Open(path, o);
        std::vector<double> lat;
        lat.reserve(count);
        const auto start = Clock::now();
        auto prev = start;
        for (uint64_t i = 0; i < count; ++i) {
          Check(db->Put(Key(i), value));
          const auto now = Clock::now();
          lat.push_back(Micros(now - prev));
          prev = now;
        }
        Check(db->Sync());  // charge the interval mode for its final sync
        row.AddRun(std::move(lat), Micros(Clock::now() - start) / 1e6);
      }
      row.Print(std::string(always ? "always" : "interval (100 ms)") + " | " + SizeName(size));
    }
  }
}

void BenchRead() {
  std::cout << "\n## Random reads\n\n"
               "Up to 256 MiB of data per value size. Cold means the page cache was emptied before "
               "the run.\n\n"
               "| Cache | Value |"
            << kLatencyColumns << "|---|---:|---:|---:|---:|---:|---:|\n";
  LatencyRow rows[2][std::size(kValueSizes)];
  for (size_t s = 0; s < std::size(kValueSizes); ++s) {
    const uint64_t count = std::min<uint64_t>(200000, (256u << 20) / kValueSizes[s]);
    const std::string path = FreshPath();
    Load(path, count, kValueSizes[s]);
    auto db = Open(path, FastLoad());
    std::mt19937_64 rng(7);
    std::string value;
    for (int warm = 1; warm >= 0; --warm) {
      for (int run = 0; run < kRuns; ++run) {
        if (!warm) DropCache(path);
        const size_t reads = warm ? 100000 : 2000;
        std::vector<std::string> keys;
        for (size_t i = 0; i < reads; ++i) keys.push_back(Key(rng() % count));
        std::vector<double> lat;
        lat.reserve(reads);
        const auto start = Clock::now();
        auto prev = start;
        for (const std::string& key : keys) {
          Check(db->Get(key, &value));
          const auto now = Clock::now();
          lat.push_back(Micros(now - prev));
          prev = now;
        }
        rows[warm][s].AddRun(std::move(lat), Micros(prev - start) / 1e6);
      }
    }
  }
  for (int warm = 1; warm >= 0; --warm) {
    for (size_t s = 0; s < std::size(kValueSizes); ++s) {
      rows[warm][s].Print(std::string(warm ? "warm" : "cold") + " | " + SizeName(kValueSizes[s]));
    }
  }
}

void BenchRecovery() {
  std::cout << "\n## Recovery: how long does opening take?\n\n"
               "| Records | Value | Log size MiB | Warm cache ms | Cold cache ms |\n"
               "|---:|---:|---:|---:|---:|\n";
  const std::pair<uint64_t, size_t> cases[] = {
      {10000, 100}, {100000, 100}, {1000000, 100}, {100000, 1024}, {16000, 16384}};
  for (const auto& [count, size] : cases) {
    const std::string path = FreshPath();
    Load(path, count, size);
    std::vector<double> times[2];
    double mib = 0;
    for (int warm = 1; warm >= 0; --warm) {
      if (warm) Check(Open(path, FastLoad())->Close());  // fill the cache
      for (int run = 0; run < kRuns; ++run) {
        if (!warm) DropCache(path);
        const auto start = Clock::now();
        auto db = Open(path, FastLoad());
        times[warm].push_back(Micros(Clock::now() - start) / 1e3);
        mib = static_cast<double>(db->GetStats().disk_bytes) / (1 << 20);
      }
    }
    std::cout << "| " << count << " | " << SizeName(size) << " | " << Num(mib) << " | "
              << Summarize(times[1]).ToString() << " | " << Summarize(times[0]).ToString() << " |"
              << std::endl;
  }
}

void BenchCompaction() {
  constexpr uint64_t kKeys = 20000;
  constexpr uint64_t kWrites = 200000;
  const std::string value = RandomValue(1024);

  std::cout << "\n## Compaction\n\n"
            << kWrites << " writes of 1 KiB to " << kKeys
            << " random keys, interval mode.\n\n"
               "**One manual compaction of the whole log:**\n\n"
               "| Before MiB | After MiB | Reclaimed | Duration ms |\n|---:|---:|---:|---:|\n";
  std::vector<double> before, after, millis;
  LatencyRow rows[2];
  std::vector<double> compactions, disk[2];
  for (int run = 0; run < kRuns; ++run) {
    for (const bool automatic : {false, true}) {
      kv::Options o = FastLoad();
      o.auto_compact = automatic;
      const std::string path = FreshPath();
      auto db = Open(path, o);
      std::mt19937_64 rng(3);
      std::vector<double> lat;
      lat.reserve(kWrites);
      const auto start = Clock::now();
      auto prev = start;
      for (uint64_t i = 0; i < kWrites; ++i) {
        Check(db->Put(Key(rng() % kKeys), value));
        const auto now = Clock::now();
        lat.push_back(Micros(now - prev));
        prev = now;
      }
      rows[automatic].AddRun(std::move(lat), Micros(prev - start) / 1e6);
      const auto mib = [&] { return static_cast<double>(db->GetStats().disk_bytes) / (1 << 20); };
      disk[automatic].push_back(mib());
      if (automatic) {
        compactions.push_back(static_cast<double>(db->GetStats().compactions));
      } else {
        before.push_back(mib());
        const auto t = Clock::now();
        Check(db->Compact());
        millis.push_back(Micros(Clock::now() - t) / 1e3);
        after.push_back(mib());
      }
    }
  }
  const double b = Summarize(before).median;
  const double a = Summarize(after).median;
  std::cout << "| " << Num(b) << " | " << Num(a) << " | " << Num(100 * (b - a) / b) << "% | "
            << Summarize(millis).ToString() << " |\n\n"
            << "**Effect of automatic compaction on writes** (median compactions per run: "
            << Num(Summarize(compactions).median) << "):\n\n"
            << "| Automatic | Final disk MiB |" << kLatencyColumns
            << "|---|---:|---:|---:|---:|---:|---:|\n";
  rows[0].Print("off | " + Num(Summarize(disk[0]).median));
  rows[1].Print("on | " + Num(Summarize(disk[1]).median));
}

double ResidentBytes() {
  long pages = 0, resident = 0;
  std::ifstream("/proc/self/statm") >> pages >> resident;
  return static_cast<double>(resident) * static_cast<double>(::sysconf(_SC_PAGESIZE));
}

void BenchMemory() {
  std::cout << "\n## Memory: what does each key cost?\n\n"
               "Growth in resident memory from opening a database, measured in a new process. "
               "16-byte keys, 100-byte values.\n\n"
               "| Keys | Resident MiB | Bytes per key |\n|---:|---:|---:|\n";
  for (const uint64_t count : {100000, 300000, 1000000}) {
    const std::string path = FreshPath();
    Load(path, count, 100);
    std::vector<double> bytes;
    for (int run = 0; run < kRuns; ++run) {
      int fds[2];
      if (::pipe(fds) != 0) std::exit(1);
      const pid_t child = ::fork();
      if (child == 0) {
        ::malloc_trim(0);
        const double start = ResidentBytes();
        auto db = Open(path, FastLoad());
        ::malloc_trim(0);
        const double used = ResidentBytes() - start;
        ::_exit(::write(fds[1], &used, sizeof(used)) == sizeof(used) ? 0 : 1);
      }
      ::close(fds[1]);
      double used = 0;
      if (child < 0 || ::read(fds[0], &used, sizeof(used)) != sizeof(used)) std::exit(1);
      ::close(fds[0]);
      ::waitpid(child, nullptr, 0);
      bytes.push_back(used);
    }
    std::vector<double> per_key = bytes;
    for (double& b : per_key) b /= static_cast<double>(count);
    std::cout << "| " << count << " | " << Num(Summarize(bytes).median / (1 << 20)) << " | "
              << Summarize(per_key).ToString() << " |" << std::endl;
  }
}

}  // namespace

int main(int argc, char** argv) {
  const std::pair<std::string, std::function<void()>> sections[] = {{"write", BenchWrite},
                                                                    {"read", BenchRead},
                                                                    {"recovery", BenchRecovery},
                                                                    {"compaction", BenchCompaction},
                                                                    {"memory", BenchMemory}};
  if (argc < 2) {
    std::cerr << "usage: kvbench DIR [write|read|recovery|compaction|memory ...]\n";
    return 2;
  }
  g_dir = argv[1];
  const std::vector<std::string> wanted(argv + 2, argv + argc);
  for (const auto& [name, run] : sections) {
    if (wanted.empty() || std::find(wanted.begin(), wanted.end(), name) != wanted.end()) run();
  }
  fs::remove_all(g_dir + "/kvbench-db");
  return 0;
}

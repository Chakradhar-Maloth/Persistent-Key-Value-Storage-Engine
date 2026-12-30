// Command-line access to a database. See Usage() below.
#include <algorithm>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "kv/db.h"

namespace {

enum ExitCode { kSuccess = 0, kKeyNotFound = 1, kUsageError = 2, kFailure = 3 };

int Usage() {
  std::cerr << "usage: kvcli [--sync=always|interval] DB COMMAND [ARGS]\n"
               "\n"
               "  put KEY VALUE   store a value (creates the database if needed)\n"
               "  get KEY         print a value\n"
               "  delete KEY      remove a key\n"
               "  compact         reclaim space used by old values\n"
               "  stats           show database statistics\n"
               "  shell           read commands from standard input, one per line\n"
               "\n"
               "exit status: 0 success, 1 key not found, 2 usage error, 3 database error\n";
  return kUsageError;
}

int Report(const kv::Status& s) {
  if (s.ok()) return kSuccess;
  if (s.IsNotFound()) {
    std::cerr << "not found\n";
    return kKeyNotFound;
  }
  std::cerr << "error: " << s.ToString() << "\n";
  return kFailure;
}

void PrintStats(const kv::Stats& s) {
  std::cout << "live_keys           " << s.live_keys << "\n"
            << "segments            " << s.segments << "\n"
            << "disk_bytes          " << s.disk_bytes << "\n"
            << "live_bytes          " << s.live_bytes << "\n"
            << "next_seq            " << s.next_seq << "\n"
            << "recovered_records   " << s.recovered_records << "\n"
            << "dropped_tail_bytes  " << s.dropped_tail_bytes << "\n"
            << "removed_orphans     " << s.removed_orphans << "\n";
}

// Runs one command. `args` holds the command name and its arguments.
int Run(kv::DB& db, const std::vector<std::string>& args) {
  const std::string& cmd = args[0];
  if (cmd == "put" && args.size() == 3) return Report(db.Put(args[1], args[2]));
  if (cmd == "delete" && args.size() == 2) return Report(db.Delete(args[1]));
  if (cmd == "compact" && args.size() == 1) return Report(db.Compact());
  if (cmd == "get" && args.size() == 2) {
    std::string value;
    const kv::Status s = db.Get(args[1], &value);
    if (s.ok()) std::cout << value << "\n";
    return Report(s);
  }
  if (cmd == "stats" && args.size() == 1) {
    PrintStats(db.GetStats());
    return kSuccess;
  }
  return Usage();
}

// Splits on spaces, except that the value of a put is the rest of the line.
std::vector<std::string> ParseLine(const std::string& line) {
  std::vector<std::string> args;
  size_t pos = 0;
  while ((pos = line.find_first_not_of(' ', pos)) != std::string::npos) {
    const bool rest = args.size() == 2 && args[0] == "put";
    const size_t end = rest ? line.size() : std::min(line.find(' ', pos), line.size());
    args.push_back(line.substr(pos, end - pos));
    pos = end;
  }
  return args;
}

int Shell(kv::DB& db) {
  std::string line;
  while (std::getline(std::cin, line)) {
    const std::vector<std::string> args = ParseLine(line);
    if (args.empty()) continue;
    // "ok" is the acknowledgement: once it is printed, the write is durable in
    // the sense promised by the sync mode.
    if (Run(db, args) == kSuccess && (args[0] == "put" || args[0] == "delete")) {
      std::cout << "ok\n";
    }
    std::cout.flush();
  }
  return kSuccess;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args(argv + 1, argv + argc);
  kv::Options options;
  if (!args.empty() && args[0].starts_with("--")) {
    if (args[0] == "--sync=interval") {
      options.sync_mode = kv::SyncMode::kInterval;
    } else if (args[0] != "--sync=always") {
      return Usage();
    }
    args.erase(args.begin());
  }
  if (args.size() < 2) return Usage();
  const std::string path = args[0];
  args.erase(args.begin());
  const bool shell = args[0] == "shell" && args.size() == 1;
  options.create_if_missing = shell || args[0] == "put";

  std::unique_ptr<kv::DB> db;
  if (const kv::Status s = kv::DB::Open(path, options, &db); !s.ok()) {
    std::cerr << "error: " << s.ToString() << "\n";
    return kFailure;
  }
  if (const uint64_t dropped = db->GetStats().dropped_tail_bytes; dropped > 0) {
    std::cerr << "note: dropped " << dropped << " bytes of an incomplete write\n";
  }
  const int result = shell ? Shell(*db) : Run(*db, args);
  const kv::Status closed = db->Close();
  return result == kSuccess ? Report(closed) : result;
}

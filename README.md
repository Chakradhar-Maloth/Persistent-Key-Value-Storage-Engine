# Persistent Key-Value Storage Engine

A crash-safe, embedded key-value store written from scratch in C++20 for Linux. It uses an append-only log with an in-memory hash index, a design inspired by Bitcask.

- **Durable:** in the default mode, a write is on disk before the call returns.
- **Verified:** every record has a CRC-32C checksum, checked on every read.
- **Crash-tested:** the tests simulate a process crash or power loss at every state-changing filesystem call, then check that every guarantee of the durability mode held.
- **Self-cleaning:** compaction reclaims space and is safe to interrupt.

## Quick start

You need Linux, Git, CMake 3.24 or newer, Make and a C++20 compiler. The full test suite passes with GCC 15.2 and Clang 22.1. The first run downloads GoogleTest.

```bash
git clone https://github.com/Chakradhar-Maloth/Persistent-Key-Value-Storage-Engine.git
cd Persistent-Key-Value-Storage-Engine

cmake --preset release
cmake --build --preset release
ctest --preset release
```

### Command line

```bash
build/release/kvcli mydb put user:101 Chakradhar
build/release/kvcli mydb get user:101
build/release/kvcli mydb delete user:101
build/release/kvcli mydb stats
build/release/kvcli mydb compact
build/release/kvcli mydb shell      # one command per line
```

### Library

```cpp
#include <iostream>
#include "kv/db.h"

int main() {
  std::unique_ptr<kv::DB> db;
  kv::Status s = kv::DB::Open("mydb", kv::Options{}, &db);
  if (s.ok()) s = db->Put("user:101", "Chakradhar");

  std::string value;
  if (s.ok()) s = db->Get("user:101", &value);
  if (s.ok()) s = db->Close();

  std::cout << (s.ok() ? value : s.ToString()) << "\n";
}
```

To use it from another CMake project, set `KV_BUILD_TESTS` and `KV_BUILD_BENCH` to `OFF`, call `add_subdirectory` on this repository, and link to the `kv` target.

## How it works

```
   memory                              disk
 hash index                log segments, oldest to newest
+-----------+        +-------------------------------------+
| key1   *--+------> | put key1 | put key2 | ...           |  sealed
| key3   *--+---+    +-------------------------------------+
+-----------+   |    +-------------------------------------+
                +--> | put key3 | delete key2 | ->         |  active
                     +-------------------------------------+
```

- **Write:** append a checksummed record to the active segment, sync it, then update the index. A delete appends a tombstone.
- **Read:** look up the key, read one record and verify its checksum.
- **Open:** scan the log to rebuild the index, and drop an incomplete final record. Other damage is reported, not hidden.
- **Compact:** copy live records to new segments, then switch to them by atomically replacing the `MANIFEST` file. A crash leaves either the old files or the new ones in use.

### Record format

All integers are little-endian.

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | CRC-32C of everything that follows |
| 4 | 1 | Type: 1 = put, 2 = tombstone |
| 5 | 3 | Reserved, zero |
| 8 | 8 | Sequence number |
| 16 | 4 | Key length |
| 20 | 4 | Value length |
| 24 | | Key, then value |

## Durability modes

| Mode | Process crash | Power loss | Writes/s | p99 |
|---|---|---|---:|---:|
| `kAlways` (default) | Nothing lost | Nothing lost | 605 | 3.6 ms |
| `kInterval` | Nothing lost | Recent writes may be lost | 281,953 | 10.9 µs |

Measured with 100-byte values on a laptop NVMe drive. "Lost" refers to acknowledged writes, meaning calls that returned `Ok`.

These guarantees assume that the drive honours sync requests.

## Testing

`kill -9` cannot test power loss, because the operating system's page cache survives a dead process. This project tests both kinds of crash:

- **Simulated filesystem:** the real engine runs on an in-memory filesystem that tracks which data is durable. The tests crash it at every state-changing call, over 61,872 cases in total.
- **Real processes:** a child process is killed with `SIGKILL` while writing to real files.
- **Mutation testing:** each of the engine's 14 syncs is removed in turn, and the crash tests must fail without it.
- **Damage:** every byte of every file in a small database is flipped, and the engine must never return a wrong value.

Power loss is simulated. It has not been tested by cutting power to real hardware.

To run the tests with AddressSanitizer and UndefinedBehaviorSanitizer:

```bash
cmake --preset asan && cmake --build --preset asan && ctest --preset asan
```

## Benchmarks

| | Result |
|---|---:|
| Random reads, cached, 100 B values | 435,249 per second |
| Random reads, uncached, 100 B values | 14,246 per second |
| Opening 1 million records, cached | 684 ms |
| Compacting 203 MiB down to 20 MiB | 169 ms |

See [bench/RESULTS.md](bench/RESULTS.md) for all results and the test machine. Run `bench/run.sh` to measure your own; it overwrites that file.

## Limits

- All keys must fit in RAM (about 124 bytes per 16-byte key at 1 million keys).
- Keys are at most 64 KiB, and values at most 16 MiB.
- Only one process can open a database at a time, and a `DB` object is not thread-safe.
- There are no range scans or transactions.
- Compaction runs inside a write call, so an occasional write is slow. The median longest stall was 111 ms in the benchmark.

## Repository layout

| Path | Contents |
|---|---|
| `include/kv/` | Public API |
| `src/` | Engine |
| `tools/` | `kvcli` command-line tool |
| `tests/` | Tests and the simulated filesystem |
| `bench/` | Benchmarks and results |

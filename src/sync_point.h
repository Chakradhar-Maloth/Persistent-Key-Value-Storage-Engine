#pragma once

#include <string_view>

#include "kv/status.h"

// Every sync the engine relies on is wrapped in KV_SYNC with a name. In normal
// builds the macro is just the expression. The mutation test builds the engine
// with KV_ENABLE_SYNC_MUTATION, skips one named sync at a time, and checks that
// the crash tests notice.
namespace kv::internal {

inline constexpr std::string_view kSyncPoints[] = {
    "create.parent_dir",    // the database directory's own name
    "segment.file",         // a new segment's header
    "segment.dir",          // a new segment's name
    "manifest.file",        // MANIFEST.tmp before it is renamed
    "manifest.dir",         // the rename itself
    "write.always",         // each write in kAlways mode
    "write.interval",       // timed sync in kInterval mode
    "sync.explicit",        // DB::Sync
    "close.active",         // DB::Close
    "rotate.active",        // the segment being sealed
    "recover.active",       // the active segment after recovery
    "recover.dir",          // a MANIFEST rename left unsynced by a killed process
    "compact.output_file",  // a finished compaction output
    "compact.output_dir",   // names of compaction outputs
};

#ifdef KV_ENABLE_SYNC_MUTATION
extern std::string_view skipped_sync_point;
#define KV_SYNC(name, expr) \
  (::kv::internal::skipped_sync_point == (name) ? ::kv::Status::Ok() : (expr))
#else
#define KV_SYNC(name, expr) (expr)
#endif

}  // namespace kv::internal

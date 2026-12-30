#include "kv/db.h"

#include <algorithm>
#include <unordered_map>
#include <utility>
#include <vector>

#include "kv/env.h"
#include "manifest.h"
#include "record.h"
#include "segment.h"
#include "sync_point.h"

namespace kv {

#ifdef KV_ENABLE_SYNC_MUTATION
namespace internal {
std::string_view skipped_sync_point;
}
#endif

namespace {

constexpr char kManifestName[] = "MANIFEST";
constexpr char kManifestTmpName[] = "MANIFEST.tmp";
constexpr char kLockName[] = "LOCK";
constexpr uint64_t kMaxManifestSize = 64u << 20;
constexpr size_t kCompactionBufferSize = 1u << 20;
constexpr size_t kKeptBufferSize = 1u << 20;

// Where the newest record of a live key is.
struct Location {
  uint64_t segment_id = 0;
  uint64_t offset = 0;
  uint32_t record_size = 0;
};

struct Segment {
  uint64_t id = 0;
  std::unique_ptr<File> file;
  uint64_t size = 0;        // including the header
  uint64_t live_bytes = 0;  // bytes of records the index points to
};

// Lets the index be searched with a string_view without building a string.
struct KeyHash {
  using is_transparent = void;
  size_t operator()(std::string_view key) const { return std::hash<std::string_view>{}(key); }
};
using Index = std::unordered_map<std::string, Location, KeyHash, std::equal_to<>>;

std::string ParentDir(const std::string& path) {
  const size_t slash = path.rfind('/');
  if (slash == std::string::npos) return ".";
  return slash == 0 ? "/" : path.substr(0, slash);
}

}  // namespace

class DB::Impl {
 public:
  Impl(std::string path, const Options& options)
      : path_(std::move(path)),
        options_(options),
        env_(options.env != nullptr ? options.env : Env::Default()) {}

  Status Open();
  Status Write(RecordType type, std::string_view key, std::string_view value);
  Status Get(std::string_view key, std::string* value) const;
  Status Delete(std::string_view key);
  Status Sync();
  Status Compact();
  Status Close();
  Stats GetStats() const;

 private:
  std::string PathOf(const std::string& name) const { return path_ + "/" + name; }
  std::string PathOf(uint64_t id) const { return PathOf(SegmentFileName(id)); }
  Segment& active() { return *segments_.at(order_.back()); }

  Status CreateNew();
  Status ReadManifest(Manifest* out);
  Status Recover(const Manifest& manifest);
  Status ScanSegment(Segment& seg, bool sealed, SyncMode mode, uint64_t* last_seq);
  Status RecoverTail(Segment& seg, SegmentScanner& scanner, SyncMode mode, uint64_t last_seq);
  Status RemoveOrphans();

  // Points the index at a record that has just been read or written.
  void Apply(RecordType type, std::string_view key, const Location& loc);

  Status CheckWritable() const;
  // Records an error that leaves the on-disk state uncertain. No more writes
  // are accepted, because nothing written afterwards could be trusted.
  Status Fail(Status s);

  Status SyncActive(Status sync_result);
  Status Rotate();
  Status CreateSegment(uint64_t id, std::unique_ptr<Segment>* out);
  Status CommitManifest(std::vector<ManifestSegment> segments);
  std::vector<ManifestSegment> SealedManifestEntries() const;
  bool ShouldCompact() const;
  Status CompactSealed();
  Status WriteCompacted(std::vector<std::unique_ptr<Segment>>* outputs,
                        std::vector<std::pair<Location*, Location>>* moves);

  const std::string path_;
  const Options options_;
  Env* const env_;

  std::unique_ptr<FileLock> lock_;
  std::unordered_map<uint64_t, std::unique_ptr<Segment>> segments_;
  std::vector<uint64_t> order_;  // oldest data first; the active segment is last
  Index index_;
  uint64_t next_segment_id_ = 1;
  uint64_t next_seq_ = 1;

  bool dirty_ = false;  // the active segment has unsynced records
  std::chrono::nanoseconds last_sync_{0};
  bool closed_ = false;
  Status failure_;  // not Ok once the engine has stopped accepting writes

  std::string write_buffer_;
  mutable std::string read_buffer_;
  Stats stats_;  // only the counters; GetStats fills in the rest
};

// --- Opening and recovery ---------------------------------------------------

Status DB::Impl::Open() {
  bool dir_exists = false;
  bool db_exists = false;
  if (Status s = env_->FileExists(path_, &dir_exists); !s.ok()) return s;
  if (dir_exists) {
    if (Status s = env_->FileExists(PathOf(kManifestName), &db_exists); !s.ok()) return s;
  }
  if (!db_exists && !options_.create_if_missing) {
    return Status::NotFound("no database at " + path_);
  }
  if (!dir_exists) {
    if (Status s = env_->CreateDir(path_); !s.ok()) return s;
  }
  if (Status s = env_->LockFile(PathOf(kLockName), &lock_); !s.ok()) return s;

  // Look again now that no other process can be creating the database.
  if (Status s = env_->FileExists(PathOf(kManifestName), &db_exists); !s.ok()) return s;
  if (db_exists) {
    Manifest manifest;
    if (Status s = ReadManifest(&manifest); !s.ok()) return s;
    if (Status s = Recover(manifest); !s.ok()) return s;
  } else {
    if (Status s = CreateNew(); !s.ok()) return s;
  }
  last_sync_ = env_->Now();
  return Status::Ok();
}

Status DB::Impl::CreateNew() {
  // An interrupted creation leaves at most a segment header behind. Anything
  // larger means the MANIFEST of a real database has gone missing.
  std::vector<std::string> names;
  if (Status s = env_->ListDir(path_, &names); !s.ok()) return s;
  for (const std::string& name : names) {
    uint64_t id = 0;
    if (!ParseSegmentFileName(name, &id)) continue;
    std::unique_ptr<File> file;
    uint64_t size = 0;
    if (Status s = env_->OpenFile(PathOf(name), Env::OpenMode::kReadOnly, &file); !s.ok()) return s;
    if (Status s = file->Size(&size); !s.ok()) return s;
    if (size > kSegmentHeaderSize) {
      return Status::Corruption("MANIFEST is missing but " + name + " contains data");
    }
  }

  // Done even if the directory already existed, since an earlier attempt may
  // have crashed before syncing it.
  if (Status s = KV_SYNC("create.parent_dir", env_->SyncDir(ParentDir(path_))); !s.ok()) return s;
  std::unique_ptr<Segment> seg;
  if (Status s = CreateSegment(next_segment_id_++, &seg); !s.ok()) return s;
  if (Status s = CommitManifest({{.id = seg->id}}); !s.ok()) return s;
  order_ = {seg->id};
  segments_[seg->id] = std::move(seg);
  return Status::Ok();
}

Status DB::Impl::ReadManifest(Manifest* out) {
  std::unique_ptr<File> file;
  uint64_t size = 0;
  if (Status s = env_->OpenFile(PathOf(kManifestName), Env::OpenMode::kReadOnly, &file); !s.ok()) {
    return s;
  }
  if (Status s = file->Size(&size); !s.ok()) return s;
  if (size > kMaxManifestSize) return Status::Corruption("MANIFEST: too large");
  std::string text(static_cast<size_t>(size), '\0');
  size_t n = 0;
  if (Status s = file->ReadAt(0, text.size(), text.data(), &n); !s.ok()) return s;
  text.resize(n);
  return DecodeManifest(text, out);
}

Status DB::Impl::Recover(const Manifest& manifest) {
  // Check every file before spending time on scanning.
  for (const ManifestSegment& entry : manifest.segments) {
    const std::string name = SegmentFileName(entry.id);
    bool exists = false;
    if (Status s = env_->FileExists(PathOf(entry.id), &exists); !s.ok()) return s;
    if (!exists) return Status::Corruption(name + ": listed in MANIFEST but missing");
    auto seg = std::make_unique<Segment>();
    seg->id = entry.id;
    const auto mode = entry.sealed ? Env::OpenMode::kReadOnly : Env::OpenMode::kReadWrite;
    if (Status s = env_->OpenFile(PathOf(entry.id), mode, &seg->file); !s.ok()) return s;
    if (Status s = seg->file->Size(&seg->size); !s.ok()) return s;
    if (entry.sealed && seg->size != entry.size) {
      return Status::Corruption(name + ": size differs from MANIFEST");
    }
    if (Status s = CheckSegmentHeader(*seg->file, entry.id); !s.ok()) return s;
    order_.push_back(entry.id);
    segments_[entry.id] = std::move(seg);
  }

  uint64_t last_seq = 0;
  for (const ManifestSegment& entry : manifest.segments) {
    Segment& seg = *segments_.at(entry.id);
    if (Status s = ScanSegment(seg, entry.sealed, manifest.sync_mode, &last_seq); !s.ok()) return s;
  }
  next_segment_id_ = manifest.next_segment_id;
  next_seq_ = std::max(manifest.next_seq, last_seq + 1);

  // Records just read may exist only in the page cache if the last process was
  // killed. Make them durable before anyone can see them. This also persists a
  // truncation, so dropped bytes can never reappear behind new records.
  if (Status s = KV_SYNC("recover.active", active().file->SyncData()); !s.ok()) return s;

  // The last process may also have been killed after renaming MANIFEST but
  // before syncing the directory. Power loss could then bring back the previous
  // MANIFEST, so its files must not be touched until the rename is durable.
  if (Status s = KV_SYNC("recover.dir", env_->SyncDir(path_)); !s.ok()) return s;

  // Only now, with all data verified, is it safe to delete anything.
  if (Status s = RemoveOrphans(); !s.ok()) return s;

  if (manifest.sync_mode != options_.sync_mode) {
    std::vector<ManifestSegment> entries = SealedManifestEntries();
    entries.push_back({.id = active().id});
    if (Status s = CommitManifest(std::move(entries)); !s.ok()) return s;
  }
  return Status::Ok();
}

Status DB::Impl::ScanSegment(Segment& seg, bool sealed, SyncMode mode, uint64_t* last_seq) {
  SegmentScanner scanner(*seg.file, kSegmentHeaderSize, seg.size);
  for (;;) {
    switch (scanner.Next()) {
      case SegmentScanner::Result::kEnd: return Status::Ok();
      case SegmentScanner::Result::kError: return scanner.status();
      case SegmentScanner::Result::kInvalid:
        if (sealed) {
          return Status::Corruption(SegmentFileName(seg.id) + ": invalid record at offset " +
                                    std::to_string(scanner.offset()));
        }
        return RecoverTail(seg, scanner, mode, *last_seq);
      case SegmentScanner::Result::kRecord: break;
    }
    const RecordHeader& header = scanner.header();
    if (header.seq <= *last_seq) {
      // The checksum is valid, so this is not an interrupted write.
      return Status::Corruption(SegmentFileName(seg.id) + ": sequence number out of order at " +
                                std::to_string(scanner.offset()));
    }
    *last_seq = header.seq;
    ++stats_.recovered_records;
    Apply(header.type, scanner.key(),
          {seg.id, scanner.offset(), static_cast<uint32_t>(header.record_size())});
  }
}

Status DB::Impl::RecoverTail(Segment& seg, SegmentScanner& scanner, SyncMode mode,
                             uint64_t last_seq) {
  const uint64_t valid_end = scanner.offset();
  if (mode == SyncMode::kAlways) {
    // Each record was synced before the next was started, so an interrupted
    // write can only be the last thing in the file. A valid record after the
    // damage means acknowledged data was corrupted.
    bool found = false;
    if (Status s = scanner.FindLaterRecord(last_seq, &found); !s.ok()) return s;
    if (found) {
      return Status::Corruption(SegmentFileName(seg.id) + ": damaged record at offset " +
                                std::to_string(valid_end) + " is followed by valid records");
    }
  }
  stats_.dropped_tail_bytes = seg.size - valid_end;
  if (Status s = seg.file->Truncate(valid_end); !s.ok()) return s;
  seg.size = valid_end;
  return Status::Ok();  // the caller syncs the file
}

Status DB::Impl::RemoveOrphans() {
  std::vector<std::string> names;
  if (Status s = env_->ListDir(path_, &names); !s.ok()) return s;
  for (const std::string& name : names) {
    uint64_t id = 0;
    const bool orphan =
        name == kManifestTmpName || (ParseSegmentFileName(name, &id) && !segments_.contains(id));
    // A failure only wastes space, and the next open tries again.
    if (orphan && env_->Remove(PathOf(name)).ok()) ++stats_.removed_orphans;
  }
  return Status::Ok();
}

// --- Reads and writes -------------------------------------------------------

void DB::Impl::Apply(RecordType type, std::string_view key, const Location& loc) {
  const auto it = index_.find(key);
  if (it != index_.end()) segments_.at(it->second.segment_id)->live_bytes -= it->second.record_size;
  if (type == RecordType::kTombstone) {
    if (it != index_.end()) index_.erase(it);
    return;
  }
  segments_.at(loc.segment_id)->live_bytes += loc.record_size;
  if (it != index_.end()) {
    it->second = loc;
  } else {
    index_.emplace(std::string(key), loc);
  }
}

Status DB::Impl::CheckWritable() const {
  if (closed_) return Status::InvalidArgument("database is closed");
  if (!failure_.ok()) {
    return Status::ReadOnly("writes are disabled after an earlier error: " + failure_.message());
  }
  return Status::Ok();
}

Status DB::Impl::Fail(Status s) {
  if (failure_.ok()) failure_ = s;
  return s;
}

Status DB::Impl::SyncActive(Status sync_result) {
  if (!sync_result.ok()) return Fail(std::move(sync_result));
  dirty_ = false;
  last_sync_ = env_->Now();
  return Status::Ok();
}

Status DB::Impl::Write(RecordType type, std::string_view key, std::string_view value) {
  if (Status s = CheckWritable(); !s.ok()) return s;
  const uint64_t record_size = kRecordHeaderSize + key.size() + value.size();

  if (active().size > kSegmentHeaderSize && active().size + record_size > options_.segment_size) {
    if (Status s = Rotate(); !s.ok()) return s;
    if (options_.auto_compact && ShouldCompact()) {
      stats_.last_auto_compaction = CompactSealed();
      if (!failure_.ok()) return stats_.last_auto_compaction;
    }
  }

  write_buffer_.clear();
  EncodeRecord(type, next_seq_, key, value, &write_buffer_);
  Segment& seg = active();
  if (Status s = seg.file->Append(write_buffer_); !s.ok()) return Fail(std::move(s));
  if (write_buffer_.capacity() > kKeptBufferSize) std::string().swap(write_buffer_);
  dirty_ = true;

  if (options_.sync_mode == SyncMode::kAlways) {
    if (Status s = SyncActive(KV_SYNC("write.always", seg.file->SyncData())); !s.ok()) return s;
  } else if (env_->Now() - last_sync_ >= options_.sync_interval) {
    if (Status s = SyncActive(KV_SYNC("write.interval", seg.file->SyncData())); !s.ok()) return s;
  }

  // Only now is the write allowed to become visible.
  Apply(type, key, {seg.id, seg.size, static_cast<uint32_t>(record_size)});
  seg.size += record_size;
  ++next_seq_;
  return Status::Ok();
}

Status DB::Impl::Delete(std::string_view key) {
  if (Status s = CheckWritable(); !s.ok()) return s;
  if (!index_.contains(key)) return Status::Ok();
  return Write(RecordType::kTombstone, key, {});
}

Status DB::Impl::Get(std::string_view key, std::string* value) const {
  if (closed_) return Status::InvalidArgument("database is closed");
  const auto it = index_.find(key);
  if (it == index_.end()) return Status::NotFound();
  const Location& loc = it->second;

  read_buffer_.resize(loc.record_size);
  size_t n = 0;
  const File& file = *segments_.at(loc.segment_id)->file;
  if (Status s = file.ReadAt(loc.offset, loc.record_size, read_buffer_.data(), &n); !s.ok()) {
    return s;
  }
  const std::string_view record(read_buffer_.data(), n);
  RecordHeader header;
  if (n != loc.record_size || !DecodeRecordHeader(record.data(), &header) ||
      header.record_size() != n || !VerifyRecord(record) || header.type != RecordType::kPut ||
      record.substr(kRecordHeaderSize, header.key_len) != key) {
    return Status::Corruption(SegmentFileName(loc.segment_id) + ": damaged record at offset " +
                              std::to_string(loc.offset));
  }
  value->assign(record.substr(kRecordHeaderSize + header.key_len));
  if (read_buffer_.capacity() > kKeptBufferSize) std::string().swap(read_buffer_);
  return Status::Ok();
}

Status DB::Impl::Sync() {
  if (Status s = CheckWritable(); !s.ok()) return s;
  if (!dirty_) return Status::Ok();
  return SyncActive(KV_SYNC("sync.explicit", active().file->SyncData()));
}

Status DB::Impl::Close() {
  if (closed_) return Status::Ok();
  Status result = failure_;
  if (result.ok() && dirty_) {
    result = SyncActive(KV_SYNC("close.active", active().file->SyncData()));
  }
  closed_ = true;
  index_.clear();
  segments_.clear();
  order_.clear();
  lock_.reset();
  return result;
}

Stats DB::Impl::GetStats() const {
  Stats stats = stats_;
  stats.live_keys = index_.size();
  stats.segments = segments_.size();
  stats.next_seq = next_seq_;
  for (const auto& [id, seg] : segments_) {
    stats.disk_bytes += seg->size;
    stats.live_bytes += seg->live_bytes;
  }
  return stats;
}

// --- Segments and the manifest ----------------------------------------------

Status DB::Impl::CreateSegment(uint64_t id, std::unique_ptr<Segment>* out) {
  auto seg = std::make_unique<Segment>();
  seg->id = id;
  seg->size = kSegmentHeaderSize;
  if (Status s = env_->OpenFile(PathOf(id), Env::OpenMode::kCreate, &seg->file); !s.ok()) return s;
  Status s = seg->file->Append(EncodeSegmentHeader(id));
  if (s.ok()) s = KV_SYNC("segment.file", seg->file->Sync());
  if (!s.ok()) {
    (void)env_->Remove(PathOf(id));  // not listed anywhere, so harmless if it stays
    return s;
  }
  if (s = KV_SYNC("segment.dir", env_->SyncDir(path_)); !s.ok()) return Fail(std::move(s));
  *out = std::move(seg);
  return Status::Ok();
}

Status DB::Impl::CommitManifest(std::vector<ManifestSegment> segments) {
  Manifest manifest;
  manifest.sync_mode = options_.sync_mode;
  manifest.next_segment_id = next_segment_id_;
  manifest.next_seq = next_seq_;
  manifest.segments = std::move(segments);

  const std::string tmp = PathOf(kManifestTmpName);
  std::unique_ptr<File> file;
  if (Status s = env_->OpenFile(tmp, Env::OpenMode::kCreate, &file); !s.ok()) return s;
  Status s = file->Append(EncodeManifest(manifest));
  if (s.ok()) s = KV_SYNC("manifest.file", file->Sync());
  if (!s.ok()) {
    (void)env_->Remove(tmp);
    return s;  // the old manifest is untouched
  }
  // From here on an error leaves it unclear which manifest is durable.
  if (s = env_->Rename(tmp, PathOf(kManifestName)); !s.ok()) return Fail(std::move(s));
  if (s = KV_SYNC("manifest.dir", env_->SyncDir(path_)); !s.ok()) return Fail(std::move(s));
  return Status::Ok();
}

std::vector<ManifestSegment> DB::Impl::SealedManifestEntries() const {
  std::vector<ManifestSegment> entries;
  for (size_t i = 0; i + 1 < order_.size(); ++i) {
    entries.push_back({.id = order_[i], .sealed = true, .size = segments_.at(order_[i])->size});
  }
  return entries;
}

Status DB::Impl::Rotate() {
  if (dirty_) {
    if (Status s = SyncActive(KV_SYNC("rotate.active", active().file->SyncData())); !s.ok()) {
      return s;
    }
  }
  std::unique_ptr<Segment> next;
  if (Status s = CreateSegment(next_segment_id_++, &next); !s.ok()) return s;

  std::vector<ManifestSegment> entries = SealedManifestEntries();
  entries.push_back({.id = active().id, .sealed = true, .size = active().size});
  entries.push_back({.id = next->id});
  if (Status s = CommitManifest(std::move(entries)); !s.ok()) {
    if (failure_.ok()) (void)env_->Remove(PathOf(next->id));
    return s;
  }
  last_sync_ = env_->Now();
  order_.push_back(next->id);
  segments_[next->id] = std::move(next);
  ++stats_.rotations;
  return Status::Ok();
}

// --- Compaction -------------------------------------------------------------

bool DB::Impl::ShouldCompact() const {
  uint64_t total = 0;
  uint64_t live = 0;
  for (size_t i = 0; i + 1 < order_.size(); ++i) {
    const Segment& seg = *segments_.at(order_[i]);
    total += seg.size - kSegmentHeaderSize;
    live += seg.live_bytes;
  }
  return total > 0 && static_cast<double>(total - live) >=
                          options_.compaction_garbage_ratio * static_cast<double>(total);
}

Status DB::Impl::Compact() {
  if (Status s = CheckWritable(); !s.ok()) return s;
  if (active().size > kSegmentHeaderSize) {
    if (Status s = Rotate(); !s.ok()) return s;
  }
  return CompactSealed();
}

// Requires an empty active segment. Otherwise a sealed value could be dropped
// in favour of a newer one that is not yet durable, and power loss would lose
// both.
Status DB::Impl::CompactSealed() {
  if (order_.size() == 1) return Status::Ok();

  std::vector<std::unique_ptr<Segment>> outputs;
  std::vector<std::pair<Location*, Location>> moves;
  Status s = WriteCompacted(&outputs, &moves);
  if (s.ok()) {
    std::vector<ManifestSegment> entries;
    for (const auto& seg : outputs) {
      entries.push_back({.id = seg->id, .sealed = true, .size = seg->size});
    }
    entries.push_back({.id = active().id});
    s = CommitManifest(std::move(entries));
  }
  if (!s.ok()) {
    // If the commit is uncertain, both sets of files must stay.
    if (failure_.ok()) {
      for (const auto& seg : outputs) (void)env_->Remove(PathOf(seg->id));
    }
    return s;
  }

  const uint64_t active_id = order_.back();
  std::vector<uint64_t> old(order_.begin(), order_.end() - 1);
  order_.clear();
  for (auto& seg : outputs) {
    order_.push_back(seg->id);
    segments_[seg->id] = std::move(seg);
  }
  order_.push_back(active_id);
  for (const auto& [entry, loc] : moves) *entry = loc;
  for (uint64_t id : old) {
    segments_.erase(id);
    (void)env_->Remove(PathOf(id));  // if this fails, the next open removes it
  }
  ++stats_.compactions;
  return Status::Ok();
}

// Copies live records into new segments. On error, `*outputs` lists every file
// that was created.
Status DB::Impl::WriteCompacted(std::vector<std::unique_ptr<Segment>>* outputs,
                                std::vector<std::pair<Location*, Location>>* moves) {
  std::string buffer;
  const auto flush = [&] {
    Status s = outputs->back()->file->Append(buffer);
    buffer.clear();
    return s;
  };
  const auto finish = [&] {
    if (outputs->empty()) return Status::Ok();
    if (Status s = flush(); !s.ok()) return s;
    return KV_SYNC("compact.output_file", outputs->back()->file->Sync());
  };

  for (size_t i = 0; i + 1 < order_.size(); ++i) {
    const Segment& input = *segments_.at(order_[i]);
    SegmentScanner scanner(*input.file, kSegmentHeaderSize, input.size);
    for (;;) {
      const SegmentScanner::Result r = scanner.Next();
      if (r == SegmentScanner::Result::kEnd) break;
      if (r == SegmentScanner::Result::kError) return scanner.status();
      if (r == SegmentScanner::Result::kInvalid) {
        return Status::Corruption(SegmentFileName(input.id) + ": invalid record at offset " +
                                  std::to_string(scanner.offset()));
      }
      // Tombstones are never in the index, so they are dropped here too. That
      // is safe because every older segment is part of this compaction.
      const auto it = index_.find(scanner.key());
      if (it == index_.end() || it->second.segment_id != input.id ||
          it->second.offset != scanner.offset()) {
        continue;
      }

      const std::string_view record = scanner.record();
      if (outputs->empty() || (outputs->back()->size > kSegmentHeaderSize &&
                               outputs->back()->size + record.size() > options_.segment_size)) {
        if (Status s = finish(); !s.ok()) return s;
        auto seg = std::make_unique<Segment>();
        seg->id = next_segment_id_++;
        seg->size = kSegmentHeaderSize;
        const std::string path = PathOf(seg->id);
        if (Status s = env_->OpenFile(path, Env::OpenMode::kCreate, &seg->file); !s.ok()) return s;
        buffer = EncodeSegmentHeader(seg->id);
        outputs->push_back(std::move(seg));
      }
      Segment& output = *outputs->back();
      buffer += record;
      moves->emplace_back(&it->second, Location{output.id, output.size, it->second.record_size});
      output.size += record.size();
      output.live_bytes += record.size();
      if (buffer.size() >= kCompactionBufferSize) {
        if (Status s = flush(); !s.ok()) return s;
      }
    }
  }
  if (outputs->empty()) return Status::Ok();
  if (Status s = finish(); !s.ok()) return s;
  if (Status s = KV_SYNC("compact.output_dir", env_->SyncDir(path_)); !s.ok()) {
    return Fail(std::move(s));
  }
  return Status::Ok();
}

// --- Public wrapper ---------------------------------------------------------

DB::DB(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
DB::~DB() { (void)impl_->Close(); }

Status DB::Open(const std::string& path, const Options& options, std::unique_ptr<DB>* out) {
  out->reset();
  std::string clean = path;
  while (clean.size() > 1 && clean.back() == '/') clean.pop_back();
  if (clean.empty()) return Status::InvalidArgument("path is empty");
  if (options.segment_size <= kSegmentHeaderSize) {
    return Status::InvalidArgument("segment_size is too small");
  }
  if (!(options.compaction_garbage_ratio > 0 && options.compaction_garbage_ratio <= 1)) {
    return Status::InvalidArgument("compaction_garbage_ratio must be in (0, 1]");
  }
  if (options.sync_interval.count() < 0) {
    return Status::InvalidArgument("sync_interval must not be negative");
  }
  auto impl = std::make_unique<Impl>(std::move(clean), options);
  if (Status s = impl->Open(); !s.ok()) return s;
  out->reset(new DB(std::move(impl)));
  return Status::Ok();
}

Status DB::Put(std::string_view key, std::string_view value) {
  if (key.empty() || key.size() > kMaxKeySize) {
    return Status::InvalidArgument("key must be 1 to " + std::to_string(kMaxKeySize) + " bytes");
  }
  if (value.size() > kMaxValueSize) {
    return Status::InvalidArgument("value exceeds " + std::to_string(kMaxValueSize) + " bytes");
  }
  return impl_->Write(RecordType::kPut, key, value);
}

Status DB::Get(std::string_view key, std::string* value) const { return impl_->Get(key, value); }
Status DB::Delete(std::string_view key) { return impl_->Delete(key); }
Status DB::Sync() { return impl_->Sync(); }
Status DB::Compact() { return impl_->Compact(); }
Status DB::Close() { return impl_->Close(); }
Stats DB::GetStats() const { return impl_->GetStats(); }

}  // namespace kv

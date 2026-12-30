#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <system_error>

#include "kv/env.h"

namespace kv {
namespace {

Status Error(const std::string& what, const std::string& path) {
  const int err = errno;
  return Status::IOError(what + " " + path + ": " + std::generic_category().message(err));
}

// Retries a system call interrupted by a signal.
template <typename F>
auto Retry(F f) {
  decltype(f()) r;
  do {
    r = f();
  } while (r < 0 && errno == EINTR);
  return r;
}

class PosixFile final : public File {
 public:
  PosixFile(int fd, std::string path) : fd_(fd), path_(std::move(path)) {}
  ~PosixFile() override { ::close(fd_); }
  PosixFile(const PosixFile&) = delete;
  PosixFile& operator=(const PosixFile&) = delete;

  Status Append(std::string_view data) override {
    while (!data.empty()) {
      const ssize_t n = Retry([&] { return ::write(fd_, data.data(), data.size()); });
      if (n < 0) return Error("write", path_);
      data.remove_prefix(static_cast<size_t>(n));
    }
    return Status::Ok();
  }

  Status ReadAt(uint64_t offset, size_t n, char* out, size_t* bytes_read) const override {
    *bytes_read = 0;
    while (*bytes_read < n) {
      const ssize_t r = Retry([&] {
        return ::pread(fd_, out + *bytes_read, n - *bytes_read,
                       static_cast<off_t>(offset + *bytes_read));
      });
      if (r < 0) return Error("read", path_);
      if (r == 0) break;
      *bytes_read += static_cast<size_t>(r);
    }
    return Status::Ok();
  }

  Status Truncate(uint64_t size) override {
    const int r = Retry([&] { return ::ftruncate(fd_, static_cast<off_t>(size)); });
    return r < 0 ? Error("truncate", path_) : Status::Ok();
  }

  // Never retried, not even on EINTR: a failed sync may already have discarded
  // the dirty pages, so a second call could succeed without writing them.
  Status SyncData() override {
    return ::fdatasync(fd_) < 0 ? Error("fdatasync", path_) : Status::Ok();
  }
  Status Sync() override { return ::fsync(fd_) < 0 ? Error("fsync", path_) : Status::Ok(); }

  Status Size(uint64_t* size) const override {
    struct stat st;
    if (::fstat(fd_, &st) < 0) return Error("stat", path_);
    *size = static_cast<uint64_t>(st.st_size);
    return Status::Ok();
  }

 private:
  const int fd_;
  const std::string path_;
};

class PosixLock final : public FileLock {
 public:
  explicit PosixLock(int fd) : fd_(fd) {}
  ~PosixLock() override { ::close(fd_); }  // releases the flock
  PosixLock(const PosixLock&) = delete;
  PosixLock& operator=(const PosixLock&) = delete;

 private:
  const int fd_;
};

class PosixEnv final : public Env {
 public:
  Status OpenFile(const std::string& path, OpenMode mode, std::unique_ptr<File>* out) override {
    int flags = O_CLOEXEC;
    switch (mode) {
      case OpenMode::kCreate: flags |= O_RDWR | O_APPEND | O_CREAT | O_TRUNC; break;
      case OpenMode::kReadWrite: flags |= O_RDWR | O_APPEND; break;
      case OpenMode::kReadOnly: flags |= O_RDONLY; break;
    }
    const int fd = Retry([&] { return ::open(path.c_str(), flags, 0644); });
    if (fd < 0) return Error("open", path);
    *out = std::make_unique<PosixFile>(fd, path);
    return Status::Ok();
  }

  Status FileExists(const std::string& path, bool* exists) override {
    struct stat st;
    *exists = ::stat(path.c_str(), &st) == 0;
    return *exists || errno == ENOENT ? Status::Ok() : Error("stat", path);
  }

  Status ListDir(const std::string& path, std::vector<std::string>* names) override {
    names->clear();
    DIR* dir = ::opendir(path.c_str());
    if (dir == nullptr) return Error("open directory", path);
    errno = 0;
    while (const dirent* entry = ::readdir(dir)) {
      const std::string name = entry->d_name;
      if (name != "." && name != "..") names->push_back(name);
      errno = 0;
    }
    const Status s = errno != 0 ? Error("read directory", path) : Status::Ok();
    ::closedir(dir);
    return s;
  }

  Status CreateDir(const std::string& path) override {
    return ::mkdir(path.c_str(), 0755) < 0 ? Error("create directory", path) : Status::Ok();
  }

  Status SyncDir(const std::string& path) override {
    const int fd = Retry([&] { return ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); });
    if (fd < 0) return Error("open directory", path);
    const Status s = ::fsync(fd) < 0 ? Error("fsync directory", path) : Status::Ok();
    ::close(fd);
    return s;
  }

  Status Rename(const std::string& from, const std::string& to) override {
    return ::rename(from.c_str(), to.c_str()) < 0 ? Error("rename", from) : Status::Ok();
  }

  Status Remove(const std::string& path) override {
    return ::unlink(path.c_str()) < 0 ? Error("remove", path) : Status::Ok();
  }

  Status LockFile(const std::string& path, std::unique_ptr<FileLock>* out) override {
    const int fd = Retry([&] { return ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644); });
    if (fd < 0) return Error("open", path);
    if (Retry([&] { return ::flock(fd, LOCK_EX | LOCK_NB); }) < 0) {
      const Status s = errno == EWOULDBLOCK ? Status::Busy("database is already open: " + path)
                                            : Error("lock", path);
      ::close(fd);
      return s;
    }
    *out = std::make_unique<PosixLock>(fd);
    return Status::Ok();
  }

  std::chrono::nanoseconds Now() override {
    return std::chrono::steady_clock::now().time_since_epoch();
  }
};

}  // namespace

Env* Env::Default() {
  static PosixEnv* const env = new PosixEnv;
  return env;
}

}  // namespace kv

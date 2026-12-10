// PosixEnv: the real file system. Every fsync in the engine is an explicit Sync()/SyncDir() call
// into this file; nothing here syncs implicitly.
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>

#include "lsm/env.h"
#include "util/failpoint.h"

namespace lsm {
namespace {

Status PosixError(const std::string& ctx, int err) {
  return Status::IOError(ctx + ": " + std::strerror(err));
}

// A read-only mapping of a whole table file. Table files are immutable once written, so the mapping never sees
// the file change; it is unmapped when the last reader (file object or block view) lets go.
struct Mapping {
  Mapping(void* b, size_t l) : base(static_cast<const char*>(b)), len(l) {}
  ~Mapping() { ::munmap(const_cast<char*>(base), len); }
  const char* base;
  size_t len;
};

class PosixRandomAccessFile : public RandomAccessFile {
 public:
  PosixRandomAccessFile(std::string name, int fd, std::shared_ptr<Mapping> map = nullptr)
      : name_(std::move(name)), fd_(fd), map_(std::move(map)) {}
  ~PosixRandomAccessFile() override { ::close(fd_); }
  bool IsMapped() const override { return map_ != nullptr; }
  bool ReadMapped(uint64_t offset, size_t n, Slice* result, std::shared_ptr<const void>* keep) const override {
    if (!map_) return false;
    const size_t start = offset > map_->len ? map_->len : static_cast<size_t>(offset);
    *result = Slice(map_->base + start, n < map_->len - start ? n : map_->len - start);
    *keep = map_;
    return true;
  }
  Status Read(uint64_t offset, size_t n, char* scratch, Slice* result) const override {
    if (map_) {  // no system call: copy out of the mapping
      Slice view;
      std::shared_ptr<const void> unused;
      ReadMapped(offset, n, &view, &unused);
      if (view.size() > 0) std::memcpy(scratch, view.data(), view.size());
      *result = Slice(scratch, view.size());
      return Status::OK();
    }
    size_t got = 0;
    while (got < n) {  // pread may return short counts; loop until n bytes or EOF
      ssize_t r = ::pread(fd_, scratch + got, n - got, static_cast<off_t>(offset + got));
      if (r < 0) {
        if (errno == EINTR) continue;
        *result = Slice(scratch, got);
        return PosixError(name_, errno);
      }
      if (r == 0) break;
      got += static_cast<size_t>(r);
    }
    *result = Slice(scratch, got);
    return Status::OK();
  }

 private:
  std::string name_;
  int fd_;
  std::shared_ptr<Mapping> map_;
};

class PosixWritableFile : public WritableFile {
 public:
  PosixWritableFile(std::string name, int fd) : name_(std::move(name)), fd_(fd) {
    buf_.reserve(kBufSize);
#ifdef LSM_FAILPOINTS
    // Torn-write failpoints (crash build only): a WAL or MANIFEST append that dies half way through write(2).
    auto ends_with = [&](const char* suf) {
      const size_t n = std::strlen(suf);
      return name_.size() >= n && name_.compare(name_.size() - n, n, suf) == 0;
    };
    if (ends_with(".log")) torn_site_ = "wal_torn_write";
    else if (name_.find("/MANIFEST-") != std::string::npos) torn_site_ = "manifest_torn_write";
#endif
  }
  ~PosixWritableFile() override {
    if (fd_ >= 0) {
      (void)Close();
    }
  }
  Status Append(const Slice& data) override {
    if (buf_.size() + data.size() <= kBufSize) {
      buf_.append(data.data(), data.size());
      return Status::OK();
    }
    Status s = Flush();
    if (!s.ok()) return s;
    if (data.size() < kBufSize) {
      buf_.append(data.data(), data.size());
      return Status::OK();
    }
    return WriteAll(data.data(), data.size());  // large append: straight to the kernel
  }
  Status Flush() override {
    if (buf_.empty()) return Status::OK();
#ifdef LSM_FAILPOINTS
    if (torn_site_) {
      size_t keep;
      if (FailpointTornWrite(torn_site_, buf_.size(), &keep)) {
        (void)WriteAll(buf_.data(), keep);  // a strict prefix reaches the file, then the process dies
        FailpointDie(torn_site_);
      }
    }
#endif
    Status s = WriteAll(buf_.data(), buf_.size());
    buf_.clear();
    return s;
  }
  Status Sync() override {
    // fdatasync is enough: we never rely on mtime, and a file's size change is part of its data.
    // Not retried on failure (the kernel may have dropped the dirty pages; see SPEC 4.9 rule 9).
    if (::fdatasync(fd_) != 0) return PosixError(name_, errno);
    return Status::OK();
  }
  Status Close() override {
    Status s = Flush();
    if (fd_ >= 0) {
      if (::close(fd_) != 0 && s.ok()) s = PosixError(name_, errno);
      fd_ = -1;
    }
    return s;
  }

 private:
  static constexpr size_t kBufSize = 64 * 1024;
  Status WriteAll(const char* p, size_t n) {
    while (n > 0) {
      ssize_t w = ::write(fd_, p, n);
      if (w < 0) {
        if (errno == EINTR) continue;
        return PosixError(name_, errno);
      }
      p += w;
      n -= static_cast<size_t>(w);
    }
    return Status::OK();
  }
  std::string name_;
  int fd_;
  std::string buf_;
#ifdef LSM_FAILPOINTS
  const char* torn_site_ = nullptr;
#endif
};

class PosixFileLock : public FileLock {
 public:
  explicit PosixFileLock(int fd) : fd_(fd) {}
  ~PosixFileLock() override { ::close(fd_); }  // closing the descriptor releases the flock
 private:
  int fd_;
};

class PosixEnv : public Env {
 public:
  Status NewRandomAccessFile(const std::string& name, std::unique_ptr<RandomAccessFile>* out) override {
    return NewRandomAccessFile(name, false, out);
  }
  Status NewRandomAccessFile(const std::string& name, bool prefer_mmap, std::unique_ptr<RandomAccessFile>* out) override {
    int fd = ::open(name.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return PosixError(name, errno);
    std::shared_ptr<Mapping> map;
    struct stat st;
    if (prefer_mmap && ::fstat(fd, &st) == 0 && st.st_size > 0) {
      void* base = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_SHARED, fd, 0);
      if (base != MAP_FAILED) map = std::make_shared<Mapping>(base, static_cast<size_t>(st.st_size));
      // else: fall back to pread (e.g. address space or map-count limit)
    }
    *out = std::make_unique<PosixRandomAccessFile>(name, fd, std::move(map));
    return Status::OK();
  }
  Status NewWritableFile(const std::string& name, std::unique_ptr<WritableFile>* out) override {
    int fd = ::open(name.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return PosixError(name, errno);
    *out = std::make_unique<PosixWritableFile>(name, fd);
    return Status::OK();
  }
  bool FileExists(const std::string& name) override { return ::access(name.c_str(), F_OK) == 0; }
  Status GetChildren(const std::string& dir, std::vector<std::string>* names) override {
    names->clear();
    DIR* d = ::opendir(dir.c_str());
    if (!d) return PosixError(dir, errno);
    while (dirent* e = ::readdir(d)) {
      if (std::strcmp(e->d_name, ".") != 0 && std::strcmp(e->d_name, "..") != 0) names->emplace_back(e->d_name);
    }
    ::closedir(d);
    return Status::OK();
  }
  Status DeleteFile(const std::string& name) override {
    if (::unlink(name.c_str()) != 0) return PosixError(name, errno);
    return Status::OK();
  }
  Status CreateDir(const std::string& dir) override {
    if (::mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) return PosixError(dir, errno);
    return Status::OK();
  }
  Status RenameFile(const std::string& from, const std::string& to) override {
    if (::rename(from.c_str(), to.c_str()) != 0) return PosixError(from, errno);
    return Status::OK();
  }
  Status SyncDir(const std::string& dir) override {
    int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return PosixError(dir, errno);
    Status s;
    if (::fsync(fd) != 0) s = PosixError(dir, errno);
    ::close(fd);
    return s;
  }
  Status GetFileSize(const std::string& name, uint64_t* size) override {
    struct stat st;
    if (::stat(name.c_str(), &st) != 0) return PosixError(name, errno);
    *size = static_cast<uint64_t>(st.st_size);
    return Status::OK();
  }
  Status LockFile(const std::string& name, std::unique_ptr<FileLock>* lock) override {
    int fd = ::open(name.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return PosixError(name, errno);
    // flock is per open file description, so a second Open of the same directory in the same
    // process is refused too, which is what we want (one DB object per directory).
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
      int e = errno;
      ::close(fd);
      return Status::IOError("lock " + name + ": " + (e == EWOULDBLOCK ? "already held" : std::strerror(e)));
    }
    *lock = std::make_unique<PosixFileLock>(fd);
    return Status::OK();
  }
  uint64_t NowMicros() override {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
  }
  void SleepForMicros(uint64_t micros) override { std::this_thread::sleep_for(std::chrono::microseconds(micros)); }
};

}  // namespace

Env* Env::Default() {
  static PosixEnv env;  // never destroyed before exit; background threads may still use it
  return &env;
}

Status ReadFileToString(Env* env, const std::string& name, std::string* out) {
  out->clear();
  uint64_t size = 0;
  Status s = env->GetFileSize(name, &size);
  if (!s.ok()) return s;
  std::unique_ptr<RandomAccessFile> f;
  s = env->NewRandomAccessFile(name, &f);
  if (!s.ok()) return s;
  out->resize(size);
  Slice r;
  s = f->Read(0, size, out->data(), &r);
  if (!s.ok()) return s;
  out->resize(r.size());  // file may have been shorter than stat said (concurrent truncate): keep what we got
  return Status::OK();
}

}  // namespace lsm

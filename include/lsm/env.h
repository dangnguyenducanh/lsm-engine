// Env: every file operation the engine does goes through here. Reason: one place where each fsync
// is an explicit call, and a test environment can replace it (see testutil/fault_env.h).
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "lsm/slice.h"
#include "lsm/status.h"

namespace lsm {

// Positional reads; safe to call from several threads.
class RandomAccessFile {
 public:
  virtual ~RandomAccessFile() = default;
  // Reads up to n bytes at offset into scratch; *result points into scratch. Short read only at EOF.
  virtual Status Read(uint64_t offset, size_t n, char* scratch, Slice* result) const = 0;
  // Zero-copy variant for memory-mapped files: points *result at the bytes in the mapping (clamped at EOF) and sets
  // *keep to a handle whose lifetime pins the mapping. Returns false when the file is not mapped; callers use Read.
  virtual bool ReadMapped(uint64_t offset, size_t n, Slice* result, std::shared_ptr<const void>* keep) const {
    (void)offset; (void)n; (void)result; (void)keep;
    return false;
  }
  virtual bool IsMapped() const { return false; }
};

// Append-only file with a user-space buffer.
//   Append: buffer (or write through when large). Flush: write(2) everything buffered, so it survives
//   a process kill. Sync: fdatasync only; it does NOT touch the buffer, so another thread may call it
//   while the owner appends, as long as the owner called Flush() for the data it wants covered.
class WritableFile {
 public:
  virtual ~WritableFile() = default;
  virtual Status Append(const Slice& data) = 0;
  virtual Status Flush() = 0;
  virtual Status Sync() = 0;
  virtual Status Close() = 0;  // flushes, then closes the descriptor
};

class FileLock {
 public:
  virtual ~FileLock() = default;
};

class Env {
 public:
  virtual ~Env() = default;
  static Env* Default();  // PosixEnv, process-lifetime singleton

  virtual Status NewRandomAccessFile(const std::string& name, std::unique_ptr<RandomAccessFile>* out) = 0;
  // Same, but may memory-map the file when prefer_mmap is set. Envs that cannot map just open it normally.
  virtual Status NewRandomAccessFile(const std::string& name, bool prefer_mmap, std::unique_ptr<RandomAccessFile>* out) {
    (void)prefer_mmap;
    return NewRandomAccessFile(name, out);
  }
  virtual Status NewWritableFile(const std::string& name, std::unique_ptr<WritableFile>* out) = 0;  // create/truncate
  virtual bool FileExists(const std::string& name) = 0;
  virtual Status GetChildren(const std::string& dir, std::vector<std::string>* names) = 0;  // names only
  virtual Status DeleteFile(const std::string& name) = 0;
  virtual Status CreateDir(const std::string& dir) = 0;  // ok if it already exists
  virtual Status RenameFile(const std::string& from, const std::string& to) = 0;
  virtual Status SyncDir(const std::string& dir) = 0;
  virtual Status GetFileSize(const std::string& name, uint64_t* size) = 0;
  virtual Status LockFile(const std::string& name, std::unique_ptr<FileLock>* lock) = 0;  // flock, non-blocking
  virtual uint64_t NowMicros() = 0;
  virtual void SleepForMicros(uint64_t micros) = 0;
};

// Reads a whole file (WAL, MANIFEST, CURRENT). WALs are bounded by the write buffer plus one batch.
Status ReadFileToString(Env* env, const std::string& name, std::string* out);

}  // namespace lsm

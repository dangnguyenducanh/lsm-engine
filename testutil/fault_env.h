// FaultEnv: an in-memory file system that models what a power loss does to unsynced data (SPEC M5b).
//
// What it tracks, per file ("inode"): all bytes handed to the kernel (`data`, i.e. after WritableFile::Flush)
// and how many of them are durable (`synced`, advanced by Sync). For the namespace it keeps two maps: the
// live one the process sees and the durable one, plus a list of directory operations (create, rename,
// delete) that have not been covered by a SyncDir yet.
//
// Crash(rng) turns the live state into what a machine could find after losing power:
//   - a random prefix of the pending directory operations took effect (journals apply them in order);
//   - every surviving file keeps its synced bytes plus a random prefix of its unsynced bytes, and the kept
//     unsynced tail may be replaced by zeros or garbage (a file whose size grew but whose data never landed);
//   - the process is gone: open handles and locks vanish.
//
// What it does NOT model (README "Limits"): reordering of writes inside one file (the kept part is always a
// prefix), torn sectors, disks that lie about fsync, ext4 details such as delayed allocation.
//
// To crash at an exact point: CrashAfterOps(n) makes the n-th mutating call from now (and every later one)
// fail with IOError and change nothing, as if the machine died at that call. The test then destroys the DB
// (its threads see errors and stop), and calls Crash(rng) to resolve the durable state.
#pragma once
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "lsm/env.h"
#include "util/random.h"

namespace lsm::testutil {

class FaultEnv : public Env {
 public:
  FaultEnv() = default;

  // ---- Env ----
  Status NewRandomAccessFile(const std::string& name, std::unique_ptr<RandomAccessFile>* out) override;
  Status NewWritableFile(const std::string& name, std::unique_ptr<WritableFile>* out) override;
  bool FileExists(const std::string& name) override;
  Status GetChildren(const std::string& dir, std::vector<std::string>* names) override;
  Status DeleteFile(const std::string& name) override;
  Status CreateDir(const std::string& dir) override;
  Status RenameFile(const std::string& from, const std::string& to) override;
  Status SyncDir(const std::string& dir) override;
  Status GetFileSize(const std::string& name, uint64_t* size) override;
  Status LockFile(const std::string& name, std::unique_ptr<FileLock>* lock) override;
  uint64_t NowMicros() override;
  void SleepForMicros(uint64_t micros) override;

  // ---- crash control ----
  void FreezeNow();                 // every mutating call fails from now on
  void CrashAfterOps(uint64_t n);   // freeze when the n-th mutating call from now is attempted (n >= 1)
  bool frozen() const;
  uint64_t mutating_ops() const;    // total mutating calls so far (for choosing n)
  // Resolves the live state into a post-power-loss state and unfreezes. Call only after the DB is destroyed.
  void Crash(Random* rng);
  // Test bookkeeping: the value stamped on every .log file at creation. See NewestLogMarker.
  void SetMarker(uint64_t m);
  // The marker value when the most recently created .log file was created. With sync_policy kNever this is
  // the number of operations that must have survived: they are in WALs that were fdatasynced before the newer
  // one was created (SPEC 4.9 rule 3).
  uint64_t NewestLogMarker() const;

 private:
  struct Inode {
    std::string data;
    size_t synced = 0;
  };
  struct PendingOp {
    enum Kind { kCreate, kRename, kDelete } kind;
    std::string a, b;                // create/delete: a = name; rename: a -> b
    std::shared_ptr<Inode> inode;    // create only
  };
  class Reader;
  class Writer;
  class Lock;
  friend class Writer;
  friend class Lock;

  // Counts a mutating call; false = the machine is dead, the call must fail and change nothing.
  bool Admit();  // mu_ held
  static Status Dead() { return Status::IOError("fault env: machine crashed"); }
  void ApplyDurable(const PendingOp& op);  // mu_ held

  mutable std::mutex mu_;
  std::map<std::string, std::shared_ptr<Inode>> live_, durable_;
  std::vector<PendingOp> pending_;
  std::set<std::string> dirs_, locks_;
  uint64_t ops_ = 0;
  uint64_t freeze_at_ = 0;  // 0 = disarmed; otherwise freeze when ops_ reaches it
  bool frozen_ = false;
  uint64_t marker_ = 0, newest_log_marker_ = 0;
};

}  // namespace lsm::testutil

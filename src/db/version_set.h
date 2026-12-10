// VersionSet: the current Version, the counters that live in the MANIFEST (log number, next file
// number, last sequence), and the MANIFEST + CURRENT files (SPEC 4.9 rules 6-8).
//
// Threading: every member is guarded by the DB mutex, except that LogAndApply releases that mutex
// while it does file I/O. Only one thread (the background thread, or Open before any other thread
// exists) calls LogAndApply, so nothing else touches the MANIFEST writer meanwhile.
#pragma once
#include <memory>
#include <mutex>
#include <string>

#include "db/version.h"
#include "db/version_edit.h"
#include "lsm/options.h"
#include "util/stats.h"
#include "wal/log_writer.h"

namespace lsm {

class VersionSet {
 public:
  VersionSet(Env* env, std::string dbname, const Options& opt, TableCache* tc, Stats* stats);

  // Reads CURRENT and replays the MANIFEST. *is_new is true for an empty directory. A torn final
  // MANIFEST record is dropped; any earlier corruption is Corruption (or tolerated when !strict_recovery).
  Status Recover(bool* is_new);

  // Writes a fresh MANIFEST holding one snapshot edit of the current state, fdatasyncs it, then
  // switches CURRENT to it (tmp + fdatasync + rename + SyncDir). Used once at every Open.
  Status WriteSnapshot();

  // Appends `edit` to the MANIFEST, fdatasyncs it, then installs the resulting Version. `lk` (the DB
  // mutex) is released during I/O. Marks files the edit deletes obsolete once the edit is durable.
  Status LogAndApply(VersionEdit* edit, std::unique_lock<std::mutex>* lk);

  // In-memory only (used by recovery for tables flushed from replayed WALs before the new MANIFEST exists).
  Status ApplyNoLog(const VersionEdit& edit);

  std::shared_ptr<const Version> current() const { return current_; }
  uint64_t NewFileNumber() { return next_file_number_++; }
  void MarkFileNumberUsed(uint64_t n) {
    if (n >= next_file_number_) next_file_number_ = n + 1;
  }
  uint64_t log_number() const { return log_number_; }
  void SetLogNumber(uint64_t n) { log_number_ = n; }
  uint64_t last_sequence() const { return last_sequence_; }
  void SetLastSequence(uint64_t s) { last_sequence_ = s; }
  uint64_t manifest_number() const { return manifest_number_; }
  uint64_t next_file_number() const { return next_file_number_; }

  // The compact pointer of each level (persisted in the MANIFEST; used by round-robin compaction picking).
  std::string compact_pointer[kNumLevels];

  // Closes the MANIFEST writer.
  void CloseManifest();

 private:
  Status Install(const VersionEdit& edit);  // build + swap current_, no I/O

  Env* env_;
  std::string dbname_;
  Options opt_;
  TableCache* table_cache_;
  Stats* stats_;
  std::shared_ptr<const Version> current_;
  uint64_t next_file_number_ = 2;
  uint64_t log_number_ = 0;
  uint64_t last_sequence_ = 0;
  uint64_t manifest_number_ = 0;
  std::unique_ptr<WritableFile> manifest_file_;
  std::unique_ptr<LogWriter> manifest_log_;
};

}  // namespace lsm

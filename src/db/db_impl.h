#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "cache/table_cache.h"
#include "db/compaction.h"
#include "db/version_set.h"
#include "lsm/db.h"
#include "memtable/memtable.h"
#include "util/stats.h"
#include "wal/log_writer.h"

namespace lsm {

class DBImpl : public DB {
 public:
  DBImpl(const Options& opt, std::string dbname);
  ~DBImpl() override;
  Status OpenImpl();  // recovery; called once by DB::Open

  Status Put(const WriteOptions&, Slice key, Slice value) override;
  Status Delete(const WriteOptions&, Slice key) override;
  Status Write(const WriteOptions&, WriteBatch* batch) override;
  Status Get(const ReadOptions&, Slice key, std::string* value) override;
  std::unique_ptr<Iterator> NewIterator(const ReadOptions&) override;
  Status Scan(const ReadOptions&, Slice start, Slice end, size_t limit,
              const std::function<bool(Slice, Slice)>& visit) override;
  Status FlushMemTable() override;
  Status CompactRange(Slice begin, Slice end) override;
  void SetAutoCompactions(bool enabled) override;
  void WaitForBackgroundIdle() override;
  std::string GetProperty(const std::string&) override;
  DbStats GetStats() const override { return stats_.Snapshot(); }
  Status VerifyIntegrity() override;

 private:
  struct Writer;

  Status WriteImpl(const WriteOptions&, WriteBatch* batch, bool force_switch);
  Status MakeRoomForWrite(std::unique_lock<std::mutex>& lk, bool force);
  void RecordBackgroundError(const Status& s);  // mu_ held; sticky, first error wins

  // Background thread: flush the immutable memtable first, then a manual compaction request, then the
  // best-scoring automatic compaction. One thread, so versions_ only ever changes on this thread.
  struct ManualCompaction {
    int level = 0;
    bool has_begin = false, has_end = false;
    std::string begin, end;
    bool done = false;
    Status status;
  };
  void BackgroundLoop();
  bool HasBackgroundWork();  // mu_ held
  Status FlushImmutable(std::unique_lock<std::mutex>& lk);
  Status RunManualCompaction(std::unique_lock<std::mutex>& lk);
  // Runs one compaction (merge or trivial move) and installs it. mu_ held on entry and exit, released
  // around the merge. Returns OK without installing anything when the DB is shutting down.
  Status DoCompaction(std::unique_lock<std::mutex>& lk, Compaction* c);
  void IntervalSyncLoop();

  // Builds one SSTable from an iterator over internal keys; fdatasyncs it and the directory.
  Status BuildTable(InternalIterator* iter, uint64_t number, FileInfo* info);
  Status RecoverWal(uint64_t number, bool is_last, MemTable* mem, uint64_t* max_seq);
  void RemoveObsoleteFiles();  // at Open only: orphans from crashed runs

  const Options opt_;
  Env* const env_;
  const std::string dbname_;
  Stats stats_;
  std::unique_ptr<FileLock> lock_;
  BlockCache block_cache_;
  std::unique_ptr<TableCache> table_cache_;
  std::unique_ptr<VersionSet> versions_;

  std::mutex mu_;
  std::condition_variable bg_work_cv_;  // wakes the background thread
  std::condition_variable bg_done_cv_;  // wakes anyone waiting for background progress
  std::shared_ptr<MemTable> mem_;
  std::shared_ptr<MemTable> imm_;
  uint64_t last_sequence_ = 0;  // published sequence: everything <= it is in a memtable
  std::deque<Writer*> writers_;
  Status bg_error_;
  bool bg_running_ = false;
  bool auto_compactions_ = true;  // guarded by mu_; see DB::SetAutoCompactions
  ManualCompaction* manual_ = nullptr;  // pending CompactRange step, owned by the caller's stack
  std::mutex manual_mu_;                // one CompactRange at a time
  std::string bg_state_ = "idle";
  std::atomic<bool> shutting_down_{false};
  std::thread bg_thread_;

  // The current WAL. The leader appends; sync_mu_ guards swapping/closing it against the interval-sync
  // thread (which only calls Sync(), never Append).
  std::mutex sync_mu_;
  std::unique_ptr<WritableFile> logfile_;
  std::unique_ptr<LogWriter> log_;
  uint64_t logfile_number_ = 0;
  std::atomic<bool> wal_dirty_{false};
  std::thread sync_thread_;
  std::mutex timer_mu_;
  std::condition_variable timer_cv_;
};

}  // namespace lsm

#include "db/db_impl.h"

#include <algorithm>
#include <chrono>
#include <set>

#include "db/db_iter.h"
#include "db/filename.h"
#include "db/write_batch_internal.h"
#include "table/merger.h"
#include "table/table_builder.h"
#include "util/failpoint.h"
#include "wal/log_format.h"
#include "wal/log_reader.h"

namespace lsm {

namespace {
constexpr size_t kMaxGroupBytes = 1u << 20;  // commit group size cap (SPEC 4.9 rule 1)
}

struct DBImpl::Writer {
  WriteBatch* batch = nullptr;  // null = "switch the memtable" request (FlushMemTable)
  bool sync = false;
  bool done = false;
  Status status;
  std::condition_variable cv;
};

DBImpl::DBImpl(const Options& opt, std::string dbname)
    : opt_(opt),
      env_(opt.env ? opt.env : Env::Default()),
      dbname_(std::move(dbname)),
      block_cache_(opt.block_cache_capacity) {}

DBImpl::~DBImpl() {
  {
    std::lock_guard<std::mutex> l(mu_);
    shutting_down_ = true;
  }
  bg_work_cv_.notify_all();
  {
    std::lock_guard<std::mutex> l(timer_mu_);
    timer_cv_.notify_all();
  }
  if (bg_thread_.joinable()) bg_thread_.join();
  if (sync_thread_.joinable()) sync_thread_.join();
  // The memtable is deliberately not flushed: the WAL already holds it and Open replays it.
  log_.reset();
  if (logfile_) (void)logfile_->Close();
  if (versions_) versions_->CloseManifest();
}

// ---------------------------------------------------------------------------------------------
// Open / recovery (SPEC 4.9 rule 8)
// ---------------------------------------------------------------------------------------------

Status DB::Open(const Options& options, const std::string& dir, std::unique_ptr<DB>* out) {
  if (options.write_buffer_size == 0 || options.block_size == 0 || options.block_restart_interval < 1 ||
      options.bloom_bits_per_key < 0 || options.max_open_files < 1 || options.target_file_size == 0 ||
      options.level_multiplier < 2 || options.l0_compaction_trigger < 1 || options.sync_interval_ms < 1 ||
      options.l0_slowdown < options.l0_compaction_trigger || options.l0_stop < options.l0_slowdown ||
      options.level1_max_bytes == 0)
    return Status::InvalidArgument("invalid options");
  auto impl = std::make_unique<DBImpl>(options, dir);
  Status s = impl->OpenImpl();
  if (!s.ok()) return s;
  *out = std::move(impl);
  return Status::OK();
}

Status DBImpl::BuildTable(InternalIterator* iter, uint64_t number, FileInfo* info) {
  const std::string name = TableFileName(dbname_, number);
  std::unique_ptr<WritableFile> file;
  Status s = env_->NewWritableFile(name, &file);
  if (!s.ok()) return s;
  TableOptions to;
  to.block_size = opt_.block_size;
  to.restart_interval = opt_.block_restart_interval;
  to.bloom_bits_per_key = opt_.bloom_bits_per_key;
  TableBuilder tb(to, file.get());
  for (iter->SeekToFirst(); iter->Valid(); iter->Next()) {
    tb.Add(iter->key(), iter->value());
    LSM_FAILPOINT("flush_mid_sst");
  }
  s = iter->status();
  if (!s.ok()) {
    tb.Abandon();
  } else {
    s = tb.Finish();
  }
  if (s.ok() && tb.NumEntries() > 0) {
#ifndef LSM_MUTATE_NO_SST_SYNC  // test-only knob: the crash simulator must notice this missing
    s = file->Sync();  // table bytes durable BEFORE any MANIFEST edit names the file
#endif
    if (s.ok()) s = file->Close();
    if (s.ok()) s = env_->SyncDir(dbname_);
  } else {
    (void)file->Close();
  }
  if (!s.ok() || tb.NumEntries() == 0) {
    (void)env_->DeleteFile(name);
    info->num_entries = 0;
    return s;
  }
  info->number = number;
  info->file_size = tb.FileSize();
  info->num_entries = tb.NumEntries();
  info->smallest = tb.smallest();
  info->largest = tb.largest();
  Stats::Add(stats_.sst_bytes_flush, info->file_size);
  return Status::OK();
}

Status DBImpl::RecoverWal(uint64_t number, bool is_last, MemTable* mem, uint64_t* max_seq) {
  std::string data;
  Status s = ReadFileToString(env_, LogFileName(dbname_, number), &data);
  if (!s.ok()) return s;
  LogReader reader{Slice(data)};
  Slice rec;
  while (reader.ReadRecord(&rec)) {
    uint64_t seq;
    uint32_t n;
    // A CRC-valid record that does not decode is not a torn write: refuse to guess.
    s = WriteBatchInternal::Iterate(rec, nullptr, &seq, &n);
    if (!s.ok()) return s;
    s = WriteBatchInternal::InsertInto(rec, mem);
    if (!s.ok()) return s;
    if (n > 0) *max_seq = std::max(*max_seq, seq + n - 1);
  }
  if (reader.dropped_bytes() > 0 && !is_last) {
    // Rule 8: dropped bytes are always tolerated in the last log (a torn write); in an earlier log
    // (which was fsynced whole at rotation) they mean real corruption.
    if (opt_.strict_recovery)
      return Status::Corruption("WAL " + std::to_string(number) + " has " + std::to_string(reader.dropped_bytes()) +
                                " bad bytes but is not the last log");
  }
  return Status::OK();
}

Status DBImpl::OpenImpl() {
  if (!env_->FileExists(dbname_)) {
    if (!opt_.create_if_missing) return Status::InvalidArgument(dbname_ + " does not exist");
    Status s = env_->CreateDir(dbname_);
    if (!s.ok()) return s;
  }
  Status s = env_->LockFile(LockFileName(dbname_), &lock_);
  if (!s.ok()) return s;

  table_cache_ = std::make_unique<TableCache>(env_, dbname_, static_cast<size_t>(std::max(opt_.max_open_files - 10, 16)),
                                              &block_cache_, &stats_, opt_.mmap_reads);
  versions_ = std::make_unique<VersionSet>(env_, dbname_, opt_, table_cache_.get(), &stats_);
  bool is_new = false;
  s = versions_->Recover(&is_new);
  if (!s.ok()) return s;
  if (is_new && !opt_.create_if_missing) return Status::InvalidArgument(dbname_ + " has no database");

  // Every number on disk is "used", even if no edit mentions it (a crashed run's orphan).
  std::vector<std::string> names;
  s = env_->GetChildren(dbname_, &names);
  if (!s.ok()) return s;
  std::vector<uint64_t> logs;
  for (auto& n : names) {
    uint64_t num;
    FileType t = ParseFileName(n, &num);
    if (t == FileType::kLog || t == FileType::kTable || t == FileType::kManifest) versions_->MarkFileNumberUsed(num);
    if (t == FileType::kLog && num >= versions_->log_number()) logs.push_back(num);
  }
  std::sort(logs.begin(), logs.end());

  // Replay WALs. Each log goes into a fresh memtable that is flushed to an L0 table right away
  // (simple, and bounds memory: a WAL is at most one write buffer plus one batch).
  uint64_t max_seq = versions_->last_sequence();
  for (size_t i = 0; i < logs.size(); i++) {
    auto mem = std::make_shared<MemTable>();
    s = RecoverWal(logs[i], i + 1 == logs.size(), mem.get(), &max_seq);
    if (!s.ok()) return s;
    if (!mem->empty()) {
      FileInfo info;
      const uint64_t number = versions_->NewFileNumber();
      auto it = mem->NewIterator();
      s = BuildTable(it.get(), number, &info);
      if (!s.ok()) return s;
      VersionEdit e;
      e.AddFile(0, info);
      s = versions_->ApplyNoLog(e);  // in memory only; the fresh MANIFEST below makes it durable
      if (!s.ok()) return s;
    }
  }
  last_sequence_ = max_seq;
  versions_->SetLastSequence(last_sequence_);
  LSM_FAILPOINT("recovery_after_replay_before_manifest");

  // Fresh WAL, then a fresh MANIFEST snapshot naming it as log_number.
  logfile_number_ = versions_->NewFileNumber();
  s = env_->NewWritableFile(LogFileName(dbname_, logfile_number_), &logfile_);
  if (!s.ok()) return s;
  log_ = std::make_unique<LogWriter>(logfile_.get());
  versions_->SetLogNumber(logfile_number_);
  s = versions_->WriteSnapshot();  // ends with SyncDir: the new WAL's directory entry is durable too
  if (!s.ok()) return s;
  LSM_FAILPOINT("recovery_after_flush_before_wal_delete");
  RemoveObsoleteFiles();

  mem_ = std::make_shared<MemTable>();
  bg_thread_ = std::thread([this] { BackgroundLoop(); });
  if (opt_.sync_policy == SyncPolicy::kInterval) sync_thread_ = std::thread([this] { IntervalSyncLoop(); });
  return Status::OK();
}

void DBImpl::RemoveObsoleteFiles() {
  std::vector<std::string> names;
  if (!env_->GetChildren(dbname_, &names).ok()) return;
  auto cur = versions_->current();
  std::set<uint64_t> live;
  for (int l = 0; l < kNumLevels; l++)
    for (auto& f : cur->files_[l]) live.insert(f->number);
  for (auto& n : names) {
    uint64_t num;
    bool remove = false;
    switch (ParseFileName(n, &num)) {
      case FileType::kLog: remove = num < logfile_number_; break;  // replayed + flushed, or obsolete
      case FileType::kManifest: remove = num != versions_->manifest_number(); break;
      case FileType::kTable: remove = live.count(num) == 0; break;  // orphan of a crashed flush/compaction
      case FileType::kTemp: remove = true; break;
      default: break;
    }
    if (remove) (void)env_->DeleteFile(dbname_ + "/" + n);
  }
}

// ---------------------------------------------------------------------------------------------
// Write path (SPEC 4.9 rules 1-3)
// ---------------------------------------------------------------------------------------------

void DBImpl::RecordBackgroundError(const Status& s) {
  if (bg_error_.ok()) bg_error_ = s;  // first error wins and is sticky
  bg_done_cv_.notify_all();
  bg_work_cv_.notify_all();
}

Status DBImpl::Put(const WriteOptions& wo, Slice key, Slice value) {
  WriteBatch b;
  b.Put(key, value);
  Status s = WriteImpl(wo, &b, false);
  if (s.ok()) {
    Stats::Add(stats_.puts);
    Stats::Add(stats_.user_bytes_written, key.size() + value.size());
  }
  return s;
}

Status DBImpl::Delete(const WriteOptions& wo, Slice key) {
  WriteBatch b;
  b.Delete(key);
  Status s = WriteImpl(wo, &b, false);
  if (s.ok()) {
    Stats::Add(stats_.deletes);
    Stats::Add(stats_.user_bytes_written, key.size());
  }
  return s;
}

Status DBImpl::Write(const WriteOptions& wo, WriteBatch* batch) {
  struct Counter : WriteBatchInternal::Handler {
    uint64_t puts = 0, dels = 0, bytes = 0;
    void Put(const Slice& k, const Slice& v) override { puts++; bytes += k.size() + v.size(); }
    void Delete(const Slice& k) override { dels++; bytes += k.size(); }
  } c;
  (void)WriteBatchInternal::Iterate(WriteBatchInternal::Contents(*batch), &c, nullptr, nullptr);
  Status s = WriteImpl(wo, batch, false);
  if (s.ok()) {
    Stats::Add(stats_.puts, c.puts);
    Stats::Add(stats_.deletes, c.dels);
    Stats::Add(stats_.user_bytes_written, c.bytes);
  }
  return s;
}

Status DBImpl::WriteImpl(const WriteOptions& wo, WriteBatch* batch, bool force_switch) {
  if (batch) {
    if (WriteBatchInternal::Invalid(*batch)) return Status::InvalidArgument("key or value too large");
    if (batch->ApproximateSize() > kMaxBatchSize) return Status::InvalidArgument("batch too large");
    if (batch->Count() == 0) return Status::OK();
  }
  Writer w;
  w.batch = batch;
  w.sync = wo.sync;
  std::unique_lock<std::mutex> lk(mu_);
  writers_.push_back(&w);
  while (!w.done && &w != writers_.front()) w.cv.wait(lk);
  if (w.done) return w.status;

  // This thread is the leader of a commit group.
  Status s = MakeRoomForWrite(lk, force_switch);
  Writer* last_writer = &w;
  if (s.ok() && batch) {
    std::vector<Writer*> group;
    size_t bytes = 0;
    bool need_sync = false;
    uint64_t total_entries = 0;
    for (Writer* x : writers_) {
      if (!x->batch) break;  // a switch request is never merged into a group
      if (!group.empty() && bytes + x->batch->ApproximateSize() > kMaxGroupBytes) break;
      group.push_back(x);
      bytes += x->batch->ApproximateSize();
      need_sync |= x->sync;  // a non-sync writer merged into a synced group just gets extra durability
      total_entries += x->batch->Count();
      last_writer = x;
    }
    need_sync |= opt_.sync_policy == SyncPolicy::kEveryWrite;
    if (last_sequence_ + total_entries > kMaxSequence) {
      s = Status::InvalidArgument("sequence numbers exhausted");
    } else {
      uint64_t seq = last_sequence_ + 1;
      for (Writer* x : group) {
        WriteBatchInternal::SetSequence(x->batch, seq);
        seq += x->batch->Count();
      }
      const uint64_t new_last = seq - 1;
      MemTable* mem = mem_.get();  // only a leader replaces mem_, and we are the leader

      lk.unlock();  // WAL append, fsync and memtable insert run without the DB mutex
      uint64_t wal_bytes = 0;
      for (Writer* x : group) {
        Slice rec = WriteBatchInternal::Contents(*x->batch);
        s = log_->AddRecord(rec);
        if (!s.ok()) break;
        wal_bytes += kLogHeaderSize + rec.size();
      }
      LSM_FAILPOINT("wal_before_write");
      if (s.ok()) s = logfile_->Flush();  // one write(2) for the group: survives kill -9 from here on
      if (s.ok() && need_sync) {
        LSM_FAILPOINT("wal_after_write_before_sync");
        s = logfile_->Sync();
        Stats::Add(stats_.wal_syncs);
      } else if (s.ok()) {
        wal_dirty_.store(true, std::memory_order_relaxed);
      }
      LSM_FAILPOINT("memtable_after_wal_before_insert");
      if (s.ok()) {
        for (Writer* x : group) {
          s = WriteBatchInternal::InsertInto(WriteBatchInternal::Contents(*x->batch), mem);
          if (!s.ok()) break;
        }
      }
      lk.lock();
      Stats::Add(stats_.wal_bytes, wal_bytes);
      Stats::Add(stats_.group_commits);
      Stats::Add(stats_.group_commit_batches, group.size());
      if (s.ok()) {
        last_sequence_ = new_last;  // publish: readers taking mu_ now see the whole group
      } else {
        // A failed WAL append/fsync is never retried (fsync-failure semantics, SPEC 4.9 rule 9).
        RecordBackgroundError(s);
      }
    }
  }

  // Pop the group, wake its members, hand leadership to the next writer.
  while (true) {
    Writer* ready = writers_.front();
    writers_.pop_front();
    if (ready != &w) {
      ready->status = s;
      ready->done = true;
      ready->cv.notify_one();
    }
    if (ready == last_writer) break;
  }
  if (!writers_.empty()) writers_.front()->cv.notify_one();
  return s;
}

// Requires mu_ held on entry and exit (released around file I/O: the caller is the only leader, and the
// only other mutator of mem_/imm_ state is the background thread, which only ever clears imm_).
// Stall rules (SPEC 4.9 rule 2), in the order LevelDB uses:
//   - L0 holds >= l0_slowdown files: sleep 1 ms once per call. Cheap back pressure that gives the
//     background thread the CPU instead of letting L0 (and so read amplification) grow without bound.
//   - the memtable is full but the previous one is still being flushed: wait for the flush.
//   - the memtable is full and L0 holds >= l0_stop files: wait for compaction to drain L0.
// A switch (new WAL + new memtable) therefore only happens with L0 < l0_stop, so L0 never exceeds l0_stop.
Status DBImpl::MakeRoomForWrite(std::unique_lock<std::mutex>& lk, bool force) {
  bool allow_delay = !force;
  while (true) {
    if (!bg_error_.ok()) return bg_error_;
    if (allow_delay && versions_->current()->NumFiles(0) >= opt_.l0_slowdown) {
      lk.unlock();
      env_->SleepForMicros(1000);
      Stats::Add(stats_.stall_micros, 1000);
      allow_delay = false;  // at most one delay per write
      lk.lock();
      continue;
    }
    if (force ? mem_->empty() : mem_->ApproximateMemoryUsage() < opt_.write_buffer_size) return Status::OK();
    if (imm_ || versions_->current()->NumFiles(0) >= opt_.l0_stop) {
      const uint64_t t0 = env_->NowMicros();
      bg_work_cv_.notify_one();
      bg_done_cv_.wait(lk);
      Stats::Add(stats_.stall_micros, env_->NowMicros() - t0);
      continue;
    }
    // Switch (rule 3): make the old WAL fully durable, create the new one, sync the directory, swap.
    const uint64_t new_number = versions_->NewFileNumber();
    lk.unlock();
    Status s;
    std::unique_ptr<WritableFile> new_file;
    {
      std::lock_guard<std::mutex> sl(sync_mu_);
      s = logfile_->Flush();
#ifndef LSM_MUTATE_NO_ROTATE_SYNC  // test-only knob: the crash simulator must notice this missing
      if (s.ok()) {
        s = logfile_->Sync();  // every non-last WAL is durable even under kNever
        Stats::Add(stats_.wal_syncs);
      }
#endif
    }
    const bool old_wal_failed = !s.ok();
    if (s.ok()) s = env_->NewWritableFile(LogFileName(dbname_, new_number), &new_file);
    if (s.ok()) s = env_->SyncDir(dbname_);
    LSM_FAILPOINT("wal_rotate_new_log_created");
    if (s.ok()) {
      std::lock_guard<std::mutex> sl(sync_mu_);
      log_.reset();
      (void)logfile_->Close();
      logfile_ = std::move(new_file);
      log_ = std::make_unique<LogWriter>(logfile_.get());
      wal_dirty_.store(false, std::memory_order_relaxed);
    }
    lk.lock();
    if (!s.ok()) {
      if (old_wal_failed) RecordBackgroundError(s);
      return s;
    }
    logfile_number_ = new_number;
    imm_ = std::move(mem_);
    mem_ = std::make_shared<MemTable>();
    force = false;
    bg_work_cv_.notify_one();
  }
}

// ---------------------------------------------------------------------------------------------
// Background thread
// ---------------------------------------------------------------------------------------------

Status DBImpl::FlushImmutable(std::unique_lock<std::mutex>& lk) {
  std::shared_ptr<MemTable> imm = imm_;
  const uint64_t number = versions_->NewFileNumber();
  lk.unlock();
  FileInfo info;
  auto it = imm->NewIterator();
  Status s = BuildTable(it.get(), number, &info);
  lk.lock();
  if (!s.ok()) return s;
  LSM_FAILPOINT("flush_sst_synced_before_manifest");
  VersionEdit edit;
  edit.SetLogNumber(logfile_number_);  // WALs below this number are now covered by tables
  edit.SetLastSequence(last_sequence_);
  if (info.num_entries > 0) edit.AddFile(0, info);  // flush outputs always go to L0 (SPEC decision 7)
  s = versions_->LogAndApply(&edit, &lk);
  if (!s.ok()) return s;
  imm_.reset();
  Stats::Add(stats_.num_flushes);
  // Only after the edit is durable may the covered WALs go.
  const uint64_t keep_from = logfile_number_;
  LSM_FAILPOINT("flush_manifest_done_before_wal_delete");
  lk.unlock();
  std::vector<std::string> names;
  if (env_->GetChildren(dbname_, &names).ok()) {
    for (auto& n : names) {
      uint64_t num;
      if (ParseFileName(n, &num) == FileType::kLog && num < keep_from) (void)env_->DeleteFile(dbname_ + "/" + n);
    }
  }
  lk.lock();
  return Status::OK();
}

void DBImpl::IntervalSyncLoop() {
  std::unique_lock<std::mutex> tl(timer_mu_);
  while (!shutting_down_) {
    timer_cv_.wait_for(tl, std::chrono::milliseconds(opt_.sync_interval_ms));
    if (shutting_down_) break;
    if (!wal_dirty_.exchange(false, std::memory_order_relaxed)) continue;
    Status s;
    {
      std::lock_guard<std::mutex> sl(sync_mu_);
      if (logfile_) {
        s = logfile_->Sync();
        Stats::Add(stats_.wal_syncs);
      }
    }
    if (!s.ok()) {
      std::lock_guard<std::mutex> l(mu_);
      RecordBackgroundError(s);
    }
  }
}

// ---------------------------------------------------------------------------------------------
// Reads
// ---------------------------------------------------------------------------------------------

Status DBImpl::Get(const ReadOptions& ro, Slice key, std::string* value) {
  if (key.size() > kMaxKeySize) return Status::InvalidArgument("key too large");
  std::shared_ptr<MemTable> mem, imm;
  std::shared_ptr<const Version> v;
  uint64_t seq;
  {
    // The only thing reads do under the DB mutex: copy three shared_ptrs and read the sequence.
    std::lock_guard<std::mutex> l(mu_);
    mem = mem_;
    imm = imm_;
    v = versions_->current();
    seq = last_sequence_;
  }
  Stats::Add(stats_.gets);
  LookupKey lkey(key, seq);
  MemTable::Result r = mem->Get(lkey, value);
  if (r == MemTable::Result::kNotPresent && imm) r = imm->Get(lkey, value);
  if (r == MemTable::Result::kFound) return Status::OK();
  if (r == MemTable::Result::kDeleted) return Status::NotFound();
  Version::GetResult vr;
  Status s = v->Get(ro, lkey, value, &vr, &stats_);
  if (!s.ok()) return s;
  return vr == Version::GetResult::kFound ? Status::OK() : Status::NotFound();
}

std::unique_ptr<Iterator> DBImpl::NewIterator(const ReadOptions& ro) {
  std::shared_ptr<MemTable> mem, imm;
  std::shared_ptr<const Version> v;
  uint64_t seq;
  {
    std::lock_guard<std::mutex> l(mu_);
    mem = mem_;
    imm = imm_;
    v = versions_->current();
    seq = last_sequence_;
  }
  std::vector<std::unique_ptr<InternalIterator>> kids;
  kids.push_back(mem->NewIterator());
  if (imm) kids.push_back(imm->NewIterator());
  v->AddIterators(ro, &kids);
  return NewDBIterator(NewMergingIterator(std::move(kids)), seq, std::move(mem), std::move(imm), std::move(v));
}

Status DBImpl::Scan(const ReadOptions& ro, Slice start, Slice end, size_t limit,
                    const std::function<bool(Slice, Slice)>& visit) {
  auto it = NewIterator(ro);
  size_t n = 0;
  for (start.empty() ? it->SeekToFirst() : it->Seek(start); it->Valid(); it->Next()) {
    if (!end.empty() && it->key().compare(end) >= 0) break;
    if (!visit(it->key(), it->value())) break;
    if (limit != 0 && ++n >= limit) break;
  }
  return it->status();
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------

Status DBImpl::FlushMemTable() {
  Status s = WriteImpl(WriteOptions(), nullptr, /*force_switch=*/true);
  if (!s.ok()) return s;
  std::unique_lock<std::mutex> lk(mu_);
  while (imm_ && bg_error_.ok()) bg_done_cv_.wait(lk);
  return bg_error_;
}

void DBImpl::SetAutoCompactions(bool enabled) {
  std::lock_guard<std::mutex> g(mu_);
  auto_compactions_ = enabled;
  bg_work_cv_.notify_one();
}

void DBImpl::WaitForBackgroundIdle() {
  std::unique_lock<std::mutex> lk(mu_);
  while ((bg_running_ || HasBackgroundWork()) && bg_error_.ok()) bg_done_cv_.wait(lk);
}

std::string DBImpl::GetProperty(const std::string& name) {
  std::unique_lock<std::mutex> lk(mu_);
  auto v = versions_->current();
  const std::string kNum = "lsm.num-files-at-level";
  if (name.rfind(kNum, 0) == 0) {
    const std::string arg = name.substr(kNum.size());
    if (arg.empty() || arg.size() > 2 || arg.find_first_not_of("0123456789") != std::string::npos) return "";
    int level = std::stoi(arg);
    if (level >= kNumLevels) return "";
    return std::to_string(v->NumFiles(level));
  }
  if (name == "lsm.bg-state") return bg_state_;
  if (name == "lsm.sstables") {
    std::string r;
    for (int l = 0; l < kNumLevels; l++) {
      r += "--- level " + std::to_string(l) + " ---\n";
      for (auto& f : v->files_[l])
        r += " " + std::to_string(f->number) + ":" + std::to_string(f->file_size) + "[" + std::to_string(f->num_entries) + " entries]\n";
    }
    return r;
  }
  if (name == "lsm.stats") {
    DbStats s = stats_.Snapshot();
    std::string r;
#define LSM_LINE(f) r += #f " " + std::to_string(s.f) + "\n"
    LSM_LINE(wal_bytes); LSM_LINE(sst_bytes_flush); LSM_LINE(sst_bytes_compaction); LSM_LINE(manifest_bytes);
    LSM_LINE(user_bytes_written); LSM_LINE(puts); LSM_LINE(deletes); LSM_LINE(gets);
    LSM_LINE(bloom_checks); LSM_LINE(bloom_negatives); LSM_LINE(bloom_false_positives);
    LSM_LINE(data_block_reads); LSM_LINE(block_cache_hits); LSM_LINE(block_cache_misses);
    LSM_LINE(table_cache_hits); LSM_LINE(table_cache_misses);
    LSM_LINE(stall_micros); LSM_LINE(num_flushes); LSM_LINE(num_compactions); LSM_LINE(trivial_moves);
    LSM_LINE(wal_syncs); LSM_LINE(group_commits); LSM_LINE(group_commit_batches); LSM_LINE(gets_files_touched);
#undef LSM_LINE
    return r;
  }
  return "";
}

Status DBImpl::VerifyIntegrity() {
  std::shared_ptr<const Version> v;
  {
    std::lock_guard<std::mutex> l(mu_);
    v = versions_->current();
  }
  Status s = v->CheckInvariants();
  if (!s.ok()) return s;
  for (int l = 0; l < kNumLevels; l++) {
    for (auto& f : v->files_[l]) {
      uint64_t actual = 0;
      s = env_->GetFileSize(TableFileName(dbname_, f->number), &actual);
      if (!s.ok()) return s;
      if (actual != f->file_size) return Status::Corruption("file " + std::to_string(f->number) + " size differs from MANIFEST");
      std::shared_ptr<TableReader> r;
      s = table_cache_->GetReader(f->number, f->file_size, &r);
      if (!s.ok()) return s;
      if (r->num_entries() != f->num_entries) return Status::Corruption("file " + std::to_string(f->number) + " entry count differs from MANIFEST");
      s = r->VerifyAll();
      if (!s.ok()) return Status::Corruption("file " + std::to_string(f->number) + ": " + s.ToString());
    }
  }
  return Status::OK();
}

}  // namespace lsm

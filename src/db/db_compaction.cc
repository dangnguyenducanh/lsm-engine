// The background thread and leveled compaction (SPEC 4.10, 4.9 rule 5).
#include <algorithm>

#include "db/db_impl.h"
#include "db/filename.h"
#include "table/merger.h"
#include "table/table_builder.h"
#include "util/failpoint.h"

namespace lsm {

namespace {
// A merge output is cut when it reaches target_file_size, or when it already spans more than this many
// files of the level below it: the next compaction of this output would otherwise have to rewrite them all.
constexpr int kMaxGrandparentOverlapFiles = 10;
}  // namespace

bool DBImpl::HasBackgroundWork() {
  if (imm_ || (manual_ && !manual_->done)) return true;
  if (!auto_compactions_) return false;
  int level;
  return CompactionScore(opt_, *versions_->current(), &level) >= 1.0;
}

void DBImpl::BackgroundLoop() {
  std::unique_lock<std::mutex> lk(mu_);
  while (true) {
    while (!shutting_down_ && (!bg_error_.ok() || !HasBackgroundWork())) bg_work_cv_.wait(lk);
    if (shutting_down_) break;
    bg_running_ = true;
    Status s;
    if (imm_) {
      // A full memtable always goes first: writers stall when it is not flushed in time.
      bg_state_ = "flush";
      s = FlushImmutable(lk);
    } else if (manual_ && !manual_->done) {
      bg_state_ = "compact";
      s = RunManualCompaction(lk);
    } else {
      auto c = PickCompaction(opt_, versions_->current(), versions_->compact_pointer);
      if (c) {
        bg_state_ = "compact";
        s = DoCompaction(lk, c.get());
        // Dropping the Compaction releases its pinned Version; the input files are unlinked here unless an
        // iterator still holds them. Done unlocked: unlink is a syscall per file.
        lk.unlock();
        c.reset();
        lk.lock();
      }
    }
    if (!s.ok()) RecordBackgroundError(s);
    bg_running_ = false;
    bg_state_ = "idle";
    bg_done_cv_.notify_all();
  }
  bg_done_cv_.notify_all();
}

Status DBImpl::RunManualCompaction(std::unique_lock<std::mutex>& lk) {
  ManualCompaction* m = manual_;
  const Slice b(m->begin), e(m->end);
  auto c = PickRangeCompaction(opt_, versions_->current(), m->level, m->has_begin ? &b : nullptr, m->has_end ? &e : nullptr);
  Status s;
  if (c) s = DoCompaction(lk, c.get());
  lk.unlock();
  c.reset();  // unlink the replaced files before the caller is told we are done
  lk.lock();
  m->status = s;
  m->done = true;
  return s;
}

// CompactRange compacts, top down, every level that overlaps the range into the next one. A file pushed
// into L+1 by pass L can overlap older data there, which pass L+1 then merges, so after the last pass every
// version of a key in the range sits in one file of the bottom level and every removable tombstone is gone.
Status DBImpl::CompactRange(Slice begin, Slice end) {
  // ponytail: each level is one compaction (no chunking), so a huge range blocks flushes while it runs.
  std::lock_guard<std::mutex> one_at_a_time(manual_mu_);
  Status s = FlushMemTable();  // the memtable is part of the range
  if (!s.ok()) return s;
  for (int level = 0; level < kNumLevels - 1; level++) {
    ManualCompaction m;
    m.level = level;
    m.has_begin = !begin.empty();
    m.has_end = !end.empty();
    m.begin = begin.ToString();
    m.end = end.ToString();
    std::unique_lock<std::mutex> lk(mu_);
    manual_ = &m;
    bg_work_cv_.notify_one();
    // After an error the background thread stops; wait until it is out of RunManualCompaction (it still
    // points at `m`) before the stack frame disappears.
    while (!m.done && (bg_error_.ok() || bg_running_)) bg_done_cv_.wait(lk);
    manual_ = nullptr;
    if (!m.status.ok()) return m.status;
    if (!bg_error_.ok()) return bg_error_;
  }
  return Status::OK();
}

Status DBImpl::DoCompaction(std::unique_lock<std::mutex>& lk, Compaction* c) {
  const int out_level = c->level + 1;

  if (c->trivial_move) {
    // One file, nothing to merge with below: change its level in the MANIFEST and leave the bytes alone.
    const auto& f = c->inputs[0][0];
    VersionEdit edit;
    edit.DeleteFile(c->level, f->number);
    edit.AddFile(out_level, *f);
    if (c->level > 0) edit.SetCompactPointer(c->level, c->largest_input);
    LSM_FAILPOINT("compact_trivial_move_before_manifest");
    Status s = versions_->LogAndApply(&edit, &lk);
    if (s.ok()) Stats::Add(stats_.trivial_moves);
    return s;
  }

  // ---- merge: the DB mutex is released, the pinned Version keeps every input file alive ----
  lk.unlock();
  ReadOptions ro;
  ro.fill_cache = false;  // one pass over cold data must not evict the hot blocks readers want
  ro.verify_checksums = true;
  std::vector<std::unique_ptr<InternalIterator>> kids;
  if (c->level == 0) {
    for (auto& f : c->inputs[0]) kids.push_back(table_cache_->NewIterator(ro, f->number, f->file_size));
  } else {
    kids.push_back(NewLevelIterator(ro, table_cache_.get(), c->inputs[0]));
  }
  if (!c->inputs[1].empty()) kids.push_back(NewLevelIterator(ro, table_cache_.get(), c->inputs[1]));
  auto merged = NewMergingIterator(std::move(kids));

  TableOptions to;
  to.block_size = opt_.block_size;
  to.restart_interval = opt_.block_restart_interval;
  to.bloom_bits_per_key = opt_.bloom_bits_per_key;

  std::vector<FileInfo> outputs;
  std::vector<uint64_t> created;  // every output number we made a file for, to clean up on failure
  std::unique_ptr<WritableFile> file;
  std::unique_ptr<TableBuilder> builder;
  uint64_t number = 0;

  auto finish_output = [&]() -> Status {
    if (!builder) return Status::OK();
    Status s = builder->Finish();
    FileInfo info;
    info.number = number;
    info.file_size = builder->FileSize();
    info.num_entries = builder->NumEntries();
    info.smallest = builder->smallest();
    info.largest = builder->largest();
    builder.reset();
#ifndef LSM_MUTATE_NO_SST_SYNC  // test-only knob: the crash simulator must notice this missing
    if (s.ok()) s = file->Sync();  // output bytes durable BEFORE the MANIFEST edit names the file
#endif
    if (s.ok()) s = file->Close();
    file.reset();
    if (s.ok()) outputs.push_back(std::move(info));
    return s;
  };

  Status s;
  bool aborted = false;
  std::string last_user_key;
  bool has_last = false;
  size_t gp = 0;           // first grandparent not yet entirely behind the current key
  int gp_overlap = 0;      // grandparents passed since the current output began
  for (merged->SeekToFirst(); merged->Valid(); merged->Next()) {
    if (shutting_down_.load(std::memory_order_relaxed)) {
      aborted = true;
      break;
    }
    const Slice ik = merged->key();
    ParsedInternalKey p;
    if (!ParseInternalKey(ik, &p)) {
      s = Status::Corruption("bad internal key in compaction input");
      break;
    }
    // Entries of one user key arrive newest first. There is no snapshot API, so only the newest can ever be
    // read again (iterators pin whole Versions): every other version is garbage.
    if (has_last && p.user_key == Slice(last_user_key)) continue;
    last_user_key.assign(p.user_key.data(), p.user_key.size());
    has_last = true;
    // A tombstone only exists to hide older versions below it. If no deeper level can hold the key, it hides nothing.
    if (p.type == kTypeDeletion && IsBaseLevelForKey(*c->version, out_level, p.user_key)) continue;

    // Cut the output before adding this key when it is full or would sit on too many grandparent files.
    while (gp < c->grandparents.size() && InternalKeyCompare(ik, Slice(c->grandparents[gp]->largest)) > 0) {
      if (builder) gp_overlap++;
      gp++;
    }
    if (builder && (builder->FileSize() >= opt_.target_file_size || gp_overlap > kMaxGrandparentOverlapFiles)) {
      s = finish_output();
      if (!s.ok()) break;
      gp_overlap = 0;
    }
    if (!builder) {
      {
        std::lock_guard<std::mutex> g(mu_);
        number = versions_->NewFileNumber();
      }
      created.push_back(number);
      s = env_->NewWritableFile(TableFileName(dbname_, number), &file);
      if (!s.ok()) break;
      builder = std::make_unique<TableBuilder>(to, file.get());
    }
    builder->Add(ik, merged->value());
    LSM_FAILPOINT("compact_mid_output");
  }
  if (s.ok() && !aborted) s = merged->status();
  if (s.ok() && !aborted) s = finish_output();
  if (s.ok() && !aborted && !outputs.empty()) s = env_->SyncDir(dbname_);  // the new files' names are durable too
  if (!s.ok() || aborted) {
    builder.reset();
    file.reset();
    for (uint64_t n : created) (void)env_->DeleteFile(TableFileName(dbname_, n));
    lk.lock();
    return aborted ? Status::OK() : s;  // aborted at shutdown: nothing installed, the inputs stay live
  }
  merged.reset();
  LSM_FAILPOINT("compact_outputs_synced_before_manifest");

  lk.lock();
  VersionEdit edit;
  for (int which = 0; which < 2; which++)
    for (auto& f : c->inputs[which]) edit.DeleteFile(c->level + which, f->number);
  uint64_t out_bytes = 0;
  for (auto& o : outputs) {
    edit.AddFile(out_level, o);
    out_bytes += o.file_size;
  }
  if (c->level > 0) edit.SetCompactPointer(c->level, c->largest_input);
  s = versions_->LogAndApply(&edit, &lk);  // outputs stay orphans if this fails; Open removes them
  if (!s.ok()) return s;
  LSM_FAILPOINT("compact_manifest_done_before_input_delete");
  Stats::Add(stats_.num_compactions);
  Stats::Add(stats_.sst_bytes_compaction, out_bytes);
  for (int which = 0; which < 2; which++)
    for (auto& f : c->inputs[which]) table_cache_->Evict(f->number);  // close the descriptors early
  return Status::OK();
}

}  // namespace lsm

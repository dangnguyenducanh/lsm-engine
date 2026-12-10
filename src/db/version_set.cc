#include "db/version_set.h"

#include <algorithm>
#include <map>

#include "db/filename.h"
#include "util/failpoint.h"
#include "wal/log_format.h"
#include "wal/log_reader.h"

namespace lsm {

namespace {

// Applies edits to a set of files and builds a Version. Replay of a long MANIFEST goes through one
// builder (a map keyed by file number), so recovery is O(edits * log files) rather than copying a
// whole Version per edit.
class Builder {
 public:
  Builder(Env* env, const std::string& dbname) : env_(env), dbname_(dbname) {}

  void Init(const Version& v) {
    for (int l = 0; l < kNumLevels; l++)
      for (auto& f : v.files_[l]) files_[f->number] = {l, f};
  }

  Status Apply(const VersionEdit& e) {
    // A trivial move deletes a file at one level and adds the same number at the next. Both must be the SAME
    // FileMeta object: an iterator pinning the old Version holds that object, and it is the object's last owner
    // that decides when the file is unlinked.
    std::map<uint64_t, std::shared_ptr<FileMeta>> moved;
    for (const auto& [level, number] : e.deleted_) {
      auto it = files_.find(number);
      if (it == files_.end() || it->second.first != level)
        return Status::Corruption("edit deletes file " + std::to_string(number) + " not present at level " + std::to_string(level));
      moved[number] = it->second.second;
      files_.erase(it);
    }
    for (const auto& [level, info] : e.added_) {
      if (files_.count(info.number)) return Status::Corruption("edit adds duplicate file " + std::to_string(info.number));
      auto prev = moved.find(info.number);
      if (prev != moved.end()) {
        files_[info.number] = {level, prev->second};
        continue;
      }
      auto m = std::make_shared<FileMeta>();
      static_cast<FileInfo&>(*m) = info;
      m->env = env_;
      m->path = TableFileName(dbname_, info.number);
      files_[info.number] = {level, std::move(m)};
    }
    return Status::OK();
  }

  std::shared_ptr<Version> Build(TableCache* tc) const {
    auto v = std::make_shared<Version>(tc);
    for (const auto& [number, lf] : files_) v->files_[lf.first].push_back(lf.second);
    std::sort(v->files_[0].begin(), v->files_[0].end(),
              [](const auto& a, const auto& b) { return a->number > b->number; });  // newest first
    for (int l = 1; l < kNumLevels; l++)
      std::sort(v->files_[l].begin(), v->files_[l].end(), [](const auto& a, const auto& b) {
        return InternalKeyCompare(Slice(a->smallest), Slice(b->smallest)) < 0;
      });
    return v;
  }

 private:
  Env* env_;
  std::string dbname_;
  std::map<uint64_t, std::pair<int, std::shared_ptr<FileMeta>>> files_;
};

}  // namespace

VersionSet::VersionSet(Env* env, std::string dbname, const Options& opt, TableCache* tc, Stats* stats)
    : env_(env), dbname_(std::move(dbname)), opt_(opt), table_cache_(tc), stats_(stats),
      current_(std::make_shared<Version>(tc)) {}

Status VersionSet::Install(const VersionEdit& edit) {
  Builder b(env_, dbname_);
  b.Init(*current_);
  Status s = b.Apply(edit);
  if (!s.ok()) return s;
  auto v = b.Build(table_cache_);
  s = v->CheckInvariants();
  if (!s.ok()) return s;
  current_ = std::move(v);
  if (edit.has_log_number_) log_number_ = edit.log_number_;
  if (edit.has_next_file_) MarkFileNumberUsed(edit.next_file_ - 1);  // next_file_number only grows
  if (edit.has_last_seq_ && edit.last_seq_ > last_sequence_) last_sequence_ = edit.last_seq_;
  for (const auto& [level, key] : edit.compact_ptrs_) compact_pointer[level] = key;
  return Status::OK();
}

Status VersionSet::ApplyNoLog(const VersionEdit& edit) { return Install(edit); }

Status VersionSet::Recover(bool* is_new) {
  std::vector<std::string> names;
  Status s = env_->GetChildren(dbname_, &names);
  if (!s.ok()) return s;
  const std::string cur_path = CurrentFileName(dbname_);
  if (!env_->FileExists(cur_path)) {
    // Missing CURRENT is "new DB" only when nothing the user wrote can be in the directory (rule 7). A
    // crash during the very first Open leaves exactly such a directory: a MANIFEST, an empty WAL and maybe
    // CURRENT.tmp, because Open had not returned and so nothing was ever acknowledged. Any table or any
    // non-empty WAL means data exists and CURRENT was lost: refuse rather than start a fresh DB over it
    // (Open would delete the "orphans").
    for (auto& n : names) {
      uint64_t num;
      FileType t = ParseFileName(n, &num);
      if (t == FileType::kTable) return Status::Corruption("CURRENT is missing but the directory contains " + n);
      if (t == FileType::kLog) {
        uint64_t size = 0;
        s = env_->GetFileSize(dbname_ + "/" + n, &size);
        if (!s.ok()) return s;
        if (size > 0) return Status::Corruption("CURRENT is missing but the directory contains non-empty " + n);
      }
    }
    *is_new = true;
    return Status::OK();
  }
  *is_new = false;

  std::string cur;
  s = ReadFileToString(env_, cur_path, &cur);
  if (!s.ok()) return s;
  if (cur.empty() || cur.back() != '\n') return Status::Corruption("CURRENT does not end with a newline");
  cur.pop_back();
  uint64_t mnum;
  if (ParseFileName(cur, &mnum) != FileType::kManifest) return Status::Corruption("CURRENT names a bad MANIFEST: " + cur);

  std::string data;
  s = ReadFileToString(env_, dbname_ + "/" + cur, &data);
  if (!s.ok()) return s;

  Builder b(env_, dbname_);
  LogReader reader{Slice(data)};
  Slice rec;
  bool saw_log = false, saw_next = false, saw_seq = false;
  uint64_t log_number = 0, next_file = 0, last_seq = 0;
  std::string cp[kNumLevels];
  while (reader.ReadRecord(&rec)) {
    VersionEdit e;
    s = e.DecodeFrom(rec);
    if (!s.ok()) return s;  // a CRC-valid but malformed record is never a torn tail
    s = b.Apply(e);
    if (!s.ok()) return s;
    if (e.has_log_number_) { log_number = e.log_number_; saw_log = true; }
    if (e.has_next_file_) { next_file = e.next_file_; saw_next = true; }
    if (e.has_last_seq_) { last_seq = e.last_seq_; saw_seq = true; }
    for (const auto& [level, key] : e.compact_ptrs_) cp[level] = key;
  }
  if (reader.dropped_bytes() > 0 && !reader.dropped_is_tail() && opt_.strict_recovery)
    return Status::Corruption("MANIFEST " + cur + " is corrupt before its end (" + std::to_string(reader.dropped_bytes()) +
                              " bytes dropped)");
  if (!saw_log || !saw_next || !saw_seq) return Status::Corruption("MANIFEST lacks log number / next file / last sequence");

  auto v = b.Build(table_cache_);
  s = v->CheckInvariants();
  if (!s.ok()) return s;
  current_ = std::move(v);
  log_number_ = log_number;
  next_file_number_ = std::max<uint64_t>(next_file, mnum + 1);
  last_sequence_ = last_seq;
  for (int l = 0; l < kNumLevels; l++) compact_pointer[l] = cp[l];
  manifest_number_ = mnum;
  return Status::OK();
}

Status VersionSet::WriteSnapshot() {
  // New MANIFEST number, then: write + fdatasync it, point CURRENT at it (tmp + fdatasync + rename +
  // SyncDir). A crash before the rename leaves CURRENT on the old MANIFEST; the new file is an orphan.
  const uint64_t num = NewFileNumber();
  const std::string name = ManifestFileName(dbname_, num);
  CloseManifest();
  Status s = env_->NewWritableFile(name, &manifest_file_);
  if (!s.ok()) return s;
  manifest_log_ = std::make_unique<LogWriter>(manifest_file_.get());

  VersionEdit snap;
  snap.SetLogNumber(log_number_);
  snap.SetNextFile(next_file_number_);
  snap.SetLastSequence(last_sequence_);
  for (int l = 0; l < kNumLevels; l++) {
    for (auto& f : current_->files_[l]) snap.AddFile(l, *f);
    if (!compact_pointer[l].empty()) snap.SetCompactPointer(l, compact_pointer[l]);
  }
  std::string rec;
  snap.EncodeTo(&rec);
  s = manifest_log_->AddRecord(rec);
  if (s.ok()) s = manifest_file_->Flush();
  if (s.ok()) s = manifest_file_->Sync();
  if (!s.ok()) return s;
  if (stats_) Stats::Add(stats_->manifest_bytes, kLogHeaderSize + rec.size());

  const std::string tmp = CurrentTmpFileName(dbname_);
  {
    std::unique_ptr<WritableFile> f;
    s = env_->NewWritableFile(tmp, &f);
    if (!s.ok()) return s;
    std::string line = ManifestFileName("", num).substr(1) + "\n";  // "MANIFEST-NNNNNN\n" (drop the leading '/')
    s = f->Append(line);
    if (s.ok()) s = f->Flush();
    if (s.ok()) s = f->Sync();
    if (s.ok()) s = f->Close();
    if (!s.ok()) return s;
  }
  LSM_FAILPOINT("current_tmp_written_before_rename");
  s = env_->RenameFile(tmp, CurrentFileName(dbname_));
  if (s.ok()) s = env_->SyncDir(dbname_);  // makes both the new MANIFEST name and the rename durable
  if (!s.ok()) return s;
  manifest_number_ = num;
  return Status::OK();
}

Status VersionSet::LogAndApply(VersionEdit* edit, std::unique_lock<std::mutex>* lk) {
  if (!edit->has_log_number_) edit->SetLogNumber(log_number_);
  edit->SetNextFile(next_file_number_);
  if (!edit->has_last_seq_) edit->SetLastSequence(last_sequence_);
  // Validate against the current state before touching the file, so a bad edit is never logged.
  {
    Builder b(env_, dbname_);
    b.Init(*current_);
    Status s = b.Apply(*edit);
    if (!s.ok()) return s;
  }
  std::string rec;
  edit->EncodeTo(&rec);
  lk->unlock();
  Status s = manifest_log_->AddRecord(rec);
  if (s.ok()) s = manifest_file_->Flush();
  LSM_FAILPOINT("manifest_written_before_sync");
#ifndef LSM_MUTATE_NO_MANIFEST_SYNC  // test-only knob: the crash simulator must notice this missing
  if (s.ok()) s = manifest_file_->Sync();  // the edit is durable before anything it obsoletes may be deleted
#endif
  lk->lock();
  if (!s.ok()) return s;  // a failed MANIFEST write is not retried; the caller makes the error sticky
  if (stats_) Stats::Add(stats_->manifest_bytes, kLogHeaderSize + rec.size());
  // Deleted files become obsolete only now: the last Version/iterator releasing them unlinks them.
  // A trivial move deletes a file at one level and adds the same number at the next: that file stays.
  std::vector<std::shared_ptr<FileMeta>> dying;
  for (const auto& [level, number] : edit->deleted_) {
    bool re_added = false;
    for (const auto& a : edit->added_) re_added |= a.second.number == number;
    if (re_added) continue;
    for (auto& f : current_->files_[level])
      if (f->number == number) dying.push_back(f);
  }
  s = Install(*edit);
  if (!s.ok()) return s;
  for (auto& f : dying) f->obsolete.store(true);
  return Status::OK();
}

void VersionSet::CloseManifest() {
  manifest_log_.reset();
  if (manifest_file_) {
    (void)manifest_file_->Close();
    manifest_file_.reset();
  }
}

}  // namespace lsm

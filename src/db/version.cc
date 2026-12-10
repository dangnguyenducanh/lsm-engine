#include "db/version.h"

#include <algorithm>

namespace lsm {

uint64_t Version::LevelBytes(int level) const {
  uint64_t t = 0;
  for (auto& f : files_[level]) t += f->file_size;
  return t;
}

uint64_t Version::TotalEntries() const {
  uint64_t t = 0;
  for (auto& lv : files_)
    for (auto& f : lv) t += f->num_entries;
  return t;
}

Status Version::Get(const ReadOptions& ro, const LookupKey& key, std::string* value, GetResult* result,
                    Stats* stats) const {
  *result = GetResult::kNotFound;
  const Slice user_key = key.user_key();
  auto try_file = [&](const FileMeta& f, bool* done) -> Status {
    if (stats) Stats::Add(stats->gets_files_touched);
    TableReader::GetResult r;
    Status s = table_cache_->Get(ro, f.number, f.file_size, key, &r, value);
    if (!s.ok()) return s;
    if (r == TableReader::GetResult::kFound) {
      *result = GetResult::kFound;
      *done = true;
    } else if (r == TableReader::GetResult::kDeleted) {
      *result = GetResult::kDeleted;
      *done = true;
    }
    return s;
  };
  // L0: every file whose range covers the key, newest first.
  for (auto& f : files_[0]) {
    if (ExtractUserKey(Slice(f->smallest)) > user_key || ExtractUserKey(Slice(f->largest)) < user_key) continue;
    bool done = false;
    Status s = try_file(*f, &done);
    if (!s.ok() || done) return s;
  }
  // Deeper levels: files are disjoint, so at most one can hold the key: the first whose largest >= key.
  for (int level = 1; level < kNumLevels; level++) {
    const auto& fs = files_[level];
    auto it = std::lower_bound(fs.begin(), fs.end(), user_key, [](const std::shared_ptr<FileMeta>& f, const Slice& k) {
      return ExtractUserKey(Slice(f->largest)) < k;
    });
    if (it == fs.end() || ExtractUserKey(Slice((*it)->smallest)) > user_key) continue;
    bool done = false;
    Status s = try_file(**it, &done);
    if (!s.ok() || done) return s;
  }
  return Status::OK();
}

namespace {
class LevelIterator : public InternalIterator {
 public:
  LevelIterator(const ReadOptions& ro, TableCache* tc, std::vector<std::shared_ptr<FileMeta>> files)
      : ro_(ro), tc_(tc), files_(std::move(files)), idx_(files_.size()) {}
  bool Valid() const override { return status_.ok() && cur_ && cur_->Valid(); }
  void SeekToFirst() override {
    idx_ = 0;
    Open();
    if (cur_) cur_->SeekToFirst();
    SkipForward();
  }
  void Seek(const Slice& target) override {
    idx_ = static_cast<size_t>(std::lower_bound(files_.begin(), files_.end(), target,
                                                [](const std::shared_ptr<FileMeta>& f, const Slice& t) {
                                                  return InternalKeyCompare(Slice(f->largest), t) < 0;
                                                }) -
                               files_.begin());
    Open();
    if (cur_) cur_->Seek(target);
    SkipForward();
  }
  void Next() override {
    cur_->Next();
    SkipForward();
  }
  Slice key() const override { return cur_->key(); }
  Slice value() const override { return cur_->value(); }
  Status status() const override {
    if (!status_.ok()) return status_;
    return cur_ ? cur_->status() : Status::OK();
  }

 private:
  void Open() {
    cur_.reset();
    if (idx_ < files_.size()) cur_ = tc_->NewIterator(ro_, files_[idx_]->number, files_[idx_]->file_size);
  }
  void SkipForward() {
    while (status_.ok() && (!cur_ || !cur_->Valid())) {
      if (cur_ && !cur_->status().ok()) {
        status_ = cur_->status();
        return;
      }
      if (idx_ >= files_.size()) {
        cur_.reset();
        return;
      }
      idx_++;
      Open();
      if (cur_) cur_->SeekToFirst();
    }
  }
  ReadOptions ro_;
  TableCache* tc_;
  std::vector<std::shared_ptr<FileMeta>> files_;
  size_t idx_;
  std::unique_ptr<InternalIterator> cur_;
  Status status_;
};
}  // namespace

std::unique_ptr<InternalIterator> NewLevelIterator(const ReadOptions& ro, TableCache* tc,
                                                   std::vector<std::shared_ptr<FileMeta>> files) {
  return std::make_unique<LevelIterator>(ro, tc, std::move(files));
}

void Version::AddIterators(const ReadOptions& ro, std::vector<std::unique_ptr<InternalIterator>>* out) const {
  for (auto& f : files_[0]) out->push_back(table_cache_->NewIterator(ro, f->number, f->file_size));
  for (int level = 1; level < kNumLevels; level++)
    if (!files_[level].empty()) out->push_back(NewLevelIterator(ro, table_cache_, files_[level]));
}

Status Version::CheckInvariants() const {
  for (size_t i = 0; i < files_[0].size(); i++) {
    if (i > 0 && files_[0][i - 1]->number <= files_[0][i]->number) return Status::Corruption("L0 not ordered by file number");
  }
  for (int l = 0; l < kNumLevels; l++) {
    for (auto& f : files_[l])
      if (InternalKeyCompare(Slice(f->smallest), Slice(f->largest)) > 0) return Status::Corruption("file smallest > largest");
  }
  for (int l = 1; l < kNumLevels; l++) {
    for (size_t i = 1; i < files_[l].size(); i++) {
      if (ExtractUserKey(Slice(files_[l][i - 1]->largest)) >= ExtractUserKey(Slice(files_[l][i]->smallest)))
        return Status::Corruption("level " + std::to_string(l) + " files overlap or are unsorted");
    }
  }
  return Status::OK();
}

}  // namespace lsm

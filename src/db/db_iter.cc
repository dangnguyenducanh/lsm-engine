#include "db/db_iter.h"

namespace lsm {
namespace {

class DBIter : public Iterator {
 public:
  DBIter(std::unique_ptr<InternalIterator> it, uint64_t seq, std::shared_ptr<MemTable> mem,
         std::shared_ptr<MemTable> imm, std::shared_ptr<const Version> v)
      : mem_(std::move(mem)), imm_(std::move(imm)), version_(std::move(v)), iter_(std::move(it)), snap_(seq) {}

  bool Valid() const override { return valid_; }
  void SeekToFirst() override {
    iter_->SeekToFirst();
    FindNextUserEntry(false);
  }
  void Seek(Slice target) override {
    LookupKey lk(target, snap_);
    iter_->Seek(lk.internal_key());
    FindNextUserEntry(false);
  }
  void Next() override {
    // Remember the user key: after iter_->Next() its slice is gone, and the older versions of this
    // key that follow must be skipped.
    saved_key_.assign(key().data(), key().size());
    iter_->Next();
    FindNextUserEntry(true);
  }
  Slice key() const override { return ExtractUserKey(iter_->key()); }
  Slice value() const override { return iter_->value(); }
  Status status() const override { return status_.ok() ? iter_->status() : status_; }

 private:
  // Positions iter_ on the next visible live entry (or invalidates). If `skipping`, entries whose
  // user key equals saved_key_ are skipped (older versions of an already-returned or deleted key).
  void FindNextUserEntry(bool skipping) {
    valid_ = false;
    for (; iter_->Valid(); iter_->Next()) {
      ParsedInternalKey p;
      if (!ParseInternalKey(iter_->key(), &p)) {
        status_ = Status::Corruption("bad internal key in iterator");
        return;
      }
      if (p.seq > snap_) continue;  // written after this iterator's snapshot
      if (skipping && p.user_key == Slice(saved_key_)) continue;
      if (p.type == kTypeDeletion) {
        saved_key_.assign(p.user_key.data(), p.user_key.size());
        skipping = true;  // hide every older version of this key
        continue;
      }
      valid_ = true;
      return;
    }
  }

  // Pins first (destroyed last): memtables and the Version outlive every child iterator.
  std::shared_ptr<MemTable> mem_, imm_;
  std::shared_ptr<const Version> version_;
  std::unique_ptr<InternalIterator> iter_;
  uint64_t snap_;
  bool valid_ = false;
  std::string saved_key_;
  Status status_;
};

}  // namespace

std::unique_ptr<Iterator> NewDBIterator(std::unique_ptr<InternalIterator> internal, uint64_t snapshot_seq,
                                        std::shared_ptr<MemTable> mem, std::shared_ptr<MemTable> imm,
                                        std::shared_ptr<const Version> version) {
  return std::make_unique<DBIter>(std::move(internal), snapshot_seq, std::move(mem), std::move(imm), std::move(version));
}

}  // namespace lsm

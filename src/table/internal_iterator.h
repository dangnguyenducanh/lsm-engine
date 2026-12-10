// Iterator over (internal key, value) pairs in internal-key order. Implemented by memtable, block,
// table, merging and concatenating iterators; the public lsm::Iterator is built on top (DBIter).
// Forward only: the engine has no reverse iteration (non-goal).
#pragma once
#include "lsm/slice.h"
#include "lsm/status.h"

namespace lsm {

class InternalIterator {
 public:
  virtual ~InternalIterator() = default;
  virtual bool Valid() const = 0;
  virtual void SeekToFirst() = 0;
  virtual void Seek(const Slice& target) = 0;  // first entry >= target in this iterator's order
  virtual void Next() = 0;
  virtual Slice key() const = 0;    // valid until the next move
  virtual Slice value() const = 0;  // valid until the next move
  virtual Status status() const = 0;
};

// An iterator that is never valid; carries an error for failed opens.
class EmptyIterator : public InternalIterator {
 public:
  explicit EmptyIterator(Status s = Status::OK()) : status_(std::move(s)) {}
  bool Valid() const override { return false; }
  void SeekToFirst() override {}
  void Seek(const Slice&) override {}
  void Next() override {}
  Slice key() const override { return Slice(); }
  Slice value() const override { return Slice(); }
  Status status() const override { return status_; }

 private:
  Status status_;
};

}  // namespace lsm

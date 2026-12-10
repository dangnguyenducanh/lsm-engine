#include "table/merger.h"

#include <algorithm>

#include "db/dbformat.h"

namespace lsm {
namespace {

class MergingIterator : public InternalIterator {
 public:
  explicit MergingIterator(std::vector<std::unique_ptr<InternalIterator>> kids) : kids_(std::move(kids)) {}

  // std heap functions build a max-heap w.r.t. the comparator, so "a is after b" puts the smallest key on top.
  auto After() const {
    return [this](size_t a, size_t b) { return InternalKeyCompare(kids_[a]->key(), kids_[b]->key()) > 0; };
  }
  bool Valid() const override { return !heap_.empty(); }
  void SeekToFirst() override {
    for (auto& k : kids_) k->SeekToFirst();
    Rebuild();
  }
  void Seek(const Slice& target) override {
    for (auto& k : kids_) k->Seek(target);
    Rebuild();
  }
  void Next() override {
    const size_t top = heap_.front();
    std::pop_heap(heap_.begin(), heap_.end(), After());
    heap_.pop_back();
    kids_[top]->Next();
    if (kids_[top]->Valid()) {
      heap_.push_back(top);
      std::push_heap(heap_.begin(), heap_.end(), After());
    }
  }
  Slice key() const override { return kids_[heap_.front()]->key(); }
  Slice value() const override { return kids_[heap_.front()]->value(); }
  Status status() const override {
    for (auto& k : kids_)
      if (!k->status().ok()) return k->status();
    return Status::OK();
  }

 private:
  void Rebuild() {
    heap_.clear();
    for (size_t i = 0; i < kids_.size(); i++)
      if (kids_[i]->Valid()) heap_.push_back(i);
    std::make_heap(heap_.begin(), heap_.end(), After());
  }
  std::vector<std::unique_ptr<InternalIterator>> kids_;
  std::vector<size_t> heap_;
};

}  // namespace

std::unique_ptr<InternalIterator> NewMergingIterator(std::vector<std::unique_ptr<InternalIterator>> children) {
  if (children.empty()) return std::make_unique<EmptyIterator>();
  return std::make_unique<MergingIterator>(std::move(children));
}

}  // namespace lsm

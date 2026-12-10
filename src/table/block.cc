#include "table/block.h"

#include "util/coding.h"

namespace lsm {

Status Block::Init() {
  if (len_ < 4) return Status::Corruption("block too small");
  num_restarts_ = DecodeFixed32(base_ + len_ - 4);
  const uint64_t array_bytes = 4ull * num_restarts_ + 4;
  if (num_restarts_ == 0 || array_bytes > len_) return Status::Corruption("bad restart count");
  restart_offset_ = static_cast<uint32_t>(len_ - array_bytes);
  for (uint32_t i = 0; i < num_restarts_; i++) {
    uint32_t off = DecodeFixed32(base_ + restart_offset_ + 4 * i);
    if (off > restart_offset_) return Status::Corruption("restart offset past entries");
  }
  return Status::OK();
}

Status Block::Create(std::string payload, std::shared_ptr<const Block>* out) {
  std::shared_ptr<Block> b(new Block());
  b->owned_ = std::move(payload);  // the Block never moves, so a pointer into a short (inline) string stays valid
  b->base_ = b->owned_.data();
  b->len_ = b->owned_.size();
  Status s = b->Init();
  if (!s.ok()) return s;
  *out = std::move(b);
  return Status::OK();
}

Status Block::CreateView(Slice payload, std::shared_ptr<const void> keep, std::shared_ptr<const Block>* out) {
  std::shared_ptr<Block> b(new Block());
  b->keep_ = std::move(keep);
  b->base_ = payload.data();
  b->len_ = payload.size();
  Status s = b->Init();
  if (!s.ok()) return s;
  *out = std::move(b);
  return Status::OK();
}

class Block::Iter : public InternalIterator {
 public:
  Iter(std::shared_ptr<const Block> b, Comparator cmp) : block_(std::move(b)), cmp_(cmp) {
    cur_ = block_->restart_offset_;  // invalid until positioned
  }
  bool Valid() const override { return status_.ok() && cur_ < block_->restart_offset_; }
  Status status() const override { return status_; }
  Slice key() const override { return Slice(key_); }
  Slice value() const override { return value_; }

  void SeekToFirst() override {
    SeekToRestart(0);
    ParseNext();
  }
  void Next() override { ParseNext(); }

  void Seek(const Slice& target) override {
    // Binary search for the last restart whose (full) key is < target, then scan forward.
    uint32_t lo = 0, hi = block_->num_restarts_ - 1;
    while (lo < hi) {
      uint32_t mid = (lo + hi + 1) / 2;
      Slice k;
      if (!RestartKey(mid, &k)) return Corrupt();
      if (cmp_(k, target) < 0) lo = mid;
      else hi = mid - 1;
    }
    SeekToRestart(lo);
    while (ParseNext() && cmp_(Slice(key_), target) < 0) {
    }
  }

 private:
  void Corrupt() {
    status_ = Status::Corruption("bad block entry");
    cur_ = block_->restart_offset_;
    key_.clear();
    value_ = Slice();
  }
  uint32_t RestartPoint(uint32_t i) const {
    return DecodeFixed32(block_->base_ + block_->restart_offset_ + 4 * i);
  }
  void SeekToRestart(uint32_t i) {
    key_.clear();
    next_ = RestartPoint(i);
    cur_ = block_->restart_offset_;  // not valid until ParseNext
  }
  // Decodes one entry at `p`; on success *key_end/val point inside the payload.
  bool Decode(uint32_t off, uint32_t* shared, uint32_t* non_shared, uint32_t* vlen, const char** body) const {
    const char* base = block_->base_;
    const char* p = base + off;
    const char* limit = base + block_->restart_offset_;
    if (p >= limit) return false;
    if (!(p = GetVarint32Ptr(p, limit, shared))) return false;
    if (!(p = GetVarint32Ptr(p, limit, non_shared))) return false;
    if (!(p = GetVarint32Ptr(p, limit, vlen))) return false;
    if (static_cast<uint64_t>(limit - p) < static_cast<uint64_t>(*non_shared) + *vlen) return false;
    *body = p;
    return true;
  }
  bool RestartKey(uint32_t i, Slice* k) const {
    uint32_t shared, ns, vl;
    const char* body;
    if (!Decode(RestartPoint(i), &shared, &ns, &vl, &body) || shared != 0) return false;
    *k = Slice(body, ns);
    return true;
  }
  // Moves to the entry at next_; returns false at the end of the entries or on corruption.
  bool ParseNext() {
    if (!status_.ok()) return false;
    if (next_ >= block_->restart_offset_) {
      cur_ = block_->restart_offset_;
      return false;
    }
    uint32_t shared, ns, vl;
    const char* body;
    if (!Decode(next_, &shared, &ns, &vl, &body) || shared > key_.size()) {
      Corrupt();
      return false;
    }
    key_.resize(shared);
    key_.append(body, ns);
    value_ = Slice(body + ns, vl);
    cur_ = next_;
    next_ = static_cast<uint32_t>(body + ns + vl - block_->base_);
    return true;
  }

  std::shared_ptr<const Block> block_;
  Comparator cmp_;
  Status status_;
  uint32_t cur_;   // offset of the current entry; == restart_offset_ when invalid
  uint32_t next_ = 0;
  std::string key_;
  Slice value_;
};

std::unique_ptr<InternalIterator> Block::NewIterator(Comparator cmp) const {
  return std::make_unique<Iter>(shared_from_this(), cmp);
}

}  // namespace lsm

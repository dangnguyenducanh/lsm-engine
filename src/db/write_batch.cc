#include "lsm/write_batch.h"

#include "db/dbformat.h"
#include "db/write_batch_internal.h"
#include "memtable/memtable.h"
#include "util/coding.h"

namespace lsm {

constexpr size_t kBatchHeader = 12;  // fixed64 first_seq | fixed32 count

void WriteBatch::Clear() {
  rep_.assign(kBatchHeader, '\0');
  invalid_ = false;
}

size_t WriteBatch::Count() const { return DecodeFixed32(rep_.data() + 8); }

void WriteBatch::Put(Slice key, Slice value) {
  if (key.size() > kMaxKeySize || value.size() > kMaxValueSize) invalid_ = true;
  EncodeFixed32(rep_.data() + 8, static_cast<uint32_t>(Count() + 1));
  rep_.push_back(static_cast<char>(kTypeValue));
  PutLengthPrefixed(&rep_, key);
  PutLengthPrefixed(&rep_, value);
}

void WriteBatch::Delete(Slice key) {
  if (key.size() > kMaxKeySize) invalid_ = true;
  EncodeFixed32(rep_.data() + 8, static_cast<uint32_t>(Count() + 1));
  rep_.push_back(static_cast<char>(kTypeDeletion));
  PutLengthPrefixed(&rep_, key);
}

uint64_t WriteBatchInternal::Sequence(const WriteBatch& b) { return DecodeFixed64(b.rep_.data()); }
void WriteBatchInternal::SetSequence(WriteBatch* b, uint64_t seq) { EncodeFixed64(b->rep_.data(), seq); }
Slice WriteBatchInternal::Contents(const WriteBatch& b) { return Slice(b.rep_); }
void WriteBatchInternal::SetContents(WriteBatch* b, const Slice& c) {
  b->rep_.assign(c.data(), c.size());
  b->invalid_ = false;
}
bool WriteBatchInternal::Invalid(const WriteBatch& b) { return b.invalid_; }

Status WriteBatchInternal::Iterate(const Slice& contents, Handler* h, uint64_t* first_seq, uint32_t* count) {
  if (contents.size() < kBatchHeader) return Status::Corruption("write batch too small");
  uint64_t seq = DecodeFixed64(contents.data());
  uint32_t n = DecodeFixed32(contents.data() + 8);
  if (first_seq) *first_seq = seq;
  if (count) *count = n;
  Slice in(contents.data() + kBatchHeader, contents.size() - kBatchHeader);
  uint32_t found = 0;
  while (!in.empty()) {
    char tag = in[0];
    in.remove_prefix(1);
    Slice key, value;
    switch (tag) {
      case kTypeValue:
        if (!GetLengthPrefixed(&in, &key) || !GetLengthPrefixed(&in, &value))
          return Status::Corruption("bad write batch Put");
        if (h) h->Put(key, value);
        break;
      case kTypeDeletion:
        if (!GetLengthPrefixed(&in, &key)) return Status::Corruption("bad write batch Delete");
        if (h) h->Delete(key);
        break;
      default:
        return Status::Corruption("unknown write batch tag");
    }
    found++;
  }
  if (found != n) return Status::Corruption("write batch count mismatch");
  return Status::OK();
}

namespace {
class MemTableInserter : public WriteBatchInternal::Handler {
 public:
  MemTableInserter(uint64_t seq, MemTable* m) : seq_(seq), mem_(m) {}
  void Put(const Slice& k, const Slice& v) override { mem_->Add(seq_++, kTypeValue, k, v); }
  void Delete(const Slice& k) override { mem_->Add(seq_++, kTypeDeletion, k, Slice()); }

 private:
  uint64_t seq_;
  MemTable* mem_;
};
}  // namespace

Status WriteBatchInternal::InsertInto(const Slice& contents, MemTable* mem) {
  uint64_t seq;
  uint32_t n;
  Status s = Iterate(contents, nullptr, &seq, &n);  // validate fully before touching the memtable
  if (!s.ok()) return s;
  if (n != 0 && seq + n - 1 > kMaxSequence) return Status::Corruption("sequence number overflow");
  MemTableInserter ins(seq, mem);
  return Iterate(contents, &ins, nullptr, nullptr);
}

}  // namespace lsm

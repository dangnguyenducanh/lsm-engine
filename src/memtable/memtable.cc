#include "memtable/memtable.h"

#include <cstring>

namespace lsm {

namespace {
// Entry start -> internal key slice (varint32 length prefix is always well formed: we wrote it).
Slice EntryKey(const char* e) {
  uint32_t n;
  const char* p = GetVarint32Ptr(e, e + 5, &n);
  return Slice(p, n);
}
Slice EntryValue(const char* e) {
  Slice k = EntryKey(e);
  const char* p = k.data() + k.size();
  uint32_t n;
  p = GetVarint32Ptr(p, p + 5, &n);
  return Slice(p, n);
}
}  // namespace

int MemTable::EntryCmp::operator()(const char* a, const char* b) const {
  return InternalKeyCompare(EntryKey(a), EntryKey(b));
}

void MemTable::Add(uint64_t seq, ValueType type, const Slice& key, const Slice& value) {
  const size_t ikey_len = key.size() + 8;
  const size_t total = static_cast<size_t>(VarintLength(ikey_len)) + ikey_len +
                       static_cast<size_t>(VarintLength(value.size())) + value.size();
  // Build the entry in a scratch buffer, then the skip list copies it behind the node (one copy; the
  // alternative, allocating the node first, would leak list internals into the memtable).
  std::string buf;
  buf.reserve(total);
  PutVarint32(&buf, static_cast<uint32_t>(ikey_len));
  AppendInternalKey(&buf, key, seq, type);
  PutVarint32(&buf, static_cast<uint32_t>(value.size()));
  buf.append(value.data(), value.size());
  table_.Insert(buf.data(), buf.size());
  empty_.store(false, std::memory_order_relaxed);
}

MemTable::Result MemTable::Get(const LookupKey& key, std::string* value) const {
  Table::Iterator it(&table_);
  it.Seek(key.memtable_key().data());
  if (!it.Valid()) return Result::kNotPresent;
  const char* e = it.entry();
  Slice ik = EntryKey(e);
  if (ExtractUserKey(ik) != key.user_key()) return Result::kNotPresent;
  uint64_t tr = DecodeFixed64(ik.data() + ik.size() - 8);
  if ((tr & 0xFF) == kTypeDeletion) return Result::kDeleted;
  Slice v = EntryValue(e);
  value->assign(v.data(), v.size());
  return Result::kFound;
}

class MemTable::MemIter : public InternalIterator {
 public:
  explicit MemIter(const Table* t) : it_(t) {}
  bool Valid() const override { return it_.Valid(); }
  void SeekToFirst() override { it_.SeekToFirst(); }
  void Seek(const Slice& target) override {
    tmp_.clear();
    PutVarint32(&tmp_, static_cast<uint32_t>(target.size()));
    tmp_.append(target.data(), target.size());
    it_.Seek(tmp_.data());
  }
  void Next() override { it_.Next(); }
  Slice key() const override { return EntryKey(it_.entry()); }
  Slice value() const override { return EntryValue(it_.entry()); }
  Status status() const override { return Status::OK(); }

 private:
  Table::Iterator it_;
  std::string tmp_;
};

std::unique_ptr<InternalIterator> MemTable::NewIterator() const { return std::make_unique<MemIter>(&table_); }

}  // namespace lsm

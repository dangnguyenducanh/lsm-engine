// MemTable: the sorted in-memory table over internal keys. Entry layout in the arena:
//   varint32 internal_key_len | internal_key | varint32 value_len | value
// Single writer (the commit-group leader), any number of lock-free readers (see skiplist.h).
#pragma once
#include <memory>
#include <string>

#include "db/dbformat.h"
#include "lsm/status.h"
#include "memtable/skiplist.h"
#include "table/internal_iterator.h"
#include "util/arena.h"

namespace lsm {

class MemTable {
 public:
  MemTable() : table_(EntryCmp(), &arena_) {}
  MemTable(const MemTable&) = delete;
  MemTable& operator=(const MemTable&) = delete;

  void Add(uint64_t seq, ValueType type, const Slice& key, const Slice& value);

  enum class Result { kNotPresent, kFound, kDeleted };
  // Looks up the newest entry for key.user_key() visible at the key's snapshot sequence.
  Result Get(const LookupKey& key, std::string* value) const;

  size_t ApproximateMemoryUsage() const { return arena_.MemoryUsage(); }
  bool empty() const { return empty_.load(std::memory_order_relaxed); }

  // Keys are internal keys. The iterator keeps no reference counting: hold a shared_ptr<MemTable>.
  std::unique_ptr<InternalIterator> NewIterator() const;

 private:
  struct EntryCmp {
    int operator()(const char* a, const char* b) const;
  };
  using Table = SkipList<EntryCmp>;
  class MemIter;
  Arena arena_;
  Table table_;
  std::atomic<bool> empty_{true};
};

}  // namespace lsm

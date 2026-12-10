// Engine-side access to WriteBatch internals (friend of WriteBatch).
#pragma once
#include <cstdint>

#include "lsm/slice.h"
#include "lsm/status.h"
#include "lsm/write_batch.h"

namespace lsm {

class MemTable;

struct WriteBatchInternal {
  class Handler {
   public:
    virtual ~Handler() = default;
    virtual void Put(const Slice& key, const Slice& value) = 0;
    virtual void Delete(const Slice& key) = 0;
  };

  static uint64_t Sequence(const WriteBatch& b);
  static void SetSequence(WriteBatch* b, uint64_t seq);  // entry i gets seq + i
  static Slice Contents(const WriteBatch& b);
  static void SetContents(WriteBatch* b, const Slice& c);
  static bool Invalid(const WriteBatch& b);

  // Decodes `contents`; checks count, lengths and that no bytes remain. h may be null (validate only).
  static Status Iterate(const Slice& contents, Handler* h, uint64_t* first_seq, uint32_t* count);
  // Validates, then applies to the memtable with consecutive sequence numbers.
  static Status InsertInto(const Slice& contents, MemTable* mem);
};

}  // namespace lsm

// WriteBatch: an atomic group of Put/Delete. One batch = one WAL record = atomic after recovery.
// Encoding (docs/FORMAT.md): fixed64 first_seq | fixed32 count | count x entry.
#pragma once
#include <cstddef>
#include <string>

#include "lsm/slice.h"
#include "lsm/status.h"

namespace lsm {

class WriteBatch {
 public:
  WriteBatch() { Clear(); }
  void Put(Slice key, Slice value);
  void Delete(Slice key);
  void Clear();
  size_t Count() const;
  size_t ApproximateSize() const { return rep_.size(); }

 private:
  friend struct WriteBatchInternal;
  std::string rep_;
  bool invalid_ = false;  // a key or value exceeded the size limits; DB::Write rejects the batch
};

}  // namespace lsm

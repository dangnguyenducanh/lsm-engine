#pragma once
#include "lsm/slice.h"
#include "lsm/status.h"

namespace lsm {

// Forward-only iterator over user keys, consistent as of its creation. Must be destroyed before the DB.
class Iterator {
 public:
  virtual ~Iterator() = default;
  virtual bool Valid() const = 0;
  virtual void SeekToFirst() = 0;
  virtual void Seek(Slice target) = 0;  // first key >= target
  virtual void Next() = 0;              // requires Valid()
  virtual Slice key() const = 0;        // valid until the next move
  virtual Slice value() const = 0;
  virtual Status status() const = 0;
};

}  // namespace lsm

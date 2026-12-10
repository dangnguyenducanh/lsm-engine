// Block payload (SPEC 4.6): entries ++ restart_array ++ fixed32 num_restarts.
//   entry = varint32 shared | varint32 non_shared | varint32 value_len | key[shared..] delta | value
// Every `restart_interval`-th entry stores its full key (shared = 0) and its offset goes into the
// restart array, so a seek can binary-search the restarts and then scan at most `interval` entries.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "lsm/slice.h"

namespace lsm {

class BlockBuilder {
 public:
  explicit BlockBuilder(int restart_interval) : interval_(restart_interval) { Reset(); }
  void Reset();
  void Add(const Slice& key, const Slice& value);  // keys must be added in ascending order
  Slice Finish();                                  // appends the restart array; valid until Reset()
  size_t CurrentSizeEstimate() const { return buf_.size() + 4 * restarts_.size() + 4; }
  bool empty() const { return buf_.empty(); }

 private:
  int interval_;
  std::string buf_;
  std::vector<uint32_t> restarts_;
  int counter_ = 0;  // entries since the last restart
  std::string last_key_;
  bool finished_ = false;
};

}  // namespace lsm

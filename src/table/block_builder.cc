#include "table/block_builder.h"

#include <algorithm>
#include <cassert>

#include "util/coding.h"

namespace lsm {

void BlockBuilder::Reset() {
  buf_.clear();
  restarts_.assign(1, 0);  // first entry is always a restart point
  counter_ = 0;
  last_key_.clear();
  finished_ = false;
}

void BlockBuilder::Add(const Slice& key, const Slice& value) {
  assert(!finished_);
  size_t shared = 0;
  if (counter_ < interval_) {
    const size_t m = std::min(last_key_.size(), key.size());
    while (shared < m && last_key_[shared] == key[shared]) shared++;
  } else {
    restarts_.push_back(static_cast<uint32_t>(buf_.size()));
    counter_ = 0;
  }
  PutVarint32(&buf_, static_cast<uint32_t>(shared));
  PutVarint32(&buf_, static_cast<uint32_t>(key.size() - shared));
  PutVarint32(&buf_, static_cast<uint32_t>(value.size()));
  buf_.append(key.data() + shared, key.size() - shared);
  buf_.append(value.data(), value.size());
  last_key_.resize(shared);
  last_key_.append(key.data() + shared, key.size() - shared);
  counter_++;
}

Slice BlockBuilder::Finish() {
  for (uint32_t r : restarts_) PutFixed32(&buf_, r);
  PutFixed32(&buf_, static_cast<uint32_t>(restarts_.size()));
  finished_ = true;
  return Slice(buf_);
}

}  // namespace lsm

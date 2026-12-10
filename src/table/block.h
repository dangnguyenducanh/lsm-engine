// Block: parsed, immutable block payload (data or index). Iteration is bounds-checked against the
// payload so a corrupt block yields Corruption from the iterator, never an out-of-bounds read.
#pragma once
#include <cstdint>
#include <memory>
#include <string>

#include "lsm/slice.h"
#include "lsm/status.h"
#include "table/internal_iterator.h"

namespace lsm {

class Block : public std::enable_shared_from_this<Block> {
 public:
  using Comparator = int (*)(const Slice&, const Slice&);

  // Validates the restart array (num_restarts > 0, array fits, every offset inside the entries area).
  static Status Create(std::string payload, std::shared_ptr<const Block>* out);
  // Same validation over bytes that someone else owns (a file mapping); `keep` pins them for the block's lifetime.
  static Status CreateView(Slice payload, std::shared_ptr<const void> keep, std::shared_ptr<const Block>* out);

  size_t size() const { return len_; }  // cache charge

  // The iterator holds a shared_ptr to the block, so a cache eviction cannot free it under a reader.
  std::unique_ptr<InternalIterator> NewIterator(Comparator cmp) const;

 private:
  class Iter;
  Block() = default;
  Status Init();  // reads the restart array out of base_/len_ and validates it
  std::string owned_;                 // the bytes, when this block owns them
  std::shared_ptr<const void> keep_;  // the mapping, when it is a view
  const char* base_ = nullptr;
  size_t len_ = 0;
  uint32_t num_restarts_ = 0;
  uint32_t restart_offset_ = 0;  // where the restart array starts
};

}  // namespace lsm

#include "util/arena.h"

#include <cstdint>

namespace lsm {

char* Arena::NewBlock(size_t bytes) {
  // new char[] is aligned to alignof(max_align_t), so block starts are 8-aligned.
  blocks_.emplace_back(new char[bytes]);
  return blocks_.back().get();
}

char* Arena::AllocateFallback(size_t bytes) {
  if (bytes > kBlockSize / 4) return NewBlock(bytes);  // big entry: own block, keeps the tail of the current one
  ptr_ = NewBlock(kBlockSize);
  remaining_ = kBlockSize;
  char* r = ptr_;
  ptr_ += bytes;
  remaining_ -= bytes;
  return r;
}

char* Arena::Allocate(size_t bytes) {
  // Usage counts bytes handed out, not blocks reserved: a fresh 4 KiB block must not make an empty
  // memtable look full when write_buffer_size is 4 KiB (the model test uses such tiny buffers).
  usage_.fetch_add(bytes, std::memory_order_relaxed);
  if (bytes <= remaining_) {
    char* r = ptr_;
    ptr_ += bytes;
    remaining_ -= bytes;
    return r;
  }
  return AllocateFallback(bytes);
}

char* Arena::AllocateAligned(size_t bytes) {
  size_t mod = reinterpret_cast<uintptr_t>(ptr_) & 7;
  size_t slop = mod == 0 ? 0 : 8 - mod;
  usage_.fetch_add(bytes + slop, std::memory_order_relaxed);
  if (bytes + slop <= remaining_) {
    char* r = ptr_ + slop;
    ptr_ += bytes + slop;
    remaining_ -= bytes + slop;
    return r;
  }
  return AllocateFallback(bytes);  // fresh blocks are 8-aligned
}

}  // namespace lsm

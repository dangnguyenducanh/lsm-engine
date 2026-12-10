// Arena: bump allocator for the memtable. One writer allocates; MemoryUsage() may be read by anyone.
// Everything is freed at once when the arena dies (memtables are never edited in place).
#pragma once
#include <atomic>
#include <cstddef>
#include <memory>
#include <vector>

namespace lsm {

class Arena {
 public:
  Arena() = default;
  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;

  char* Allocate(size_t bytes);         // no alignment
  char* AllocateAligned(size_t bytes);  // 8-byte aligned (skip-list nodes hold atomics)
  // Bytes handed out (including alignment padding); block slack is not counted.
  size_t MemoryUsage() const { return usage_.load(std::memory_order_relaxed); }

 private:
  static constexpr size_t kBlockSize = 4096;
  char* AllocateFallback(size_t bytes);
  char* NewBlock(size_t bytes);

  char* ptr_ = nullptr;
  size_t remaining_ = 0;
  std::vector<std::unique_ptr<char[]>> blocks_;
  std::atomic<size_t> usage_{0};
};

}  // namespace lsm

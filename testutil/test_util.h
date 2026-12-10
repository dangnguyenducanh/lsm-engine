// Helpers shared by tests, tools and (later) the benchmark.
#pragma once
#include <cstdint>
#include <string>

#include "lsm/slice.h"

namespace lsm::testutil {

// A fresh directory under <repo>/data/test/ (gitignored), removed with its contents on destruction.
class TempDir {
 public:
  explicit TempDir(const std::string& tag);
  ~TempDir();
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

// Deterministic key/value generators (SPEC section 3).
std::string Key(uint64_t i);  // 16-byte zero-padded decimal, like db_bench
std::string Value(uint64_t seed, uint64_t i, size_t size);  // incompressible, reproducible from (seed, i)

}  // namespace lsm::testutil

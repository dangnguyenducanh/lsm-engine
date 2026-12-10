#include "testutil/test_util.h"

#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <filesystem>

#include "util/random.h"

namespace lsm::testutil {

TempDir::TempDir(const std::string& tag) {
  static std::atomic<int> counter{0};
  namespace fs = std::filesystem;
  const fs::path root = fs::path(LSM_SOURCE_DIR) / "data" / "test";
  fs::create_directories(root);
  path_ = (root / (tag + "-" + std::to_string(::getpid()) + "-" + std::to_string(counter++))).string();
  fs::remove_all(path_);
  fs::create_directories(path_);
}

TempDir::~TempDir() {
  std::error_code ec;
  std::filesystem::remove_all(path_, ec);
}

std::string Key(uint64_t i) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%016llu", static_cast<unsigned long long>(i));
  return buf;
}

std::string Value(uint64_t seed, uint64_t i, size_t size) {
  uint64_t sm = seed ^ (i * 0x9E3779B97F4A7C15ull);
  Random r(SplitMix64(&sm));
  std::string v;
  v.resize(size);
  for (size_t j = 0; j < size; j += 8) {
    uint64_t x = r.Next();
    for (size_t k = 0; k < 8 && j + k < size; k++) v[j + k] = static_cast<char>(x >> (8 * k));
  }
  return v;
}

}  // namespace lsm::testutil

// Workload generators shared by every engine adapter: keys, values, the latency histogram and the scrambled
// zipfian generator. Everything is a pure function of (seed, index), so both engines see identical operations.
#pragma once
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "util/random.h"  // lsm::Random (xoshiro256**), lsm::SplitMix64

namespace bench {

constexpr size_t kKeySize = 16;

// Key(i) = 16-byte zero-padded decimal, as in LevelDB's db_bench.
inline void MakeKey(uint64_t i, char* out) {
  for (int d = static_cast<int>(kKeySize) - 1; d >= 0; d--) {
    out[d] = static_cast<char>('0' + i % 10);
    i /= 10;
  }
}

// Value(seed, i, size): pseudo-random, incompressible, reproducible so reads can verify content.
inline void MakeValue(uint64_t seed, uint64_t i, size_t size, std::string* out) {
  out->resize(size);
  uint64_t sm = seed ^ (i * 0x9E3779B97F4A7C15ull + 0x1234567);
  lsm::Random rnd(lsm::SplitMix64(&sm));
  size_t pos = 0;
  while (pos + 8 <= size) {
    uint64_t w = rnd.Next();
    std::copy_n(reinterpret_cast<const char*>(&w), 8, out->data() + pos);
    pos += 8;
  }
  if (pos < size) {
    uint64_t w = rnd.Next();
    std::copy_n(reinterpret_cast<const char*>(&w), size - pos, out->data() + pos);
  }
}

inline uint64_t NowNs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Log-linear histogram over nanoseconds, 64 sub-buckets per power of two (1.6 % resolution, better than the
// 2 % the spec asks for), exact below 128 ns, range up to 2^63 ns.
class Histogram {
 public:
  Histogram() : b_(64 * 60, 0) {}
  void Add(uint64_t ns) {
    b_[Index(ns)]++;
    n_++;
    max_ = std::max(max_, ns);
  }
  void Merge(const Histogram& o) {
    for (size_t i = 0; i < b_.size(); i++) b_[i] += o.b_[i];
    n_ += o.n_;
    max_ = std::max(max_, o.max_);
  }
  uint64_t count() const { return n_; }
  uint64_t max() const { return max_; }
  // Representative value (bucket middle) of the p-th percentile, p in [0, 100].
  double Percentile(double p) const {
    if (n_ == 0) return 0;
    const uint64_t target = std::max<uint64_t>(1, static_cast<uint64_t>(std::ceil(p / 100.0 * static_cast<double>(n_))));
    uint64_t cum = 0;
    for (size_t i = 0; i < b_.size(); i++) {
      cum += b_[i];
      if (cum >= target) return std::min<double>(Mid(i), static_cast<double>(max_));
    }
    return static_cast<double>(max_);
  }

 private:
  static size_t Index(uint64_t ns) {
    if (ns < 64) return ns;
    const int e = 63 - std::countl_zero(ns);  // >= 6
    const size_t sub = (ns >> (e - 6)) & 63;
    return static_cast<size_t>(e - 5) * 64 + sub;
  }
  static double Mid(size_t idx) {
    if (idx < 64) return static_cast<double>(idx);
    const int e = static_cast<int>(idx / 64) + 5;
    const uint64_t sub = idx % 64;
    const double lo = static_cast<double>((64 + sub) << (e - 6));
    const double width = static_cast<double>(1ull << (e - 6));
    return lo + width / 2;
  }
  std::vector<uint64_t> b_;
  uint64_t n_ = 0, max_ = 0;
};

// Scrambled zipfian over [0, n): Gray et al., "Quickly generating billion-record synthetic databases"
// (SIGMOD 1994) for the rank, then the YCSB FNV-64 scramble so hot keys are spread over the key space.
class ScrambledZipf {
 public:
  ScrambledZipf(uint64_t n, double theta) : n_(n), theta_(theta) {
    zetan_ = 0;
    for (uint64_t i = 1; i <= n; i++) zetan_ += 1.0 / std::pow(static_cast<double>(i), theta);
    const double zeta2 = 1.0 + 1.0 / std::pow(2.0, theta);
    alpha_ = 1.0 / (1.0 - theta);
    eta_ = (1.0 - std::pow(2.0 / static_cast<double>(n), 1.0 - theta)) / (1.0 - zeta2 / zetan_);
  }
  uint64_t Next(lsm::Random* r) const {
    const double u = static_cast<double>(r->Next() >> 11) * (1.0 / 9007199254740992.0);
    const double uz = u * zetan_;
    uint64_t rank;
    if (uz < 1.0) rank = 0;
    else if (uz < 1.0 + std::pow(0.5, theta_)) rank = 1;
    else rank = static_cast<uint64_t>(static_cast<double>(n_) * std::pow(eta_ * u - eta_ + 1.0, alpha_));
    if (rank >= n_) rank = n_ - 1;
    return Fnv64(rank) % n_;
  }

 private:
  static uint64_t Fnv64(uint64_t v) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (int i = 0; i < 8; i++) {
      h ^= (v & 0xff);
      h *= 0x100000001B3ull;
      v >>= 8;
    }
    return h;
  }
  uint64_t n_;
  double theta_, zetan_, alpha_, eta_;
};

// Seeded Fisher-Yates permutation of [0, n): fillrandom writes every key exactly once.
inline std::vector<uint32_t> Permutation(uint64_t n, uint64_t seed) {
  std::vector<uint32_t> p(n);
  for (uint64_t i = 0; i < n; i++) p[i] = static_cast<uint32_t>(i);
  lsm::Random r(seed);
  for (uint64_t i = n; i > 1; i--) std::swap(p[i - 1], p[r.Uniform(i)]);
  return p;
}

}  // namespace bench

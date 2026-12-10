#include "table/bloom.h"

#include <algorithm>
#include <cmath>

#include "util/hash.h"

namespace lsm {
namespace {
inline uint32_t Rotr32(uint32_t x, int r) { return (x >> r) | (x << (32 - r)); }

// Probe i of hash h over nbits bits. Multiply-shift maps a uint32 uniformly onto [0, nbits) without
// a modulo (nbits < 2^32 always holds: a filter is at most one file's worth of keys).
template <class F>
void Probes(uint64_t h, int k, uint64_t nbits, F&& f) {
  uint32_t g = static_cast<uint32_t>(h);
  const uint32_t delta = Rotr32(static_cast<uint32_t>(h >> 32), 17) | 1;  // odd, so probes differ
  for (int i = 0; i < k; i++) {
    if (!f((static_cast<uint64_t>(g) * nbits) >> 32)) return;
    g += delta;
  }
}
}  // namespace

int BloomNumProbes(int bits_per_key) {
  int k = static_cast<int>(std::lround(bits_per_key * 0.6931471805599453));
  return std::clamp(k, 1, 30);
}

void BloomBuilder::AddKey(const Slice& user_key) { hashes_.push_back(Hash64(user_key.data(), user_key.size())); }

std::string BloomBuilder::Finish() const {
  uint64_t nbits = std::max<uint64_t>(64, static_cast<uint64_t>(hashes_.size()) * static_cast<uint64_t>(bits_per_key_));
  nbits = (nbits + 7) / 8 * 8;
  const int k = BloomNumProbes(bits_per_key_);
  std::string out(nbits / 8, '\0');
  for (uint64_t h : hashes_) {
    Probes(h, k, nbits, [&](uint64_t bit) {
      out[bit / 8] = static_cast<char>(static_cast<uint8_t>(out[bit / 8]) | (1u << (bit % 8)));
      return true;
    });
  }
  out.push_back(static_cast<char>(k));
  return out;
}

bool BloomMayContain(const Slice& filter, const Slice& user_key) {
  if (filter.size() < 2) return true;  // malformed or empty: never answer "absent" wrongly
  const int k = static_cast<uint8_t>(filter[filter.size() - 1]);
  if (k < 1 || k > 30) return true;
  const uint64_t nbits = (filter.size() - 1) * 8;
  bool maybe = true;
  Probes(Hash64(user_key.data(), user_key.size()), k, nbits, [&](uint64_t bit) {
    if (!(static_cast<uint8_t>(filter[bit / 8]) & (1u << (bit % 8)))) {
      maybe = false;
      return false;
    }
    return true;
  });
  return maybe;
}

}  // namespace lsm

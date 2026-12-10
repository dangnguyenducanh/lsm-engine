#include "util/hash.h"

#include <bit>
#include <cstring>

namespace lsm {
namespace {
// Little-endian 64-bit load. On a little-endian machine this is one instruction (the old byte-by-byte loop cost about
// 8 instructions per word and showed up as 7 % of a Get in a callgrind profile); the value, and so every Bloom filter
// bit and cache shard, is unchanged.
inline uint64_t Load64(const char* p) {
  uint64_t w;
  std::memcpy(&w, p, 8);
  if constexpr (std::endian::native == std::endian::big) w = __builtin_bswap64(w);
  return w;
}
}  // namespace

uint64_t Hash64(const char* p, size_t n) {
  uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
  size_t left = n;
  while (left >= 8) {
    const uint64_t w = Load64(p);
    h = (h ^ w) * 0xFF51AFD7ED558CCDull;
    h ^= h >> 32;
    p += 8;
    left -= 8;
  }
  uint64_t w = 0;  // tail of 0..7 bytes, zero padded; always mixed so length-0 and length-8 differ in path
  for (size_t i = left; i > 0; i--) w = (w << 8) | static_cast<uint8_t>(p[i - 1]);
  h = (h ^ w) * 0xC4CEB9FE1A85EC53ull;
  h ^= h >> 29;
  // murmur3 fmix64 (Austin Appleby, public domain)
  h ^= h >> 33;
  h *= 0xFF51AFD7ED558CCDull;
  h ^= h >> 33;
  h *= 0xC4CEB9FE1A85EC53ull;
  h ^= h >> 33;
  return h;
}

}  // namespace lsm

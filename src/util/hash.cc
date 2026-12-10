#include "util/hash.h"

namespace lsm {

uint64_t Hash64(const char* p, size_t n) {
  uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
  size_t left = n;
  while (left >= 8) {
    uint64_t w = 0;
    for (int i = 7; i >= 0; i--) w = (w << 8) | static_cast<uint8_t>(p[i]);  // LE load, endian-independent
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

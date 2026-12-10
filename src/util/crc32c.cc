#include "util/crc32c.h"

#include <array>
#include <cstring>

#if defined(__x86_64__)
#include <nmmintrin.h>
#endif

namespace lsm::crc32c {
namespace {

// T[k][b]: the CRC of byte b followed by k zero bytes; lets slicing-by-8 consume 8 bytes per step.
constexpr std::array<std::array<uint32_t, 256>, 8> MakeTables() {
  std::array<std::array<uint32_t, 256>, 8> t{};
  for (uint32_t i = 0; i < 256; i++) {
    uint32_t c = i;
    for (int j = 0; j < 8; j++) c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : (c >> 1);
    t[0][i] = c;
  }
  for (uint32_t i = 0; i < 256; i++)
    for (int k = 1; k < 8; k++) t[k][i] = (t[k - 1][i] >> 8) ^ t[0][t[k - 1][i] & 0xFF];
  return t;
}
constexpr auto kT = MakeTables();

uint32_t Load32(const char* p) {
  uint32_t v;
  std::memcpy(&v, p, 4);  // little-endian host assumed (x86-64); the engine's on-disk format is LE anyway
  return v;
}

}  // namespace

namespace internal {

uint32_t ExtendSoft(uint32_t crc, const char* data, size_t n) {
  uint32_t l = crc ^ 0xFFFFFFFFu;
  const auto* p = reinterpret_cast<const uint8_t*>(data);
  while (n >= 8) {
    uint32_t a = Load32(reinterpret_cast<const char*>(p)) ^ l;
    uint32_t b = Load32(reinterpret_cast<const char*>(p) + 4);
    l = kT[7][a & 0xFF] ^ kT[6][(a >> 8) & 0xFF] ^ kT[5][(a >> 16) & 0xFF] ^ kT[4][a >> 24] ^
        kT[3][b & 0xFF] ^ kT[2][(b >> 8) & 0xFF] ^ kT[1][(b >> 16) & 0xFF] ^ kT[0][b >> 24];
    p += 8;
    n -= 8;
  }
  while (n--) l = kT[0][(l ^ *p++) & 0xFF] ^ (l >> 8);
  return l ^ 0xFFFFFFFFu;
}

#if defined(__x86_64__)
__attribute__((target("sse4.2"))) uint32_t ExtendHw(uint32_t crc, const char* data, size_t n) {
  uint64_t l = crc ^ 0xFFFFFFFFu;
  while (n >= 8) {
    uint64_t w;
    std::memcpy(&w, data, 8);
    l = _mm_crc32_u64(l, w);
    data += 8;
    n -= 8;
  }
  uint32_t l32 = static_cast<uint32_t>(l);
  while (n--) l32 = _mm_crc32_u8(l32, static_cast<uint8_t>(*data++));
  return l32 ^ 0xFFFFFFFFu;
}
bool HwAvailable() { return __builtin_cpu_supports("sse4.2"); }
#else
uint32_t ExtendHw(uint32_t crc, const char* data, size_t n) { return ExtendSoft(crc, data, n); }
bool HwAvailable() { return false; }
#endif

}  // namespace internal

uint32_t Extend(uint32_t crc, const char* data, size_t n) {
  static const bool hw = internal::HwAvailable();  // decided once at first use
  return hw ? internal::ExtendHw(crc, data, n) : internal::ExtendSoft(crc, data, n);
}

}  // namespace lsm::crc32c

// CRC32C (Castagnoli), reflected polynomial 0x82F63B78, init and final xor 0xFFFFFFFF.
// Hardware path: SSE4.2 crc32 instruction chosen at startup; fallback: slicing-by-8
// (Kounavis and Berry, 2005). Both give identical results (tested).
//
// Masking (Mask/Unmask): a CRC of data that itself contains CRCs is a weak check, so the value stored
// on disk is rotr32(crc, 15) + 0xA282EAD8. The rotation amount and the constant are the ones used by
// LevelDB's log/table formats and the Snappy framing format; I carry only these two constants over.
#pragma once
#include <cstddef>
#include <cstdint>

namespace lsm::crc32c {

uint32_t Extend(uint32_t crc, const char* data, size_t n);  // Extend(Value(a), b) == Value(a ++ b)
inline uint32_t Value(const char* data, size_t n) { return Extend(0, data, n); }

namespace internal {
uint32_t ExtendSoft(uint32_t crc, const char* data, size_t n);
uint32_t ExtendHw(uint32_t crc, const char* data, size_t n);  // only call when HwAvailable()
bool HwAvailable();
}  // namespace internal

constexpr uint32_t kMaskDelta = 0xA282EAD8u;
inline uint32_t Mask(uint32_t crc) { return ((crc >> 15) | (crc << 17)) + kMaskDelta; }
inline uint32_t Unmask(uint32_t masked) {
  uint32_t r = masked - kMaskDelta;
  return (r >> 17) | (r << 15);
}

}  // namespace lsm::crc32c

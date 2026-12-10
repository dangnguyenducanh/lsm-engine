// Little-endian fixed-width and LEB128 varint coding. Decoders never read past the input and report
// failure (return false / nullptr) on truncated or over-long input instead of crashing.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>

#include "lsm/slice.h"

namespace lsm {

inline void EncodeFixed32(char* dst, uint32_t v) {
  for (int i = 0; i < 4; i++) dst[i] = static_cast<char>(v >> (8 * i));
}
inline void EncodeFixed64(char* dst, uint64_t v) {
  for (int i = 0; i < 8; i++) dst[i] = static_cast<char>(v >> (8 * i));
}
inline uint32_t DecodeFixed32(const char* p) {
  uint32_t v = 0;
  for (int i = 3; i >= 0; i--) v = (v << 8) | static_cast<uint8_t>(p[i]);
  return v;
}
inline uint64_t DecodeFixed64(const char* p) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--) v = (v << 8) | static_cast<uint8_t>(p[i]);
  return v;
}

inline void PutFixed32(std::string* d, uint32_t v) {
  char b[4];
  EncodeFixed32(b, v);
  d->append(b, 4);
}
inline void PutFixed64(std::string* d, uint64_t v) {
  char b[8];
  EncodeFixed64(b, v);
  d->append(b, 8);
}

// Writes v at dst, returns the end pointer. dst needs 5 / 10 bytes of room.
inline char* EncodeVarint64(char* dst, uint64_t v) {
  auto* p = reinterpret_cast<uint8_t*>(dst);
  while (v >= 128) {
    *p++ = static_cast<uint8_t>(v | 128);
    v >>= 7;
  }
  *p++ = static_cast<uint8_t>(v);
  return reinterpret_cast<char*>(p);
}
inline char* EncodeVarint32(char* dst, uint32_t v) { return EncodeVarint64(dst, v); }

inline void PutVarint32(std::string* d, uint32_t v) {
  char b[5];
  d->append(b, static_cast<size_t>(EncodeVarint32(b, v) - b));
}
inline void PutVarint64(std::string* d, uint64_t v) {
  char b[10];
  d->append(b, static_cast<size_t>(EncodeVarint64(b, v) - b));
}
inline void PutLengthPrefixed(std::string* d, const Slice& s) {
  PutVarint32(d, static_cast<uint32_t>(s.size()));
  d->append(s.data(), s.size());
}

inline int VarintLength(uint64_t v) {
  int n = 1;
  while (v >= 128) {
    v >>= 7;
    n++;
  }
  return n;
}

// Decode from [p, limit). Returns the pointer after the varint, or nullptr when the input is
// truncated, longer than 5 bytes, or does not fit in 32 bits.
inline const char* GetVarint32Ptr(const char* p, const char* limit, uint32_t* v) {
  uint32_t r = 0;
  for (int shift = 0; shift <= 28 && p < limit; shift += 7) {
    uint32_t b = static_cast<uint8_t>(*p++);
    if (shift == 28 && b > 0x0F) return nullptr;  // would overflow 32 bits
    r |= (b & 127u) << shift;
    if (!(b & 128u)) {
      *v = r;
      return p;
    }
  }
  return nullptr;
}
inline const char* GetVarint64Ptr(const char* p, const char* limit, uint64_t* v) {
  uint64_t r = 0;
  for (int shift = 0; shift <= 63 && p < limit; shift += 7) {
    uint64_t b = static_cast<uint8_t>(*p++);
    if (shift == 63 && b > 1) return nullptr;  // 10th byte may only carry bit 63
    r |= (b & 127u) << shift;
    if (!(b & 128u)) {
      *v = r;
      return p;
    }
  }
  return nullptr;
}

// Slice-consuming forms: advance *in on success, leave it untouched on failure.
inline bool GetVarint32(Slice* in, uint32_t* v) {
  const char* q = GetVarint32Ptr(in->data(), in->data() + in->size(), v);
  if (!q) return false;
  *in = Slice(q, static_cast<size_t>(in->data() + in->size() - q));
  return true;
}
inline bool GetVarint64(Slice* in, uint64_t* v) {
  const char* q = GetVarint64Ptr(in->data(), in->data() + in->size(), v);
  if (!q) return false;
  *in = Slice(q, static_cast<size_t>(in->data() + in->size() - q));
  return true;
}
inline bool GetFixed32(Slice* in, uint32_t* v) {
  if (in->size() < 4) return false;
  *v = DecodeFixed32(in->data());
  in->remove_prefix(4);
  return true;
}
inline bool GetFixed64(Slice* in, uint64_t* v) {
  if (in->size() < 8) return false;
  *v = DecodeFixed64(in->data());
  in->remove_prefix(8);
  return true;
}
inline bool GetLengthPrefixed(Slice* in, Slice* out) {
  Slice t = *in;
  uint32_t n;
  if (!GetVarint32(&t, &n) || t.size() < n) return false;
  *out = Slice(t.data(), n);
  t.remove_prefix(n);
  *in = t;
  return true;
}

}  // namespace lsm

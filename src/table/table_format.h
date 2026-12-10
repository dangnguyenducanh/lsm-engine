// SSTable layout constants (SPEC 4.6, docs/FORMAT.md):
//   file   := data_block* filter_block? index_block footer
//   block  := payload | u8 compression_type (always 0) | fixed32 masked_crc32c(payload ++ type)
//   handle := varint64 offset | varint64 size          (size excludes the 5-byte trailer)
//   footer := 56 bytes: filter_off, filter_size, index_off, index_size, num_entries (5 x fixed64),
//             fixed32 format_version = 1, fixed32 masked_crc32c(first 44 bytes), fixed64 magic
#pragma once
#include <cstdint>
#include <string>

#include "lsm/slice.h"
#include "util/coding.h"

namespace lsm {

constexpr size_t kBlockTrailerSize = 5;
constexpr size_t kFooterSize = 56;
constexpr uint32_t kFormatVersion = 1;
constexpr uint64_t kTableMagic = 0x4C534D5353540001ull;  // "LSMSST" 00 01 as a big-endian reading

struct BlockHandle {
  uint64_t offset = 0;
  uint64_t size = 0;
  void EncodeTo(std::string* dst) const {
    PutVarint64(dst, offset);
    PutVarint64(dst, size);
  }
  // Consumes the whole slice: trailing bytes are a corruption.
  bool DecodeFrom(Slice in) { return GetVarint64(&in, &offset) && GetVarint64(&in, &size) && in.empty(); }
};

struct Footer {
  BlockHandle filter, index;
  uint64_t num_entries = 0;
};

}  // namespace lsm

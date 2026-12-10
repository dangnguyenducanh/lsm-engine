// WAL / MANIFEST record framing (SPEC 4.4):
//   record = fixed32 masked_crc32c(fixed32 len ++ payload) | fixed32 len | payload
// No 32 KiB blocks, no fragmentation, no padding. The reader stops at the first bad record.
#pragma once
#include <cstddef>
#include <cstdint>

namespace lsm {

constexpr size_t kLogHeaderSize = 8;
constexpr uint32_t kMaxLogRecord = 128u << 20;

}  // namespace lsm

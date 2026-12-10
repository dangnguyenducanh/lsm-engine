// Hash64: the Bloom filter's hash. On-disk contract (the filter bits depend on it), so the exact
// definition is pinned in SPEC 4.1 and docs/FORMAT.md and checked by a golden test.
#pragma once
#include <cstddef>
#include <cstdint>

namespace lsm {

uint64_t Hash64(const char* p, size_t n);

}  // namespace lsm

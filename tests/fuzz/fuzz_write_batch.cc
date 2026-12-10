// libFuzzer: WriteBatch decoding. A batch that validates must apply to a memtable without error.
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include "db/write_batch_internal.h"
#include "memtable/memtable.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
  Slice c(reinterpret_cast<const char*>(data), size);
  uint64_t seq;
  uint32_t n;
  Status v = WriteBatchInternal::Iterate(c, nullptr, &seq, &n);
  MemTable m;
  Status s = WriteBatchInternal::InsertInto(c, &m);
  if (v.ok() && n > 0 && seq + n - 1 <= kMaxSequence && !s.ok()) std::abort();  // validate-then-apply must agree
  if (!v.ok() && s.ok()) std::abort();
  if (!s.ok() && !m.empty()) std::abort();  // never partially applied
  return 0;
}

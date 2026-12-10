// libFuzzer: LogReader on arbitrary bytes; every record is also fed to the batch and edit decoders.
#include <cstddef>
#include <cstdint>

#include "db/version_edit.h"
#include "db/write_batch_internal.h"
#include "wal/log_reader.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
  LogReader rd{Slice(reinterpret_cast<const char*>(data), size)};
  Slice rec;
  while (rd.ReadRecord(&rec)) {
    (void)WriteBatchInternal::Iterate(rec, nullptr, nullptr, nullptr);
    VersionEdit e;
    (void)e.DecodeFrom(rec);
  }
  return 0;
}

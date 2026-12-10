// libFuzzer: VersionEdit::DecodeFrom, plus encode(decode(x)) must decode again to the same bytes.
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>

#include "db/version_edit.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
  VersionEdit e;
  if (!e.DecodeFrom(Slice(reinterpret_cast<const char*>(data), size)).ok()) return 0;
  std::string a, b;
  e.EncodeTo(&a);
  VersionEdit e2;
  if (!e2.DecodeFrom(a).ok()) std::abort();  // an edit we accepted must survive our own re-encoding
  e2.EncodeTo(&b);
  if (a != b) std::abort();
  return 0;
}

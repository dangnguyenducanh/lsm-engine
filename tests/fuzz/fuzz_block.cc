// libFuzzer: Block::Create + full iteration + seeks on arbitrary bytes. Must never crash or read out of bounds.
#include <cstddef>
#include <cstdint>
#include <string>

#include "db/dbformat.h"
#include "table/block.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
  std::shared_ptr<const Block> b;
  if (!Block::Create(std::string(reinterpret_cast<const char*>(data), size), &b).ok()) return 0;
  for (Block::Comparator cmp : {&BytewiseCompare, &InternalKeyCompare}) {
    auto it = b->NewIterator(cmp);
    size_t steps = 0;
    for (it->SeekToFirst(); it->Valid() && steps < 100000; it->Next()) steps++;
    for (const char* t : {"", "a", "zzzzzzzzzzzz"}) {
      it->Seek(t);
      if (it->Valid()) it->Next();
    }
  }
  return 0;
}

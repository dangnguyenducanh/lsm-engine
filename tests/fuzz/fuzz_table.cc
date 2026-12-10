// libFuzzer: TableReader::Open + scan + Get + VerifyAll on arbitrary file contents.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include "db/dbformat.h"
#include "table/table_reader.h"

namespace {
class MemFile : public lsm::RandomAccessFile {
 public:
  explicit MemFile(std::string d) : d_(std::move(d)) {}
  lsm::Status Read(uint64_t off, size_t n, char* scratch, lsm::Slice* r) const override {
    if (off > d_.size()) off = d_.size();
    n = std::min<size_t>(n, d_.size() - off);
    std::memcpy(scratch, d_.data() + off, n);
    *r = lsm::Slice(scratch, n);
    return lsm::Status::OK();
  }
 private:
  std::string d_;
};
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
  std::string s(reinterpret_cast<const char*>(data), size);
  std::shared_ptr<TableReader> t;
  if (!TableReader::Open(std::make_unique<MemFile>(s), s.size(), 1, nullptr, nullptr, &t).ok()) return 0;
  ReadOptions ro;
  ro.verify_checksums = true;
  auto it = t->NewIterator(ro);
  size_t steps = 0;
  for (it->SeekToFirst(); it->Valid() && steps < 100000; it->Next()) steps++;
  it->Seek(LookupKey("m", 5).internal_key());
  TableReader::GetResult r;
  std::string v;
  (void)t->Get(ro, LookupKey("key", kMaxSequence), &r, &v);
  (void)t->VerifyAll();
  return 0;
}

// lsm_dump: decode and verify the engine's files.
//   lsm_dump sst <file> [--entries]   footer, blocks, verifies every checksum and key order
//   lsm_dump wal <file> [--entries]   records and batches; reports how the log ends
//   lsm_dump manifest <file>          every version edit
// Exit status 0 when the file is intact (a torn WAL/MANIFEST tail is reported but is not an error).
#include <cstdio>
#include <cstring>
#include <string>

#include "db/dbformat.h"
#include "db/version_edit.h"
#include "db/write_batch_internal.h"
#include "lsm/env.h"
#include "table/block.h"
#include "table/table_format.h"
#include "table/table_reader.h"
#include "util/crc32c.h"
#include "wal/log_reader.h"

using namespace lsm;

namespace {

std::string Printable(const Slice& s, size_t max = 40) {
  std::string out;
  for (size_t i = 0; i < s.size() && i < max; i++) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c >= 32 && c < 127 && c != '\\') out.push_back(static_cast<char>(c));
    else {
      char b[8];
      std::snprintf(b, sizeof b, "\\x%02x", c);
      out += b;
    }
  }
  if (s.size() > max) out += "...(" + std::to_string(s.size()) + " bytes)";
  return out;
}

std::string IKeyStr(const Slice& ik) {
  ParsedInternalKey p;
  if (!ParseInternalKey(ik, &p)) return "<bad internal key " + Printable(ik) + ">";
  return "'" + Printable(p.user_key) + "' @" + std::to_string(p.seq) + (p.type == kTypeValue ? " put" : " del");
}

int DumpSst(const std::string& path, bool entries) {
  Env* env = Env::Default();
  uint64_t size = 0;
  Status s = env->GetFileSize(path, &size);
  if (!s.ok()) { std::fprintf(stderr, "%s\n", s.ToString().c_str()); return 2; }
  std::unique_ptr<RandomAccessFile> f;
  s = env->NewRandomAccessFile(path, &f);
  if (!s.ok()) { std::fprintf(stderr, "%s\n", s.ToString().c_str()); return 2; }
  std::shared_ptr<TableReader> t;
  s = TableReader::Open(std::move(f), size, 0, nullptr, nullptr, &t);
  if (!s.ok()) { std::printf("INVALID: %s\n", s.ToString().c_str()); return 1; }
  std::string raw;
  ReadFileToString(env, path, &raw);
  const char* foot = raw.data() + size - kFooterSize;
  std::printf("file size       %llu\n", static_cast<unsigned long long>(size));
  std::printf("filter block    offset %llu size %llu\n", static_cast<unsigned long long>(DecodeFixed64(foot)), static_cast<unsigned long long>(DecodeFixed64(foot + 8)));
  std::printf("index block     offset %llu size %llu\n", static_cast<unsigned long long>(DecodeFixed64(foot + 16)), static_cast<unsigned long long>(DecodeFixed64(foot + 24)));
  std::printf("entries         %llu\n", static_cast<unsigned long long>(DecodeFixed64(foot + 32)));
  std::printf("format version  %u\n", DecodeFixed32(foot + 40));
  Status v = t->VerifyAll();  // every data block checksum, key order, entry count
  std::printf("verify          %s\n", v.ok() ? "OK (all block checksums, key order, entry count)" : v.ToString().c_str());
  if (entries) {
    auto it = t->NewIterator(ReadOptions());
    for (it->SeekToFirst(); it->Valid(); it->Next())
      std::printf("  %s => %s\n", IKeyStr(it->key()).c_str(), Printable(it->value()).c_str());
    if (!it->status().ok()) std::printf("iteration error: %s\n", it->status().ToString().c_str());
  }
  return v.ok() ? 0 : 1;
}

int DumpLog(const std::string& path, bool is_manifest, bool entries) {
  std::string data;
  Status s = ReadFileToString(Env::Default(), path, &data);
  if (!s.ok()) { std::fprintf(stderr, "%s\n", s.ToString().c_str()); return 2; }
  LogReader rd{Slice(data)};
  Slice rec;
  size_t n = 0;
  int rc = 0;
  while (rd.ReadRecord(&rec)) {
    if (is_manifest) {
      VersionEdit e;
      Status d = e.DecodeFrom(rec);
      std::printf("record %zu: ", n);
      if (!d.ok()) { std::printf("%s\n", d.ToString().c_str()); rc = 1; n++; continue; }
      std::printf("edit\n");
      if (e.has_log_number_) std::printf("  log_number %llu\n", static_cast<unsigned long long>(e.log_number_));
      if (e.has_next_file_) std::printf("  next_file_number %llu\n", static_cast<unsigned long long>(e.next_file_));
      if (e.has_last_seq_) std::printf("  last_sequence %llu\n", static_cast<unsigned long long>(e.last_seq_));
      for (auto& [l, f] : e.added_)
        std::printf("  add L%d #%llu size %llu entries %llu [%s .. %s]\n", l, static_cast<unsigned long long>(f.number), static_cast<unsigned long long>(f.file_size),
                    static_cast<unsigned long long>(f.num_entries), IKeyStr(f.smallest).c_str(), IKeyStr(f.largest).c_str());
      for (auto& [l, num] : e.deleted_) std::printf("  delete L%d #%llu\n", l, static_cast<unsigned long long>(num));
      for (auto& [l, k] : e.compact_ptrs_) std::printf("  compact_pointer L%d %s\n", l, IKeyStr(k).c_str());
    } else {
      uint64_t seq;
      uint32_t count;
      Status d = WriteBatchInternal::Iterate(rec, nullptr, &seq, &count);
      std::printf("record %zu: %zu bytes, first_seq %llu, %u ops%s\n", n, rec.size(), static_cast<unsigned long long>(seq), count,
                  d.ok() ? "" : (" BAD: " + d.ToString()).c_str());
      if (!d.ok()) rc = 1;
      if (entries && d.ok()) {
        struct P : WriteBatchInternal::Handler {
          void Put(const Slice& k, const Slice& v) override { std::printf("    put '%s' => %s\n", Printable(k).c_str(), Printable(v).c_str()); }
          void Delete(const Slice& k) override { std::printf("    del '%s'\n", Printable(k).c_str()); }
        } p;
        WriteBatchInternal::Iterate(rec, &p, nullptr, nullptr);
      }
    }
    n++;
  }
  std::printf("%zu good records, %llu bytes\n", n, static_cast<unsigned long long>(rd.end_offset()));
  if (rd.dropped_bytes() > 0) {
    static const char* names[] = {"none", "truncated", "bad length", "bad crc"};
    std::printf("log ends with %llu dropped bytes (%s, %s)\n", static_cast<unsigned long long>(rd.dropped_bytes()),
                names[static_cast<int>(rd.drop_reason())], rd.dropped_is_tail() ? "torn tail" : "NOT a tail: mid-log corruption");
    if (!rd.dropped_is_tail()) rc = 1;
  }
  return rc;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: lsm_dump sst|wal|manifest <file> [--entries]\n");
    return 2;
  }
  const std::string cmd = argv[1], path = argv[2];
  const bool entries = argc > 3 && std::strcmp(argv[3], "--entries") == 0;
  if (cmd == "sst") return DumpSst(path, entries);
  if (cmd == "wal") return DumpLog(path, false, entries);
  if (cmd == "manifest") return DumpLog(path, true, entries);
  std::fprintf(stderr, "unknown command %s\n", cmd.c_str());
  return 2;
}

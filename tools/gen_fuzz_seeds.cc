// gen_fuzz_seeds <dir>: writes small valid inputs for each libFuzzer target so fuzzing starts from
// well-formed structure instead of rediscovering the file formats byte by byte.
#include <cstdio>
#include <string>

#include "db/dbformat.h"
#include "db/version_edit.h"
#include "db/write_batch_internal.h"
#include "lsm/env.h"
#include "table/block_builder.h"
#include "table/table_builder.h"
#include "wal/log_writer.h"

using namespace lsm;

namespace {
void Save(const std::string& path, const std::string& d) {
  std::unique_ptr<WritableFile> f;
  if (!Env::Default()->NewWritableFile(path, &f).ok() || !f->Append(d).ok() || !f->Close().ok()) {
    std::fprintf(stderr, "cannot write %s\n", path.c_str());
    std::exit(1);
  }
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  const std::string d = argv[1];
  for (const char* sub : {"block", "table", "log", "edit", "batch"}) Env::Default()->CreateDir(d + "/" + sub);

  BlockBuilder bb(4);
  for (int i = 0; i < 20; i++) bb.Add("key" + std::to_string(100 + i), "value" + std::to_string(i));
  Save(d + "/block/seed1", bb.Finish().ToString());

  const std::string tpath = d + "/table/seed1";
  {
    std::unique_ptr<WritableFile> f;
    Env::Default()->NewWritableFile(tpath, &f);
    TableOptions to;
    to.block_size = 128;
    to.restart_interval = 4;
    TableBuilder tb(to, f.get());
    for (int i = 0; i < 40; i++) {
      std::string k;
      char buf[16];
      std::snprintf(buf, sizeof buf, "key%04d", i);
      AppendInternalKey(&k, buf, static_cast<uint64_t>(100 - i), i % 7 == 0 ? kTypeDeletion : kTypeValue);
      tb.Add(k, i % 7 == 0 ? "" : "v" + std::to_string(i));
    }
    tb.Finish();
    f->Close();
  }

  WriteBatch b;
  b.Put("k1", "v1");
  b.Delete("k2");
  b.Put("k3", std::string(300, 'x'));
  WriteBatchInternal::SetSequence(&b, 7);
  Save(d + "/batch/seed1", WriteBatchInternal::Contents(b).ToString());

  VersionEdit e;
  e.SetLogNumber(5);
  e.SetNextFile(9);
  e.SetLastSequence(1234);
  FileInfo fi;
  fi.number = 4;
  fi.file_size = 4096;
  fi.num_entries = 40;
  AppendInternalKey(&fi.smallest, "a", 9, kTypeValue);
  AppendInternalKey(&fi.largest, "z", 3, kTypeDeletion);
  e.AddFile(0, fi);
  e.AddFile(2, fi);
  e.DeleteFile(1, 3);
  e.SetCompactPointer(1, fi.largest);
  std::string enc;
  e.EncodeTo(&enc);
  Save(d + "/edit/seed1", enc);

  {
    std::unique_ptr<WritableFile> f;
    Env::Default()->NewWritableFile(d + "/log/seed1", &f);
    LogWriter w(f.get());
    w.AddRecord(WriteBatchInternal::Contents(b));
    w.AddRecord(enc);
    w.AddRecord("tail");
    f->Close();
  }
  return 0;
}

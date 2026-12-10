// NoSyncEnv: the real file system with fdatasync/fsync turned into no-ops. For tests that check logic
// (model test, 1,000 seeds) and would otherwise spend their time waiting ~15 ms per fsync on this host.
// It makes NO durability claims; durability is tested by the kill -9 campaign and FaultEnv (step 2).
#pragma once
#include "lsm/env.h"

namespace lsm::testutil {

class NoSyncEnv : public Env {
 public:
  explicit NoSyncEnv(Env* base = Env::Default()) : base_(base) {}

  Status NewRandomAccessFile(const std::string& n, std::unique_ptr<RandomAccessFile>* o) override { return base_->NewRandomAccessFile(n, o); }
  Status NewWritableFile(const std::string& n, std::unique_ptr<WritableFile>* o) override {
    std::unique_ptr<WritableFile> f;
    Status s = base_->NewWritableFile(n, &f);
    if (s.ok()) *o = std::make_unique<File>(std::move(f));
    return s;
  }
  bool FileExists(const std::string& n) override { return base_->FileExists(n); }
  Status GetChildren(const std::string& d, std::vector<std::string>* v) override { return base_->GetChildren(d, v); }
  Status DeleteFile(const std::string& n) override { return base_->DeleteFile(n); }
  Status CreateDir(const std::string& d) override { return base_->CreateDir(d); }
  Status RenameFile(const std::string& a, const std::string& b) override { return base_->RenameFile(a, b); }
  Status SyncDir(const std::string&) override { return Status::OK(); }
  Status GetFileSize(const std::string& n, uint64_t* s) override { return base_->GetFileSize(n, s); }
  Status LockFile(const std::string& n, std::unique_ptr<FileLock>* l) override { return base_->LockFile(n, l); }
  uint64_t NowMicros() override { return base_->NowMicros(); }
  void SleepForMicros(uint64_t m) override { base_->SleepForMicros(m); }

 private:
  class File : public WritableFile {
   public:
    explicit File(std::unique_ptr<WritableFile> f) : f_(std::move(f)) {}
    Status Append(const Slice& d) override { return f_->Append(d); }
    Status Flush() override { return f_->Flush(); }
    Status Sync() override { return Status::OK(); }
    Status Close() override { return f_->Close(); }

   private:
    std::unique_ptr<WritableFile> f_;
  };
  Env* base_;
};

}  // namespace lsm::testutil

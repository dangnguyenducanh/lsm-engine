#include "testutil/fault_env.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

namespace lsm::testutil {

namespace {
bool EndsWith(const std::string& s, const char* suf) {
  const size_t n = std::char_traits<char>::length(suf);
  return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}
}  // namespace

class FaultEnv::Reader : public RandomAccessFile {
 public:
  Reader(FaultEnv* env, std::shared_ptr<Inode> in) : env_(env), in_(std::move(in)) {}
  Status Read(uint64_t offset, size_t n, char* scratch, Slice* result) const override {
    std::lock_guard<std::mutex> l(env_->mu_);
    const std::string& d = in_->data;
    size_t got = offset >= d.size() ? 0 : std::min<size_t>(n, d.size() - offset);
    if (got) std::memcpy(scratch, d.data() + offset, got);
    *result = Slice(scratch, got);
    return Status::OK();
  }

 private:
  FaultEnv* env_;
  std::shared_ptr<Inode> in_;
};

// Same buffering contract as PosixWritableFile: Append buffers (64 KiB), Flush is the write(2).
class FaultEnv::Writer : public WritableFile {
 public:
  Writer(FaultEnv* env, std::shared_ptr<Inode> in) : env_(env), in_(std::move(in)) {}
  ~Writer() override {
    if (!closed_) (void)Close();
  }
  Status Append(const Slice& d) override {
    if (buf_.size() + d.size() <= kBuf) {
      buf_.append(d.data(), d.size());
      return Status::OK();
    }
    Status s = Flush();
    if (!s.ok()) return s;
    if (d.size() < kBuf) {
      buf_.append(d.data(), d.size());
      return Status::OK();
    }
    return Write(d);
  }
  Status Flush() override {
    if (buf_.empty()) return Status::OK();
    Status s = Write(Slice(buf_));
    buf_.clear();
    return s;
  }
  Status Sync() override {
    std::lock_guard<std::mutex> l(env_->mu_);
    if (!env_->Admit()) return Dead();
    in_->synced = in_->data.size();
    return Status::OK();
  }
  Status Close() override {
    Status s = Flush();
    closed_ = true;
    return s;
  }

 private:
  static constexpr size_t kBuf = 64 * 1024;
  Status Write(const Slice& d) {
    std::lock_guard<std::mutex> l(env_->mu_);
    if (!env_->Admit()) return Dead();
    in_->data.append(d.data(), d.size());
    return Status::OK();
  }
  FaultEnv* env_;
  std::shared_ptr<Inode> in_;
  std::string buf_;
  bool closed_ = false;
};

class FaultEnv::Lock : public FileLock {
 public:
  Lock(FaultEnv* env, std::string name) : env_(env), name_(std::move(name)) {}
  ~Lock() override {
    std::lock_guard<std::mutex> l(env_->mu_);
    env_->locks_.erase(name_);
  }

 private:
  FaultEnv* env_;
  std::string name_;
};

bool FaultEnv::Admit() {
  if (frozen_) return false;
  ops_++;
  if (freeze_at_ != 0 && ops_ >= freeze_at_) {
    frozen_ = true;
    return false;
  }
  return true;
}

Status FaultEnv::NewRandomAccessFile(const std::string& name, std::unique_ptr<RandomAccessFile>* out) {
  std::lock_guard<std::mutex> l(mu_);
  auto it = live_.find(name);
  if (it == live_.end()) return Status::IOError(name + ": no such file");
  *out = std::make_unique<Reader>(this, it->second);
  return Status::OK();
}

Status FaultEnv::NewWritableFile(const std::string& name, std::unique_ptr<WritableFile>* out) {
  std::lock_guard<std::mutex> l(mu_);
  if (!Admit()) return Dead();
  auto in = std::make_shared<Inode>();
  live_[name] = in;  // O_TRUNC semantics: the name now refers to an empty file
  pending_.push_back({PendingOp::kCreate, name, "", in});
  if (EndsWith(name, ".log")) newest_log_marker_ = marker_;
  *out = std::make_unique<Writer>(this, in);
  return Status::OK();
}

bool FaultEnv::FileExists(const std::string& name) {
  std::lock_guard<std::mutex> l(mu_);
  return live_.count(name) || dirs_.count(name);
}

Status FaultEnv::GetChildren(const std::string& dir, std::vector<std::string>* names) {
  std::lock_guard<std::mutex> l(mu_);
  if (!dirs_.count(dir)) return Status::IOError(dir + ": no such directory");
  names->clear();
  const std::string prefix = dir + "/";
  for (auto& [n, in] : live_)
    if (n.compare(0, prefix.size(), prefix) == 0 && n.find('/', prefix.size()) == std::string::npos)
      names->push_back(n.substr(prefix.size()));
  return Status::OK();
}

Status FaultEnv::DeleteFile(const std::string& name) {
  std::lock_guard<std::mutex> l(mu_);
  if (!Admit()) return Dead();
  if (!live_.erase(name)) return Status::IOError(name + ": no such file");
  pending_.push_back({PendingOp::kDelete, name, "", nullptr});
  return Status::OK();
}

Status FaultEnv::CreateDir(const std::string& dir) {
  std::lock_guard<std::mutex> l(mu_);
  dirs_.insert(dir);  // directories are assumed durable
  return Status::OK();
}

Status FaultEnv::RenameFile(const std::string& from, const std::string& to) {
  std::lock_guard<std::mutex> l(mu_);
  if (!Admit()) return Dead();
  auto it = live_.find(from);
  if (it == live_.end()) return Status::IOError(from + ": no such file");
  live_[to] = it->second;
  live_.erase(from);
  pending_.push_back({PendingOp::kRename, from, to, nullptr});
  return Status::OK();
}

void FaultEnv::ApplyDurable(const PendingOp& op) {
  switch (op.kind) {
    case PendingOp::kCreate: durable_[op.a] = op.inode; break;
    case PendingOp::kDelete: durable_.erase(op.a); break;
    case PendingOp::kRename: {
      auto it = durable_.find(op.a);
      if (it != durable_.end()) {
        durable_[op.b] = it->second;
        durable_.erase(op.a);
      }
      break;
    }
  }
}

Status FaultEnv::SyncDir(const std::string&) {
  std::lock_guard<std::mutex> l(mu_);
  if (!Admit()) return Dead();
  for (auto& op : pending_) ApplyDurable(op);  // one directory in this engine: every pending op is covered
  pending_.clear();
  return Status::OK();
}

Status FaultEnv::GetFileSize(const std::string& name, uint64_t* size) {
  std::lock_guard<std::mutex> l(mu_);
  auto it = live_.find(name);
  if (it == live_.end()) return Status::IOError(name + ": no such file");
  *size = it->second->data.size();
  return Status::OK();
}

Status FaultEnv::LockFile(const std::string& name, std::unique_ptr<FileLock>* lock) {
  std::lock_guard<std::mutex> l(mu_);
  if (!locks_.insert(name).second) return Status::IOError("lock " + name + ": already held");
  if (!live_.count(name)) {  // LOCK is created on first use, like open(O_CREAT)
    auto in = std::make_shared<Inode>();
    live_[name] = in;
    durable_[name] = in;
  }
  *lock = std::make_unique<Lock>(this, name);
  return Status::OK();
}

uint64_t FaultEnv::NowMicros() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
void FaultEnv::SleepForMicros(uint64_t micros) { std::this_thread::sleep_for(std::chrono::microseconds(micros)); }

void FaultEnv::FreezeNow() {
  std::lock_guard<std::mutex> l(mu_);
  frozen_ = true;
}
void FaultEnv::CrashAfterOps(uint64_t n) {
  std::lock_guard<std::mutex> l(mu_);
  freeze_at_ = ops_ + n;
}
bool FaultEnv::frozen() const {
  std::lock_guard<std::mutex> l(mu_);
  return frozen_;
}
uint64_t FaultEnv::mutating_ops() const {
  std::lock_guard<std::mutex> l(mu_);
  return ops_;
}
void FaultEnv::SetMarker(uint64_t m) {
  std::lock_guard<std::mutex> l(mu_);
  marker_ = m;
}
uint64_t FaultEnv::NewestLogMarker() const {
  std::lock_guard<std::mutex> l(mu_);
  return newest_log_marker_;
}

void FaultEnv::Crash(Random* rng) {
  std::lock_guard<std::mutex> l(mu_);
  // 1. Directory operations: none, all, or a random prefix of them reached the disk.
  size_t keep_ops = 0;
  switch (rng->Uniform(4)) {
    case 0: keep_ops = 0; break;
    case 1: keep_ops = pending_.size(); break;
    default: keep_ops = static_cast<size_t>(rng->Uniform(pending_.size() + 1)); break;
  }
  for (size_t i = 0; i < keep_ops; i++) ApplyDurable(pending_[i]);
  pending_.clear();
  // 2. File contents: synced bytes survive; of the rest a prefix does, maybe corrupted.
  std::set<Inode*> seen;
  for (auto& [name, in] : durable_) {
    if (!seen.insert(in.get()).second) continue;
    const size_t unsynced = in->data.size() - in->synced;
    size_t keep = in->synced;
    switch (rng->Uniform(3)) {
      case 0: break;                                  // lose all unsynced bytes
      case 1: keep = in->data.size(); break;          // lose none
      default: keep += static_cast<size_t>(rng->Uniform(unsynced + 1)); break;
    }
    in->data.resize(keep);
    if (keep > in->synced) {
      switch (rng->Uniform(4)) {
        case 0: std::fill(in->data.begin() + static_cast<std::ptrdiff_t>(in->synced), in->data.end(), '\0'); break;
        case 1:
          for (size_t i = in->synced; i < keep; i++) in->data[i] = static_cast<char>(rng->Next());
          break;
        default: break;  // the bytes arrived intact
      }
    }
    in->synced = keep;  // whatever is on disk now is durable
  }
  live_ = durable_;
  locks_.clear();
  frozen_ = false;
  freeze_at_ = 0;
}

}  // namespace lsm::testutil

// Adapter for LevelDB 1.23 (comparison target; compiled only into the benchmark binaries). Every option that
// SPEC 7.1 fixes is set explicitly so nothing depends on a library default: compression off, 10-bit Bloom filter,
// 8 MiB LRU block cache, 4 MiB write buffer, 4 KiB blocks, restart interval 16, 2 MiB files, 1000 open files.
#include <chrono>
#include <thread>

#include "engine.h"
#include "leveldb/cache.h"
#include "leveldb/db.h"
#include "leveldb/filter_policy.h"
#include "leveldb/options.h"
#ifdef LSM_LEVELDB_CONTROL
#include LSM_LEVELDB_HELPER_HEADER  // util/env_posix_test_helper.h of the LevelDB source tree, control build only
namespace leveldb {
// The helper's setters are private and friend only EnvPosixTest; this class takes that name to reach them.
class EnvPosixTest {
 public:
  static void NoMmap() { EnvPosixTestHelper::SetReadOnlyMMapLimit(0); }
};
}  // namespace leveldb
#endif

namespace bench {
namespace {

class LevelDbEngine : public Engine {
 public:
  ~LevelDbEngine() override { Close(); }
  const char* Name() const override { return "leveldb"; }

  std::string Open(const EngineParams& p) override {
    if (!p.mmap) {
#ifdef LSM_LEVELDB_CONTROL
      leveldb::EnvPosixTest::NoMmap();  // must run before the default Env is first used
#else
      return "mmap=0 needs the source-built control (lsm_bench_ctl)";
#endif
    }
    leveldb::Options o;
    o.create_if_missing = true;
    o.write_buffer_size = p.write_buffer;
    o.block_size = p.block_size;
    o.block_restart_interval = 16;
    o.max_open_files = 1000;
    o.max_file_size = p.target_file;
    o.compression = leveldb::kNoCompression;
    if (p.bloom_bits > 0) {
      filter_ = leveldb::NewBloomFilterPolicy(p.bloom_bits);
      o.filter_policy = filter_;
    }
    cache_ = leveldb::NewLRUCache(p.cache_bytes);
    o.block_cache = cache_;
    leveldb::Status s = leveldb::DB::Open(o, p.dir, &db_);
    return s.ok() ? "" : s.ToString();
  }
  void Close() override {
    delete db_;
    db_ = nullptr;
    delete cache_;
    cache_ = nullptr;
    delete filter_;
    filter_ = nullptr;
  }

  bool Put(std::string_view k, std::string_view v, bool sync) override {
    leveldb::WriteOptions w;
    w.sync = sync;
    return db_->Put(w, leveldb::Slice(k.data(), k.size()), leveldb::Slice(v.data(), v.size())).ok();
  }
  bool Delete(std::string_view k, bool sync) override {
    leveldb::WriteOptions w;
    w.sync = sync;
    return db_->Delete(w, leveldb::Slice(k.data(), k.size())).ok();
  }
  int Get(std::string_view k, std::string* v) override {
    leveldb::ReadOptions r;
    r.verify_checksums = false;
    leveldb::Status s = db_->Get(r, leveldb::Slice(k.data(), k.size()), v);
    return s.ok() ? 1 : (s.IsNotFound() ? 0 : -1);
  }
  uint64_t ScanAll(uint64_t* bytes) override {
    leveldb::ReadOptions r;
    r.verify_checksums = false;
    leveldb::Iterator* it = db_->NewIterator(r);
    uint64_t n = 0;
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      *bytes += it->key().size() + it->value().size();
      n++;
    }
    delete it;
    return n;
  }

  // SPEC 7.1: poll "leveldb.stats" until it is unchanged for 3 seconds in a row and L0 holds fewer than 4 files.
  void Settle() override {
    using clock = std::chrono::steady_clock;
    std::string last;
    auto stable_since = clock::now();
    const auto deadline = clock::now() + std::chrono::minutes(30);
    while (clock::now() < deadline) {
      std::string st, l0;
      db_->GetProperty("leveldb.stats", &st);
      db_->GetProperty("leveldb.num-files-at-level0", &l0);
      if (st != last) {
        last = st;
        stable_since = clock::now();
      }
      if (clock::now() - stable_since >= std::chrono::seconds(3) && std::atoi(l0.c_str()) < 4) return;
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
  }
  std::map<std::string, uint64_t> Counters() override { return {}; }
  std::vector<int> FilesPerLevel() override {
    std::vector<int> v;
    for (int l = 0; l < 7; l++) {
      std::string s;
      db_->GetProperty("leveldb.num-files-at-level" + std::to_string(l), &s);
      v.push_back(std::atoi(s.c_str()));
    }
    return v;
  }

 private:
  leveldb::DB* db_ = nullptr;
  leveldb::Cache* cache_ = nullptr;
  const leveldb::FilterPolicy* filter_ = nullptr;
};

}  // namespace

std::unique_ptr<Engine> NewLevelDbEngine() { return std::make_unique<LevelDbEngine>(); }

}  // namespace bench

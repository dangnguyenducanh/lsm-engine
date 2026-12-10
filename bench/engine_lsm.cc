// Adapter for this engine. Maps EngineParams onto lsm::Options and the benchmark calls onto the public API.
#include "engine.h"
#include "lsm/db.h"

namespace bench {
namespace {

class LsmEngine : public Engine {
 public:
  const char* Name() const override { return "lsm"; }

  std::string Open(const EngineParams& p) override {
    lsm::Options o;
    o.write_buffer_size = p.write_buffer;
    o.block_size = p.block_size;
    o.bloom_bits_per_key = p.bloom_bits;
    o.block_cache_capacity = p.cache_bytes;
    o.target_file_size = p.target_file;
    o.sync_interval_ms = p.sync_interval_ms;
    o.allow_trivial_move = p.trivial_move;
    o.mmap_reads = p.mmap;
    o.compaction_pick = p.pick == "minoverlap" ? lsm::CompactionPick::kMinOverlap : lsm::CompactionPick::kRoundRobin;
    if (p.sync_policy == "every") o.sync_policy = lsm::SyncPolicy::kEveryWrite;
    else if (p.sync_policy == "interval") o.sync_policy = lsm::SyncPolicy::kInterval;
    else o.sync_policy = lsm::SyncPolicy::kNever;
    lsm::Status s = lsm::DB::Open(o, p.dir, &db_);
    return s.ok() ? "" : s.ToString();
  }
  void Close() override { db_.reset(); }

  bool Put(std::string_view k, std::string_view v, bool sync) override {
    lsm::WriteOptions w;
    w.sync = sync;
    return db_->Put(w, lsm::Slice(k.data(), k.size()), lsm::Slice(v.data(), v.size())).ok();
  }
  bool Delete(std::string_view k, bool sync) override {
    lsm::WriteOptions w;
    w.sync = sync;
    return db_->Delete(w, lsm::Slice(k.data(), k.size())).ok();
  }
  int Get(std::string_view k, std::string* v) override {
    lsm::Status s = db_->Get(lsm::ReadOptions(), lsm::Slice(k.data(), k.size()), v);
    return s.ok() ? 1 : (s.IsNotFound() ? 0 : -1);
  }
  uint64_t ScanAll(uint64_t* bytes) override {
    auto it = db_->NewIterator(lsm::ReadOptions());
    uint64_t n = 0;
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      *bytes += it->key().size() + it->value().size();
      n++;
    }
    return n;
  }
  void Settle() override { db_->WaitForBackgroundIdle(); }
  std::map<std::string, uint64_t> Counters() override {
    const lsm::DbStats s = db_->GetStats();
    std::map<std::string, uint64_t> m;
#define F(f) m[#f] = s.f
    F(wal_bytes); F(sst_bytes_flush); F(sst_bytes_compaction); F(manifest_bytes); F(user_bytes_written);
    F(puts); F(deletes); F(gets); F(bloom_checks); F(bloom_negatives); F(bloom_false_positives);
    F(data_block_reads); F(block_cache_hits); F(block_cache_misses); F(table_cache_hits); F(table_cache_misses);
    F(stall_micros); F(num_flushes); F(num_compactions); F(trivial_moves); F(wal_syncs); F(group_commits);
    F(group_commit_batches); F(gets_files_touched);
#undef F
    return m;
  }
  std::vector<int> FilesPerLevel() override {
    std::vector<int> v;
    for (int l = 0; l < 7; l++) v.push_back(std::atoi(db_->GetProperty("lsm.num-files-at-level" + std::to_string(l)).c_str()));
    return v;
  }

 private:
  std::unique_ptr<lsm::DB> db_;
};

}  // namespace

std::unique_ptr<Engine> NewLsmEngine() { return std::make_unique<LsmEngine>(); }

}  // namespace bench

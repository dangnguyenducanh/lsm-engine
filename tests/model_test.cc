// Model-based test (SPEC M1): random operations against the engine and a std::map oracle, compared
// after every operation. Seeds are deterministic; a failure prints the seed and the first diverging op.
//   LSM_MODEL_SEEDS=N   seeds to run (default 25)      LSM_MODEL_FIRST=S  first seed (default 1)
//   LSM_MODEL_OPS=N     ops per seed (default 5000)
// The engine runs on FaultEnv (in memory: no fsync cost, and it can simulate a crash). Ops include flushes,
// full and partial CompactRange, clean reopen and, under sync_policy kEveryWrite, crash-style reopen: the DB
// object is dropped while its background thread may be mid-compaction and unsynced directory operations are
// lost, and every acknowledged write must still be there.
#include <gtest/gtest.h>

#include <cstdlib>

#include "lsm/db.h"
#include "testutil/model.h"
#include "testutil/fault_env.h"
#include "testutil/test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

using testutil::Model;

uint64_t EnvU64(const char* name, uint64_t dflt) {
  const char* v = std::getenv(name);
  return v ? std::strtoull(v, nullptr, 10) : dflt;
}

// Key space of 200 slots: ordinary keys, the empty key, a 4096-byte key and keys with long shared prefixes.
std::string KeyFor(Random& r) {
  const uint64_t slot = r.Uniform(200);
  if (slot == 0) return "";
  if (slot == 1) return std::string(4096, 'z');
  if (slot < 40) return std::string(300, 'p') + std::to_string(slot);  // long common prefix
  return "key" + std::to_string(slot);
}

std::string ValueFor(Random& r) {
  switch (r.Uniform(20)) {
    case 0: return "";
    case 1: return std::string(r.Range(1000, 100000), static_cast<char>('a' + r.Uniform(26)));  // up to 100 KB
    default: return std::string(r.Uniform(200), static_cast<char>('a' + r.Uniform(26))) + std::to_string(r.Uniform(1000));
  }
}

std::string Show(const std::string& s) { return s.size() <= 24 ? "\"" + s + "\"" : "<" + std::to_string(s.size()) + " bytes>"; }

struct Failure {
  uint64_t seed;
  uint64_t op;
  std::string what;
};

Options ModelOptions(Random& r) {
  Options o;
  const size_t buffers[] = {4 << 10, 8 << 10, 16 << 10, 64 << 10};
  const size_t blocks[] = {128, 256, 512, 1024};
  const int blooms[] = {0, 4, 10};
  o.write_buffer_size = buffers[r.Uniform(4)];
  o.block_size = blocks[r.Uniform(4)];
  o.bloom_bits_per_key = blooms[r.Uniform(3)];
  o.block_restart_interval = r.OneIn(3) ? 1 : 16;
  o.target_file_size = 8 << 10;
  o.level1_max_bytes = 32 << 10;
  o.block_cache_capacity = r.OneIn(2) ? (16 << 10) : (1 << 20);
  const SyncPolicy policies[] = {SyncPolicy::kEveryWrite, SyncPolicy::kNever, SyncPolicy::kInterval};
  o.sync_policy = policies[r.Uniform(3)];
  o.sync_interval_ms = 5;
  o.allow_trivial_move = !r.OneIn(4);
  o.compaction_pick = r.OneIn(3) ? CompactionPick::kMinOverlap : CompactionPick::kRoundRobin;
  return o;
}

// Returns true on success; on divergence fills *f.
bool RunSeed(uint64_t seed, uint64_t nops, Failure* f) {
  Random r(seed * 7919 + 13);
  Options opt = ModelOptions(r);
  testutil::FaultEnv env;  // in memory: no fsync cost, and crash-style reopen is possible
  opt.env = &env;
  Random crash_rng(seed ^ 0xC0FFEE);
  const std::string dbdir = "/fault/model";
  env.CreateDir(dbdir);
  std::unique_ptr<DB> db;
  Model m;
  auto fail = [&](uint64_t op, const std::string& what) {
    *f = {seed, op, what};
    return false;
  };
  Status s = DB::Open(opt, dbdir, &db);
  if (!s.ok()) return fail(0, "open: " + s.ToString());

  auto check_full = [&](uint64_t op, const char* why) -> bool {
    auto it = db->NewIterator(ReadOptions());
    auto mi = m.all().begin();
    for (it->SeekToFirst(); it->Valid(); it->Next(), ++mi) {
      if (mi == m.all().end()) return fail(op, std::string(why) + ": engine has extra key " + Show(it->key().ToString()));
      if (it->key().ToString() != mi->first) return fail(op, std::string(why) + ": key mismatch engine " + Show(it->key().ToString()) + " model " + Show(mi->first));
      if (it->value().ToString() != mi->second) return fail(op, std::string(why) + ": value mismatch at " + Show(mi->first));
    }
    if (!it->status().ok()) return fail(op, std::string(why) + ": iterator error " + it->status().ToString());
    if (mi != m.all().end()) return fail(op, std::string(why) + ": engine misses key " + Show(mi->first));
    Status v = db->VerifyIntegrity();
    if (!v.ok()) return fail(op, std::string(why) + ": VerifyIntegrity " + v.ToString());
    return true;
  };

  for (uint64_t op = 1; op <= nops; op++) {
    const uint64_t dice = r.Uniform(100);
    if (dice < 35) {
      std::string k = KeyFor(r), v = ValueFor(r);
      s = db->Put(WriteOptions(), k, v);
      if (!s.ok()) return fail(op, "Put " + Show(k) + ": " + s.ToString());
      m.Put(k, v);
    } else if (dice < 47) {
      std::string k = KeyFor(r);
      s = db->Delete(WriteOptions(), k);
      if (!s.ok()) return fail(op, "Delete: " + s.ToString());
      m.Delete(k);
    } else if (dice < 53) {
      WriteBatch b;
      Model tmp = m;
      for (uint64_t j = r.Range(1, 6); j > 0; j--) {
        std::string k = KeyFor(r);
        if (r.OneIn(3)) {
          b.Delete(k);
          tmp.Delete(k);
        } else {
          std::string v = ValueFor(r);
          b.Put(k, v);
          tmp.Put(k, v);
        }
      }
      s = db->Write(WriteOptions(), &b);
      if (!s.ok()) return fail(op, "Write: " + s.ToString());
      m = std::move(tmp);
    } else if (dice < 75) {
      std::string k = KeyFor(r), got;
      std::string want;
      bool in = m.Get(k, &want);
      s = db->Get(ReadOptions(), k, &got);
      if (in && !s.ok()) return fail(op, "Get " + Show(k) + " should exist, got " + s.ToString());
      if (!in && !s.IsNotFound()) return fail(op, "Get " + Show(k) + " should be absent, got " + s.ToString());
      if (in && got != want) return fail(op, "Get " + Show(k) + " wrong value: engine " + Show(got) + " model " + Show(want));
    } else if (dice < 85) {
      std::string a = KeyFor(r), b = r.OneIn(4) ? "" : KeyFor(r);
      size_t limit = r.OneIn(3) ? 0 : r.Range(1, 20);
      std::vector<std::pair<std::string, std::string>> got;
      s = db->Scan(ReadOptions(), a, b, limit, [&](Slice k, Slice v) {
        got.emplace_back(k.ToString(), v.ToString());
        return true;
      });
      if (!s.ok()) return fail(op, "Scan: " + s.ToString());
      auto want = m.Scan(a, b, limit);
      if (got != want) return fail(op, "Scan [" + Show(a) + "," + Show(b) + ") limit " + std::to_string(limit) + ": engine " + std::to_string(got.size()) + " entries, model " + std::to_string(want.size()));
    } else if (dice < 91) {
      // iterator: Seek then a run of Next
      auto it = db->NewIterator(ReadOptions());
      std::string t = KeyFor(r);
      it->Seek(t);
      auto mi = m.all().lower_bound(t);
      for (uint64_t j = r.Uniform(15); j > 0; j--) {
        if (mi == m.all().end()) {
          if (it->Valid()) return fail(op, "iterator valid past the end at " + Show(it->key().ToString()));
          break;
        }
        if (!it->Valid()) return fail(op, "iterator ended early; model has " + Show(mi->first));
        if (it->key().ToString() != mi->first || it->value().ToString() != mi->second) return fail(op, "iterator mismatch at " + Show(mi->first));
        it->Next();
        ++mi;
      }
    } else if (dice < 94) {
      s = db->FlushMemTable();
      if (!s.ok()) return fail(op, "Flush: " + s.ToString());
    } else if (dice < 96) {
      std::string a = KeyFor(r), b = KeyFor(r);
      if (b < a) std::swap(a, b);
      if (r.OneIn(3)) a = "";
      if (r.OneIn(3)) b = "";
      s = db->CompactRange(a, b);
      if (!s.ok()) return fail(op, "CompactRange: " + s.ToString());
    } else if (dice < 98) {
      if (opt.sync_policy == SyncPolicy::kEveryWrite && r.OneIn(2)) {
        // Crash: optionally let background work finish first; otherwise it may be in the middle of a flush or
        // compaction when the "power" goes. All writes were fdatasynced, so the model must survive exactly.
        if (r.OneIn(2)) db->WaitForBackgroundIdle();
        env.FreezeNow();
        db.reset();
        env.Crash(&crash_rng);
      } else {
        db.reset();  // clean close
      }
      s = DB::Open(opt, dbdir, &db);
      if (!s.ok()) return fail(op, "reopen: " + s.ToString());
      if (!check_full(op, "after reopen")) return false;
    } else {
      db->WaitForBackgroundIdle();
    }
  }
  return check_full(nops, "at end");
}

TEST(ModelTest, RandomOpsAgainstStdMap) {
  const uint64_t first = EnvU64("LSM_MODEL_FIRST", 1), n = EnvU64("LSM_MODEL_SEEDS", 25), nops = EnvU64("LSM_MODEL_OPS", 5000);
  for (uint64_t seed = first; seed < first + n; seed++) {
    Failure f;
    ASSERT_TRUE(RunSeed(seed, nops, &f)) << "FAILED seed " << f.seed << " at op " << f.op << ": " << f.what
                                         << "\n  reproduce: LSM_MODEL_FIRST=" << f.seed << " LSM_MODEL_SEEDS=1 build/<preset>/model_test";
  }
}

}  // namespace
}  // namespace lsm

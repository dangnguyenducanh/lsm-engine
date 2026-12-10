// Simulated power loss (SPEC M5b): in-process crash/recover cycles on FaultEnv, which keeps only the bytes
// that were fdatasynced plus a random part of the rest, and only a random prefix of the unsynced directory
// operations. Each cycle: run a random number of atomic operations from the crash workload, kill the machine
// at a random mutating call (or at a quiet moment), destroy the DB, resolve the disk with FaultEnv::Crash,
// reopen, and check:
//   * Open succeeds;
//   * the recovered state equals the model of operations 1..M for the counter value M it holds: no hole, no
//     torn batch, no phantom or resurrected key (CompareWithModel);
//   * kEveryWrite: M >= every acknowledged operation;
//   * kNever / kInterval: M >= the operations that sit in WALs older than the newest one (they were
//     fdatasynced when that WAL was created, rule 4.9.3), so the loss is confined to the last WAL;
//   * M <= acknowledged + 1 (only the one in-flight operation may have landed without being acknowledged);
//   * VerifyIntegrity is OK.
//   LSM_CRASH_SEEDS=N (default 20)  LSM_CRASH_FIRST=S (default 1)  LSM_CRASH_CYCLES=N per seed (default 10)
// Interleaving of the foreground and background threads is not controlled, so a failing cycle is reported
// with its seed, cycle and operation counts but is not guaranteed to reproduce bit for bit.
#include <gtest/gtest.h>

#include <cstdlib>

#include "lsm/db.h"
#include "testutil/fault_env.h"
#include "testutil/workload.h"
#include "util/random.h"

namespace lsm {
namespace {

using testutil::CompareWithModel;
using testutil::CrashProfile;
using testutil::FaultEnv;

uint64_t EnvU64(const char* name, uint64_t dflt) {
  const char* v = std::getenv(name);
  return v ? std::strtoull(v, nullptr, 10) : dflt;
}

// What the cycles actually exercised, printed at the end so a test that "passes" by never crashing anything shows.
struct Tally {
  uint64_t cycles = 0, crashed_mid_op = 0, lost_unsynced_ops = 0, inflight_landed = 0, compactions = 0, flushes = 0;
};
Tally g_tally;

struct Failure {
  uint64_t seed = 0, cycle = 0;
  std::string what;
};

bool RunSeed(uint64_t seed, uint64_t cycles, Failure* f) {
  Random r(seed * 104729 + 7), crash_rng(seed * 31 + 5);
  FaultEnv env;
  Options o;
  o.env = &env;
  const size_t buffers[] = {4 << 10, 8 << 10, 32 << 10};
  const size_t blocks[] = {256, 512, 1024};
  o.write_buffer_size = buffers[r.Uniform(3)];
  o.block_size = blocks[r.Uniform(3)];
  o.bloom_bits_per_key = r.OneIn(2) ? 10 : 0;
  o.target_file_size = 8 << 10;
  o.level1_max_bytes = 32 << 10;
  o.block_cache_capacity = 64 << 10;
  const SyncPolicy policies[] = {SyncPolicy::kEveryWrite, SyncPolicy::kNever, SyncPolicy::kInterval};
  o.sync_policy = policies[seed % 3];
  o.sync_interval_ms = 3;
  o.allow_trivial_move = !r.OneIn(4);
  CrashProfile prof;
  prof.key_space = 1500;  // few keys: constant overwrites and deletes, so compaction has real work
  prof.max_value = 20 * 1024;
  const std::string dir = "/fault/sim";
  env.CreateDir(dir);

  auto fail = [&](uint64_t cycle, const std::string& what) {
    f->seed = seed;
    f->cycle = cycle;
    f->what = what;
    return false;
  };

  uint64_t base = 0;  // operations 1..base are in the recovered, fully durable state
  std::unique_ptr<DB> db;
  env.SetMarker(0);
  Status s = DB::Open(o, dir, &db);
  if (!s.ok()) return fail(0, "first open: " + s.ToString());

  for (uint64_t cycle = 1; cycle <= cycles; cycle++) {
    const uint64_t nops = r.Range(5, 150);
    // Die at a random mutating call within the cycle, or (if the cycle is too short to reach it) after it.
    env.CrashAfterOps(r.Range(1, nops * 3));
    uint64_t acked = base, i = base;
    bool inflight = false;
    WriteBatch b;
    for (uint64_t k = 0; k < nops; k++) {
      i++;
      env.SetMarker(acked);
      testutil::FillCrashBatch(&b, seed, 0, 1, i, prof);
      s = db->Write(WriteOptions(), &b);
      if (!s.ok()) {
        inflight = true;  // the machine died during this operation: it may or may not have landed
        break;
      }
      acked = i;
    }
    if (!inflight && r.OneIn(2)) db->WaitForBackgroundIdle();
    const uint64_t newest_log_marker = env.NewestLogMarker();
    {
      DbStats st = db->GetStats();  // what ran in this cycle before the "power" went
      g_tally.compactions += st.num_compactions + st.trivial_moves;
      g_tally.flushes += st.num_flushes;
    }
    env.FreezeNow();
    db.reset();
    env.Crash(&crash_rng);

    env.SetMarker(0);  // the WAL that recovery creates holds nothing yet; `base` covers what recovery restores
    s = DB::Open(o, dir, &db);
    if (!s.ok()) return fail(cycle, "Open after crash failed: " + s.ToString());
    std::vector<uint64_t> ms;
    s = testutil::ReadCounters(db.get(), 1, &ms);
    if (!s.ok()) return fail(cycle, "reading the counter: " + s.ToString());
    const uint64_t m = ms[0];
    const uint64_t lo = o.sync_policy == SyncPolicy::kEveryWrite ? acked : std::max(base, newest_log_marker);
    const uint64_t hi = acked + (inflight ? 1 : 0);
    const std::string ctx = " (policy " + std::to_string(static_cast<int>(o.sync_policy)) + ", base " + std::to_string(base) +
                            ", acked " + std::to_string(acked) + ", recovered " + std::to_string(m) + ")";
    if (m < lo) return fail(cycle, "LOST acknowledged operations: recovered " + std::to_string(m) + " < required " + std::to_string(lo) + ctx);
    if (m > hi) return fail(cycle, "recovered an operation nobody issued" + ctx);
    std::string diff = CompareWithModel(db.get(), seed, 1, ms, prof);
    if (!diff.empty()) return fail(cycle, "state differs from model(" + std::to_string(m) + "): " + diff + ctx);
    s = db->VerifyIntegrity();
    if (!s.ok()) return fail(cycle, "VerifyIntegrity: " + s.ToString() + ctx);
    g_tally.cycles++;
    g_tally.crashed_mid_op += inflight;
    g_tally.lost_unsynced_ops += m < acked;
    g_tally.inflight_landed += inflight && m == acked + 1;
    base = m;
  }
  return true;
}

TEST(CrashSimTest, PowerLossCyclesKeepEveryAcknowledgedWrite) {
  const uint64_t first = EnvU64("LSM_CRASH_FIRST", 1), n = EnvU64("LSM_CRASH_SEEDS", 20), cycles = EnvU64("LSM_CRASH_CYCLES", 10);
  for (uint64_t seed = first; seed < first + n; seed++) {
    Failure f;
    ASSERT_TRUE(RunSeed(seed, cycles, &f)) << "FAILED seed " << f.seed << " cycle " << f.cycle << ": " << f.what
                                           << "\n  reproduce: LSM_CRASH_FIRST=" << f.seed << " LSM_CRASH_SEEDS=1 build/<preset>/crash_sim_test";
  }
  std::printf("crash_sim: %llu seeds x %llu cycles = %llu crash/recover cycles; %llu died mid-operation, %llu lost acknowledged-but-unsynced ops (kNever/kInterval only), %llu in-flight ops landed anyway; background work before the crashes: %llu compactions+trivial moves, %llu flushes\n",
              static_cast<unsigned long long>(n), static_cast<unsigned long long>(cycles), static_cast<unsigned long long>(g_tally.cycles),
              static_cast<unsigned long long>(g_tally.crashed_mid_op), static_cast<unsigned long long>(g_tally.lost_unsynced_ops),
              static_cast<unsigned long long>(g_tally.inflight_landed), static_cast<unsigned long long>(g_tally.compactions),
              static_cast<unsigned long long>(g_tally.flushes));
}

}  // namespace
}  // namespace lsm

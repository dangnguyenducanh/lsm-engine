// The crash workload (SPEC section 3): a deterministic stream of operations per writer thread, shared by
// the kill -9 tool (tools/crashtool.cc) and the simulated power-loss test (tests/crash_sim_test.cc).
//
// Operation i (1, 2, ...) of thread t is ONE atomic WriteBatch: a put, a delete, a small multi-entry batch,
// a medium value or a large value (up to 200 KB), all on thread t's own keys "t<t>k<8 digits>", plus a put of
// the thread's counter key "!c<t>" = i as the LAST entry. Because the batch is atomic, after any crash the
// counter M says exactly which operations are present: the thread's keys must equal the model of operations
// 1..M, no hole, no torn batch, no phantom or resurrected key. The model is recomputed from (seed, t, M).
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "lsm/db.h"

namespace lsm::testutil {

struct CrashProfile {
  uint32_t key_space = 100000;       // keys over all threads (SPEC: 100k)
  uint32_t max_value = 200 * 1024;   // largest "large" value
};

struct CrashEntry {
  bool del;
  uint32_t key_idx;
  uint32_t value_size;
};

std::string CrashKey(int thread, uint32_t idx);
std::string CounterKey(int thread);
// Deterministic in (seed, thread, nthreads, i, profile).
std::vector<CrashEntry> CrashOpEntries(uint64_t seed, int thread, int nthreads, uint64_t i, const CrashProfile& p);
std::string CrashValue(uint64_t seed, int thread, uint64_t i, size_t pos, uint32_t size);
// Operation i of thread t as a batch, counter entry included.
void FillCrashBatch(WriteBatch* b, uint64_t seed, int thread, int nthreads, uint64_t i, const CrashProfile& p);

// Reads every thread's counter (0 when absent) into *ms.
Status ReadCounters(DB* db, int nthreads, std::vector<uint64_t>* ms);

// Compares the whole database with the model of operations 1..ms[t] of every thread. Returns "" when equal,
// otherwise a description of the first difference. Keys for which `ignore` returns true are skipped.
std::string CompareWithModel(DB* db, uint64_t seed, int nthreads, const std::vector<uint64_t>& ms,
                             const CrashProfile& p, const std::function<bool(const std::string&)>& ignore = nullptr);

}  // namespace lsm::testutil

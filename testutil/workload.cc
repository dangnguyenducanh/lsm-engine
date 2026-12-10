#include "testutil/workload.h"

#include <cstdio>

#include "testutil/test_util.h"
#include "util/random.h"

namespace lsm::testutil {

std::string CrashKey(int thread, uint32_t idx) {
  char buf[40];
  std::snprintf(buf, sizeof buf, "t%dk%08u", thread, idx);
  return buf;
}
std::string CounterKey(int thread) { return "!c" + std::to_string(thread); }

std::vector<CrashEntry> CrashOpEntries(uint64_t seed, int thread, int nthreads, uint64_t i, const CrashProfile& p) {
  uint64_t sm = seed * 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(thread) << 48) ^ (i * 0xD1B54A32D192ED03ull);
  Random r(SplitMix64(&sm));
  const uint32_t keys = std::max<uint32_t>(1, p.key_space / static_cast<uint32_t>(nthreads));
  auto key = [&] { return static_cast<uint32_t>(r.Uniform(keys)); };
  std::vector<CrashEntry> e;
  const uint64_t d = r.Uniform(100);
  if (d < 45) {
    e.push_back({false, key(), static_cast<uint32_t>(r.Uniform(300))});
  } else if (d < 60) {
    e.push_back({true, key(), 0});
  } else if (d < 80) {
    for (uint64_t n = r.Range(2, 6); n > 0; n--) {
      const bool del = r.Uniform(10) < 3;
      e.push_back({del, key(), del ? 0u : static_cast<uint32_t>(r.Uniform(300))});
    }
  } else if (d < 95) {
    e.push_back({false, key(), static_cast<uint32_t>(r.Range(300, 8192))});
  } else {
    const uint32_t lo = std::min<uint32_t>(20 * 1024, p.max_value);
    e.push_back({false, key(), static_cast<uint32_t>(r.Range(lo, p.max_value))});
  }
  return e;
}

std::string CrashValue(uint64_t seed, int thread, uint64_t i, size_t pos, uint32_t size) {
  return Value(seed ^ (static_cast<uint64_t>(thread + 1) << 40), i * 16 + pos, size);
}

void FillCrashBatch(WriteBatch* b, uint64_t seed, int thread, int nthreads, uint64_t i, const CrashProfile& p) {
  b->Clear();
  auto entries = CrashOpEntries(seed, thread, nthreads, i, p);
  for (size_t pos = 0; pos < entries.size(); pos++) {
    const CrashEntry& e = entries[pos];
    if (e.del) b->Delete(CrashKey(thread, e.key_idx));
    else b->Put(CrashKey(thread, e.key_idx), CrashValue(seed, thread, i, pos, e.value_size));
  }
  b->Put(CounterKey(thread), std::to_string(i));  // last entry: the batch is atomic, so counter = i <=> ops 1..i applied
}

Status ReadCounters(DB* db, int nthreads, std::vector<uint64_t>* ms) {
  ms->assign(static_cast<size_t>(nthreads), 0);
  for (int t = 0; t < nthreads; t++) {
    std::string v;
    Status s = db->Get(ReadOptions(), CounterKey(t), &v);
    if (s.IsNotFound()) continue;
    if (!s.ok()) return s;
    if (v.empty() || v.find_first_not_of("0123456789") != std::string::npos || v.size() > 18)
      return Status::Corruption("counter " + std::to_string(t) + " holds garbage");
    (*ms)[static_cast<size_t>(t)] = std::stoull(v);
  }
  return Status::OK();
}

namespace {
struct Expected {
  int thread = 0;
  uint64_t op = 0;
  size_t pos = 0;
  uint32_t size = 0;
  bool counter = false;
};
}  // namespace

std::string CompareWithModel(DB* db, uint64_t seed, int nthreads, const std::vector<uint64_t>& ms,
                             const CrashProfile& p, const std::function<bool(const std::string&)>& ignore) {
  // Only the last mutation of a key matters: record (op, position) and generate the value lazily.
  std::map<std::string, Expected> want;
  for (int t = 0; t < nthreads; t++) {
    for (uint64_t i = 1; i <= ms[static_cast<size_t>(t)]; i++) {
      auto entries = CrashOpEntries(seed, t, nthreads, i, p);
      for (size_t pos = 0; pos < entries.size(); pos++) {
        const std::string k = CrashKey(t, entries[pos].key_idx);
        if (entries[pos].del) want.erase(k);
        else want[k] = {t, i, pos, entries[pos].value_size, false};
      }
    }
    if (ms[static_cast<size_t>(t)] > 0) want[CounterKey(t)] = {t, ms[static_cast<size_t>(t)], 0, 0, true};
  }
  auto show = [](const std::string& k) { return k.size() > 40 ? k.substr(0, 40) + "..." : k; };
  auto it = db->NewIterator(ReadOptions());
  auto w = want.begin();
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    const std::string k = it->key().ToString();
    if (ignore && ignore(k)) continue;
    if (w == want.end() || k < w->first) return "unexpected key " + show(k) + " (phantom or resurrected)";
    if (k > w->first) return "missing key " + show(w->first) + " (op " + std::to_string(w->second.op) + " of thread " + std::to_string(w->second.thread) + ")";
    const Expected& e = w->second;
    const std::string v = it->value().ToString();
    const std::string expect = e.counter ? std::to_string(e.op) : CrashValue(seed, e.thread, e.op, e.pos, e.size);
    if (v != expect)
      return "wrong value for " + show(k) + ": " + std::to_string(v.size()) + " bytes, expected " + std::to_string(expect.size()) +
             " bytes from op " + std::to_string(e.op);
    ++w;
  }
  if (!it->status().ok()) return "iterator error: " + it->status().ToString();
  if (w != want.end()) return "missing key " + show(w->first) + " (op " + std::to_string(w->second.op) + " of thread " + std::to_string(w->second.thread) + ")";
  return "";
}

}  // namespace lsm::testutil

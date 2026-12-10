// Concurrent writers, readers and iterators with tiny buffers so flushes, memtable switches and WAL
// rotations happen all the time. Meant to run under TSan (and ASan). Uses NoSyncEnv: this checks data
// races and snapshot consistency, not durability.
//
// Invariant: thread t writes key (t, i) and THEN counter(t) = i, strictly in that order, so any
// consistent snapshot that contains counter(t) = c must contain every key (t, 0..c).
#include <gtest/gtest.h>

#include <atomic>
#include <thread>

#include "lsm/db.h"
#include "testutil/nosync_env.h"
#include "testutil/test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

std::string K(int t, int i) { return "d" + std::to_string(t) + "-" + testutil::Key(static_cast<uint64_t>(i)); }
std::string C(int t) { return "counter-" + std::to_string(t); }

TEST(ConcurrencyTest, WritersReadersAndIteratorsStayConsistent) {
  testutil::TempDir dir("conc");
  testutil::NoSyncEnv env;
  Options o;
  o.env = &env;
  o.write_buffer_size = 16 << 10;
  o.block_size = 512;
  o.block_cache_capacity = 32 << 10;
  o.target_file_size = 8 << 10;  // small levels, so compactions run all the time beside the readers
  o.level1_max_bytes = 32 << 10;
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(o, dir.path(), &db).ok());

  constexpr int kWriters = 3, kReaders = 3;
  const int kPerWriter = std::getenv("LSM_CONC_QUICK") ? 3000 : 20000;
  std::atomic<int> failures{0};
  std::atomic<int> done_writers{0};
  std::atomic<uint64_t> get_checks{0}, scan_checks{0};  // proof that the readers really ran

  std::vector<std::thread> th;
  for (int t = 0; t < kWriters; t++)
    th.emplace_back([&, t] {
      for (int i = 0; i < kPerWriter; i++) {
        if (!db->Put(WriteOptions(), K(t, i), testutil::Value(t, static_cast<uint64_t>(i), 40 + (i % 50))).ok()) failures++;
        if (!db->Put(WriteOptions(), C(t), std::to_string(i)).ok()) failures++;
        if (i % 9 == 0) {
          WriteBatch b;  // an atomic batch: both keys or neither
          b.Put("pair-a-" + std::to_string(t), std::to_string(i));
          b.Put("pair-b-" + std::to_string(t), std::to_string(i));
          if (!db->Write(WriteOptions(), &b).ok()) failures++;
        }
      }
      done_writers++;
    });

  for (int r = 0; r < kReaders; r++)
    th.emplace_back([&, r] {
      Random rnd(static_cast<uint64_t>(r) + 77);
      while (done_writers.load() < kWriters) {
        if (r % 2 == 0) {
          // Get-based: counter first, then a key it promises
          int t = static_cast<int>(rnd.Uniform(kWriters));
          get_checks++;
          std::string cv;
          Status s = db->Get(ReadOptions(), C(t), &cv);
          if (s.ok()) {
            int c = std::stoi(cv);
            std::string v;
            int i = static_cast<int>(rnd.Uniform(static_cast<uint64_t>(c) + 1));
            if (!db->Get(ReadOptions(), K(t, i), &v).ok() || v != testutil::Value(t, static_cast<uint64_t>(i), 40 + (i % 50))) failures++;
          } else if (!s.IsNotFound()) {
            failures++;
          }
        } else {
          // Iterator-based: one snapshot; counters seen imply keys present in the same snapshot
          scan_checks++;
          auto it = db->NewIterator(ReadOptions());
          int counters[kWriters];
          std::fill(counters, counters + kWriters, -1);
          int have[kWriters] = {};
          std::string pair_a[kWriters], pair_b[kWriters];
          for (it->SeekToFirst(); it->Valid(); it->Next()) {
            std::string k = it->key().ToString();
            if (k.rfind("counter-", 0) == 0) counters[k[8] - '0'] = std::stoi(it->value().ToString());
            else if (k.rfind("pair-a-", 0) == 0) pair_a[k[7] - '0'] = it->value().ToString();
            else if (k.rfind("pair-b-", 0) == 0) pair_b[k[7] - '0'] = it->value().ToString();
            else if (k[0] == 'd') have[k[1] - '0']++;
          }
          if (!it->status().ok()) failures++;
          for (int t = 0; t < kWriters; t++) {
            if (counters[t] >= 0 && have[t] < counters[t] + 1) failures++;  // a promised key is missing
            if (pair_a[t] != pair_b[t]) failures++;                         // atomic batch torn
          }
        }
      }
    });
  for (auto& x : th) x.join();
  EXPECT_EQ(failures.load(), 0);
  EXPECT_GT(get_checks.load(), 100u);
  EXPECT_GT(scan_checks.load(), 5u);
  std::printf("  readers did %llu point checks and %llu snapshot scans\n", static_cast<unsigned long long>(get_checks.load()), static_cast<unsigned long long>(scan_checks.load()));

  // final state: every key present exactly as written
  for (int t = 0; t < kWriters; t++) {
    std::string v;
    ASSERT_TRUE(db->Get(ReadOptions(), C(t), &v).ok());
    EXPECT_EQ(v, std::to_string(kPerWriter - 1));
    for (int i = 0; i < kPerWriter; i += 53) {
      ASSERT_TRUE(db->Get(ReadOptions(), K(t, i), &v).ok());
      ASSERT_EQ(v, testutil::Value(t, static_cast<uint64_t>(i), 40 + (i % 50)));
    }
  }
  db->WaitForBackgroundIdle();
  EXPECT_TRUE(db->VerifyIntegrity().ok());
  auto st = db->GetStats();
  EXPECT_GT(st.num_flushes, 5u) << "the test did not exercise flushes";
}

}  // namespace
}  // namespace lsm

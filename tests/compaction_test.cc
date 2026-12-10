// Leveled compaction (SPEC M4): the picking rules as pure functions, and the end-to-end behaviour
// (tombstones, shadowed versions, trivial moves, stalls, iterator pinning) through the public API.
#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <set>
#include <thread>

#include "db/compaction.h"
#include "db/filename.h"
#include "lsm/db.h"
#include "testutil/model.h"
#include "testutil/nosync_env.h"
#include "testutil/test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

using testutil::Key;
using testutil::Model;
using testutil::TempDir;
using testutil::Value;

// ---- the picking rules, on hand-made Versions (no files, no I/O) ---------------------------------

std::string IKey(const std::string& k, uint64_t seq = 1) {
  std::string s;
  AppendInternalKey(&s, k, seq, kTypeValue);
  return s;
}

std::shared_ptr<FileMeta> F(uint64_t number, const std::string& lo, const std::string& hi, uint64_t size = 1000) {
  auto m = std::make_shared<FileMeta>();  // env stays null, so the destructor never unlinks anything
  m->number = number;
  m->file_size = size;
  m->num_entries = 10;
  m->smallest = IKey(lo);
  m->largest = IKey(hi);
  return m;
}

std::shared_ptr<Version> MakeVersion(std::vector<std::vector<std::shared_ptr<FileMeta>>> levels) {
  auto v = std::make_shared<Version>(nullptr);
  for (size_t l = 0; l < levels.size(); l++) v->files_[l] = levels[l];
  return v;
}

std::set<uint64_t> Numbers(const std::vector<std::shared_ptr<FileMeta>>& fs) {
  std::set<uint64_t> s;
  for (auto& f : fs) s.insert(f->number);
  return s;
}

const std::string kNoPointers[kNumLevels];

TEST(PickTest, NothingToDoBelowEveryThreshold) {
  Options o;
  auto v = MakeVersion({{F(2, "a", "b"), F(1, "c", "d")}, {F(3, "a", "z", 1 << 20)}});
  EXPECT_EQ(PickCompaction(o, v, kNoPointers), nullptr);
}

TEST(PickTest, L0StartsAtTheOldestFileAndPullsInEverythingItTouches) {
  Options o;  // trigger 4
  // newest first. f1 [a-c] is oldest; f3 [b-e] overlaps it; f2 [d-f] overlaps f3; f4 and f5 are elsewhere.
  auto f5 = F(5, "g", "h"), f4 = F(4, "x", "z"), f3 = F(3, "b", "e"), f2 = F(2, "d", "f"), f1 = F(1, "a", "c");
  auto l1a = F(10, "a", "b"), l1b = F(11, "e", "k"), l1c = F(12, "p", "q");
  auto v = MakeVersion({{f5, f4, f3, f2, f1}, {l1a, l1b, l1c}});
  auto c = PickCompaction(o, v, kNoPointers);
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->level, 0);
  // The closure: f1 -> f3 (b-e) -> f2 (d-f) -> and since the union is now [a-f], f5 [g-h] and f4 stay out.
  EXPECT_EQ(Numbers(c->inputs[0]), (std::set<uint64_t>{1, 2, 3}));
  // L1 files overlapping [a-f]: l1a, l1b ([e-k] starts inside the range) but not l1c.
  EXPECT_EQ(Numbers(c->inputs[1]), (std::set<uint64_t>{10, 11}));
  EXPECT_FALSE(c->trivial_move);
}

TEST(PickTest, ALoneL0FileWithNoL1OverlapMovesWithoutRewriting) {
  Options o;
  o.l0_compaction_trigger = 1;
  auto v = MakeVersion({{F(1, "m", "n")}, {F(10, "a", "b"), F(11, "x", "z")}});
  auto c = PickCompaction(o, v, kNoPointers);
  ASSERT_NE(c, nullptr);
  EXPECT_TRUE(c->trivial_move);
  o.allow_trivial_move = false;
  EXPECT_FALSE(PickCompaction(o, v, kNoPointers)->trivial_move);
}

TEST(PickTest, TrivialMoveIsRefusedWhenItWouldSetUpAHugeMergeBelow) {
  Options o;
  o.target_file_size = 1000;
  o.level1_max_bytes = 500;
  auto v = MakeVersion({{}, {F(1, "a", "z", 5000)}, {F(10, "a", "c", 4000), F(11, "d", "f", 4000), F(12, "g", "i", 4000)}});
  // an L2 file overlaps the range, so inputs[1] is not empty: no trivial move at all
  auto c = PickCompaction(o, v, kNoPointers);
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->level, 1);
  EXPECT_FALSE(c->trivial_move);
  // Now the L2 level is empty but L3 below it is heavy: nothing to merge with, yet the grandparents are too big.
  auto v2 = MakeVersion({{}, {F(1, "a", "z", 5000)}, {}, {F(20, "a", "c", 6000), F(21, "d", "f", 6000)}});
  auto c2 = PickCompaction(o, v2, kNoPointers);
  ASSERT_NE(c2, nullptr);
  EXPECT_TRUE(c2->inputs[1].empty());
  EXPECT_EQ(c2->grandparents.size(), 2u);
  EXPECT_FALSE(c2->trivial_move);
}

TEST(PickTest, RoundRobinContinuesAfterTheCompactPointerAndWraps) {
  Options o;
  o.level1_max_bytes = 1000;
  auto a = F(1, "a", "b", 2000), b = F(2, "c", "d", 2000), c3 = F(3, "e", "f", 2000);
  auto v = MakeVersion({{}, {a, b, c3}});
  std::string ptr[kNumLevels];
  EXPECT_EQ(PickCompaction(o, v, ptr)->inputs[0][0]->number, 1u);  // no pointer yet: start at the beginning
  ptr[1] = IKey("d");
  EXPECT_EQ(PickCompaction(o, v, ptr)->inputs[0][0]->number, 3u);  // continue after "d"
  ptr[1] = IKey("f");
  EXPECT_EQ(PickCompaction(o, v, ptr)->inputs[0][0]->number, 1u);  // ran off the end: wrap
  EXPECT_EQ(PickCompaction(o, v, ptr)->largest_input, IKey("b"));
}

TEST(PickTest, MinOverlapChoosesTheCheapestFile) {
  Options o;
  o.level1_max_bytes = 1000;
  o.compaction_pick = CompactionPick::kMinOverlap;
  auto a = F(1, "a", "b", 2000), b = F(2, "m", "n", 2000);
  auto v = MakeVersion({{}, {a, b}, {F(10, "a", "b", 9000), F(11, "m", "n", 500)}});
  auto c = PickCompaction(o, v, kNoPointers);
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->inputs[0][0]->number, 2u);  // overlap 500 bytes vs 9000 bytes
  EXPECT_EQ(Numbers(c->inputs[1]), (std::set<uint64_t>{11}));
}

TEST(PickTest, TheBestScoringLevelWins) {
  Options o;
  o.level1_max_bytes = 1000;  // L2 limit 10,000
  // L0: 5 files -> 1.25. L1: 3000/1000 = 3.0. L2: 12,000/10,000 = 1.2.
  auto v = MakeVersion({{F(5, "a", "a"), F(4, "b", "b"), F(3, "c", "c"), F(2, "d", "d"), F(1, "e", "e")},
                        {F(10, "a", "z", 3000)},
                        {F(20, "a", "z", 12000)}});
  int level;
  EXPECT_NEAR(CompactionScore(o, *v, &level), 3.0, 1e-9);
  EXPECT_EQ(level, 1);
}

TEST(PickTest, LastLevelIsNeverAnInput) {
  Options o;
  o.level1_max_bytes = 10;
  auto v = MakeVersion({{}, {}, {}, {}, {}, {}, {F(1, "a", "z", 1u << 30)}});
  EXPECT_EQ(PickCompaction(o, v, kNoPointers), nullptr);
}

TEST(PickTest, ATombstoneIsDroppableOnlyBelowTheDeepestOverlappingFile) {
  auto v = MakeVersion({{}, {}, {F(1, "a", "c")}, {}, {F(2, "m", "p")}});
  EXPECT_FALSE(IsBaseLevelForKey(*v, 1, "b"));  // L2 holds [a-c]: the key may be hiding there
  EXPECT_FALSE(IsBaseLevelForKey(*v, 1, "n"));  // L4 holds [m-p]
  EXPECT_TRUE(IsBaseLevelForKey(*v, 1, "f"));   // in the gap
  EXPECT_TRUE(IsBaseLevelForKey(*v, 2, "b"));   // output level 2: only levels 3.. count, and they do not cover b
  EXPECT_FALSE(IsBaseLevelForKey(*v, 3, "m"));  // L4
  EXPECT_TRUE(IsBaseLevelForKey(*v, 4, "m"));   // nothing below L4
}

TEST(PickTest, ManualRangePicksOnlyOverlappingFiles) {
  Options o;
  auto v = MakeVersion({{}, {F(1, "a", "b"), F(2, "d", "e"), F(3, "g", "h")}, {F(10, "d", "d")}});
  Slice lo("c"), hi("f");
  auto c = PickRangeCompaction(o, v, 1, &lo, &hi);
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(Numbers(c->inputs[0]), (std::set<uint64_t>{2}));
  EXPECT_EQ(Numbers(c->inputs[1]), (std::set<uint64_t>{10}));
  Slice lo2("x");
  EXPECT_EQ(PickRangeCompaction(o, v, 1, &lo2, nullptr), nullptr);
  EXPECT_EQ(PickRangeCompaction(o, v, kNumLevels - 1, nullptr, nullptr), nullptr);
}

// ---- end to end ----------------------------------------------------------------------------------

// Compaction logic, not durability, is under test here, so fsync is a no-op (a real one costs ~12 ms on this host).
Options TinyOptions() {
  static testutil::NoSyncEnv env;
  Options o;
  o.env = &env;
  o.write_buffer_size = 16 << 10;
  o.block_size = 512;
  o.block_cache_capacity = 64 << 10;
  o.target_file_size = 8 << 10;
  o.level1_max_bytes = 32 << 10;
  return o;
}

std::unique_ptr<DB> OpenOrDie(const Options& o, const std::string& dir) {
  std::unique_ptr<DB> db;
  Status s = DB::Open(o, dir, &db);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return db;
}

struct SstInfo {
  int level;
  uint64_t number, size, entries;
};

// Parses GetProperty("lsm.sstables"): lines " 12:3456[78 entries]" under "--- level N ---".
std::vector<SstInfo> ListSsts(DB* db) {
  std::vector<SstInfo> out;
  const std::string text = db->GetProperty("lsm.sstables");
  int level = -1;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    std::string line = text.substr(pos, nl - pos);
    pos = nl + 1;
    if (line.rfind("--- level ", 0) == 0) {
      level = std::stoi(line.substr(10));
    } else if (!line.empty() && line[0] == ' ') {
      SstInfo i{level, 0, 0, 0};
      i.number = std::stoull(line.substr(1));
      i.size = std::stoull(line.substr(line.find(':') + 1));
      i.entries = std::stoull(line.substr(line.find('[') + 1));
      out.push_back(i);
    }
  }
  return out;
}

std::set<uint64_t> SstFilesOnDisk(const std::string& dir) {
  std::set<uint64_t> s;
  for (auto& e : std::filesystem::directory_iterator(dir)) {
    uint64_t n;
    if (ParseFileName(e.path().filename().string(), &n) == FileType::kTable) s.insert(n);
  }
  return s;
}

std::vector<std::pair<std::string, std::string>> Dump(DB* db) {
  std::vector<std::pair<std::string, std::string>> out;
  auto it = db->NewIterator(ReadOptions());
  for (it->SeekToFirst(); it->Valid(); it->Next()) out.emplace_back(it->key().ToString(), it->value().ToString());
  EXPECT_TRUE(it->status().ok());
  return out;
}

void ExpectEqualsModel(DB* db, const Model& m) {
  std::vector<std::pair<std::string, std::string>> want(m.all().begin(), m.all().end());
  ASSERT_EQ(Dump(db), want);
}

// The acceptance load: 200k random keys with tiny options build a deep tree; invariants hold throughout and L0
// never grows past l0_stop (sampled by a second thread while the writer runs).
TEST(CompactionTest, TwoHundredThousandRandomKeysBuildAValidTree) {
  TempDir dir("cmp");
  Options o = TinyOptions();
  auto db = OpenOrDie(o, dir.path());
  std::atomic<bool> stop{false};
  std::atomic<int> max_l0{0};
  std::thread sampler([&] {
    while (!stop) {
      int n = std::stoi(db->GetProperty("lsm.num-files-at-level0"));
      int prev = max_l0.load();
      while (n > prev && !max_l0.compare_exchange_weak(prev, n)) {}
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
  });
  Model m;
  Random r(11);
  const int kOps = std::getenv("LSM_CMP_QUICK") ? 40000 : 200000;
  for (int i = 0; i < kOps; i++) {
    std::string k = Key(r.Uniform(60000));
    if (r.OneIn(8)) {
      ASSERT_TRUE(db->Delete(WriteOptions(), k).ok());
      m.Delete(k);
    } else {
      std::string v = Value(3, static_cast<uint64_t>(i), 20 + r.Uniform(60));
      ASSERT_TRUE(db->Put(WriteOptions(), k, v).ok());
      m.Put(k, v);
    }
  }
  stop = true;
  sampler.join();
  db->WaitForBackgroundIdle();
  EXPECT_LE(max_l0.load(), o.l0_stop) << "L0 grew past the stop trigger";
  ASSERT_TRUE(db->VerifyIntegrity().ok());  // includes: L1+ sorted and disjoint, L0 ordered, every file checksummed
  int deepest = 0;
  for (auto& f : ListSsts(db.get())) deepest = std::max(deepest, f.level);
  EXPECT_GE(deepest, 3) << db->GetProperty("lsm.sstables");  // a real multi-level tree, not just L0
  // After WaitForBackgroundIdle no level is over its limit (score < 1).
  EXPECT_LT(std::stoi(db->GetProperty("lsm.num-files-at-level0")), o.l0_compaction_trigger);
  auto st = db->GetStats();
  EXPECT_GT(st.num_compactions, 10u);
  EXPECT_GT(st.sst_bytes_compaction, 0u);
  ExpectEqualsModel(db.get(), m);
  db.reset();
  db = OpenOrDie(o, dir.path());  // and the MANIFEST replay lands on the same tree
  ASSERT_TRUE(db->VerifyIntegrity().ok());
  ExpectEqualsModel(db.get(), m);
}

TEST(CompactionTest, DeletingEverythingThenCompactingLeavesNothing) {
  TempDir dir("cmp");
  auto db = OpenOrDie(TinyOptions(), dir.path());
  const int kKeys = 4000;
  for (int i = 0; i < kKeys; i++) ASSERT_TRUE(db->Put(WriteOptions(), Key(i), Value(1, i, 100)).ok());
  ASSERT_TRUE(db->FlushMemTable().ok());
  ASSERT_TRUE(db->CompactRange("", "").ok());  // push the values deep first, so the tombstones start above them
  ASSERT_FALSE(ListSsts(db.get()).empty());
  for (int i = 0; i < kKeys; i++) ASSERT_TRUE(db->Delete(WriteOptions(), Key(i)).ok());
  ASSERT_TRUE(db->CompactRange("", "").ok());
  EXPECT_TRUE(ListSsts(db.get()).empty()) << db->GetProperty("lsm.sstables");
  EXPECT_TRUE(SstFilesOnDisk(dir.path()).empty());  // and no .sst file is left behind on disk
  std::string v;
  for (int i = 0; i < kKeys; i += 97) EXPECT_TRUE(db->Get(ReadOptions(), Key(i), &v).IsNotFound());
  EXPECT_TRUE(Dump(db.get()).empty());
  ASSERT_TRUE(db->VerifyIntegrity().ok());
}

TEST(CompactionTest, AfterFullCompactionEveryLiveKeyHasExactlyOneEntry) {
  TempDir dir("cmp");
  auto db = OpenOrDie(TinyOptions(), dir.path());
  Model m;
  Random r(5);
  for (int round = 0; round < 6; round++) {  // the same keys rewritten six times, flushed in between
    for (int i = 0; i < 1500; i++) {
      std::string k = Key(r.Uniform(1500)), v = Value(round, static_cast<uint64_t>(i), 40);
      if (r.OneIn(10)) {
        ASSERT_TRUE(db->Delete(WriteOptions(), k).ok());
        m.Delete(k);
      } else {
        ASSERT_TRUE(db->Put(WriteOptions(), k, v).ok());
        m.Put(k, v);
      }
    }
    ASSERT_TRUE(db->FlushMemTable().ok());
  }
  ASSERT_TRUE(db->CompactRange("", "").ok());
  uint64_t entries = 0;
  for (auto& f : ListSsts(db.get())) entries += f.entries;
  EXPECT_EQ(entries, m.size()) << "a shadowed version or a tombstone survived";
  ExpectEqualsModel(db.get(), m);
  ASSERT_TRUE(db->VerifyIntegrity().ok());
}

TEST(CompactionTest, PartialRangeCompactionKeepsAllData) {
  TempDir dir("cmp");
  auto db = OpenOrDie(TinyOptions(), dir.path());
  Model m;
  Random r(9);
  for (int i = 0; i < 6000; i++) {
    std::string k = Key(r.Uniform(3000)), v = Value(2, static_cast<uint64_t>(i), 30 + r.Uniform(40));
    ASSERT_TRUE(db->Put(WriteOptions(), k, v).ok());
    m.Put(k, v);
    if (i % 997 == 0) {
      std::string del = Key(r.Uniform(3000));
      ASSERT_TRUE(db->Delete(WriteOptions(), del).ok());
      m.Delete(del);
    }
  }
  for (int q = 0; q < 6; q++) {
    std::string a = Key(r.Uniform(3000)), b = Key(r.Uniform(3000));
    if (b < a) std::swap(a, b);
    ASSERT_TRUE(db->CompactRange(q % 3 == 0 ? "" : a, q % 3 == 1 ? "" : b).ok());
    ASSERT_TRUE(db->VerifyIntegrity().ok());
    ExpectEqualsModel(db.get(), m);
  }
}

// A tombstone that sits above older data must survive a compaction that does not reach the old data:
// dropping it would make the old value visible again.
TEST(CompactionTest, TombstonesAreKeptWhileOlderDataLivesBelow) {
  TempDir dir("cmp");
  Options o = TinyOptions();
  o.level1_max_bytes = 1 << 30;  // nothing is size-triggered; only L0 count drives compaction
  auto db = OpenOrDie(o, dir.path());
  for (int i = 0; i < 300; i++) ASSERT_TRUE(db->Put(WriteOptions(), Key(i), Value(1, i, 60)).ok());
  ASSERT_TRUE(db->FlushMemTable().ok());
  // Push the values to the bottom with trivial moves, one level per manual pass.
  ASSERT_TRUE(db->CompactRange("", "").ok());
  ASSERT_FALSE(ListSsts(db.get()).empty());
  EXPECT_EQ(ListSsts(db.get()).front().level, kNumLevels - 1);
  // Delete everything and compact only L0 -> L1 (enough small flushes to hit the L0 trigger).
  for (int i = 0; i < 300; i++) ASSERT_TRUE(db->Delete(WriteOptions(), Key(i)).ok());
  ASSERT_TRUE(db->FlushMemTable().ok());
  // Six more small flushes inside the same key range push L0 over its trigger, so the tombstone file is MERGED
  // (not just moved) into L1 while the old values still sit in L6. Their rewrites of 6 keys are newer than the
  // tombstones and survive; every other key must stay deleted.
  for (int round = 0; round < 6; round++) {
    ASSERT_TRUE(db->Put(WriteOptions(), Key(100 + 2 * round), "x").ok());
    ASSERT_TRUE(db->FlushMemTable().ok());
  }
  db->WaitForBackgroundIdle();
  EXPECT_GT(db->GetStats().num_compactions + db->GetStats().trivial_moves, 0u);
  std::string v;
  for (int i = 0; i < 300; i += 7) EXPECT_TRUE(db->Get(ReadOptions(), Key(i), &v).IsNotFound()) << i;
  EXPECT_EQ(Dump(db.get()).size(), 6u);  // only the six rewritten keys are live
}

// Sequential keys never overlap, so files should move down by MANIFEST edit alone.
TEST(CompactionTest, SequentialLoadUsesTrivialMovesAndKeepsFilesReadable) {
  TempDir dir("cmp");
  Options o = TinyOptions();
  auto db = OpenOrDie(o, dir.path());
  const int kKeys = 20000;
  for (int i = 0; i < kKeys; i++) ASSERT_TRUE(db->Put(WriteOptions(), Key(i), Value(4, i, 50)).ok());
  db->WaitForBackgroundIdle();
  auto st = db->GetStats();
  EXPECT_GT(st.trivial_moves, 5u);
  // The moved files are still the live files (a trivial move that unlinked its file would lose data here).
  std::set<uint64_t> live;
  for (auto& f : ListSsts(db.get())) live.insert(f.number);
  EXPECT_EQ(live, SstFilesOnDisk(dir.path()));
  for (int i = 0; i < kKeys; i += 13) {
    std::string v;
    ASSERT_TRUE(db->Get(ReadOptions(), Key(i), &v).ok()) << i;
    ASSERT_EQ(v, Value(4, i, 50));
  }
  ASSERT_TRUE(db->VerifyIntegrity().ok());
  db.reset();
  db = OpenOrDie(o, dir.path());
  std::string v;
  ASSERT_TRUE(db->Get(ReadOptions(), Key(12345), &v).ok());
  EXPECT_EQ(v, Value(4, 12345, 50));
}

TEST(CompactionTest, DisablingTrivialMoveRewritesTheFilesInstead) {
  TempDir dir("cmp");
  Options o = TinyOptions();
  o.allow_trivial_move = false;
  auto db = OpenOrDie(o, dir.path());
  for (int i = 0; i < 20000; i++) ASSERT_TRUE(db->Put(WriteOptions(), Key(i), Value(4, i, 50)).ok());
  db->WaitForBackgroundIdle();
  EXPECT_EQ(db->GetStats().trivial_moves, 0u);
  EXPECT_GT(db->GetStats().num_compactions, 5u);
  ASSERT_TRUE(db->VerifyIntegrity().ok());
}

TEST(CompactionTest, BothPickPoliciesStayCorrect) {
  for (CompactionPick pick : {CompactionPick::kRoundRobin, CompactionPick::kMinOverlap}) {
    TempDir dir("cmp");
    Options o = TinyOptions();
    o.compaction_pick = pick;
    auto db = OpenOrDie(o, dir.path());
    Model m;
    Random r(21);
    for (int i = 0; i < 30000; i++) {
      std::string k = Key(r.Uniform(8000));
      if (r.OneIn(6)) {
        ASSERT_TRUE(db->Delete(WriteOptions(), k).ok());
        m.Delete(k);
      } else {
        std::string v = Value(1, static_cast<uint64_t>(i), 30);
        ASSERT_TRUE(db->Put(WriteOptions(), k, v).ok());
        m.Put(k, v);
      }
    }
    db->WaitForBackgroundIdle();
    ASSERT_TRUE(db->VerifyIntegrity().ok());
    ExpectEqualsModel(db.get(), m);
  }
}

// An iterator pins its Version: after a compaction replaces every file it reads, the iterator still sees its
// original view and the files stay on disk until it is destroyed; then they go.
TEST(CompactionTest, IteratorPinsFilesAcrossAHeavyCompaction) {
  TempDir dir("cmp");
  auto db = OpenOrDie(TinyOptions(), dir.path());
  Model before;
  for (int i = 0; i < 3000; i++) {
    std::string k = Key(i), v = Value(1, i, 80);
    ASSERT_TRUE(db->Put(WriteOptions(), k, v).ok());
    before.Put(k, v);
  }
  ASSERT_TRUE(db->FlushMemTable().ok());
  db->WaitForBackgroundIdle();
  std::set<uint64_t> old_files;
  for (auto& f : ListSsts(db.get())) old_files.insert(f.number);
  ASSERT_GE(old_files.size(), 4u);

  auto it = db->NewIterator(ReadOptions());
  it->SeekToFirst();  // touch it so it is in use

  // Rewrite everything, delete half, compact it all.
  for (int i = 0; i < 3000; i++) {
    if (i % 2) ASSERT_TRUE(db->Delete(WriteOptions(), Key(i)).ok());
    else ASSERT_TRUE(db->Put(WriteOptions(), Key(i), Value(2, i, 80)).ok());
  }
  ASSERT_TRUE(db->CompactRange("", "").ok());
  db->WaitForBackgroundIdle();
  std::set<uint64_t> live_now;
  for (auto& f : ListSsts(db.get())) live_now.insert(f.number);
  std::set<uint64_t> replaced;
  for (uint64_t n : old_files)
    if (!live_now.count(n)) replaced.insert(n);
  ASSERT_FALSE(replaced.empty()) << "the compaction should have replaced files the iterator is reading";

  auto on_disk = SstFilesOnDisk(dir.path());
  for (uint64_t n : replaced) EXPECT_TRUE(on_disk.count(n)) << "file " << n << " vanished under a live iterator";
  // The iterator still returns exactly the pre-compaction view (it was created before the overwrites).
  auto mi = before.all().begin();
  size_t n = 0;
  for (; it->Valid(); it->Next(), ++mi, ++n) {
    ASSERT_NE(mi, before.all().end());
    ASSERT_EQ(it->key().ToString(), mi->first);
    ASSERT_EQ(it->value().ToString(), mi->second);
  }
  EXPECT_TRUE(it->status().ok());
  EXPECT_EQ(n, before.size());

  it.reset();  // the last reference goes: now the replaced files are unlinked
  on_disk = SstFilesOnDisk(dir.path());
  for (uint64_t f : replaced) EXPECT_FALSE(on_disk.count(f)) << "file " << f << " leaked after the iterator died";
  EXPECT_EQ(on_disk, live_now);
}

// Writers must not outrun compaction without bound: with tiny L0 limits the writer is slowed and then
// stopped, and L0 never exceeds the stop limit.
TEST(CompactionTest, L0StallsKeepLevelZeroBounded) {
  TempDir dir("cmp");
  Options o = TinyOptions();
  o.write_buffer_size = 8 << 10;
  o.l0_compaction_trigger = 2;
  o.l0_slowdown = 3;
  o.l0_stop = 4;
  auto db = OpenOrDie(o, dir.path());
  std::atomic<bool> stop{false};
  std::atomic<int> max_l0{0};
  std::thread sampler([&] {
    while (!stop) {
      int n = std::stoi(db->GetProperty("lsm.num-files-at-level0"));
      int prev = max_l0.load();
      while (n > prev && !max_l0.compare_exchange_weak(prev, n)) {}
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
  });
  for (int i = 0; i < 30000; i++) ASSERT_TRUE(db->Put(WriteOptions(), Key(i % 5000), Value(1, i, 200)).ok());
  stop = true;
  sampler.join();
  EXPECT_LE(max_l0.load(), 4);
  EXPECT_GT(db->GetStats().stall_micros, 0u) << "the writer was never slowed or stopped";
  db->WaitForBackgroundIdle();
  ASSERT_TRUE(db->VerifyIntegrity().ok());
}

// The stop rule on its own, deterministically: with automatic compaction paused nothing can drain L0, so a writer
// must block for good once L0 holds l0_stop files, and must continue as soon as compaction is allowed again.
// (The timing test above cannot tell the stop rule from the 1 ms slowdown rule; this one can.)
TEST(CompactionTest, WriterBlocksAtL0StopUntilCompactionDrainsIt) {
  TempDir dir("cmp");
  Options o = TinyOptions();
  o.write_buffer_size = 8 << 10;
  o.l0_compaction_trigger = 2;
  o.l0_slowdown = 3;
  o.l0_stop = 4;
  auto db = OpenOrDie(o, dir.path());
  db->SetAutoCompactions(false);
  std::atomic<int> written{0};
  std::atomic<bool> finished{false};
  std::thread writer([&] {
    for (int i = 0; i < 3000; i++) {
      if (!db->Put(WriteOptions(), Key(i), Value(1, i, 200)).ok()) return;
      written = i + 1;
    }
    finished = true;
  });
  // Wait until the writer's progress freezes (it is blocked), at most 8 s.
  int last = -1;
  int frozen_ms = 0;
  for (int waited = 0; waited < 8000 && frozen_ms < 400; waited += 20) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    frozen_ms = (written.load() == last) ? frozen_ms + 20 : 0;
    last = written.load();
  }
  const bool blocked = !finished && frozen_ms >= 400;
  const std::string l0 = db->GetProperty("lsm.num-files-at-level0");
  db->SetAutoCompactions(true);  // release the writer before any assertion can return early
  writer.join();
  EXPECT_TRUE(blocked) << "the writer was not blocked by L0 >= l0_stop (written " << last << ", L0 " << l0 << ")";
  EXPECT_EQ(l0, "4");
  EXPECT_TRUE(finished);
  EXPECT_GT(db->GetStats().stall_micros, 0u);
  db->WaitForBackgroundIdle();
  ASSERT_TRUE(db->VerifyIntegrity().ok());
  for (int i = 0; i < 3000; i += 97) {
    std::string v;
    ASSERT_TRUE(db->Get(ReadOptions(), Key(i), &v).ok());
  }
}

// The restart test in db_test.cc runs on L0-only trees; this one has compaction running, so the MANIFEST carries
// delete/add edits, trivial moves and compact pointers across 200 close/reopen cycles.
TEST(CompactionTest, TwoHundredReopenCyclesWithCompaction) {
  TempDir dir("cmp");
  Options o = TinyOptions();
  o.write_buffer_size = 4 << 10;
  Model m;
  Random r(77);
  for (int cycle = 0; cycle < 200; cycle++) {
    auto db = OpenOrDie(o, dir.path());
    ExpectEqualsModel(db.get(), m);
    for (int i = 0, ops = 20 + static_cast<int>(r.Uniform(120)); i < ops; i++) {
      std::string k = Key(r.Uniform(400));
      if (r.OneIn(5)) {
        ASSERT_TRUE(db->Delete(WriteOptions(), k).ok());
        m.Delete(k);
      } else {
        std::string v = Value(cycle, static_cast<uint64_t>(i), 10 + r.Uniform(80));
        ASSERT_TRUE(db->Put(WriteOptions(), k, v).ok());
        m.Put(k, v);
      }
    }
    if (r.OneIn(3)) db->WaitForBackgroundIdle();
  }
  auto db = OpenOrDie(o, dir.path());
  ASSERT_TRUE(db->VerifyIntegrity().ok());
  ExpectEqualsModel(db.get(), m);
}

TEST(CompactionTest, ReopenAfterCompactionsAndCompactAgain) {
  TempDir dir("cmp");
  Options o = TinyOptions();
  Model m;
  Random r(31);
  for (int cycle = 0; cycle < 12; cycle++) {
    auto db = OpenOrDie(o, dir.path());
    ExpectEqualsModel(db.get(), m);
    for (int i = 0; i < 1500; i++) {
      std::string k = Key(r.Uniform(2500));
      if (r.OneIn(5)) {
        ASSERT_TRUE(db->Delete(WriteOptions(), k).ok());
        m.Delete(k);
      } else {
        std::string v = Value(cycle, static_cast<uint64_t>(i), 25 + r.Uniform(50));
        ASSERT_TRUE(db->Put(WriteOptions(), k, v).ok());
        m.Put(k, v);
      }
    }
    if (cycle % 4 == 3) ASSERT_TRUE(db->CompactRange("", "").ok());
    ASSERT_TRUE(db->VerifyIntegrity().ok());
  }
}

}  // namespace
}  // namespace lsm

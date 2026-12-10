// VersionEdit / Version / VersionSet / MANIFEST tests (SPEC M4, non-compacting half).
// The deeper levels (L1+) are populated by hand-built tables here because step 1 has no compaction;
// this exercises the multi-level read path now so step 2 starts from tested code.
#include <gtest/gtest.h>

#include <algorithm>
#include <map>

#include "cache/table_cache.h"
#include "db/filename.h"
#include "db/version_edit.h"
#include "db/version_set.h"
#include "table/merger.h"
#include "table/table_builder.h"
#include "testutil/test_util.h"
#include "util/random.h"
#include "wal/log_reader.h"

namespace lsm {
namespace {

std::string IKey(const std::string& k, uint64_t seq, ValueType t = kTypeValue) {
  std::string s;
  AppendInternalKey(&s, k, seq, t);
  return s;
}

TEST(VersionEditTest, RoundTripRandom) {
  Random r(1);
  for (int iter = 0; iter < 300; iter++) {
    VersionEdit e;
    if (r.OneIn(2)) e.SetLogNumber(r.Next() >> r.Uniform(60));
    if (r.OneIn(2)) e.SetNextFile(r.Next() >> r.Uniform(60));
    if (r.OneIn(2)) e.SetLastSequence(r.Next() >> 8);
    for (uint64_t i = r.Uniform(5); i > 0; i--) {
      FileInfo f;
      f.number = r.Next() >> 20;
      f.file_size = r.Next() >> 30;
      f.num_entries = r.Uniform(100000);
      f.smallest = IKey(testutil::Key(r.Uniform(1000)), r.Uniform(1000));
      f.largest = IKey(testutil::Key(1000 + r.Uniform(1000)), r.Uniform(1000), kTypeDeletion);
      e.AddFile(static_cast<int>(r.Uniform(kNumLevels)), f);
    }
    for (uint64_t i = r.Uniform(4); i > 0; i--) e.DeleteFile(static_cast<int>(r.Uniform(kNumLevels)), r.Next() >> 20);
    for (uint64_t i = r.Uniform(3); i > 0; i--) e.SetCompactPointer(static_cast<int>(r.Uniform(kNumLevels)), IKey("cp" + std::to_string(i), 7));
    std::string enc;
    e.EncodeTo(&enc);
    VersionEdit d;
    ASSERT_TRUE(d.DecodeFrom(enc).ok());
    std::string enc2;
    d.EncodeTo(&enc2);
    ASSERT_EQ(enc, enc2) << iter;
    // Any garbage / mutation must return a Status, never crash.
    for (size_t cut = 0; cut < enc.size(); cut++) {
      VersionEdit t;
      (void)t.DecodeFrom(Slice(enc.data(), cut));
    }
    for (int m = 0; m < 20 && !enc.empty(); m++) {
      std::string bad = enc;
      bad[r.Uniform(bad.size())] ^= static_cast<char>(1 << r.Uniform(8));
      VersionEdit t;
      (void)t.DecodeFrom(bad);
    }
  }
}

TEST(VersionEditTest, RejectsUnknownTagBadLevelAndShortKeys) {
  VersionEdit d;
  std::string unknown;
  PutVarint32(&unknown, 99);
  EXPECT_TRUE(d.DecodeFrom(unknown).IsCorruption());
  VersionEdit e;
  FileInfo f;
  f.number = 1;
  f.smallest = IKey("a", 1);
  f.largest = IKey("b", 1);
  e.AddFile(3, f);
  std::string enc;
  e.EncodeTo(&enc);
  enc[1] = 9;  // level 9 >= kNumLevels
  EXPECT_TRUE(d.DecodeFrom(enc).IsCorruption());
  VersionEdit s;
  f.smallest = "abc";  // shorter than an internal key
  s.AddFile(1, f);
  std::string enc2;
  s.EncodeTo(&enc2);
  EXPECT_TRUE(d.DecodeFrom(enc2).IsCorruption());
}

// ---- multi-level read path ----------------------------------------------------------------------

struct Fixture {
  testutil::TempDir dir{"version"};
  Options opt;
  Stats stats;
  BlockCache cache{1 << 20};
  std::unique_ptr<TableCache> tc;
  std::unique_ptr<VersionSet> vs;
  uint64_t next_seq = 1;
  struct Ent { std::string key; uint64_t seq; ValueType type; std::string value; };
  std::vector<Ent> all;  // everything written, any level

  Fixture() {
    tc = std::make_unique<TableCache>(Env::Default(), dir.path(), 100, &cache, &stats);
    vs = std::make_unique<VersionSet>(Env::Default(), dir.path(), opt, tc.get(), &stats);
  }
  // Writes one table from `ents` (any order) and returns its FileInfo.
  FileInfo MakeTable(std::vector<Ent> ents) {
    std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) {
      return InternalKeyCompare(IKey(a.key, a.seq, a.type), IKey(b.key, b.seq, b.type)) < 0;
    });
    FileInfo fi;
    fi.number = vs->NewFileNumber();
    std::unique_ptr<WritableFile> f;
    EXPECT_TRUE(Env::Default()->NewWritableFile(TableFileName(dir.path(), fi.number), &f).ok());
    TableOptions to;
    to.block_size = 512;
    TableBuilder tb(to, f.get());
    for (auto& e : ents) tb.Add(IKey(e.key, e.seq, e.type), e.value);
    EXPECT_TRUE(tb.Finish().ok());
    EXPECT_TRUE(f->Sync().ok());
    EXPECT_TRUE(f->Close().ok());
    fi.file_size = tb.FileSize();
    fi.num_entries = tb.NumEntries();
    fi.smallest = tb.smallest();
    fi.largest = tb.largest();
    for (auto& e : ents) all.push_back(e);
    return fi;
  }
};

// Builds: L2 (oldest data), L1, L0 (newest). Keys overlap across levels; shallower = newer = higher seq.
void Populate(Fixture* fx, Random* r, VersionEdit* edit) {
  auto gen = [&](int count, uint64_t key_lo, uint64_t key_hi, uint64_t* seq_base) {
    std::vector<Fixture::Ent> v;
    for (int i = 0; i < count; i++) {
      uint64_t k = r->Range(key_lo, key_hi);
      bool del = r->OneIn(5);
      v.push_back({testutil::Key(k), (*seq_base)++, del ? kTypeDeletion : kTypeValue, del ? "" : "v" + std::to_string(*seq_base)});
    }
    // internal keys must be unique: dedupe identical (key, seq) - impossible as seq unique
    return v;
  };
  uint64_t seq = 1;
  // L2: three disjoint files over [0, 300)
  for (int f = 0; f < 3; f++) edit->AddFile(2, fx->MakeTable(gen(120, f * 100, f * 100 + 99, &seq)));
  // L1: disjoint files over [0, 300) in four ranges
  for (int f = 0; f < 4; f++) edit->AddFile(1, fx->MakeTable(gen(60, f * 75, f * 75 + 74, &seq)));
  // L0: overlapping files, later number = newer
  for (int f = 0; f < 3; f++) edit->AddFile(0, fx->MakeTable(gen(80, 0, 299, &seq)));
}

TEST(VersionTest, GetAndIterateAcrossLevels) {
  Fixture fx;
  Random r(7);
  VersionEdit edit;
  Populate(&fx, &r, &edit);
  ASSERT_TRUE(fx.vs->ApplyNoLog(edit).ok());
  auto v = fx.vs->current();
  ASSERT_TRUE(v->CheckInvariants().ok());
  EXPECT_EQ(v->NumFiles(0), 3);
  EXPECT_EQ(v->NumFiles(1), 4);
  EXPECT_EQ(v->NumFiles(2), 3);

  // Oracle: newest entry per key at snapshot S.
  auto expect_at = [&](const std::string& k, uint64_t snap, Fixture::Ent* out) {
    bool found = false;
    for (auto& e : fx.all)
      if (e.key == k && e.seq <= snap && (!found || e.seq > out->seq)) {
        *out = e;
        found = true;
      }
    return found;
  };
  for (uint64_t snap : {uint64_t{50}, uint64_t{400}, kMaxSequence}) {
    for (uint64_t k = 0; k < 310; k++) {
      std::string key = testutil::Key(k);
      Fixture::Ent want;
      bool have = expect_at(key, snap, &want);
      std::string value;
      Version::GetResult res;
      ASSERT_TRUE(v->Get(ReadOptions(), LookupKey(key, snap), &value, &res, &fx.stats).ok());
      if (!have) ASSERT_EQ(res, Version::GetResult::kNotFound) << key << "@" << snap;
      else if (want.type == kTypeDeletion) ASSERT_EQ(res, Version::GetResult::kDeleted) << key << "@" << snap;
      else {
        ASSERT_EQ(res, Version::GetResult::kFound) << key << "@" << snap;
        ASSERT_EQ(value, want.value);
      }
    }
  }
  // Merged iteration yields every entry of every file, once, in internal order.
  std::vector<std::unique_ptr<InternalIterator>> kids;
  v->AddIterators(ReadOptions(), &kids);
  auto it = NewMergingIterator(std::move(kids));
  std::vector<std::string> want;
  for (auto& e : fx.all) want.push_back(IKey(e.key, e.seq, e.type));
  std::sort(want.begin(), want.end(), [](const std::string& a, const std::string& b) { return InternalKeyCompare(a, b) < 0; });
  size_t i = 0;
  for (it->SeekToFirst(); it->Valid(); it->Next(), i++) {
    ASSERT_LT(i, want.size());
    ASSERT_EQ(it->key().ToString(), want[i]);
  }
  EXPECT_EQ(i, want.size());
  // Seek inside the level iterators
  for (int q = 0; q < 200; q++) {
    std::string t = IKey(testutil::Key(r.Uniform(320)), r.Uniform(2000));
    it->Seek(t);
    auto lb = std::lower_bound(want.begin(), want.end(), t, [](const std::string& a, const std::string& b) { return InternalKeyCompare(a, b) < 0; });
    if (lb == want.end()) ASSERT_FALSE(it->Valid());
    else {
      ASSERT_TRUE(it->Valid());
      ASSERT_EQ(it->key().ToString(), *lb);
    }
  }
}

TEST(VersionTest, InvariantChecksCatchOverlapAndMisorder) {
  Fixture fx;
  VersionEdit e;
  e.AddFile(1, fx.MakeTable({{"a", 1, kTypeValue, "1"}, {"m", 2, kTypeValue, "2"}}));
  e.AddFile(1, fx.MakeTable({{"k", 3, kTypeValue, "3"}, {"z", 4, kTypeValue, "4"}}));  // overlaps [a,m]
  EXPECT_TRUE(fx.vs->ApplyNoLog(e).IsCorruption());
  // the failed edit must not have been installed
  EXPECT_EQ(fx.vs->current()->NumFiles(1), 0);
}

TEST(VersionTest, EditThatDeletesMissingFileOrAddsDuplicateIsRejected) {
  Fixture fx;
  VersionEdit e;
  e.AddFile(0, fx.MakeTable({{"a", 1, kTypeValue, "1"}}));
  ASSERT_TRUE(fx.vs->ApplyNoLog(e).ok());
  VersionEdit del;
  del.DeleteFile(0, 12345);
  EXPECT_TRUE(fx.vs->ApplyNoLog(del).IsCorruption());
  VersionEdit wrong_level;
  wrong_level.DeleteFile(1, e.added_[0].second.number);
  EXPECT_TRUE(fx.vs->ApplyNoLog(wrong_level).IsCorruption());
  VersionEdit dup;
  dup.AddFile(0, e.added_[0].second);
  EXPECT_TRUE(fx.vs->ApplyNoLog(dup).IsCorruption());
}

// ---- MANIFEST round trip and damage -------------------------------------------------------------

std::vector<std::pair<int, uint64_t>> FileSet(const Version& v) {
  std::vector<std::pair<int, uint64_t>> out;
  for (int l = 0; l < kNumLevels; l++)
    for (auto& f : v.files_[l]) out.emplace_back(l, f->number);
  std::sort(out.begin(), out.end());
  return out;
}

struct Recovered {
  Status s;
  std::vector<std::pair<int, uint64_t>> files;
  uint64_t last_seq = 0, log_number = 0, next_file = 0;
};

Recovered RecoverFrom(Fixture& fx, bool strict) {
  Options o;
  o.strict_recovery = strict;
  Stats st;
  BlockCache bc(1 << 20);
  TableCache tc(Env::Default(), fx.dir.path(), 100, &bc, &st);
  VersionSet vs(Env::Default(), fx.dir.path(), o, &tc, &st);
  Recovered r;
  bool is_new;
  r.s = vs.Recover(&is_new);
  if (r.s.ok()) {
    EXPECT_FALSE(is_new);
    r.files = FileSet(*vs.current());
    r.last_seq = vs.last_sequence();
    r.log_number = vs.log_number();
    r.next_file = vs.next_file_number();
  }
  return r;
}

TEST(ManifestTest, SnapshotThenEditsRecoverExactly) {
  Fixture fx;
  Random r(3);
  VersionEdit e;
  Populate(&fx, &r, &e);
  fx.vs->SetLogNumber(9);
  fx.vs->SetLastSequence(777);
  ASSERT_TRUE(fx.vs->ApplyNoLog(e).ok());
  ASSERT_TRUE(fx.vs->WriteSnapshot().ok());
  // a few logged edits: a flush-like add, a "compaction-like" delete+add
  std::mutex mu;
  std::unique_lock<std::mutex> lk(mu);
  VersionEdit a;
  a.SetLogNumber(12);
  a.SetLastSequence(900);
  a.AddFile(0, fx.MakeTable({{"zzz", 5000, kTypeValue, "tail"}}));
  ASSERT_TRUE(fx.vs->LogAndApply(&a, &lk).ok());
  VersionEdit b;
  b.DeleteFile(1, fx.vs->current()->files_[1][0]->number);
  ASSERT_TRUE(fx.vs->LogAndApply(&b, &lk).ok());
  lk.unlock();
  const auto want = FileSet(*fx.vs->current());
  Recovered rec = RecoverFrom(fx, true);
  ASSERT_TRUE(rec.s.ok()) << rec.s.ToString();
  EXPECT_EQ(rec.files, want);
  EXPECT_EQ(rec.last_seq, 900u);
  EXPECT_EQ(rec.log_number, 12u);
  EXPECT_GE(rec.next_file, fx.vs->next_file_number() - 1);
  // CURRENT points at the (only) MANIFEST
  std::string cur;
  ASSERT_TRUE(ReadFileToString(Env::Default(), CurrentFileName(fx.dir.path()), &cur).ok());
  EXPECT_EQ(cur.back(), '\n');
}

TEST(ManifestTest, TornTailIsDroppedButMidCorruptionIsNot) {
  Fixture fx;
  fx.vs->SetLogNumber(3);
  fx.vs->SetLastSequence(10);
  ASSERT_TRUE(fx.vs->WriteSnapshot().ok());
  std::mutex mu;
  std::unique_lock<std::mutex> lk(mu);
  for (int i = 0; i < 4; i++) {
    VersionEdit e;
    e.SetLastSequence(100 + static_cast<uint64_t>(i));
    e.AddFile(0, fx.MakeTable({{"k" + std::to_string(i), 100 + static_cast<uint64_t>(i), kTypeValue, "v"}}));
    ASSERT_TRUE(fx.vs->LogAndApply(&e, &lk).ok());
  }
  lk.unlock();
  fx.vs->CloseManifest();
  std::string cur;
  ASSERT_TRUE(ReadFileToString(Env::Default(), CurrentFileName(fx.dir.path()), &cur).ok());
  cur.pop_back();
  const std::string mpath = fx.dir.path() + "/" + cur;
  std::string good;
  ASSERT_TRUE(ReadFileToString(Env::Default(), mpath, &good).ok());
  auto write = [&](const std::string& d) {
    std::unique_ptr<WritableFile> f;
    ASSERT_TRUE(Env::Default()->NewWritableFile(mpath, &f).ok());
    ASSERT_TRUE(f->Append(d).ok());
    ASSERT_TRUE(f->Close().ok());
  };
  // record boundaries
  std::vector<size_t> ends;
  {
    LogReader rd{Slice(good)};
    Slice rec;
    while (rd.ReadRecord(&rec)) ends.push_back(static_cast<size_t>(rd.end_offset()));
  }
  ASSERT_EQ(ends.size(), 5u);  // snapshot + 4 edits
  // Cut inside the last record at every byte: recovers the state after 4 records (3 files).
  for (size_t cut = ends[3] + 1; cut < ends[4]; cut++) {
    write(good.substr(0, cut));
    Recovered rec = RecoverFrom(fx, true);
    ASSERT_TRUE(rec.s.ok()) << "cut " << cut << " " << rec.s.ToString();
    EXPECT_EQ(rec.files.size(), 3u);
    EXPECT_EQ(rec.last_seq, 102u);
  }
  // Flip a byte in record 2 (not the tail): strict => Corruption; non-strict keeps the valid prefix.
  std::string bad = good;
  bad[ends[1] + 10] ^= 0x40;
  write(bad);
  EXPECT_TRUE(RecoverFrom(fx, true).s.IsCorruption());
  Recovered lax = RecoverFrom(fx, false);
  ASSERT_TRUE(lax.s.ok());
  EXPECT_EQ(lax.files.size(), 1u);  // only the snapshot and the first edit survived the prefix rule
  // Intact file recovers fully.
  write(good);
  EXPECT_EQ(RecoverFrom(fx, true).files.size(), 4u);
}

TEST(ManifestTest, MissingCurrentRules) {
  Fixture fx;
  bool is_new = false;
  ASSERT_TRUE(fx.vs->Recover(&is_new).ok());
  EXPECT_TRUE(is_new);  // empty directory
  // a stray table with no CURRENT is not "new DB"
  std::unique_ptr<WritableFile> f;
  ASSERT_TRUE(Env::Default()->NewWritableFile(TableFileName(fx.dir.path(), 5), &f).ok());
  ASSERT_TRUE(f->Close().ok());
  EXPECT_TRUE(fx.vs->Recover(&is_new).IsCorruption());
}

}  // namespace
}  // namespace lsm

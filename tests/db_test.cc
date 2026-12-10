// End-to-end DB tests for step 1: API behaviour, flush, restart, recovery rules, sync policies,
// group commit, damaged files. Automatic compaction is switched off here; see compaction_test.cc.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <set>
#include <thread>

#include "db/filename.h"
#include "db/write_batch_internal.h"
#include "lsm/db.h"
#include "testutil/model.h"
#include "testutil/test_util.h"
#include "util/random.h"
#include "wal/log_writer.h"

namespace lsm {
namespace {

using testutil::Key;
using testutil::Model;
using testutil::TempDir;
using testutil::Value;

Options SmallOptions() {
  Options o;
  o.write_buffer_size = 16 << 10;
  o.block_size = 512;
  o.block_cache_capacity = 64 << 10;
  // These tests look at flushes and L0 files, so they keep automatic compaction out of the picture
  // (compaction_test.cc covers it). 1000 L0 files is far beyond what any test here creates.
  o.l0_compaction_trigger = o.l0_slowdown = o.l0_stop = 1000;
  return o;
}

std::unique_ptr<DB> OpenOrDie(const Options& o, const std::string& dir) {
  std::unique_ptr<DB> db;
  Status s = DB::Open(o, dir, &db);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return db;
}

std::string GetOr(DB* db, const std::string& k, const std::string& dflt = "<none>") {
  std::string v;
  Status s = db->Get(ReadOptions(), k, &v);
  if (s.IsNotFound()) return dflt;
  EXPECT_TRUE(s.ok()) << s.ToString();
  return v;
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

TEST(DbTest, BasicPutGetDeleteOverwrite) {
  TempDir dir("db");
  auto db = OpenOrDie(SmallOptions(), dir.path());
  WriteOptions wo;
  EXPECT_EQ(GetOr(db.get(), "a"), "<none>");
  ASSERT_TRUE(db->Put(wo, "a", "1").ok());
  ASSERT_TRUE(db->Put(wo, "b", "2").ok());
  ASSERT_TRUE(db->Put(wo, "a", "3").ok());
  EXPECT_EQ(GetOr(db.get(), "a"), "3");
  ASSERT_TRUE(db->Delete(wo, "a").ok());
  EXPECT_EQ(GetOr(db.get(), "a"), "<none>");
  ASSERT_TRUE(db->Delete(wo, "never-existed").ok());
  ASSERT_TRUE(db->Put(wo, "", "empty key").ok());
  ASSERT_TRUE(db->Put(wo, "e", "").ok());
  EXPECT_EQ(GetOr(db.get(), ""), "empty key");
  EXPECT_EQ(GetOr(db.get(), "e", "<none>"), "");
  std::string v;
  EXPECT_TRUE(db->Get(ReadOptions(), "a", &v).IsNotFound());
}

TEST(DbTest, LimitsAreEnforced) {
  TempDir dir("db");
  auto db = OpenOrDie(SmallOptions(), dir.path());
  WriteOptions wo;
  EXPECT_TRUE(db->Put(wo, std::string(4096, 'k'), "ok").ok());
  EXPECT_TRUE(db->Put(wo, std::string(4097, 'k'), "x").IsInvalidArgument());
  EXPECT_TRUE(db->Delete(wo, std::string(4097, 'k')).IsInvalidArgument());
  std::string v;
  EXPECT_TRUE(db->Get(ReadOptions(), std::string(4097, 'k'), &v).IsInvalidArgument());
  EXPECT_TRUE(db->Put(wo, "big", std::string((16 << 20) + 1, 'v')).IsInvalidArgument());
  EXPECT_TRUE(db->Put(wo, "big", std::string(16 << 20, 'v')).ok());  // exactly the limit
  EXPECT_EQ(GetOr(db.get(), "big").size(), size_t{16} << 20);
  // a rejected batch changes nothing
  WriteBatch b;
  b.Put("good", "1");
  b.Put(std::string(5000, 'x'), "bad");
  EXPECT_TRUE(db->Write(wo, &b).IsInvalidArgument());
  EXPECT_EQ(GetOr(db.get(), "good"), "<none>");
}

TEST(DbTest, BatchIsAtomicOrderedAndLastOpWins) {
  TempDir dir("db");
  auto db = OpenOrDie(SmallOptions(), dir.path());
  WriteBatch b;
  b.Put("k", "1");
  b.Put("k", "2");
  b.Delete("gone");
  b.Put("gone", "back");
  b.Put("x", "y");
  b.Delete("x");
  ASSERT_TRUE(db->Write(WriteOptions(), &b).ok());
  EXPECT_EQ(GetOr(db.get(), "k"), "2");
  EXPECT_EQ(GetOr(db.get(), "gone"), "back");
  EXPECT_EQ(GetOr(db.get(), "x"), "<none>");
  WriteBatch empty;
  EXPECT_TRUE(db->Write(WriteOptions(), &empty).ok());
}

TEST(DbTest, IteratorSnapshotAndTombstones) {
  TempDir dir("db");
  auto db = OpenOrDie(SmallOptions(), dir.path());
  WriteOptions wo;
  for (int i = 0; i < 100; i++) ASSERT_TRUE(db->Put(wo, Key(i), "v" + std::to_string(i)).ok());
  ASSERT_TRUE(db->FlushMemTable().ok());
  for (int i = 0; i < 100; i += 2) ASSERT_TRUE(db->Delete(wo, Key(i)).ok());  // tombstones in the memtable over flushed values
  auto it = db->NewIterator(ReadOptions());
  // writes after the iterator was created are invisible to it
  ASSERT_TRUE(db->Put(wo, Key(1000), "late").ok());
  ASSERT_TRUE(db->Put(wo, Key(1), "changed").ok());
  int n = 0;
  for (it->SeekToFirst(); it->Valid(); it->Next(), n++) {
    int i = 2 * n + 1;  // only odd keys survive
    ASSERT_EQ(it->key().ToString(), Key(static_cast<uint64_t>(i)));
    ASSERT_EQ(it->value().ToString(), "v" + std::to_string(i));
  }
  EXPECT_EQ(n, 50);
  it->Seek(Key(40));  // deleted; lands on 41
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key().ToString(), Key(41));
  it->Seek(Key(99));
  ASSERT_TRUE(it->Valid());
  it->Next();
  EXPECT_FALSE(it->Valid());
  it->Seek("zzz");
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().ok());
  EXPECT_EQ(GetOr(db.get(), Key(1)), "changed");  // a fresh read sees the new value
}

TEST(DbTest, ScanRangeLimitAndEarlyStop) {
  TempDir dir("db");
  auto db = OpenOrDie(SmallOptions(), dir.path());
  for (int i = 0; i < 50; i++) ASSERT_TRUE(db->Put(WriteOptions(), Key(i), std::to_string(i)).ok());
  std::vector<std::string> got;
  auto collect = [&](Slice k, Slice) {
    got.push_back(k.ToString());
    return true;
  };
  ASSERT_TRUE(db->Scan(ReadOptions(), Key(10), Key(15), 0, collect).ok());
  EXPECT_EQ(got, (std::vector<std::string>{Key(10), Key(11), Key(12), Key(13), Key(14)}));
  got.clear();
  ASSERT_TRUE(db->Scan(ReadOptions(), Key(10), "", 3, collect).ok());
  EXPECT_EQ(got.size(), 3u);
  got.clear();
  ASSERT_TRUE(db->Scan(ReadOptions(), "", "", 0, collect).ok());
  EXPECT_EQ(got.size(), 50u);
  got.clear();
  ASSERT_TRUE(db->Scan(ReadOptions(), Key(5), Key(9), 0, [&](Slice k, Slice) { got.push_back(k.ToString()); return got.size() < 2; }).ok());
  EXPECT_EQ(got.size(), 2u);  // visitor stopped it
  got.clear();
  ASSERT_TRUE(db->Scan(ReadOptions(), Key(20), Key(20), 0, collect).ok());  // empty range
  EXPECT_TRUE(got.empty());
}

TEST(DbTest, FlushCreatesL0AndReadsStayCorrect) {
  TempDir dir("db");
  auto db = OpenOrDie(SmallOptions(), dir.path());
  Model m;
  Random r(1);
  for (int round = 0; round < 6; round++) {
    for (int i = 0; i < 300; i++) {
      std::string k = Key(r.Uniform(200));
      if (r.OneIn(4)) {
        ASSERT_TRUE(db->Delete(WriteOptions(), k).ok());
        m.Delete(k);
      } else {
        std::string v = Value(round, i, r.Uniform(100));
        ASSERT_TRUE(db->Put(WriteOptions(), k, v).ok());
        m.Put(k, v);
      }
    }
    ASSERT_TRUE(db->FlushMemTable().ok());
    EXPECT_GE(std::stoi(db->GetProperty("lsm.num-files-at-level0")), round + 1);  // background flushes add more
    ExpectEqualsModel(db.get(), m);
    for (uint64_t k = 0; k < 200; k++) {
      std::string v;
      bool in = m.Get(Key(k), &v);
      EXPECT_EQ(GetOr(db.get(), Key(k), "<none>"), in ? v : "<none>") << Key(k);
    }
    ASSERT_TRUE(db->VerifyIntegrity().ok());
  }
  auto st = db->GetStats();
  EXPECT_GE(st.num_flushes, 6u);
  EXPECT_GT(st.sst_bytes_flush, 0u);
  EXPECT_GT(st.manifest_bytes, 0u);
  EXPECT_GT(st.wal_bytes, 0u);
  EXPECT_NE(db->GetProperty("lsm.sstables").find("level 0"), std::string::npos);
  EXPECT_NE(db->GetProperty("lsm.stats").find("gets "), std::string::npos);
  EXPECT_EQ(db->GetProperty("lsm.no-such"), "");
}

TEST(DbTest, EmptyMemtableFlushIsNoop) {
  TempDir dir("db");
  auto db = OpenOrDie(SmallOptions(), dir.path());
  ASSERT_TRUE(db->FlushMemTable().ok());
  EXPECT_EQ(db->GetProperty("lsm.num-files-at-level0"), "0");
  ASSERT_TRUE(db->Put(WriteOptions(), "a", "b").ok());
  ASSERT_TRUE(db->FlushMemTable().ok());
  ASSERT_TRUE(db->FlushMemTable().ok());
  EXPECT_EQ(db->GetProperty("lsm.num-files-at-level0"), "1");
}

TEST(DbTest, BackgroundFlushHappensByItself) {
  TempDir dir("db");
  Options o = SmallOptions();
  auto db = OpenOrDie(o, dir.path());
  for (int i = 0; i < 2000; i++) ASSERT_TRUE(db->Put(WriteOptions(), Key(i), Value(1, i, 100)).ok());
  db->WaitForBackgroundIdle();
  EXPECT_GE(std::stoi(db->GetProperty("lsm.num-files-at-level0")), 5);
  for (int i = 0; i < 2000; i += 37) EXPECT_EQ(GetOr(db.get(), Key(i)), Value(1, i, 100));
}

// 200 clean close/reopen cycles with random ops in between; state equals the oracle after each.
TEST(DbTest, TwoHundredReopenCycles) {
  TempDir dir("db");
  Options o = SmallOptions();
  o.write_buffer_size = 4 << 10;
  Model m;
  Random r(42);
  std::unique_ptr<DB> db = OpenOrDie(o, dir.path());
  for (int cycle = 0; cycle < 200; cycle++) {
    int ops = 5 + static_cast<int>(r.Uniform(40));
    for (int i = 0; i < ops; i++) {
      std::string k = Key(r.Uniform(120));
      int dice = static_cast<int>(r.Uniform(10));
      if (dice < 2) {
        ASSERT_TRUE(db->Delete(WriteOptions(), k).ok());
        m.Delete(k);
      } else if (dice < 3) {
        WriteBatch b;
        for (int j = 0; j < 4; j++) {
          std::string bk = Key(r.Uniform(120)), bv = Value(cycle, static_cast<uint64_t>(i * 10 + j), r.Uniform(60));
          b.Put(bk, bv);
          m.Put(bk, bv);
        }
        ASSERT_TRUE(db->Write(WriteOptions(), &b).ok());
      } else {
        std::string v = Value(cycle, static_cast<uint64_t>(i), r.Uniform(200));
        ASSERT_TRUE(db->Put(WriteOptions(), k, v).ok());
        m.Put(k, v);
      }
    }
    if (r.OneIn(5)) ASSERT_TRUE(db->FlushMemTable().ok());
    db.reset();  // clean close: does NOT flush the memtable
    db = OpenOrDie(o, dir.path());
    ASSERT_NO_FATAL_FAILURE(ExpectEqualsModel(db.get(), m)) << "cycle " << cycle;
    ASSERT_TRUE(db->VerifyIntegrity().ok()) << "cycle " << cycle;
  }
  EXPECT_GT(std::stoi(db->GetProperty("lsm.num-files-at-level0")), 3);
}

TEST(DbTest, SecondOpenOfSameDirectoryIsRefused) {
  TempDir dir("db");
  auto db = OpenOrDie(SmallOptions(), dir.path());
  std::unique_ptr<DB> second;
  Status s = DB::Open(SmallOptions(), dir.path(), &second);
  EXPECT_TRUE(s.IsIOError()) << s.ToString();
  db.reset();
  EXPECT_TRUE(DB::Open(SmallOptions(), dir.path(), &second).ok());
}

TEST(DbTest, OpenOptionsAreValidated) {
  TempDir dir("db");
  Options o;
  o.create_if_missing = false;
  std::unique_ptr<DB> db;
  EXPECT_TRUE(DB::Open(o, dir.path() + "/nope", &db).IsInvalidArgument());
  EXPECT_TRUE(DB::Open(o, dir.path(), &db).IsInvalidArgument());  // exists but is empty and creation is off
  o.create_if_missing = true;
  o.block_size = 0;
  EXPECT_TRUE(DB::Open(o, dir.path(), &db).IsInvalidArgument());
}

// ---- recovery rules -----------------------------------------------------------------------------

std::vector<std::string> ListFiles(const std::string& dir, FileType type) {
  std::vector<std::string> names, out;
  EXPECT_TRUE(Env::Default()->GetChildren(dir, &names).ok());
  for (auto& n : names) {
    uint64_t num;
    if (ParseFileName(n, &num) == type) out.push_back(n);
  }
  std::sort(out.begin(), out.end());
  return out;
}

void WriteFile(const std::string& path, const std::string& data) {
  std::unique_ptr<WritableFile> f;
  ASSERT_TRUE(Env::Default()->NewWritableFile(path, &f).ok());
  ASSERT_TRUE(f->Append(data).ok());
  ASSERT_TRUE(f->Close().ok());
}

TEST(RecoveryTest, OrphansAreRemovedAndLiveFilesUntouched) {
  TempDir dir("db");
  Options o = SmallOptions();
  {
    auto db = OpenOrDie(o, dir.path());
    for (int i = 0; i < 500; i++) ASSERT_TRUE(db->Put(WriteOptions(), Key(i), Value(1, i, 50)).ok());
    ASSERT_TRUE(db->FlushMemTable().ok());
  }
  auto live_sst = ListFiles(dir.path(), FileType::kTable);
  ASSERT_FALSE(live_sst.empty());
  auto live_manifest = ListFiles(dir.path(), FileType::kManifest);
  ASSERT_EQ(live_manifest.size(), 1u);
  // plant orphans: a table nobody references, a half-written CURRENT.tmp, an old MANIFEST, an old WAL
  WriteFile(dir.path() + "/000900.sst", "garbage");
  WriteFile(dir.path() + "/CURRENT.tmp", "MANIFEST-000001\n");
  WriteFile(dir.path() + "/MANIFEST-000002", "old");
  WriteFile(dir.path() + "/000001.log", "old wal below log_number");
  WriteFile(dir.path() + "/random.tmp", "x");
  {
    auto db = OpenOrDie(o, dir.path());
    for (int i = 0; i < 500; i += 11) EXPECT_EQ(GetOr(db.get(), Key(i)), Value(1, i, 50));
  }
  auto sst = ListFiles(dir.path(), FileType::kTable);
  EXPECT_EQ(sst, live_sst);  // orphan gone, live table kept
  EXPECT_EQ(ListFiles(dir.path(), FileType::kManifest).size(), 1u);
  EXPECT_TRUE(ListFiles(dir.path(), FileType::kTemp).empty());
  EXPECT_FALSE(Env::Default()->FileExists(dir.path() + "/000900.sst"));
  EXPECT_FALSE(Env::Default()->FileExists(dir.path() + "/000001.log"));
  EXPECT_FALSE(Env::Default()->FileExists(dir.path() + "/MANIFEST-000002"));
}

TEST(RecoveryTest, FileNumbersResumeAboveEveryNumberOnDisk) {
  TempDir dir("db");
  { auto db = OpenOrDie(SmallOptions(), dir.path()); ASSERT_TRUE(db->Put(WriteOptions(), "a", "1").ok()); }
  // An orphan with a huge number: new files must not collide with it or reuse it silently.
  WriteFile(dir.path() + "/777777.sst", "junk");
  auto db = OpenOrDie(SmallOptions(), dir.path());
  ASSERT_TRUE(db->Put(WriteOptions(), "b", "2").ok());
  ASSERT_TRUE(db->FlushMemTable().ok());
  auto sst = ListFiles(dir.path(), FileType::kTable);  // 777777.sst is an orphan and was removed
  ASSERT_GE(sst.size(), 1u);
  for (auto& n : sst) {
    uint64_t num;
    ParseFileName(n, &num);
    EXPECT_GT(num, 777777u);  // new files are numbered above everything that was on disk
  }
}

TEST(RecoveryTest, MissingCurrentWithEngineFilesIsCorruption) {
  TempDir dir("db");
  { auto db = OpenOrDie(SmallOptions(), dir.path()); ASSERT_TRUE(db->Put(WriteOptions(), "a", "1").ok()); }
  ASSERT_TRUE(Env::Default()->DeleteFile(dir.path() + "/CURRENT").ok());
  std::unique_ptr<DB> db;
  EXPECT_TRUE(DB::Open(SmallOptions(), dir.path(), &db).IsCorruption());
}

// A crash inside the very first Open leaves a MANIFEST, an empty WAL and perhaps CURRENT.tmp but no CURRENT.
// Nothing was acknowledged, so that directory is a new database, not a corrupt one. (Found by reasoning about
// the failpoint current_tmp_written_before_rename; the kill -9 campaign would hit it on its first run.)
TEST(RecoveryTest, CrashDuringFirstOpenLeavesANewDatabase) {
  TempDir dir("db");
  { auto db = OpenOrDie(SmallOptions(), dir.path()); }
  ASSERT_TRUE(Env::Default()->DeleteFile(dir.path() + "/CURRENT").ok());  // as if the rename never happened
  WriteFile(dir.path() + "/CURRENT.tmp", "MANIFEST-000003\n");
  auto db = OpenOrDie(SmallOptions(), dir.path());
  ASSERT_TRUE(db->Put(WriteOptions(), "a", "1").ok());
  EXPECT_EQ(GetOr(db.get(), "a"), "1");
}

TEST(RecoveryTest, MissingCurrentWithATableIsCorruption) {
  TempDir dir("db");
  {
    auto db = OpenOrDie(SmallOptions(), dir.path());
    ASSERT_TRUE(db->Put(WriteOptions(), "a", "1").ok());
    ASSERT_TRUE(db->FlushMemTable().ok());
  }
  ASSERT_TRUE(Env::Default()->DeleteFile(dir.path() + "/CURRENT").ok());
  // Also empty out the WAL so only the table says "there is data here".
  for (auto& n : ListFiles(dir.path(), FileType::kLog)) WriteFile(dir.path() + "/" + n, "");
  std::unique_ptr<DB> db;
  EXPECT_TRUE(DB::Open(SmallOptions(), dir.path(), &db).IsCorruption());
}

// Cut the WAL at every offset: the recovered state is always some prefix of the operations, and a
// multi-entry batch is all-or-nothing.
TEST(RecoveryTest, TornWalRecoversALongestValidPrefix) {
  TempDir base("db");
  const std::string src = base.path() + "/src";
  Options o;  // default 4 MiB buffer: everything stays in one WAL
  constexpr int kBatches = 40;
  {
    auto db = OpenOrDie(o, src);
    for (int b = 0; b < kBatches; b++) {
      WriteBatch wb;
      for (int j = 0; j < 5; j++) wb.Put("b" + std::to_string(b) + "-" + std::to_string(j), "val" + std::to_string(b));
      if (b > 0) wb.Delete("b" + std::to_string(b - 1) + "-0");
      ASSERT_TRUE(db->Write(WriteOptions(), &wb).ok());
    }
  }
  auto logs = ListFiles(src, FileType::kLog);
  ASSERT_EQ(logs.size(), 1u);
  std::string wal;
  ASSERT_TRUE(ReadFileToString(Env::Default(), src + "/" + logs[0], &wal).ok());
  std::string cur, manifest;
  ASSERT_TRUE(ReadFileToString(Env::Default(), src + "/CURRENT", &cur).ok());
  ASSERT_TRUE(ReadFileToString(Env::Default(), src + "/" + cur.substr(0, cur.size() - 1), &manifest).ok());
  Random r(3);
  std::vector<size_t> cuts;
  for (size_t c = 0; c <= wal.size(); c += 1 + r.Uniform(70)) cuts.push_back(c);
  cuts.push_back(wal.size());
  int distinct_prefixes = 0;
  int last_complete = -1;
  for (size_t cut : cuts) {
    const std::string d = base.path() + "/cut";
    std::filesystem::remove_all(d);
    std::filesystem::create_directories(d);
    WriteFile(d + "/CURRENT", cur);
    WriteFile(d + "/" + cur.substr(0, cur.size() - 1), manifest);
    WriteFile(d + "/" + logs[0], wal.substr(0, cut));
    auto db = OpenOrDie(o, d);
    // how many whole batches survived?
    int complete = 0;
    while (complete < kBatches && GetOr(db.get(), "b" + std::to_string(complete) + "-4") != "<none>") complete++;
    for (int b = 0; b < kBatches; b++) {
      for (int j = 0; j < 5; j++) {
        const std::string k = "b" + std::to_string(b) + "-" + std::to_string(j);
        bool exists = GetOr(db.get(), k) != "<none>";
        if (b < complete) {
          // batch b fully applied; its j==0 key is deleted iff batch b+1 was applied too
          bool next_applied = b + 1 < complete;
          if (j == 0 && next_applied) EXPECT_FALSE(exists) << "cut " << cut << " " << k;
          else EXPECT_TRUE(exists) << "cut " << cut << " " << k;
        } else {
          EXPECT_FALSE(exists) << "partial batch visible at cut " << cut << " key " << k;
        }
      }
    }
    if (complete != last_complete) distinct_prefixes++;
    last_complete = complete;
  }
  EXPECT_GT(distinct_prefixes, 15);  // the cuts really exercised many different prefix lengths
}

std::string MakeWalBytes(uint64_t first_seq, const std::string& key, const std::string& val) {
  TempDir d("walmk");
  std::unique_ptr<WritableFile> f;
  EXPECT_TRUE(Env::Default()->NewWritableFile(d.path() + "/w.log", &f).ok());
  LogWriter w(f.get());
  WriteBatch b;
  b.Put(key, val);
  WriteBatchInternal::SetSequence(&b, first_seq);
  EXPECT_TRUE(w.AddRecord(WriteBatchInternal::Contents(b)).ok());
  EXPECT_TRUE(f->Close().ok());
  std::string data;
  EXPECT_TRUE(ReadFileToString(Env::Default(), d.path() + "/w.log", &data).ok());
  return data;
}

TEST(RecoveryTest, BadBytesInNonLastWalFailOpenUnlessLax) {
  for (bool strict : {true, false}) {
    TempDir dir("db");
    Options o = SmallOptions();
    o.strict_recovery = strict;
    { auto db = OpenOrDie(o, dir.path()); }  // creates MANIFEST/CURRENT, log_number = its WAL
    auto logs = ListFiles(dir.path(), FileType::kLog);
    ASSERT_EQ(logs.size(), 1u);
    uint64_t n;
    ParseFileName(logs[0], &n);
    // two WALs at/after log_number: an earlier one with a corrupt tail, then the last one, clean
    std::string w1 = MakeWalBytes(1, "k1", "from-first") + "\x01\x02\x03";  // trailing garbage
    std::string w2 = MakeWalBytes(2, "k2", "from-last");
    WriteFile(LogFileName(dir.path(), n), w1);
    WriteFile(LogFileName(dir.path(), n + 1), w2);
    std::unique_ptr<DB> db;
    Status s = DB::Open(o, dir.path(), &db);
    if (strict) {
      EXPECT_TRUE(s.IsCorruption()) << s.ToString();
    } else {
      ASSERT_TRUE(s.ok()) << s.ToString();
      EXPECT_EQ(GetOr(db.get(), "k1"), "from-first");
      EXPECT_EQ(GetOr(db.get(), "k2"), "from-last");
    }
  }
  // garbage at the end of the LAST log is a torn write and is always tolerated
  TempDir dir("db");
  { auto db = OpenOrDie(SmallOptions(), dir.path()); }
  auto logs = ListFiles(dir.path(), FileType::kLog);
  uint64_t n;
  ParseFileName(logs[0], &n);
  WriteFile(LogFileName(dir.path(), n), MakeWalBytes(1, "k1", "v") + "\x01\x02\x03");
  auto db = OpenOrDie(SmallOptions(), dir.path());
  EXPECT_EQ(GetOr(db.get(), "k1"), "v");
}

TEST(RecoveryTest, WalRecordThatDecodesBadIsCorruptionNotTornTail) {
  TempDir dir("db");
  { auto db = OpenOrDie(SmallOptions(), dir.path()); }
  auto logs = ListFiles(dir.path(), FileType::kLog);
  uint64_t n;
  ParseFileName(logs[0], &n);
  // CRC-valid record whose payload is not a WriteBatch: that is a bug or tampering, not a torn write
  TempDir d("walmk");
  std::unique_ptr<WritableFile> f;
  ASSERT_TRUE(Env::Default()->NewWritableFile(d.path() + "/w.log", &f).ok());
  LogWriter w(f.get());
  ASSERT_TRUE(w.AddRecord("not a write batch at all").ok());
  ASSERT_TRUE(f->Close().ok());
  std::string data;
  ASSERT_TRUE(ReadFileToString(Env::Default(), d.path() + "/w.log", &data).ok());
  WriteFile(LogFileName(dir.path(), n), data);
  std::unique_ptr<DB> db;
  EXPECT_TRUE(DB::Open(SmallOptions(), dir.path(), &db).IsCorruption());
}

TEST(RecoveryTest, SequenceNumbersResumeAboveWalAndManifest) {
  TempDir dir("db");
  Options o = SmallOptions();
  {
    auto db = OpenOrDie(o, dir.path());
    for (int i = 0; i < 300; i++) ASSERT_TRUE(db->Put(WriteOptions(), "k" + std::to_string(i % 10), "gen1-" + std::to_string(i)).ok());
    ASSERT_TRUE(db->FlushMemTable().ok());
    for (int i = 0; i < 50; i++) ASSERT_TRUE(db->Put(WriteOptions(), "k" + std::to_string(i % 10), "gen2-" + std::to_string(i)).ok());
  }
  auto db = OpenOrDie(o, dir.path());
  // a new write must shadow everything recovered from both the table and the replayed WAL
  ASSERT_TRUE(db->Put(WriteOptions(), "k3", "gen3").ok());
  EXPECT_EQ(GetOr(db.get(), "k3"), "gen3");
  ASSERT_TRUE(db->FlushMemTable().ok());
  EXPECT_EQ(GetOr(db.get(), "k3"), "gen3");
  EXPECT_EQ(GetOr(db.get(), "k4"), "gen2-44");
}

TEST(RecoveryTest, VerifyIntegrityCatchesDamagedTables) {
  TempDir dir("db");
  Options o = SmallOptions();
  auto db = OpenOrDie(o, dir.path());
  for (int i = 0; i < 400; i++) ASSERT_TRUE(db->Put(WriteOptions(), Key(i), Value(2, i, 80)).ok());
  ASSERT_TRUE(db->FlushMemTable().ok());
  ASSERT_TRUE(db->VerifyIntegrity().ok());
  auto ssts = ListFiles(dir.path(), FileType::kTable);
  ASSERT_GE(ssts.size(), 1u);
  const std::string path = dir.path() + "/" + ssts[0];
  std::string good;
  ASSERT_TRUE(ReadFileToString(Env::Default(), path, &good).ok());
  std::string bad = good;
  bad[100] ^= 0x10;  // inside the first data block
  WriteFile(path, bad);
  Status s = db->VerifyIntegrity();
  EXPECT_TRUE(s.IsCorruption()) << s.ToString();
  WriteFile(path, good.substr(0, good.size() - 7));  // truncated: size differs from the MANIFEST
  EXPECT_TRUE(db->VerifyIntegrity().IsCorruption());
  WriteFile(path, good);
  EXPECT_TRUE(db->VerifyIntegrity().ok());
}

// ---- sync policies and group commit -------------------------------------------------------------

TEST(SyncTest, EveryPolicySurvivesReopen) {
  for (SyncPolicy p : {SyncPolicy::kNever, SyncPolicy::kEveryWrite, SyncPolicy::kInterval}) {
    TempDir dir("db");
    Options o = SmallOptions();
    o.sync_policy = p;
    o.sync_interval_ms = 5;
    {
      auto db = OpenOrDie(o, dir.path());
      for (int i = 0; i < 60; i++) ASSERT_TRUE(db->Put(WriteOptions(), Key(i), Value(1, i, 30)).ok());
      WriteOptions sync;
      sync.sync = true;
      ASSERT_TRUE(db->Put(sync, "synced", "yes").ok());
      std::this_thread::sleep_for(std::chrono::milliseconds(30));  // let the interval thread fire
      auto st = db->GetStats();
      if (p == SyncPolicy::kNever) EXPECT_EQ(st.wal_syncs, 1u);       // only the explicit sync:true
      if (p == SyncPolicy::kEveryWrite) EXPECT_GE(st.wal_syncs, 61u);  // one fdatasync per commit group, 61 groups
      if (p == SyncPolicy::kInterval) {
        EXPECT_GE(st.wal_syncs, 2u);
        EXPECT_LT(st.wal_syncs, 61u);
      }
    }
    auto db = OpenOrDie(o, dir.path());
    for (int i = 0; i < 60; i++) ASSERT_EQ(GetOr(db.get(), Key(i)), Value(1, i, 30));
    EXPECT_EQ(GetOr(db.get(), "synced"), "yes");
  }
}

// 8 threads x 10k Puts with kEveryWrite: one fdatasync must cover several writers (SPEC M2).
TEST(SyncTest, GroupCommitSharesFsyncs) {
  TempDir dir("db");
  Options o = SmallOptions();
  o.sync_policy = SyncPolicy::kEveryWrite;
  o.write_buffer_size = 1 << 20;
  auto db = OpenOrDie(o, dir.path());
  constexpr int kThreads = 8;
  // SPEC M2 asks for 8 x 10k; at ~12 ms per fdatasync on this host that takes minutes, so the default is
  // 8 x 1k and the full run is LSM_GROUP_COMMIT_FULL=1 (recorded in PROGRESS.md).
  const int kPer = std::getenv("LSM_GROUP_COMMIT_FULL") ? 10000 : 1000;
  std::vector<std::thread> th;
  const auto t0 = std::chrono::steady_clock::now();
  for (int t = 0; t < kThreads; t++)
    th.emplace_back([&, t] {
      for (int i = 0; i < kPer; i++) {
        Status s = db->Put(WriteOptions(), "t" + std::to_string(t) + "-" + std::to_string(i), "v");
        ASSERT_TRUE(s.ok());
      }
    });
  for (auto& x : th) x.join();
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  auto st = db->GetStats();
  const uint64_t total = static_cast<uint64_t>(kThreads) * kPer;
  EXPECT_EQ(st.puts, total);
  EXPECT_LT(st.wal_syncs, total) << "no grouping happened";
  EXPECT_EQ(st.group_commit_batches, total);
  std::printf("  group commit: %llu puts in %.1f s, %llu groups, %llu fdatasyncs, mean group %.2f\n",
              static_cast<unsigned long long>(total), secs, static_cast<unsigned long long>(st.group_commits),
              static_cast<unsigned long long>(st.wal_syncs), static_cast<double>(st.group_commit_batches) / static_cast<double>(st.group_commits));
  for (int t = 0; t < kThreads; t++)
    for (int i = 0; i < kPer; i += 97) ASSERT_EQ(GetOr(db.get(), "t" + std::to_string(t) + "-" + std::to_string(i)), "v");
  std::vector<std::pair<std::string, std::string>> all = Dump(db.get());
  EXPECT_EQ(all.size(), total);
}

TEST(StatsTest, BloomFilterAvoidsDataBlockReadsForAbsentKeys) {
  TempDir dir("db");
  Options o = SmallOptions();
  auto db = OpenOrDie(o, dir.path());
  for (int i = 0; i < 2000; i++) ASSERT_TRUE(db->Put(WriteOptions(), Key(i * 2), Value(1, i, 50)).ok());
  ASSERT_TRUE(db->FlushMemTable().ok());
  auto before = db->GetStats();
  for (int i = 0; i < 2000; i++) {
    std::string v;
    ASSERT_TRUE(db->Get(ReadOptions(), Key(i * 2 + 1), &v).IsNotFound());  // odd keys are absent
  }
  auto after = db->GetStats();
  EXPECT_EQ(after.gets - before.gets, 2000u);
  EXPECT_GT(after.bloom_negatives - before.bloom_negatives, 1900u);  // ~99% filtered
  EXPECT_LT(after.data_block_reads - before.data_block_reads, 60u);  // so almost no data block was touched
  for (int i = 0; i < 2000; i += 13) EXPECT_EQ(GetOr(db.get(), Key(i * 2)), Value(1, i, 50));  // and no false negatives
}

TEST(CacheTest, BlockCacheServesRepeatedReads) {
  TempDir dir("db");
  Options o = SmallOptions();
  o.block_cache_capacity = 4 << 20;  // large enough to hold the whole table
  o.mmap_reads = false;              // the block cache is only used when blocks are read with pread
  auto db = OpenOrDie(o, dir.path());
  for (int i = 0; i < 500; i++) ASSERT_TRUE(db->Put(WriteOptions(), Key(i), Value(1, i, 100)).ok());
  ASSERT_TRUE(db->FlushMemTable().ok());
  for (int i = 0; i < 500; i++) GetOr(db.get(), Key(i));
  auto mid = db->GetStats();
  for (int i = 0; i < 500; i++) GetOr(db.get(), Key(i));
  auto end = db->GetStats();
  EXPECT_EQ(end.block_cache_misses, mid.block_cache_misses) << "second pass should be served from the cache";
  EXPECT_GT(end.block_cache_hits, mid.block_cache_hits);
  EXPECT_GT(end.table_cache_hits, 0u);
}

// Default reads go through mmap: blocks are views of the mapping, so the block cache is not involved at all.
TEST(CacheTest, MappedReadsBypassTheBlockCache) {
  TempDir dir("db");
  Options o = SmallOptions();
  ASSERT_TRUE(o.mmap_reads);
  auto db = OpenOrDie(o, dir.path());
  for (int i = 0; i < 500; i++) ASSERT_TRUE(db->Put(WriteOptions(), Key(i), Value(1, i, 100)).ok());
  ASSERT_TRUE(db->FlushMemTable().ok());
  auto before = db->GetStats();
  for (int i = 0; i < 500; i++) EXPECT_EQ(GetOr(db.get(), Key(i)), Value(1, i, 100));
  auto after = db->GetStats();
  EXPECT_GT(after.data_block_reads, before.data_block_reads);
  EXPECT_EQ(after.block_cache_hits, before.block_cache_hits);
  EXPECT_EQ(after.block_cache_misses, before.block_cache_misses);
}

// The same operations against a mapped and a pread database give identical contents, through flushes and compactions.
TEST(CacheTest, MappedAndPreadDatabasesAgree) {
  TempDir d1("db"), d2("db");
  Options o = SmallOptions();
  o.mmap_reads = true;
  auto a = OpenOrDie(o, d1.path());
  o.mmap_reads = false;
  auto b = OpenOrDie(o, d2.path());
  Random r(77);
  for (int i = 0; i < 6000; i++) {
    const std::string k = Key(static_cast<int>(r.Uniform(700)));
    if (r.OneIn(5)) {
      ASSERT_TRUE(a->Delete(WriteOptions(), k).ok());
      ASSERT_TRUE(b->Delete(WriteOptions(), k).ok());
    } else {
      const std::string v = Value(2, i, static_cast<int>(r.Uniform(200)));
      ASSERT_TRUE(a->Put(WriteOptions(), k, v).ok());
      ASSERT_TRUE(b->Put(WriteOptions(), k, v).ok());
    }
  }
  ASSERT_TRUE(a->CompactRange(Slice(), Slice()).ok());
  ASSERT_TRUE(b->CompactRange(Slice(), Slice()).ok());
  EXPECT_TRUE(a->VerifyIntegrity().ok());
  EXPECT_TRUE(b->VerifyIntegrity().ok());
  auto ia = a->NewIterator(ReadOptions());
  auto ib = b->NewIterator(ReadOptions());
  size_t n = 0;
  for (ia->SeekToFirst(), ib->SeekToFirst(); ia->Valid() && ib->Valid(); ia->Next(), ib->Next(), n++) {
    ASSERT_EQ(ia->key().ToString(), ib->key().ToString());
    ASSERT_EQ(ia->value().ToString(), ib->value().ToString());
  }
  EXPECT_FALSE(ia->Valid());
  EXPECT_FALSE(ib->Valid());
  EXPECT_GT(n, 100u);
}

}  // namespace
}  // namespace lsm

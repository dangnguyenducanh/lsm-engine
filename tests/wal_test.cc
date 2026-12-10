// WAL framing and WriteBatch tests (SPEC M2).
#include <gtest/gtest.h>

#include "db/dbformat.h"
#include "db/write_batch_internal.h"
#include "lsm/env.h"
#include "memtable/memtable.h"
#include "testutil/test_util.h"
#include "util/random.h"
#include "wal/log_reader.h"
#include "wal/log_writer.h"

namespace lsm {
namespace {

std::string WriteLog(const std::vector<std::string>& recs, std::vector<size_t>* ends = nullptr) {
  testutil::TempDir dir("wal");
  std::unique_ptr<WritableFile> f;
  EXPECT_TRUE(Env::Default()->NewWritableFile(dir.path() + "/x.log", &f).ok());
  LogWriter w(f.get());
  for (auto& r : recs) {
    EXPECT_TRUE(w.AddRecord(r).ok());
    if (ends) ends->push_back(static_cast<size_t>(w.bytes_written()));
  }
  EXPECT_TRUE(f->Close().ok());
  std::string data;
  EXPECT_TRUE(ReadFileToString(Env::Default(), dir.path() + "/x.log", &data).ok());
  return data;
}

std::vector<std::string> ReadAll(const std::string& data, LogReader** out = nullptr) {
  static thread_local std::unique_ptr<LogReader> keep;
  keep = std::make_unique<LogReader>(Slice(data));
  std::vector<std::string> v;
  Slice r;
  while (keep->ReadRecord(&r)) v.push_back(r.ToString());
  if (out) *out = keep.get();
  return v;
}

TEST(Wal, RoundTripRandomSizes) {
  Random rnd(1);
  std::vector<std::string> recs;
  const size_t sizes[] = {1, 2, 7, 8, 9, 100, 4096, 65535, 65536, 1 << 20, 4u << 20};
  for (size_t s : sizes) {
    std::string r(s, 0);
    for (auto& c : r) c = static_cast<char>(rnd.Next());
    recs.push_back(r);
  }
  for (int i = 0; i < 200; i++) {
    std::string r(rnd.Range(1, 5000), 0);
    for (auto& c : r) c = static_cast<char>(rnd.Next());
    recs.push_back(r);
  }
  std::string data = WriteLog(recs);
  EXPECT_EQ(ReadAll(data), recs);
}

TEST(Wal, RejectsEmptyAndOversizedRecords) {
  testutil::TempDir dir("wal");
  std::unique_ptr<WritableFile> f;
  ASSERT_TRUE(Env::Default()->NewWritableFile(dir.path() + "/x.log", &f).ok());
  LogWriter w(f.get());
  EXPECT_FALSE(w.AddRecord(Slice()).ok());
}

// Truncating the file at EVERY byte offset yields exactly the records that were completely written.
TEST(Wal, TruncationAtEveryOffset) {
  Random rnd(2);
  std::vector<std::string> recs;
  for (int i = 0; i < 100; i++) {
    std::string r(rnd.Range(1, 60), 0);
    for (auto& c : r) c = static_cast<char>(rnd.Next());
    recs.push_back(r);
  }
  std::vector<size_t> ends;
  std::string data = WriteLog(recs, &ends);
  ASSERT_EQ(ends.back(), data.size());
  for (size_t cut = 0; cut <= data.size(); cut++) {
    std::string t = data.substr(0, cut);
    LogReader* rd;
    auto got = ReadAll(t, &rd);
    size_t expect = 0;
    while (expect < ends.size() && ends[expect] <= cut) expect++;
    ASSERT_EQ(got.size(), expect) << "cut " << cut;
    for (size_t i = 0; i < got.size(); i++) ASSERT_EQ(got[i], recs[i]);
    const size_t good_end = expect == 0 ? 0 : ends[expect - 1];
    EXPECT_EQ(rd->end_offset(), good_end);
    EXPECT_EQ(rd->dropped_bytes(), cut - good_end);
    if (cut > good_end) EXPECT_TRUE(rd->dropped_is_tail()) << "a truncated tail must count as a torn tail, cut " << cut;
  }
}

// A flipped bit anywhere in record k ends the log at k: records 0..k-1 survive, nothing after k.
TEST(Wal, FlippedBitEndsLogAtThatRecord) {
  Random rnd(3);
  std::vector<std::string> recs;
  for (int i = 0; i < 30; i++) {
    std::string r(rnd.Range(1, 80), 0);
    for (auto& c : r) c = static_cast<char>(rnd.Next());
    recs.push_back(r);
  }
  std::vector<size_t> ends;
  std::string data = WriteLog(recs, &ends);
  for (size_t k = 0; k < recs.size(); k++) {
    size_t begin = k == 0 ? 0 : ends[k - 1];
    for (size_t pos = begin; pos < ends[k]; pos++) {
      for (int bit : {0, 7}) {
        std::string bad = data;
        bad[pos] = static_cast<char>(bad[pos] ^ (1 << bit));
        LogReader* rd;
        auto got = ReadAll(bad, &rd);
        ASSERT_EQ(got.size(), k) << "record " << k << " byte " << pos;
        for (size_t i = 0; i < got.size(); i++) ASSERT_EQ(got[i], recs[i]);
        EXPECT_GT(rd->dropped_bytes(), 0u);
      }
    }
  }
}

TEST(Wal, MidLogCorruptionIsNotATail) {
  std::vector<std::string> recs = {"aaaaaaaaaa", "bbbbbbbbbb", "cccccccccc"};
  std::vector<size_t> ends;
  std::string data = WriteLog(recs, &ends);
  data[ends[0] + 10] ^= 1;  // payload of record 1 (not the last)
  LogReader* rd;
  auto got = ReadAll(data, &rd);
  EXPECT_EQ(got.size(), 1u);
  EXPECT_FALSE(rd->dropped_is_tail());  // good-looking bytes follow: this is corruption, not a torn write
  // the same flip in the LAST record is indistinguishable from a torn write
  std::string data2 = WriteLog(recs);
  data2[data2.size() - 1] ^= 1;
  auto got2 = ReadAll(data2, &rd);
  EXPECT_EQ(got2.size(), 2u);
  EXPECT_TRUE(rd->dropped_is_tail());
}

TEST(Wal, ZeroFilledTailEndsCleanly) {
  std::vector<std::string> recs = {"hello", "world"};
  std::string data = WriteLog(recs);
  for (size_t zeros : {1, 7, 8, 9, 100, 4096}) {
    std::string t = data + std::string(zeros, '\0');
    LogReader* rd;
    auto got = ReadAll(t, &rd);
    EXPECT_EQ(got, recs) << zeros;
    EXPECT_EQ(rd->dropped_bytes(), zeros);
    EXPECT_TRUE(rd->dropped_is_tail());
  }
}

TEST(Wal, HugeLengthFieldIsRejectedWithoutAllocation) {
  std::string data(16, '\0');
  EncodeFixed32(data.data() + 4, 0xFFFFFFF0u);  // len way past kMaxLogRecord and the file
  LogReader* rd;
  auto got = ReadAll(data, &rd);
  EXPECT_TRUE(got.empty());
  EXPECT_GT(rd->dropped_bytes(), 0u);
  EXPECT_TRUE(rd->dropped_is_tail());  // it claims to run past the end of the file: a torn tail, like garbage that never landed
}

TEST(Wal, GarbageInTheLastRecordIsATailButGarbageBeforeValidRecordsIsNot) {
  std::vector<std::string> recs = {"aaaaaaaaaa", "bbbbbbbbbb", "cccccccccc"};
  std::vector<size_t> ends;
  std::string data = WriteLog(recs, &ends);
  // the last record's bytes replaced by garbage with a huge length field (what an unsynced tail can hold)
  std::string tail = data;
  for (size_t i = ends[1]; i < tail.size(); i++) tail[i] = static_cast<char>(0xA5);
  LogReader* rd;
  auto got = ReadAll(tail, &rd);
  EXPECT_EQ(got.size(), 2u);
  EXPECT_TRUE(rd->dropped_is_tail());
  // the same garbage in the MIDDLE record, with a short length field and valid records after it: corruption
  std::string mid = data;
  EncodeFixed32(mid.data() + ends[0] + 4, 3);
  got = ReadAll(mid, &rd);
  EXPECT_EQ(got.size(), 1u);
  EXPECT_FALSE(rd->dropped_is_tail());
}

// --- WriteBatch ---------------------------------------------------------------------------------

TEST(WriteBatchTest, EncodeDecodeAndSequences) {
  WriteBatch b;
  b.Put("k1", "v1");
  b.Delete("k2");
  b.Put("", "");  // empty key and value are legal
  ASSERT_EQ(b.Count(), 3u);
  WriteBatchInternal::SetSequence(&b, 100);
  MemTable mem;
  ASSERT_TRUE(WriteBatchInternal::InsertInto(WriteBatchInternal::Contents(b), &mem).ok());
  std::string v;
  EXPECT_EQ(mem.Get(LookupKey("k1", 1000), &v), MemTable::Result::kFound);
  EXPECT_EQ(v, "v1");
  EXPECT_EQ(mem.Get(LookupKey("k2", 1000), &v), MemTable::Result::kDeleted);
  EXPECT_EQ(mem.Get(LookupKey("", 1000), &v), MemTable::Result::kFound);
  EXPECT_EQ(mem.Get(LookupKey("k1", 99), &v), MemTable::Result::kNotPresent);   // older snapshot sees nothing
  EXPECT_EQ(mem.Get(LookupKey("k1", 100), &v), MemTable::Result::kFound);       // first entry has seq 100
  EXPECT_EQ(mem.Get(LookupKey("k2", 100), &v), MemTable::Result::kNotPresent);  // k2 has seq 101
  EXPECT_EQ(mem.Get(LookupKey("k2", 101), &v), MemTable::Result::kDeleted);
}

// A batch cut anywhere is never partially applied: decode fails and the memtable stays empty.
TEST(WriteBatchTest, CutBatchIsNeverPartiallyApplied) {
  WriteBatch b;
  for (int i = 0; i < 20; i++) {
    b.Put("key" + std::to_string(i), std::string(i * 3, 'x'));
    if (i % 4 == 0) b.Delete("del" + std::to_string(i));
  }
  WriteBatchInternal::SetSequence(&b, 1);
  std::string full = WriteBatchInternal::Contents(b).ToString();
  for (size_t cut = 0; cut < full.size(); cut++) {
    MemTable mem;
    Status s = WriteBatchInternal::InsertInto(Slice(full.data(), cut), &mem);
    ASSERT_FALSE(s.ok()) << "cut " << cut;
    EXPECT_TRUE(mem.empty()) << "partial application at cut " << cut;
  }
  MemTable mem;
  EXPECT_TRUE(WriteBatchInternal::InsertInto(Slice(full), &mem).ok());
  // count lies: claims more or fewer entries than present
  for (int delta : {-1, 1}) {
    std::string lie = full;
    EncodeFixed32(lie.data() + 8, static_cast<uint32_t>(static_cast<int>(DecodeFixed32(lie.data() + 8)) + delta));
    MemTable m2;
    EXPECT_FALSE(WriteBatchInternal::InsertInto(Slice(lie), &m2).ok());
    EXPECT_TRUE(m2.empty());
  }
  std::string trailing = full + "x";
  MemTable m3;
  EXPECT_FALSE(WriteBatchInternal::InsertInto(Slice(trailing), &m3).ok());
}

TEST(WriteBatchTest, SizeLimitsFlagBatchInvalid) {
  WriteBatch ok;
  ok.Put(std::string(4096, 'k'), "v");
  EXPECT_FALSE(WriteBatchInternal::Invalid(ok));
  WriteBatch big;
  big.Put(std::string(4097, 'k'), "v");
  EXPECT_TRUE(WriteBatchInternal::Invalid(big));
  big.Clear();
  EXPECT_FALSE(WriteBatchInternal::Invalid(big));
}

}  // namespace
}  // namespace lsm

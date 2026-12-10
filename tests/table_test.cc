// SSTable builder/reader tests: round trip, corruption detection, golden bytes (SPEC M3).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <map>

#include "cache/lru_cache.h"
#include "cache/table_cache.h"
#include "db/dbformat.h"
#include "table/table_builder.h"
#include "table/table_reader.h"
#include "testutil/test_util.h"
#include "util/random.h"

// Hand-decoded byte by byte in docs/FORMAT.md and re-parsed by scripts/parse_sst.py (independent parser).
#define LSM_GOLDEN_HEX "000d036170706c65010500000000000072656406070502000000000000677265656e000e0062616e616e610004000000000000000e0463686572727901030000000000006461726b0012016368657272792d70696501010000000000007800000000220000004800000003000000005224ddc8d91f86a341a10024070098cb64930012026368657272792d7069650101000000000000006e0000000001000000007946e4047300000000000000090000000000000081000000000000001f00000000000000050000000000000001000000468132b501005453534d534c"

namespace lsm {
namespace {

struct Entry {
  std::string user_key;
  uint64_t seq;
  ValueType type;
  std::string value;
  std::string ikey() const {
    std::string k;
    AppendInternalKey(&k, user_key, seq, type);
    return k;
  }
};

// Sorted internal-key order: user key asc, seq desc.
void SortEntries(std::vector<Entry>* e) {
  std::sort(e->begin(), e->end(), [](const Entry& a, const Entry& b) {
    return InternalKeyCompare(a.ikey(), b.ikey()) < 0;
  });
}

uint64_t WriteTable(const std::string& path, const std::vector<Entry>& entries, const TableOptions& to) {
  std::unique_ptr<WritableFile> f;
  EXPECT_TRUE(Env::Default()->NewWritableFile(path, &f).ok());
  TableBuilder tb(to, f.get());
  for (auto& e : entries) tb.Add(e.ikey(), e.value);
  EXPECT_TRUE(tb.Finish().ok());
  EXPECT_EQ(tb.NumEntries(), entries.size());
  EXPECT_TRUE(f->Sync().ok());
  EXPECT_TRUE(f->Close().ok());
  uint64_t size = 0;
  EXPECT_TRUE(Env::Default()->GetFileSize(path, &size).ok());
  EXPECT_EQ(tb.FileSize(), size);
  return size;
}

Status OpenTable(const std::string& path, uint64_t size, BlockCache* cache, Stats* stats, std::shared_ptr<TableReader>* out) {
  std::unique_ptr<RandomAccessFile> f;
  Status s = Env::Default()->NewRandomAccessFile(path, &f);
  if (!s.ok()) return s;
  static std::atomic<uint64_t> next_number{1};  // distinct block-cache keys per opened file
  return TableReader::Open(std::move(f), size, next_number++, cache, stats, out);
}

std::vector<Entry> RandomEntries(uint64_t seed, size_t n_keys, bool tombstones) {
  Random r(seed);
  std::vector<Entry> v;
  uint64_t seq = 1;
  for (size_t i = 0; i < n_keys; i++) {
    std::string k = testutil::Key(i * 3);
    int versions = 1 + static_cast<int>(r.Uniform(3));
    for (int j = 0; j < versions; j++) {
      bool del = tombstones && r.OneIn(4);
      v.push_back({k, seq++, del ? kTypeDeletion : kTypeValue, del ? "" : std::string(r.Uniform(120), static_cast<char>('a' + r.Uniform(26)))});
    }
  }
  SortEntries(&v);
  return v;
}

TEST(TableTest, RoundTripHundredThousandEntriesIncludingTombstones) {
  testutil::TempDir dir("table");
  const std::string path = dir.path() + "/t.sst";
  auto entries = RandomEntries(1, 45000, true);
  ASSERT_GT(entries.size(), 80000u);
  TableOptions to;
  uint64_t size = WriteTable(path, entries, to);
  BlockCache cache(1 << 20);
  Stats stats;
  std::shared_ptr<TableReader> t;
  ASSERT_TRUE(OpenTable(path, size, &cache, &stats, &t).ok());
  EXPECT_EQ(t->num_entries(), entries.size());
  EXPECT_TRUE(t->VerifyAll().ok());

  // Full scan equals the input.
  auto it = t->NewIterator(ReadOptions());
  size_t i = 0;
  for (it->SeekToFirst(); it->Valid(); it->Next(), i++) {
    ASSERT_EQ(it->key().ToString(), entries[i].ikey());
    ASSERT_EQ(it->value().ToString(), entries[i].value);
  }
  ASSERT_EQ(i, entries.size());
  ASSERT_TRUE(it->status().ok());

  // Seek to random internal keys.
  Random r(9);
  for (int q = 0; q < 3000; q++) {
    std::string target = testutil::Key(r.Uniform(45000 * 3 + 5));
    LookupKey lk(target, r.Range(1, entries.size()));
    it->Seek(lk.internal_key());
    auto lb = std::lower_bound(entries.begin(), entries.end(), lk.internal_key().ToString(),
                               [](const Entry& e, const std::string& k) { return InternalKeyCompare(e.ikey(), k) < 0; });
    if (lb == entries.end()) ASSERT_FALSE(it->Valid());
    else {
      ASSERT_TRUE(it->Valid());
      ASSERT_EQ(it->key().ToString(), lb->ikey());
    }
  }

  // Point gets at snapshot = max: newest version per user key (value, tombstone, or absent).
  std::map<std::string, const Entry*> newest;
  for (auto& e : entries) if (!newest.count(e.user_key) || e.seq > newest[e.user_key]->seq) newest[e.user_key] = &e;
  for (int q = 0; q < 20000; q++) {
    std::string k = testutil::Key(r.Uniform(45000 * 3 + 5));
    LookupKey lk(k, kMaxSequence);
    TableReader::GetResult res;
    std::string v;
    ASSERT_TRUE(t->Get(ReadOptions(), lk, &res, &v).ok());
    auto m = newest.find(k);
    if (m == newest.end()) EXPECT_EQ(res, TableReader::GetResult::kNotInFile);
    else if (m->second->type == kTypeDeletion) EXPECT_EQ(res, TableReader::GetResult::kDeleted);
    else {
      ASSERT_EQ(res, TableReader::GetResult::kFound);
      EXPECT_EQ(v, m->second->value);
    }
  }
  // Older snapshots see older versions.
  std::map<std::string, std::vector<const Entry*>> by_key;
  for (auto& e : entries) by_key[e.user_key].push_back(&e);
  int checked = 0;
  for (auto& [k, vs] : by_key) {
    if (vs.size() < 2 || checked++ > 2000) continue;
    for (const Entry* e : vs) {  // e is the newest version visible at snapshot e->seq
      TableReader::GetResult res;
      std::string v;
      ASSERT_TRUE(t->Get(ReadOptions(), LookupKey(k, e->seq), &res, &v).ok());
      if (e->type == kTypeDeletion) ASSERT_EQ(res, TableReader::GetResult::kDeleted);
      else {
        ASSERT_EQ(res, TableReader::GetResult::kFound);
        ASSERT_EQ(v, e->value);
      }
    }
  }
  // Bloom: present keys were never rejected; most absent probes did not touch a data block.
  EXPECT_GT(stats.bloom_negatives.load(), 0u);
  EXPECT_LT(stats.bloom_false_positives.load(), stats.bloom_checks.load() / 20);
  EXPECT_GT(stats.block_cache_hits.load(), 0u);
}

TEST(TableTest, EdgeCases) {
  testutil::TempDir dir("table");
  BlockCache cache(1 << 20);
  for (int bloom : {0, 10}) {
    TableOptions to;
    to.bloom_bits_per_key = bloom;
    struct Case { const char* name; std::vector<Entry> e; };
    std::vector<Case> cases = {
        {"empty table", {}},
        {"one entry", {{"k", 1, kTypeValue, "v"}}},
        {"empty key, empty value", {{"", 1, kTypeValue, ""}}},
        {"only a tombstone", {{"gone", 5, kTypeDeletion, ""}}},
        {"big value", {{"big", 1, kTypeValue, std::string(1 << 20, 'x')}}},
        {"long key", {{std::string(4096, 'k'), 1, kTypeValue, "v"}}},
    };
    for (auto& c : cases) {
      SortEntries(&c.e);
      const std::string path = dir.path() + "/e.sst";
      uint64_t size = WriteTable(path, c.e, to);
      std::shared_ptr<TableReader> t;
      ASSERT_TRUE(OpenTable(path, size, &cache, nullptr, &t).ok()) << c.name;
      ASSERT_TRUE(t->VerifyAll().ok()) << c.name;
      auto it = t->NewIterator(ReadOptions());
      size_t i = 0;
      for (it->SeekToFirst(); it->Valid(); it->Next(), i++) {
        ASSERT_EQ(it->key().ToString(), c.e[i].ikey());
        ASSERT_EQ(it->value().ToString(), c.e[i].value);
      }
      EXPECT_EQ(i, c.e.size()) << c.name;
      for (auto& e : c.e) {
        TableReader::GetResult res;
        std::string v;
        ASSERT_TRUE(t->Get(ReadOptions(), LookupKey(e.user_key, kMaxSequence), &res, &v).ok());
        EXPECT_EQ(res, e.type == kTypeValue ? TableReader::GetResult::kFound : TableReader::GetResult::kDeleted) << c.name;
        if (e.type == kTypeValue) EXPECT_EQ(v, e.value);
      }
    }
  }
}

// Flip every single byte of the footer, the index block and the filter block: Open must refuse.
TEST(TableTest, OpenRejectsEverySingleByteFlipInFooterIndexAndFilter) {
  testutil::TempDir dir("table");
  const std::string path = dir.path() + "/t.sst";
  auto entries = RandomEntries(3, 60, true);
  TableOptions to;
  to.block_size = 256;  // several data blocks, so the index has several entries
  uint64_t size = WriteTable(path, entries, to);
  std::string good;
  ASSERT_TRUE(ReadFileToString(Env::Default(), path, &good).ok());
  ASSERT_EQ(good.size(), size);
  const uint64_t filter_off = DecodeFixed64(good.data() + size - 56), filter_size = DecodeFixed64(good.data() + size - 48);
  const uint64_t index_off = DecodeFixed64(good.data() + size - 40), index_size = DecodeFixed64(good.data() + size - 32);
  ASSERT_GT(filter_size, 0u);
  struct Range { uint64_t lo, hi; const char* name; } ranges[] = {
      {size - 56, size, "footer"},
      {index_off, index_off + index_size + kBlockTrailerSize, "index block + trailer"},
      {filter_off, filter_off + filter_size + kBlockTrailerSize, "filter block + trailer"}};
  for (auto& rg : ranges) {
    for (uint64_t pos = rg.lo; pos < rg.hi; pos++) {
      std::string bad = good;
      bad[pos] = static_cast<char>(bad[pos] ^ 0x01);
      const std::string bp = dir.path() + "/bad.sst";
      {
        std::unique_ptr<WritableFile> f;
        ASSERT_TRUE(Env::Default()->NewWritableFile(bp, &f).ok());
        ASSERT_TRUE(f->Append(bad).ok());
        ASSERT_TRUE(f->Close().ok());
      }
      std::shared_ptr<TableReader> t;
      Status s = OpenTable(bp, size, nullptr, nullptr, &t);
      ASSERT_FALSE(s.ok()) << rg.name << " byte " << pos << " flipped but Open accepted the file";
    }
  }
  // Truncation anywhere is refused too.
  for (uint64_t cut : {uint64_t{0}, uint64_t{10}, size - 56, size - 1}) {
    std::string bp = dir.path() + "/cut.sst";
    std::unique_ptr<WritableFile> f;
    ASSERT_TRUE(Env::Default()->NewWritableFile(bp, &f).ok());
    ASSERT_TRUE(f->Append(Slice(good.data(), cut)).ok());
    ASSERT_TRUE(f->Close().ok());
    std::shared_ptr<TableReader> t;
    EXPECT_FALSE(OpenTable(bp, cut, nullptr, nullptr, &t).ok()) << cut;
  }
}

TEST(TableTest, FlippedDataBlockByteIsCorruptionWithVerifyChecksums) {
  testutil::TempDir dir("table");
  const std::string path = dir.path() + "/t.sst";
  auto entries = RandomEntries(4, 200, false);
  TableOptions to;
  to.block_size = 512;
  uint64_t size = WriteTable(path, entries, to);
  std::string good;
  ASSERT_TRUE(ReadFileToString(Env::Default(), path, &good).ok());
  const uint64_t filter_off = DecodeFixed64(good.data() + size - 56);
  ASSERT_GT(filter_off, 100u);
  Random r(5);
  for (int trial = 0; trial < 200; trial++) {
    uint64_t pos = r.Uniform(filter_off);  // anywhere in the data blocks (payload or trailer)
    std::string bad = good;
    bad[pos] = static_cast<char>(bad[pos] ^ (1 << r.Uniform(8)));
    const std::string bp = dir.path() + "/bad.sst";
    {
      std::unique_ptr<WritableFile> f;
      ASSERT_TRUE(Env::Default()->NewWritableFile(bp, &f).ok());
      ASSERT_TRUE(f->Append(bad).ok());
      ASSERT_TRUE(f->Close().ok());
    }
    std::shared_ptr<TableReader> t;
    ASSERT_TRUE(OpenTable(bp, size, nullptr, nullptr, &t).ok());  // data blocks are not read at Open
    ReadOptions ro;
    ro.verify_checksums = true;
    auto it = t->NewIterator(ro);
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
    }
    EXPECT_TRUE(it->status().IsCorruption()) << "flip at " << pos << " went unnoticed";
    EXPECT_TRUE(t->VerifyAll().IsCorruption());
  }
}

// ---- golden bytes -------------------------------------------------------------------------------

std::string Hex(const std::string& s) {
  static const char* d = "0123456789abcdef";
  std::string out;
  for (unsigned char c : s) {
    out.push_back(d[c >> 4]);
    out.push_back(d[c & 15]);
  }
  return out;
}

// The fixed table documented byte for byte in docs/FORMAT.md section "Worked example".
TEST(TableTest, GoldenFiveEntryTable) {
  testutil::TempDir dir("table");
  const std::string path = dir.path() + "/golden.sst";
  std::vector<Entry> e = {
      {"apple", 5, kTypeValue, "red"},   {"apple", 2, kTypeValue, "green"}, {"banana", 4, kTypeDeletion, ""},
      {"cherry", 3, kTypeValue, "dark"}, {"cherry-pie", 1, kTypeValue, "x"},
  };
  SortEntries(&e);
  TableOptions to;
  to.block_size = 4096;
  to.restart_interval = 2;  // small so the example shows a restart in the middle of the block
  to.bloom_bits_per_key = 10;
  WriteTable(path, e, to);
  std::string bytes;
  ASSERT_TRUE(ReadFileToString(Env::Default(), path, &bytes).ok());
  const std::string kGolden = LSM_GOLDEN_HEX;  // defined below
  EXPECT_EQ(Hex(bytes), kGolden) << "if this changes on purpose, update docs/FORMAT.md and LSM_GOLDEN_HEX together";

  // The hex dump printed in docs/FORMAT.md section 7.1 must be these very bytes.
  std::string md;
  ASSERT_TRUE(ReadFileToString(Env::Default(), std::string(LSM_SOURCE_DIR) + "/docs/FORMAT.md", &md).ok());
  const std::string marker = "221 bytes:\n\n```\n";
  size_t a = md.find(marker);
  ASSERT_NE(a, std::string::npos) << "FORMAT.md lost its worked example";
  a += marker.size();
  std::string doc_hex;
  for (size_t i = a; i < md.size() && md.compare(i, 3, "```") != 0; i++)
    if (md[i] != '\n' && md[i] != ' ') doc_hex.push_back(md[i]);
  EXPECT_EQ(doc_hex, Hex(bytes));
}

}  // namespace
}  // namespace lsm

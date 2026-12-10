// Block builder/reader and Bloom filter tests (SPEC M3).
#include <gtest/gtest.h>

#include <algorithm>
#include <set>

#include "db/dbformat.h"
#include "table/block.h"
#include "table/block_builder.h"
#include "table/bloom.h"
#include "util/random.h"

namespace lsm {
namespace {

std::string RandKey(Random& r, size_t max_len) {
  // Few distinct bytes + short length: many shared prefixes, empty and prefix-of-another keys.
  std::string k(r.Uniform(max_len + 1), 0);
  for (auto& c : k) c = static_cast<char>('a' + r.Uniform(3));
  return k;
}

TEST(BlockTest, SeekAndIterateMatchSortedVector) {
  for (int interval : {1, 2, 16}) {
    for (int trial = 0; trial < 30; trial++) {
      Random r(static_cast<uint64_t>(interval * 1000 + trial));
      std::set<std::string> keys;
      size_t n = r.Uniform(200);
      while (keys.size() < n) keys.insert(RandKey(r, 12));
      std::vector<std::pair<std::string, std::string>> kv;
      for (auto& k : keys) kv.emplace_back(k, std::string(r.Uniform(30), static_cast<char>('A' + r.Uniform(26))));
      BlockBuilder bb(interval);
      for (auto& [k, v] : kv) bb.Add(k, v);
      std::shared_ptr<const Block> block;
      ASSERT_TRUE(Block::Create(bb.Finish().ToString(), &block).ok());
      auto it = block->NewIterator(BytewiseCompare);
      size_t i = 0;
      for (it->SeekToFirst(); it->Valid(); it->Next(), i++) {
        ASSERT_LT(i, kv.size());
        ASSERT_EQ(it->key().ToString(), kv[i].first);
        ASSERT_EQ(it->value().ToString(), kv[i].second);
      }
      ASSERT_EQ(i, kv.size());
      ASSERT_TRUE(it->status().ok());
      for (int q = 0; q < 200; q++) {
        std::string t = RandKey(r, 13);
        it->Seek(t);
        auto lb = std::lower_bound(kv.begin(), kv.end(), t, [](auto& e, const std::string& s) { return e.first < s; });
        if (lb == kv.end()) ASSERT_FALSE(it->Valid());
        else {
          ASSERT_TRUE(it->Valid()) << "interval " << interval;
          ASSERT_EQ(it->key().ToString(), lb->first);
          // Next after a seek continues in order
          if (++lb != kv.end()) {
            it->Next();
            ASSERT_TRUE(it->Valid());
            ASSERT_EQ(it->key().ToString(), lb->first);
          }
        }
      }
    }
  }
}

TEST(BlockTest, RestartIntervalShapesTheEncoding) {
  BlockBuilder a(1), b(16);
  for (int i = 0; i < 64; i++) {
    std::string k = "prefix-prefix-" + std::to_string(1000 + i);
    a.Add(k, "v");
    b.Add(k, "v");
  }
  EXPECT_GT(a.Finish().size(), b.Finish().size());  // more restarts => less prefix compression
}

TEST(BlockTest, MalformedBlocksAreCorruptionNotCrashes) {
  std::shared_ptr<const Block> block;
  EXPECT_TRUE(Block::Create("", &block).IsCorruption());
  EXPECT_TRUE(Block::Create("abc", &block).IsCorruption());
  std::string zero_restarts(4, '\0');
  EXPECT_TRUE(Block::Create(zero_restarts, &block).IsCorruption());
  std::string huge(4, '\xff');
  EXPECT_TRUE(Block::Create(huge, &block).IsCorruption());
  // restart offset beyond the entries area
  std::string bad_off;
  PutFixed32(&bad_off, 99);  // restart[0] = 99
  PutFixed32(&bad_off, 1);   // num_restarts
  EXPECT_TRUE(Block::Create(bad_off, &block).IsCorruption());

  // Random single-byte mutations of a valid block: iterating must never read out of bounds (ASan checks)
  // and any damage must surface as an iterator error or still-sorted garbage, never a crash.
  BlockBuilder bb(4);
  for (int i = 0; i < 40; i++) bb.Add("key" + std::to_string(100 + i), "value" + std::to_string(i));
  std::string good = bb.Finish().ToString();
  for (size_t pos = 0; pos < good.size(); pos++) {
    for (int bit = 0; bit < 8; bit++) {
      std::string m = good;
      m[pos] = static_cast<char>(m[pos] ^ (1 << bit));
      if (!Block::Create(m, &block).ok()) continue;
      auto it = block->NewIterator(BytewiseCompare);
      int steps = 0;
      for (it->SeekToFirst(); it->Valid() && steps < 1000; it->Next()) steps++;
      it->Seek("key120");
      it->Seek("");
    }
  }
}

// ---- Bloom ---------------------------------------------------------------------------------------

std::string BloomFor(int bits_per_key, size_t n, uint64_t seed) {
  BloomBuilder b(bits_per_key);
  for (size_t i = 0; i < n; i++) b.AddKey("present-" + std::to_string(seed) + "-" + std::to_string(i));
  return b.Finish();
}

double Fpr(const std::string& filter, size_t probes) {
  size_t fp = 0;
  for (size_t i = 0; i < probes; i++)
    if (BloomMayContain(filter, "absent-" + std::to_string(i))) fp++;
  return static_cast<double>(fp) / static_cast<double>(probes);
}

TEST(BloomTest, NoFalseNegatives) {
  for (int bits : {1, 4, 10, 16}) {
    for (size_t n : {0u, 1u, 7u, 1000u}) {
      std::string f = BloomFor(bits, n, 1);
      for (size_t i = 0; i < n; i++) ASSERT_TRUE(BloomMayContain(f, "present-1-" + std::to_string(i))) << bits << " " << i;
    }
  }
}

TEST(BloomTest, FalsePositiveRateMatchesTheory) {
  // theory (1 - e^(-k n/m))^k: 10 bits/key k=7 -> 0.82%; 5 bits k=3 -> 9.2%; 16 bits k=11 -> 0.046%
  constexpr size_t kN = 100000, kProbes = 1000000;
  struct Case { int bits; double lo, hi; } cases[] = {{10, 0.005, 0.013}, {5, 0.07, 0.115}, {16, 0.0001, 0.0010}};
  for (auto& c : cases) {
    std::string f = BloomFor(c.bits, kN, 2);
    double fpr = Fpr(f, kProbes);
    EXPECT_GE(fpr, c.lo) << "bits/key " << c.bits;
    EXPECT_LE(fpr, c.hi) << "bits/key " << c.bits;
    std::printf("  bloom %2d bits/key k=%d: measured FPR %.4f%%\n", c.bits, BloomNumProbes(c.bits), fpr * 100);
  }
  EXPECT_EQ(BloomNumProbes(10), 7);
  EXPECT_EQ(BloomNumProbes(5), 3);
  EXPECT_EQ(BloomNumProbes(16), 11);
}

TEST(BloomTest, MalformedFilterNeverSaysAbsentWrongly) {
  EXPECT_TRUE(BloomMayContain("", "x"));
  EXPECT_TRUE(BloomMayContain("a", "x"));
  std::string f(9, '\0');
  f.back() = 99;  // k out of range
  EXPECT_TRUE(BloomMayContain(f, "x"));
}

TEST(BloomTest, FilterSizeFollowsSpec) {
  EXPECT_EQ(BloomFor(10, 0, 1).size(), 8u + 1);              // minimum 64 bits
  EXPECT_EQ(BloomFor(10, 1000, 1).size(), 1250u + 1);        // 10000 bits
}

}  // namespace
}  // namespace lsm

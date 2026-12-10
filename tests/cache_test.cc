// Sharded LRU cache tests (SPEC M3): capacity, LRU order, shared_ptr lifetime, concurrency (TSan).
#include <gtest/gtest.h>

#include <atomic>
#include <thread>

#include "cache/lru_cache.h"
#include "util/random.h"

namespace lsm {
namespace {

using Cache = LruCache<std::string>;

std::shared_ptr<std::string> V(const std::string& s) { return std::make_shared<std::string>(s); }

TEST(LruCacheTest, HitMissAndReplace) {
  Cache c(1 << 20);
  EXPECT_EQ(c.Lookup(1, 2), nullptr);
  c.Insert(1, 2, V("a"), 10);
  ASSERT_NE(c.Lookup(1, 2), nullptr);
  EXPECT_EQ(*c.Lookup(1, 2), "a");
  EXPECT_EQ(c.Lookup(2, 1), nullptr);  // key is the ordered pair
  c.Insert(1, 2, V("b"), 20);
  EXPECT_EQ(*c.Lookup(1, 2), "b");
  EXPECT_EQ(c.TotalCharge(), 20u);  // replacement does not double count
  c.Erase(1, 2);
  EXPECT_EQ(c.Lookup(1, 2), nullptr);
  EXPECT_EQ(c.TotalCharge(), 0u);
}

TEST(LruCacheTest, CapacityIsRespectedPerShard) {
  const size_t cap = 16 * 1000;
  Cache c(cap);
  Random r(1);
  for (int i = 0; i < 20000; i++) {
    c.Insert(r.Next(), r.Next(), V("x"), 1 + r.Uniform(100));
    ASSERT_LE(c.TotalCharge(), cap) << i;  // per-shard cap = cap/16, so the total never exceeds cap
  }
  EXPECT_GT(c.TotalCharge(), cap / 2);  // and the cache is actually used, not trivially empty
}

// Within one shard, the least recently used entry goes first. Find keys landing in the same shard
// by probing, then check eviction order.
TEST(LruCacheTest, EvictsLeastRecentlyUsedFirst) {
  Cache c(16 * 3);  // 3 charge units per shard
  // pick 4 keys in one shard: insert 1-charge entries and see which collide by eviction behaviour
  std::vector<uint64_t> same;
  Cache probe(16 * 1);  // 1 unit per shard: a second key in the same shard evicts the first
  for (uint64_t k = 0; same.size() < 4 && k < 100000; k++) {
    if (same.empty()) {
      same.push_back(k);
      probe.Insert(k, 0, V("p"), 1);
      continue;
    }
    probe.Insert(k, 0, V("p"), 1);
    if (probe.Lookup(same[0], 0) == nullptr) {  // k evicted the anchor => same shard
      same.push_back(k);
      probe.Insert(same[0], 0, V("p"), 1);  // restore the anchor, evicting k again
    }
  }
  ASSERT_EQ(same.size(), 4u);
  c.Insert(same[0], 0, V("0"), 1);
  c.Insert(same[1], 0, V("1"), 1);
  c.Insert(same[2], 0, V("2"), 1);
  ASSERT_NE(c.Lookup(same[0], 0), nullptr);  // touch 0: order is now 1 (coldest), 2, 0
  c.Insert(same[3], 0, V("3"), 1);           // over capacity: evict 1
  EXPECT_EQ(c.Lookup(same[1], 0), nullptr);
  EXPECT_NE(c.Lookup(same[0], 0), nullptr);
  EXPECT_NE(c.Lookup(same[2], 0), nullptr);
  EXPECT_NE(c.Lookup(same[3], 0), nullptr);
}

TEST(LruCacheTest, EvictedValueStaysAliveForHolders) {
  Cache c(16);
  auto held = V("held");
  c.Insert(5, 5, held, 1);
  auto got = c.Lookup(5, 5);
  ASSERT_NE(got, nullptr);
  for (uint64_t i = 0; i < 1000; i++) c.Insert(i, 99, V("filler"), 1);  // evicts everything
  EXPECT_EQ(*got, "held");  // still valid: shared ownership
}

TEST(LruCacheTest, OversizedEntryIsNotKept) {
  Cache c(16 * 10);
  c.Insert(1, 1, V("big"), 100);  // larger than the shard capacity of 10
  EXPECT_EQ(c.Lookup(1, 1), nullptr);
  EXPECT_EQ(c.TotalCharge(), 0u);
}

TEST(LruCacheTest, ConcurrentGetInsert) {
  Cache c(16 * 5000);
  std::atomic<int> bad{0};
  std::vector<std::thread> th;
  for (int t = 0; t < 4; t++)
    th.emplace_back([&, t] {
      Random r(static_cast<uint64_t>(t) + 1);
      for (int i = 0; i < 50000; i++) {
        uint64_t k = r.Uniform(2000);
        if (auto v = c.Lookup(k, 7)) {
          if (*v != std::to_string(k)) bad++;
        } else {
          c.Insert(k, 7, V(std::to_string(k)), 10);
        }
      }
    });
  for (auto& x : th) x.join();
  EXPECT_EQ(bad.load(), 0);
  EXPECT_LE(c.TotalCharge(), 16u * 5000);
}

}  // namespace
}  // namespace lsm

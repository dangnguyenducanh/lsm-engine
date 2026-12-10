// Skip list and memtable tests, including one writer + four readers (meaningful under TSan).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <set>
#include <thread>
#include <tuple>

#include "memtable/memtable.h"
#include "memtable/skiplist.h"
#include "util/random.h"

namespace lsm {
namespace {

struct U64Cmp {
  int operator()(const char* a, const char* b) const {
    uint64_t x = DecodeFixed64(a), y = DecodeFixed64(b);
    return x < y ? -1 : (x > y ? 1 : 0);
  }
};
using List = SkipList<U64Cmp>;

void Ins(List* l, uint64_t k) {
  char b[8];
  EncodeFixed64(b, k);
  l->Insert(b, 8);
}

TEST(SkipListTest, OrderingAndSeek) {
  Arena arena;
  List list(U64Cmp(), &arena);
  Random r(1);
  std::set<uint64_t> model;
  for (int i = 0; i < 5000; i++) {
    uint64_t k = r.Uniform(100000);
    if (model.insert(k).second) Ins(&list, k);
  }
  List::Iterator it(&list);
  it.SeekToFirst();
  for (uint64_t k : model) {
    ASSERT_TRUE(it.Valid());
    ASSERT_EQ(DecodeFixed64(it.entry()), k);
    it.Next();
  }
  EXPECT_FALSE(it.Valid());
  for (int i = 0; i < 2000; i++) {
    uint64_t t = r.Uniform(100100);
    char b[8];
    EncodeFixed64(b, t);
    it.Seek(b);
    auto m = model.lower_bound(t);
    if (m == model.end()) EXPECT_FALSE(it.Valid());
    else {
      ASSERT_TRUE(it.Valid());
      EXPECT_EQ(DecodeFixed64(it.entry()), *m);
    }
  }
}

TEST(SkipListTest, EmptyList) {
  Arena arena;
  List list(U64Cmp(), &arena);
  List::Iterator it(&list);
  it.SeekToFirst();
  EXPECT_FALSE(it.Valid());
  char b[8] = {};
  it.Seek(b);
  EXPECT_FALSE(it.Valid());
}

// One writer inserts increasing-then-random keys while four readers scan and seek. Readers check
// (a) every scan is strictly ascending and (b) every key published before the scan began is present.
TEST(SkipListTest, ConcurrentReadersWithOneWriter) {
  Arena arena;
  List list(U64Cmp(), &arena);
  std::atomic<uint64_t> published{0};  // keys 1..published are inserted (release/acquire pairs with the list)
  std::atomic<bool> stop{false};
  std::atomic<int> failures{0};
  constexpr uint64_t kN = 20000;

  std::vector<std::thread> readers;
  for (int t = 0; t < 4; t++) {
    readers.emplace_back([&, t] {
      Random r(100 + static_cast<uint64_t>(t));
      while (!stop.load()) {
        uint64_t floor = published.load(std::memory_order_acquire);
        List::Iterator it(&list);
        it.SeekToFirst();
        uint64_t prev = 0, count = 0;
        while (it.Valid()) {
          uint64_t k = DecodeFixed64(it.entry());
          if (k <= prev) failures++;
          prev = k;
          count++;
          it.Next();
        }
        if (count < floor) failures++;  // a published key went missing
        // Hammer the most recently published keys: reading a node right after the writer linked it is
        // the interleaving where a missing release/acquire pair would show up (as a TSan race).
        for (int rep = 0; rep < 200 && floor > 0; rep++) {
          floor = published.load(std::memory_order_acquire);
          uint64_t target = r.Range(floor > 40 ? floor - 40 : 1, floor);
          char b[8];
          EncodeFixed64(b, target);
          it.Seek(b);
          if (!it.Valid() || DecodeFixed64(it.entry()) != target) failures++;
          // Walk past the published floor into nodes the writer has linked but not yet announced:
          // reading their bytes is only safe because of the list's own release/acquire links.
          uint64_t prev = target;
          for (int j = 0; j < 12 && it.Valid(); j++) {
            uint64_t k = DecodeFixed64(it.entry());
            if (k < prev) failures++;
            prev = k;
            it.Next();
          }
        }
        if (floor > 0) {
          uint64_t target = r.Range(1, floor);
          char b[8];
          EncodeFixed64(b, target);
          it.Seek(b);
          if (!it.Valid() || DecodeFixed64(it.entry()) != target) failures++;
        }
      }
    });
  }
  for (uint64_t k = 1; k <= kN; k++) {
    Ins(&list, k);
    if (k % 8 == 0) published.store(k, std::memory_order_release);  // announce in steps: a window of linked-but-unannounced nodes
    if (k % 16 == 0) std::this_thread::yield();  // let readers interleave with the writer
  }
  stop = true;
  for (auto& th : readers) th.join();
  EXPECT_EQ(failures.load(), 0);
}

TEST(MemTableTest, NewestVersionWinsAndSnapshots) {
  MemTable m;
  m.Add(1, kTypeValue, "a", "v1");
  m.Add(2, kTypeValue, "a", "v2");
  m.Add(3, kTypeDeletion, "a", "");
  m.Add(4, kTypeValue, "a", "v4");
  m.Add(5, kTypeValue, "b", "bb");
  std::string v;
  EXPECT_EQ(m.Get(LookupKey("a", 10), &v), MemTable::Result::kFound);
  EXPECT_EQ(v, "v4");
  EXPECT_EQ(m.Get(LookupKey("a", 3), &v), MemTable::Result::kDeleted);
  EXPECT_EQ(m.Get(LookupKey("a", 2), &v), MemTable::Result::kFound);
  EXPECT_EQ(v, "v2");
  EXPECT_EQ(m.Get(LookupKey("a", 0), &v), MemTable::Result::kNotPresent);
  EXPECT_EQ(m.Get(LookupKey("c", 10), &v), MemTable::Result::kNotPresent);
  // "a" must not match "ab" or "" (prefix keys are different user keys)
  m.Add(6, kTypeValue, "ab", "x");
  EXPECT_EQ(m.Get(LookupKey("a", 10), &v), MemTable::Result::kFound);
  EXPECT_EQ(v, "v4");
}

TEST(MemTableTest, IteratorOrderIsUserKeyThenNewestFirst) {
  MemTable m;
  Random r(5);
  std::vector<std::tuple<std::string, uint64_t>> ents;
  for (uint64_t seq = 1; seq <= 500; seq++) {
    std::string k = "k" + std::to_string(r.Uniform(30));
    m.Add(seq, seq % 7 == 0 ? kTypeDeletion : kTypeValue, k, "v" + std::to_string(seq));
    ents.emplace_back(k, seq);
  }
  std::sort(ents.begin(), ents.end(), [](auto& a, auto& b) {
    if (std::get<0>(a) != std::get<0>(b)) return std::get<0>(a) < std::get<0>(b);
    return std::get<1>(a) > std::get<1>(b);
  });
  auto it = m.NewIterator();
  size_t i = 0;
  for (it->SeekToFirst(); it->Valid(); it->Next(), i++) {
    ParsedInternalKey p;
    ASSERT_TRUE(ParseInternalKey(it->key(), &p));
    ASSERT_EQ(p.user_key.ToString(), std::get<0>(ents[i]));
    ASSERT_EQ(p.seq, std::get<1>(ents[i]));
  }
  EXPECT_EQ(i, ents.size());
  // Seek to (k5, snapshot 250): first entry for k5 with seq <= 250
  LookupKey lk("k5", 250);
  it->Seek(lk.internal_key());
  ASSERT_TRUE(it->Valid());
  ParsedInternalKey p;
  ASSERT_TRUE(ParseInternalKey(it->key(), &p));
  EXPECT_EQ(p.user_key.ToString(), "k5");
  EXPECT_LE(p.seq, 250u);
}

TEST(MemTableTest, LargeValuesAndEmptyKey) {
  MemTable m;
  std::string big(200000, 'z');
  m.Add(1, kTypeValue, "", big);
  m.Add(2, kTypeValue, std::string(4096, 'k'), "small");
  std::string v;
  EXPECT_EQ(m.Get(LookupKey("", 5), &v), MemTable::Result::kFound);
  EXPECT_EQ(v, big);
  EXPECT_EQ(m.Get(LookupKey(std::string(4096, 'k'), 5), &v), MemTable::Result::kFound);
  EXPECT_GT(m.ApproximateMemoryUsage(), big.size());
}

}  // namespace
}  // namespace lsm

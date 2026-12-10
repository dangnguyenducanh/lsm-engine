// Unit tests for util: CRC32C, varint/fixed coding, hash, arena, random.
#include <gtest/gtest.h>

#include <set>

#include "util/arena.h"
#include "util/coding.h"
#include "util/crc32c.h"
#include "util/hash.h"
#include "util/random.h"

namespace lsm {

TEST(Crc32c, Rfc3720Vectors) {
  // Re-computed with an independent bitwise implementation (SPEC 4.1).
  EXPECT_EQ(crc32c::Value("123456789", 9), 0xE3069283u);
  EXPECT_EQ(crc32c::Value(std::string(32, '\0').data(), 32), 0x8A9136AAu);
  EXPECT_EQ(crc32c::Value(std::string(32, '\xff').data(), 32), 0x62A8AB43u);
  std::string asc, desc;
  for (int i = 0; i < 32; i++) {
    asc.push_back(static_cast<char>(i));
    desc.push_back(static_cast<char>(31 - i));
  }
  EXPECT_EQ(crc32c::Value(asc.data(), 32), 0x46DD794Eu);
  EXPECT_EQ(crc32c::Value(desc.data(), 32), 0x113FDB5Cu);
}

TEST(Crc32c, MaskVectorAndRoundTrip) {
  uint32_t c = crc32c::Value("123456789", 9);
  EXPECT_EQ(crc32c::Mask(c), 0xC78AB0E5u);
  EXPECT_EQ(crc32c::Unmask(crc32c::Mask(c)), c);
  EXPECT_NE(crc32c::Mask(c), c);
}

TEST(Crc32c, ExtendIsConcatenation) {
  Random r(7);
  for (int iter = 0; iter < 200; iter++) {
    std::string a(r.Uniform(100), 'x'), b(r.Uniform(100), 'y');
    for (auto& ch : a) ch = static_cast<char>(r.Next());
    for (auto& ch : b) ch = static_cast<char>(r.Next());
    std::string ab = a + b;
    EXPECT_EQ(crc32c::Extend(crc32c::Value(a.data(), a.size()), b.data(), b.size()), crc32c::Value(ab.data(), ab.size()));
  }
}

TEST(Crc32c, HardwareAndSoftwareAgree) {
  if (!crc32c::internal::HwAvailable()) GTEST_SKIP() << "no SSE4.2";
  Random r(11);
  for (int iter = 0; iter < 2000; iter++) {
    std::string d(r.Uniform(300), 0);
    for (auto& ch : d) ch = static_cast<char>(r.Next());
    uint32_t seed = static_cast<uint32_t>(r.Next());
    // unaligned starts too
    size_t off = d.empty() ? 0 : r.Uniform(std::min<size_t>(d.size(), 8));
    EXPECT_EQ(crc32c::internal::ExtendHw(seed, d.data() + off, d.size() - off),
              crc32c::internal::ExtendSoft(seed, d.data() + off, d.size() - off));
  }
}

TEST(Hash64, GoldenValues) {
  // Pinned by SPEC 4.1 and docs/FORMAT.md; recomputed with an independent Python implementation.
  EXPECT_EQ(Hash64("", 0), 0xA46F8F0F827CE72Cull);
  EXPECT_EQ(Hash64("a", 1), 0x5D2744726D37F45Eull);
  EXPECT_EQ(Hash64("123456789", 9), 0xE2C10E1A36016C71ull);
  EXPECT_EQ(Hash64("0123456789abcdef", 16), 0x821D6AABC10BC41Aull);
}

TEST(Coding, FixedRoundTrip) {
  std::string s;
  PutFixed32(&s, 0x01020304u);
  PutFixed64(&s, 0x0102030405060708ull);
  ASSERT_EQ(s.size(), 12u);
  EXPECT_EQ(static_cast<uint8_t>(s[0]), 4);  // little endian
  EXPECT_EQ(DecodeFixed32(s.data()), 0x01020304u);
  EXPECT_EQ(DecodeFixed64(s.data() + 4), 0x0102030405060708ull);
}

TEST(Coding, VarintRoundTripAndLength) {
  Random r(3);
  std::vector<uint64_t> vals = {0, 1, 127, 128, 16383, 16384, UINT32_MAX, uint64_t{UINT32_MAX} + 1, UINT64_MAX};
  for (int i = 0; i < 1000; i++) vals.push_back(r.Next() >> r.Uniform(64));
  for (uint64_t v : vals) {
    std::string s;
    PutVarint64(&s, v);
    EXPECT_EQ(static_cast<int>(s.size()), VarintLength(v));
    Slice in(s);
    uint64_t out = 0;
    ASSERT_TRUE(GetVarint64(&in, &out));
    EXPECT_EQ(out, v);
    EXPECT_TRUE(in.empty());
    if (v <= UINT32_MAX) {
      std::string s32;
      PutVarint32(&s32, static_cast<uint32_t>(v));
      Slice in32(s32);
      uint32_t o32;
      ASSERT_TRUE(GetVarint32(&in32, &o32));
      EXPECT_EQ(o32, v);
    }
  }
}

TEST(Coding, VarintTruncationAndOverlongFail) {
  // Every strict prefix of a valid varint is truncated input and must fail without reading past it.
  std::string s;
  PutVarint64(&s, UINT64_MAX);
  for (size_t n = 0; n < s.size(); n++) {
    Slice in(s.data(), n);
    uint64_t v;
    EXPECT_FALSE(GetVarint64(&in, &v)) << n;
    EXPECT_EQ(in.size(), n);  // untouched on failure
  }
  // Six continuation bytes cannot be a 32-bit varint; 5th byte > 0x0F overflows 32 bits.
  std::string over(5, '\xff');
  over.push_back(0);
  uint32_t v32;
  Slice a(over);
  EXPECT_FALSE(GetVarint32(&a, &v32));
  std::string ovf = "\xff\xff\xff\xff\x1f";
  Slice b(ovf);
  EXPECT_FALSE(GetVarint32(&b, &v32));
  // 11 bytes for 64-bit, and a 10th byte above 1.
  std::string long64(10, '\xff');
  long64.push_back(1);
  Slice c(long64);
  uint64_t v64;
  EXPECT_FALSE(GetVarint64(&c, &v64));
  std::string big10 = std::string(9, '\xff') + "\x02";
  Slice d(big10);
  EXPECT_FALSE(GetVarint64(&d, &v64));
}

TEST(Coding, RandomBytesNeverCrash) {
  Random r(5);
  for (int i = 0; i < 20000; i++) {
    std::string junk(r.Uniform(16), 0);
    for (auto& ch : junk) ch = static_cast<char>(r.Next());
    Slice in(junk), out;
    uint32_t a;
    uint64_t b;
    (void)GetVarint32(&in, &a);
    (void)GetVarint64(&in, &b);
    (void)GetLengthPrefixed(&in, &out);
  }
}

TEST(Coding, LengthPrefixed) {
  std::string s;
  PutLengthPrefixed(&s, "hello");
  PutLengthPrefixed(&s, "");
  Slice in(s), a, b;
  ASSERT_TRUE(GetLengthPrefixed(&in, &a));
  ASSERT_TRUE(GetLengthPrefixed(&in, &b));
  EXPECT_EQ(a, "hello");
  EXPECT_TRUE(b.empty());
  std::string cut = s.substr(0, 3);  // length says 5, only 2 bytes follow
  Slice c(cut), d;
  EXPECT_FALSE(GetLengthPrefixed(&c, &d));
}

TEST(ArenaTest, AllocationsAreDisjointAndAligned) {
  Arena arena;
  Random r(9);
  std::vector<std::pair<char*, size_t>> allocs;
  size_t total = 0;
  for (int i = 0; i < 5000; i++) {
    size_t n = r.OneIn(10) ? r.Range(1000, 9000) : r.Range(1, 100);
    char* p = (i % 3 == 0) ? arena.AllocateAligned(n) : arena.Allocate(n);
    if (i % 3 == 0) EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % 8, 0u);
    for (size_t j = 0; j < n; j++) p[j] = static_cast<char>(i);
    allocs.emplace_back(p, n);
    total += n;
    EXPECT_GE(arena.MemoryUsage(), total);
  }
  for (size_t i = 0; i < allocs.size(); i++)
    for (size_t j = 0; j < allocs[i].second; j++) ASSERT_EQ(allocs[i].first[j], static_cast<char>(i)) << "clobbered " << i;
}

TEST(RandomTest, ReproducibleAndSpread) {
  Random a(42), b(42), c(43);
  std::set<uint64_t> seen;
  bool differs = false;
  for (int i = 0; i < 1000; i++) {
    uint64_t x = a.Next();
    EXPECT_EQ(x, b.Next());
    if (x != c.Next()) differs = true;
    seen.insert(x);
  }
  EXPECT_TRUE(differs);
  EXPECT_EQ(seen.size(), 1000u);
  Random u(1);
  int buckets[10] = {};
  for (int i = 0; i < 100000; i++) buckets[u.Uniform(10)]++;
  for (int k : buckets) EXPECT_NEAR(k, 10000, 600);
}

}  // namespace lsm

// Microbenchmarks of single components (Google Benchmark). One engine core, no disk.
//   CRC32C: hardware (SSE4.2) and software (slicing-by-8) throughput
//   MemTable: skip-list insert of 16 B keys + 100 B values in random order
//   Bloom: probe cost for a key that is present and for one that is absent (10 bits per key)
//   Block: Seek on a 4 KiB data block of 16 B keys (restart interval 16) and on a 1,024-entry block
#include <benchmark/benchmark.h>

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "db/dbformat.h"
#include "memtable/memtable.h"
#include "table/block.h"
#include "table/block_builder.h"
#include "table/bloom.h"
#include "util/crc32c.h"
#include "util/random.h"

namespace {

std::string Key(uint64_t i) {
  char b[17];
  std::snprintf(b, sizeof b, "%016llu", static_cast<unsigned long long>(i));
  return std::string(b, 16);
}

std::string RandomBytes(size_t n) {
  lsm::Random r(7);
  std::string s(n, 0);
  for (auto& c : s) c = static_cast<char>(r.Next());
  return s;
}

void BM_Crc32cHw(benchmark::State& st) {
  if (!lsm::crc32c::internal::HwAvailable()) { st.SkipWithError("no SSE4.2"); return; }
  const std::string d = RandomBytes(static_cast<size_t>(st.range(0)));
  uint32_t c = 0;
  for (auto _ : st) benchmark::DoNotOptimize(c = lsm::crc32c::internal::ExtendHw(c, d.data(), d.size()));
  st.SetBytesProcessed(static_cast<int64_t>(st.iterations()) * st.range(0));
}
void BM_Crc32cSoft(benchmark::State& st) {
  const std::string d = RandomBytes(static_cast<size_t>(st.range(0)));
  uint32_t c = 0;
  for (auto _ : st) benchmark::DoNotOptimize(c = lsm::crc32c::internal::ExtendSoft(c, d.data(), d.size()));
  st.SetBytesProcessed(static_cast<int64_t>(st.iterations()) * st.range(0));
}
BENCHMARK(BM_Crc32cHw)->Arg(128)->Arg(4096)->Arg(1 << 20);
BENCHMARK(BM_Crc32cSoft)->Arg(128)->Arg(4096)->Arg(1 << 20);

// Inserts until the arena holds about 4 MiB (the write buffer), then starts a fresh memtable; the cost of
// building the next memtable is part of the measurement, as it is in the engine.
void BM_MemTableInsert(benchmark::State& st) {
  const std::string value(100, 'v');
  lsm::Random r(11);
  auto mt = std::make_unique<lsm::MemTable>();
  uint64_t seq = 1;
  for (auto _ : st) {
    mt->Add(seq++, lsm::kTypeValue, Key(r.Next() % 100000000), value);
    if (mt->ApproximateMemoryUsage() >= (4u << 20)) mt = std::make_unique<lsm::MemTable>();
  }
  st.SetItemsProcessed(static_cast<int64_t>(st.iterations()));
}
BENCHMARK(BM_MemTableInsert);

void BM_BloomProbe(benchmark::State& st) {
  const bool present = st.range(0) != 0;
  lsm::BloomBuilder b(10);
  const int n = 100000;
  for (int i = 0; i < n; i++) b.AddKey(Key(static_cast<uint64_t>(i)));
  const std::string filter = b.Finish();
  std::vector<std::string> probes;
  for (int i = 0; i < 4096; i++) probes.push_back(present ? Key(static_cast<uint64_t>(i * 17 % n)) : Key(static_cast<uint64_t>(n + i)));
  size_t i = 0;
  uint64_t yes = 0;
  for (auto _ : st) yes += lsm::BloomMayContain(filter, probes[i++ & 4095]);
  benchmark::DoNotOptimize(yes);
  st.SetItemsProcessed(static_cast<int64_t>(st.iterations()));
}
BENCHMARK(BM_BloomProbe)->Arg(1)->Arg(0);

void BM_BlockSeek(benchmark::State& st) {
  const int entries = static_cast<int>(st.range(0));
  lsm::BlockBuilder bb(16);
  const std::string v(100, 'v');
  for (int i = 0; i < entries; i++) bb.Add(Key(static_cast<uint64_t>(i) * 2), v);
  std::shared_ptr<const lsm::Block> block;
  if (!lsm::Block::Create(bb.Finish().ToString(), &block).ok()) { st.SkipWithError("block"); return; }
  auto it = block->NewIterator(lsm::BytewiseCompare);
  lsm::Random r(3);
  std::vector<std::string> targets;
  for (int i = 0; i < 4096; i++) targets.push_back(Key(r.Uniform(static_cast<uint64_t>(entries)) * 2 + 1));
  size_t i = 0;
  for (auto _ : st) {
    it->Seek(targets[i++ & 4095]);
    benchmark::DoNotOptimize(it->Valid());
  }
  st.SetItemsProcessed(static_cast<int64_t>(st.iterations()));
}
BENCHMARK(BM_BlockSeek)->Arg(32)->Arg(1024);

}  // namespace

BENCHMARK_MAIN();

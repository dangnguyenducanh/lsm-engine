// The one tiny interface both engines are driven through. The benchmark driver (lsm_bench.cc) only sees this
// header; adapters live in engine_lsm.cc and engine_leveldb.cc so neither engine's headers leak into the other.
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace bench {

// Every knob an experiment turns. Defaults equal the shared settings of SPEC 7.1 (LevelDB 1.23 defaults).
struct EngineParams {
  std::string dir;
  size_t write_buffer = 4u << 20;
  size_t block_size = 4096;
  size_t cache_bytes = 8u << 20;
  int bloom_bits = 10;
  size_t target_file = 2u << 20;
  // lsm only (LevelDB has only the per-write sync flag, passed to Put):
  std::string sync_policy = "never";  // never | interval | every
  int sync_interval_ms = 100;
  bool trivial_move = true;
  std::string pick = "rr";  // rr | minoverlap
  // Table reads through mmap (blocks bypass the block cache). LevelDB 1.23 does this by default; here it can be
  // switched off for this engine (Options::mmap_reads) and for the source-built LevelDB control only.
  bool mmap = true;
};

class Engine {
 public:
  virtual ~Engine() = default;
  virtual const char* Name() const = 0;
  // Opens (creates) the DB. Returns "" or an error text.
  virtual std::string Open(const EngineParams& p) = 0;
  virtual void Close() = 0;
  virtual bool Put(std::string_view key, std::string_view value, bool sync) = 0;
  virtual bool Delete(std::string_view key, bool sync) = 0;
  // 1 found (value filled), 0 not found, -1 error.
  virtual int Get(std::string_view key, std::string* value) = 0;
  // Forward scan of the whole DB; returns the entry count and adds key+value bytes to *bytes.
  virtual uint64_t ScanAll(uint64_t* bytes) = 0;
  // Waits until no flush or compaction is running or pending (SPEC 7.1 "settle").
  virtual void Settle() = 0;
  // Engine-specific cumulative counters (empty for LevelDB). Names follow DbStats.
  virtual std::map<std::string, uint64_t> Counters() = 0;
  // Number of table files per level (best effort).
  virtual std::vector<int> FilesPerLevel() = 0;
};

std::unique_ptr<Engine> NewLsmEngine();
std::unique_ptr<Engine> NewLevelDbEngine();

}  // namespace bench

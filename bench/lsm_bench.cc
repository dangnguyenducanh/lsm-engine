// lsm_bench: db_bench-style driver for this engine and LevelDB behind one interface (SPEC 7).
//
// One process runs one engine through a list of steps against a fresh directory and appends one JSON line per
// measured phase to --out. scripts/run_bench.py starts it (pinned to the benchmark cores), interleaves the engines,
// adds metadata and builds summary.csv.
//
//   lsm_bench --engine=lsm|leveldb --dir=PATH --out=FILE
//             --steps=fillrandom,readrandom,readmissing,readseq,overwrite,deleterandom
//             [--n=5000000] [--reads=1000000] [--value_size=100] [--seed=301] [--threads=1] [--sync=0]
//             [--policy=never|interval|every] [--cache_mib=8] [--bloom_bits=10] [--write_buffer_mib=4]
//             [--target_file_mib=2] [--pick=rr|minoverlap] [--trivial_move=1] [--dist=uniform|zipf]
//             [--n_sync=2000] [--series=1] [--warmup=0] [--mmap=1 (LevelDB control only)] [--tag=...] [--rep=0]
//
// A step is `name[:key=value]...`. Write steps: fillseq fillrandom overwrite deleterandom fillsync. Read steps:
// readrandom readmissing readseq verify. Others: settle, reopen (close + open again with the step's engine
// parameters, then settle). Step parameters override the global ones for that step only, except for reopen, where
// they stay in force afterwards.
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>

#include "engine.h"
#include "workload.h"

using namespace bench;

namespace {

// ---------------------------------------------------------------------------------------------- parameters
using Params = std::map<std::string, std::string>;

std::string Str(const Params& p, const std::string& k) { return p.at(k); }
double Num(const Params& p, const std::string& k) { return std::strtod(p.at(k).c_str(), nullptr); }
uint64_t U64(const Params& p, const std::string& k) { return static_cast<uint64_t>(std::strtod(p.at(k).c_str(), nullptr)); }

Params Defaults() {
  return {{"engine", "lsm"}, {"dir", ""}, {"out", ""}, {"steps", ""}, {"tag", ""}, {"rep", "0"},
          {"n", "5000000"}, {"reads", "1000000"}, {"value_size", "100"}, {"seed", "301"}, {"threads", "1"},
          {"sync", "0"}, {"policy", "never"}, {"interval_ms", "100"}, {"cache_mib", "8"}, {"bloom_bits", "10"},
          {"write_buffer_mib", "4"}, {"target_file_mib", "2"}, {"block_size", "4096"}, {"pick", "rr"},
          {"trivial_move", "1"}, {"mmap", "1"}, {"dist", "uniform"}, {"zipf_theta", "0.99"}, {"n_sync", "2000"}, {"series", "0"}, {"warmup", "0"}};
}

EngineParams ToEngineParams(const Params& p) {
  EngineParams e;
  e.dir = Str(p, "dir");
  e.write_buffer = static_cast<size_t>(Num(p, "write_buffer_mib") * (1 << 20));
  e.block_size = U64(p, "block_size");
  e.cache_bytes = static_cast<size_t>(Num(p, "cache_mib") * (1 << 20));
  e.bloom_bits = static_cast<int>(U64(p, "bloom_bits"));
  e.target_file = static_cast<size_t>(Num(p, "target_file_mib") * (1 << 20));
  e.sync_policy = Str(p, "policy");
  e.sync_interval_ms = static_cast<int>(U64(p, "interval_ms"));
  e.trivial_move = U64(p, "trivial_move") != 0;
  e.pick = Str(p, "pick");
  e.mmap = U64(p, "mmap") != 0;
  return e;
}

// ---------------------------------------------------------------------------------------------- system probes
std::string LoadAvg() {
  std::ifstream f("/proc/loadavg");
  std::string a;
  f >> a;
  return a;
}

// Bytes handed to write(2) by this process (all threads): the same definition for both engines (SPEC 7.3).
uint64_t WChar() {
  std::ifstream f("/proc/self/io");
  std::string k;
  uint64_t v;
  while (f >> k >> v)
    if (k == "wchar:") return v;
  return 0;
}

uint64_t DiskBytes(const std::string& dir) {
  uint64_t total = 0;
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    struct stat st;
    if (::stat(e.path().c_str(), &st) == 0 && S_ISREG(st.st_mode)) total += static_cast<uint64_t>(st.st_blocks) * 512;
  }
  return total;
}

// ---------------------------------------------------------------------------------------------- JSON output
class Json {
 public:
  Json& Str(const std::string& k, const std::string& v) { return Raw(k, "\"" + v + "\""); }
  Json& Num(const std::string& k, double v) {
    char b[64];
    std::snprintf(b, sizeof b, "%.10g", v);
    return Raw(k, b);
  }
  Json& U(const std::string& k, uint64_t v) { return Raw(k, std::to_string(v)); }
  Json& Raw(const std::string& k, const std::string& v) {
    if (!s_.empty()) s_ += ",";
    s_ += "\"" + k + "\":" + v;
    return *this;
  }
  std::string Done() const { return "{" + s_ + "}"; }

 private:
  std::string s_;
};

template <class T>
std::string Array(const std::vector<T>& v) {
  std::string s = "[";
  for (size_t i = 0; i < v.size(); i++) s += (i ? "," : "") + std::to_string(v[i]);
  return s + "]";
}

// ---------------------------------------------------------------------------------------------- the driver
struct Series {  // sampled once per second of a single-threaded write phase
  std::vector<uint64_t> ops, wchar;
};

class Driver {
 public:
  explicit Driver(Params p) : g_(std::move(p)) {}

  int Run() {
    engine_ = Str(g_, "engine") == "leveldb" ? NewLevelDbEngine() : NewLsmEngine();
    if (!OpenEngine()) return 2;
    std::stringstream ss(Str(g_, "steps"));
    std::string tok;
    while (std::getline(ss, tok, ',')) {
      if (tok.empty()) continue;
      if (!RunStep(tok)) {
        engine_->Close();
        return 3;
      }
    }
    engine_->Close();
    return 0;
  }

 private:
  bool OpenEngine() {
    const std::string err = engine_->Open(ToEngineParams(g_));
    if (!err.empty()) {
      std::fprintf(stderr, "open failed: %s\n", err.c_str());
      return false;
    }
    return true;
  }

  bool RunStep(const std::string& tok) {
    std::stringstream ss(tok);
    std::string name, kv;
    std::getline(ss, name, ':');
    Params p = g_;  // step-local copy
    Params over;
    while (std::getline(ss, kv, ':')) {
      const size_t eq = kv.find('=');
      if (eq == std::string::npos) continue;
      over[kv.substr(0, eq)] = kv.substr(eq + 1);
      p[kv.substr(0, eq)] = kv.substr(eq + 1);
    }
    if (name == "settle") {
      engine_->Settle();
      return true;
    }
    if (name == "reopen") {
      engine_->Close();
      g_ = p;
      if (!OpenEngine()) return false;
      engine_->Settle();
      return true;
    }
    if (name == "fillseq" || name == "fillrandom" || name == "overwrite" || name == "deleterandom" || name == "fillsync")
      return WritePhase(name, p, over);
    if (name == "readrandom" || name == "readmissing") return ReadPhase(name, p, over);
    if (name == "readseq") return ScanPhase(p, over);
    if (name == "verify") return VerifyPhase(p);
    std::fprintf(stderr, "unknown step %s\n", name.c_str());
    return false;
  }

  struct PhaseStart {
    std::string load0;
    uint64_t wchar0;
    std::map<std::string, uint64_t> counters0;
  };
  PhaseStart Begin() { return {LoadAvg(), WChar(), engine_->Counters()}; }

  // Fields common to every phase line.
  Json Header(const std::string& name, const Params& p, const Params& over) {
    Json j;
    j.Str("engine", Str(g_, "engine")).Str("workload", name).Str("tag", Str(g_, "tag")).U("rep", U64(g_, "rep"));
    std::string po = "{";
    for (const auto& [k, v] : over) po += (po.size() > 1 ? "," : "") + std::string("\"") + k + "\":\"" + v + "\"";
    j.Raw("step_params", po + "}");
    // The parameters that define the run (global ones, with the step's overrides applied).
    j.U("n", U64(p, "n")).U("value_size", U64(p, "value_size")).U("threads", U64(p, "threads")).U("seed", U64(p, "seed"));
    j.Str("policy", Str(p, "policy")).Num("cache_mib", Num(p, "cache_mib")).U("bloom_bits", U64(p, "bloom_bits"));
    j.Num("write_buffer_mib", Num(p, "write_buffer_mib")).Str("pick", Str(p, "pick")).U("trivial_move", U64(p, "trivial_move"));
    j.Str("dist", Str(p, "dist")).U("sync", U64(p, "sync"));
    return j;
  }

  void Finish(Json& j, const PhaseStart& s, const Histogram* h, uint64_t ops, double secs, uint64_t user_bytes,
              bool include_disk) {
    j.U("ops", ops).Num("secs", secs).Num("ops_per_sec", secs > 0 ? static_cast<double>(ops) / secs : 0);
    j.Num("mb_per_sec", secs > 0 ? static_cast<double>(user_bytes) / 1e6 / secs : 0);
    if (h && h->count()) {
      j.Num("p50_us", h->Percentile(50) / 1e3).Num("p99_us", h->Percentile(99) / 1e3);
      j.Num("p999_us", h->Percentile(99.9) / 1e3).Num("max_us", static_cast<double>(h->max()) / 1e3);
    }
    j.Str("loadavg_before", s.load0).Str("loadavg_after", LoadAvg());
    const auto c1 = engine_->Counters();
    std::string cs = "{";
    for (const auto& [k, v] : c1) cs += (cs.size() > 1 ? "," : "") + std::string("\"") + k + "\":" + std::to_string(v - s.counters0.at(k));
    j.Raw("counters", cs + "}");
    j.Raw("files_per_level", Array(engine_->FilesPerLevel()));
    if (include_disk) j.U("disk_bytes", DiskBytes(Str(g_, "dir")));
    Emit(j);
  }

  void Emit(const Json& j) {
    const std::string line = j.Done();
    std::printf("%s\n", line.c_str());
    std::fflush(stdout);
    const std::string out = Str(g_, "out");
    if (!out.empty()) {
      std::ofstream f(out, std::ios::app);
      f << line << "\n";
    }
  }

  // --- writes ---------------------------------------------------------------------------------
  bool WritePhase(const std::string& name, const Params& p, const Params& over) {
    const uint64_t n = U64(p, "n"), vsz = U64(p, "value_size"), seed = U64(p, "seed");
    const int threads = static_cast<int>(U64(p, "threads"));
    const bool sync = name == "fillsync" ? U64(p, "sync") != 0 || over.count("sync") == 0 : U64(p, "sync") != 0;
    uint64_t total_ops = name == "deleterandom" ? n / 5 : n;
    if (name == "fillsync") total_ops = U64(p, "n_sync") * static_cast<uint64_t>(threads);
    std::vector<uint32_t> perm;
    if (name == "fillrandom") perm = Permutation(n, seed);
    const bool want_series = U64(p, "series") != 0 && threads == 1;

    std::vector<Histogram> hist(threads);
    std::vector<Series> series(1);
    std::atomic<bool> go{false}, failed{false};
    std::atomic<uint64_t> done{0};
    uint64_t t_begin = 0;
    const PhaseStart s = Begin();
    std::vector<std::thread> th;
    for (int t = 0; t < threads; t++) {
      th.emplace_back([&, t] {
        const uint64_t lo = total_ops * static_cast<uint64_t>(t) / static_cast<uint64_t>(threads);
        const uint64_t hi = total_ops * static_cast<uint64_t>(t + 1) / static_cast<uint64_t>(threads);
        lsm::Random rng(seed * 1000003 + static_cast<uint64_t>(t) * 7919 + (name == "overwrite" ? 11 : 13));
        char key[kKeySize];
        std::string value;
        uint64_t next_tick = 0;
        while (!go.load(std::memory_order_acquire)) {}
        for (uint64_t i = lo; i < hi && !failed.load(std::memory_order_relaxed); i++) {
          uint64_t idx;
          if (name == "fillseq") idx = i;
          else if (name == "fillrandom") idx = perm[i];
          else idx = rng.Uniform(n);
          MakeKey(idx, key);
          const std::string_view k(key, kKeySize);
          const uint64_t t0 = NowNs();
          bool ok;
          if (name == "deleterandom") {
            ok = engine_->Delete(k, sync);
          } else {
            MakeValue(seed, idx, vsz, &value);
            ok = engine_->Put(k, value, sync);
          }
          const uint64_t t1 = NowNs();
          if (!ok) {
            failed = true;
            std::fprintf(stderr, "write failed at op %llu\n", static_cast<unsigned long long>(i));
            break;
          }
          hist[t].Add(t1 - t0);
          if (want_series && t == 0) {
            const uint64_t el = t1 - t_begin;
            while (next_tick * 1000000000ull <= el) {  // one sample per elapsed second (stalls repeat the last value)
              series[0].ops.push_back(i + 1 - lo);
              series[0].wchar.push_back(WChar() - s.wchar0);
              next_tick++;
            }
          }
          if ((i & 0xFFFF) == 0) done.store(i, std::memory_order_relaxed);
        }
      });
    }
    t_begin = NowNs();
    go.store(true, std::memory_order_release);
    for (auto& x : th) x.join();
    const double secs = static_cast<double>(NowNs() - t_begin) / 1e9;
    if (failed) return false;
    const uint64_t timed_end_wchar = WChar();
    const uint64_t ts0 = NowNs();
    engine_->Settle();  // excluded from throughput, included in write amplification
    const double settle_s = static_cast<double>(NowNs() - ts0) / 1e9;
    const uint64_t wchar = WChar() - s.wchar0;

    Histogram all;
    for (auto& h : hist) all.Merge(h);
    const uint64_t user_bytes = total_ops * (name == "deleterandom" ? kKeySize : kKeySize + vsz);
    Json j = Header(name, p, over);
    j.Num("settle_s", settle_s).U("wchar_bytes", wchar).U("wchar_timed_bytes", timed_end_wchar - s.wchar0);
    j.U("user_bytes", user_bytes).Num("write_amp", static_cast<double>(wchar) / static_cast<double>(user_bytes));
    if (name == "fillseq" || name == "fillrandom") live_user_bytes_ = static_cast<int64_t>(n * (kKeySize + vsz));
    if (name == "deleterandom") live_user_bytes_ = -1;
    if (live_user_bytes_ > 0) j.U("live_user_bytes", static_cast<uint64_t>(live_user_bytes_));
    const uint64_t disk = DiskBytes(Str(g_, "dir"));
    if (live_user_bytes_ > 0) j.Num("space_amp", static_cast<double>(disk) / static_cast<double>(live_user_bytes_));
    if (want_series) j.Raw("series_ops", Array(series[0].ops)).Raw("series_wchar", Array(series[0].wchar));
    Finish(j, s, &all, total_ops, secs, user_bytes, true);
    return true;
  }

  // --- reads ----------------------------------------------------------------------------------
  bool ReadPhase(const std::string& name, const Params& p, const Params& over) {
    const uint64_t n = U64(p, "n"), reads = U64(p, "reads"), vsz = U64(p, "value_size"), seed = U64(p, "seed");
    lsm::Random rng(seed * 31 + (name == "readrandom" ? 5 : 6));
    std::unique_ptr<ScrambledZipf> zipf;
    if (Str(p, "dist") == "zipf") zipf = std::make_unique<ScrambledZipf>(n, Num(p, "zipf_theta"));
    std::string value, key(kKeySize + (name == "readmissing" ? 1 : 0), 'x');
    {  // untimed warm-up reads (E4 measures a steady-state block cache); a different stream from the timed one
      lsm::Random wrng(seed * 77 + 1);
      for (uint64_t i = 0, w = U64(p, "warmup"); i < w; i++) {
        MakeKey(zipf ? zipf->Next(&wrng) : wrng.Uniform(n), key.data());
        engine_->Get(key, &value);
      }
    }
    const PhaseStart s = Begin();
    Histogram h;
    uint64_t hits = 0, bad = 0;
    const uint64_t t_begin = NowNs();
    for (uint64_t i = 0; i < reads; i++) {
      const uint64_t idx = zipf ? zipf->Next(&rng) : rng.Uniform(n);
      MakeKey(idx, key.data());
      const uint64_t t0 = NowNs();
      const int r = engine_->Get(key, &value);
      h.Add(NowNs() - t0);
      if (r < 0) bad++;
      else if (r == 1) { hits++; if (value.size() != vsz) bad++; }
    }
    const double secs = static_cast<double>(NowNs() - t_begin) / 1e9;
    Json j = Header(name, p, over);
    j.U("hits", hits).U("bad", bad).Num("hit_rate", static_cast<double>(hits) / static_cast<double>(reads));
    Finish(j, s, &h, reads, secs, hits * (kKeySize + vsz), false);
    if (bad) { std::fprintf(stderr, "%llu bad reads\n", static_cast<unsigned long long>(bad)); return false; }
    // SPEC 7.2: readrandom asserts a 100 % hit rate, readmissing a 0 % one.
    if (name == "readrandom" && !over.count("allow_miss") && hits != reads) { std::fprintf(stderr, "readrandom hit rate %llu/%llu\n", static_cast<unsigned long long>(hits), static_cast<unsigned long long>(reads)); return false; }
    if (name == "readmissing" && hits != 0) { std::fprintf(stderr, "readmissing found %llu keys\n", static_cast<unsigned long long>(hits)); return false; }
    return true;
  }

  bool ScanPhase(const Params& p, const Params& over) {
    const PhaseStart s = Begin();
    uint64_t bytes = 0;
    const uint64_t t0 = NowNs();
    const uint64_t cnt = engine_->ScanAll(&bytes);
    const double secs = static_cast<double>(NowNs() - t0) / 1e9;
    live_user_bytes_ = static_cast<int64_t>(bytes);
    Json j = Header("readseq", p, over);
    j.U("live_user_bytes", bytes).U("entries", cnt);
    Finish(j, s, nullptr, cnt, secs, bytes, false);
    return true;
  }

  // Reads every key 0..n-1 back and compares with the expected value (valid after fillseq/fillrandom/overwrite).
  bool VerifyPhase(const Params& p) {
    const uint64_t n = U64(p, "n"), vsz = U64(p, "value_size"), seed = U64(p, "seed");
    std::string got, want;
    char key[kKeySize];
    uint64_t wrong = 0;
    const uint64_t t0 = NowNs();
    for (uint64_t i = 0; i < n; i++) {
      MakeKey(i, key);
      MakeValue(seed, i, vsz, &want);
      if (engine_->Get(std::string_view(key, kKeySize), &got) != 1 || got != want) wrong++;
    }
    Json j;
    j.Str("engine", Str(g_, "engine")).Str("workload", "verify").Str("tag", Str(g_, "tag")).U("rep", U64(g_, "rep"));
    j.U("n", n).U("wrong", wrong).Num("secs", static_cast<double>(NowNs() - t0) / 1e9).Str("loadavg_after", LoadAvg());
    Emit(j);
    return wrong == 0;
  }

  Params g_;
  std::unique_ptr<Engine> engine_;
  int64_t live_user_bytes_ = -1;
};

}  // namespace

int main(int argc, char** argv) {
  Params p = Defaults();
  for (int i = 1; i < argc; i++) {
    const std::string a = argv[i];
    const size_t eq = a.find('=');
    if (a.rfind("--", 0) != 0 || eq == std::string::npos) {
      std::fprintf(stderr, "bad argument %s\n", a.c_str());
      return 1;
    }
    const std::string k = a.substr(2, eq - 2);
    if (!p.count(k)) {
      std::fprintf(stderr, "unknown option %s\n", k.c_str());
      return 1;
    }
    p[k] = a.substr(eq + 1);
  }
  if (p["dir"].empty()) {
    std::fprintf(stderr, "--dir is required\n");
    return 1;
  }
  return Driver(std::move(p)).Run();
}

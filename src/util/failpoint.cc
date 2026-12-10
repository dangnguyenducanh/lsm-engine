#include "util/failpoint.h"

#ifdef LSM_FAILPOINTS
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#include "util/random.h"

namespace lsm {
namespace {

struct Config {
  std::string site;  // empty = nothing armed
  uint64_t n = 0;
  std::atomic<uint64_t> hits{0};
  std::mutex mu;
  std::map<std::string, uint64_t> counts;  // every site seen, for FailpointReport
  Random rng{1};
  Config() {
    if (const char* fp = std::getenv("LSM_FP")) {
      const char* colon = std::strrchr(fp, ':');
      if (colon) {
        site.assign(fp, static_cast<size_t>(colon - fp));
        n = std::strtoull(colon + 1, nullptr, 10);
      }
    }
    uint64_t seed = static_cast<uint64_t>(::getpid()) * 0x9E3779B97F4A7C15ull +
                    static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    if (const char* s = std::getenv("LSM_FP_SEED")) seed = std::strtoull(s, nullptr, 10);
    rng.Seed(seed);
  }
};

Config& Cfg() {
  static Config c;
  return c;
}

void Count(Config& c, const char* site) {
  std::lock_guard<std::mutex> l(c.mu);
  c.counts[site]++;
}

}  // namespace

void FailpointDie(const char* site) {
  Config& c = Cfg();
  std::fprintf(stderr, "FAILPOINT %s hit %llu\n", site, static_cast<unsigned long long>(c.n));
  std::fflush(stderr);
  ::raise(SIGKILL);
  ::_exit(137);  // not reached
}

void FailpointHit(const char* site) {
  Config& c = Cfg();
  Count(c, site);
  if (c.site.empty() || c.site != site) return;
  if (c.hits.fetch_add(1) + 1 == c.n) FailpointDie(site);
}

bool FailpointTornWrite(const char* site, size_t len, size_t* keep) {
  Config& c = Cfg();
  Count(c, site);
  if (c.site.empty() || c.site != site) return false;
  if (c.hits.fetch_add(1) + 1 != c.n) return false;
  std::lock_guard<std::mutex> l(c.mu);
  *keep = len <= 1 ? 0 : static_cast<size_t>(c.rng.Uniform(len));  // strict prefix: 0 .. len-1
  return true;
}

void FailpointReport() {
  Config& c = Cfg();
  std::lock_guard<std::mutex> l(c.mu);
  std::fprintf(stderr, "FAILPOINT_COUNTS");
  for (auto& [k, v] : c.counts) std::fprintf(stderr, " %s:%llu", k.c_str(), static_cast<unsigned long long>(v));
  std::fprintf(stderr, "\n");
  std::fflush(stderr);
}

}  // namespace lsm
#endif

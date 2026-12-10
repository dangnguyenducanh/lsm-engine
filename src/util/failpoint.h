// Failpoints: named places where the crash campaign kills the process with SIGKILL (SPEC 4.9 rule 10).
//
// LSM_FAILPOINT("site") compiles to nothing unless the library is built with -DLSM_FAILPOINTS=ON (the
// `crash` preset). In that build the environment variable LSM_FP="site:n" selects ONE site and a hit
// count; the n-th time the process passes that site it prints "FAILPOINT site hit n" to stderr and raises
// SIGKILL, which is exactly what `kill -9` does at an arbitrary instruction, but at a chosen ordering
// boundary. Benchmarks and the timed-kill campaign use the build with failpoints off.
#pragma once
#include <cstddef>

namespace lsm {

#ifdef LSM_FAILPOINTS
// Counts a pass through `site`; kills the process when it is the configured site's n-th hit.
void FailpointHit(const char* site);
// For torn writes: counts a pass through `site` for a write of `len` bytes. Returns true on the n-th hit and
// sets *keep to a random strict prefix length (0 .. len-1); the caller writes that prefix, then calls
// FailpointDie(site). The prefix is what a process killed in the middle of write(2) can leave on disk.
bool FailpointTornWrite(const char* site, size_t len, size_t* keep);
[[noreturn]] void FailpointDie(const char* site);
// Prints "FAILPOINT_COUNTS site:count ..." for every site passed so far (used to calibrate hit ranges).
void FailpointReport();
#define LSM_FAILPOINT(site) ::lsm::FailpointHit(site)
#else
#define LSM_FAILPOINT(site) ((void)0)
#endif

}  // namespace lsm

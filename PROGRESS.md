# PROGRESS

## Status
| Step | Scope | State |
|---|---|---|
| spec | SPEC.md, repo scaffolding | done (2026-12-10) |
| 1 | core engine: M1, M2, M3, non-compacting half of M4 | pending |
| 2 | compaction + crash safety: M4 rest, M5 | pending |
| 3 | benchmarks and tuning: M6 | pending |
| 4 | docs, final campaign, wrap-up: M7 | pending |

Running jobs: none. Containers: none (no Docker needed). Cores: 13-14.

## Decisions
Format: decision, reason. Build agents append here (date, what, why).

1. **Own byte formats, standard techniques.** Skip list memtable, prefix-compressed blocks with restart points, Bloom filter, MANIFEST of version edits, leveled compaction follow public LSM designs (O'Neil 1996, Bigtable, LevelDB docs); every layout in SPEC 4 is written independently. Reason: owner wants own design that he can explain; same family as LevelDB keeps the benchmark comparison meaningful.
2. **WAL framing without 32 KiB blocks**: `[masked crc32c][len][payload]`, reader stops at the first bad record. Reason: simpler, one syscall per commit group; "longest valid prefix" is all a WAL needs. Cost: no resync after mid-log corruption (documented).
3. **One whole-file Bloom filter per SSTable** (not per 2 KiB range of blocks). Reason: simpler format and code; 10 bits/key, k = 7, double hashing (Kirsch-Mitzenmacher).
4. **SSTable footer is 56 bytes with its own CRC**; index entries use the full last key of a block, not a shortened separator. Reason: corruption of the footer is detected, separator shortening saves a few bytes per block for extra code.
5. **No snapshot API, forward-only iterators, no compression.** Iterators pin an immutable `Version` + memtables, which keeps their files alive and removes the need to track live snapshot sequence numbers in compaction. Compression off on both engines in the benchmark anyway.
6. **Files owned by `shared_ptr<FileMeta>`**; the last owner of an obsolete file unlinks it. Reason: RAII instead of manual version refcounts; crash leaves only orphans, which `Open` garbage-collects.
7. **Flush outputs always go to L0** (LevelDB sometimes pushes them to L1/L2). Reason: keeps the L0 invariant (only flushes create L0 files, ordering by file number) trivial.
8. **Defaults equal LevelDB 1.23 defaults** (4 MiB buffer, 4 KiB blocks, 2 MiB files, 10 MiB L1, x10, triggers 4/8/12, 8 MiB cache, 1000 files, Bloom 10 bits set explicitly on both). Reason: like-for-like comparison.
9. **Env abstraction with an in-memory `FaultEnv`** that models unsynced data and unsynced directory operations. Reason: real kill -9 cannot test fsync semantics; simulated power loss can, in thousands of fast deterministic cycles. Limits (no reordering, no torn sectors) stated in README.
10. **Crash campaign sizes**: >= 640 real kill -9 runs (300 timed + 17 failpoint sites x 20) and >= 5,000 simulated power-loss cycles, versus the brief's minimum of 300. Reason: every ordering boundary gets its own counted runs; a random-time kill alone cannot reach them.
11. **Ack protocol for kill tests**: the writer writes `<thread> <index> <bg-state>\n` to a pipe after each returned write; the harness owns the pipe so the acknowledged prefix survives the kill. Verification is exact (state equals the std::map model at the recovered counter), not just "acked keys present".
12. **fillrandom uses a permutation of keys** (each key once) so readrandom has a 100% hit rate on both engines. db_bench draws with replacement.
13. **Benchmark scale** N = 5M x 100 B values, 5 interleaved reps, both engines pinned to cores 13-14, load average logged. Page cache is warm (no root for drop_caches); stated in README.
14. **LevelDB comparison target**: conda-forge 1.23 (GCC 15.3) as primary, plus a clang `-O2` source build as control; if they differ by more than 10% on fillrandom/readrandom the control becomes primary.
15. **CRC32C with runtime dispatch** (SSE4.2 intrinsic, slicing-by-8 fallback), no `-march=native`. CRC masking constants credited to LevelDB/Snappy framing.
16. **Known ceilings kept on purpose**: one DB mutex (reads copy three `shared_ptr`s under it), MANIFEST rewritten only at open, single background thread. Listed in DESIGN.md as upgrade paths.
17. **Dependency manifest**: `environment.yml` (conda, versions as installed in the shared env swecy) and `requirements.txt` (plot scripts). No Docker, no GPU, no LLM.
18. **Option `strict_recovery`** (default true) instead of a LevelDB-style `paranoid_checks`: names what it does (fail `Open` on a corrupt MANIFEST or non-last WAL).

## Log
- 2026-12-10: homework done (LevelDB docs, formats, db_bench defaults checked; swecy toolchain smoke-tested: clang++ 23 + gtest + benchmark + leveldb link, ASan/UBSan/TSan work; CRC32C vectors recomputed independently; fdatasync measured at about 12 ms on this host at load 41). SPEC.md, .gitignore, LICENSE, environment.yml, requirements.txt, PROGRESS.md written.

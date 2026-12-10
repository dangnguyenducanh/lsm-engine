# PROGRESS

## Status
| Step | Scope | State |
|---|---|---|
| spec | SPEC.md, repo scaffolding | done (2026-12-10) |
| 1 | core engine: M1, M2, M3, non-compacting half of M4 | done (2026-12-10) |
| 2 | compaction + crash safety: M4 rest, M5 | done (2026-12-10) |
| 3 | benchmarks and tuning: M6 | done (2026-12-11) |
| 4 | docs, final campaign, wrap-up: M7 | done (2026-12-11) |

Running jobs: none. Containers: none (no Docker needed). Cores: 13-14. `data/` and `build/` removed at the end of step 4.

## Decisions
Format: decision, reason. Appended as I went (date, what, why).

1. **Own byte formats, standard techniques.** Skip list memtable, prefix-compressed blocks with restart points, Bloom filter, MANIFEST of version edits, leveled compaction follow public LSM designs (O'Neil 1996, Bigtable, LevelDB docs); every layout in SPEC 4 is written independently. Reason: I want an own design that I can explain line by line; same family as LevelDB keeps the benchmark comparison meaningful.
2. **WAL framing without 32 KiB blocks**: `[masked crc32c][len][payload]`, reader stops at the first bad record. Reason: simpler, one syscall per commit group; "longest valid prefix" is all a WAL needs. Cost: no resync after mid-log corruption (documented).
3. **One whole-file Bloom filter per SSTable** (not per 2 KiB range of blocks). Reason: simpler format and code; 10 bits/key, k = 7, double hashing (Kirsch-Mitzenmacher).
4. **SSTable footer is 56 bytes with its own CRC**; index entries use the full last key of a block, not a shortened separator. Reason: corruption of the footer is detected, separator shortening saves a few bytes per block for extra code.
5. **No snapshot API, forward-only iterators, no compression.** Iterators pin an immutable `Version` + memtables, which keeps their files alive and removes the need to track live snapshot sequence numbers in compaction. Compression off on both engines in the benchmark anyway.
6. **Files owned by `shared_ptr<FileMeta>`**; the last owner of an obsolete file unlinks it. Reason: RAII instead of manual version refcounts; crash leaves only orphans, which `Open` garbage-collects.
7. **Flush outputs always go to L0** (LevelDB sometimes pushes them to L1/L2). Reason: keeps the L0 invariant (only flushes create L0 files, ordering by file number) trivial.
8. **Defaults equal LevelDB 1.23 defaults** (4 MiB buffer, 4 KiB blocks, 2 MiB files, 10 MiB L1, x10, triggers 4/8/12, 8 MiB cache, 1000 files, Bloom 10 bits set explicitly on both). Reason: like-for-like comparison.
9. **Env abstraction with an in-memory `FaultEnv`** that models unsynced data and unsynced directory operations. Reason: real kill -9 cannot test fsync semantics; simulated power loss can, in thousands of fast deterministic cycles. Limits (no reordering, no torn sectors) stated in README.
10. **Crash campaign sizes**: >= 640 real kill -9 runs (300 timed + 17 failpoint sites x 20) and >= 5,000 simulated power-loss cycles, versus the minimum of 300 I had set at the start. Reason: every ordering boundary gets its own counted runs; a random-time kill alone cannot reach them.
11. **Ack protocol for kill tests**: the writer writes `<thread> <index> <bg-state>\n` to a pipe after each returned write; the harness owns the pipe so the acknowledged prefix survives the kill. Verification is exact (state equals the std::map model at the recovered counter), not just "acked keys present".
12. **fillrandom uses a permutation of keys** (each key once) so readrandom has a 100% hit rate on both engines. db_bench draws with replacement.
13. **Benchmark scale** N = 5M x 100 B values, 5 interleaved reps, both engines pinned to cores 13-14, load average logged. Page cache is warm (no root for drop_caches); stated in README.
14. **LevelDB comparison target**: conda-forge 1.23 (GCC 15.3) as primary, plus a clang `-O2` source build as control; if they differ by more than 10% on fillrandom/readrandom the control becomes primary.
15. **CRC32C with runtime dispatch** (SSE4.2 intrinsic, slicing-by-8 fallback), no `-march=native`. CRC masking constants credited to LevelDB/Snappy framing.
16. **Known ceilings kept on purpose**: one DB mutex (reads copy three `shared_ptr`s under it), MANIFEST rewritten only at open, single background thread. Listed in DESIGN.md as upgrade paths.
17. **Dependency manifest**: `environment.yml` (conda, versions as installed in the shared env swecy) and `requirements.txt` (plot scripts). No Docker needed.
18. **Option `strict_recovery`** (default true) instead of a LevelDB-style `paranoid_checks`: names what it does (fail `Open` on a corrupt MANIFEST or non-last WAL).
19. **`DB::SetAutoCompactions(bool)`** (step 2). The stall test using timing could not tell the L0 stop rule from the 1 ms slowdown rule (mutation `l0_stop_never_stalls` survived). With automatic compaction paused nothing drains L0, so a writer must block for good at `l0_stop` and continue when compaction is allowed again: deterministic. Reason: one small public method (RocksDB has the same idea) beats a test-only hook; the benchmark step can use it too.
20. **Crash campaign top-up** (step 2). `run_crash.py` adds timed runs until 60 kills landed in a flush and 60 in a compaction; it aims the extra runs at the (policy, threads) pair that hit flushes most often. So the final timed mix is not the 150/100/50 of the base plan (see counts below). Reason: a flush is short, so kills landing inside one are rare (63 of 600 timed kills); honest counts are reported instead of forcing the mix.
21. **`model_test` and `crash_sim_test` run on the in-memory `FaultEnv`**, not the disk. Reason: 1,000 seeds with compaction took 2,262 s on disk (step 1, no compaction ops) and 380 s now; the real-disk paths are covered by `db_test`, `compaction_test` and the kill -9 campaign.

22. **The clang-built control is the primary comparison** for fillrandom/readrandom, because it fails the 10 % check against the conda build (0.86x). Conda numbers stay in every table.
23. **E1 extended to 9 reps and the mmap probe to 9 reps** because the 5-rep spread was 3-4x on a loaded host; no rep was dropped.
24. **Paired per-rep ratios** (`results/paired_ratios.csv`) are reported next to ratios of medians, since the interleaved runs of one rep saw almost the same load.
25. **No further src/ optimisation** (rotation sync, pread zero-fill): neither fillrandom nor readrandom is below 0.5x, and each src change would cost another full re-verification.
26. **E4 includes the pread configuration** of this engine and of the control, because the default mmap path bypasses the block cache.

27. **No new crash campaign in step 4.** The kill -9 campaign (1,104 runs), the power-loss runs and the mutation checks ran on `337b428`, and `git diff 337b428 HEAD -- src include bench` is empty. A rerun would test the same bytes. To make the numbers traceable from `results/` I committed the log of that run (`results/verification/verify_all.txt`) and `scripts/collect_verification.py`, which parses it into `results/verification.json`.
28. **Paired ratios lead in the README, medians second.** The medians of E1 (1.04x, 1.21x on fillrandom) look better than the paired medians (0.99); the paired ratio compares two runs that saw the same load, so I put it first and say so.
29. **The two probe binaries have a build script** (`scripts/build_probes.sh`): the pre-optimisation engine is the current tree with the `src/` and `include/` part of `383ef93` reversed. Check: callgrind on the rebuilt binary gives 3.204 G instructions against 3.201 G for the original probe (0.1 %), `results/profile/callgrind_basecheck.txt`.
30. **Core pinning is overridable** (`LSM_CORES`, `LSM_BENCH_CORES`, `--cores`), because a reader's machine may not have cores 13 and 14. Defaults stay 13,14.
31. **Fresh-clone acceptance test is a script** (`scripts/fresh_clone_test.sh`, result `results/fresh_clone.json`), so the "builds and tests in under 10 minutes" claim has a file behind it. It runs the dev preset with 100 model seeds and 500 power-loss cycles.
32. **Process wording removed from tracked files** (SPEC, PROGRESS, comments, `.gitignore` header); the SPEC keeps the plan as written otherwise. `scripts/step2_checks.sh` is deleted (subsumed by `scripts/verify_all.sh`, formerly `step3_checks.sh`).

## Log
- 2026-12-10: homework done (LevelDB docs, formats, db_bench defaults checked; swecy toolchain smoke-tested: clang++ 23 + gtest + benchmark + leveldb link, ASan/UBSan/TSan work; CRC32C vectors recomputed independently; fdatasync measured at about 12 ms on this host at load 41). SPEC.md, .gitignore, LICENSE, environment.yml, requirements.txt, PROGRESS.md written.

## Step 1: core engine (M1, M2, M3, non-compacting half of M4)

Commits: `dea119e` M1 (API, build, util, Env, WriteBatch), `d29e12b` M2 (WAL, skip-list memtable, group commit),
`51eea28` M3 (SSTables, Bloom, caches), `d1d8164` M4 first half (VersionEdit/VersionSet, MANIFEST + CURRENT, recovery,
flush path, model and DB tests), plus the verification scripts below. Flushes all go to L0; compaction comes in step 2.

Acceptance runs (cores 13-14, host load average 30-60 from other users, recorded per run):
| Check | Command | Result |
|---|---|---|
| zero warnings | build uses `-Wall -Wextra -Wpedantic -Werror` | builds on dev, asan, tsan, fuzz |
| ctest dev | `scripts/run_tests.sh dev` | 10/10 pass, 39 s (`logs/ctest_dev.log`) |
| ctest asan | `scripts/run_tests.sh asan` | 10/10 pass, 98 s (`logs/ctest_asan.log`) |
| ctest tsan | `scripts/run_tests.sh tsan` | 10/10 pass, 0 ThreadSanitizer reports (`logs/ctest_tsan.log`) |
| model_test asan | `scripts/run_model.sh asan 1000` | seeds 1..1000 x 5,000 ops, exit 0/0, 2262 s, load 38 |
| model_test tsan | `scripts/run_model.sh tsan 100` | seeds 1..100 x 5,000 ops, exit 0/0, 433 s, load 42 |
| fuzz, 5 targets x 60 s | `scripts/run_fuzz.sh 60` | all OK, no crash file (executions: block 6.6M, table 11.0M, log 3.4M, version_edit 8.5M, write_batch 16.0M) |
| 200 reopen cycles | `DbTest.TwoHundredReopenCycles` (in `db_test`) | pass, L0-only trees, 21 s |
| golden table | `TableTest.GoldenFiveEntryTable` | bytes equal `LSM_GOLDEN_HEX` and the hex dump printed in `docs/FORMAT.md` 7.1 |
| group commit, 8 threads x 10k, kEveryWrite | `LSM_GROUP_COMMIT_FULL=1 build/dev/db_test --gtest_filter=SyncTest.GroupCommitSharesFsyncs` | 80,000 puts, 16,044 groups, 16,047 fdatasyncs (< 80,000), mean group 4.99, 298 s at load 34 (`logs/group_commit_full.log`) |
| mutation check | `python3 scripts/mutation_check.py` | 16 of 16 deliberate bugs caught by the named tests (`logs/mutation.log`) |

`scripts/model_campaign.sh` runs the two model campaigns back to back (asan 1000 seeds, tsan 100 seeds).

### Findings
- The first mutation log (11:34) showed `batch_count_not_checked` as BUILD-ERROR: that was an older version of the
  mutation script. With the committed script the mutation compiles and `wal_test` catches it (killed). Rerun of all 16: all killed.
- fdatasync costs about 12 ms here; at that cost a plain 8 x 10k run takes 5 minutes, so the default test uses 8 x 1k
  (`LSM_GROUP_COMMIT_FULL=1` selects the spec's 8 x 10k). Mean group size is about 5 for 8 writers.
- A host reboot at about 13:53 killed an earlier model campaign (empty logs); the numbers above are from the rerun.

Known state for step 2: `CompactRange` is accepted but only flushes; no L0 stalls; `model_test` skips compaction ops.

## Step 2: compaction and crash safety (rest of M4, M5)

Commits: `80362bc` M4 (leveled compaction, trivial moves, L0 stalls, `CompactRange`, failpoint hooks), `ff90bf6` M5 (`FaultEnv`,
crash workload, `crashtool`, `run_crash.py`, `crash_sim_test`, `FORMAT.md` edits, first `DESIGN.md`), `98b1755`
(`SetAutoCompactions`, the deterministic L0 stop test, fix of the shadowed-version mutation), and the commit that adds
`results/crash/` and these notes. An earlier attempt had written M4 and M5; this run found two mutations still alive
(see Findings), fixed them, and reran every acceptance run on commit `98b1755` (all numbers below). Cores 13-14; host
load average 45-100 from other users, recorded per run.

| Check | Command | Result |
|---|---|---|
| zero warnings | build with `-Wall -Wextra -Wpedantic -Werror` | dev, release, crash, asan, tsan all build |
| ctest dev / asan / tsan | `scripts/run_tests.sh dev asan tsan` | 12/12 pass on each (59 s, 78 s, 103 s); 0 ThreadSanitizer reports  |
| model_test asan, compaction ops on | `scripts/run_model.sh asan 1000` | seeds 1..1000 x 5,000 ops, exit 0/0, 380 s, load 45 |
| model_test tsan | `scripts/run_model.sh tsan 100` | seeds 1..100 x 5,000 ops, exit 0/0, 97 s, load 46 |
| 5b power loss, asan | `LSM_CRASH_SEEDS=500 LSM_CRASH_CYCLES=10 build/asan/crash_sim_test` | 5,000 crash/recover cycles, 0 violations; 4,208 died mid-operation, 2,333 lost acknowledged-but-unsynced ops (kNever/kInterval only), 25,404 compactions+trivial moves and 13,632 flushes ran before the crashes |
| 5b power loss, tsan | same with 100 seeds on `build/tsan` | 1,000 cycles, 0 violations, 0 races |
| 5b mutation checks | `python3 scripts/mutation_crash_sim.py` -> `results/crash/mutation.json` | clean build passes 5,000 cycles; removing the SST fdatasync, the MANIFEST fdatasync or the old-WAL sync at rotation each fails at seed 1 (cycle 1-2) |
| 5a kill -9 campaign | `python3 scripts/run_crash.py calibrate && python3 scripts/run_crash.py run` -> `results/crash/summary.json` | see below: 944 counted kill -9 runs, 0 violations, commit `98b1755`, 3,321 s |
| lib mutation check | `python3 scripts/mutation_check.py` -> `logs/mutation_step2.log` | 24 of 24 deliberate bugs caught by the named tests (16 from step 1, 8 for compaction, stalls and MANIFEST edits) |

### 5a: real kill -9 campaign (`results/crash/summary.json`, per-run lines in `results/crash/runs.jsonl`)
- Total **944 kill -9 runs, 0 violations**: 600 timed + 344 counted failpoint runs, on the engine at commit `98b1755`
  (`engine_sources_dirty: false`), cores 13-14, two lanes, load average 97 at the start and 61 at the end (mean 58).
  Every run was verified after the kill: acknowledged writes present, state equal to the exact model of the recovered
  counter, `VerifyIntegrity`, no orphan/missing file, and the DB accepts new writes. Chains of up to 20 runs reuse one directory.
- Timed runs (release build, no failpoints; SIGKILL after uniform random 30-3,000 ms): 600 = by policy `kEveryWrite` 310, `kNever` 120,
  `kInterval` 170; by threads 1 thread 200, 4 threads 400. The base plan (300: 150/100/50) was extended by the top-up rule (decision 20).
  `bg-state` of the last acknowledgement: compaction 372, flush 63, idle 165 (the spec asked for >= 60 kills during a flush and >= 60 during
  a compaction: both met).
- Failpoint runs (crash build, `LSM_FP=site:n`; a run counts only if the child died of SIGKILL and printed its `FAILPOINT` line): all 17 sites
  have >= 20 counted runs: 20 each, except `compact_trivial_move_before_manifest` 24 (two extra attempts did not reach the site within the 90 s
  limit, were verified OK and are not counted). Policy per site: `kNever` for 12 sites, `kEveryWrite` for `wal_after_write_before_sync`, `kInterval` for `flush_mid_sst`,
  `manifest_written_before_sync`, `flush_manifest_done_before_wal_delete` and `recovery_after_flush_before_wal_delete` (`failpoint_policy_by_site` in `summary.json`). The two recovery sites are double crashes (a timed kill first, then a kill inside `Open`).
- `kill -9` does not lose page-cache data, so this campaign shows process-crash safety and ordering at every failpoint; what an `fsync` buys is
  shown by the power-loss simulator (5b), which has the limits listed in `docs/DESIGN.md` section 7.

### Findings (step 2)
- **Two mutations were alive** at the start of this run: `shadowed_versions_kept_by_compaction` (the mutated line left a variable unused, so it did not
  compile under `-Werror`; the mutation now disables the check with `if (false && ...)`) and `l0_stop_never_stalls` (the old stall test used timing, and
  the 1 ms slowdown rule alone kept L0 bounded). New test `CompactionTest.WriterBlocksAtL0StopUntilCompactionDrainsIt` pauses automatic compaction,
  shows the writer frozen with exactly 4 L0 files, then resumes. Both mutations are now caught by `compaction_test`.
- The failure line printed by a power-loss mutant is not identical from run to run (the background thread's timing differs), so a mutant is judged by
  "the 500-seed suite fails", not by the exact message. The clean build passed 5,000 cycles in all three runs of this step.
- `model_test` on `FaultEnv` is about six times faster than the step-1 disk version, so the 1,000-seed asan run now includes compaction ops, partial
  `CompactRange` and crash-style reopen in 380 s.
- Real kills landing inside a flush are rare (63 of 600 timed kills, 10 %), because a flush is short; trivial moves are rare too (2 of 346 failpoint
  attempts did not reach their site in 90 s). The failpoint runs cover these boundaries exactly instead.

## Step 3: benchmarks and tuning (M6)

Commits: `383ef93` (mmap table reads, faster `Hash64`, benchmark driver `bench/`, LevelDB adapter, control build, `run_bench.py`,
`plot.py`), `5fcd618` (full re-verification of steps 1-2 on the changed engine), `d227a9d` (campaign driver) and the commit that adds
`results/` (raw runs, `summary.csv`, `paired_ratios.csv`, `control_check.json`, `micro.json`, figures, tables, profiles) and these notes.
An earlier attempt of this step had already run the whole campaign (E1-E7, micro, probes); this run reused those raw files (the driver skips
finished runs), added the paired-ratio output, the callgrind profiles and the rotation probe for sequence B, and wrote the notes.
No file under `src/`, `include/` or `tests/` changed after `383ef93`; the re-verification below ran on `337b428`, which has identical sources.

### How the numbers were produced
Everything runs on cores 13-14 (`taskset`), one foreground thread and one background thread per engine, `/proc/loadavg` written before and after
every run. Commands (all from the repo root, `E=~/miniconda3/envs/swecy`):
`PYTHONNOUSERSITE=1 $E/bin/python scripts/run_bench.py {check,e1,mmap,rotprobe,e2,e3,e4,e5,e6,e7,micro,summarize}`, `scripts/bench_campaign.sh`
(the whole sequence), `scripts/bench_extend.sh` (E1 and the mmap probe from 5/3 to 9 reps), `scripts/plot.py`, `scripts/profile_get.sh`
(callgrind), `scripts/build_leveldb_control.sh`. `summary.csv` and `paired_ratios.csv` are regenerated from `results/raw/*.jsonl` by
`run_bench.py summarize`; figures and tables by `plot.py`.
The host load average was 18-60 (from other users) during the campaign. It moves the absolute numbers by 2-3x between repetitions (E1
fillrandom of this engine: 49k ops/s at load 59, 190k ops/s at load 23), so only ratios between engines measured back to back are quoted.

### Acceptance
| Check | Result |
|---|---|
| both adapters pass the verification pass at N = 1M | `results/raw/verify.jsonl`: lsm, conda LevelDB and control LevelDB, after fillrandom and again after overwrite, `wrong = 0` in every verify run; readrandom hit rate 100 %, readmissing 0 % |
| E1 has >= 5 interleaved reps | 9 reps (5 planned, extended to 9 because the spread was wide) |
| control LevelDB within 10 % of conda LevelDB | **no**: the clang -O2 source build is 0.86x of the conda (GCC 15) build on both fillrandom and readrandom (`results/control_check.json`). So the control is the primary comparison for fillrandom and readrandom (same compiler and flags as this engine), the conda numbers are shown next to it |
| every number in `summary.csv` comes from `run_bench.py` and `results/raw/*.jsonl` | yes, 200 rows (`run_bench.py summarize`) |
| micro-benchmarks | `results/micro.json` (Google Benchmark, 5 reps): CRC32C hardware 12.2 GB/s (software 2.8 GB/s), memtable insert 363 ns, Bloom probe 15 ns, block seek 113 ns (32 entries) to 170 ns (1,024 entries) |
| unit/model/crash re-verification on the final sources (`scripts/verify_all.sh`, run as `step3_checks.sh` at the time, log committed as `results/verification/verify_all.txt`, commit `337b428`) | ctest 12/12 on dev, asan, tsan; model_test asan 1,000 seeds and tsan 100 seeds exit 0/0; fuzz 5 targets x 60 s clean; 5,000 + 1,000 simulated power-loss cycles, 0 violations; 3 FaultEnv mutations caught; **1,104 kill -9 runs (760 timed, 344 counted failpoint, all 17 sites >= 20), 0 violations** (`results/crash/summary.json`); 26 of 26 library mutations caught |
| no `src/` change after the re-verification | `git diff 337b428 HEAD -- src include bench` is empty; `tests/`, `testutil/` and `CMakeLists.txt` differ only in four comments and one option description (step 4 removed the word "step" from them) |

### E1: headline comparison (N = 5M, 100 B values, R = 1M, 9 interleaved reps, `sync = false`, compression off, warm page cache)
Median ops/s over 9 reps (min-max in `results/tables/e1.md`); "paired" = median over the 9 reps of lsm/LevelDB inside one rep (`results/paired_ratios.csv`).
| workload | lsm-engine | LevelDB conda | LevelDB control (clang) | lsm / conda (medians) | lsm / control (medians) | paired lsm / conda | paired lsm / control |
|---|---|---|---|---|---|---|---|
| fillseq | 295,800 | 596,400 | - | 0.50 | - | 0.54 | - |
| fillrandom | 98,700 | 94,950 | 81,490 | 1.04 | 1.21 | 0.99 (0.65-1.37) | 0.99 (0.53-2.35) |
| readrandom | 216,900 | 237,800 | 204,900 | 0.91 | 1.06 | 1.00 (0.79-1.53) | 1.25 (0.82-1.54) |
| readmissing | 522,800 | 467,600 | - | 1.12 | - | 1.14 | - |
| readseq | 10.98M | 16.89M | - | 0.65 | - | 0.70 | - |
| overwrite | 80,450 | 78,190 | - | 1.03 | - | 0.90 | - |
| deleterandom | 351,100 | 745,900 | - | 0.47 | - | 0.52 | - |
Write amplification (bytes handed to `write(2)` / user bytes, includes settle): fillrandom 8.20 vs 8.10 (conda) vs 8.14 (control); fillseq 2.19 vs 2.19;
overwrite 9.77 vs 9.10; deleterandom 11.17 vs 9.66. Space amplification 1.00 vs 1.01 (fillrandom), 1.20 vs 1.21 (overwrite). p99 latency
(us): fillrandom 4.3 vs 5.3, readrandom 9.4 vs 9.7, overwrite 4.8 vs 9.9.
Spread: max/min over reps is 3.9x for this engine's fillrandom (48.8k-190k) and 3.9x for LevelDB's: all of it follows the host load (reps 0-4 ran
at load 45-60, reps 6-8 at 20-25). The spec asks for a rerun when the spread exceeds 1.5; the host never got quiet enough, so I added reps instead and
report the paired ratios with their ranges. Reps with load < 35 on both engines (6, 7, 8; chosen by load, not by outcome, but after seeing the data):
fillrandom lsm/conda 1.23, 1.14, 0.70, lsm/control 0.90, 0.99, 1.23; readrandom lsm/conda 1.05, 1.00, 1.06, lsm/control 1.08, 1.25, 1.50.
Reading: on random writes and random reads this engine is within noise of LevelDB 1.23 (ratio about 1.0 +/- 0.3 per rep); I do not claim it is faster.
Both ratios >= 1 against the control (the primary comparison, whose compiler flags equal this engine's) but ~0.9-1.0 against the conda build on reads.
Clearly worse: fillseq 0.5x, deleterandom 0.5x, readseq 0.65-0.7x (below). Not the headline workloads, and not gated by the spec.

### Why fillseq (and deleterandom) are about 0.5x: the old-WAL fdatasync at rotation
`rotprobe` (`run_bench.py rotprobe`) runs fillseq and sequence B with three binaries interleaved: lsm, `lsm-norot` (a probe build,
`cmake -DLSM_MUTATE=NO_ROTATE_SYNC`, which is the existing test-only mutation knob: the old WAL is not fdatasynced when the memtable rotates) and LevelDB.
fillseq, 7 reps: lsm 416k, lsm-norot 589k, LevelDB 608k ops/s (medians; paired lsm-norot/lsm 1.31, lsm/LevelDB 0.68, lsm-norot/LevelDB 0.88).
So about two thirds of the fillseq gap is that one fdatasync of a 4 MiB file per rotation (174 rotations for 5M keys; (12.0 s - 8.5 s) / 174 is about 20 ms per rotation at this load, an estimate).
It is kept on purpose: it is rule 3 of FORMAT.md/DESIGN.md that bounds the loss of `kNever` to the last WAL, and removing it is mutation (c) of the 5b power-loss
suite, which fails at seed 1. LevelDB does not sync the old log under `sync = false`. I did not move the sync into the background thread (it would change
the write path, which means rerunning the 1-hour kill -9 campaign and the whole suite) because no milestone gate is missed (see M6 rule); it is the first upgrade path
listed for step 4. The same probe on sequence B (5 reps, `results/raw/rotprobe.jsonl`) shows the cost is small elsewhere: paired lsm-norot/lsm is 1.02 (fillrandom), 1.08 (overwrite),
1.05 (deleterandom, range 0.79-1.88), 1.02 (readrandom), 0.97 (readseq). So the rotation sync does **not** explain deleterandom (lsm/LevelDB 0.68 in this probe, 0.52 in E1;
lsm-norot/LevelDB 0.80) nor readseq (0.72, 0.66): for deleterandom the likely cause is the writer stalls (0.2-1.4 s of 1.5-6 s, `stall_micros`), which I did not trace further;
for readseq it is probably the per-entry cost of the block iterator (ParseNext/Decode are 24 % of the Get profile), not investigated.

### Profiling pass and optimisations (every one, with numbers)
The first probe (before any optimisation, binary kept as `data/lsm_bench_base`, label `lsm-base`) had this engine at 0.67x of the conda LevelDB on
readrandom (161k vs 239k, N = 2M, `results/raw/opt_base.jsonl`), 0.46x of LevelDB on readseq, and about 0.85x on fillrandom: below the 0.5x gate on nothing, but
close enough on reads that I profiled. callgrind, 200,000 random Gets on a 200,000-key DB (`scripts/profile_get.sh`, `results/profile/callgrind_*.txt`, instruction counts, so load-independent):
| binary | Ir | notes |
|---|---|---|
| base (pread + block cache, old Hash64) | 3.201 G | `memset` 539 M (16.9 %: every block read zero-fills a 4 KiB buffer), `Hash64` 256 M (8.0 %) |
| final, `mmap_reads` on (default) | 2.237 G (-30 %) | no `memset`, no block copy, `Hash64` 109 M (4.9 %) |
| final, `--mmap=0` (pread path kept) | 2.995 G (-6.4 % vs base) | only the Hash64 change applies; `memset` still 539 M |
1. **Reads through mmap** (`Options::mmap_reads`, default on). Evidence for the idea: LevelDB maps its tables too; the control built with mmap off (`leveldb-ctl-nommap`)
   reads at 105k ops/s versus 205k with mmap (E1 medians), the same as this engine with pread. Result (probe `mmap`, 9 reps, N = 2M, paired): readrandom
   lsm/lsm-base 1.91 (range 1.22-2.61, 9 of 9 reps faster), readseq 1.65, fillrandom 1.18 (0.64-1.65, i.e. noise); lsm/lsm-pread readrandom 1.79.
   Wall-clock readrandom median 265k vs 155k (base). Kept.
2. **`Hash64` loads a word with one `memcpy` instead of an 8-iteration byte loop** (7 % of a Get in the first profile; the value is unchanged, so Bloom bits and shards are
   identical). callgrind: Hash64 256 M -> 109 M Ir on the mmap path; whole-run Ir -6.4 % on the pread path. Kept.
3. Not done, evidence only: the pread path zero-fills every block buffer (539 M Ir, 17-18 %). It is not the default path, and any `src/` edit would force the full
   re-verification again; listed in DESIGN.md as an upgrade path.
4. Not done: moving the rotation fdatasync off the write path (section above).
The block cache does nothing for mapped tables (the page cache is the cache): E4 therefore also reports the pread configuration (`lsm-nommap`) and
LevelDB with mmap off, and the plot says so.

### E2-E7 results (3 reps, 2 reps for E7; load 18-60; full tables in `results/summary.csv`, plots in `results/figures/`)
- **E2 value size** (about 600 MB of user data each; paired lsm/LevelDB median, fillrandom / readrandom): 16 B 0.90 / 1.02, 100 B 0.80 / 0.94, 1,000 B 1.00 / 1.13, 4,000 B 0.68 / 1.33.
  Reads of large values are faster here (mmap, no block copy); writes of 4 KB values are slower (2,349 vs 3,196 ops/s, median), cause not investigated.
- **E3 Bloom filter** (readmissing, lsm): bits 0 / 5 / 10 / 16 give 244k / 695k / 895k / 786k ops/s; measured false-positive rate 0.0919 / 0.00821 / 0.00045 for 5 / 10 / 16 bits
  against theory 0.0918 (k = 3) / 0.00819 (k = 7) / 0.00046 (k = 11). So the filter works as designed and the 16-bit point being slower than 10 bits is noise.
  Without a filter, lsm readmissing is 0.66x of LevelDB (244k vs 369k), with 10 bits 1.37x.
- **E4 block cache** (readrandom, warm OS page cache): 0.5 / 8 / 64 / 512 MiB barely change anything because a miss costs a `memcpy` from the page cache, not a disk read; the
  mmap path (no block cache) is 1.3-2.2x faster than pread + cache at every size. Honest conclusion: with a warm page cache this experiment cannot show the value of a block
  cache; no cold-cache run is possible without root.
- **E5 durability** (writes/s median): kNever 123k / 141k / 88k / 137k / 111k and kInterval(100 ms) 154k / 161k / 81k / 147k / 86k at 1 / 2 / 4 / 8 / 16 threads (flat: noise, no
  scaling on 2 cores); kEveryWrite 147 / 206 / 171 / 572 / 960 (mean commit group 1.0 / 1.4 / 2.5 / 4.9 / 10.1, so group commit shares fdatasyncs); LevelDB sync = true 92 (1 thread) and 510 (8 threads),
  sync = false 129k / 101k. fdatasync is about 7 ms per commit here, p99 for kEveryWrite 32-103 ms.
- **E6 compaction design** (fillrandom / fillseq, 2M keys): `write_buffer_size` 1 / 4 / 16 MiB gives fillrandom 43k / 116k / 238k ops/s and write amplification 11.2 / 6.9 / 5.7
  (min-overlap picking, trivial move off); trivial move halves fillseq write amplification (4.04 -> 2.17) and raises its throughput 1.3-1.9x; min-overlap vs round-robin picking
  changes write amplification by 1-2 % at 4 and 16 MiB (6.86 vs 6.93, 5.71 vs 5.84) and 11 % at 1 MiB (11.2 vs 12.5); its throughput differences are inside the noise (3 reps).
- **E7 long run** (20M keys, 2 runs each): lsm 46.2k ops/s (36.5k-55.8k), LevelDB 35.3k (33.4k-37.2k), write amplification 11.9 vs 11.7, space amplification 1.00 vs 1.01.
  `results/figures/e7_long_run.png` (and panel b of the key plot): after the first 100-200 s both engines spend long stretches at about 700 writes/s (the 1 ms L0
  slowdown rule) followed by bursts of 50k-250k in one second when compaction clears L0; it is the same sawtooth in both engines because both implement the same L0 triggers (8 slowdown, 12 stop).
  The lsm runs happened at lower load on average (37 vs 47), so the 1.3x is not a claim.

### Findings
- The conda LevelDB build is 1.16x faster than a clang -O2 source build of the same 1.23 source (both fillrandom and readrandom, 9 reps), so the choice of baseline moves the headline ratio by 16 %.
  Both are reported; the control is primary per the spec rule.
- Throughput of every engine is dominated by the host load average (2-3x between reps). Only paired, interleaved ratios are meaningful, and even they range 0.5-2.3 per rep.
- `stall_micros` (this engine, writers blocked on L0 stop/slowdown or a full immutable memtable) is 0.2-1.4 s of a 1.5-6 s deleterandom and 2-8 s of a 10-30 s fillseq; the LevelDB adapter has no
  equivalent counter, so the stall share could not be compared.
- LevelDB's settle phase (polling stats until unchanged for 3 s) is 3-16 s per run versus 0.02-17 s for this engine; settle is excluded from throughput and included in write amplification, as the protocol says.

## Step 4: documentation, final checks, wrap-up (M7)

Commits: `901d6d5` (process wording removed from SPEC/PROGRESS/comments, DESIGN section 9 with the measured trade-offs, verification summary
script and committed log, probe build script, fresh-clone script, `verify_all.sh`), `dd4ab97` (README), and the commit that adds
`results/fresh_clone.json` and these notes. Cores 13-14, host load average 21-34 during this step.
An earlier attempt of this step was cut off before anything was committed; this run found a clean tree and no running jobs, and did the work below.

### What was done
- **README.md** in the six-section layout: introduction with the headline result, overview (features, Mermaid architecture, format summary,
  method), E1 table with paired ratios, the key plot, the rotation-sync probe, the optimisations with callgrind numbers, E2-E7, micro, crash
  safety table, "What didn't work", tech stack, getting started, contributing, conclusion with limits. Every number is taken from a file under
  `results/` (the E1/E2-E7 tables from `results/summary.csv`, `paired_ratios.csv`, `tables/*.md`, `micro.json`, `profile/*.txt`; crash numbers from
  `results/crash/*.json` and `results/verification.json`) and the command is named next to it. The only numbers computed in the README text are the
  Bloom false-positive formula values (the same formula `scripts/plot.py` draws) and the 700 writes/s median and burst maxima of E7, which come from
  the per-second series in `results/raw/e7.jsonl` (median of seconds 300 and later).
- **docs/DESIGN.md**: header updated, section 9 added (each design choice next to its measurement), MANIFEST size from E7 (0.96 MB) filled in.
  **docs/FORMAT.md** needed no change (golden table and hex dumps unchanged since step 1).
- **Verification evidence in results/**: `scripts/collect_verification.py` parses the verification log of commit `337b428` (`results/verification/verify_all.txt`)
  into `results/verification.json`: ctest 12/12 on dev, asan, tsan; model_test asan 1,000 seeds (548 s) and tsan 100 seeds (119 s); five fuzz targets 60 s each
  (2.2M-13.8M executions); power loss 5,000 cycles asan and 1,000 tsan, 0 violations; 3/3 missing-sync mutations caught; 26/26 library mutations caught.
- **Fresh-clone test** (`scripts/fresh_clone_test.sh` -> `results/fresh_clone.json`, on `dd4ab97`): clone, build `dev` (32 s), `run_tests.sh` with 100 model
  seeds and 500 power-loss cycles (31 s), 12/12 pass, 63 s in total (limit 600 s), load 21-33.
- **Probe binaries** are rebuilt by `scripts/build_probes.sh` (decision 29); verified by callgrind (3.204 G against 3.201 G instructions) and by a clean rebuild of the
  `NO_ROTATE_SYNC` probe (34 compile commands carry the knob).
- **Scrubbing**: tracked files carry no process wording, placeholders or résumé-style text (checked with `git grep`; the remaining hits are the C++ words "owner" in the sense of shared ownership and `cv` for condition variables).

### Findings
- The E7 plot's panel (b) is a 15 s moving average, so the "17k-34k writes/s" band that the plot shows is the average of ~720 writes/s seconds and bursts; the raw per-second
  series (median 704-737 writes/s after 300 s, busiest second 132k-252k) is what README and DESIGN quote.
- `readseq`, `deleterandom` and the 4,000-byte fillrandom are still untraced; they are listed in README "What didn't work" and "Limits".
- No source file changed in this step, so no re-verification was needed (`git diff 337b428 HEAD -- src include bench` is empty).

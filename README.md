# lsm-engine

An embeddable, persistent, ordered key-value store written from scratch in C++20: write-ahead log, skip-list memtable, SSTables with Bloom filters, leveled compaction and crash recovery, plus the harness I used to try to break it and to compare it with LevelDB.

## 1. Project Introduction

**What it is.** `lsm-engine` is a log-structured merge-tree storage engine. It stores byte-string keys and values in a directory and offers `Open`, `Put`, `Delete`, an atomic `Write(batch)`, `Get`, a forward `Iterator` and `Scan(range)`. A write goes to a checksummed write-ahead log and a skip-list memtable; a full memtable becomes an immutable, sorted, block-structured table file; a background thread merges table files level by level; a MANIFEST names the live files so that a restart is consistent. Every byte of every file format is written down in [`docs/FORMAT.md`](docs/FORMAT.md) and every trade-off in [`docs/DESIGN.md`](docs/DESIGN.md).

**The problem.** Databases hide what happens below `INSERT` and `SELECT`: how a write survives `kill -9` and power loss, why a read may touch many files, why writing one byte can cost ten bytes of disk traffic. I built the engine to understand those mechanisms well enough to explain each line, and I tested it the way a storage engine has to be tested: against a model, with deliberate bugs, with process kills at every ordering boundary, and with a simulated power cut.

**Why LevelDB as the yardstick.** LevelDB 1.23 is the well-known engine of the same design. I wrote the byte formats and algorithms myself (they are not compatible with LevelDB's) but kept its default sizes, so the benchmark compares two implementations of one design on identical settings.

**Headline result.** On two pinned cores of a shared, loaded host, with 5 million keys and 100-byte values, unsynced writes and a warm page cache, `lsm-engine` does about 99,000 random writes/s and 217,000 random point reads/s. Paired against LevelDB 1.23 inside the same repetition (9 interleaved repetitions) the median ratios are 0.99 on writes and 1.00 on reads against the conda-forge build, and 0.99 and 1.25 against a LevelDB I compiled with the same compiler and flags as this engine, so I read it as within noise of LevelDB on those two workloads and make no claim of being faster. Sequential fills, random deletes and full scans are clearly slower (0.5x to 0.7x). The engine survived 1,104 real `kill -9` runs and 6,000 simulated power-loss cycles without losing an acknowledged write or leaving an inconsistent state.

## 2. Project Overview, Features and Results

### Features

- Public API: `Open`, `Put`, `Delete`, atomic `Write(WriteBatch)`, `Get`, forward `Iterator` (consistent as of its creation), `Scan(start, end, limit)`.
- Write-ahead log with a CRC32C per record, three sync policies (`kNever`, `kInterval`, `kEveryWrite`) and group commit that lets concurrent writers share one `fdatasync`.
- Lock-free-for-readers skip-list memtable on an arena.
- SSTables with prefix-compressed blocks and restart points, one index block, a Bloom filter per file (10 bits per key by default) and a checksummed footer.
- Sharded LRU block cache, an LRU of open table readers, and an optional `mmap` read path (default) that serves blocks as zero-copy views of the mapped file.
- Leveled compaction on one background thread: L0 files merged as a closure, round-robin or minimum-overlap picking for deeper levels, trivial moves, tombstone dropping that checks deeper levels, L0 slowdown and stop rules.
- MANIFEST of version edits plus `CURRENT`; recovery replays the MANIFEST and then every newer WAL, and removes orphan files. Iterators pin a version, so files they read are not deleted under them.
- Statistics counters (write and read amplification, stalls, group sizes), `VerifyIntegrity()`, and a `lsm_dump` tool that prints SSTables, WALs and MANIFESTs.
- Test tooling: an in-memory file system that simulates power loss (`FaultEnv`), 17 named failpoints for `kill -9`, a model-based random test against `std::map`, five libFuzzer targets, and compile-time mutations that prove the tests can see a bug.

Not included on purpose: compression, snapshots, reverse iteration, column families, transactions, multi-process access, encryption, Windows and macOS.

### Architecture

```mermaid
flowchart LR
  C["client: Put / Delete / Write / Get / Iterator"] --> GC
  subgraph DB["DB object (one mutex)"]
    GC["group-commit leader"]
    MT["memtable (skip list)"]
    IM["immutable memtable"]
  end
  GC -->|"1. append record (+ fdatasync by policy)"| WAL[("WAL  NNNNNN.log")]
  GC -->|"2. insert"| MT
  MT -->|"full: rotate WAL"| IM
  IM -->|"flush (background thread)"| L0["L0 tables (may overlap)"]
  L0 -->|"compaction"| L1["L1 ... L6 (disjoint, 10x per level)"]
  L1 -->|"compaction"| L1
  L0 -.->|"edit"| MAN[("MANIFEST + CURRENT")]
  L1 -.->|"edit"| MAN
  C -->|"Get: memtable, immutable, L0 newest first, then one file per level"| R["read path"]
  R --> BF["Bloom filter per file"]
  BF --> BC["block cache or mmap'd file"]
```

A write is `append to WAL -> insert into memtable -> acknowledge`. Reads look at the memtable, the immutable memtable, every L0 file newest first and then at most one file per deeper level; the Bloom filter lets a lookup for an absent key skip a file without reading a data block. Compaction bounds that read cost and is paid for with write amplification. The ordering rules that make `kill -9` safe are in [`docs/DESIGN.md`](docs/DESIGN.md) section 6: a file is `fdatasync`ed before the MANIFEST names it, the MANIFEST edit is `fdatasync`ed before anything it obsoletes is deleted, the WAL being rotated out is `fdatasync`ed in full, and `CURRENT` is replaced by tmp file, sync, rename, directory sync.

Minimal use (links against the static library `lsm`, header directory `include/`):

```cpp
#include "lsm/db.h"

lsm::Options opt;                                   // defaults equal LevelDB 1.23's
opt.sync_policy = lsm::SyncPolicy::kEveryWrite;     // each commit group is fdatasynced
std::unique_ptr<lsm::DB> db;
lsm::DB::Open(opt, "/tmp/lsm-demo", &db);

db->Put({}, "user:1", "ada");
lsm::WriteBatch batch;                              // applied atomically, also after a crash
batch.Put("user:2", "grace");
batch.Delete("user:1");
db->Write({}, &batch);

std::string v;
db->Get({}, "user:2", &v);
db->Scan({}, "user:", "user;", 0, [](lsm::Slice k, lsm::Slice val) { /* ... */ return true; });
```

### On-disk format summary

Full byte-level description with golden hex dumps: [`docs/FORMAT.md`](docs/FORMAT.md). A golden test pins one table byte for byte and a separate pure-Python parser (`scripts/parse_sst.py`) decodes the same bytes without sharing code with the engine.

| File | Layout |
|---|---|
| internal key | `user_key | fixed64(seq << 8 | type)`; order: user key ascending, then newest version first |
| WAL / MANIFEST record | `masked_crc32c(len | payload)`, `len`, `payload`; the reader stops at the first bad record (no 32 KiB blocks) |
| WAL payload | one `WriteBatch`: `first_seq`, `count`, entries; one batch is one record, so it is atomic after recovery |
| SSTable | data blocks, one Bloom filter block, one index block, 56-byte footer with its own CRC and a magic number; every block ends with a 1-byte type and a masked CRC32C |
| block | prefix-compressed entries, a restart point every 16 entries, restart array, count |
| MANIFEST payload | version edits (`log_number`, `next_file_number`, `last_sequence`, add file, delete file, compact pointer); rewritten as one snapshot at every `Open` |

### Method

Everything below ran on one machine: a 24-core Intel Core Ultra 9 285K host with 156 GB RAM, Linux 6.8, shared with other users, clang++ 23.1.7, `-O2 -DNDEBUG`. The benchmarks and the crash campaigns were pinned to two cores (`taskset -c 13,14`), one foreground thread and one background thread per engine, never at the same time. The host load average was 18 to 62 during the benchmark campaign (it is written next to every run in `results/raw/*.jsonl`).

- **Workloads** (names follow `db_bench`, one driver for both engines, `bench/lsm_bench.cc`): fillseq, fillrandom (a seeded permutation, every key once, so readrandom hits 100 %), readrandom, readmissing, readseq, overwrite, deleterandom; N = 5,000,000 keys of 16 bytes with 100-byte values (about 580 MB of user data), 1,000,000 reads.
- **Same settings on both engines**: `sync = false`, no compression, 4 MiB write buffer, 4 KiB blocks, restart interval 16, 2 MiB files, 10 Bloom bits per key, 8 MiB block cache, 1,000 open files, same L0 triggers (4 / 8 / 12), checksum verification off on reads, a fresh directory per run on the same file system.
- **Interleaved repetitions**: repetition r runs engine A then B for even r and B then A for odd r. Median and min-max are reported, and, because the load moved the absolute numbers by 2 to 3 times between repetitions, also the **paired ratio** (lsm divided by LevelDB inside one repetition, median over repetitions).
- **Two LevelDB builds**: the conda-forge 1.23 (GCC 15.3) and a control, LevelDB 1.23 built from the GitHub tag with the same clang++ and `-O2 -DNDEBUG` as this engine.
- **Warm page cache**: I have no root, so I could not drop the OS cache. Read numbers measure the CPU path and the page cache, not the disk.
- **Metrics**: throughput, p99 latency, write amplification (bytes handed to `write(2)` during the phase including the settle time, divided by user bytes; same definition for both engines) and space amplification (on-disk blocks divided by live user bytes).

### Results

#### E1: the comparison with LevelDB (N = 5M, 100 B values, 9 interleaved repetitions)

Command: `python scripts/run_bench.py e1` (5 repetitions), `scripts/bench_extend.sh` (to 9), `python scripts/run_bench.py summarize` and `python scripts/plot.py`. Files: `results/summary.csv`, `results/paired_ratios.csv`, `results/tables/e1.md`, `results/raw/e1.jsonl`, `results/control_check.json`. Load average during the runs: 18 to 62 (host shared with other users). Ops/s are medians over the 9 repetitions; "paired" is the median of the per-repetition ratio, with its range.

| workload | lsm-engine | LevelDB (conda) | LevelDB (clang control) | lsm / conda, medians | paired lsm / conda | paired lsm / control |
|---|---|---|---|---|---|---|
| fillrandom | 98,700 | 94,950 | 81,490 | 1.04 | 0.99 (0.65 to 1.37) | 0.99 (0.53 to 2.35) |
| readrandom | 216,900 | 237,800 | 204,900 | 0.91 | 1.00 (0.79 to 1.53) | 1.25 (0.82 to 1.54) |
| readmissing | 522,800 | 467,600 | | 1.12 | 1.14 | |
| overwrite | 80,450 | 78,190 | | 1.03 | 0.90 | |
| fillseq | 295,800 | 596,400 | | 0.50 | 0.54 | |
| deleterandom | 351,100 | 745,900 | | 0.47 | 0.52 | |
| readseq (entries/s) | 10.98M | 16.89M | | 0.65 | 0.70 | |

- Write amplification on fillrandom: 8.20 (lsm), 8.10 (conda), 8.14 (control). Space amplification: 1.00 (lsm) against 1.01 (LevelDB). p99 latency of fillrandom: 4.3 us against 5.3 us; of readrandom 9.4 us against 9.7 us.
- **The control disagrees with the conda build by 14 %**: the clang build runs at 0.86x of the conda build on both fillrandom and readrandom (`results/control_check.json`), so the choice of LevelDB build moves the headline ratio by about 16 %. The control uses this engine's compiler and flags, so it is the primary comparison; both are shown.
- **The spread is large.** Fillrandom of this engine ranges from 48,800 to 190,300 ops/s over the 9 repetitions (3.9x; LevelDB 2.7x), following the host load (repetitions at load 45 to 60 against 20 to 25). My plan said to rerun when the spread exceeds 1.5x; the host never became quiet, so I added repetitions, kept every one and report the paired ratios with their ranges. The honest reading is "about 1.0, give or take 0.3 per repetition".

#### Key plot

![Key plot: (a) E1 medians with min-max bars and ratio labels, (b) throughput over time during a 20M-key fillrandom](results/figures/key_plot.png)

Panel (a) is E1 (log scale, bars are min-max over repetitions, labels are lsm / conda medians). Panel (b) is E7, 20,000,000 keys, two runs per engine, 15 s moving average (`python scripts/run_bench.py e7`, `python scripts/plot.py`, `results/raw/e7.jsonl`). In both engines the throughput falls into long stretches at about 700 writes per second (the 1 ms slowdown rule when L0 holds 8 or more files) with bursts when compaction clears L0 (the busiest second of a run completed 132,000 to 252,000 writes). The 700 and the burst sizes are the median and the maximum of the per-second counts in `results/raw/e7.jsonl` after the first 300 seconds. I did not make a claim from that run: this engine did 46,200 ops/s (36,500 to 55,800) against 35,300 (33,400 to 37,200) for LevelDB, but its runs happened at a lower host load (37 against 47 on average). Write amplification 11.9 against 11.7, space amplification 1.00 against 1.01. The MANIFEST reached 0.96 MB.

#### Where the gap on sequential workloads comes from

`python scripts/run_bench.py rotprobe` runs three binaries interleaved: this engine, a probe build without the old-WAL `fdatasync` at memtable rotation (`scripts/build_probes.sh`), and LevelDB. Files: `results/raw/rotprobe.jsonl`, rows `rotprobe` in `results/paired_ratios.csv`.

| fillseq (7 repetitions, medians) | ops/s | paired ratio |
|---|---|---|
| lsm-engine | 416,000 | 0.68 of LevelDB |
| lsm-engine without the rotation sync | 589,000 | 1.31 of lsm-engine, 0.88 of LevelDB |
| LevelDB | 608,000 | |

So about two thirds of the fillseq gap is one `fdatasync` of a 4 MiB file at every memtable rotation. I kept it: it is what bounds the loss under `kNever` to the last WAL, and removing it is one of the three deliberate bugs the power-loss suite catches at seed 1. On the other workloads the same sync changes the result by less than 10 % (paired lsm-without / lsm: fillrandom 1.02, overwrite 1.08, deleterandom 1.05, readrandom 1.02, readseq 0.97), so it does **not** explain deleterandom (0.52x) or readseq (0.70x); I did not trace those two.

#### Optimisations, each with evidence

The first probe had this engine at 0.67x of LevelDB on readrandom, so I profiled with callgrind (instruction counts, independent of host load): 200,000 random Gets on a 200,000-key database (`scripts/profile_get.sh`, `results/profile/callgrind_*.txt`).

| binary | instructions | notes |
|---|---|---|
| before any change (`pread` + block cache, old `Hash64`) | 3.201 G | 17 % in `memset` (every block read zero-fills a 4 KiB buffer), 8 % in `Hash64` |
| final, `mmap_reads` on (default) | 2.237 G (-30 %) | no `memset`, no block copy |
| final, `mmap_reads` off (`pread` path) | 2.995 G (-6.4 %) | only the `Hash64` change applies |

1. **Reads through `mmap`.** LevelDB maps its tables; a LevelDB control with `mmap` off ran readrandom at 105,500 ops/s against 204,900 with it. Paired over 9 repetitions at N = 2M (`python scripts/run_bench.py mmap`): readrandom 1.91x of the old engine (9 of 9 repetitions faster), readseq 1.65x, fillrandom 1.18x (range 0.64 to 1.65: noise).
2. **`Hash64` loads a word with one `memcpy`** instead of an eight-iteration byte loop: 256 M to 109 M instructions, same value, so Bloom bits are unchanged.
3. Not done: the `pread` path still zero-fills its buffers (17 % of its instructions); it is not the default path. Not done: moving the rotation sync off the write path (above).

`scripts/build_probes.sh` rebuilds the pre-change binary from the current tree; its callgrind count is 3.204 G (`results/profile/callgrind_basecheck.txt`), within 0.1 % of the original.

#### E2 to E7: sensitivity experiments

Commands: `python scripts/run_bench.py e2` ... `e6` (3 repetitions each), `e7` (2 runs). Every row is in `results/summary.csv`; plots in `results/figures/`. These rest on 3 noisy repetitions, so differences below about 30 % are not evidence.

| experiment | result |
|---|---|
| **E2 value size** (about 600 MB of data each), lsm / LevelDB paired median, fillrandom / readrandom | 16 B 0.90 / 1.02; 100 B 0.80 / 0.94; 1,000 B 1.00 / 1.13; 4,000 B 0.68 / 1.33 |
| **E3 Bloom filter** (readmissing ops/s of lsm; measured false-positive rate; formula (1 - e^(-k/b))^k) | 0 bits 244,400; 5 bits 695,400, 0.0919 (formula 0.0918); 10 bits 895,200, 0.00821 (0.00819); 16 bits 786,200, 0.00045 (0.00046). Without a filter lsm is 0.64x of LevelDB on readmissing, with 10 bits 1.37x |
| **E4 block cache** (0.5 / 8 / 64 / 512 MiB, uniform and Zipf 0.99) | the size barely matters with a warm page cache; the `mmap` path (no block cache) is 1.3 to 2.2x faster than `pread` plus cache at every size (`results/paired_ratios.csv`, rows `e4`) |
| **E5 durability** (writes/s, 1 / 2 / 4 / 8 / 16 threads) | `kEveryWrite` 147 / 206 / 171 / 572 / 960, mean commit group 1.0 / 1.4 / 2.5 / 4.9 / 10.1; `kNever` 123k / 141k / 88k / 137k / 111k and `kInterval(100 ms)` 154k / 161k / 81k / 147k / 86k (flat: no scaling on two cores); LevelDB `sync = true` 92 (1 thread) and 510 (8 threads) |
| **E6 compaction design** (2M keys) | write buffer 1 / 4 / 16 MiB: fillrandom write amplification 11.2 / 6.9 / 5.7 and 43k / 116k / 238k ops/s; trivial move halves the write amplification of fillseq (4.04 to 2.17); round-robin against minimum-overlap picking differs by 1 to 2 % in write amplification at 4 and 16 MiB and 11 % at 1 MiB (12.5 against 11.2) |

![Durability cost](results/figures/e5_durability.png)

Group commit is visible in E5: one thread pays one `fdatasync` (about 7 ms here) per write, sixteen threads share them. Tables: `results/tables/e5.md`, `e6.md`, `e3_readmissing.md`.

#### Micro-benchmarks

`python scripts/run_bench.py micro` (Google Benchmark, 5 repetitions, one core, load 38 to 42, `results/micro.json`): CRC32C 12.2 GB/s with the SSE4.2 instruction against 2.8 GB/s for the slicing-by-8 fallback; memtable insert 363 ns; Bloom probe 15 ns; block seek 113 ns (32 entries) to 170 ns (1,024 entries).

#### Crash safety

Definitions: an operation is *acknowledged* when `Put`, `Delete` or `Write` returned OK under the configured sync policy. After every kill, the verifier reopens the directory and checks, per writer thread, that its counter says how many operations survived (at least the acknowledged ones), that the database equals the model of exactly that many operations (no hole, no torn batch, no phantom or resurrected key), that `VerifyIntegrity()` passes and no file is missing, doubled or orphaned, and that the database accepts new writes. Method and tools: [`docs/DESIGN.md`](docs/DESIGN.md) section 7.

| campaign | command | result |
|---|---|---|
| **real `kill -9`** | `python scripts/run_crash.py calibrate && python scripts/run_crash.py run` -> `results/crash/summary.json`, `runs.jsonl` | **1,104 runs, 0 violations** (3,412 s on cores 13-14). 760 timed kills at a random 30 to 3,000 ms (`kEveryWrite` 530, `kNever` 160, `kInterval` 70; 1 thread 200, 4 threads 560) and 344 failpoint kills: 17 named sites, each with at least 20 counted runs. State of the last acknowledgement before a timed kill: 480 during a compaction, 62 during a flush, 218 idle |
| **simulated power loss** | `LSM_CRASH_SEEDS=500 LSM_CRASH_CYCLES=10 build/asan/crash_sim_test` -> `results/verification.json` | 5,000 crash and recover cycles under ASan, 0 violations (4,246 died mid-operation, 2,344 lost acknowledged-but-unsynced operations, which only `kNever` and `kInterval` may do; 24,948 compactions and trivial moves, 13,450 flushes had run); 1,000 more cycles under TSan, 0 violations and 0 data races |
| **the harness can see a missing sync** | `python scripts/mutation_crash_sim.py` -> `results/crash/mutation.json` | removing the SST `fdatasync`, the MANIFEST `fdatasync` or the old-WAL sync at rotation each fails at seed 1 (cycle 1 or 2); the clean build passes all 5,000 cycles |
| **model test** | `scripts/run_model.sh asan 1000`, `scripts/run_model.sh tsan 100` | seeds 1 to 1,000 x 5,000 random operations on ASan and UBSan, and 1 to 100 on TSan, every operation compared with a `std::map` oracle; exit 0 (548 s and 119 s) |
| **fuzzing** | `scripts/run_fuzz.sh 60` | five libFuzzer targets (block decoder, table open and scan, log reader, version-edit decoder, write-batch decoder), 60 s each, 2.2M to 13.8M executions each, no crash |
| **deliberate bugs** | `python scripts/mutation_check.py` | 26 of 26 injected bugs (for example "tombstone dropped without checking deeper levels", "L0 compaction does not pull in overlapping files", "recovery skips the last WAL") are caught by the named tests |
| **unit tests** | `scripts/run_tests.sh dev asan tsan` | 12 of 12 test programs pass on each of the three builds; `-Wall -Wextra -Wpedantic -Werror` |

`results/verification.json` is produced by `python scripts/collect_verification.py` from the committed log `results/verification/verify_all.txt` (written by `scripts/verify_all.sh`). The kill -9 and verification runs are of commit `337b428`; `git diff 337b428 HEAD -- src include` is empty, so the engine sources are the ones that were tested. Fresh-clone check (`scripts/fresh_clone_test.sh` -> `results/fresh_clone.json`): a clone of the committed repository builds the `dev` preset in 32 s and runs the 12 test programs (model test on 100 seeds, power-loss test on 500 cycles) in 31 s, 63 s in total on two cores at load 21 to 33, against a limit of 10 minutes; all 12 pass.

What these campaigns cannot show: `kill -9` leaves the page cache intact, so it cannot tell whether an `fsync` was missing (that is what the simulator is for), and the simulator keeps a prefix of each file's unsynced bytes: it does not model reordered writes inside a file, torn sectors, disks that lie about `fsync` or file-system specifics.

### What didn't work

- **"Faster than LevelDB" is not supported.** The fillrandom ratio is 0.99 against both builds, with a per-repetition range of 0.53 to 2.35. The medians of E1 (1.04x and 1.21x) look better than the paired ratios and I put the paired ones first. In the 20M-key run this engine looked 1.3x faster, but at a lower host load, so that is no claim either.
- **The baseline is part of the result.** The clang-built LevelDB is 0.86x of the conda one, so "1.21x" or "1.04x" on fillrandom depends on which LevelDB I call LevelDB.
- **The 1.5x rerun rule failed.** Spread of 3.9x over 9 repetitions on a host at load 18 to 62; I never got a quiet host, so only paired ratios mean anything.
- **Sequential fill, random delete and full scan are clearly slower**: 0.50x, 0.47x, 0.65x of the conda build (paired 0.54, 0.52, 0.70). The rotation `fdatasync` explains two thirds of the fillseq gap (1.31x when removed) and I kept it for crash safety. For deleterandom I suspect writer stalls (0.2 to 1.4 s of a 1.5 to 6 s run) and for readseq the per-entry cost of the block iterator (24 % of a Get is `ParseNext` and `Decode`); I did not trace either.
- **Large values write slower.** 4,000-byte values: fillrandom 2,349 against 3,196 ops/s (paired 0.68). Cause not investigated.
- **E4 cannot show what a block cache is for.** With a warm page cache a miss costs a `memcpy`, not a disk read, and without root I cannot drop caches. The only visible effect is that the `mmap` path, which has no block cache, is faster.
- **No scaling with threads.** `kNever` writes stay at 88,000 to 141,000/s from 1 to 16 threads; with one mutex, one background thread and two cores I did not expect scaling and did not get any.
- **Noise I could not remove.** E2, E4, E5 and E6 rest on 3 repetitions; for example the 16-bit Bloom point is slower than the 10-bit one (786k against 895k), which the measured false-positive rate (0.00045, as predicted) says is noise.
- **Min-overlap compaction picking did not pay for its code**: 1 to 2 % less write amplification at 4 and 16 MiB buffers, inside the noise on throughput. Round-robin stays the default.
- **Bugs my own tests found in my first versions**: a torn-tail record whose length field ran past the end of the file was called corruption (the power-loss simulator found it); a missing `CURRENT` after a crash during the very first `Open` was called corruption instead of "new database" (found by reasoning about the failpoint, now a test); a trivial move that created a second `FileMeta` for the same file let an older version delete a file a live iterator needed; two injected bugs (`shadowed_versions_kept_by_compaction`, `l0_stop_never_stalls`) survived my first tests, which is why there is now a `SetAutoCompactions` method and a deterministic stall test.

## 3. Tech Stack, APIs, and Other Resources

- **Language and build**: C++20, CMake 4.5 with Ninja and presets (`dev`, `release`, `asan`, `tsan`, `fuzz`, `crash`), clang++ 23.1.7 with lld; warnings are errors. No `-march=native`: the CRC32C code picks the SSE4.2 instruction at run time and has a slicing-by-8 fallback.
- **Testing**: GoogleTest 1.18, libFuzzer, AddressSanitizer, UndefinedBehaviorSanitizer, ThreadSanitizer, valgrind (callgrind) for instruction counts, Google Benchmark 1.10 for micro-benchmarks. A separate pure-Python SSTable parser (`scripts/parse_sst.py`) cross-checks the format.
- **Comparison target**: LevelDB 1.23 (BSD-3-Clause), the conda-forge build and a source build from the GitHub tag `1.23` with `-DLEVELDB_BUILD_TESTS=OFF -DLEVELDB_BUILD_BENCHMARKS=OFF`. It is linked into the benchmark binaries only, never into the engine.
- **Scripts**: Python 3.11 with matplotlib 3.11, numpy 2.4 and pandas 3.1 (`environment.yml`, `requirements.txt`); `run_crash.py` uses only the standard library.
- **Data**: none external. Keys and values are generated from fixed seeds. No network access at run time.
- **Licences**: this repository MIT. GoogleTest BSD-3-Clause, Google Benchmark Apache-2.0, LevelDB BSD-3-Clause are build-time dependencies and are not redistributed. The only third-party constants in the source are the CRC mask rotation and delta that LevelDB and the Snappy framing format use (credited in `src/util/crc32c.h` and `docs/FORMAT.md`); the finalizer of `Hash64` is murmur3's `fmix64` (public domain).
- **Papers and designs I used for ideas, not code**: O'Neil et al., *The Log-Structured Merge-Tree* (1996); Chang et al., *Bigtable* (2006); the public LevelDB documentation (`impl.md`, `log_format.md`, `table_format.md`); Kirsch and Mitzenmacher, *Less Hashing, Same Performance* (2008) for the Bloom probes; Kounavis and Berry (2005) for slicing-by-8 CRC; Rebello et al., *Can Applications Recover from fsync Failures?* (USENIX ATC 2020) for the rule that a failed `fdatasync` is never retried. The byte formats are my own and are not compatible with LevelDB's.

## 4. Getting Started: Setup and Running Instructions

**Prerequisites.** Linux on x86-64 (the CRC fast path uses SSE4.2 but a portable fallback exists), conda or mamba, about 1 GB of free disk for the builds (all presets) and up to about 3 GB more for the benchmark databases.

```bash
conda env create -f environment.yml         # clang 23, cmake, ninja, gtest, benchmark, leveldb 1.23, plot libraries
export E=$(conda info --base)/envs/lsm-engine   # the scripts use $E/bin/clang++; the default is ~/miniconda3/envs/swecy
```

The scripts pin work to two cores (default 13 and 14) so that timings are not disturbed by other work. On a machine with fewer cores set `LSM_CORES=0,1` (builds, tests, fuzz, profile), `LSM_BENCH_CORES=0,1` (benchmarks) and pass `--cores 0,1` to `scripts/run_crash.py`.

**Build and run the tests.**

```bash
scripts/build.sh dev                        # builds the library, tools, tests, benchmark driver into build/dev
scripts/run_tests.sh dev                    # 12 test programs; add asan and tsan for the sanitizer builds
LSM_MODEL_SEEDS=100 LSM_CRASH_SEEDS=50 scripts/run_tests.sh dev   # 100 model seeds, 500 power-loss cycles
```

On a fresh clone the build and this test run finish in under 10 minutes on two cores (`scripts/fresh_clone_test.sh`, result in `results/fresh_clone.json`).

**Reproduce the crash-safety results** (each is a long job: start it in the background and read the log).

```bash
scripts/run_model.sh asan 1000                      # model test, 1,000 seeds (about 10 min)
scripts/run_model.sh tsan 100
scripts/run_fuzz.sh 60                              # five fuzz targets, 60 s each
LSM_CRASH_SEEDS=500 LSM_CRASH_CYCLES=10 build/asan/crash_sim_test      # 5,000 power-loss cycles
python scripts/mutation_crash_sim.py                # three missing-sync mutations -> results/crash/mutation.json
python scripts/mutation_check.py                    # 26 injected bugs
scripts/build.sh release && scripts/build.sh crash  # the kill -9 campaign needs both
python scripts/run_crash.py calibrate && python scripts/run_crash.py run   # about 1 hour -> results/crash/summary.json
scripts/verify_all.sh                               # all of the above in one go (about 100 min) -> logs/verify_all.log
python scripts/collect_verification.py logs/verify_all.log           # -> results/verification.json
```

**Reproduce the benchmark results.**

```bash
scripts/build_leveldb_control.sh                    # downloads LevelDB 1.23 from its GitHub tag, builds it with clang -O2
scripts/build.sh release                            # lsm_bench (vs conda LevelDB), lsm_bench_ctl (vs control), lsm_micro
scripts/build_probes.sh                             # the pre-optimisation and no-rotation-sync probe binaries
python scripts/run_bench.py check                   # control vs conda LevelDB -> results/control_check.json
python scripts/run_bench.py e1                      # then e2 ... e7, mmap, rotprobe, micro (raw runs -> results/raw/)
scripts/bench_extend.sh                             # extend E1 and the mmap probe to 9 repetitions
python scripts/run_bench.py summarize               # -> results/summary.csv, results/paired_ratios.csv
python scripts/plot.py                              # -> results/figures/*.png, results/tables/*.md
scripts/profile_get.sh build/release/bench/lsm_bench final   # callgrind (also: data/lsm_bench_base base)
```

`scripts/bench_campaign.sh` runs the whole sequence (several hours at the load I had). The benchmark runs need up to about 2.5 GB of disk per database and delete it afterwards. Absolute numbers depend on your machine and its load; the ratios and the paired ratios are what to compare.

**Inspect files.** `build/dev/lsm_dump sst|wal|manifest <file> [--entries]` prints the decoded contents of a table, a log or a MANIFEST.

## 5. How to Contribute and Report Issues

Please open a GitHub issue for a bug, a failing test, a wrong number in the README or a question about a design choice, and include the commit, the compiler version and the command you ran. For a crash or data-loss report, the seed printed by the failing test or the `results/crash` run id is the most useful thing to attach.

For a pull request, keep it small and run these before opening it:

```bash
scripts/run_tests.sh dev asan tsan                  # zero warnings, all test programs pass
scripts/run_model.sh asan 200                       # model test on a few hundred seeds
python scripts/mutation_check.py                    # every injected bug must still be caught
```

A change under `src/` that touches the write, flush, compaction, MANIFEST or recovery code also needs the power-loss test (`LSM_CRASH_SEEDS=500 LSM_CRASH_CYCLES=10 build/asan/crash_sim_test`) and, because the process-kill harness is the only test that exercises real files, a run of `python scripts/run_crash.py run`. Tests should be able to fail: when you add a rule, add the mutation that breaks it (see `scripts/mutation_check.py`). Performance claims need paired, interleaved runs and the load average, as in the method section above.

## 6. Conclusion and License

**What the project shows.** The whole path from a `Put` to bytes on disk and back after a crash, written down and tested: an engine of the LevelDB family that performs within noise of LevelDB on random writes and point reads on a loaded two-core slice of a shared machine, loses nothing it acknowledged across 1,104 process kills and 6,000 simulated power cuts, and comes with the evidence for each design rule (which fsync matters, which test catches its removal, what each costs in throughput).

**Limits.**
- Benchmarks ran on a shared host at load 18 to 62 with a warm page cache; single-machine numbers, ratios only, no cold-cache or SSD-specific results.
- Slower than LevelDB on fillseq, deleterandom and readseq (0.5x to 0.7x); the causes of the last two are not traced. The rotation `fdatasync` and the zero-filled `pread` buffers are known costs with documented upgrade paths.
- One DB mutex, one background thread (flushes wait behind a long compaction), no compression, no snapshots, no reverse iteration, no multi-process access, the MANIFEST is rewritten only at `Open` (it reached 0.96 MB in a 20M-key run).
- The crash model has no write reordering inside a file, no torn sectors and no lying disks; `kill -9` does not exercise `fsync` at all. Table files are memory-mapped: a table file truncated by another process while mapped would raise `SIGBUS` (the engine never truncates one).
- E2 to E6 are 3 repetitions each.

**Next steps** I would take, in order: sync the rotated WAL from the background thread (then rerun the crash campaign), trace the deleterandom stalls and the block-iterator cost behind readseq, add a second background thread for flushes, and measure on a quiet machine with a cold cache.

**License.** MIT, see [LICENSE](LICENSE). Third-party software and data keep their own licences.

# Design notes

This is where I write down what I chose, what I rejected, and what each choice costs. The byte layouts are
in [FORMAT.md](FORMAT.md); the contract and the algorithms with their sources are in `SPEC.md`. Sections 1-8 are
the reasoning; section 9 ties each choice to a measurement in `results/`. The README has the results tables.

## 1. Shape of the engine

One process, one directory, one database object. A write is `append to WAL -> insert into memtable -> ack`.
A full memtable becomes an immutable table in memory, which a single background thread turns into an L0
SSTable; the same thread then runs compactions. Reads look at the memtable, the immutable memtable, every L0
file newest first, then at most one file per deeper level. I kept the same overall family as LevelDB so that the
benchmark comparison is between two implementations of one design rather than two designs, and I wrote every
layout myself so I can explain every byte.

## 2. Write path

**Group commit.** Writers queue up and the front one becomes the leader. It merges the queued batches (up to
1 MiB), assigns consecutive sequence numbers, releases the DB mutex, appends all batch records with one
`write(2)`, optionally `fdatasync`s, inserts into the memtable, retakes the mutex, publishes `last_sequence`
and wakes the followers. Why: `fdatasync` costs about 12 ms on this host, so one sync per write caps a single
thread at about 80 writes/s; one sync per group lets N writers share it. I measured 8 threads at a mean group
size of about 5. Rejected: a lock-free multi-writer memtable (RocksDB's concurrent writes). It needs a
concurrent skip list insert and still has to order the WAL appends; the gain is for many cores and I have two.

**Memtable = skip list.** Sorted iteration is required, so a hash map is out. A balanced tree needs rotations
and a lock around them; a skip list insert only splices pointers bottom-up with release stores, so readers need
no lock at all and the single writer is the commit-group leader. Cost: pointer chasing and about 1.33 pointers
per node at `p = 1/4`; nothing is ever deleted, the arena is dropped at once.

**Fsync policy** is a configuration, not a constant: `kNever` (write(2) only), `kEveryWrite` (each commit group
fdatasynced before anyone returns) and `kInterval` (a timer thread). Whatever the policy, the WAL being rotated
out is fdatasynced in full. That one rule is what lets recovery treat a bad record in a non-last WAL as
corruption and a bad tail of the last WAL as a torn write, and it bounds the loss under `kNever` to the last WAL
(checked by the crash simulator, section 7).

**WAL framing** is `[crc][len][payload]` with no 32 KiB blocks. A WAL only needs the longest valid prefix, so I
dropped fragmentation and resynchronisation. The price is that one bad record in the middle loses everything
after it; I accept that because only the last record of a WAL can legitimately be damaged by a crash. One
detail I got wrong first: a record whose length field claims to run past the end of the file is a torn tail,
not corruption, even when the number is absurd. Garbage that never landed looks exactly like that (found by the
power-loss simulator, section 7).

## 3. Tables and reads

**Prefix-compressed blocks, one whole-file Bloom filter, one in-memory index.** Restart points every 16 entries
keep binary search cheap and a corrupt entry detectable. I stored the full last key of each block in the index
instead of a shortened separator: a few bytes per block for less code. One Bloom filter per file (10 bits/key,
k = 7, Kirsch-Mitzenmacher double hashing from one 64-bit hash) instead of one per 2 KiB of data: simpler format,
and the filter is held in memory with the index. Cost: opening a table reads the whole filter even if one block is
needed. Not done, and listed as related work: Monkey-style allocation of Bloom bits per level.

**Caches.** A sharded LRU block cache (16 shards, one mutex each) and an LRU of open table readers. Values are
`shared_ptr`, so an evicted block stays valid for the reader that holds it. Compaction reads bypass the block
cache: one pass over cold data would otherwise evict everything readers want.

**Reads through mmap (default) or pread.** `Options::mmap_reads` (default true) maps each table file read-only when
it enters the table cache. A data block is then a `Block` view of the mapping: no system call, no copy, and no block
cache, because the page cache already is the cache. Each view holds a `shared_ptr` to the mapping, so the bytes stay
valid after the table reader is evicted or the file is unlinked by a compaction (table files are never modified, so
the mapping cannot change under a reader). With `mmap_reads = false` a block is read with `pread` into a buffer and
cached in the block cache. I added the mapped path after a control experiment showed where the gap to LevelDB 1.23
came from: LevelDB maps its table files too, and LevelDB built with mmap switched off was as slow as this engine
with `pread` (numbers in `results/` and PROGRESS.md). The cost of the default: the block cache does nothing for
mapped tables, and a mapped file that is truncated while mapped would raise SIGBUS (nothing here truncates a table).
The experiments that vary the cache size use `mmap_reads = false` for this engine, and LevelDB with mmap off.

**No snapshot API, forward-only iterators.** An iterator pins an immutable `Version` (a `shared_ptr` to the file
set) and the memtables. That is enough to give it a stable view and, because a `Version` owns its files, the files
it needs cannot be deleted under it. In exchange compaction never has to ask "is some snapshot still reading this
old version?": it keeps only the newest entry per user key. If I added a snapshot API, compaction would need the
list of live snapshot sequence numbers and would have to keep the newest version at or below each.

## 4. Versions, MANIFEST, file lifetime

A `Version` is an immutable list of files per level. Installing a compaction builds a new `Version`; readers and
iterators keep the old one alive through `shared_ptr`. Each file is a `shared_ptr<FileMeta>` and the *last owner*
of an obsolete `FileMeta` unlinks the file. This replaces manual reference counting. It has one trap I fell into:
a trivial move (a file re-labelled to the next level by a MANIFEST edit) must reuse the same `FileMeta` object. A
second object for the same number would let the compaction's own bookkeeping unlink a file that an older
`Version` held by a live iterator still needs. `CompactionTest.IteratorPinsFilesAcrossAHeavyCompaction` and
`SequentialLoadUsesTrivialMovesAndKeepsFilesReadable` pin this down.

The MANIFEST is a log of `VersionEdit`s. It is rewritten as one snapshot record at every `Open` and never rolls
over while the process runs (documented ceiling: a very long run grows it; it reached 0.96 MB in the 20M-key
run, section 9).

## 5. Leveled compaction

Level `L+1` holds ten times the bytes of level `L`; L1..L6 are sorted and disjoint, L0 is whatever the flushes
produced. Read amplification is bounded by L0 files + one file per level; write amplification is the price.

* **Score.** `L0: files / 4`, `L>=1: bytes / (10 MiB x 10^(L-1))`; the highest score >= 1 wins; the last level is
  never an input.
* **L0 is taken whole.** Start at the oldest L0 file and keep adding every L0 file that overlaps the growing key
  range. Leaving an overlapping file behind could push a newer version below an older one; the closure rule makes
  the set safe by construction.
* **L>=1 picks round-robin** through the key space using a persisted `compact_pointer` (the largest key of the last
  compaction at that level). Each part of the key space is compacted in turn, which is fair and needs no
  statistics. `kMinOverlap` (RocksDB's idea: the file with the least next-level overlap per own byte) is behind an
  option and is evaluated in experiment E6.
* **Trivial move.** One file, nothing to merge with below, and not sitting on more than ten target-size files of the
  level beyond: change its level in the MANIFEST and leave the bytes alone. It saves the whole rewrite for
  sequential keys.
* **Merge.** A heap over the input iterators. Keep only the newest entry per user key (no snapshots exist).
  Drop a tombstone only if no deeper level has a file whose range contains the key; otherwise the tombstone is
  still what hides an older value. Cut the output at the target file size or when it already spans more than ten
  files of the level below it, so the next compaction of that output stays small.
* **Install.** Outputs are fdatasynced and the directory synced; only then is the edit `{delete inputs, add outputs,
  compact_pointer}` appended to the MANIFEST and fdatasynced; only then may an input be unlinked, and only when
  no `Version` references it.
* **`CompactRange`** compacts every level that overlaps the range, top down, into the next level. A file pushed
  into L+1 by pass L meets whatever it overlaps there in pass L+1, so after the last pass each key of the range
  exists once, in the bottom level, and every removable tombstone is gone. One compaction per level, not chunked:
  a huge range holds up flushes while it runs.

**Stalls.** With >= 8 L0 files each write group sleeps 1 ms; with 12 the writer waits for compaction; a full
memtable waits for the previous flush. The tests show that L0 never exceeds `l0_stop` and that stall time is
non-zero when compaction cannot keep up. One background thread means a long compaction delays a flush; the stall
plot of the long run (section 9) shows how much. Rejected for now: a second thread for flushes (RocksDB has one).

## 6. Recovery and the ordering rules

`Open`: lock the directory, read CURRENT, replay the MANIFEST, replay every WAL at or above `log_number` (each into
a memtable that is flushed to an L0 table at once), start a fresh WAL, write a fresh MANIFEST snapshot, switch
CURRENT, then delete what nothing references. The rules that make `kill -9` safe at any instruction:

1. A file's bytes are fdatasynced, and the directory is synced, **before** any MANIFEST record names it.
2. The MANIFEST record is fdatasynced **before** anything it obsoletes (a WAL, a compaction input) is deleted.
3. The WAL being rotated out is fdatasynced in full before the new WAL becomes current.
4. CURRENT only ever points at a complete, synced MANIFEST (tmp file, fdatasync, rename, directory sync).
5. A failed fdatasync is never retried and makes the error sticky (the kernel may have dropped the dirty pages and
   a retry can report success; Rebello et al., USENIX ATC 2020).

The first-ever `Open` taught me something. If the process dies after creating the first MANIFEST and WAL but before
renaming CURRENT into place, the directory has engine files and no CURRENT. My first rule called that
`Corruption`. But nothing was acknowledged (Open had not returned), so the right answer is "new database". The
rule is now: a missing CURRENT is a new database unless there is a table or a non-empty WAL, because those mean
data exists and CURRENT was lost, and starting fresh would delete it as orphans. I found this by reasoning about
the failpoint `current_tmp_written_before_rename` before the campaign ran, and `RecoveryTest.CrashDuringFirstOpenLeavesANewDatabase`
holds it.

## 7. How I test crash safety

Two tools, because they prove different things.

**Real `kill -9`** (`scripts/run_crash.py`, `tools/crashtool.cc`). A writer process runs a deterministic
workload and prints one line to a pipe after every write that returned OK, so the parent knows the exact
acknowledged prefix of each thread. The parent kills it (at a random time, or when it passes one of 17 named
failpoints that sit at the ordering boundaries above) and a verifier reopens the directory. The workload makes
every operation one atomic batch that also writes a per-thread counter, so the recovered counter M says exactly
which operations should be present and the whole database must equal the model of operations 1..M: no lost
acknowledged write, no hole, no torn batch, no phantom or resurrected key. This tests process crashes: the page
cache survives a `kill -9`, so it cannot tell whether an `fsync` was missing.

**Simulated power loss** (`testutil/fault_env.*`, `tests/crash_sim_test.cc`). An in-memory file system keeps, per
file, the bytes written and the bytes synced, and a list of directory operations that no `SyncDir` has covered.
A crash keeps the synced bytes plus a random part of the rest (sometimes replaced by zeros or garbage) and a random
prefix of the pending directory operations. That is what tests the fsync ordering. To show the harness can see a
missing fsync I added three compile-time knobs that remove one (`LSM_MUTATE_NO_SST_SYNC`, `..._NO_MANIFEST_SYNC`,
`..._NO_ROTATE_SYNC`) and `scripts/mutation_crash_sim.py` confirms that each makes the suite fail. What it does not
model: reordering of writes inside a file, torn sectors, disks that lie about fsync, ext4 specifics.

## 8. Known ceilings (kept on purpose)

* One DB mutex. Reads only copy three `shared_ptr`s under it, but at many reader threads it shows. Upgrade path:
  a thread-local cached super-version.
* One background thread for flush and compaction.
* The MANIFEST is rewritten only at `Open`.
* No compression, no snapshots, no reverse iteration, no column families, no transactions.
* The old WAL is fdatasynced in the foreground when a memtable rotates (rule 3). Measured cost: fillseq runs at 1.31x
  of its speed when only that sync is removed (`results/raw/rotprobe.jsonl`), the other workloads change by under 10 %.
  Upgrade path: sync it from the background thread before the flush that retires it, which needs the crash campaign rerun.
* With `mmap_reads = false` every block read zero-fills its 4 KiB buffer before `pread` (17 % of the instructions of a
  Get in `results/profile/callgrind_final-pread.txt`). Upgrade path: allocate without initialising.

## 9. What the measurements say about these choices

Every figure names its file; the commands that produced them are in the README.

* **Group commit pays.** With `kEveryWrite` one thread does 147 writes/s (one `fdatasync` each); 16 threads do 960
  writes/s at a mean commit group of 10.1 (`results/tables/e5.md`). Without sync the number of threads changes
  nothing (88k-141k writes/s from 1 to 16 threads on two cores), so the one-mutex write path is not the limit here.
* **The rotation sync costs sequential fills, not much else.** `fillseq` runs 1.31x faster with the old-WAL
  `fdatasync` removed (7 reps), and fillrandom, overwrite, deleterandom, readrandom and readseq move by less than 10 %
  (`results/paired_ratios.csv`, rows `rotprobe`). I kept the sync: it is what bounds the loss under `kNever`.
* **mmap reads were the biggest single win.** `readrandom` 1.79x faster than the same engine with `pread` and
  the block cache (9 of 9 paired reps); 30 % fewer instructions per Get under callgrind
  (`results/profile/callgrind_*.txt`). The block cache stops mattering for mapped tables (E4).
* **The Bloom filter behaves as the formula says.** Measured false-positive rate 0.0919 / 0.00821 / 0.00045 at
  5 / 10 / 16 bits per key against 0.0916 / 0.00819 / 0.00046 predicted (`results/tables/e3_readmissing.md`).
* **Trivial moves halve the write amplification of a sequential load** (4.04 -> 2.17 at 16 MiB buffers) and a bigger
  write buffer lowers the random-load write amplification (11.2 / 6.9 / 5.7 at 1 / 4 / 16 MiB) (`results/tables/e6.md`).
* **L0 stalls are visible.** In the 20M-key run the writer was blocked 229 s (run 0) and 338 s (run 1) in total
  (`stall_micros` in `results/raw/e7.jsonl`); after the first five minutes the median second completes about 720 writes (one per ms, the
  slowdown rule) and the busiest second of a run 132k-252k (compaction has just cleared L0). LevelDB shows the same shape because it uses the
  same triggers. With a single background thread a long compaction delays flushes; a second thread for flushes is the
  first thing I would try.
* **Where I am slower and why I think so.** `deleterandom` 0.52x and `readseq` 0.70x of LevelDB (paired medians) are not
  explained by the rotation sync. I did not trace them. The writer stalls (deleterandom) and the per-entry cost of the
  block iterator (readseq: `Block::Iter::ParseNext` and `Decode` are 24 % of a Get) are the suspects.

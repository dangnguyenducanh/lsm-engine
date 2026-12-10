# lsm-engine: SPEC

The design contract I wrote on 2026-12-10, before the code, and built against. Everything the build needs to decide is decided here; anything I had to choose while building went into `PROGRESS.md` under "Decisions" with a reason. Where the final result differs from a plan in this file, PROGRESS.md and the README say so.

Hard constraints of this project (they shape the design): CPU cores 13-14 only (`taskset -c 13,14`, builds `-j2`); RAM <= 12 GB; disk <= 15 GB for the project and <= 10 GB of DB directories under `data/`; no network access at run time; no Docker needed. The environment is the shared conda env (`E=~/miniconda3/envs/swecy`): clang++ 23.1.7, CMake 4.5.1, Ninja 1.13.2, GoogleTest 1.18.0, Google Benchmark 1.10.0, LevelDB 1.23 (conda-forge build, GCC 15.3), compiler-rt (ASan, UBSan, TSan, libFuzzer), llvm-cov/llvm-profdata, Python 3.11 with matplotlib 3.11.2 / numpy 2.4.6 / pandas 3.1.2. Python is always `PYTHONNOUSERSITE=1 $E/bin/python`.

---------------------------------------------------------------------------

## 1. Goal and interview story

**What it is.** `lsm-engine` is an embeddable, persistent, ordered key-value store written from scratch in C++20: a write-ahead log, a skip-list memtable, immutable sorted-string tables (SSTables) with prefix-compressed blocks, a block index, a Bloom filter and a checksummed footer, a sharded LRU block cache, leveled compaction on a background thread, a MANIFEST of live files, and crash recovery. API: `Open`, `Put`, `Delete`, atomic `Write(batch)`, `Get`, forward `Iterator` / `Scan(range)`.

**Headline claim**: what I set out to measure (the numbers are measured in section 7.7 and reported in the README):

> An LSM-tree storage engine in C++ (WAL, skip-list memtable, SSTables with Bloom filters, leveled compaction, crash recovery) whose random-write and point-read throughput I compare with LevelDB on the same workloads, and which I killed with `kill -9` many times without losing an acknowledged write.

**The story I must be able to tell in an interview**, in this order:

1. A write is `append to WAL (durability) -> insert into memtable (ordering) -> ack`. Why the WAL is sequential and checksummed, what `fsync` buys, what group commit does to the cost of `fsync`.
2. The memtable is a skip list because it gives sorted iteration, `O(log n)` insert and lock-free readers beside one writer with simple code (compare with a balanced tree or a hash map: why not).
3. A full memtable becomes an immutable SSTable: sorted, block-structured, with a Bloom filter so a read for an absent key usually touches no data block. Every byte is documented in `docs/FORMAT.md`.
4. Reads cost: memtable, immutable memtable, every L0 file newest-first, then one file per deeper level. This is *read amplification*; compaction is how it is bounded, and it is paid for with *write amplification*.
5. Leveled compaction: level `L+1` is 10x level `L`, key ranges in a level are disjoint (except L0), one file at a time is merged with its overlap in the next level. Tombstones may be dropped only when no deeper level can hold an older version of the key.
6. Recovery: CURRENT -> MANIFEST replay -> replay newer WALs -> flush -> new MANIFEST. The ordering rules (file `fsync` before the MANIFEST edit that names it; MANIFEST `fsync` before any file it obsoletes is deleted) are what make `kill -9` at any instruction safe. The failpoint harness proves it at every ordering boundary; the simulated-power-loss `FaultEnv` proves it for unsynced data.
7. The honest numbers against LevelDB, where I am slower or faster and why, and what I tried that did not work.

**Non-goals** (stated in README "Limits"): no compression, no snapshots API, no reverse iteration, no column families, no transactions, no multi-process access, no rate limiter, no encryption, no Windows/macOS.

---------------------------------------------------------------------------

## 2. Architecture and components

```mermaid
flowchart TD
  C[client threads: Put/Delete/Write/Get/Iterator] --> Q[writer queue + group commit leader]
  Q --> W[WAL: NNNNNN.log, CRC-framed records, fsync policy]
  Q --> M[active memtable: arena + skip list]
  M -- full --> I[immutable memtable]
  I -- flush, bg thread --> L0[L0 SSTables, may overlap]
  L0 -- compaction, bg thread --> L1[L1 .. L6: disjoint ranges, 10x per level]
  VS[VersionSet: immutable Version snapshots] --- MF[MANIFEST + CURRENT]
  L0 --- VS
  L1 --- VS
  C -- reads --> M
  C -- reads --> I
  C -- reads --> TC[table cache] --> BC[sharded LRU block cache] --> L0
  TC --> BF[per-file Bloom filter + index, held in memory]
```

Components (each is a unit with its own tests; build bottom-up):

| Component | Responsibility | Key decisions |
|---|---|---|
| `Env` (POSIX + FaultEnv) | all file I/O behind one interface: sequential/random-access/appendable files, rename, delete, list, `SyncDir`, `flock`, clock | lets a test model power loss without a VM; every `fsync` is an explicit call site |
| util: coding, CRC32C, hash, arena, random, histogram, failpoint | varint/fixed LE coding; CRC32C (SSE4.2 + table fallback); 64-bit hash; bump allocator; xoshiro; latency histogram; named SIGKILL sites | own implementations, test vectors in section 4 |
| WriteBatch | atomic multi-op unit; the unit of WAL record and of sequence-number assignment | one batch = one WAL record = atomic after recovery |
| WAL (`log_writer/log_reader`) | `[masked crc32c][len][payload]` records; also the MANIFEST framing | no block fragmentation; stop at first bad record |
| Skip list + memtable | sorted in-memory table over internal keys, arena-allocated, single writer + many lock-free readers | `p = 1/4`, max height 12, release/acquire on `next` pointers |
| Block builder/reader | prefix-compressed entries, restart points every 16 entries, bounds-checked decode | same block format for data, index |
| Bloom filter | one filter per SSTable over user keys, double hashing | `bits_per_key = 10`, `k = 7` |
| TableBuilder/TableReader | file layout: data blocks, filter block, index block, footer | whole-file filter, whole index in memory |
| Block cache / table cache | sharded LRU keyed `(file_number, offset)`; LRU of open table readers | 16 shards, charge = block bytes |
| VersionEdit / Version / VersionSet | immutable per-level file lists, `shared_ptr` snapshots; edits appended to MANIFEST | file lifetime = `shared_ptr<FileMeta>`; the last reference deletes an obsolete file |
| DBImpl | write queue, memtable switch, stalls, background thread (flush first, then compaction), recovery | one mutex; reads take it only to copy three `shared_ptr`s |
| Compaction | pick, merge (heap of child iterators), split outputs, drop shadowed entries and removable tombstones, trivial move | leveled, `kNumLevels = 7` |
| DBIter | forward iterator at a fixed sequence number over memtables + a pinned `Version` | pinning a `Version` keeps its files alive, so no snapshot tracking is needed |
| `lsm_dump` | decode and verify WAL / SSTable / MANIFEST files | used by tests and by the crash verifier |
| `lsm_bench` | benchmark driver, two engine adapters (this engine, LevelDB) behind one tiny interface, identical workload generator | adapters live only under `bench/` |

### 2.1 Public API (`include/lsm/`)

```cpp
namespace lsm {
class Slice;   // {const char*, size_t}; memcmp ordering (unsigned bytes), no ownership
class Status;  // ok / NotFound / Corruption / IOError / InvalidArgument; ToString()
struct Options;       // defaults in section 2.2
struct WriteOptions { bool sync = false; };          // true: fdatasync this commit group regardless of policy
struct ReadOptions  { bool verify_checksums = false; bool fill_cache = true; };

class WriteBatch { public: void Put(Slice k, Slice v); void Delete(Slice k); void Clear(); size_t Count() const; };

class Iterator {            // forward-only, consistent as of creation
 public:
  bool Valid() const; void SeekToFirst(); void Seek(Slice target); void Next();
  Slice key() const; Slice value() const; Status status() const;
};

class DB {
 public:
  static Status Open(const Options&, const std::string& dir, std::unique_ptr<DB>* out);
  Status Put(const WriteOptions&, Slice key, Slice value);
  Status Delete(const WriteOptions&, Slice key);
  Status Write(const WriteOptions&, WriteBatch* batch);                 // atomic
  Status Get(const ReadOptions&, Slice key, std::string* value);        // NotFound if absent or deleted
  std::unique_ptr<Iterator> NewIterator(const ReadOptions&);
  // Scan = Seek(start), Next while key < end (end empty = no bound), at most `limit` entries (0 = no limit).
  Status Scan(const ReadOptions&, Slice start, Slice end, size_t limit,
              const std::function<bool(Slice, Slice)>& visit);          // visit returns false to stop
  // Test, benchmark and tool hooks (documented as such):
  Status FlushMemTable();                       // force flush, wait for it
  Status CompactRange(Slice begin, Slice end);  // empty = open-ended; wait for it
  void   WaitForBackgroundIdle();               // no flush/compaction running or pending
  std::string GetProperty(const std::string&);  // "lsm.stats", "lsm.num-files-at-level<N>", "lsm.sstables", "lsm.bg-state"
  DbStats GetStats() const;                     // atomic counters, see 4.12
  Status VerifyIntegrity();                     // checksum every live file, check level invariants
  ~DB();                                        // closes cleanly: waits for bg work, does NOT flush the memtable (WAL replays it)
};
}
```

Limits (enforced, `InvalidArgument` otherwise): key <= 4096 bytes (empty key allowed), value <= 16 MiB, batch encoding <= 64 MiB, sequence numbers < 2^56. Sequence numbers are assigned per entry, consecutive within a batch.

### 2.2 Options and defaults (chosen to equal LevelDB 1.23 defaults so the comparison is like for like)

| Option | Default | LevelDB equivalent |
|---|---|---|
| `write_buffer_size` | 4 MiB (arena bytes in use that triggers a switch) | `write_buffer_size` 4 MiB |
| `block_size` | 4096 (block is closed when its encoded size reaches this) | `block_size` 4 KiB |
| `block_restart_interval` | 16 | 16 |
| `bloom_bits_per_key` | 10 (0 = no filter) | `NewBloomFilterPolicy(10)` set explicitly in the bench (LevelDB default is none) |
| `block_cache_capacity` | 8 MiB | `NewLRUCache(8 MiB)` set explicitly (LevelDB's built-in default is also 8 MiB) |
| `max_open_files` | 1000 (table cache holds `max_open_files - 10`) | 1000 |
| `target_file_size` | 2 MiB | `max_file_size` 2 MiB |
| `level1_max_bytes`, `level_multiplier` | 10 MiB, 10 | 10 MiB x 10^(L-1) |
| `num_levels` | 7 | 7 |
| `l0_compaction_trigger`, `l0_slowdown`, `l0_stop` | 4, 8, 12 (slowdown = sleep 1 ms per write; stop = block) | 4, 8, 12 |
| `sync_policy` | `kNever` (WAL `write(2)` per commit group, no `fsync`) | `WriteOptions::sync = false` |
| `sync_interval_ms` | 100 (only for `kInterval`) | n/a |
| `compression` | none (not implemented) | `kNoCompression` set in the bench |
| `strict_recovery` | true: a corrupt MANIFEST (other than a torn last record) or a bad record in a non-last WAL makes `Open` fail with `Corruption`; false: skip it, log it, count it in stats | `paranoid_checks` false |
| `env` | `PosixEnv` | `Env::Default()` |

`SyncPolicy`: `kNever` (no fsync except at WAL rotation and where section 4.9 mandates one), `kEveryWrite` (every commit group is `fdatasync`ed before any writer in it returns), `kInterval` (a timer thread `fdatasync`s the current WAL every `sync_interval_ms`; writes made in the last interval can be lost on power loss; a returned write is "acknowledged" only up to that bound). `WriteOptions::sync = true` forces `fdatasync` for that group under any policy.

---------------------------------------------------------------------------

## 3. Data and targets

There is **no external dataset**. Everything is synthetic, deterministic from a seed, and generated by one workload generator shared by the benchmark and the tests (`testutil/workload.h`). That removes licence, size and availability risk. Reachability check done 2026-12-10 for the things the build does fetch: conda-forge (200), GitHub raw and release tarballs (200/302) for the LevelDB fallback below, PyPI via the existing env. Nothing else is downloaded.

**Key/value generators** (all take a seed; PRNG = splitmix64 for seeding + xoshiro256** for streams, both implemented in `util/random.h`):

| Generator | Definition | Used by |
|---|---|---|
| `Key(i)` | 16-byte zero-padded decimal `"%016d"` (same as LevelDB's db_bench) | all benchmarks |
| `Value(i, size)` | `size` pseudo-random bytes from xoshiro seeded by `(seed, i)`; incompressible, reproducible so reads can verify content | benchmarks, tests |
| uniform | `i = rng.next() % N` (with replacement); fillrandom instead uses a seeded Fisher-Yates permutation of `[0,N)` | readrandom, overwrite, deleterandom |
| missing keys | `Key(i)` with a trailing `'x'` appended (17 bytes, sorts between neighbours), never inserted | readmissing |
| scrambled zipfian | theta 0.99, Gray et al. "Quickly generating billion-record synthetic databases" (SIGMOD 1994) with the YCSB FNV scramble | cache experiment E4 |
| crash workload | `Op(seed, i)`: put / delete / small multi-op batch / large value (up to 200 KB) over 100k keys, each op also writes the counter key (M5a) | crash and model tests |

**Targets (what is measured against):**

| Target | Why | Version / source |
|---|---|---|
| LevelDB 1.23, conda-forge build (`libleveldb.so.1.23.0`, GCC 15.3, BSD-3) | the comparison target I chose (the best-known engine of the same design); a declared dependency of `lsm_bench` only, never linked into the engine | in swecy; dependency also listed in `environment.yml` |
| LevelDB 1.23 built from the GitHub tag with the same clang++ and `-O2 -DNDEBUG` as this engine (control) | removes "different compiler" as an explanation; tarball `https://github.com/google/leveldb/archive/refs/tags/1.23.tar.gz` (reachable, 302 to codeload), cmake flags `-DLEVELDB_BUILD_TESTS=OFF -DLEVELDB_BUILD_BENCHMARKS=OFF`, built under `data/leveldb-src-build/` (gitignored) | fallback and control |
| `std::map` | oracle for the model test | stdlib |

**Fallbacks.** If the conda LevelDB is missing: build it from the tag as above and use it as the primary. If the tag download fails: report "LevelDB comparison unavailable" in the README and keep every other result (do not substitute another engine). If SSE4.2 is missing on a machine (not this one: Intel Core Ultra 9 285K), the CRC32C table fallback is used; its test vectors are identical.

**Scale.** Primary benchmark: `N = 5,000,000` keys, 16-byte keys, 100-byte values (about 580 MB of user data per fill, about 70 times the 8 MiB block cache and 145 times the 4 MiB memtable), `R = 1,000,000` reads. A `N = 1,000,000` quick mode exists for smoke tests. DB directories live in `data/db-<engine>-<rep>/` and are deleted after each run (peak about 2.5 GB with overwrite). The host has 156 GB RAM so the page cache holds the whole DB: reads are measured with a warm OS cache and the README says so (no `drop_caches`, no root).

**Licences.** Engine code: MIT. GoogleTest BSD-3, Google Benchmark Apache-2.0, LevelDB BSD-3: build/benchmark-time dependencies, not redistributed. The only third-party text carried into the repo is two constants (the CRC mask delta and rotation, credited in `util/crc32c.h` and `docs/FORMAT.md`).

---------------------------------------------------------------------------

## 4. Method: every algorithm and its source

The formats are my own byte layouts, built from well-known techniques. Where a technique is taken from a paper or from LevelDB's public design docs I credit it; I read the LevelDB docs (`doc/impl.md`, `doc/log_format.md`, `doc/table_format.md`) for ideas and wrote the layouts below independently. No course skeleton or published solution is used. All fixed-width integers are little-endian. `varint` = LEB128 (protobuf style), at most 5 bytes for 32-bit and 10 for 64-bit values.

### 4.1 Coding and checksums
- `PutFixed32/64`, `PutVarint32/64`, `GetVarint*` return failure (no crash) on truncated or over-long input. Property test with random bytes plus a libFuzzer target.
- **CRC32C** (Castagnoli polynomial, reflected `0x82F63B78`, init `0xFFFFFFFF`, final xor `0xFFFFFFFF`). Hardware path: SSE4.2 `_mm_crc32_u64` in a function with `__attribute__((target("sse4.2")))`, chosen at startup via `__builtin_cpu_supports("sse4.2")`. Fallback: slicing-by-8 (Kounavis and Berry, 2005). Both paths must agree on a randomized test. **Test vectors** (RFC 3720 appendix B.4, re-computed with an independent bitwise implementation on 2026-12-10): `"123456789"` -> `0xE3069283`; 32 zero bytes -> `0x8A9136AA`; 32 bytes of `0xFF` -> `0x62A8AB43`; bytes `0..31` ascending -> `0x46DD794E`; `31..0` descending -> `0x113FDB5C`. `Extend(crc, data)` must satisfy `Extend(Value(a), b) == Value(a+b)`.
- **Masked CRC** stored on disk: `mask(c) = rotr32(c, 15) + 0xA282EAD8` (mod 2^32). Reason: a CRC of data that itself contains CRCs is a weak check; masking is the same trick LevelDB/Snappy-framing use (credit in `FORMAT.md`). `mask(crc32c("123456789")) == 0xC78AB0E5` is a test vector.
- **Hash64(p, n)** (used only by the Bloom filter; pinned here because it is an on-disk contract): `h = 0x9E3779B97F4A7C15 ^ n`; for each full 8-byte LE word `w`: `h = (h ^ w) * 0xFF51AFD7ED558CCD; h ^= h >> 32`; tail of 0..7 bytes assembled LE into `w` (zero padded): `h = (h ^ w) * 0xC4CEB9FE1A85EC53; h ^= h >> 29`; finalizer = murmur3 `fmix64` (`h ^= h>>33; h *= 0xFF51AFD7ED558CCD; h ^= h>>33; h *= 0xC4CEB9FE1A85EC53; h ^= h>>33`; Austin Appleby, public domain). A golden test pins `Hash64("")`, `Hash64("a")`, `Hash64("123456789")` to the values the first correct implementation produces (recorded in the test and in `FORMAT.md`).

### 4.2 Internal key and ordering
`internal_key = user_key ++ fixed64(seq << 8 | type)`, `type`: `kDeletion = 0`, `kValue = 1`, `seq < 2^56`. Order: user key ascending (unsigned `memcmp`, shorter prefix first), then trailer **descending** (newer first). A point lookup seeks to `(user_key, snapshot_seq, kValue)` and takes the first entry with that user key. This is the standard LSM multiversion layout (Bigtable, LevelDB); I use it because it makes "newest version wins" a property of iteration order.

### 4.3 WriteBatch encoding
`fixed64 first_seq | fixed32 count | count x entry`; entry = `u8 type | varint32 klen | key | (type==kValue: varint32 vlen | value)`. Entry `i` gets sequence `first_seq + i`. Decoding checks `count`, lengths and that no bytes remain; a malformed batch is `Corruption`.

### 4.4 Write-ahead log (also the MANIFEST framing)
`record = fixed32 masked_crc32c(fixed32 len ++ payload) | fixed32 len | payload`. No block fragmentation, no padding. `len` must be in `1..128 MiB`. A WAL file is `record*`. **Reader rule:** read records in order; the first record that is incomplete (header or payload cut short), has `len == 0`, `len > min(128 MiB, bytes remaining)`, or fails its CRC ends the log; the reader reports `(offset_of_end, bytes_dropped, reason)`. Zero-filled tails (after a crash that extended the file size without data) therefore end the log cleanly. What this costs against LevelDB's 32 KiB-block format: after one corrupt record everything behind it is dropped (no resync). I accept that because a WAL only needs "longest valid prefix" semantics, and the framing is 8 bytes, one syscall per commit group, no fragmentation logic. This is documented in `DESIGN.md` with the trade-off.

One WAL payload per `WriteBatch` (section 4.3). A commit group appends its batches back to back with a single `write(2)`.

### 4.5 Skip-list memtable
Pugh, "Skip lists: a probabilistic alternative to balanced trees", CACM 33(6), 1990: level promotion probability `p = 1/4`, `kMaxHeight = 12`. Nodes are bump-allocated from an `Arena` (4 KiB blocks, large entries get their own block); a node = `atomic<Node*> next[height]` followed by `varint32 internal_key_len | internal_key | varint32 vlen | value`. Insertion by the single writer (the group-commit leader) finds predecessors with a search that records `prev[level]`, then links bottom-up with `store(release)`; readers traverse with `load(acquire)` and never block. The current max height is a relaxed atomic. Nothing is ever removed; the whole table is freed at once. Memory accounting = arena bytes. Memtable lifetime = `shared_ptr`. Tested with one writer and four readers under TSan.

### 4.6 SSTable file format (byte-exact; `docs/FORMAT.md` must reproduce this and the golden test must match it)

```
file   := data_block* filter_block? index_block footer
block  := payload | u8 compression_type (always 0) | fixed32 masked_crc32c(payload ++ compression_type)
handle := varint64 offset | varint64 size          // size = payload bytes, trailer (5 bytes) excluded
footer := 56 bytes exactly:
          fixed64 filter_offset | fixed64 filter_size      // size 0 = no filter
          fixed64 index_offset  | fixed64 index_size
          fixed64 num_entries
          fixed32 format_version (= 1)
          fixed32 masked_crc32c(first 44 bytes)
          fixed64 magic = 0x4C534D5353540001
```

**Data/index block payload.** `entries ++ restart_array ++ fixed32 num_restarts`; `restart_array` = `num_restarts x fixed32` offsets of entries inside the payload. Entry = `varint32 shared | varint32 non_shared | varint32 value_len | key[shared..] delta (non_shared bytes) | value`. Every `block_restart_interval` (16) entries is a restart point and stores its full key (`shared = 0`). `shared` is computed against the previous entry's *internal* key. A data block is closed once its payload would reach `block_size`; every block has at least one entry. A block with `num_restarts == 0` or a restart offset past the payload is `Corruption`.
- **Data block entry:** key = internal key, value = user value.
- **Index block entry:** key = the *last internal key of the data block* (I do not shorten it to a separator, a deliberate simplification costing a few bytes per block), value = `handle` of the data block, as raw bytes.
- **Filter block payload** (when `bloom_bits_per_key > 0`): `bit array (nbytes) | u8 k`. Same block trailer. Contains every distinct user key of the file.

**Reading a file** (`TableReader::Open`): `pread` the last 56 bytes, check magic, version and footer CRC; read and verify the index block (always checksummed) and the filter block, keep both in memory; data blocks are read on demand through the block cache and verified only when `ReadOptions::verify_checksums` or the file is read by a compaction/`VerifyIntegrity`. `Get(user_key, seq)`: Bloom check on `user_key` (definitely-absent -> return NotFound with no data-block read); index seek to the first block whose last key >= lookup key; data-block seek; compare user keys.

### 4.7 Bloom filter
Bloom, "Space/time trade-offs in hash coding with allowable errors", CACM 1970. Double hashing from Kirsch and Mitzenmacher, "Less hashing, same performance: building a better Bloom filter", Random Structures and Algorithms 2008 (one hash, `k` derived probes). Build: `nbits = max(64, n * bits_per_key)` rounded up to a multiple of 8; `k = clamp(round(bits_per_key * ln 2), 1, 30)` (`bits_per_key = 10 -> k = 7`); `h = Hash64(user_key)`, `h1 = low32(h)`, `delta = rotr32(high32(h), 17) | 1`; probe `i` (0..k-1): `g = h1 + i * delta` (uint32 wraparound), bit index `((uint64)g * nbits) >> 32`. Test: theoretical FPR at 10 bits/key and `k = 7` is `(1 - e^(-k n/m))^k = 0.82%`; the measured FPR over 1M absent keys must lie in `[0.5%, 1.3%]`; at 5 bits/key (k = 3) theory 9.2%, at 16 bits (k = 11) theory 0.046%; there must be zero false negatives. Not implemented, listed in the README as related work: Monkey (Dayan et al., SIGMOD 2017) allocating bits per level.

### 4.8 Block cache and table cache
Sharded LRU: 16 shards by `hash(file_number, offset) >> 28`, each shard has its own mutex, a hash map and an intrusive doubly linked LRU list; entry charge = block payload size; eviction when a shard exceeds `capacity / 16`; values are `shared_ptr<const Block>` so an evicted block stays valid for readers holding it. Compaction and `VerifyIntegrity` reads use `fill_cache = false`. The table cache is an LRU of open `TableReader`s (file handle + index + filter) keyed by file number, capacity `max_open_files - 10`.

### 4.9 Write path, durability and recovery ordering (the rules that make kill -9 safe)
1. **Group commit.** Writers enqueue; the front writer is the leader, merges queued batches (up to 1 MiB; the group is synced if any member requires it, and a non-sync writer merged into such a group simply gets the extra durability), calls `MakeRoomForWrite` (stall rules below), assigns sequences, releases the DB mutex, appends all batch records with one `write(2)`, `fdatasync`s if required, inserts into the memtable, retakes the mutex, publishes `last_sequence` (release store), completes followers. This is the usual commit-group scheme used by LevelDB and RocksDB. Throughput of synchronous writes grows with the number of writer threads because one `fdatasync` covers the group (experiment E5).
2. **Stalls.** If the active memtable is full and an immutable one is still being flushed: wait. If L0 has >= `l0_stop` files: wait. If >= `l0_slowdown`: sleep 1 ms once per write.
3. **Memtable switch.** `fdatasync` and close the old WAL (so that every non-last WAL is fully durable even under `kNever`), create `NNNNNN.log` for the new one, `SyncDir`, then swap memtables. The old memtable becomes `imm_` and is flushed by the background thread.
4. **Flush** (`imm_` -> one L0 file): build `MMMMMM.sst` with `TableBuilder` (all entries including tombstones), `fdatasync` the file, `SyncDir`; then append a `VersionEdit {log_number = new WAL, add file, last_sequence}` to the MANIFEST and `fdatasync` it; **only then** drop `imm_` and delete the old WAL(s). Flush outputs always go to L0 (LevelDB sometimes pushes them to L1-L2; skipping that is a simplification noted in DESIGN.md).
5. **Compaction** (section 4.10): outputs are `fdatasync`ed and the directory synced **before** the edit `{delete inputs, add outputs}` is appended and `fdatasync`ed to the MANIFEST; input files are deleted only after that edit is durable and no `Version` references them (the last `shared_ptr<FileMeta>` owner unlinks the file).
6. **MANIFEST.** A log of `VersionEdit` records using the framing of 4.4. The first record of every MANIFEST is a full snapshot edit. `VersionEdit` = a sequence of `varint32 tag | fields`: `1 log_number(varint64)`, `2 next_file_number(varint64)`, `3 last_sequence(varint64)`, `4 add_file(varint32 level, varint64 number, varint64 file_size, varint64 num_entries, varint32 klen smallest_internal_key, varint32 klen largest_internal_key)`, `5 delete_file(varint32 level, varint64 number)`, `6 compact_pointer(varint32 level, varint32 klen internal_key)`; unknown tags are `Corruption`. A MANIFEST is named `MANIFEST-NNNNNN`.
7. **CURRENT.** Text file containing the MANIFEST file name and `\n`. Updated by writing `CURRENT.tmp`, `fdatasync`, `rename` over `CURRENT`, `SyncDir`. Recovery treats a missing CURRENT with an empty directory as "new DB" and a missing CURRENT with other lsm files present as `Corruption`.
8. **Recovery** (`DB::Open`): take `flock` on `LOCK`; read CURRENT; replay the MANIFEST into a `Version` (a torn final MANIFEST record is dropped, an earlier corrupt one is `Corruption`); list the directory; every `*.log` with number >= `log_number` is replayed in numeric order into a memtable (a bad record ends that file; dropped bytes are always tolerated in the **last** log; in an earlier log they make `Open` fail with `Corruption` when `strict_recovery` is true and are logged and counted in stats otherwise); any recovered data is flushed to a new L0 file; start a fresh WAL; write a fresh MANIFEST holding one snapshot edit, `fdatasync`, swap CURRENT; then delete files not referenced (older MANIFESTs, WALs below `log_number`, `.sst` files not in the version, `.tmp`). Sequence numbers resume from `max(last_sequence in MANIFEST, highest sequence seen in replayed WALs)`. File numbers resume above every number seen on disk.
9. **Error policy.** Any I/O error from WAL append, `fdatasync`, flush, or MANIFEST write sets a sticky background error: later writes return it, reads keep working. A failed `fdatasync` is never retried (the kernel may have dropped the dirty pages and a retry can report false success; Rebello et al., "Can applications recover from fsync failures?", USENIX ATC 2020; Pillai et al., "All file systems are not created equal", OSDI 2014 for why each ordering rule above exists).
10. **Failpoints** (`util/failpoint.h`): `LSM_FAILPOINT("site")` expands to nothing unless built with `-DLSM_FAILPOINTS=ON`; when on, it reads `LSM_FP="site:n"` once at startup and calls `raise(SIGKILL)` (after printing `FAILPOINT site hit n` to stderr and flushing) on the n-th hit of that site. `LSM_FAILPOINT_WRITE("wal_torn_write", buf, len)` writes a random strict prefix of `buf` and then kills, which reproduces a torn record on disk. The site list is in M5a. Benchmarks and the timed-kill campaign use the build with failpoints OFF.

### 4.10 Leveled compaction
Source ideas: O'Neil et al., "The log-structured merge-tree (LSM-tree)", Acta Informatica 1996; Bigtable (Chang et al., OSDI 2006) for memtable + SSTable + minor/major compactions; LevelDB `doc/impl.md` and RocksDB's "Leveled Compaction" wiki for the level-sizing and trigger conventions.
- **Levels.** L0: files from flushes, may overlap, ordered by file number (newest first); invariant: only flushes create L0 files. L1..L6: sorted by smallest key, pairwise disjoint user-key ranges. Max bytes of level `L >= 1` = `level1_max_bytes * level_multiplier^(L-1)`.
- **Score.** `score(0) = num_L0_files / l0_compaction_trigger`; `score(L) = bytes(L) / max_bytes(L)`. The background thread flushes `imm_` first; otherwise it compacts the level with the highest score if `score >= 1`.
- **Pick.** L0: the oldest L0 file, expanded with every L0 file whose range overlaps the growing union, plus all overlapping L1 files. L>=1: one file chosen round-robin through the key space (remember the largest key of the last compaction at that level in `compact_pointer`; take the first file starting after it, wrapping), plus all overlapping files in L+1. Experiment E6 compares this with "minimum overlapping bytes" selection (the RocksDB `kMinOverlappingRatio` idea), kept behind `Options::compaction_pick`.
- **Trivial move.** If the chosen file has no overlap in L+1 and its overlap with L+2 is <= `10 x target_file_size`, move it by a MANIFEST edit with no rewrite (big write-amplification saver for sequential keys). Toggle `Options::allow_trivial_move` for E6.
- **Merge.** Heap-based `MergingIterator` over input files (L0 files one by one, deeper levels one concatenating iterator per level). For each user key keep the newest entry only (no snapshot API exists, so every older version is garbage; iterators pin whole `Version`s and so are unaffected). Drop a tombstone if no file in levels deeper than the output level has a key range containing the user key. Split the output when it reaches `target_file_size`, or when its range would overlap more than 10 grandparent (L+2) files.
- **Install.** Section 4.9 rule 5. Compaction input reads bypass the block cache.
- **Manual.** `CompactRange` compacts every level that overlaps the range, top down, into the next level (used by tests and as an optional bench "settle" step).
- **Settle** for benchmarks: `WaitForBackgroundIdle()`.

### 4.11 Reads and iteration
`Get`: under the DB mutex copy `shared_ptr`s to the active memtable, `imm_` and the current `Version`, read `last_sequence`; unlock; search active memtable, `imm_`, L0 newest-first (skip files whose `[smallest, largest]` excludes the key, then Bloom, then block), then for each level L1.. binary-search the one file whose range may contain the key. First hit decides: value -> return it, tombstone -> NotFound. `DBIter`: a `MergingIterator` over memtable iterators, L0 file iterators and one concatenating iterator per deeper level; it yields, per user key, the newest entry with `seq <= snapshot`, skipping tombstones. It holds the three `shared_ptr`s so the memtables and the exact file set stay alive and unchanged.

### 4.12 Statistics (`DbStats`, atomic counters, used by the experiments)
`wal_bytes, sst_bytes_flush, sst_bytes_compaction, manifest_bytes, user_bytes_written (keys + values), puts, deletes, gets, bloom_checks, bloom_negatives, bloom_false_positives (filter said maybe, key absent), data_block_reads, block_cache_hits, block_cache_misses, table_cache_hits, table_cache_misses, files_per_get (histogram), stall_micros, num_flushes, num_compactions, trivial_moves, wal_syncs, group_commit_batches (histogram of group sizes)`. Exposed through `GetStats()` and `GetProperty("lsm.stats")`.

---------------------------------------------------------------------------

## 5. Repository layout

```
lsm-engine/
  CMakeLists.txt  CMakePresets.json       presets: dev (RelWithDebInfo), release (-O2 -DNDEBUG), asan (address,undefined), tsan, fuzz, cov, crash (release + LSM_FAILPOINTS)
  environment.yml  requirements.txt       conda env (clang 23, cmake, ninja, gtest, benchmark, leveldb 1.23, python libs); pip libs for the scripts
  SPEC.md  PROGRESS.md  README.md  LICENSE  .gitignore
  docs/FORMAT.md  docs/DESIGN.md          every on-disk byte (with golden hex dumps) / trade-offs and rejected alternatives
  include/lsm/{db.h, options.h, slice.h, status.h, write_batch.h, iterator.h, env.h}
  src/util/{coding.h, crc32c.{h,cc}, hash.{h,cc}, arena.{h,cc}, random.h, histogram.{h,cc}, failpoint.h, mutexlock.h}
  src/env/{posix_env.cc, env.cc}
  src/wal/{log_writer,log_reader}.{h,cc}
  src/memtable/{skiplist.h, memtable.{h,cc}}
  src/table/{block_builder,block}.{h,cc}  bloom.{h,cc}  table_builder.{h,cc}  table_reader.{h,cc}  merger.{h,cc}  concat_iterator.{h,cc}
  src/cache/{lru_cache.{h,cc}, table_cache.{h,cc}}
  src/db/{write_batch.cc, version_edit.{h,cc}, version_set.{h,cc}, db_impl.{h,cc}, db_iter.{h,cc}, compaction.{h,cc}, recovery.cc, dbformat.h, filename.{h,cc}}
  testutil/{model.h, workload.{h,cc}, fault_env.{h,cc}, test_util.h}   shared by tests, tools, bench
  tests/*_test.cc   (one per component) + model_test.cc, concurrency_test.cc, recovery_test.cc, crash_sim_test.cc, golden_test.cc, fuzz/*.cc
  tools/{lsm_dump.cc, crashtool.cc}       crashtool write|verify (M5a)
  bench/{lsm_bench.cc, engine.h, engine_lsm.cc, engine_leveldb.cc, micro/*.cc}
  scripts/{build.sh, run_tests.sh, run_bench.py, run_crash.py, plot.py, build_leveldb_control.sh}
  results/{raw/*.jsonl, summary.csv, crash/*.json, figures/*.png}   committed (small); produced by the scripts only
  data/ logs/ build/ private/ .venv/                                  gitignored
```

CMake: C++20, `-Wall -Wextra -Wpedantic -Werror`, `-fno-omit-frame-pointer`, no `-march=native` (portable binary, runtime CPU dispatch for CRC). Library target `lsm` (static), tools and tests link it. `find_package(GTest)`, `find_package(benchmark)`, `find_package(leveldb)` (bench only; `-DLSM_BUILD_BENCH=ON` default, `OFF` builds the engine with no LevelDB). Use the swecy compiler: `CC=$E/bin/clang CXX=$E/bin/clang++` with `-DCMAKE_PREFIX_PATH=$E`, linker lld.

---------------------------------------------------------------------------

## 6. Milestones with measurable acceptance checks

Seven milestones. "Pass" means exit code 0 of the named command on the release/ASan/TSan presets as stated. Every milestone ends with a commit.

### M1. API, build, model test
- Work: all of `include/lsm/`, CMake and presets, `Env` + `PosixEnv`, util (coding, CRC32C, hash, arena, random), `WriteBatch`, `testutil/model.h` (std::map oracle with the same API incl. scan), `model_test`.
- **Model test** (`tests/model_test.cc`): per seed run 5,000 random operations against the engine and the oracle, comparing after each: Put, Delete, Get (hits and misses), batch Write, forward Scan over a random range with random limit, iterator Seek+Next runs, `FlushMemTable`, `CompactRange`, clean close + reopen, and (from M5 on) crash-style reopen (drop the DB object without close using `FaultEnv`). Options for model runs are tiny (`write_buffer_size` 4-64 KiB, `block_size` 128-1024, `target_file_size` 8 KiB, `level1_max_bytes` 32 KiB, `bloom_bits_per_key` in {0, 4, 10}) so a few thousand ops build a 4-5 level tree; key space is 200 keys (many overwrites and deletes), keys include the empty key, a 4096-byte key and keys sharing long prefixes; values include empty and up to 100 KB. At the end of a seed and after every reopen: full scan equals the oracle, `VerifyIntegrity()` is OK. Seeds are deterministic; a failure prints the seed and the first diverging op.
- Acceptance: unit tests for util (CRC vectors in 4.1, varint round-trip + truncation, arena, random reproducibility) pass; `model_test` passes **1,000 seeds** on `asan` and 100 seeds on `tsan`; build has zero warnings.

### M2. Write path
- Work: WAL writer/reader, skip list, memtable, group-commit write path, sync policies, WAL replay in `Open`, flush to SSTable (needs M3's TableBuilder: land M2 and M3 together in build step 1, but keep the commits separate), WAL rotation.
- Acceptance: WAL tests: round trip of random records (sizes 1 B..4 MiB), truncation at every byte offset of a 100-record log yields exactly the records completely before the cut, a flipped bit in record k yields exactly records `0..k-1`, zero-filled tail ends cleanly; skip-list: ordering and concurrent readers+writer under TSan with no reports; `WriteBatch` atomicity: a batch cut in the WAL is never partially applied after replay; group-commit test: 8 threads x 10k Puts with `kEveryWrite` end with `wal_syncs < total_commits` (grouping happened) and every key readable.

### M3. SSTable, Bloom filter, cache, read path
- Work: block builder/reader, Bloom, TableBuilder/TableReader, footer, block cache, table cache, read path (memtable, imm, L0 newest first, deeper levels), `lsm_dump sst`.
- Acceptance: block seek/iterate vs sorted vector over random keys and all restart intervals {1, 2, 16}; Bloom FPR/false-negative test of 4.7; table round trip for 100k entries incl. tombstones and 1-entry/empty-value edge cases; `TableReader::Open` rejects every single-byte flip in the footer and in the index block (loop over all bytes of a small file), and a flipped data-block byte is `Corruption` with `verify_checksums` on; golden test: a fixed 5-entry table is byte-for-byte equal to the hex dump committed in `docs/FORMAT.md`; cache test: capacity respected, LRU order, concurrent get/insert under TSan; libFuzzer targets for `Block` decode, `TableReader::Open`+scan on arbitrary bytes, `LogReader`, `VersionEdit::Decode`, `WriteBatch::Decode` each run 60 s on core 13 with ASan+UBSan without a crash (corpora and crashes stay out of git).

### M4. Compaction and MANIFEST
- Work: `VersionEdit/Version/VersionSet`, MANIFEST + CURRENT, recovery (4.9 rule 8), background thread, flush scheduling, leveled compaction (4.10), trivial move, stalls, `compact_pointer`, `DbStats`, `lsm_dump manifest|wal`, `VerifyIntegrity`.
- Acceptance: after loading 200k random keys with tiny options, `VerifyIntegrity()` is OK, levels >= 1 are disjoint and sorted, no L0 overflow beyond `l0_stop`; tombstone test: delete every key, then `CompactRange(all)`: zero live SSTable files and zero entries remain (checked with `lsm_dump`); overwrite test: after a full `CompactRange`, the entry count over all live files equals the live key count (every shadowed version is gone); restart test: random ops, clean close, reopen, state equals the oracle, 200 consecutive reopen cycles; orphan test: stray `.sst`, `.tmp`, old MANIFEST and old `.log` files are removed at open and a valid one is untouched; iterator pinning test: an iterator created before a heavy compaction keeps returning the pre-compaction view and the files it needs are still on disk until it is destroyed, then deleted; `model_test` still passes 1,000 seeds on `asan`.

### M5. Crash safety
- Work: `FaultEnv`, failpoints, `crashtool`, `scripts/run_crash.py`, a campaign, bug fixing until it is clean.
- Definitions. **Acknowledged** = `DB::Put/Delete/Write` returned `ok` under the configured policy. Real kill -9 does not lose page-cache data, so the real campaign checks process-crash safety and ordering at every failpoint, and `FaultEnv` checks power-loss semantics (what `fsync` buys).
- **5a. Real `kill -9` campaign** (`scripts/run_crash.py`, background with `setsid nohup`, logs under `logs/`, per-run JSON under `results/crash/`): **>= 640 runs = 300 timed + 340 failpoint**, on cores 13-14.
  - Writer = `crashtool write --db D --seed S --threads T --policy P --small-options`: runs the crash workload (4.1 generator, section 3) forever with tiny options (write buffer 256 KiB, target file 128 KiB, `level1_max_bytes` 1 MiB so flushes and compactions run constantly), after every returned write it does one `write(1, "<thread> <i> <bg-state>\n")` so the parent's pipe holds exactly the acknowledged prefix (`bg-state` = `idle|flush|compact` sampled from `GetProperty("lsm.bg-state")`).
  - **Timed runs (300):** the harness sends `SIGKILL` after a uniform random 30-3000 ms from the first ack. Mix: 150 with `kEveryWrite`, 100 with `kNever`, 50 with `kInterval`; threads in {1 (200 runs), 4 (100 runs)}. The harness histograms the `bg-state` of the last ack of each run, and reports how many kills landed with a flush or compaction in progress; if fewer than 60 do, the campaign adds timed runs until it has 60 of each.
  - **Failpoint runs (340):** 17 sites x 20 runs, each with a random hit count `n` (1..K, K chosen per site so the site is reached) on a build with `-DLSM_FAILPOINTS=ON`. A run counts only if the child died of SIGKILL **and** printed its `FAILPOINT site hit n` line. Sites: `wal_before_write`, `wal_torn_write` (random prefix of a record is written), `wal_after_write_before_sync`, `wal_rotate_new_log_created`, `memtable_after_wal_before_insert`, `flush_mid_sst`, `flush_sst_synced_before_manifest`, `manifest_torn_write`, `manifest_written_before_sync`, `current_tmp_written_before_rename`, `flush_manifest_done_before_wal_delete`, `compact_mid_output`, `compact_outputs_synced_before_manifest`, `compact_manifest_done_before_input_delete`, `compact_trivial_move_before_manifest`, `recovery_after_replay_before_manifest`, `recovery_after_flush_before_wal_delete` (the last two are hit during `Open` itself: the harness first produces a DB that needs recovery, then kills the recovering process, then verifies, i.e. a double crash).
  - After each kill the harness runs `crashtool verify --db D --seed S --acked <per-thread counts from the pipe>` which opens the DB (recovery), then checks, **per thread**: (1) its counter key `!c<thread>` holds `M_t` with `M_t >= acked_t` (no acknowledged write lost, with `acked_t` the last index the harness saw) and `M_t <= acked_t + in-flight bound`; (2) the thread's key range equals `model(seed, thread, M_t)` exactly (recomputed with the oracle, so no prefix hole, no torn batch, no phantom or resurrected key); (3) `VerifyIntegrity()` is OK and `lsm_dump` finds no file referenced twice, missing, or unreferenced after `Open`; (4) the DB then accepts new writes. Chains: the same DB directory is reused for up to 20 consecutive runs (writer resumes at `M_t + 1` from the counter key), then deleted, so recovery from deep states is also tested.
  - Honesty requirements: the report states the exact run counts per policy/site, the fsync policy of each, the `bg-state` histogram, and any violation with its seed, run id and DB directory preserved under `data/crash-fail/` (gitignored). A violation is a bug to fix; the final reported campaign is a **complete re-run** on the final engine commit (hash recorded in `results/crash/summary.json`). The headline kill -9 count is that campaign's count of real kill -9 runs, and only if it reports zero violations.
- **5b. Simulated power loss** (`tests/crash_sim_test.cc`, in process, deterministic, **>= 5,000 crash/recover cycles** over >= 500 seeds, ASan build): `FaultEnv` is an in-memory file system that tracks per file `written_len` and `synced_len` and a list of directory operations (create, rename, delete) not yet covered by a `SyncDir`. `Crash(rng)` keeps, for each file, `synced_len + rand(0 .. written_len - synced_len)` bytes (optionally replacing the kept unsynced tail with zeros or garbage to exercise CRC rejection) and applies a random prefix of the pending directory operations. Checks as in 5a: with `kEveryWrite` every acknowledged write survives; with `kNever` and `kInterval` the recovered state is exactly `model(M)` for some prefix `M` (no holes, atomic batches); with `kNever` the loss is confined to the last WAL (rotation rule 4.9.3). The model has limits and the README says so: no page reordering inside a file (the kept part is always a prefix), no sector tearing, no lying disks.
- Acceptance: 5a and 5b both finish with 0 violations; the failpoint report shows every one of the 17 sites >= 20 counted runs; `FaultEnv` mutation checks: temporarily removing (a) the SST `fdatasync`, (b) the MANIFEST `fdatasync`, (c) the old-WAL sync at rotation makes the 5b suite fail within the same seeds (proves the harness can detect each bug; commit the mutation switches as `#ifdef LSM_MUTATE_*` test-only knobs, off by default).

### M6. Benchmarks
- Work: `bench/` driver and adapters, `scripts/run_bench.py`, LevelDB control build, experiments E1-E7 (section 7), plots, `results/summary.csv`, microbenchmarks (CRC32C GB/s, skip-list insert/s, Bloom probe ns, block seek ns) with Google Benchmark into `results/micro.json`.
- Acceptance: both adapters pass a verification pass (after fill, every key read back with the expected value) on N=1M; E1 completes with >= 5 interleaved repetitions; every number in `results/summary.csv` is produced by `scripts/run_bench.py` from `results/raw/*.jsonl`; the control LevelDB (source build, clang) is within 10% of the conda LevelDB on fillrandom and readrandom, else the control becomes the primary comparison and the README says why. **No performance threshold gates the milestone**, but if this engine is below 0.5x LevelDB on fillrandom or readrandom I must do a profiling pass (counters in 4.12, `gprof`/manual timers or callgrind if it installs cleanly with `$E/bin/conda install -n swecy valgrind --no-update-deps --dry-run` first) and make at most three evidence-driven optimisations, each recorded in PROGRESS.md and in README "What didn't work" if it did not help. After any change under `src/`, rerun the unit/model suite, and the M5 campaign if the change touches the write, flush, compaction, MANIFEST or recovery code.

### M7. README and wrap-up
- README with six sections: introduction, overview with the Mermaid architecture diagram, the results tables, the key plot, the format summary, the method, crash-test results and "What didn't work" with numbers, tech stack, setup and reproduce commands (generic, no host paths), contribution notes, and a conclusion with the limits. `docs/FORMAT.md` and `docs/DESIGN.md` complete. `LICENSE`, `environment.yml`, clean `git status`, `data/` emptied, no running jobs, no containers.
- Acceptance: a fresh clone builds and runs `scripts/run_tests.sh` (unit + model 100 seeds + crash_sim 500 cycles) in under 10 minutes on the 2 cores; every number in README is traceable to a file under `results/` and the command is named; the headline claim is stated with the measured numbers or reworded to what the numbers support (section 7.7); the README is first person singular, plain and factual.

---------------------------------------------------------------------------

## 7. Measurement plan, experiments, results format

### 7.1 Fair-comparison protocol (applies to every engine-vs-LevelDB number)
Same machine, same core set (`taskset -c 13,14` for **both** engines; one foreground thread, one background thread each), same workload generator and seeds, same N / key size / value size, same sync setting (`sync = false` unless the row says otherwise), compression off on both, same 4 MiB write buffer, 4 KiB blocks, restart interval 16, 2 MiB files, Bloom 10 bits, 8 MiB block cache, 1000 open files, same L0 triggers, `verify_checksums = false` on reads for both, fresh empty DB directory on the same filesystem for every run. Repetitions are **interleaved**: rep r runs engine A then B for even r and B then A for odd r. Minimum 5 repetitions. Report median and min-max. Write `/proc/loadavg` before and after every run next to the number (the host load average is 15-45 from other users: say so). Before a timed phase both engines call their "settle" (ours: `WaitForBackgroundIdle()`; LevelDB: poll `GetProperty("leveldb.stats")` until it is unchanged for 3 consecutive seconds and L0 file count is below 4). Settle time is excluded from throughput but included in write-amplification accounting.

### 7.2 Workloads (names follow db_bench; each is one function in `bench/lsm_bench.cc` calling the engine adapter)
| Workload | Definition |
|---|---|
| fillseq | N puts of `Key(0..N-1)` in order into a fresh DB |
| fillrandom | N puts of `Key(0..N-1)` in a seeded random permutation order (each key exactly once; db_bench draws with replacement, I use a permutation so every key exists and readrandom can assert a 100% hit rate; both engines get the identical sequence) into a fresh DB |
| overwrite | N puts of uniform random keys (with replacement) onto the existing DB |
| readrandom | R gets of uniform random keys in `[0,N)`; every key exists, hit rate asserted to be 100% |
| readmissing | R gets of keys that were never inserted (Bloom-filter path); hit rate must be 0 |
| readseq | one full forward scan; sums key+value bytes (this is also `live_user_bytes`) |
| deleterandom | N/5 deletes of uniform random keys |
| fillsync | `sync = true` puts, `N_sync = 2000` ops, threads in {1, 8} (fdatasync cost on this host is about 12 ms at current load, so N is small) |

Sequences, each in a fresh DB: `A: fillseq`; `B: fillrandom -> readrandom -> readmissing -> readseq -> overwrite -> deleterandom`; `C: fillsync(1 thread)`, `fillsync(8 threads)`. Per-op latency is recorded for every operation with `steady_clock` into a 1 ns .. 10 s log-linear histogram (HDR-style, 2% resolution) and reported as p50, p99, p99.9, max.

### 7.3 Metrics
- Throughput = ops / wall seconds of the timed phase. MB/s = user bytes (key+value) / s.
- **Write amplification** = (`wchar` delta from `/proc/self/io` over the phase including settle) / user bytes written; identical definition for both engines (bytes handed to `write(2)`: WAL + SST + MANIFEST). For this engine the engine's own counters (4.12) are reported alongside as a cross-check.
- **Space amplification** = on-disk bytes of the DB directory (sum of `st_blocks * 512`) after settle / `live_user_bytes` from readseq.
- **Read amplification** (this engine only): `data_block_reads/gets`, files consulted per get (histogram), Bloom negative rate.
- Time series: ops completed per second during fillrandom for both engines (the stall plot).

### 7.4 Experiments matrix
| ID | Question | Factors | Engines | Reps | Output |
|---|---|---|---|---|---|
| E1 | headline comparison | workloads of sequences A, B (100 B values, N = 5M, R = 1M) | lsm, LevelDB (conda), + LevelDB control for fillrandom/readrandom | 5 | main results table, key plot |
| E2 | value size | value 16, 100, 1000, 4000 B at constant ~600 MB user data; fillrandom + readrandom | lsm, LevelDB | 3 | table + line plot |
| E3 | Bloom filter | `bits_per_key` in {0, 5, 10, 16}; readmissing + readrandom; measured FPR vs theory | lsm (LevelDB bits 0/10 for reference) | 3 | table, FPR plot |
| E4 | block cache | capacity in {0.5, 8, 64, 512} MiB x {uniform, zipfian 0.99} readrandom | lsm, LevelDB | 3 | table + plot |
| E5 | durability cost | `kNever` / `kInterval(100 ms)` / `kEveryWrite`; threads {1, 2, 4, 8, 16}; N = 2000 per thread for sync, 1M for no-sync | lsm (LevelDB sync=false/true at 1 and 8 threads) | 3 | plot: writes/s vs threads |
| E6 | compaction design | pick policy {round-robin, min-overlap} x trivial move {on, off} x `write_buffer_size` {1, 4, 16 MiB}; fillrandom + fillseq; write amp, space amp, p99, stall time | lsm | 3 | table |
| E7 | long run | fillrandom 20M keys (about 2.3 GB), per-second throughput and cumulative write amp | lsm, LevelDB | 2 | time-series plot (the key plot's second panel) |

### 7.5 Results table columns (`results/summary.csv`; README shows the E1 subset first)
`experiment, engine, workload, params, reps, ops_per_sec_median, ops_per_sec_min, ops_per_sec_max, mb_per_sec, p50_us, p99_us, p999_us, max_us, write_amp, space_amp, ratio_vs_leveldb, loadavg_before, loadavg_after, cores, git_sha, cmd`. Raw one-JSON-line-per-run files in `results/raw/` keep everything including the per-second series.

### 7.6 The key plot
`results/figures/key_plot.png`: two panels. (a) grouped bars of median ops/s per E1 workload, this engine vs LevelDB, error bars = min-max across reps, ratio annotated above each pair; (b) fillrandom throughput over time (E7) for both engines, so write stalls and compaction pauses are visible. Secondary figures: durability cost (E5), Bloom FPR vs theory (E3), cache size (E4).

### 7.7 Headline claim: what is measured, and how it is reworded if the result is weak
| Claim | Measurement (exact) | If it cannot be measured or is not good |
|---|---|---|
| random writes per second | E1 `fillrandom`, 100 B values, N = 5M, `sync = false` (WAL written to the OS, not fsynced), median of 5 interleaved reps, 2 pinned cores; value = median / 1000 rounded to 2 significant digits. The `kEveryWrite` number from E5 is quoted separately in the README, never merged into this one. | State "(unsynced)" next to the number. If a rep set is too noisy (max/min > 1.5) rerun at a quieter time and report the spread in README; do not pick the best rep. |
| point reads per second | E1 `readrandom`, same DB, one reader thread, 100% hit rate asserted, warm OS page cache, median of 5; /1000, 2 significant digits. | Add "(warm page cache)" next to the number. |
| ratio to LevelDB | `ratio = ours / leveldb` (medians, same protocol) for fillrandom and readrandom; report the percentage `100 * (1 - min(ratio_write, ratio_read))` below LevelDB if `min <= 1`. | If both ratios >= 1: reword "matching or exceeding LevelDB on the same workloads". If `Z > 25`: state the real ratios for random writes and for point reads separately. If only one workload is worse, name it. The LevelDB used is the conda 1.23 build unless the control differs by > 10% (then the control, named). |
| kill -9 runs with no lost acknowledged write | the complete M5a campaign on the final engine commit: count of real kill -9 runs with 0 violations (target >= 640). Policy, sites and run counts in README. | If any acknowledged write was lost the bug is fixed and the whole campaign rerun; if it cannot be fixed the README says what was actually observed. Simulated power-loss cycles (5b) are quoted separately, never added into the kill -9 count. |

---------------------------------------------------------------------------

## 8. Resource plan (cores 13-14 only)

| Activity | Cores | Time (estimate) | Memory | Disk |
|---|---|---|---|---|
| builds, tests (`ninja -j2`, `ctest -j2`) | 13-14 | build 3-6 min; unit < 2 min; model 1,000 seeds on ASan ~ 15-25 min | ASan up to 3 GB | build dirs < 1.5 GB total |
| fuzz targets, 60 s each, 5 targets, run one at a time | 13 | 5 min | < 1 GB | corpus under `data/` |
| crash campaign 5a (640 runs, about 3-6 s each incl. verify) | 13-14 via `taskset`, never together with benchmarks | 40-70 min | < 2 GB | each DB dir < 200 MB, deleted after each chain |
| crash sim 5b (5,000 cycles) | 13-14 | 5-10 min | < 1 GB (in-memory FS) | none |
| E1 (5 reps x 2 engines x sequences A+B+C) | 13-14 | about 60-90 min | < 2 GB per process | peak 2.5 GB, deleted after each run |
| E2-E6 | 13-14 | about 2-3 h total | < 2 GB | < 3 GB peak |
| E7 (20M keys, 2 engines x 2 reps) | 13-14 | about 40 min | < 2 GB | 2.5 GB peak per run |

Benchmarks and crash campaigns never run at the same time (they would perturb each other); jobs longer than 2 minutes start with `setsid nohup ... > logs/<name>.log 2>&1 &`, are polled, and are not left running at the end of a step. Total disk of `data/` stays <= 10 GB; delete DBs as soon as a run ends. All timing numbers carry the load average; with the host at load 15-45, absolute numbers are only meaningful as engine-vs-engine ratios measured with the interleaved protocol.

---------------------------------------------------------------------------

## 9. Risks

| Risk | Impact | Mitigation |
|---|---|---|
| Host noise (load 15-45, cores not isolated) corrupts timings | unfair or unrepeatable numbers | interleaved reps, median + min-max, load average recorded, claims limited to ratios, rerun when spread > 1.5x |
| Engine slower than LevelDB by > 2x | weak headline | design is already close to LevelDB's; counters + profiling pass with at most 3 evidence-driven changes; likely suspects listed: per-`Get` `shared_ptr` atomic ops under the DB mutex, per-op heap allocation, memtable insert cost, block-cache lock contention. Honest ratio reported either way |
| `fdatasync` is slow here (about 12 ms at present load) | sync benchmarks tiny and noisy | small N for sync rows, many threads for group-commit rows, report latency |
| A crash bug found late | rework of the write/flush/compaction ordering | failpoints at every boundary from M5 onward, FaultEnv mutation checks prove detection power, campaign re-run after any engine change |
| kill -9 is a weak model of power loss | over-claiming | README separates 5a (process crash) from 5b (simulated power loss) and lists what 5b does not model (reordering, torn sectors, lying disks, ext4 specifics) |
| Warm page cache hides disk reads | read numbers measure CPU path | stated in README; E4 shows cache sensitivity; cold-cache not possible without root |
| LevelDB conda build differs from clang -O2 | unfair comparison | source-built control within 10% check (M6) |
| Disk 97% full, 15 GB cap | ENOSPC mid-run | DBs deleted after each run, `df` checked before each large run, N configurable |
| Memory: only about 17 GB free on host | OOM kills | 12 GB cap, processes < 3 GB, ASan runs one at a time |
| MANIFEST grows unbounded in long runs | slow reopen | rewritten as one snapshot at every open; documented ceiling (no mid-run rollover), expected size < 1 MiB even for E7 |
| One global mutex limits multi-thread read scaling | not a goal on 2 cores | documented in DESIGN.md as the known ceiling; upgrade path: thread-local cached super-version (RocksDB style) |
| Scope creep (snapshots, reverse scan, compression) | schedule | listed as non-goals; only added if all milestones are done |

---------------------------------------------------------------------------

## 10. Build steps

Sequential. Each step ends with a commit (Conventional Commits, no trailers), an updated PROGRESS.md and a clean `git status`. Steps may be split into several commits (one per milestone/component). No step leaves background jobs running.

### Step 1: core engine (M1 + M2 + M3 + the non-compacting half of M4)
- **Milestones:** M1, M2, M3, and from M4 only `VersionEdit/VersionSet`, MANIFEST + CURRENT, recovery and the flush path (all flushed files go to L0; no compaction yet; no L0 stalls).
- **Goal:** a working durable DB: `Open/Put/Delete/Write/Get/Iterator/Scan`, WAL with sync policies and group commit, skip-list memtable, SSTables with Bloom filter and footer, block and table caches, MANIFEST-based restart, `lsm_dump`, `docs/FORMAT.md` (first complete version with golden hex dumps), CMake presets, `environment.yml`, `requirements.txt`.
- **Acceptance checks:** all M1, M2, M3 acceptance items; restart test (200 clean reopen cycles) passes with L0-only trees; `model_test` 1,000 seeds on `asan` and 100 on `tsan` (compaction ops are skipped in this step); fuzz targets 60 s each clean; `ctest` green on `dev` and `asan` presets; zero compiler warnings; FORMAT.md golden test green.

### Step 2: compaction and crash safety (rest of M4 + M5)
- **Milestones:** M4 (leveled compaction, trivial move, tombstone dropping, stalls, `compact_pointer`, stats, `VerifyIntegrity`, iterator pinning), M5 (FaultEnv, failpoints, `crashtool`, `run_crash.py`).
- **Goal:** the engine is complete and crash-safe: bounded read amplification, bounded space, and evidence that every ordering rule matters.
- **Acceptance checks:** all M4 acceptance items; `model_test` 1,000 seeds on `asan` with compaction ops enabled and 100 on `tsan`; 5b: >= 5,000 simulated power-loss cycles with 0 violations and the three mutation checks failing as required; 5a: >= 640 real kill -9 runs, every one of the 17 sites with >= 20 counted runs, 0 violations, `results/crash/summary.json` written with the commit hash; `FORMAT.md` updated for MANIFEST edits; `docs/DESIGN.md` first full draft.

### Step 3: benchmarks and tuning (M6)
- **Milestones:** M6.
- **Goal:** trustworthy numbers against LevelDB and the experiment set E1-E7 with plots, plus any evidence-driven optimisation.
- **Acceptance checks:** all M6 acceptance items; `results/summary.csv`, `results/raw/*.jsonl`, `results/micro.json` and the figures exist and are reproduced by `scripts/run_bench.py` + `scripts/plot.py`; the control-vs-conda LevelDB check is recorded; if any file under `src/` changed in this step the unit/model suite is green and the M5 campaign (5a and 5b) was rerun in full on the final commit with 0 violations; PROGRESS.md lists every optimisation tried, with before/after numbers.

### Step 4: documentation, final campaign, wrap-up (M7)
- **Milestones:** M7.
- **Goal:** a repository an interviewer can read top to bottom: README with the architecture diagram, results tables, key plot, format summary, crash results, "What didn't work", reproduce steps and limits; final `FORMAT.md` and `DESIGN.md`; the headline claim stated per 7.7.
- **Acceptance checks:** all M7 acceptance items; every README number cites a file in `results/` and a command; fresh-clone test (clone to a temp dir under `data/`, build, `scripts/run_tests.sh`) passes in < 10 minutes; `git status` clean, no files > 5 MB tracked, `data/` removed, no processes of this repo running; final commit message `docs: add README and final results` (or equivalent) and PROGRESS.md "Status" set to done.

# On-disk format

Every byte `lsm-engine` writes is described here. The layouts are my own, built from well-known
techniques (LSM-tree: O'Neil et al. 1996, Bigtable 2006; prefix-compressed blocks with restart
points; Bloom filters; write-ahead logging). I read LevelDB's public format notes for ideas and
wrote these layouts independently, so the byte formats are **not** compatible with LevelDB's.

All fixed-width integers are **little endian**. `varint` is LEB128 (7 bits per byte, low group
first, high bit = "more"): at most 5 bytes for 32-bit and 10 bytes for 64-bit values; a decoder
rejects truncated input, a 6th byte (32-bit) or an 11th byte / a 10th byte above 1 (64-bit).
`lenprefixed(x)` = `varint32 len(x) | x`.

The worked examples at the end are real output of the code. A golden test
(`tests/table_test.cc`, `TableTest.GoldenFiveEntryTable`) pins the table example byte for byte,
and `scripts/parse_sst.py`, a separate pure-Python parser that shares no code with the engine,
decodes the same bytes and verifies every checksum, the key order and the Bloom probes.

## 1. Directory layout

```
CURRENT            text: the name of the live MANIFEST, newline-terminated (absent only in a database
                   that has never finished its first Open)
MANIFEST-NNNNNN    log of version edits (framing of section 4)
NNNNNN.log         write-ahead log
NNNNNN.sst         sorted string table
LOCK               empty; held with flock for the lifetime of a DB object
CURRENT.tmp        only while CURRENT is being replaced (removed at Open)
```

`NNNNNN` is a decimal file number, zero padded to at least 6 digits. One counter (`next_file_number`)
numbers WALs, tables and MANIFESTs, so a number is never reused.

## 2. Checksums and hashing

**CRC32C** (Castagnoli, reflected polynomial `0x82F63B78`, initial value and final xor `0xFFFFFFFF`).
Test vectors (RFC 3720 appendix B.4, recomputed independently): `"123456789"` -> `0xE3069283`;
32 zero bytes -> `0x8A9136AA`; 32 x `0xFF` -> `0x62A8AB43`; bytes `0..31` -> `0x46DD794E`;
bytes `31..0` -> `0x113FDB5C`.

**Masking.** The value stored on disk is `mask(c) = rotr32(c, 15) + 0xA282EAD8` (mod 2^32). A CRC of
data that itself contains CRCs is a weak check; masking avoids that. The rotation amount and the
constant are the two values LevelDB's formats and the Snappy framing format use; they are the only
third-party constants in this repository. `mask(crc32c("123456789")) = 0xC78AB0E5`.

**Hash64** (used only by the Bloom filter, so it is part of the file format):

```
h = 0x9E3779B97F4A7C15 ^ n                       // n = byte length
for each full 8-byte little-endian word w:   h = (h ^ w) * 0xFF51AFD7ED558CCD;  h ^= h >> 32
w = remaining 0..7 bytes, little endian, zero padded (always applied, also when 0 bytes remain):
                                             h = (h ^ w) * 0xC4CEB9FE1A85EC53;  h ^= h >> 29
fmix64:  h ^= h >> 33; h *= 0xFF51AFD7ED558CCD; h ^= h >> 33; h *= 0xC4CEB9FE1A85EC53; h ^= h >> 33
```

All arithmetic mod 2^64. The finalizer is murmur3's `fmix64` (Austin Appleby, public domain).
Golden values: `Hash64("") = 0xA46F8F0F827CE72C`, `Hash64("a") = 0x5D2744726D37F45E`,
`Hash64("123456789") = 0xE2C10E1A36016C71`, `Hash64("0123456789abcdef") = 0x821D6AABC10BC41A`.

## 3. Keys

A user key is 0 to 4096 arbitrary bytes, a value 0 to 16 MiB. Inside the engine every entry carries an
**internal key**:

```
internal_key = user_key | fixed64(seq << 8 | type)        type: 0 = deletion (tombstone), 1 = value
```

`seq` is a 56-bit sequence number (a global counter; entry `i` of a batch gets `first_seq + i`).
Order: user key ascending (unsigned byte comparison, a proper prefix sorts first), then the 8-byte
trailer **descending**, so the newest version of a key comes first. A point lookup at snapshot `s`
seeks to `(user_key, s, value)` and the first entry with the same user key is the answer.

## 4. Write-ahead log and MANIFEST framing

```
record := fixed32 masked_crc32c(fixed32 len | payload) | fixed32 len | payload        (8 + len bytes)
file   := record*
```

There is no 32 KiB block structure, no fragmentation and no padding. `len` is `1 .. 128 MiB`.
The CRC covers the length field, so a damaged length cannot pass for a shorter record.

**Reader rule.** Read records in order. The first record that is incomplete (header or payload cut
short), has `len == 0`, has `len > 128 MiB`, or fails its CRC **ends the log**; everything after it is
ignored. The reader reports how many bytes it dropped and whether that looks like a *torn tail*
(the bad record runs to the end of the file, or only zeros follow) or mid-log corruption (good-looking
bytes follow the bad record). A length field that claims to run past the end of the file always counts as a
torn tail, whatever its value: garbage that never landed looks exactly like that, and only the last record
of a WAL or MANIFEST can be unsynced. Cost of this simpler framing: after one corrupt record the rest of that
file is lost (LevelDB's block format can resynchronise). A WAL only needs "longest valid prefix".

**WAL payload** = one `WriteBatch`:

```
batch := fixed64 first_seq | fixed32 count | entry*count
entry := u8 type | lenprefixed(key) | (type == 1 ? lenprefixed(value) : nothing)
```

Decoding checks that `count` entries parse and that no bytes remain; anything else is `Corruption`
and the batch is applied not at all (one batch = one record = atomic after recovery).

**MANIFEST payload** = one `VersionEdit`:

```
edit := (varint32 tag | fields)*
  1 log_number        varint64          WALs with a smaller number are fully covered by tables
  2 next_file_number  varint64
  3 last_sequence     varint64
  4 add_file          varint32 level | varint64 number | varint64 file_size | varint64 num_entries
                      | lenprefixed(smallest_internal_key) | lenprefixed(largest_internal_key)
  5 delete_file       varint32 level | varint64 number
  6 compact_pointer   varint32 level | lenprefixed(internal_key)
```

A flush edit adds one L0 file and raises `log_number`. A compaction edit deletes its inputs (levels L and
L+1), adds its outputs at L+1 and sets the `compact_pointer` of level L (L >= 1). A *trivial move* is the
same file number deleted at level L and added at level L+1 in one edit, with no new file on disk (example 7.4).
Unknown tags, levels >= 7 and internal keys shorter than 8 bytes are `Corruption`. The first record
of every MANIFEST is a **snapshot**: one edit holding all three counters and every live file.
Later records are deltas. The MANIFEST is rewritten from scratch at every `Open`.

**CURRENT** holds `MANIFEST-NNNNNN\n`. It is replaced by writing `CURRENT.tmp`, fdatasync, rename over
`CURRENT`, fsync of the directory.

## 5. SSTable

```
file   := data_block* filter_block? index_block footer
block  := payload | u8 compression_type (always 0) | fixed32 masked_crc32c(payload | compression_type)
handle := varint64 offset | varint64 size             (size = payload bytes; the 5-byte trailer is not counted)
footer := 56 bytes
```

**Footer** (the last 56 bytes of the file):

| offset | size | field |
|---|---|---|
| 0 | 8 | `filter_offset` (handle offset; 0 when there is no filter) |
| 8 | 8 | `filter_size` (0 = no filter block) |
| 16 | 8 | `index_offset` |
| 24 | 8 | `index_size` |
| 32 | 8 | `num_entries` (every entry, tombstones included) |
| 40 | 4 | `format_version` = 1 |
| 44 | 4 | masked CRC32C of bytes 0..43 |
| 48 | 8 | magic `0x4C534D5353540001` (bytes `01 00 54 53 53 4d 53 4c`) |

**Data / index block payload** = `entries | restart_array | fixed32 num_restarts`.

```
entry := varint32 shared | varint32 non_shared | varint32 value_len | key[shared..] (non_shared bytes) | value
restart_array := num_restarts x fixed32 (offsets of entries inside the payload)
```

Every 16th entry (`block_restart_interval`) is a *restart point*: it stores its full key
(`shared = 0`) and its offset goes into the restart array. For the other entries `shared` is the
length of the common prefix with the **previous entry's internal key**. A seek binary-searches
the restart keys, then scans forward at most 16 entries. A block with `num_restarts == 0`, a restart
array that does not fit, or a restart offset beyond the entries is `Corruption`; the decoder checks
every length against the payload, so damaged input cannot read out of bounds.

* **Data block**: key = internal key, value = user value. A block is closed as soon as its encoded
  size (entries + restart array + count) reaches `block_size` (4096 by default), so every block has at
  least one entry and may overshoot by one entry.
* **Index block**: one entry per data block. Key = the **last internal key of that data block** (not
  shortened to a separator: a deliberate simplification that costs a few bytes per block), value = the
  block's `handle` as raw bytes. A seek for `k` finds the first index entry with key >= `k`; that block
  is the only one that can hold the first entry >= `k`.
* **Filter block** (only if `bloom_bits_per_key > 0`): payload = `bit array (nbytes) | u8 k`, one filter
  for the whole file over the distinct **user keys**. Build: `nbits = max(64, n * bits_per_key)` rounded
  up to a multiple of 8, `k = clamp(round(bits_per_key * ln 2), 1, 30)` (10 bits -> k = 7). For a key:
  `h = Hash64(user_key)`, `g = low32(h)`, `delta = rotr32(high32(h), 17) | 1`; probe `i = 0..k-1` sets
  bit `((uint64)g * nbits) >> 32` and then `g += delta` (uint32 wraparound). Bit `b` is bit `b % 8` of
  byte `b / 8`. This is double hashing (Kirsch and Mitzenmacher 2008) with a multiply-shift range map.

**Reading** (`TableReader::Open`): read the last 56 bytes; check magic, version and footer CRC; read and
**always** checksum the index and filter blocks; keep both in memory. Data blocks are read on demand
(through the block cache), and their CRC is checked when `ReadOptions::verify_checksums` is set, or by
`VerifyIntegrity()`, which also checks key order and the entry count.

## 6. Ordering rules that make restart safe

These are the rules the recovery code relies on (SPEC 4.9). They are format-level because a file
may only be *named* by something that is already durable:

1. A table file is fdatasync'ed and its directory synced **before** a MANIFEST record names it.
2. A WAL is deleted only after a durable MANIFEST edit with a larger `log_number`.
3. A non-last WAL is fdatasync'ed in full when it is rotated out, so a bad record inside one is
   corruption, not a torn write.
4. `CURRENT` only ever points to a fully written, fdatasync'ed MANIFEST.
5. Files not named by the live MANIFEST (`.sst` orphans, old MANIFESTs, WALs below `log_number`,
   `.tmp`) are deleted at `Open`; file numbers resume above every number found on disk.
6. Compaction outputs are fdatasync'ed and the directory synced before the MANIFEST edit that adds them and
   deletes the inputs; that edit is fdatasync'ed before an input is unlinked, and an input is unlinked only
   when no `Version` or iterator still references it.
7. A directory with no `CURRENT` is a new database only if it holds no `.sst` file and no non-empty WAL (a
   crash during the very first `Open` leaves a MANIFEST, an empty WAL and perhaps `CURRENT.tmp`; nothing had
   been acknowledged). Otherwise `Open` fails with `Corruption` instead of treating real data as orphans.

## 7. Worked examples

### 7.1 A five-entry table (golden, byte for byte)

Built with `block_size = 4096`, `block_restart_interval = 2`, `bloom_bits_per_key = 10` from the entries
(user key, seq, type, value): `apple,5,put,red`, `apple,2,put,green`, `banana,4,del,""`,
`cherry,3,put,dark`, `cherry-pie,1,put,x` (sorted: user key ascending, newest first). 221 bytes:

```
000d036170706c65010500000000000072656406070502000000000000677265656e000e0062616e616e610004000000
000000000e0463686572727901030000000000006461726b0012016368657272792d7069650101000000000000780000
0000220000004800000003000000005224ddc8d91f86a341a10024070098cb64930012026368657272792d7069650101
000000000000006e0000000001000000007946e4047300000000000000090000000000000081000000000000001f0000
0000000000050000000000000001000000468132b501005453534d534c
```

(The test holds the same bytes as one hex string, `LSM_GOLDEN_HEX`.) Decoded:

| bytes | meaning |
|---|---|
| 0 - 18 | entry 0, restart: `00` shared, `0d` non_shared 13, `03` value_len; key `apple` + trailer `01 05 00 00 00 00 00 00` (seq 5, type 1); value `red` |
| 19 - 33 | entry 1: shared `06` (`apple` and the trailer's first byte `01`), non_shared `07`, value_len `05`; delta `02 00 00 00 00 00 00` (seq 2); value `green` |
| 34 - 50 | entry 2, restart: `banana` + trailer `00 04 00 ..` (seq 4, type 0 = tombstone), value empty |
| 51 - 71 | entry 3: `cherry` + trailer `01 03 ..` (seq 3), value `dark` |
| 72 - 93 | entry 4, restart: `cherry-pie` + trailer `01 01 ..` (seq 1), value `x` |
| 94 - 105 | restart array `0`, `0x22` = 34, `0x48` = 72 |
| 106 - 109 | `num_restarts` = 3. The payload is 110 bytes |
| 110 - 114 | trailer: type `00`, masked CRC `5224ddc8` |
| 115 - 123 | filter payload: 8 bit-array bytes `d91f86a341a10024`, `k = 07` (5 keys x 10 bits < 64, so the 64-bit minimum applies) |
| 124 - 128 | filter trailer: `00`, CRC `98cb6493` |
| 129 - 159 | index payload (31 bytes): one entry, key = last key of block 0 (`cherry-pie` + trailer), value = handle `00 6e` (offset 0, size 110); restart array `0`, count 1 |
| 160 - 164 | index trailer: `00`, CRC `7946e404` |
| 165 - 220 | footer: filter 115 + 9, index 129 + 31, 5 entries, version 1, CRC `468132b5`, magic |

### 7.2 A WAL record

`Write` of the batch {`Put("a","1")`, `Delete("b")`} as the first operation of a new database
(sequence 1) leaves this 28-byte file `000002.log`:

```
1c62081b 14000000 0100000000000000 02000000 01 01 61 01 31 00 01 62
crc      len=20   first_seq=1      count=2   put a=1         del b
```

The CRC bytes are the masked CRC32C of `len | payload`; `scripts/parse_sst.py`'s CRC routine recomputes
`0x1b08621c` (stored little endian as `1c62081b`).

### 7.3 A fresh MANIFEST and CURRENT

A new database writes `MANIFEST-000003` (14 bytes) and `CURRENT`:

```
MANIFEST-000003:  519eace0 06000000 01 02 02 04 03 00
                  crc      len=6    log_number=2, next_file_number=4, last_sequence=0
CURRENT:          "MANIFEST-000003\n"
```

The WAL `000002.log` is the one named by `log_number = 2`; number 1 is skipped because file numbers
start at 2, and number 3 is the MANIFEST itself, hence `next_file_number = 4`.

### 7.4 A trivial-move edit (a real MANIFEST record)

Taken from `MANIFEST-*` of a database that had run the crash workload with tiny options (record 7 of the file,
as printed by `lsm_dump manifest --entries`: `add L2 #13 ...`, `delete L1 #13`, `compact_pointer L1 ...`).
The file `000013.sst` was not rewritten; the edit only changes its level. 79 bytes:

```
66dbc1b9 47000000 010c 0215 038607 04 02 0d b4a50c 2e 0b 2163300145020000000000 13 74306b30303031323537390190010000000000
                                                      05 01 0d 06 01 13 74306b30303031323537390190010000000000
```

| bytes | meaning |
|---|---|
| `66dbc1b9` `47000000` | masked CRC, payload length 71 |
| `01 0c` | log_number = 12 |
| `02 15` | next_file_number = 21 |
| `03 86 07` | last_sequence = 6 + 7*128 = 902 |
| `04 02 0d b4a50c 2e` | add_file: level 2, number 13, size 201,396 (varint `b4 a5 0c`), 46 entries |
| `0b 21 63 30 | 01 45 02 00 00 00 00 00` | smallest internal key, 11 bytes: user key `!c0`, trailer type 1 / seq 581 |
| `13 74306b30303031323537 39 | 01 90 01 00 00 00 00 00` | largest internal key, 19 bytes: `t0k00012579`, type 1 / seq 400 |
| `05 01 0d` | delete_file: level 1, number 13 |
| `06 01 13 ...` | compact_pointer: level 1 = the same largest key, so the next compaction at L1 starts after it |

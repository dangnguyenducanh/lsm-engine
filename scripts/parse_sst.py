#!/usr/bin/env python3
"""Independent SSTable parser (pure Python, no engine code) used to cross-check docs/FORMAT.md.

Usage: parse_sst.py FILE | parse_sst.py --hex HEXSTRING
Decodes the footer, filter block, index block and every data block; verifies every CRC32C with a
bitwise implementation and re-checks the Bloom probes for every key. Exits non-zero on any mismatch.
"""
import struct
import sys

MAGIC = 0x4C534D5353540001
MASK_DELTA = 0xA282EAD8


def crc32c(data: bytes, crc: int = 0) -> int:
    c = crc ^ 0xFFFFFFFF
    for b in data:
        c ^= b
        for _ in range(8):
            c = (c >> 1) ^ 0x82F63B78 if c & 1 else c >> 1
    return c ^ 0xFFFFFFFF


def unmask(m: int) -> int:
    r = (m - MASK_DELTA) & 0xFFFFFFFF
    return ((r >> 17) | (r << 15)) & 0xFFFFFFFF


def varint(buf: bytes, pos: int):
    v = shift = 0
    while True:
        b = buf[pos]
        pos += 1
        v |= (b & 0x7F) << shift
        if not b & 0x80:
            return v, pos
        shift += 7


M64 = (1 << 64) - 1


def hash64(b: bytes) -> int:
    n = len(b)
    h = (0x9E3779B97F4A7C15 ^ n) & M64
    i = 0
    while n - i >= 8:
        w = int.from_bytes(b[i:i + 8], "little")
        h = ((h ^ w) * 0xFF51AFD7ED558CCD) & M64
        h ^= h >> 32
        i += 8
    w = int.from_bytes(b[i:], "little") if i < n else 0
    h = ((h ^ w) * 0xC4CEB9FE1A85EC53) & M64
    h ^= h >> 29
    h ^= h >> 33
    h = (h * 0xFF51AFD7ED558CCD) & M64
    h ^= h >> 33
    h = (h * 0xC4CEB9FE1A85EC53) & M64
    h ^= h >> 33
    return h


def bloom_may_contain(filt: bytes, key: bytes) -> bool:
    k = filt[-1]
    nbits = (len(filt) - 1) * 8
    h = hash64(key)
    g = h & 0xFFFFFFFF
    hi = h >> 32
    delta = (((hi >> 17) | (hi << 15)) & 0xFFFFFFFF) | 1
    for _ in range(k):
        bit = (g * nbits) >> 32
        if not filt[bit // 8] & (1 << (bit % 8)):
            return False
        g = (g + delta) & 0xFFFFFFFF
    return True


def read_block(f: bytes, off: int, size: int) -> bytes:
    payload = f[off:off + size]
    ctype = f[off + size]
    stored = struct.unpack_from("<I", f, off + size + 1)[0]
    assert ctype == 0, "compression type must be 0"
    assert unmask(stored) == crc32c(payload + bytes([ctype])), f"block @{off} CRC mismatch"
    return payload


def parse_block(payload: bytes):
    nres = struct.unpack_from("<I", payload, len(payload) - 4)[0]
    restarts = [struct.unpack_from("<I", payload, len(payload) - 4 - 4 * (nres - i))[0] for i in range(nres)]
    end = len(payload) - 4 - 4 * nres
    entries, pos, key = [], 0, b""
    while pos < end:
        shared, pos = varint(payload, pos)
        nonshared, pos = varint(payload, pos)
        vlen, pos = varint(payload, pos)
        key = key[:shared] + payload[pos:pos + nonshared]
        pos += nonshared
        entries.append((key, payload[pos:pos + vlen]))
        pos += vlen
    assert pos == end
    return restarts, entries


def ikey(k: bytes):
    tr = struct.unpack("<Q", k[-8:])[0]
    return k[:-8], tr >> 8, "put" if tr & 0xFF == 1 else "del"


def main():
    if sys.argv[1] == "--hex":
        f = bytes.fromhex(sys.argv[2])
    else:
        f = open(sys.argv[1], "rb").read()
    foot = f[-56:]
    fo, fs, io, isz, n = struct.unpack_from("<5Q", foot, 0)
    ver, fcrc = struct.unpack_from("<II", foot, 40)
    magic = struct.unpack_from("<Q", foot, 48)[0]
    assert magic == MAGIC and ver == 1
    assert unmask(fcrc) == crc32c(foot[:44]), "footer CRC mismatch"
    print(f"file size {len(f)}  footer: filter@{fo}+{fs} index@{io}+{isz} entries={n} version={ver}")
    filt = read_block(f, fo, fs) if fs else b""
    if filt:
        print(f"filter: {len(filt) - 1} bytes of bits, k={filt[-1]}")
    _, index = parse_block(read_block(f, io, isz))
    total, prev, allkeys = 0, None, []
    for last_key, handle in index:
        off, p = varint(handle, 0)
        size, p = varint(handle, p)
        assert p == len(handle)
        restarts, entries = parse_block(read_block(f, off, size))
        print(f"data block @{off} size {size} restarts {restarts}")
        for k, v in entries:
            uk, seq, typ = ikey(k)
            print(f"   {uk!r} seq={seq} {typ} value={v!r}")
            order = (uk, -seq)
            assert prev is None or prev < order, "keys out of order"
            prev = order
            allkeys.append(uk)
            total += 1
        assert entries[-1][0] == last_key, "index key must be the block's last internal key"
    assert total == n, "entry count mismatch"
    if filt:
        assert all(bloom_may_contain(filt, k) for k in set(allkeys)), "bloom false negative"
    print("OK: all CRCs, key order, index keys, entry count and bloom membership verified")


if __name__ == "__main__":
    main()

#!/usr/bin/env bash
# Builds LevelDB 1.23 from the GitHub tag with the same compiler and flags as this engine (clang++ -O2 -DNDEBUG).
# This is the "control": it removes "different compiler" as an explanation for a gap to the conda-forge build.
# Output: data/leveldb-src-build/{libleveldb.a,include}. Snappy and crc32c are switched off (compression is off
# in every benchmark; the conda build also uses LevelDB's own table-driven CRC32C).
set -euo pipefail
cd "$(dirname "$0")/.."
E="${E:-$HOME/miniconda3/envs/swecy}"
export CC="$E/bin/clang" CXX="$E/bin/clang++" PATH="$E/bin:$PATH"
src=data/leveldb-src/leveldb-1.23
if [ ! -d "$src" ]; then
  mkdir -p data/leveldb-src
  curl -fsSL -o data/leveldb-src/leveldb-1.23.tar.gz https://github.com/google/leveldb/archive/refs/tags/1.23.tar.gz
  tar xzf data/leveldb-src/leveldb-1.23.tar.gz -C data/leveldb-src
fi
cmake -S "$src" -B data/leveldb-src-build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG" -DCMAKE_C_FLAGS_RELEASE="-O2 -DNDEBUG" \
  -DLEVELDB_BUILD_TESTS=OFF -DLEVELDB_BUILD_BENCHMARKS=OFF -DBUILD_SHARED_LIBS=OFF \
  -DHAVE_SNAPPY=0 -DHAVE_CRC32C=0 -DHAVE_TCMALLOC=0 -DCMAKE_POSITION_INDEPENDENT_CODE=OFF
taskset -c "${LSM_CORES:-13,14}" cmake --build data/leveldb-src-build -j"${LSM_JOBS:-2}"
ls -la data/leveldb-src-build/libleveldb.a

#!/usr/bin/env bash
# Builds the two probe binaries that the experiments compare against (neither is part of the engine):
#  1. data/lsm_bench_base ("lsm-base"): this engine as it was before the mmap read path and the faster Hash64, with
#     today's benchmark driver. Export the current tree, reverse the src/ and include/ part of commit 383ef93 (the commit
#     that added both changes), drop the one benchmark line that sets Options::mmap_reads, build lsm_bench.
#  2. data/build-norot/bench/lsm_bench ("lsm-norot"): this engine with the old-WAL fdatasync at rotation removed
#     (-DLSM_MUTATE=NO_ROTATE_SYNC, the test-only knob of the power-loss suite), for the rotation probe.
# Used by `run_bench.py mmap|rotprobe` and scripts/profile_get.sh.
# Usage: scripts/build_probes.sh        (about 8 minutes on 2 cores)
set -euo pipefail
cd "$(dirname "$0")/.."
E="${E:-$HOME/miniconda3/envs/swecy}"
rev=383ef93
dir=data/base-src
rm -rf "$dir" && mkdir -p "$dir"
git archive HEAD | tar -x -C "$dir"
git diff "$rev^" "$rev" -- src include | (cd "$dir" && patch -R -p1 -s)
sed -i '/o.mmap_reads = p.mmap;/d' "$dir/bench/engine_lsm.cc"
export CC="$E/bin/clang" CXX="$E/bin/clang++" CMAKE_PREFIX_PATH="$E" PATH="$E/bin:$PATH"
cmake -S "$dir" -B "$dir/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG" \
  -DLSM_BUILD_TESTS=OFF -DLSM_BUILD_TOOLS=OFF > /dev/null
taskset -c "${LSM_CORES:-13,14}" cmake --build "$dir/build" -j"${LSM_JOBS:-2}" --target lsm_bench
cp "$dir/build/bench/lsm_bench" data/lsm_bench_base
echo "built data/lsm_bench_base from $(git rev-parse --short HEAD) with src/ include/ reversed to before $rev"
cmake -S . -B data/build-norot -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG" \
  -DLSM_MUTATE=NO_ROTATE_SYNC -DLSM_BUILD_TESTS=OFF -DLSM_BUILD_TOOLS=OFF > /dev/null
taskset -c "${LSM_CORES:-13,14}" cmake --build data/build-norot -j"${LSM_JOBS:-2}" --target lsm_bench
echo "built data/build-norot/bench/lsm_bench (NO_ROTATE_SYNC)"

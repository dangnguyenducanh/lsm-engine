#!/usr/bin/env bash
# Usage: scripts/build.sh <preset> [ninja args]   e.g. scripts/build.sh dev
# Configures and builds with the conda env's clang (E defaults to the swecy env) on at most 2 cores.
set -euo pipefail
cd "$(dirname "$0")/.."
E="${E:-$HOME/miniconda3/envs/swecy}"
preset="${1:?preset: dev|release|asan|tsan|fuzz|cov|crash}"; shift || true
export CC="$E/bin/clang" CXX="$E/bin/clang++" CMAKE_PREFIX_PATH="$E" PATH="$E/bin:$PATH"
cmake --preset "$preset" >/dev/null
taskset -c "${LSM_CORES:-13,14}" cmake --build "build/$preset" -j"${LSM_JOBS:-2}" "$@"

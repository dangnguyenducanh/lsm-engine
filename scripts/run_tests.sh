#!/usr/bin/env bash
# Usage: scripts/run_tests.sh [preset ...]   (default: dev)
# Builds each preset on cores 13-14 and runs the whole ctest suite. Quick by default (25 model seeds,
# 8 x 1k group-commit puts); the acceptance campaign uses scripts/run_model.sh and scripts/run_fuzz.sh.
set -euo pipefail
cd "$(dirname "$0")/.."
presets=("$@"); [ ${#presets[@]} -eq 0 ] && presets=(dev)
export ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 TSAN_OPTIONS=halt_on_error=0
for p in "${presets[@]}"; do
  echo "== $p"
  scripts/build.sh "$p" > /dev/null
  taskset -c "${LSM_CORES:-13,14}" ctest --test-dir "build/$p" --output-on-failure -j2
done

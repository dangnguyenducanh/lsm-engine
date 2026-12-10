#!/usr/bin/env bash
# Second pass of the benchmark campaign: more repetitions for the two experiments whose spread was widest on the
# loaded host (E1 5 -> 9 reps, the mmap/pread probe 3 -> 9 reps). run_bench.py skips runs that already exist.
set -uo pipefail
cd "$(dirname "$0")/.."
E="${E:-$HOME/miniconda3/envs/swecy}"
PY="env PYTHONNOUSERSITE=1 $E/bin/python"
for s in "mmap --reps 9" "e1 --reps 9" summarize plot; do
  echo "== $s $(date +%T) load $(cut -d' ' -f1-3 /proc/loadavg)"
  if [ "$s" = plot ]; then $PY scripts/plot.py; else $PY scripts/run_bench.py $s || exit 1; fi
done
echo "extension done $(date +%T)"

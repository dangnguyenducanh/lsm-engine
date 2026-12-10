#!/usr/bin/env bash
# Instruction-count profile of 200k random point reads (callgrind), the evidence behind the read-path optimisations.
# Usage: scripts/profile_get.sh <lsm_bench binary> <label> [extra lsm_bench args, e.g. --mmap=0]
# Writes results/profile/callgrind_<label>.txt (total instructions and the top functions). Run it on the benchmark
# cores and never while a benchmark is running: valgrind would perturb the timings.
set -euo pipefail
cd "$(dirname "$0")/.."
E="${E:-$HOME/miniconda3/envs/swecy}"
bin="$1"; label="$2"; shift 2
db="data/prof/db-$label"
mkdir -p data/prof results/profile
[ -d "$db" ] && rm -r -- "$db"
taskset -c "${LSM_CORES:-13,14}" "$bin" --engine=lsm --dir="$db" --n=200000 --steps=fillrandom "$@" > /dev/null
taskset -c "${LSM_CORES:-13,14}" "$E/bin/valgrind" --tool=callgrind --callgrind-out-file="data/prof/cg.$label.out" \
  "$bin" --engine=lsm --dir="$db" --n=200000 --reads=200000 --steps=readrandom "$@" > /dev/null 2> "data/prof/cg.$label.err"
{
  echo "binary: $bin $*"
  echo "git: $(git rev-parse --short HEAD)   load: $(cut -d' ' -f1-3 /proc/loadavg)"
  echo "workload: 200,000 random Gets on a 200,000-key DB (16 B keys, 100 B values), callgrind Ir"
  "$E/bin/callgrind_annotate" "data/prof/cg.$label.out" | sed -n '/PROGRAM TOTALS/p;/file:function/,$p' | sed -n 1,16p | cut -c1-160
} > "results/profile/callgrind_$label.txt"
cat "results/profile/callgrind_$label.txt"

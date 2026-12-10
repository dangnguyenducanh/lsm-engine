#!/usr/bin/env bash
# The whole benchmark campaign, one experiment after the other (never together with crash runs).
# Usage: scripts/bench_campaign.sh [first-stage]   stages: check e1 mmap e7 e2 e3 e4 e5 e6 micro summarize plot
set -uo pipefail
cd "$(dirname "$0")/.."
E="${E:-$HOME/miniconda3/envs/swecy}"
PY="env PYTHONNOUSERSITE=1 $E/bin/python"
from="${1:-check}"
go=0
for s in check e1 mmap e7 e2 e3 e4 e5 e6 micro summarize plot; do
  [ "$s" = "$from" ] && go=1
  [ $go -eq 1 ] || continue
  echo "== $s $(date +%T) load $(cut -d' ' -f1-3 /proc/loadavg)"
  case $s in
    mmap) $PY scripts/run_bench.py mmap --reps 3 || exit 1 ;;
    e7)   $PY scripts/run_bench.py e7 || exit 1 ;;
    plot) $PY scripts/plot.py ;;
    *)    $PY scripts/run_bench.py $s || exit 1 ;;
  esac
done
echo "campaign done $(date +%T)"

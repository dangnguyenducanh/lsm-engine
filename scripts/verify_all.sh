#!/usr/bin/env bash
# The whole verification campaign on the engine as it stands: unit tests on dev/asan/tsan, model test (1000 seeds
# asan, 100 tsan), fuzz targets, simulated power loss, the kill -9 campaign and the mutation checks, one job after
# the other on cores 13-14 (about 100 minutes). Log: logs/verify_all.log; scripts/collect_verification.py turns it into
# results/verification.json.
# Usage: scripts/verify_all.sh [from-stage]    (stages: tests model fuzz powerloss killnine mutation)
set -uo pipefail
cd "$(dirname "$0")/.."
E="${E:-$HOME/miniconda3/envs/swecy}"
PY="env PYTHONNOUSERSITE=1 $E/bin/python"
export ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 TSAN_OPTIONS=halt_on_error=0
mkdir -p logs
log=logs/verify_all.log
from="${1:-tests}"
stages=(tests model fuzz powerloss killnine mutation)
go=0
echo "start $(date +%T) from $from load $(cut -d' ' -f1-3 /proc/loadavg) git $(git rev-parse --short HEAD)" >> $log
run() { echo "== $* ($(date +%T), load $(cut -d' ' -f1-3 /proc/loadavg))" >> $log; "$@" >> $log 2>&1; echo "   exit $?" >> $log; }
for s in "${stages[@]}"; do
  [ "$s" = "$from" ] && go=1
  [ $go -eq 1 ] || continue
  case $s in
    tests)    run scripts/run_tests.sh dev asan tsan ;;
    model)    run scripts/run_model.sh asan 1000; run scripts/run_model.sh tsan 100 ;;
    fuzz)     run scripts/run_fuzz.sh 60 ;;
    powerloss)
      scripts/build.sh asan >/dev/null; scripts/build.sh tsan >/dev/null
      LSM_CRASH_SEEDS=500 LSM_CRASH_CYCLES=10 run taskset -c "${LSM_CORES:-13,14}" build/asan/crash_sim_test
      LSM_CRASH_SEEDS=100 LSM_CRASH_CYCLES=10 run taskset -c "${LSM_CORES:-13,14}" build/tsan/crash_sim_test
      run $PY scripts/mutation_crash_sim.py ;;
    killnine)
      scripts/build.sh release >/dev/null; scripts/build.sh crash >/dev/null
      run $PY scripts/run_crash.py calibrate
      run $PY scripts/run_crash.py run ;;
    mutation) run $PY scripts/mutation_check.py ;;
  esac
done
echo "done $(date +%T)" >> $log

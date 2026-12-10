#!/usr/bin/env bash
# Step-2 acceptance runs, one after the other on cores 13-14. Logs under logs/. Usage: scripts/step2_checks.sh
set -uo pipefail
cd "$(dirname "$0")/.."
export ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 TSAN_OPTIONS=halt_on_error=0
log=logs/step2_checks.log
echo "start $(date +%T) load $(cut -d' ' -f1-3 /proc/loadavg)" > $log
run() { echo "== $* ($(date +%T), load $(cut -d' ' -f1-3 /proc/loadavg))" >> $log; "$@" >> $log 2>&1; echo "   exit $?" >> $log; }
run scripts/run_tests.sh dev asan tsan
run scripts/run_model.sh asan 1000
run scripts/run_model.sh tsan 100
# 5b: 500 seeds x 10 cycles = 5000 simulated power-loss cycles on the ASan build, and on TSan for races
LSM_CRASH_SEEDS=500 LSM_CRASH_CYCLES=10 run taskset -c 13,14 build/asan/crash_sim_test
LSM_CRASH_SEEDS=100 LSM_CRASH_CYCLES=10 run taskset -c 13,14 build/tsan/crash_sim_test
echo "done $(date +%T)" >> $log

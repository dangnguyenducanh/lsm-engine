#!/usr/bin/env bash
# Usage: scripts/run_model.sh <preset> <seeds> [ops per seed, default 5000]
# Runs model_test over seeds 1..N split across the two cores of LSM_CORES (default 13,14), one process per core.
# Logs: logs/model_<preset>_{a,b}.log. Exit status 0 only if both halves pass.
set -uo pipefail
cd "$(dirname "$0")/.."
preset="${1:?preset}"; seeds="${2:?seeds}"; ops="${3:-5000}"
cores="${LSM_CORES:-13,14}"; core_a="${cores%%,*}"; core_b="${cores##*,}"
half=$((seeds / 2))
export ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 TSAN_OPTIONS="halt_on_error=0"
mkdir -p logs
start=$(date +%s)
LSM_MODEL_FIRST=1 LSM_MODEL_SEEDS=$half LSM_MODEL_OPS=$ops taskset -c "$core_a" "build/$preset/model_test" > "logs/model_${preset}_a.log" 2>&1 &
pa=$!
LSM_MODEL_FIRST=$((half + 1)) LSM_MODEL_SEEDS=$((seeds - half)) LSM_MODEL_OPS=$ops taskset -c "$core_b" "build/$preset/model_test" > "logs/model_${preset}_b.log" 2>&1 &
pb=$!
wait $pa; ra=$?
wait $pb; rb=$?
echo "model_test $preset: seeds 1..$seeds x $ops ops, exit $ra/$rb, $(( $(date +%s) - start )) s, load $(cut -d' ' -f1-3 /proc/loadavg)"
grep -hE 'PASSED|FAILED|FAILED seed|WARNING: ThreadSanitizer|ERROR: AddressSanitizer|runtime error' "logs/model_${preset}_a.log" "logs/model_${preset}_b.log" | sort | uniq -c
[ $ra -eq 0 ] && [ $rb -eq 0 ]

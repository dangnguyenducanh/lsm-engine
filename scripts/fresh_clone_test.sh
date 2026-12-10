#!/usr/bin/env bash
# Clones the committed HEAD into data/fresh-clone, builds the dev preset there and runs scripts/run_tests.sh with the
# model test on 100 seeds and the power-loss test on 500 cycles. Writes results/fresh_clone.json (times, load, outcome)
# and exits non-zero if the build or a test fails or the whole thing takes 10 minutes or more.
# Usage: scripts/fresh_clone_test.sh      (cores 13-14; the result is only meaningful for a committed HEAD)
set -uo pipefail
cd "$(dirname "$0")/.."
sha=$(git rev-parse HEAD)
dir=data/fresh-clone
rm -rf "$dir" && mkdir -p data
git clone -q . "$dir"
load0=$(cut -d' ' -f1-3 /proc/loadavg)
t0=$(date +%s)
( cd "$dir" && scripts/build.sh dev > ../fresh-clone-build.log 2>&1 ); rb=$?
t1=$(date +%s)
rt=1
if [ $rb -eq 0 ]; then
  ( cd "$dir" && LSM_MODEL_SEEDS=100 LSM_CRASH_SEEDS=50 LSM_CRASH_CYCLES=10 scripts/run_tests.sh dev > ../fresh-clone-tests.log 2>&1 ); rt=$?
fi
t2=$(date +%s)
load1=$(cut -d' ' -f1-3 /proc/loadavg)
summary=$(grep -E "tests passed|tests failed" data/fresh-clone-tests.log 2>/dev/null | tail -1)
total=$((t2 - t0))
ok=false; [ $rb -eq 0 ] && [ $rt -eq 0 ] && [ $total -lt 600 ] && ok=true
mkdir -p results
cat > results/fresh_clone.json <<JSON
{
 "git_sha": "$sha",
 "preset": "dev",
 "cores": "${LSM_CORES:-13,14}",
 "model_seeds": 100,
 "power_loss_cycles": 500,
 "build_exit": $rb,
 "test_exit": $rt,
 "build_seconds": $((t1 - t0)),
 "test_seconds": $((t2 - t1)),
 "total_seconds": $total,
 "limit_seconds": 600,
 "ctest_summary": "$summary",
 "loadavg_before": "$load0",
 "loadavg_after": "$load1",
 "ok": $ok
}
JSON
cat results/fresh_clone.json
$ok

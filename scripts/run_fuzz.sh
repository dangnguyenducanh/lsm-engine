#!/usr/bin/env bash
# Usage: scripts/run_fuzz.sh [seconds per target, default 60]
# Runs every libFuzzer target one after the other, pinned to LSM_CORES (default 13,14), ASan + UBSan build, preset `fuzz`.
# Corpora and crash artifacts live under data/fuzz (gitignored); a crash file there means a real bug.
set -uo pipefail
cd "$(dirname "$0")/.."
secs="${1:-60}"
scripts/build.sh fuzz >/dev/null || exit 1
gen=build/dev/gen_fuzz_seeds
[ -x "$gen" ] || { scripts/build.sh dev >/dev/null || exit 1; }
mkdir -p data/fuzz/seeds logs
"$gen" data/fuzz/seeds
status=0
declare -A seeddir=([fuzz_block]=block [fuzz_table]=table [fuzz_log]=log [fuzz_version_edit]=edit [fuzz_write_batch]=batch)
for t in fuzz_block fuzz_table fuzz_log fuzz_version_edit fuzz_write_batch; do
  mkdir -p "data/fuzz/corpus/$t" "data/fuzz/crash/$t"
  cp data/fuzz/seeds/${seeddir[$t]}/* "data/fuzz/corpus/$t/" 2>/dev/null
  echo "== $t ($secs s)"
  taskset -c "${LSM_CORES:-13,14}" "build/fuzz/$t" "data/fuzz/corpus/$t" -max_total_time="$secs" -max_len=65536 \
      -artifact_prefix="data/fuzz/crash/$t/" -print_final_stats=1 -rss_limit_mb=2048 > "logs/$t.log" 2>&1
  rc=$?
  grep -E 'stat::number_of_executed_units|stat::average_exec_per_sec' "logs/$t.log" | tail -2
  if [ $rc -ne 0 ]; then echo "FAIL $t exit $rc (see logs/$t.log, data/fuzz/crash/$t)"; status=1; else echo "OK $t"; fi
done
exit $status

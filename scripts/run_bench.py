#!/usr/bin/env python3
"""Benchmark orchestration (SPEC 7). Runs lsm_bench for every experiment, interleaving the engines, and builds
results/summary.csv from results/raw/*.jsonl.

  scripts/run_bench.py check            verification pass on N=1M for all engines (acceptance)
  scripts/run_bench.py e1 [--reps 5]    headline comparison (sequences A and B)
  scripts/run_bench.py e2|e3|e4|e5|e6|e7 [--reps K]
  scripts/run_bench.py micro            Google Benchmark microbenchmarks -> results/micro.json
  scripts/run_bench.py summarize        raw/*.jsonl -> summary.csv (+ control_check.json)

Every run is pinned with taskset to the benchmark cores (13,14), uses a fresh DB directory under data/, and is
skipped when its (experiment, config, rep, engine) already has lines in results/raw/<exp>.jsonl, so an interrupted
campaign resumes where it stopped. Engines inside one repetition run in a rotating order (A,B then B,A ...).
Run with the swecy python:  PYTHONNOUSERSITE=1 $E/bin/python scripts/run_bench.py e1
"""
import argparse
import csv
import json
import math
import os
import shutil
import statistics
import subprocess
import sys
import time
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BIN = ROOT / "build" / "release" / "bench"
RAW = ROOT / "results" / "raw"
LOGS = ROOT / "logs" / "bench"
CORES = os.environ.get("LSM_BENCH_CORES", "13,14")
BB = "build/release/bench/"
LABELS = {  # label -> (binary, --engine, extra args)
    "lsm": (BB + "lsm_bench", "lsm", []),
    "lsm-nommap": (BB + "lsm_bench", "lsm", ["--mmap=0"]),         # this engine reading tables with pread + block cache
    "lsm-base": ("data/lsm_bench_base", "lsm", []),                # engine before the mmap and Hash64 changes (scripts/build_probes.sh)
    "lsm-norot": ("data/build-norot/bench/lsm_bench", "lsm", []),  # probe build (scripts/build_probes.sh): old WAL not fdatasynced at rotation, never shipped
    "leveldb": (BB + "lsm_bench", "leveldb", []),                  # conda-forge 1.23 (GCC build)
    "leveldb-ctl": (BB + "lsm_bench_ctl", "leveldb", []),          # source build, same clang -O2 flags as this engine
    "leveldb-ctl-nommap": (BB + "lsm_bench_ctl", "leveldb", ["--mmap=0"]),  # control with table reads through pread
}
B_STEPS = "fillrandom,readrandom,readmissing,readseq,overwrite,deleterandom"


def git_info():
    sha = subprocess.run(["git", "rev-parse", "--short", "HEAD"], cwd=ROOT, capture_output=True, text=True).stdout.strip()
    dirty = subprocess.run(["git", "status", "--porcelain", "--", "src", "include", "bench"], cwd=ROOT,
                           capture_output=True, text=True).stdout.strip()
    return sha, bool(dirty)


def loadavg():
    return open("/proc/loadavg").read().split()[0]


def done_keys(exp):
    keys = set()
    f = RAW / f"{exp}.jsonl"
    if f.exists():
        for line in f.open():
            j = json.loads(line)
            keys.add((j["cfg"], j["rep"], j["label"]))
    return keys


def rotate(labels, rep):
    """Interleaving: rotate the engine order with the repetition, reversing it on odd repetitions."""
    k = rep % len(labels)
    order = labels[k:] + labels[:k]
    return order[::-1] if rep % 2 else order


def run_one(exp, cfg, rep, label, steps, args, done):
    if (cfg, rep, label) in done:
        print(f"[skip] {exp} {cfg} rep{rep} {label}", flush=True)
        return
    binary, engine, extra = LABELS[label]
    free_gb = shutil.disk_usage(ROOT / "data").free / 1e9
    if free_gb < 6:
        sys.exit(f"only {free_gb:.1f} GB free: refusing to start {exp} {cfg}")
    dbdir = f"data/db-{exp}-{label}-{rep}"
    shutil.rmtree(ROOT / dbdir, ignore_errors=True)
    cmd = ["taskset", "-c", CORES, binary, f"--engine={engine}", f"--dir={dbdir}",
           f"--tag={exp}", f"--rep={rep}", f"--steps={steps}"] + extra + [f"--{k}={v}" for k, v in args.items()]
    LOGS.mkdir(parents=True, exist_ok=True)
    t0, load0 = time.time(), loadavg()
    print(f"[run ] {exp} {cfg} rep{rep} {label} load={load0}", flush=True)
    log = LOGS / f"{exp}-{cfg.replace('/', '_').replace(' ', '_')}-{rep}-{label}.log"
    with log.open("w") as errf:
        p = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=errf, text=True, timeout=4 * 3600)
    shutil.rmtree(ROOT / dbdir, ignore_errors=True)
    lines = [json.loads(l) for l in p.stdout.splitlines() if l.startswith("{")]
    if p.returncode != 0:
        sys.exit(f"FAILED rc={p.returncode}: {' '.join(cmd)} (see {log})")
    sha, dirty = git_info()
    RAW.mkdir(parents=True, exist_ok=True)
    with (RAW / f"{exp}.jsonl").open("a") as out:
        for j in lines:
            j.update(exp=exp, cfg=cfg, label=label, rep=rep, cmd=" ".join(cmd[3:]), git_sha=sha,
                     engine_sources_dirty=dirty, cores=CORES, wall_s=round(time.time() - t0, 1))
            out.write(json.dumps(j) + "\n")
    print(f"[done] {exp} {cfg} rep{rep} {label} {time.time() - t0:.0f}s load {load0}->{loadavg()}", flush=True)
    done.add((cfg, rep, label))


# ------------------------------------------------------------------------------------------------ experiments
def e1(a):
    done = done_keys("e1")
    n, reads = a.n, a.reads
    base = {"n": n, "reads": reads, "value_size": 100}
    for rep in range(a.reps):
        for cfg, runs in [("A", [("lsm", "fillseq"), ("leveldb", "fillseq")]),
                          ("B", [("lsm", B_STEPS), ("leveldb", B_STEPS), ("leveldb-ctl", "fillrandom,readrandom"),
                                 ("leveldb-ctl-nommap", "fillrandom,readrandom,readseq")])]:
            steps = dict(runs)
            for label in rotate([r[0] for r in runs], rep):
                run_one("e1", cfg, rep, label, steps[label], base, done)


def e2(a):
    done = done_keys("e2")
    for rep in range(a.reps):
        for vs in (16, 100, 1000, 4000):
            n = int(a.e2_bytes / (16 + vs))
            for label in rotate(["lsm", "leveldb"], rep):
                run_one("e2", f"vs={vs}", rep, label, "fillrandom,readrandom",
                        {"n": n, "reads": min(a.reads, 4 * n), "value_size": vs}, done)


def e3(a):
    done = done_keys("e3")
    for rep in range(a.reps):
        for label, bits in [("lsm", 0), ("lsm", 5), ("lsm", 10), ("lsm", 16), ("leveldb", 0), ("leveldb", 10)]:
            pass
        cfgs = [("bloom=0", 0), ("bloom=5", 5), ("bloom=10", 10), ("bloom=16", 16)]
        for cfg, bits in cfgs:
            labels = ["lsm"] + (["leveldb"] if bits in (0, 10) else [])
            for label in rotate(labels, rep):
                run_one("e3", cfg, rep, label, "fillrandom,readrandom,readmissing",
                        {"n": a.small_n, "reads": a.reads, "value_size": 100, "bloom_bits": bits}, done)


def e4(a):
    done = done_keys("e4")
    caches = (0.5, 8, 64, 512)
    steps = "fillrandom," + ",".join(f"reopen:cache_mib={c}," + ",".join(
        f"readrandom:dist={d}:warmup={a.reads}" for d in ("uniform", "zipf")) for c in caches)
    for rep in range(a.reps):
        for label in rotate(["lsm", "lsm-nommap", "leveldb", "leveldb-ctl-nommap"], rep):
            run_one("e4", "cache", rep, label, steps, {"n": a.small_n, "reads": a.reads, "value_size": 100}, done)


def e5(a):
    done = done_keys("e5")
    nosync = a.small_n  # 1M ops for the unsynced rows
    for rep in range(a.reps):
        runs = []
        for t in (1, 2, 4, 8, 16):
            runs += [("lsm", f"never/t={t}", f"fillrandom:n={nosync}:threads={t}", {}),
                     ("lsm", f"interval/t={t}", f"fillrandom:n={nosync}:threads={t}", {"policy": "interval"}),
                     ("lsm", f"every/t={t}", f"fillsync:sync=0:threads={t}", {"policy": "every"})]
        for t in (1, 8):
            runs += [("leveldb", f"sync0/t={t}", f"fillrandom:n={nosync}:threads={t}", {}),
                     ("leveldb", f"sync1/t={t}", f"fillsync:threads={t}", {})]
        # interleave: for each thread count, the engines' rows rotate with the repetition
        by_t = defaultdict(list)
        for r in runs:
            by_t[r[1].split("t=")[1]].append(r)
        for t, rows in by_t.items():
            k = rep % len(rows)
            rows = rows[k:] + rows[:k]
            for label, cfg, steps, extra in (rows[::-1] if rep % 2 else rows):
                args = {"n": nosync, "value_size": 100, "n_sync": a.n_sync}
                args.update(extra)
                run_one("e5", cfg, rep, label, steps, args, done)


def e6(a):
    done = done_keys("e6")
    cfgs = [(pick, tm, wb) for pick in ("rr", "minoverlap") for tm in (1, 0) for wb in (1, 4, 16)]
    for rep in range(a.reps):
        k = rep % len(cfgs)
        order = cfgs[k:] + cfgs[:k]
        for pick, tm, wb in (order[::-1] if rep % 2 else order):
            for wl in ("fillrandom", "fillseq"):
                run_one("e6", f"{wl}/pick={pick}/trivial={tm}/wb={wb}", rep, "lsm", wl,
                        {"n": a.small_n, "value_size": 100, "pick": pick, "trivial_move": tm, "write_buffer_mib": wb,
                         "series": 0}, done)


def e7(a):
    done = done_keys("e7")
    for rep in range(a.e7_reps):
        for label in rotate(["lsm", "leveldb"], rep):
            run_one("e7", "long", rep, label, "fillrandom", {"n": a.e7_n, "value_size": 100, "series": 1}, done)


def mmap_probe(a):
    """Why are point reads slower than LevelDB's? LevelDB 1.23 reads tables through mmap and bypasses its block cache
    for those blocks. The control with mmap switched off (pread) shows what that is worth; see PROGRESS.md."""
    done = done_keys("mmap")
    for rep in range(a.reps):
        for label in rotate(["lsm", "lsm-nommap", "lsm-base", "leveldb-ctl", "leveldb-ctl-nommap", "leveldb"], rep):
            run_one("mmap", "N=2M", rep, label, "fillrandom,readrandom,readseq",
                    {"n": a.small_n, "reads": a.reads, "value_size": 100}, done)


def rotprobe(a):
    """Why is fillseq at 0.56x of LevelDB? This engine fdatasyncs the old WAL when it rotates it out (rule 3), LevelDB does
    not under sync=false. `lsm-norot` is a probe build with only that fdatasync removed (cmake -DLSM_MUTATE=NO_ROTATE_SYNC,
    a test-only knob); it is used for this measurement and never for any other number."""
    done = done_keys("rotprobe")
    for rep in range(a.reps):
        for cfg, steps in (("A", "fillseq"), ("B", B_STEPS)):  # B: does the same cost explain overwrite and deleterandom?
            for label in rotate(["lsm", "lsm-norot", "leveldb"], rep):
                run_one("rotprobe", cfg, rep, label, steps, {"n": a.n, "reads": a.reads, "value_size": 100}, done)


def check(a):
    """Acceptance: after the fill every key is read back with its expected value (both adapters, N = 1M)."""
    done = set()
    for label in ("lsm", "leveldb", "leveldb-ctl"):
        run_one("verify", "N=1M", 0, label, "fillrandom,verify,readrandom,readmissing,readseq,overwrite,verify",
                {"n": 1000000, "reads": 1000000, "value_size": 100}, done)
    bad = [j for j in map(json.loads, (RAW / "verify.jsonl").open()) if j["workload"] == "verify" and j["wrong"] != 0]
    print("verification:", "FAILED" if bad else "all keys read back with the expected value on every engine")
    if bad:
        sys.exit(1)


def micro(a):
    out = ROOT / "results" / "micro.json"
    cmd = ["taskset", "-c", CORES.split(",")[0], str(BIN / "lsm_micro"), f"--benchmark_out={out}", "--benchmark_out_format=json",
           "--benchmark_repetitions=5", "--benchmark_report_aggregates_only=true", "--benchmark_min_time=0.5s",
           f"--benchmark_context=loadavg_before={loadavg()}", f"--benchmark_context=git_sha={git_info()[0]}"]
    subprocess.run(cmd, cwd=ROOT, check=True)
    print("wrote", out, "load", loadavg())


# ------------------------------------------------------------------------------------------------ summary
def med(xs):
    xs = [x for x in xs if x is not None]
    return statistics.median(xs) if xs else None


def fmt(x, nd=4):
    if x is None:
        return ""
    return f"{x:.{nd}g}" if isinstance(x, float) else str(x)


def extra_metrics(rows):
    """Derived per-config numbers that go into the `extra` column (medians over repetitions)."""
    ex = defaultdict(list)
    for j in rows:
        c = j.get("counters") or {}
        if c:
            fp, neg = c.get("bloom_false_positives", 0), c.get("bloom_negatives", 0)
            if j["workload"] == "readmissing" and fp + neg:
                ex["bloom_fpr"].append(fp / (fp + neg))
            hit, miss = c.get("block_cache_hits", 0), c.get("block_cache_misses", 0)
            if j["workload"] in ("readrandom", "readmissing") and hit + miss:
                ex["block_cache_hit_rate"].append(hit / (hit + miss))
            if j["workload"] in ("readrandom", "readmissing") and c.get("gets"):
                ex["files_per_get"].append(c["gets_files_touched"] / c["gets"])
                ex["data_blocks_per_get"].append(c["data_block_reads"] / c["gets"])
            if c.get("group_commits"):
                ex["mean_group_size"].append(c["group_commit_batches"] / c["group_commits"])
                ex["wal_syncs"].append(c.get("wal_syncs", 0))
            if "stall_micros" in c and j["workload"].startswith("fill"):
                ex["stall_s"].append(c["stall_micros"] / 1e6)
            if "sst_bytes_compaction" in c and j["workload"].startswith("fill"):
                ex["engine_write_amp"].append(
                    (c["wal_bytes"] + c["sst_bytes_flush"] + c["sst_bytes_compaction"] + c["manifest_bytes"]) /
                    max(1, j["user_bytes"]))
        if "settle_s" in j:
            ex["settle_s"].append(j["settle_s"])
        if "files_per_level" in j and j["workload"] in ("fillrandom", "fillseq"):
            ex["l0_files_at_end"].append(j["files_per_level"][0])
    return {k: round(med(v), 5) for k, v in ex.items() if v}


def paired_ratios(rows):
    """results/paired_ratios.csv: ratio A/B computed inside each interleaved repetition (the two runs of one rep ran
    back to back, so they saw almost the same host load), then median and min-max over the reps. The host load average
    was 20-60 and moved the absolute numbers by 2-3x between reps; this ratio is less sensitive to it than the ratio of
    two medians taken over reps that ran at different loads."""
    pairs = [("lsm", "leveldb"), ("lsm", "leveldb-ctl"), ("lsm-nommap", "leveldb-ctl-nommap"), ("lsm", "lsm-nommap"),
             ("lsm", "lsm-base"), ("lsm-norot", "lsm"), ("lsm-norot", "leveldb")]
    per = defaultdict(lambda: defaultdict(dict))  # (exp, workload, params) -> label -> rep -> ops/s
    for (exp, label, wl, params), js in rows.items():
        for j in js:
            per[(exp, wl, params)][label][j["rep"]] = j["ops_per_sec"]
    lines = ["experiment,workload,params,numerator,denominator,reps,median_ratio,min_ratio,max_ratio,reps_numerator_faster"]
    for (exp, wl, params), by in sorted(per.items()):
        for a, b in pairs:
            common = sorted(set(by.get(a, {})) & set(by.get(b, {})))
            if len(common) < 3:
                continue
            r = [by[a][k] / by[b][k] for k in common]
            lines.append(",".join([exp, wl, '"' + params + '"', a, b, str(len(r)), f"{med(r):.3f}", f"{min(r):.3f}", f"{max(r):.3f}",
                                   str(sum(x > 1 for x in r))]))
    (ROOT / "results" / "paired_ratios.csv").write_text("\n".join(lines) + "\n")
    print(f"paired_ratios.csv: {len(lines) - 1} rows")


def summarize(a):
    rows = defaultdict(list)
    for f in sorted(RAW.glob("*.jsonl")):
        for line in f.open():
            j = json.loads(line)
            if j["workload"] == "verify":
                continue
            sp = j.get("step_params") or {}
            params = j["cfg"] + ("" if not sp else " " + " ".join(f"{k}={v}" for k, v in sp.items()))
            if j["exp"] == "e4":  # the cache size changes between phases of one process (reopen step)
                params += f" cache_mib={j['cache_mib']:g}"
            rows[(j["exp"], j["label"], j["workload"], params)].append(j)
    out, medians = [], {}
    for (exp, label, wl, params), js in rows.items():
        ops = [j["ops_per_sec"] for j in js]
        r = dict(experiment=exp, engine=label, workload=wl, params=params, reps=len(js),
                 ops_per_sec_median=med(ops), ops_per_sec_min=min(ops), ops_per_sec_max=max(ops),
                 mb_per_sec=med([j.get("mb_per_sec") for j in js]),
                 p50_us=med([j.get("p50_us") for j in js]), p99_us=med([j.get("p99_us") for j in js]),
                 p999_us=med([j.get("p999_us") for j in js]), max_us=med([j.get("max_us") for j in js]),
                 write_amp=med([j.get("write_amp") for j in js]), space_amp=med([j.get("space_amp") for j in js]),
                 loadavg_before=med([float(j["loadavg_before"]) for j in js if "loadavg_before" in j]),
                 loadavg_after=med([float(j["loadavg_after"]) for j in js if "loadavg_after" in j]),
                 cores=js[0]["cores"], git_sha=js[0]["git_sha"], cmd=js[0]["cmd"],
                 extra=json.dumps(extra_metrics(js), sort_keys=True))
        out.append(r)
        medians[(exp, label, wl, params)] = r["ops_per_sec_median"]
    for r in out:  # ratio against the conda-forge LevelDB 1.23 on the same experiment, workload and parameters
        base = medians.get((r["experiment"], "leveldb", r["workload"], r["params"]))
        if r["engine"] != "leveldb" and base:
            r["ratio_vs_leveldb"] = r["ops_per_sec_median"] / base
        if r["engine"] == "leveldb" and base:
            r["ratio_vs_leveldb"] = 1.0
        ctl = medians.get((r["experiment"], "leveldb-ctl", r["workload"], r["params"]))
        if ctl and r["engine"] in ("lsm", "leveldb", "leveldb-ctl"):
            r["ratio_vs_control"] = r["ops_per_sec_median"] / ctl
    cols = ["experiment", "engine", "workload", "params", "reps", "ops_per_sec_median", "ops_per_sec_min",
            "ops_per_sec_max", "mb_per_sec", "p50_us", "p99_us", "p999_us", "max_us", "write_amp", "space_amp",
            "ratio_vs_leveldb", "ratio_vs_control", "loadavg_before", "loadavg_after", "cores", "git_sha", "cmd", "extra"]
    out.sort(key=lambda r: (r["experiment"], r["params"], r["workload"], r["engine"]))
    with (ROOT / "results" / "summary.csv").open("w", newline="") as f:
        w = csv.writer(f)
        w.writerow(cols)
        for r in out:
            w.writerow([fmt(r.get(c)) if c not in ("cmd", "extra", "params", "cores", "git_sha", "experiment", "engine", "workload") else r.get(c, "") for c in cols])
    print(f"summary.csv: {len(out)} rows")
    paired_ratios(rows)
    # The control check of SPEC M6: source-built clang LevelDB within 10 % of the conda build on fillrandom and readrandom.
    # If it is not, the control (same compiler and flags as this engine) becomes the primary comparison.
    chk = {}
    for wl in ("fillrandom", "readrandom"):
        c = medians.get(("e1", "leveldb-ctl", wl, "B"))
        k = medians.get(("e1", "leveldb", wl, "B"))
        o = medians.get(("e1", "lsm", wl, "B"))
        if c and k:
            chk[wl] = {"control_ops_per_sec": c, "conda_ops_per_sec": k, "control_over_conda": c / k,
                       "within_10_percent": abs(c / k - 1) <= 0.10}
            if o:
                chk[wl].update(lsm_ops_per_sec=o, lsm_over_conda=o / k, lsm_over_control=o / c)
    if chk:
        ok = all(v["within_10_percent"] for v in chk.values())
        chk["primary_comparison"] = "conda-forge LevelDB 1.23" if ok else "LevelDB 1.23 built with clang -O2 (control)"
        chk["reps"] = {wl: len(rows[("e1", "leveldb-ctl", wl, "B")]) for wl in ("fillrandom", "readrandom")}
        (ROOT / "results" / "control_check.json").write_text(json.dumps(chk, indent=2) + "\n")
        print("control check:", json.dumps(chk))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=["check", "mmap", "rotprobe", "e1", "e2", "e3", "e4", "e5", "e6", "e7", "micro", "summarize", "all"])
    ap.add_argument("--reps", type=int, default=None)
    ap.add_argument("--n", type=int, default=5_000_000)
    ap.add_argument("--reads", type=int, default=1_000_000)
    ap.add_argument("--small-n", dest="small_n", type=int, default=2_000_000, help="keys for E3-E6")
    ap.add_argument("--e2-bytes", dest="e2_bytes", type=float, default=600e6)
    ap.add_argument("--e7-n", dest="e7_n", type=int, default=20_000_000)
    ap.add_argument("--e7-reps", dest="e7_reps", type=int, default=2)
    ap.add_argument("--n-sync", dest="n_sync", type=int, default=2000)
    a = ap.parse_args()
    (ROOT / "data").mkdir(exist_ok=True)
    defaults = {"e1": 5, "e2": 3, "e3": 3, "e4": 3, "e5": 3, "e6": 3}
    if a.reps is None:
        a.reps = defaults.get(a.cmd, 3)
    fns = {"check": check, "mmap": mmap_probe, "rotprobe": rotprobe, "e1": e1, "e2": e2, "e3": e3, "e4": e4, "e5": e5, "e6": e6, "e7": e7, "micro": micro,
           "summarize": summarize}
    if a.cmd == "all":
        for name in ("check", "e1", "e7", "e2", "e3", "e4", "e5", "e6", "micro", "summarize"):
            if name == "e1":
                a.reps = 5
            elif name in defaults:
                a.reps = defaults[name]
            fns[name](a)
    else:
        fns[a.cmd](a)


if __name__ == "__main__":
    main()

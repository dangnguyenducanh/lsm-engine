#!/usr/bin/env python3
"""Mutation check for the simulated power-loss suite (SPEC M5b acceptance).

For each of three deliberate bugs (one fdatasync removed) build crash_sim_test with the matching
-DLSM_MUTATE=<NAME> knob and run the same seeds as the clean build. The clean build must pass and every
mutant must FAIL, otherwise the harness cannot see that ordering rule. Writes results/crash/mutation.json.

Usage: PYTHONNOUSERSITE=1 $E/bin/python scripts/mutation_crash_sim.py [seeds, default 500]
"""
import json, os, re, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
E = os.environ.get("E", os.path.expanduser("~/miniconda3/envs/swecy"))
CORES = os.environ.get("LSM_CORES", "13,14")
SEEDS = sys.argv[1] if len(sys.argv) > 1 else "500"
MUTANTS = [
    ("NO_SST_SYNC", "table/compaction output not fdatasynced before the MANIFEST names it (rule 1)"),
    ("NO_MANIFEST_SYNC", "MANIFEST edit not fdatasynced before the WALs/inputs it obsoletes are deleted (rule 2/5)"),
    ("NO_ROTATE_SYNC", "old WAL not fdatasynced when it is rotated out (rule 3)"),
]


def sh(cmd, **kw):
    return subprocess.run(cmd, cwd=ROOT, text=True, capture_output=True, **kw)


def build_and_run(name):
    bdir = f"build/mut-{name or 'clean'}"
    env = dict(os.environ, CC=f"{E}/bin/clang", CXX=f"{E}/bin/clang++", CMAKE_PREFIX_PATH=E, PATH=f"{E}/bin:" + os.environ["PATH"])
    cfg = ["cmake", "-S", ".", "-B", bdir, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=RelWithDebInfo",
           "-DCMAKE_CXX_FLAGS_RELWITHDEBINFO=-O2 -g", "-DLSM_BUILD_TOOLS=OFF", "-DLSM_BUILD_BENCH=OFF", f"-DLSM_MUTATE={name}"]
    r = sh(cfg, env=env)
    if r.returncode:
        return {"error": "configure failed", "log": r.stderr[-500:]}
    r = sh(["taskset", "-c", CORES, "cmake", "--build", bdir, "--target", "crash_sim_test", "-j2"], env=env)
    if r.returncode:
        return {"error": "build failed", "log": (r.stdout + r.stderr)[-800:]}
    t0 = time.time()
    r = sh(["taskset", "-c", CORES, f"{bdir}/crash_sim_test"], env=dict(env, LSM_CRASH_SEEDS=SEEDS), timeout=3600)
    out = r.stdout + r.stderr
    m = re.search(r"FAILED seed (\d+) cycle (\d+): (.*)", out)
    return {"exit": r.returncode, "seconds": round(time.time() - t0, 1),
            "first_failure": m.group(0)[:300] if m else None,
            "summary": (re.search(r"crash_sim: .*", out) or [None])[0]}


def main():
    res = {"seeds": int(SEEDS), "cycles_per_seed": 10, "load": open("/proc/loadavg").read().split()[:3],
           "git_sha": sh(["git", "rev-parse", "HEAD"]).stdout.strip(), "mutants": {}}
    res["clean"] = build_and_run("")
    ok = res["clean"].get("exit") == 0
    print("clean build:", "PASS" if ok else f"FAIL {res['clean']}", flush=True)
    for name, desc in MUTANTS:
        r = build_and_run(name)
        r["bug"] = desc
        r["caught"] = r.get("exit", 0) != 0 and "error" not in r
        res["mutants"][name] = r
        print(f"{name:18s} {'CAUGHT' if r['caught'] else 'MISSED'}  {r.get('first_failure') or r.get('error')}", flush=True)
    os.makedirs(os.path.join(ROOT, "results/crash"), exist_ok=True)
    json.dump(res, open(os.path.join(ROOT, "results/crash/mutation.json"), "w"), indent=1)
    sys.exit(0 if ok and all(m["caught"] for m in res["mutants"].values()) else 1)


main()

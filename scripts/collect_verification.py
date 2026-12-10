#!/usr/bin/env python3
"""Turn the log of scripts/verify_all.sh into results/verification.json.

Usage: PYTHONNOUSERSITE=1 $E/bin/python scripts/collect_verification.py [log] [out]
(defaults: logs/verify_all.log -> results/verification.json). The raw log of the run quoted in the README is committed
as results/verification/verify_all.txt, so the summary can be regenerated from a clean clone:
    python scripts/collect_verification.py results/verification/verify_all.txt
Only counts that the log states are copied; nothing is estimated. A stage that did not print its success line is
recorded with ok = false.
"""
import json, re, sys
from pathlib import Path

log = Path(sys.argv[1] if len(sys.argv) > 1 else "logs/verify_all.log")
out = Path(sys.argv[2] if len(sys.argv) > 2 else "results/verification.json")
text = log.read_text()
lines = text.splitlines()

res = {"log": str(log), "ctest": {}, "model_test": {}, "fuzz": {}, "power_loss": {}, "power_loss_mutations": {},
       "library_mutations": {}}
m = re.search(r"^start \S+ from \S+ load (.*) git (\w+)", text, re.M)
if m:
    res["load_at_start"], res["git_sha"] = m.group(1), m.group(2)

preset = None
for i, ln in enumerate(lines):
    if ln in ("== dev", "== asan", "== tsan"):
        preset = ln[3:]
    m = re.match(r"(\d+)% tests passed, (\d+) tests failed out of (\d+)", ln)
    if m and preset:
        res["ctest"][preset] = {"tests": int(m.group(3)), "failed": int(m.group(2)), "ok": m.group(2) == "0"}
    m = re.match(r"model_test (\w+): seeds 1\.\.(\d+) x (\d+) ops, exit (\d+)/(\d+), (\d+) s, load (.*)", ln)
    if m:
        res["model_test"][m.group(1)] = {"seeds": int(m.group(2)), "ops_per_seed": int(m.group(3)),
                                         "exit_codes": [int(m.group(4)), int(m.group(5))], "seconds": int(m.group(6)),
                                         "load": m.group(7), "ok": m.group(4) == m.group(5) == "0"}
    m = re.match(r"== (fuzz_\w+) \((\d+) s\)", ln)
    if m:
        name, secs = m.group(1), int(m.group(2))
        units, block = None, []
        for nxt in lines[i + 1:]:
            if nxt.startswith("== ") or nxt.startswith("   exit"):
                break
            block.append(nxt)
            mu = re.match(r"stat::number_of_executed_units: (\d+)", nxt)
            if mu:
                units = int(mu.group(1))
        res["fuzz"][name] = {"seconds": secs, "executed_units": units, "ok": f"OK {name}" in block}
    m = re.match(r"crash_sim: (\d+) seeds x (\d+) cycles = (\d+) crash/recover cycles; (\d+) died mid-operation, "
                 r"(\d+) lost acknowledged-but-unsynced ops \(.*?\), (\d+) in-flight ops landed anyway; "
                 r"background work before the crashes: (\d+) compactions\+trivial moves, (\d+) flushes", ln)
    if m:
        # the sanitizer is named by the "== taskset ... build/<preset>/crash_sim_test" header above
        hdr = next((l for l in reversed(lines[:i]) if l.startswith("== ")), "")
        mp = re.search(r"build/(\w+)/crash_sim_test", hdr)
        res["power_loss"][mp.group(1) if mp else "?"] = {
            "seeds": int(m.group(1)), "cycles": int(m.group(3)), "died_mid_operation": int(m.group(4)),
            "lost_unsynced_ops": int(m.group(5)), "inflight_landed": int(m.group(6)),
            "compactions_and_trivial_moves": int(m.group(7)), "flushes": int(m.group(8)),
            "ok": any("[  PASSED  ] 1 test." in l for l in lines[i:i + 8])}
    m = re.match(r"(NO_\w+)\s+(CAUGHT|MISSED)\s", ln)
    if m:
        res["power_loss_mutations"][m.group(1)] = m.group(2) == "CAUGHT"
    m = re.match(r"(KILLED|SURVIVED)\s+(\w+)\s", ln)
    if m:
        res["library_mutations"][m.group(2)] = m.group(1) == "KILLED"
    if ln.startswith("clean build:"):
        res["power_loss_mutations"]["clean_build_passes"] = "PASS" in ln

lm = res["library_mutations"]
res["library_mutations_summary"] = {"total": len(lm), "killed": sum(lm.values()),
                                    "all_caught": "all mutations were caught" in text}
res["ok"] = (all(v["ok"] for v in res["ctest"].values()) and len(res["ctest"]) == 3
             and all(v["ok"] for v in res["model_test"].values()) and len(res["model_test"]) == 2
             and all(v["ok"] for v in res["fuzz"].values()) and len(res["fuzz"]) == 5
             and all(v["ok"] for v in res["power_loss"].values()) and len(res["power_loss"]) == 2
             and all(res["power_loss_mutations"].values()) and res["library_mutations_summary"]["all_caught"])
out.parent.mkdir(parents=True, exist_ok=True)
out.write_text(json.dumps(res, indent=1) + "\n")
print(json.dumps({k: res[k] for k in ("ok", "git_sha")}), "->", out)

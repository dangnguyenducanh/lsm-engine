#!/usr/bin/env python3
"""Real kill -9 campaign (SPEC M5a).

  scripts/run_crash.py calibrate            measure failpoint hit rates -> results/crash/calibration.json
  scripts/run_crash.py run [--smoke]        the campaign -> results/crash/{runs.jsonl,summary.json}

Writer = `crashtool write` (the crash workload; one line per acknowledged write on a pipe that this script owns,
so the acknowledged prefix survives the kill). After every kill, `crashtool verify` opens the directory
(recovery) and checks that every acknowledged write is there, that the state equals the exact model of the
operations it holds, that VerifyIntegrity passes and that the directory has no orphan/missing file.

Two kinds of runs, on two builds:
  timed       build/release (no failpoints): SIGKILL after a uniform random 30-3000 ms from the first ack.
              300 runs: 150 kEveryWrite, 100 kNever, 50 kInterval; 200 with 1 thread, 100 with 4.
              More are added until >= 60 kills landed with a flush and >= 60 with a compaction in progress.
  failpoint   build/crash (-DLSM_FAILPOINTS=ON): LSM_FP=site:n makes the process SIGKILL itself at the n-th pass
              of one of 17 sites. A run counts only if the child died of SIGKILL AND printed its FAILPOINT line.
              Sites hit during Open itself get a prelude: a timed kill first, so there is something to recover.
A chain reuses one directory for up to 20 consecutive runs (the writer resumes at counter+1), then deletes it.

Everything runs on cores 13-14 (two lanes, one core each). Usage notes: PYTHONNOUSERSITE=1 not needed (stdlib only).
"""
import argparse, collections, json, os, random, shutil, signal, subprocess, sys, threading, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "results/crash")
DATA = os.path.join(ROOT, "data/crash")
FAILDIR = os.path.join(ROOT, "data/crash-fail")
REL = os.path.join(ROOT, "build/release/crashtool")
CRASH = os.path.join(ROOT, "build/crash/crashtool")

# site -> (policy, threads, open_time, chain_len). Hit-count ranges come from calibration.json.
SITES = {
    "wal_before_write": ("never", 4, False, 20),
    "wal_torn_write": ("never", 1, False, 20),
    "wal_after_write_before_sync": ("every", 4, False, 20),
    "wal_rotate_new_log_created": ("never", 1, False, 20),
    "memtable_after_wal_before_insert": ("never", 4, False, 20),
    "flush_mid_sst": ("interval", 1, False, 20),
    "flush_sst_synced_before_manifest": ("never", 4, False, 20),
    "manifest_torn_write": ("never", 1, False, 20),
    "manifest_written_before_sync": ("interval", 1, False, 20),
    "current_tmp_written_before_rename": ("never", 4, True, 20),
    "flush_manifest_done_before_wal_delete": ("interval", 1, False, 20),
    "compact_mid_output": ("never", 1, False, 20),
    "compact_outputs_synced_before_manifest": ("never", 4, False, 20),
    "compact_manifest_done_before_input_delete": ("never", 1, False, 20),
    "compact_trivial_move_before_manifest": ("never", 1, False, 4),
    "recovery_after_replay_before_manifest": ("never", 1, True, 20),
    "recovery_after_flush_before_wal_delete": ("interval", 4, True, 20),
}
FP_TIMEOUT = 90  # seconds a failpoint run may take to reach its site


def taskset(core):
    return ["taskset", "-c", str(core)]


class Writer:
    """A running `crashtool write`, with a reader thread that keeps the acknowledged prefix."""

    def __init__(self, cmd, env, stderr_path):
        self.errf = open(stderr_path, "wb")
        self.p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=self.errf, env=env)
        self.acked = {}
        self.last_state = None
        self.n_acks = 0
        self.first_ack = threading.Event()
        self.t = threading.Thread(target=self._read, daemon=True)
        self.t.start()

    def _read(self):
        fd = self.p.stdout.fileno()
        buf = b""
        while True:
            try:
                chunk = os.read(fd, 1 << 20)
            except OSError:
                break
            if not chunk:
                break
            buf += chunk
            lines = buf.split(b"\n")
            buf = lines.pop()
            for ln in lines:
                parts = ln.split()
                if len(parts) != 3:
                    continue
                self.acked[int(parts[0])] = int(parts[1])
                self.last_state = parts[2].decode()
            if lines:
                self.n_acks += len(lines)
                self.first_ack.set()

    def kill(self):
        if self.p.poll() is None:
            try:
                self.p.send_signal(signal.SIGKILL)
            except ProcessLookupError:
                pass
        self.p.wait()
        self.t.join(timeout=30)
        self.errf.close()


def writer_cmd(binary, core, db, seed, threads, policy):
    return taskset(core) + [binary, "write", "--db", db, "--seed", str(seed), "--threads", str(threads), "--policy", policy,
                            "--small-options", "--max-seconds", "300"]


def verify(core, db, seed, threads, policy, acked):
    acked_s = ",".join(f"{t}:{n}" for t, n in sorted(acked.items()))
    cmd = taskset(core) + [REL, "verify", "--db", db, "--seed", str(seed), "--threads", str(threads), "--policy", policy,
                           "--small-options", "--acked", acked_s]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    line = r.stdout.strip().splitlines()[-1] if r.stdout.strip() else ""
    try:
        res = json.loads(line)
    except json.JSONDecodeError:
        res = {"ok": False, "m": [], "errors": [f"verify produced no result (rc {r.returncode}): {r.stderr[-300:]}"]}
    return res


class Campaign:
    def __init__(self, args):
        self.args = args
        self.lock = threading.Lock()
        self.runs = []  # one dict per run
        self.violations = []
        os.makedirs(OUT, exist_ok=True)
        os.makedirs(DATA, exist_ok=True)
        self.jsonl = open(os.path.join(OUT, "runs.jsonl"), "w")
        self.start = time.time()
        self.cal = {}
        if os.path.exists(os.path.join(OUT, "calibration.json")):
            self.cal = json.load(open(os.path.join(OUT, "calibration.json")))["kmax"]
        self.counted = collections.Counter()  # site -> counted failpoint runs
        self.bg_hist = collections.Counter()  # bg-state of the last ack of timed runs
        self.next_chain = 0

    # -- bookkeeping --
    def record(self, rec):
        with self.lock:
            rec["t"] = round(time.time() - self.start, 1)
            self.runs.append(rec)
            self.jsonl.write(json.dumps(rec) + "\n")
            self.jsonl.flush()
            if rec["kind"] == "timed" and rec.get("last_state"):
                self.bg_hist[rec["last_state"]] += 1
            if rec["kind"] == "failpoint" and rec.get("counted"):
                self.counted[rec["site"]] += 1
            if not rec["ok"]:
                self.violations.append(rec)
            n = len(self.runs)
            if n % 20 == 0 or not rec["ok"]:
                print(f"[{rec['t']:7.0f}s] {n} runs, {len(self.violations)} violations; last: {rec['kind']} {rec.get('site', '')} ok={rec['ok']}", flush=True)

    def new_chain_id(self):
        with self.lock:
            self.next_chain += 1
            return self.next_chain

    # -- one run --
    def verify_run(self, core, chain, run, acked_floor, rec, db):
        """Verify `db` after a kill; maintain the chain's recovered counters."""
        acked = dict(acked_floor)
        for t, n in run.items():
            acked[t] = max(acked.get(t, 0), n)
        pre = db + ".pre"
        if os.path.exists(pre):
            shutil.rmtree(pre)
        shutil.copytree(db, pre, copy_function=os.link)  # hard links: the pre-verify state, almost free
        res = verify(core, db, chain["seed"], chain["threads"], chain["policy"], acked)
        rec["acked"] = {str(t): n for t, n in sorted(acked.items())}
        rec["recovered"] = res.get("m")
        rec["ok"] = res["ok"]
        rec["errors"] = res.get("errors", [])
        if res["ok"]:
            shutil.rmtree(pre)
            for t, m in enumerate(res["m"]):
                acked_floor[t] = m
        else:
            os.makedirs(FAILDIR, exist_ok=True)
            keep = os.path.join(FAILDIR, f"chain{chain['id']}-run{rec['run']}")
            shutil.move(pre, keep)
            rec["preserved"] = os.path.relpath(keep, ROOT)
        return res["ok"]

    def timed_kill(self, core, chain, db, floor, rec, lo=0.03, hi=3.0, rnd=None):
        errp = os.path.join(DATA, f"c{chain['id']}.err")
        w = Writer(writer_cmd(REL, core, db, chain["seed"], chain["threads"], chain["policy"]), os.environ.copy(), errp)
        if not w.first_ack.wait(timeout=120):
            died = w.p.poll() is not None
            w.kill()
            rec["errors"] = [f"no acknowledged write within 120 s (writer {'exited rc %s' % w.p.returncode if died else 'alive'}): " + open(errp, errors="replace").read()[-300:]]
            rec["ok"] = False
            return None, w
        delay = rnd.uniform(lo, hi)
        time.sleep(delay)
        died_early = w.p.poll() is not None
        w.kill()
        rec["kill_delay_s"] = round(delay, 3)
        rec["acks"] = w.n_acks
        rec["last_state"] = w.last_state
        if died_early and w.p.returncode != -signal.SIGKILL:
            rec["errors"] = [f"writer exited by itself rc {w.p.returncode}: " + open(errp, errors="replace").read()[-300:]]
            rec["ok"] = False
            return None, w
        return w.acked, w

    def timed_chain(self, core, chain):
        db = os.path.join(DATA, f"chain{chain['id']}")
        shutil.rmtree(db, ignore_errors=True)
        rnd = random.Random(chain["seed"])
        floor = {}
        for k in range(chain["runs"]):
            rec = {"kind": "timed", "chain": chain["id"], "run": k, "policy": chain["policy"], "threads": chain["threads"],
                   "seed": chain["seed"], "core": core, "load": os.getloadavg()[0], "ok": True}
            acked, _ = self.timed_kill(core, chain, db, floor, rec, rnd=rnd)
            if acked is not None:
                self.verify_run(core, chain, acked, floor, rec, db)
            self.record(rec)
            if not rec["ok"]:
                break  # the directory is preserved; the chain stops at the first violation
        shutil.rmtree(db, ignore_errors=True)

    def fp_chain(self, core, chain):
        site = chain["site"]
        policy, threads, open_time, _ = SITES[site]
        chain["policy"], chain["threads"] = policy, threads
        kmax = max(1, 1 if open_time else self.cal.get(site, 50))
        db = os.path.join(DATA, f"chain{chain['id']}")
        shutil.rmtree(db, ignore_errors=True)
        rnd = random.Random(chain["seed"])
        floor = {}
        attempts = 0
        while attempts < chain["runs"]:
            attempts += 1
            n = rnd.randint(1, kmax)
            rec = {"kind": "failpoint", "site": site, "n": n, "chain": chain["id"], "run": attempts - 1, "policy": policy,
                   "threads": threads, "seed": chain["seed"], "core": core, "load": os.getloadavg()[0], "ok": True}
            run_acked = {}
            if open_time:
                # prelude: a timed kill leaves a DB with a WAL to replay (the failpoint fires inside Open)
                pre = self.timed_kill(core, chain, db, floor, rec, lo=0.2, hi=1.5, rnd=rnd)
                if pre[0] is None:
                    self.record(rec)
                    break
                run_acked = dict(pre[0])
            errp = os.path.join(DATA, f"c{chain['id']}.err")
            env = dict(os.environ, LSM_FP=f"{site}:{n}")
            w = Writer(writer_cmd(CRASH, core, db, chain["seed"], threads, policy), env, errp)
            t0 = time.time()
            while w.p.poll() is None and time.time() - t0 < FP_TIMEOUT:
                time.sleep(0.05)
            exited = w.p.poll() is not None
            w.kill()
            err = open(errp, errors="replace").read()
            fired = f"FAILPOINT {site} hit {n}" in err
            rec["counted"] = bool(exited and w.p.returncode == -signal.SIGKILL and fired)
            rec["seconds_to_site"] = round(time.time() - t0, 2)
            rec["acks"] = w.n_acks
            if exited and not rec["counted"]:
                rec["ok"] = False
                rec["errors"] = [f"writer exited rc {w.p.returncode} without firing the failpoint: {err[-300:]}"]
            if rec["ok"]:
                for t, v in w.acked.items():
                    run_acked[t] = max(run_acked.get(t, 0), v)
                self.verify_run(core, chain, run_acked, floor, rec, db)
            self.record(rec)
            if not rec["ok"]:
                break
        shutil.rmtree(db, ignore_errors=True)

    # -- scheduling --
    def run_lanes(self, chains):
        q = list(reversed(chains))
        qlock = threading.Lock()
        cores = [int(c) for c in self.args.cores.split(",")]

        def lane(core):
            while True:
                with qlock:
                    if not q:
                        return
                    chain = q.pop()
                if chain["type"] == "timed":
                    self.timed_chain(core, chain)
                else:
                    self.fp_chain(core, chain)

        ths = [threading.Thread(target=lane, args=(c,)) for c in cores]
        for t in ths:
            t.start()
        for t in ths:
            t.join()


def timed_chains(camp, plan, base_seed, tag):
    """plan: list of (policy, threads, runs). Splits each into chains of <= 20 runs."""
    chains = []
    for policy, threads, runs in plan:
        while runs > 0:
            k = min(20, runs)
            runs -= k
            cid = camp.new_chain_id()
            chains.append({"type": "timed", "id": cid, "policy": policy, "threads": threads, "runs": k,
                           "seed": base_seed * 1000 + cid})
    return chains


def git_info():
    sha = subprocess.run(["git", "rev-parse", "HEAD"], cwd=ROOT, capture_output=True, text=True).stdout.strip()
    dirty = subprocess.run(["git", "status", "--porcelain", "--", "src", "include", "tools", "testutil", "CMakeLists.txt"],
                           cwd=ROOT, capture_output=True, text=True).stdout.strip()
    return sha, bool(dirty)


def cmd_run(args):
    for b in (REL, CRASH):
        if not os.path.exists(b):
            sys.exit(f"missing {b}: build presets release and crash first (scripts/build.sh release; scripts/build.sh crash)")
    sha, dirty = git_info()
    if dirty and not args.allow_dirty:
        sys.exit("engine sources have uncommitted changes: commit first so summary.json names the tested commit (or --allow-dirty)")
    camp = Campaign(args)
    scale = 0.02 if args.smoke else 1.0
    # 300 timed runs: (policy, threads, runs)
    plan = [("every", 1, 100), ("every", 4, 50), ("never", 1, 67), ("never", 4, 33), ("interval", 1, 33), ("interval", 4, 17)]
    if args.smoke:
        plan = [("every", 1, 2), ("never", 4, 2), ("interval", 1, 2)]
    chains = timed_chains(camp, plan, args.seed, "timed")
    per_site = 2 if args.smoke else args.fp_per_site
    sites = list(SITES) if not args.sites else args.sites.split(",")
    for site in sites:
        for _ in range(1):
            cid = camp.new_chain_id()
            chains.append({"type": "fp", "id": cid, "site": site, "runs": per_site, "seed": args.seed * 1000 + cid})
    # failpoint chains first (they are the slow, rare ones), then the timed ones
    chains.sort(key=lambda c: c["type"] != "fp")
    camp.run_lanes(chains)

    # Top up: failpoint sites short of their counted runs, and timed runs until 60 flush / 60 compaction kills.
    if not args.smoke:
        for rnd_i in range(30):
            short = [s for s in sites if camp.counted[s] < per_site]
            extra = []
            for s in short:
                cid = camp.new_chain_id()
                extra.append({"type": "fp", "id": cid, "site": s, "runs": min(20, (per_site - camp.counted[s]) * 3), "seed": args.seed * 1000 + cid})
            need_f = max(0, 60 - camp.bg_hist["flush"])
            need_c = max(0, 60 - camp.bg_hist["compact"])
            if need_f or need_c:
                # Ask the policy/threads combination that has shown the highest share of kills landing in a
                # flush (a flush is short; under kEveryWrite its fsyncs make it long enough to hit often).
                stat = collections.defaultdict(lambda: [0, 0])
                for r in camp.runs:
                    if r["kind"] == "timed":
                        k = (r["policy"], r["threads"])
                        stat[k][0] += 1
                        stat[k][1] += r.get("last_state") == ("flush" if need_f >= need_c else "compact")
                best = max(stat, key=lambda k: (stat[k][1] + 1) / (stat[k][0] + 5)) if stat else ("never", 1)
                extra += timed_chains(camp, [(best[0], best[1], 20)], args.seed, "top-up")
            if not extra:
                break
            print(f"top-up round {rnd_i}: short sites {short}, need flush {need_f} compact {need_c}", flush=True)
            camp.run_lanes(extra)

    timed = [r for r in camp.runs if r["kind"] == "timed"]
    fps = [r for r in camp.runs if r["kind"] == "failpoint"]
    per_policy = collections.Counter(r["policy"] for r in timed)
    per_threads = collections.Counter(r["threads"] for r in timed)
    site_counted = {s: camp.counted[s] for s in sites}
    ok = not camp.violations and all(v >= per_site for v in site_counted.values())
    summary = {
        "git_sha": sha, "engine_sources_dirty": dirty, "finished_at": time.strftime("%Y-%m-%d %H:%M:%S"),
        "wall_seconds": round(time.time() - camp.start), "cores": args.cores, "smoke": args.smoke,
        "kill9_runs_total": len(timed) + sum(1 for r in fps if r.get("counted")),
        "kill9_runs_verified": len(camp.runs),
        "timed_runs": len(timed), "timed_by_policy": dict(per_policy), "timed_by_threads": {str(k): v for k, v in per_threads.items()},
        "bg_state_of_last_ack": dict(camp.bg_hist),
        "kills_with_flush_in_progress": camp.bg_hist["flush"], "kills_with_compaction_in_progress": camp.bg_hist["compact"],
        "failpoint_runs_total": len(fps), "failpoint_runs_counted": sum(1 for r in fps if r.get("counted")),
        "failpoint_counted_by_site": site_counted,
        "failpoint_policy_by_site": {s: SITES[s][0] for s in sites},
        "violations": len(camp.violations),
        "violation_details": [{k: v for k, v in r.items() if k in ("kind", "site", "chain", "run", "seed", "policy", "threads", "errors", "preserved", "acked", "recovered")} for r in camp.violations],
        "load_avg_first_last": [camp.runs[0]["load"], camp.runs[-1]["load"]] if camp.runs else None,
        "pass": ok,
    }
    json.dump(summary, open(os.path.join(OUT, "summary.json"), "w"), indent=1)
    print(json.dumps({k: summary[k] for k in ("kill9_runs_total", "violations", "pass", "bg_state_of_last_ack", "failpoint_counted_by_site")}, indent=1))
    sys.exit(0 if ok else 1)


def cmd_calibrate(args):
    """Run the writer for a few seconds per site configuration on the crash build and read FAILPOINT_COUNTS."""
    rates = {}
    secs = args.seconds
    for site, (policy, threads, open_time, _) in SITES.items():
        db = os.path.join(DATA, f"cal-{site}")
        shutil.rmtree(db, ignore_errors=True)
        env = dict(os.environ, LSM_FP="none:0")
        cmd = taskset(args.cores.split(",")[0]) + [CRASH, "write", "--db", db, "--seed", "7", "--threads", str(threads), "--policy", policy,
                                                 "--small-options", "--max-seconds", str(secs)]
        r = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=secs + 120)
        counts = {}
        for line in r.stderr.splitlines():
            if line.startswith("FAILPOINT_COUNTS"):
                for item in line.split()[1:]:
                    k, v = item.rsplit(":", 1)
                    counts[k] = int(v)
        rates[site] = counts.get(site, 0)
        print(f"{site:45s} {policy:9s} threads {threads}: {rates[site]} hits in {secs}s", flush=True)
        shutil.rmtree(db, ignore_errors=True)
    # n is drawn uniformly from 1..kmax, kmax = hits reachable in about a third of the time a run is given
    kmax = {s: max(1, int(h * 0.6)) for s, h in rates.items()}
    json.dump({"seconds": secs, "hits": rates, "kmax": kmax, "load": os.getloadavg()[0]}, open(os.path.join(OUT, "calibration.json"), "w"), indent=1)


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("--smoke", action="store_true")
    r.add_argument("--fp-per-site", type=int, default=20)
    r.add_argument("--seed", type=int, default=1)
    r.add_argument("--cores", default="13,14")
    r.add_argument("--sites", default="")
    r.add_argument("--allow-dirty", action="store_true")
    c = sub.add_parser("calibrate")
    c.add_argument("--seconds", type=int, default=8)
    c.add_argument("--cores", default="13,14")
    args = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    os.makedirs(DATA, exist_ok=True)
    {"run": cmd_run, "calibrate": cmd_calibrate}[args.cmd](args)


main()

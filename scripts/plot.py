#!/usr/bin/env python3
"""Figures and README tables from results/summary.csv and results/raw/*.jsonl (written by scripts/run_bench.py).

  PYTHONNOUSERSITE=$E/bin/python scripts/plot.py        -> results/figures/*.png, results/tables/*.md
"""
import json
import math
import statistics
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import pandas as pd

ROOT = Path(__file__).resolve().parent.parent
RES = ROOT / "results"
FIG = RES / "figures"
TAB = RES / "tables"
COL = {"lsm": "#1f6f8b", "leveldb": "#d1603d", "leveldb-ctl": "#e9b44c", "lsm-nommap": "#7fb7c9",
       "leveldb-ctl-nommap": "#f0b9a3", "lsm-base": "#9aa5ad"}
NAME = {"lsm": "lsm-engine", "leveldb": "LevelDB 1.23 (conda)", "leveldb-ctl": "LevelDB 1.23 (clang build)",
        "lsm-nommap": "lsm-engine, pread + block cache", "leveldb-ctl-nommap": "LevelDB (clang build), pread", "lsm-base": "lsm-engine before mmap"}


def load():
    df = pd.read_csv(RES / "summary.csv")
    df["extra"] = df["extra"].fillna("{}").apply(json.loads)
    return df


def raw(exp):
    f = RES / "raw" / f"{exp}.jsonl"
    return [json.loads(l) for l in f.open()] if f.exists() else []


def row(df, exp, engine, workload, params):
    r = df[(df.experiment == exp) & (df.engine == engine) & (df.workload == workload) & (df.params == params)]
    return None if r.empty else r.iloc[0]


def fmt_ops(x):
    return f"{x / 1e6:.2f} M" if x >= 1e6 else f"{x / 1e3:.0f} k"


def md_table(df, cols, path):
    lines = ["| " + " | ".join(cols) + " |", "|" + "|".join("---" for _ in cols) + "|"]
    for _, r in df.iterrows():
        lines.append("| " + " | ".join(str(r[c]) for c in cols) + " |")
    path.write_text("\n".join(lines) + "\n")


def smooth_series(ops, win=15):
    """Cumulative op counts sampled once per second -> (seconds, ops/s averaged over `win` seconds, in thousands)."""
    t = list(range(win, len(ops)))
    return t, [(ops[i] - ops[i - win]) / win / 1e3 for i in t]


def e7_plot(df):
    runs = raw("e7")
    if not runs:
        return
    fig, (ax, bx) = plt.subplots(2, 1, figsize=(9, 7), sharex=True)
    for eng in ("lsm", "leveldb"):
        for k, j in enumerate(sorted([j for j in runs if j["label"] == eng and j.get("series_ops")], key=lambda j: j["rep"])):
            t, v = smooth_series(j["series_ops"])
            ax.plot(t, v, color=COL[eng], alpha=1.0 if k == 0 else 0.5, lw=1.3, label=f"{NAME[eng]} (run {k + 1})")
            ops, wc = j["series_wchar"], j["series_wchar"]
            ub = [o * (16 + j["value_size"]) for o in j["series_ops"]]
            bx.plot([i for i in range(60, len(ub))], [wc[i] / ub[i] for i in range(60, len(ub))], color=COL[eng],
                    alpha=1.0 if k == 0 else 0.5, lw=1.3)
    ax.set_ylabel("operations per second (thousands, 15 s average)")
    ax.set_ylim(bottom=0)
    ax.legend(fontsize=8)
    ax.set_title("E7: 20M-key fillrandom, 100 B values, two runs per engine")
    bx.set_ylabel("cumulative write amplification\n(bytes written / user bytes, timed phase)")
    bx.set_xlabel("seconds since the start of fillrandom")
    fig.tight_layout()
    fig.savefig(FIG / "e7_long_run.png", dpi=140)
    plt.close(fig)


def key_plot(df):
    wls = [("A", "fillseq"), ("B", "fillrandom"), ("B", "readrandom"), ("B", "readmissing"), ("B", "readseq"),
           ("B", "overwrite"), ("B", "deleterandom")]
    fig, (ax, bx) = plt.subplots(1, 2, figsize=(15, 5.2), gridspec_kw={"width_ratios": [1.25, 1]})
    w = 0.38
    for i, (cfg, wl) in enumerate(wls):
        for j, eng in enumerate(("lsm", "leveldb")):
            r = row(df, "e1", eng, wl, cfg)
            if r is None:
                continue
            x = i + (j - 0.5) * w
            ax.bar(x, r.ops_per_sec_median, w, color=COL[eng], label=NAME[eng] if i == 0 else None)
            ax.errorbar(x, r.ops_per_sec_median, yerr=[[r.ops_per_sec_median - r.ops_per_sec_min],
                        [r.ops_per_sec_max - r.ops_per_sec_median]], color="black", capsize=2, lw=1)
        a, b = row(df, "e1", "lsm", wl, cfg), row(df, "e1", "leveldb", wl, cfg)
        if a is not None and b is not None:
            ax.text(i, max(a.ops_per_sec_max, b.ops_per_sec_max) * 1.25, f"{a.ops_per_sec_median / b.ops_per_sec_median:.2f}x",
                    ha="center", fontsize=9)
    ax.set_yscale("log")
    ax.set_xticks(range(len(wls)))
    ax.set_xticklabels([w_[1] for w_ in wls], rotation=20)
    ax.set_ylabel("operations per second (log scale)")
    ax.set_title("(a) E1: median of interleaved repetitions, bars = min-max; label = lsm / LevelDB")
    ax.legend(loc="upper left", fontsize=9)
    ax.set_ylim(top=ax.get_ylim()[1] * 3)
    # (b) E7: throughput during a 20M-key fillrandom. One-second samples swing between fast bursts and the 1 ms
    # slowdown sleeps, so the line is a 15 s moving average (the raw per-second series is in results/raw/e7.jsonl).
    for eng in ("lsm", "leveldb"):
        runs = [j for j in raw("e7") if j["label"] == eng and j.get("series_ops")]
        for k, j in enumerate(sorted(runs, key=lambda j: j["rep"])):
            t, v = smooth_series(j["series_ops"])
            bx.plot(t, v, color=COL[eng], alpha=1.0 if k == 0 else 0.5, lw=1.4, label=f"{NAME[eng]}" if k == 0 else None)
    bx.set_xlabel("seconds since the start of fillrandom")
    bx.set_ylabel("operations per second (thousands)")
    bx.set_title("(b) E7: fillrandom, 20M keys, 15 s moving average (2 runs each)")
    bx.legend(fontsize=9)
    bx.set_ylim(bottom=0)
    fig.tight_layout()
    fig.savefig(FIG / "key_plot.png", dpi=140)
    plt.close(fig)


def e5_plot(df):
    d = df[df.experiment == "e5"].copy()
    if d.empty:
        return
    fig, ax = plt.subplots(figsize=(7, 4.6))
    series = [("lsm", "never", "lsm-engine kNever", "-o", COL["lsm"]), ("lsm", "interval", "lsm-engine kInterval(100 ms)", "-s", "#4ea3be"),
              ("lsm", "every", "lsm-engine kEveryWrite", "-^", "#0d3b4d"), ("leveldb", "sync0", "LevelDB sync=false", "--o", COL["leveldb"]),
              ("leveldb", "sync1", "LevelDB sync=true", "--^", "#8a3517")]
    tab = []
    d["cfg"] = d.params.str.split(" ").str[0]  # params = "<setting>/t=<threads> <step parameters>"
    for eng, pol, lab, sty, col in series:
        xs, ys = [], []
        for t in (1, 2, 4, 8, 16):
            r = d[(d.engine == eng) & (d.cfg == f"{pol}/t={t}")]
            if not r.empty:
                xs.append(t)
                ys.append(r.iloc[0].ops_per_sec_median)
                tab.append((lab, t, round(r.iloc[0].ops_per_sec_median), round(r.iloc[0].p99_us),
                            r.iloc[0].extra.get("mean_group_size", "")))
        if xs:
            ax.plot(xs, ys, sty, color=col, label=lab)
    ax.set_xscale("log", base=2)
    ax.set_yscale("log")
    ax.set_xticks([1, 2, 4, 8, 16])
    ax.set_xticklabels([1, 2, 4, 8, 16])
    ax.set_xlabel("writer threads")
    ax.set_ylabel("writes per second (log scale)")
    ax.set_title("E5: durability cost (100 B values, fdatasync about 12 ms on this host)")
    ax.legend(fontsize=8)
    fig.tight_layout()
    fig.savefig(FIG / "e5_durability.png", dpi=140)
    plt.close(fig)
    md_table(pd.DataFrame(tab, columns=["setting", "threads", "writes/s (median)", "p99 latency (us)", "mean group size"]),
             ["setting", "threads", "writes/s (median)", "p99 latency (us)", "mean group size"], TAB / "e5.md")


def e3_plot(df):
    d = df[(df.experiment == "e3") & (df.workload == "readmissing")]
    if d.empty:
        return
    fig, ax = plt.subplots(figsize=(6.5, 4.4))
    xs, meas, rows = [], [], []
    for bits in (5, 10, 16):
        r = d[(d.engine == "lsm") & (d.params.str.startswith(f"bloom={bits}"))]
        if r.empty:
            continue
        k = max(1, round(bits * 0.6931471805599453))
        theory = (1 - math.exp(-k / bits)) ** k
        m = r.iloc[0].extra.get("bloom_fpr")
        xs.append(bits)
        meas.append(m)
        rows.append((bits, k, f"{theory:.5f}", f"{m:.5f}" if m is not None else ""))
    ax.plot(xs, [float(t[2]) for t in rows], "-o", color="black", label="theory (1 - e^(-k/b))^k")
    ax.plot(xs, meas, "s", color=COL["lsm"], ms=9, label="measured (readmissing)")
    ax.set_yscale("log")
    ax.set_xlabel("bits per key")
    ax.set_ylabel("false-positive rate")
    ax.set_title("E3: Bloom filter false-positive rate")
    ax.legend()
    fig.tight_layout()
    fig.savefig(FIG / "e3_bloom_fpr.png", dpi=140)
    plt.close(fig)
    t = d[d.engine.isin(["lsm", "leveldb"])][["engine", "params", "ops_per_sec_median", "p99_us"]].copy()
    t["bloom_fpr"] = d.extra.apply(lambda e: e.get("bloom_fpr", ""))
    t["ops_per_sec_median"] = t.ops_per_sec_median.round()
    md_table(t, ["engine", "params", "ops_per_sec_median", "p99_us", "bloom_fpr"], TAB / "e3_readmissing.md")


def e4_plot(df):
    d = df[(df.experiment == "e4") & (df.workload == "readrandom")]
    if d.empty:
        return
    fig, axs = plt.subplots(1, 2, figsize=(11, 4.4), sharey=True)
    for ax, dist in zip(axs, ("uniform", "zipf")):
        for eng in ("lsm-nommap", "lsm", "leveldb", "leveldb-ctl-nommap"):
            xs, ys = [], []
            for c in (0.5, 8, 64, 512):
                r = d[(d.engine == eng) & (d.params.str.contains(f"dist={dist}")) & (d.params.str.contains(f"cache_mib={c}\\b", regex=True))]
                if not r.empty:
                    xs.append(c)
                    ys.append(r.iloc[0].ops_per_sec_median)
            if xs:
                ax.plot(xs, ys, "-o" if eng != "lsm" else "--o", color=COL[eng],
                        label=NAME[eng] + (" (mmap: bypasses the block cache)" if eng == "lsm" else ""))
        ax.set_xscale("log", base=2)
        ax.set_title(f"readrandom, {dist} keys")
        ax.set_xlabel("block cache capacity (MiB)")
    axs[0].set_ylabel("reads per second")
    axs[0].legend(fontsize=8)
    fig.suptitle("E4: block cache size (warm OS page cache)")
    fig.tight_layout()
    fig.savefig(FIG / "e4_cache.png", dpi=140)
    plt.close(fig)


def e2_plot(df):
    d = df[df.experiment == "e2"]
    if d.empty:
        return
    fig, axs = plt.subplots(1, 2, figsize=(11, 4.2))
    for ax, wl, ylab in ((axs[0], "fillrandom", "user MB/s written"), (axs[1], "readrandom", "reads per second")):
        for eng in ("lsm", "leveldb"):
            xs, ys = [], []
            for vs in (16, 100, 1000, 4000):
                r = d[(d.engine == eng) & (d.workload == wl) & (d.params == f"vs={vs}")]
                if not r.empty:
                    xs.append(vs)
                    ys.append(r.iloc[0].mb_per_sec if wl == "fillrandom" else r.iloc[0].ops_per_sec_median)
            ax.plot(xs, ys, "-o", color=COL[eng], label=NAME[eng])
        ax.set_xscale("log")
        ax.set_xlabel("value size (bytes)")
        ax.set_ylabel(ylab)
        ax.set_title(wl)
    axs[0].legend(fontsize=8)
    fig.suptitle("E2: value size at constant user data")
    fig.tight_layout()
    fig.savefig(FIG / "e2_value_size.png", dpi=140)
    plt.close(fig)


def tables(df):
    TAB.mkdir(parents=True, exist_ok=True)
    e1 = df[df.experiment == "e1"].copy()
    if not e1.empty:
        e1["ops/s (median)"] = e1.ops_per_sec_median.round().astype(int)
        e1["min-max"] = e1.apply(lambda r: f"{r.ops_per_sec_min:.0f}-{r.ops_per_sec_max:.0f}", axis=1)
        e1["ratio"] = e1.ratio_vs_leveldb.round(2)
        e1["write amp"] = e1.write_amp.round(2)
        e1["space amp"] = e1.space_amp.round(2)
        e1["p99 us"] = e1.p99_us.round(1)
        md_table(e1.sort_values(["params", "workload", "engine"]),
                 ["params", "workload", "engine", "reps", "ops/s (median)", "min-max", "ratio", "p99 us", "write amp", "space amp",
                  "loadavg_before", "loadavg_after"], TAB / "e1.md")
    e6 = df[df.experiment == "e6"].copy()
    if not e6.empty:
        e6["ops/s"] = e6.ops_per_sec_median.round().astype(int)
        e6["stall s"] = e6.extra.apply(lambda e: e.get("stall_s", ""))
        e6["write amp"] = e6.write_amp.round(2)
        e6["space amp"] = e6.space_amp.round(2)
        e6["p99 us"] = e6.p99_us.round(1)
        md_table(e6.sort_values("params"), ["params", "ops/s", "write amp", "space amp", "p99 us", "stall s"], TAB / "e6.md")


def main():
    FIG.mkdir(parents=True, exist_ok=True)
    TAB.mkdir(parents=True, exist_ok=True)
    df = load()
    for fn in (key_plot, e7_plot, e5_plot, e3_plot, e4_plot, e2_plot, tables):
        try:
            fn(df)
        except Exception as e:  # a missing experiment must not stop the others
            print(f"{fn.__name__}: {type(e).__name__}: {e}")
    print("figures:", sorted(p.name for p in FIG.glob("*.png")))


if __name__ == "__main__":
    main()

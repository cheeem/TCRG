#!/usr/bin/env python3
"""Turn the benchmark CSVs in <results>/ into graphs, summary CSVs and report.md.

usage: tools/report.py [results_dir=results]

Inputs (all optional, produced by `make bench-*`):
  quality*.csv   simulated-cluster runs, one row per (scenario, sweep value, policy, seed)
  lb.csv         ns per ticket per load-balancing strategy
  ingest.csv     ingest protocol A/B
  latency.csv    raw telemetry->score latency samples
Outputs: <results>/figures/*.png, <results>/summary_*.csv (spreadsheet friendly: mean and 95% CI per cell), <results>/report.md
"""
import csv
import glob
import math
import os
import sys
from collections import defaultdict

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

T95 = {1: 12.71, 2: 4.30, 3: 3.18, 4: 2.78, 5: 2.57, 6: 2.45, 7: 2.36, 8: 2.31, 9: 2.26, 10: 2.23}


def stats(values):
    vals = [v for v in values if v == v]  # drop NaN
    n = len(vals)
    if n == 0:
        return float("nan"), 0.0, 0
    mean = sum(vals) / n
    if n < 2:
        return mean, 0.0, n
    sd = math.sqrt(sum((v - mean) ** 2 for v in vals) / (n - 1))
    return mean, T95.get(n - 1, 1.96) * sd / math.sqrt(n), n


def to_float(x):
    try:
        return float(x)
    except ValueError:
        return float("nan")


def read_csv(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def color_for(policy):
    tire = ["tire-sp2c", "tire-p2c", "tire-greedy", "tire-random", "tire-rr", "tire-wrr", "tire-wrand", "tire-wrdv"]
    base = ["jsq-oracle", "random", "round-robin", "wrr-static", "least-request-p2c", "peak-ewma-p2c", "hrw-static"]
    if policy in tire:
        return plt.cm.winter(tire.index(policy) / 8.0 * 0.9)
    if policy in base:
        return plt.cm.autumn(base.index(policy) / 7.0 * 0.9)
    return "gray"


def md_table(header, rows):
    out = ["| " + " | ".join(header) + " |", "|" + "|".join("---" for _ in header) + "|"]
    for r in rows:
        out.append("| " + " | ".join(r) + " |")
    return "\n".join(out)


# --------------------------------------------------------------------------------------------------------------
def quality(res, fig, md):
    rows = []
    for path in sorted(glob.glob(os.path.join(res, "quality*.csv"))):
        rows += read_csv(path)
    if not rows:
        return
    metrics = ["mean_ms", "p50_ms", "p99_ms", "p999_ms", "post_event_p99_ms", "fail_pct", "util_cv", "util_max", "switch_pct", "recover_ms"]
    groups = defaultdict(lambda: defaultdict(list))
    for r in rows:
        key = (r["scenario"], r["sweep"], r["sweep_value"], r["clients"], r["policy"])
        for m in metrics:
            groups[key][m].append(to_float(r[m]))
    summary = {}
    for key, ms in groups.items():
        summary[key] = {m: stats(ms[m]) for m in metrics}
    # spreadsheet-friendly summary
    with open(os.path.join(res, "summary_quality.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["scenario", "sweep", "sweep_value", "clients", "policy", "seeds"] + [f"{m}_{s}" for m in metrics for s in ("mean", "ci95")])
        for key in sorted(summary):
            sm = summary[key]
            seeds = sm["mean_ms"][2]
            w.writerow(list(key) + [seeds] + [f"{sm[m][i]:.5g}" for m in metrics for i in (0, 1)])

    md.append("## Routing quality (simulated cluster)\n")
    scenarios = []
    for key in summary:
        sc = (key[0], key[1], key[2], key[3])
        if key[1] == "none" and sc not in scenarios:
            scenarios.append(sc)
    for sc in scenarios:
        pols = sorted([k[4] for k in summary if (k[0], k[1], k[2], k[3]) == sc], key=lambda p: summary[sc + (p,)]["p99_ms"][0])
        fig_path = os.path.join(fig, f"quality_{sc[0]}.png")
        panels = [("mean_ms", "mean latency (ms)", True), ("p99_ms", "p99 latency (ms)", True), ("fail_pct", "failed requests (%)", False), ("switch_pct", "session node switches (%)", False)]
        f, axes = plt.subplots(1, len(panels), figsize=(4.2 * len(panels), 0.38 * len(pols) + 1.6), sharey=True)
        for ax, (m, label, log) in zip(axes, panels):
            vals = [summary[sc + (p,)][m][0] for p in pols]
            errs = [summary[sc + (p,)][m][1] for p in pols]
            ax.barh(range(len(pols)), vals, xerr=errs, color=[color_for(p) for p in pols], capsize=2)
            ax.set_yticks(range(len(pols)))
            ax.set_yticklabels(pols, fontsize=8)
            ax.invert_yaxis()
            ax.set_xlabel(label)
            if log and min(vals) > 0:
                ax.set_xscale("log")
            ax.grid(axis="x", alpha=0.3)
        f.suptitle(f"scenario: {sc[0]}   (blue/green = TIRE strategies, orange/red = baselines; bars = mean over seeds, whiskers = 95% CI)", fontsize=9)
        f.tight_layout()
        f.savefig(fig_path, dpi=130)
        plt.close(f)
        md.append(f"### {sc[0]}\n\n![{sc[0]}](figures/quality_{sc[0]}.png)\n")
        header = ["policy", "mean ms", "p50", "p99", "p99.9", "fail %", "util CV", "switch %", "recover ms"]
        trs = []
        for p in pols:
            sm = summary[sc + (p,)]
            rec = sm["recover_ms"][0]
            trs.append([p] + [f"{sm[m][0]:.2f} ±{sm[m][1]:.2f}" for m in ("mean_ms", "p50_ms", "p99_ms", "p999_ms")] + [f"{sm['fail_pct'][0]:.3f}", f"{sm['util_cv'][0]:.3f}", f"{sm['switch_pct'][0]:.1f}", "-" if rec != rec else f"{rec:.0f}"])
        md.append(md_table(header, trs) + "\n")

    # sweeps
    sweeps = defaultdict(list)
    for key in summary:
        if key[1] != "none":
            sweeps[key[1]].append(key)
    for sweep, keys in sweeps.items():
        xs = sorted({to_float(k[2]) for k in keys})
        pols = sorted({k[4] for k in keys})
        f, axes = plt.subplots(1, 3, figsize=(15, 4.2))
        for ax, (m, label) in zip(axes, [("mean_ms", "mean latency (ms)"), ("p99_ms", "p99 latency (ms)"), ("fail_pct", "failed requests (%)")]):
            for p in pols:
                pts = sorted([(to_float(k[2]), summary[k][m]) for k in keys if k[4] == p])
                x = [a for a, _ in pts]
                y = [b[0] for _, b in pts]
                e = [b[1] for _, b in pts]
                ax.plot(x, y, marker="o", ms=3, label=p, color=color_for(p), lw=1.3)
                ax.fill_between(x, [a - b for a, b in zip(y, e)], [a + b for a, b in zip(y, e)], color=color_for(p), alpha=0.12)
            ax.set_xlabel({"report_ms": "telemetry period (ms)", "clients": "client proxies", "rho": "offered load (rho)"}.get(sweep, sweep))
            ax.set_ylabel(label)
            if m != "fail_pct":
                ax.set_yscale("log")
            if sweep in ("report_ms", "clients"):
                ax.set_xscale("log")
            ax.grid(alpha=0.3)
        axes[0].legend(fontsize=6, ncol=2)
        f.suptitle(f"sweep: {sweep}", fontsize=10)
        f.tight_layout()
        f.savefig(os.path.join(fig, f"quality_sweep_{sweep}.png"), dpi=130)
        plt.close(f)
        md.append(f"### sweep: {sweep}\n\n![sweep {sweep}](figures/quality_sweep_{sweep}.png)\n")

    # trade-off scatter on the steady scenario
    steady = [k for k in summary if k[0] == "steady" and k[1] == "none"]
    if steady:
        f, ax = plt.subplots(figsize=(6.2, 4.6))
        for k in steady:
            sm = summary[k]
            ax.errorbar(sm["switch_pct"][0], sm["mean_ms"][0], yerr=sm["mean_ms"][1], fmt="o", color=color_for(k[4]), capsize=2)
            ax.annotate(k[4], (sm["switch_pct"][0], sm["mean_ms"][0]), fontsize=7, xytext=(4, 3), textcoords="offset points")
        ax.set_xlabel("session node switches (%)  -> less affinity")
        ax.set_ylabel("mean latency (ms)")
        ax.set_yscale("log")
        ax.grid(alpha=0.3)
        ax.set_title("affinity vs latency (steady scenario)")
        f.tight_layout()
        f.savefig(os.path.join(fig, "quality_affinity_tradeoff.png"), dpi=130)
        plt.close(f)
        md.append("### Affinity / latency trade-off\n\n![tradeoff](figures/quality_affinity_tradeoff.png)\n")


def lb(res, fig, md):
    path = os.path.join(res, "lb.csv")
    if not os.path.exists(path):
        return
    rows = read_csv(path)
    md.append("## Load-balancing API cost (ns per ticket, lower is better)\n")
    f, axes = plt.subplots(1, 2, figsize=(11, 4), sharey=True)
    for ax, eligible in zip(axes, ("64", "512")):
        strategies = []
        for r in rows:
            if r["strategy"] not in strategies:
                strategies.append(r["strategy"])
        width = 0.38
        for j, batch in enumerate(("1", "64")):
            vals = [next((to_float(r["ns_per_ticket"]) for r in rows if r["strategy"] == s and r["eligible"] == eligible and r["batch"] == batch), float("nan")) for s in strategies]
            ax.bar([i + (j - 0.5) * width for i in range(len(strategies))], vals, width, label=f"batch {batch}")
        ax.set_xticks(range(len(strategies)))
        ax.set_xticklabels(strategies, rotation=30)
        ax.set_yscale("log")
        ax.set_title(f"{eligible} eligible nodes")
        ax.grid(axis="y", alpha=0.3)
    axes[0].set_ylabel("ns / ticket (log)")
    axes[0].legend()
    f.tight_layout()
    f.savefig(os.path.join(fig, "lb_ns_per_ticket.png"), dpi=130)
    plt.close(f)
    md.append("![lb](figures/lb_ns_per_ticket.png)\n")
    md.append(md_table(["strategy", "eligible", "batch", "threads", "ns/ticket", "Mtickets/s"], [[r["strategy"], r["eligible"], r["batch"], r["threads"], r["ns_per_ticket"], r["mtickets_per_s"]] for r in rows]) + "\n")


def ingest(res, fig, md):
    path = os.path.join(res, "ingest.csv")
    if not os.path.exists(path):
        return
    rows = read_csv(path)
    md.append("## Ingest protocol A/B\n")
    f, ax = plt.subplots(figsize=(6.5, 3.6))
    names = [r["variant"] for r in rows]
    ax.bar(names, [to_float(r["writes_mps"]) for r in rows], color=["#d95f02", "#7570b3", "#1b9e77"][: len(rows)])
    ax.set_ylabel("writes / s (millions, all writers)")
    ax.grid(axis="y", alpha=0.3)
    f.tight_layout()
    f.savefig(os.path.join(fig, "ingest_writes.png"), dpi=130)
    plt.close(f)
    md.append("![ingest](figures/ingest_writes.png)\n")
    md.append(md_table(["variant", "writers", "hot nodes", "Mwrites/s", "drop %", "Mtiles/s read", "torn reads"], [[r["variant"], r["writers"], r["hot_nodes"], r["writes_mps"], r["drop_pct"], r["tiles_read_mps"], r["torn_reads"]] for r in rows]) + "\n")


def latency(res, fig, md):
    path = os.path.join(res, "latency.csv")
    if not os.path.exists(path):
        return
    rows = read_csv(path)
    md.append("## Telemetry -> published score latency\n")
    f, ax = plt.subplots(figsize=(6.5, 4))
    table = []
    for mode in sorted({r["mode"] for r in rows}):
        for event in ("trip", "recover"):
            v = sorted(to_float(r["latency_us"]) for r in rows if r["mode"] == mode and r["event"] == event)
            if not v:
                continue
            ax.plot(v, [(i + 1) / len(v) for i in range(len(v))], label=f"{mode} / {event}")
            table.append([mode, event, f"{v[len(v) // 2]:.1f}", f"{v[int(len(v) * 0.99)]:.1f}", f"{v[-1]:.1f}"])
    ax.set_xscale("log")
    ax.set_xlabel("latency (us)")
    ax.set_ylabel("CDF")
    ax.grid(alpha=0.3)
    ax.legend(fontsize=8)
    f.tight_layout()
    f.savefig(os.path.join(fig, "latency_cdf.png"), dpi=130)
    plt.close(f)
    md.append("![latency](figures/latency_cdf.png)\n")
    md.append(md_table(["mode", "event", "p50 us", "p99 us", "max us"], table) + "\n")


def main():
    res = sys.argv[1] if len(sys.argv) > 1 else "results"
    fig = os.path.join(res, "figures")
    os.makedirs(fig, exist_ok=True)
    md = ["# TIRE benchmark report\n", "Generated by `tools/report.py` from the CSV files in this directory. Spreadsheet-ready aggregates: `summary_quality.csv`.\n"]
    quality(res, fig, md)
    lb(res, fig, md)
    ingest(res, fig, md)
    latency(res, fig, md)
    with open(os.path.join(res, "report.md"), "w") as f:
        f.write("\n".join(md))
    print(f"wrote {res}/report.md and {len(os.listdir(fig))} figure(s) in {fig}/")


if __name__ == "__main__":
    main()

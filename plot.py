#!/usr/bin/env python3
"""Figures for an ipcbench sweep.

    python3 plot.py results/<run> [--tail-size 64]

Writes PDF (for the paper) and PNG (for a quick look) to results/<run>/plots/.
Each figure has one panel per CPU placement that has data.

  latency_vs_payload  median one-way latency (RTT/2) against payload size, one line
                      per transport, log-log.  Points are the median over repetitions
                      of each run's p50; error bars span the lowest to highest run.
  tail_latency        p50 / p99 / p99.9 as grouped bars per transport at one payload
                      size (default 64 B), log y.  Same median and run-range as above.
  cdf_64B             CDF of every raw sample at 64 B, all repetitions pooled, log x.

Requires matplotlib and numpy.
"""
import argparse
import csv
import glob
import os
import sys
from collections import defaultdict

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402
from matplotlib.ticker import NullLocator  # noqa: E402

# (transport, wake_mode), label, colour, marker, dash pattern.  Every series has a
# distinct marker and dash pattern as well as a colour, so the figures still read in
# greyscale and for colour-blind readers.
SERIES = [
    (("tcp", "na"), "TCP loopback", "#2a78d6", "o", "-"),
    (("uds", "na"), "Unix socket", "#eb6834", "s", "--"),
    (("shm", "futex"), "shm + futex", "#1baf7a", "^", "-."),
    (("shm", "busypoll"), "shm + busy-poll", "#eda100", "D", ":"),
]
PLACEMENTS = [
    ("samecpu", "same logical CPU"),
    ("smt", "SMT siblings, one physical core"),
    ("cross", "different physical cores"),
]
# Ordered percentiles: one hue, light to dark.
PERCENTILES = [("p50_ns", "p50", "#86b6ef"), ("p99_ns", "p99", "#2a78d6"), ("p999_ns", "p99.9", "#104281")]
INK, MUTED, GRID = "#0b0b0b", "#52514e", "#e1e0d9"
LATENCY = "one-way latency, RTT/2 (ns)"

plt.rcParams.update({
    "font.size": 8,
    "axes.titlesize": 8.5,
    "axes.edgecolor": "#898781",
    "axes.labelcolor": INK,
    "axes.spines.top": False,
    "axes.spines.right": False,
    "axes.grid": True,
    "axes.axisbelow": True,
    "grid.color": GRID,
    "grid.linewidth": 0.6,
    "xtick.color": MUTED,
    "ytick.color": MUTED,
    "legend.frameon": False,
    "lines.linewidth": 1.6,
    "lines.markersize": 4.5,
    "savefig.dpi": 200,
})


def size_label(b):
    return f"{b // 1024} KiB" if b >= 1024 else f"{b} B"


def load_summary(run):
    path = os.path.join(run, "summary.csv")
    rows = []
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            r["payload_bytes"] = int(r["payload_bytes"])
            for k in ("min_ns", "p50_ns", "p90_ns", "p99_ns", "p999_ns", "p9999_ns", "max_ns"):
                r[k] = float(r[k])
            rows.append(r)
    if not rows:
        sys.exit(f"{path}: no rows")
    return rows


def by_key(rows, *keys):
    groups = defaultdict(list)
    for r in rows:
        groups[tuple(r[k] for k in keys)].append(r)
    return groups


def median_and_range(values):
    """Median over repetitions, and the distance from it to the lowest and highest run."""
    m = float(np.median(values))
    return m, m - min(values), max(values) - m


def panels(placements, height=2.9, sharex=False):
    fig, axes = plt.subplots(1, len(placements), figsize=(3.2 * len(placements), height),
                             sharex=sharex, sharey=True, squeeze=False)
    return fig, axes[0]


def figure_legend(fig, axes, ncol):
    seen = {}
    for ax in axes:
        for h, label in zip(*ax.get_legend_handles_labels()):
            seen.setdefault(label, h)
    fig.legend(seen.values(), seen.keys(), loc="upper center", ncol=ncol, bbox_to_anchor=(0.5, 1.0))


def note_missing_busypoll(ax, placement, x=0.98):
    if placement == "samecpu":
        ax.text(x, 0.02, "busy-poll not run: the spinner\nwould hold the only CPU",
                transform=ax.transAxes, ha="right" if x > 0.5 else "left", va="bottom",
                fontsize=6.5, color=MUTED)


def save(fig, outdir, name):
    for ext in ("pdf", "png"):
        fig.savefig(os.path.join(outdir, f"{name}.{ext}"), bbox_inches="tight")
    plt.close(fig)
    print(f"wrote {os.path.join(outdir, name)}.pdf/.png")


def latency_vs_payload(rows, placements, outdir):
    groups = by_key(rows, "transport", "wake_mode", "placement", "payload_bytes")
    sizes = sorted({r["payload_bytes"] for r in rows})
    fig, axes = panels(placements)
    for ax, (pl, title) in zip(axes, placements):
        for key, label, color, marker, dash in SERIES:
            pts = [(s, *median_and_range([r["p50_ns"] for r in groups[(*key, pl, s)]]))
                   for s in sizes if (*key, pl, s) in groups]
            if not pts:
                continue
            x, m, lo, hi = zip(*pts)
            ax.errorbar(x, m, yerr=[lo, hi], label=label, color=color, marker=marker,
                        linestyle=dash, capsize=2, elinewidth=0.8)
        ax.set_xscale("log", base=2)
        ax.set_yscale("log")
        ax.set_xticks(sizes)
        ax.set_xticklabels([size_label(s) for s in sizes], rotation=45, ha="right")
        ax.xaxis.set_minor_locator(NullLocator())
        ax.set_xlabel("payload")
        ax.set_title(title)
        note_missing_busypoll(ax, pl)
    axes[0].set_ylabel("median " + LATENCY)
    figure_legend(fig, axes, ncol=4)
    fig.tight_layout(rect=(0, 0, 1, 0.9))
    save(fig, outdir, "latency_vs_payload")


def tail_latency(rows, placements, size, outdir):
    rows = [r for r in rows if r["payload_bytes"] == size]
    if not rows:
        print(f"no runs at {size} B; skipping tail_latency", file=sys.stderr)
        return
    groups = by_key(rows, "transport", "wake_mode", "placement")
    placements = [p for p in placements if any(k[2] == p[0] for k in groups)]
    fig, axes = panels(placements, height=3.1)
    width = 0.27
    for ax, (pl, title) in zip(axes, placements):
        present = [(key, label) for key, label, *_ in SERIES if (*key, pl) in groups]
        x = np.arange(len(present))
        for j, (col, name, color) in enumerate(PERCENTILES):
            stats = [median_and_range([r[col] for r in groups[(*key, pl)]]) for key, _ in present]
            m, lo, hi = zip(*stats)
            ax.bar(x + (j - 1) * width, m, width, yerr=[lo, hi], label=name, color=color,
                   edgecolor="white", linewidth=1.0,
                   error_kw={"elinewidth": 0.8, "capsize": 1.5, "ecolor": INK})
        ax.set_xticks(x)
        ax.set_xticklabels([label for _, label in present], rotation=25, ha="right")
        ax.set_yscale("log")
        ax.grid(axis="x", visible=False)
        ax.set_title(title)
    axes[0].set_ylabel(f"{LATENCY}, {size_label(size)} payload")
    figure_legend(fig, axes, ncol=3)
    fig.tight_layout(rect=(0, 0, 1, 0.9))
    save(fig, outdir, "tail_latency")


def cdf(run, placements, outdir, size=64):
    fig, axes = panels(placements, sharex=True)
    drawn = False
    for ax, (pl, title) in zip(axes, placements):
        for (t, w), label, color, _, dash in SERIES:
            files = sorted(glob.glob(os.path.join(run, "raw", f"{t}_{w}_{size}B_{pl}_rep*.csv")))
            if not files:
                continue
            data = np.sort(np.concatenate(
                [np.loadtxt(f, delimiter=",", skiprows=1, usecols=1, ndmin=1) for f in files]))
            n = len(data)
            # Thin to ~4000 points for a reasonably sized vector figure; the first and
            # last samples (min and max) are always kept.
            idx = np.unique(np.linspace(0, n - 1, 4000).astype(int))
            ax.plot(data[idx], (idx + 1) / n, color=color, linestyle=dash, linewidth=1.4,
                    label=label)
            drawn = True
        ax.set_xscale("log")
        ax.set_ylim(0, 1.0)
        ax.set_xlabel(LATENCY)
        ax.set_title(title)
        note_missing_busypoll(ax, pl, x=0.02)    # CDFs fill the right-hand side
    if not drawn:
        plt.close(fig)
        print(f"no raw samples at {size} B; skipping cdf", file=sys.stderr)
        return
    axes[0].set_ylabel("fraction of samples ≤ x")
    figure_legend(fig, axes, ncol=4)
    fig.tight_layout(rect=(0, 0, 1, 0.9))
    save(fig, outdir, f"cdf_{size}B")


def main():
    ap = argparse.ArgumentParser(description="Plot an ipcbench sweep.")
    ap.add_argument("run", help="results directory written by run_all.sh")
    ap.add_argument("--tail-size", type=int, default=64,
                    help="payload size in bytes for the tail-latency figure (default 64)")
    args = ap.parse_args()

    rows = load_summary(args.run)
    have = {r["placement"] for r in rows}
    placements = [p for p in PLACEMENTS if p[0] in have]
    outdir = os.path.join(args.run, "plots")
    os.makedirs(outdir, exist_ok=True)

    latency_vs_payload(rows, placements, outdir)
    tail_latency(rows, placements, args.tail_size, outdir)
    cdf(args.run, placements, outdir)


if __name__ == "__main__":
    main()

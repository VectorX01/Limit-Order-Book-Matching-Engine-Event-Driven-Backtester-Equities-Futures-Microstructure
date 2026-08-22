#!/usr/bin/env python3
"""Render the figures used in the README, and run the sensitivity analysis.

Everything here is regenerated from the C++ core, so the plots cannot drift
away from the numbers the engine actually produces.
"""
from __future__ import annotations

import json
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "python"))

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

import lobkit as lb

RESULTS = ROOT / "results"
RESULTS.mkdir(exist_ok=True)

# A restrained palette that survives greyscale printing.
INK = "#1c1c1c"
ACCENT = "#2f6f9f"
WARN = "#b3452c"
MUTED = "#8a8a8a"
plt.rcParams.update({
    "figure.dpi": 130, "savefig.dpi": 130, "font.size": 9,
    "axes.spines.top": False, "axes.spines.right": False,
    "axes.edgecolor": "#666666", "axes.labelcolor": INK, "text.color": INK,
    "xtick.color": "#555555", "ytick.color": "#555555",
    "axes.grid": True, "grid.alpha": 0.25, "grid.linewidth": 0.6,
    "legend.frameon": False, "figure.facecolor": "white",
})


def fig_book_dynamics():
    """Mid, spread and depth from the synthetic flow model."""
    print("  book dynamics ...", flush=True)
    book, gen, df = lb.simulate_book(events=400_000, seed=11, record_every=200)
    t = (df.ts - df.ts.iloc[0]) / 1e9

    fig, ax = plt.subplots(3, 1, figsize=(8.5, 6.4), sharex=True,
                           gridspec_kw={"height_ratios": [2.2, 1, 1]})
    ax[0].plot(t, df.mid, lw=0.8, color=ACCENT, label="mid")
    ax[0].plot(t, df.microprice, lw=0.6, color=WARN, alpha=0.75, label="microprice")
    ax[0].set_ylabel("price (ticks)")
    ax[0].legend(loc="upper left", ncol=2)
    ax[0].set_title("Synthetic limit order book: zero-intelligence flow", loc="left")

    ax[1].plot(t, df.spread, lw=0.6, color=INK)
    ax[1].set_ylabel("spread\n(ticks)")
    ax[1].set_ylim(bottom=0)

    ax[2].fill_between(t, 0, df.bid_qty, color=ACCENT, alpha=0.55, lw=0, label="bid qty")
    ax[2].fill_between(t, 0, -df.ask_qty, color=WARN, alpha=0.55, lw=0, label="ask qty")
    ax[2].axhline(0, color=MUTED, lw=0.6)
    ax[2].set_ylabel("top-of-book\ndepth (lots)")
    ax[2].set_xlabel("simulated time (seconds)")
    ax[2].legend(loc="upper left", ncol=2)

    fig.tight_layout()
    fig.savefig(RESULTS / "book_dynamics.png", bbox_inches="tight")
    plt.close(fig)


def fig_ofi():
    """Order flow imbalance against the contemporaneous price change."""
    print("  order flow imbalance ...", flush=True)
    book, gen, df = lb.simulate_book(events=600_000, seed=23, record_every=50)
    bucket = 20
    n = len(df) // bucket
    ofi = df.ofi.values[: n * bucket].reshape(n, bucket).sum(axis=1)
    mid = df.mid.values[: n * bucket : bucket]
    dmid = np.diff(mid, append=mid[-1])
    ofi, dmid = ofi[:-1], dmid[:-1]

    slope, intercept = np.polyfit(ofi, dmid, 1)
    corr = np.corrcoef(ofi, dmid)[0, 1]

    fig, ax = plt.subplots(1, 2, figsize=(9.0, 3.6))
    ax[0].scatter(ofi, dmid, s=4, alpha=0.20, color=ACCENT, lw=0)
    xs = np.linspace(ofi.min(), ofi.max(), 50)
    ax[0].plot(xs, slope * xs + intercept, color=WARN, lw=1.4,
               label=f"slope {slope:.2e}\ncorr {corr:.2f}")
    ax[0].set_xlabel("order flow imbalance (aggregated)")
    ax[0].set_ylabel("mid change (ticks)")
    ax[0].set_title("OFI vs contemporaneous price change", loc="left")
    ax[0].legend(loc="upper left")

    # The relationship strengthens with aggregation -- the point of the CKS result.
    sizes, corrs = [], []
    for b in (1, 5, 20, 100, 400, 1000):
        m = len(df) // b
        if m < 40:
            continue
        o = df.ofi.values[: m * b].reshape(m, b).sum(axis=1)
        p = df.mid.values[: m * b : b]
        d = np.diff(p)
        o = o[: len(d)]
        sizes.append(b)
        corrs.append(np.corrcoef(o, d)[0, 1])
    ax[1].plot(sizes, corrs, "o-", color=ACCENT, lw=1.4, ms=5)
    ax[1].set_xscale("log")
    ax[1].set_xlabel("events per aggregation bucket")
    ax[1].set_ylabel("correlation")
    ax[1].set_title("Aggregation strengthens the relationship", loc="left")
    ax[1].axhline(0, color=MUTED, lw=0.6)

    fig.tight_layout()
    fig.savefig(RESULTS / "ofi.png", bbox_inches="tight")
    plt.close(fig)
    return {"slope": float(slope), "corr": float(corr)}


def fig_market_maker():
    """Equity, inventory and the P&L distribution across seeds."""
    print("  market maker ...", flush=True)
    r = lb.run_market_maker(seed=7, duration_sec=300.0)
    t = r.equity_ts / 1e9

    fig, ax = plt.subplots(3, 1, figsize=(8.5, 6.6), sharex=True,
                           gridspec_kw={"height_ratios": [2, 1.2, 1.2]})
    ax[0].plot(t, r.equity_curve, lw=1.0, color=ACCENT)
    ax[0].axhline(0, color=MUTED, lw=0.6)
    ax[0].set_ylabel("net P&L\n(ticks)")
    ax[0].set_title("Avellaneda-Stoikov market maker, one 5-minute path (seed 7)", loc="left")

    ax[1].plot(t, r.position_series, lw=0.9, color=INK)
    ax[1].axhline(0, color=MUTED, lw=0.6)
    ax[1].set_ylabel("inventory\n(lots)")

    ax[2].plot(t, r.mid_series, lw=0.9, color=WARN)
    ax[2].set_ylabel("mid\n(ticks)")
    ax[2].set_xlabel("simulated time (seconds)")

    fig.tight_layout()
    fig.savefig(RESULTS / "market_maker.png", bbox_inches="tight")
    plt.close(fig)

    df = lb.seed_sweep(range(40), duration_sec=300.0)
    pnl = df.net_pnl_ticks.values
    fig, ax = plt.subplots(1, 2, figsize=(9.0, 3.4))
    ax[0].hist(pnl, bins=16, color=ACCENT, alpha=0.8, edgecolor="white", lw=0.6)
    ax[0].axvline(0, color=WARN, lw=1.2)
    ax[0].axvline(pnl.mean(), color=INK, lw=1.2, ls="--",
                  label=f"mean {pnl.mean():.0f}")
    ax[0].set_xlabel("net P&L per 5-minute session (ticks)")
    ax[0].set_ylabel("sessions")
    ax[0].set_title(f"P&L across {len(pnl)} independent seeds", loc="left")
    ax[0].legend()

    ax[1].scatter(df.spread_capture_ticks, df.adverse_drift_ticks, s=22,
                  color=ACCENT, alpha=0.8, lw=0)
    ax[1].set_xlabel("gross spread capture (ticks/lot)")
    ax[1].set_ylabel("1s adverse drift (ticks/lot)")
    ax[1].axhline(0, color=MUTED, lw=0.6)
    ax[1].set_title("What is earned vs what is given back", loc="left")

    fig.tight_layout()
    fig.savefig(RESULTS / "mm_distribution.png", bbox_inches="tight")
    plt.close(fig)
    return df


def fig_adverse_selection():
    """The headline analysis: P&L as a function of information in the flow.

    A market maker is profitable only while the spread it earns exceeds what
    informed traders take out of it. Sweeping the size of the jumps in the
    latent efficient price traces exactly that boundary.
    """
    print("  adverse-selection sensitivity ...", flush=True)
    jumps = [0.0, 2.0, 4.0, 6.0, 8.0, 12.0]
    seeds = range(20)
    rows = []
    for j in jumps:
        res = [lb.run_market_maker(seed=s, duration_sec=180.0, informed_jump_ticks=j,
                                   informed_jump_rate=0.5) for s in seeds]
        pnl = np.array([r.net_pnl_ticks for r in res])
        vol = np.array([r.volume for r in res], dtype=float)
        rows.append({
            "jump_ticks": j,
            "pnl_mean": pnl.mean(),
            "pnl_se": pnl.std(ddof=1) / np.sqrt(len(pnl)),
            "edge_per_lot": float(np.mean(pnl / np.maximum(vol, 1))),
            "capture": float(np.mean([r.spread_capture_ticks for r in res])),
            "drift": float(np.mean([r.adverse_drift_ticks for r in res])),
            "volume": float(vol.mean()),
        })

    j = np.array([r["jump_ticks"] for r in rows])
    fig, ax = plt.subplots(1, 2, figsize=(9.2, 3.6))
    m = np.array([r["pnl_mean"] for r in rows])
    se = np.array([r["pnl_se"] for r in rows])
    ax[0].errorbar(j, m, yerr=1.96 * se, marker="o", color=ACCENT, lw=1.4, ms=5,
                   capsize=3, label="mean +/- 95% CI")
    ax[0].axhline(0, color=WARN, lw=1.0, ls="--")
    ax[0].set_xlabel("size of jumps in the efficient price (ticks)")
    ax[0].set_ylabel("net P&L per 3-min session (ticks)")
    ax[0].set_title("Market making stops paying as news gets bigger", loc="left")
    ax[0].legend(loc="upper right")

    cap = np.array([r["capture"] for r in rows])
    dr = np.array([r["drift"] for r in rows])
    ax[1].plot(j, cap, "o-", color=ACCENT, lw=1.4, ms=5, label="gross spread capture")
    ax[1].plot(j, dr, "o-", color=WARN, lw=1.4, ms=5, label="1s adverse drift")
    ax[1].plot(j, cap + dr, "o--", color=INK, lw=1.2, ms=4, label="net")
    ax[1].axhline(0, color=MUTED, lw=0.6)
    ax[1].set_xlabel("size of jumps in the efficient price (ticks)")
    ax[1].set_ylabel("ticks per lot")
    ax[1].set_title("Decomposition of the maker's edge", loc="left")
    ax[1].legend(loc="lower left")

    fig.tight_layout()
    fig.savefig(RESULTS / "adverse_selection.png", bbox_inches="tight")
    plt.close(fig)
    return rows


def fig_latency_sensitivity():
    """P&L against wire latency.

    A market maker's edge is a decreasing function of how fast it can pull a
    quote. If a backtest does not show that, its latency model is decorative.
    """
    print("  latency sensitivity ...", flush=True)
    lats_us = [50, 250, 1_000, 5_000, 20_000, 100_000]
    seeds = range(16)
    means, ses, drifts = [], [], []
    for us in lats_us:
        rs = [lb.run_market_maker(seed=s, duration_sec=180.0, order_latency_us=us)
              for s in seeds]
        pnl = np.array([r.net_pnl_ticks for r in rs])
        means.append(pnl.mean())
        ses.append(pnl.std(ddof=1) / np.sqrt(len(pnl)))
        drifts.append(np.mean([r.adverse_drift_ticks for r in rs]))

    x = np.array(lats_us) / 1000.0     # milliseconds
    fig, ax = plt.subplots(1, 2, figsize=(9.2, 3.5))
    ax[0].errorbar(x, means, yerr=1.96 * np.array(ses), marker="o", color=ACCENT,
                   lw=1.4, ms=5, capsize=3)
    ax[0].set_xscale("log")
    ax[0].axhline(0, color=WARN, lw=1.0, ls="--")
    ax[0].set_xlabel("strategy-to-exchange latency (ms, log scale)")
    ax[0].set_ylabel("net P&L per 3-min session (ticks)")
    ax[0].set_title("Being slow costs money", loc="left")

    ax[1].plot(x, drifts, "o-", color=WARN, lw=1.4, ms=5)
    ax[1].set_xscale("log")
    ax[1].set_xlabel("strategy-to-exchange latency (ms, log scale)")
    ax[1].set_ylabel("1s adverse drift (ticks/lot)")
    ax[1].set_title("Stale quotes get picked off", loc="left")
    ax[1].axhline(0, color=MUTED, lw=0.6)

    fig.tight_layout()
    fig.savefig(RESULTS / "latency_sensitivity.png", bbox_inches="tight")
    plt.close(fig)
    return [{"latency_us": u, "pnl_mean": m, "pnl_se": e, "drift": d}
            for u, m, e, d in zip(lats_us, means, ses, drifts)]


def fig_latency():
    """Latency distribution, read back from the benchmark harness output."""
    path = RESULTS / "throughput.json"
    if not path.exists():
        print("  (no results/throughput.json; run scripts/run_benchmarks.sh first)")
        return None
    print("  latency ...", flush=True)
    data = json.loads(path.read_text())
    sc = data["scenarios"]
    names = [s["name"] for s in sc]
    thr = [s["events_per_sec"] / 1e6 for s in sc]
    p50 = [s["batched_p50_ns"] for s in sc]
    p99 = [s["batched_p99_ns"] for s in sc]
    p999 = [s["tail_p999_ns"] for s in sc]

    fig, ax = plt.subplots(1, 2, figsize=(9.4, 3.4))
    y = np.arange(len(names))
    ax[0].barh(y, thr, color=ACCENT, alpha=0.85, height=0.6)
    ax[0].set_yticks(y, names)
    ax[0].invert_yaxis()
    ax[0].set_xlabel("million events / second (single thread)")
    ax[0].set_title("Throughput", loc="left")
    for i, v in enumerate(thr):
        ax[0].text(v, i, f" {v:.1f}M", va="center", fontsize=8)

    w = 0.26
    ax[1].bar(y - w, p50, w, label="p50 (batched)", color=ACCENT)
    ax[1].bar(y, p99, w, label="p99 (batched)", color=MUTED)
    ax[1].bar(y + w, p999, w, label="p99.9 (per-op)", color=WARN)
    ax[1].set_yscale("log")
    ax[1].set_xticks(y, names, rotation=18, ha="right", fontsize=7.5)
    ax[1].set_ylabel("nanoseconds per operation")
    ax[1].set_title("Latency", loc="left")
    ax[1].legend(fontsize=7.5)

    fig.tight_layout()
    fig.savefig(RESULTS / "latency.png", bbox_inches="tight")
    plt.close(fig)
    return data


def main() -> int:
    print("rendering figures into results/")
    fig_book_dynamics()
    ofi_stats = fig_ofi()
    mm_df = fig_market_maker()
    sens = fig_adverse_selection()
    lat_sens = fig_latency_sensitivity()
    fig_latency()

    pnl = mm_df.net_pnl_ticks.values
    se = pnl.std(ddof=1) / np.sqrt(len(pnl))
    summary = {
        "market_maker": {
            "sessions": int(len(pnl)),
            "session_seconds": 300,
            "mean_pnl_ticks": float(pnl.mean()),
            "stderr_ticks": float(se),
            "t_stat": float(pnl.mean() / se),
            "mean_volume_lots": float(mm_df.volume.mean()),
            "mean_spread_capture_ticks_per_lot": float(mm_df.spread_capture_ticks.mean()),
            "mean_adverse_drift_ticks_per_lot": float(mm_df.adverse_drift_ticks.mean()),
            "mean_max_abs_position": float(mm_df.max_abs_position.mean()),
        },
        "ofi": ofi_stats,
        "adverse_selection_sensitivity": sens,
        "latency_sensitivity": lat_sens,
    }
    (RESULTS / "summary.json").write_text(json.dumps(summary, indent=2))
    print(f"\nwrote {RESULTS}/summary.json and 6 figures")

    m = summary["market_maker"]
    print(f"\nmarket maker over {m['sessions']} x 5-minute sessions:")
    print(f"  mean P&L {m['mean_pnl_ticks']:.1f} ticks  (stderr {m['stderr_ticks']:.1f}, "
          f"t = {m['t_stat']:.1f})")
    print(f"  gross spread capture {m['mean_spread_capture_ticks_per_lot']:.3f} ticks/lot")
    print(f"  adverse drift        {m['mean_adverse_drift_ticks_per_lot']:.3f} ticks/lot")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

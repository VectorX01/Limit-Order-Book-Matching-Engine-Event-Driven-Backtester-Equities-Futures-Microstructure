"""Ergonomic wrappers around the C++ core.

Everything here is thin: it builds config objects, calls into C++ once, and
hands back NumPy/pandas. No simulation logic lives in Python, because a
per-event Python callback costs microseconds against an engine that takes
tens of nanoseconds.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any, Iterable, Sequence

import numpy as np

from . import _lobcore as C

NS_PER_SEC = 1_000_000_000


# ---------------------------------------------------------------------------
# Configuration helpers
# ---------------------------------------------------------------------------
def backtest_config(
    duration_sec: float = 120.0,
    *,
    seed: int = 1,
    order_latency_us: float = 250.0,
    sample_interval_ms: float = 50.0,
    taker_bps: float = 2.0,
    maker_bps: float = -0.5,
    tick_value: float = 0.01,
    flow: "C.FlowModel" = C.FlowModel.FULL,
    informed_lambda: float | None = None,
    informed_jump_ticks: float | None = None,
    informed_jump_rate: float | None = None,
) -> "C.BacktestConfig":
    """Build a BacktestConfig from human units (seconds, microseconds, bps)."""
    cfg = C.BacktestConfig()
    cfg.duration_ns = int(duration_sec * NS_PER_SEC)
    cfg.seed = int(seed)
    cfg.order_latency_ns = int(order_latency_us * 1_000)
    cfg.sample_interval_ns = int(sample_interval_ms * 1_000_000)
    cfg.fees = C.FeeModel(taker_bps, maker_bps)
    cfg.tick_value = tick_value
    cfg.flow = flow
    if informed_lambda is not None:
        cfg.informed.lambda_ = float(informed_lambda)
    if informed_jump_ticks is not None:
        cfg.informed.jump_size_ticks = float(informed_jump_ticks)
    if informed_jump_rate is not None:
        cfg.informed.jump_rate_s = float(informed_jump_rate)
    return cfg


def mm_config(
    quote_size: int = 5,
    max_position: int = 40,
    hard_position: int = 70,
    *,
    gamma: float = 0.06,
    kappa: float = 1.4,
    horizon_sec: float = 30.0,
    min_half_spread: int = 1,
    max_half_spread: int = 12,
    requote_interval_ms: float = 5.0,
) -> "C.MMConfig":
    """Build an MMConfig. `gamma` is risk aversion; larger skews inventory harder."""
    mm = C.MMConfig()
    mm.quote_size = quote_size
    mm.max_position = max_position
    mm.hard_position = hard_position
    mm.gamma = gamma
    mm.kappa = kappa
    mm.horizon_sec = horizon_sec
    mm.min_half_spread = min_half_spread
    mm.max_half_spread = max_half_spread
    mm.requote_interval_ns = int(requote_interval_ms * 1_000_000)
    return mm


# ---------------------------------------------------------------------------
# Running strategies
# ---------------------------------------------------------------------------
def run_market_maker(
    mm: "C.MMConfig" | None = None,
    cfg: "C.BacktestConfig" | None = None,
    **kwargs: Any,
) -> "C.BacktestResult":
    """Run the Avellaneda-Stoikov market maker. Extra kwargs go to backtest_config."""
    return C.run_market_maker(cfg if cfg is not None else backtest_config(**kwargs),
                              mm if mm is not None else mm_config())


def run_twap(
    side: "C.Side" = C.Side.BUY,
    parent_qty: int = 1500,
    slices: int = 30,
    cfg: "C.BacktestConfig" | None = None,
    **kwargs: Any,
) -> tuple["C.BacktestResult", dict]:
    """Run the TWAP executor. Returns (result, execution-quality metrics)."""
    cfg = cfg if cfg is not None else backtest_config(**kwargs)
    tc = C.TWAPConfig()
    tc.side = side
    tc.parent_qty = parent_qty
    tc.slices = slices
    tc.start_ns = cfg.duration_ns // 20
    tc.end_ns = cfg.duration_ns - cfg.duration_ns // 10
    return C.run_twap(cfg, tc)


@dataclass
class SweepRow:
    seed: int
    net_pnl_ticks: float
    volume: int
    fills: int
    max_abs_position: int
    spread_capture_ticks: float
    adverse_drift_ticks: float
    sharpe_per_session: float
    max_drawdown_ticks: float


def seed_sweep(
    seeds: Iterable[int] = range(20),
    mm: "C.MMConfig" | None = None,
    **kwargs: Any,
):
    """Run the market maker across independent seeds.

    A single path tells you nothing about a market-making strategy: the
    across-seed mean and standard error are the only statement worth making,
    so this is the intended entry point rather than a one-off run.

    Returns a pandas DataFrame if pandas is installed, else a list of SweepRow.
    """
    rows = []
    for s in seeds:
        r = run_market_maker(mm=mm, seed=int(s), **kwargs)
        rows.append(SweepRow(
            seed=int(s),
            net_pnl_ticks=r.net_pnl_ticks,
            volume=r.volume,
            fills=r.fills,
            max_abs_position=r.max_abs_position,
            spread_capture_ticks=r.spread_capture_ticks,
            adverse_drift_ticks=r.adverse_drift_ticks,
            sharpe_per_session=r.sharpe_per_session,
            max_drawdown_ticks=r.max_drawdown_ticks,
        ))
    try:
        import pandas as pd
        return pd.DataFrame([r.__dict__ for r in rows])
    except ImportError:
        return rows


# ---------------------------------------------------------------------------
# Book simulation and inspection
# ---------------------------------------------------------------------------
def simulate_book(
    events: int = 100_000,
    *,
    seed: int = 42,
    record_every: int = 0,
    zi: "C.ZIConfig" | None = None,
):
    """Run synthetic zero-intelligence flow through a fresh book.

    Returns (book, generator) when `record_every` is 0. Otherwise returns
    (book, generator, micro_frame) where micro_frame samples the top of book
    every `record_every` events.
    """
    z = zi if zi is not None else C.ZIConfig()
    z.seed = seed
    cfg = C.BookConfig()
    cfg.pool_reserve = 1 << 18
    cfg.map_reserve = 1 << 19
    book = C.OrderBook(cfg)
    gen = C.ZIFlowGenerator(z)
    gen.seed_book(book)
    book.clear_events()

    if record_every <= 0:
        gen.run(book, events)
        return book, gen

    ofi = C.OFICalculator()
    n = events // record_every
    cols = {k: np.empty(n) for k in
            ("ts", "bid", "ask", "bid_qty", "ask_qty", "mid", "microprice",
             "spread", "imbalance", "ofi")}
    written = 0
    for i in range(n):
        gen.run(book, record_every, drain_every=256)
        s = book.micro_state()
        e = ofi.update(book.top)
        if not s.valid:
            continue
        cols["ts"][written] = s.ts
        cols["bid"][written] = s.bid
        cols["ask"][written] = s.ask
        cols["bid_qty"][written] = s.bid_qty
        cols["ask_qty"][written] = s.ask_qty
        cols["mid"][written] = s.mid
        cols["microprice"][written] = s.microprice
        cols["spread"][written] = s.spread
        cols["imbalance"][written] = s.imbalance
        cols["ofi"][written] = e
        written += 1
    cols = {k: v[:written] for k, v in cols.items()}
    try:
        import pandas as pd
        return book, gen, pd.DataFrame(cols)
    except ImportError:
        return book, gen, cols


def depth_frame(book: "C.OrderBook", levels: int = 10):
    """Both sides of the book as a tidy table, best prices first."""
    rows = []
    for side, name in ((C.Side.BUY, "bid"), (C.Side.SELL, "ask")):
        for i, lv in enumerate(book.depth(side, levels)):
            rows.append({"side": name, "level": i, "price": lv.price,
                         "qty": lv.qty, "orders": lv.orders})
    try:
        import pandas as pd
        return pd.DataFrame(rows)
    except ImportError:
        return rows


def tape_frame(book: "C.OrderBook"):
    """The book's trade tape as a table."""
    rows = [{"seq": t.seq, "ts": t.ts, "price": t.price, "qty": t.qty,
             "aggressor": "buy" if t.aggressor_side == C.Side.BUY else "sell",
             "maker_id": t.maker_id, "taker_id": t.taker_id}
            for t in book.trades]
    try:
        import pandas as pd
        return pd.DataFrame(rows)
    except ImportError:
        return rows


def summarize(results: Sequence["C.BacktestResult"]) -> dict:
    """Mean, standard error and t-statistic of P&L across independent runs."""
    pnl = np.array([r.net_pnl_ticks for r in results], dtype=float)
    se = pnl.std(ddof=1) / np.sqrt(len(pnl)) if len(pnl) > 1 else float("nan")
    return {
        "runs": len(pnl),
        "mean_pnl_ticks": float(pnl.mean()),
        "stderr_ticks": float(se),
        "t_stat": float(pnl.mean() / se) if se and se > 0 else float("nan"),
        "min_pnl_ticks": float(pnl.min()),
        "max_pnl_ticks": float(pnl.max()),
        "mean_volume": float(np.mean([r.volume for r in results])),
        "mean_spread_capture": float(np.mean([r.spread_capture_ticks for r in results])),
        "mean_adverse_drift": float(np.mean([r.adverse_drift_ticks for r in results])),
    }

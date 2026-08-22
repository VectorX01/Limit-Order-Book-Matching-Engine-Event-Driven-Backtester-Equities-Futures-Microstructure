"""Python-side tests.

These check the binding layer -- that types cross the boundary correctly and
the ergonomic wrappers behave -- not the matching semantics, which are covered
much more thoroughly by the C++ suite.
"""
from __future__ import annotations

import numpy as np
import pytest

import lobkit as lb


@pytest.fixture
def book():
    return lb.OrderBook()


def test_empty_book(book):
    assert book.best_bid == -2147483648
    assert not book.top.two_sided
    assert book.live_orders == 0
    ok, err = book.check_invariants()
    assert ok, err


def test_submit_and_top(book):
    r = book.submit(lb.Side.BUY, price=10000, qty=50)
    assert r.accepted and r.resting
    assert r.leaves == 50 and r.filled == 0
    book.submit(lb.Side.SELL, price=10002, qty=30)
    assert book.top.bid == 10000
    assert book.top.ask == 10002
    assert book.top.spread == 2
    assert book.top.two_sided


def test_crossing_order_fills(book):
    book.submit(lb.Side.SELL, price=10001, qty=30)
    book.submit(lb.Side.SELL, price=10002, qty=20)
    r = book.submit(lb.Side.BUY, price=10002, qty=40)
    assert r.filled == 40
    assert r.leaves == 0
    assert r.avg_fill_price == pytest.approx((30 * 10001 + 10 * 10002) / 40)
    assert len(book.trades) == 2
    assert [t.price for t in book.trades] == [10001, 10002]


def test_cancel(book):
    r = book.submit(lb.Side.BUY, price=10000, qty=50)
    assert book.cancel(r.order_id)
    assert not book.cancel(r.order_id)
    assert book.live_orders == 0


def test_queue_priority_is_fifo(book):
    a = book.submit(lb.Side.BUY, price=10000, qty=10)
    b = book.submit(lb.Side.BUY, price=10000, qty=20)
    assert book.queue_ahead(a.order_id) == 0
    assert book.queue_ahead(b.order_id) == 10
    book.submit(lb.Side.SELL, price=10000, qty=10)
    assert not book.has_order(a.order_id)
    assert book.has_order(b.order_id)


def test_modify_keeps_priority_when_shrinking(book):
    a = book.submit(lb.Side.BUY, price=10000, qty=50)
    b = book.submit(lb.Side.BUY, price=10000, qty=50)
    book.modify(a.order_id, 20, 10000)
    assert book.queue_ahead(a.order_id) == 0
    assert book.queue_ahead(b.order_id) == 20


def test_time_in_force():
    b = lb.OrderBook()
    b.submit(lb.Side.SELL, price=10000, qty=10)
    ioc = b.submit(lb.Side.BUY, price=10000, qty=25, tif=lb.TIF.IOC)
    assert ioc.filled == 10 and not ioc.resting

    b2 = lb.OrderBook()
    b2.submit(lb.Side.SELL, price=10000, qty=10)
    fok = b2.submit(lb.Side.BUY, price=10000, qty=25, tif=lb.TIF.FOK)
    assert not fok.accepted
    assert fok.reason == lb.RejectReason.FOK_UNFILLABLE

    b3 = lb.OrderBook()
    b3.submit(lb.Side.SELL, price=10000, qty=10)
    po = b3.submit(lb.Side.BUY, price=10000, qty=5, tif=lb.TIF.POST_ONLY)
    assert not po.accepted
    assert po.reason == lb.RejectReason.POST_ONLY_WOULD_CROSS


def test_self_trade_prevention_is_opt_in():
    cfg = lb.BookConfig()
    cfg.stp = lb.STP.CANCEL_RESTING
    b = lb.OrderBook(cfg)
    resting = b.submit(lb.Side.SELL, price=10000, qty=10, client=7)
    r = b.submit(lb.Side.BUY, price=10000, qty=10, client=7)
    assert r.filled == 0
    assert not b.has_order(resting.order_id)

    # Different participants trade normally.
    b2 = lb.OrderBook(cfg)
    b2.submit(lb.Side.SELL, price=10000, qty=10, client=7)
    assert b2.submit(lb.Side.BUY, price=10000, qty=10, client=8).filled == 10


def test_depth_snapshot(book):
    for p in range(9995, 10000):
        book.submit(lb.Side.BUY, price=p, qty=10)
    d = book.depth(lb.Side.BUY, 3)
    assert [lv.price for lv in d] == [9999, 9998, 9997]


def test_micro_state():
    b = lb.OrderBook()
    b.submit(lb.Side.BUY, price=10000, qty=900)
    b.submit(lb.Side.SELL, price=10002, qty=100)
    s = b.micro_state()
    assert s.valid
    assert s.mid == pytest.approx(10001.0)
    assert s.imbalance > 0
    # Heavy bid pulls fair value toward the offer.
    assert s.mid < s.microprice < 10002


def test_depth_and_tape_frames():
    b = lb.OrderBook()
    b.submit(lb.Side.SELL, price=10001, qty=30)
    b.submit(lb.Side.BUY, price=10001, qty=30)   # crosses and prints
    b.submit(lb.Side.BUY, price=9999, qty=40)    # leaves something resting
    b.submit(lb.Side.SELL, price=10003, qty=25)
    df = lb.depth_frame(b)
    tape = lb.tape_frame(b)
    assert len(tape) == 1
    assert tape.iloc[0]["qty"] == 30
    assert set(df.columns) >= {"side", "price", "qty", "orders"}


# ---------------------------------------------------------------------------
# Simulation and backtesting
# ---------------------------------------------------------------------------
def test_simulate_book_produces_a_well_formed_market():
    book, gen = lb.simulate_book(events=50_000, seed=3)
    ok, err = book.check_invariants()
    assert ok, err
    assert book.top.two_sided
    assert book.best_bid < book.best_ask
    assert 0 < book.top.spread < 20


def test_simulate_book_micro_frame():
    book, gen, df = lb.simulate_book(events=40_000, seed=5, record_every=500)
    assert len(df) > 50
    assert (df.spread > 0).all()
    assert (df.bid < df.ask).all()
    assert df.imbalance.between(-1, 1).all()


def test_market_maker_runs_and_controls_inventory():
    mm = lb.mm_config(quote_size=5, max_position=20, hard_position=35)
    r = lb.run_market_maker(mm=mm, duration_sec=60.0, seed=11)
    assert r.fills > 0
    assert r.volume > 0
    assert abs(r.max_abs_position) <= 35 + 3 * 5
    assert r.maker_fills / r.fills > 0.9
    assert len(r.equity_curve) == len(r.position_series) == len(r.mid_series)
    assert isinstance(r.equity_curve, np.ndarray)


def test_backtest_is_deterministic():
    a = lb.run_market_maker(duration_sec=30.0, seed=17)
    b = lb.run_market_maker(duration_sec=30.0, seed=17)
    assert a.net_pnl_ticks == b.net_pnl_ticks
    assert a.fills == b.fills
    np.testing.assert_array_equal(a.equity_curve, b.equity_curve)

    c = lb.run_market_maker(duration_sec=30.0, seed=18)
    assert a.net_pnl_ticks != c.net_pnl_ticks


def test_maker_earns_spread_and_pays_adverse_selection():
    r = lb.run_market_maker(duration_sec=120.0, seed=21)
    assert r.spread_capture_ticks > 0, "a passive quote must be paid to provide liquidity"
    assert r.adverse_drift_ticks < 0, "and must give some of it back to informed flow"


def test_more_informed_flow_erodes_the_edge_per_lot():
    """The central economic claim the simulator is supposed to reproduce."""
    def edge(jump_ticks):
        rs = [lb.run_market_maker(duration_sec=120.0, seed=s,
                                  informed_jump_ticks=jump_ticks, informed_jump_rate=0.5)
              for s in range(6)]
        return np.mean([r.net_pnl_ticks / max(r.volume, 1) for r in rs])

    quiet = edge(0.0)
    newsy = edge(8.0)
    assert quiet > newsy, f"edge should fall with more information: {quiet=} {newsy=}"


def test_twap_pays_to_cross():
    res, mx = lb.run_twap(parent_qty=800, slices=20, duration_sec=90.0, seed=31)
    assert mx["executed"] > 0
    assert res.taker_fills > 0
    assert res.maker_fills == 0
    assert mx["arrival_mid"] > 0


def test_seed_sweep_returns_a_frame():
    df = lb.seed_sweep(range(5), duration_sec=30.0)
    assert len(df) == 5
    assert set(df.columns) >= {"seed", "net_pnl_ticks", "volume", "adverse_drift_ticks"}


def test_python_strategy_callbacks_fire():
    seen = {"book": 0, "fills": 0, "start": 0}

    def on_start(ctx):
        seen["start"] += 1
        ctx.set_timer(ctx.now + 1_000_000)

    def on_book(ctx):
        seen["book"] += 1

    def on_fill(ctx, fill):
        seen["fills"] += 1

    cfg = lb.backtest_config(duration_sec=2.0, seed=1)
    lb.run_python_strategy(cfg, "probe", on_book, on_fill, None, on_start)
    assert seen["start"] == 1
    assert seen["book"] > 100


def test_latency_histogram():
    h = lb.LatencyHistogram()
    for v in range(1000):
        h.record(v)
    assert h.count == 1000
    assert 400 <= h.percentile(0.5) <= 600
    assert h.percentile(0.99) >= h.percentile(0.5)
    assert h.max == 999


def test_ofi_sign():
    ofi = lb.OFICalculator()
    b = lb.OrderBook()
    b.submit(lb.Side.BUY, price=10000, qty=10)
    b.submit(lb.Side.SELL, price=10001, qty=10)
    ofi.update(b.top)
    b.submit(lb.Side.BUY, price=10000, qty=5)      # bid queue grows
    assert ofi.update(b.top) > 0
    b.submit(lb.Side.SELL, price=10001, qty=5)     # ask queue grows
    assert ofi.update(b.top) < 0

"""lobkit -- Python front end for the C++ limit order book and matching engine.

The C++ core does the work; this package is for driving scenarios, pulling
results out as arrays, and plotting them.

    >>> import lobkit as lb
    >>> book = lb.OrderBook()
    >>> book.submit(lb.Side.BUY, price=10000, qty=50)
    >>> book.submit(lb.Side.SELL, price=10001, qty=30)
    >>> book.top
    <TopOfBook 50 @ 10000 | 10001 x 30>

A backtest stays inside C++ for its whole run, so a ten-minute simulation
comes back in milliseconds:

    >>> res = lb.run_market_maker(lb.mm_config(quote_size=5, max_position=40),
    ...                           duration_sec=120, seed=1)
    >>> res.net_pnl_ticks
"""

from __future__ import annotations

from ._lobcore import (  # noqa: F401
    BacktestConfig,
    BacktestResult,
    BookConfig,
    EventType,
    ExecReport,
    FeeModel,
    Fill,
    FlowEvent,
    FlowModel,
    HawkesConfig,
    HawkesFlowGenerator,
    InformedConfig,
    LatencyHistogram,
    Level,
    MMConfig,
    MicroState,
    OFICalculator,
    OrdType,
    OrderBook,
    Portfolio,
    RejectReason,
    RollingStats,
    STP,
    Side,
    StrategyContext,
    SubmitResult,
    TIF,
    TWAPConfig,
    TopOfBook,
    Trade,
    ZIConfig,
    ZIFlowGenerator,
    compute_micro_state,
    run_python_strategy,
    __version__,
)
from ._lobcore import run_market_maker as _run_market_maker
from ._lobcore import run_twap as _run_twap

from .sim import (  # noqa: F401
    backtest_config,
    depth_frame,
    mm_config,
    run_market_maker,
    run_twap,
    seed_sweep,
    simulate_book,
    tape_frame,
)

__all__ = [
    "OrderBook", "BookConfig", "Side", "OrdType", "TIF", "STP", "RejectReason",
    "EventType", "SubmitResult", "ExecReport", "Trade", "TopOfBook", "Level",
    "MicroState", "OFICalculator", "RollingStats", "compute_micro_state",
    "ZIConfig", "ZIFlowGenerator", "HawkesConfig", "HawkesFlowGenerator",
    "InformedConfig", "FlowEvent", "FlowModel", "LatencyHistogram",
    "BacktestConfig", "BacktestResult", "FeeModel", "Fill", "Portfolio",
    "MMConfig", "TWAPConfig", "StrategyContext", "run_python_strategy",
    "run_market_maker", "run_twap", "backtest_config", "mm_config",
    "simulate_book", "depth_frame", "tape_frame", "seed_sweep",
    "__version__",
]

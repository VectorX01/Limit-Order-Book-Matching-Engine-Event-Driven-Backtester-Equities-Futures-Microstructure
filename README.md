# Limit Order Book, Matching Engine and Event-Driven Backtester

A single-instrument limit order book with strict price-time priority matching,
a microstructure analytics layer, and an event-driven backtester driven by
synthetic order flow. C++20 core, Python bindings through pybind11.

Sustained **6.0M events/second single-threaded** on realistic mixed flow with
market data published, and **18.5M** on add/cancel churn, at **51–183 ns per
operation** depending on the mix, on an Apple M4. Correctness is held down by
100 tests including a differential test against a deliberately naive reference
book and randomised property tests that check whole-book invariants after every
operation.

---

## What is actually here

| | |
|---|---|
| **Matching engine** | price-time priority, limit/market/cancel/modify, GTC / IOC / FOK / post-only, four self-trade-prevention policies, market-order price protection |
| **Data structures** | intrusive FIFO queues per price level, three-level hierarchical bitmap for O(1) best bid/ask, flat open-addressing order index, slab-allocated orders |
| **Market data** | private execution reports, public trade tape, L1/L2 depth, exact queue position |
| **Analytics** | microprice, queue and depth imbalance, order flow imbalance (Cont–Kukanov–Stoikov), realized volatility, trade-flow imbalance |
| **Flow models** | zero-intelligence (Smith–Farmer), bivariate Hawkes for clustered aggressive arrivals, informed traders trading a jump-diffusion latent price |
| **Backtester** | one simulated clock merging market flow, delayed strategy orders and timers; wire-latency modelling; maker/taker fees; mark-to-market P&L |
| **Strategies** | Avellaneda–Stoikov market maker with inventory skew and hard risk limits; TWAP execution measured by implementation shortfall |
| **Replay** | native CSV and LOBSTER message format |

---

## Quick start

```bash
scripts/build.sh Release      # configure + build (fetches googletest & benchmark)
scripts/run_tests.sh          # 98 C++ tests + 22 Python tests
scripts/run_benchmarks.sh     # throughput and latency, writes results/
scripts/run_backtest.sh       # strategy results + figures
```

```python
import lobkit as lb

book = lb.OrderBook()
book.submit(lb.Side.BUY,  price=10000, qty=50)
book.submit(lb.Side.SELL, price=10001, qty=30)
book.top                      # <TopOfBook 50 @ 10000 | 10001 x 30>

r = book.submit(lb.Side.BUY, price=10001, qty=40)
r.filled, r.avg_fill_price    # (30, 10001.0)

# A 5-minute simulated session runs entirely in C++ and returns in ~40 ms.
res = lb.run_market_maker(lb.mm_config(quote_size=5, max_position=40),
                          duration_sec=300, seed=7)
res.net_pnl_ticks, res.spread_capture_ticks, res.adverse_drift_ticks
```

---

## Design

### Why the book is laid out this way

Prices are integer ticks, never floats. Floating point makes matching
non-deterministic across compilers and breaks exact price equality, and a
backtest you cannot reproduce bit-for-bit is not evidence of anything.

The book is a **flat array of price levels indexed by tick**, shared between
both sides — legal because a matched book is always uncrossed, so no tick is
ever simultaneously a resting bid and a resting ask. Each level is an
**intrusive doubly-linked FIFO** of orders, so a cancel is a pointer splice
with no container lookup and no allocation. Orders live in a **slab pool** and
are referenced by 32-bit indices rather than pointers, which halves the link
size and survives reallocation.

Finding the best bid or ask when a level empties is the operation that decides
whether a book is fast. A `std::map` costs `O(log n)` and a tree rebalance on
every level that empties; a linear scan over the price array degrades badly
when the book is sparse. Instead there is a **three-level hierarchical bitmap**
over the 262,144-tick price space:

```
L2   1 word    ─┐
L1   64 words  ─┤  bit set  ⇒  the word below it is non-zero
L0   4096 words ┘
                    slot = price − min_price
```

`find_max` is three `countl_zero` instructions. Set and clear touch at most
three words. The whole index is 33 KB per side, so both sides sit in L2 cache.

| operation | cost |
|---|---|
| add resting order | O(1) |
| cancel | O(1) |
| modify (quantity down, same price) | O(1), queue priority preserved |
| modify (price change or size up) | O(1), re-queued at the back |
| match | O(k) in orders actually consumed |
| best bid / ask | O(1) |

### Matching rules

Price priority first, then strict FIFO within a level. Trades print at the
**resting order's** price — the passive side sets the price and the aggressor
keeps any improvement. Every accepted event gets a monotone engine sequence
number, so equal timestamps still have a total order and replays are
byte-identical.

Modify follows exchange convention: reducing quantity at the same price keeps
your place in the queue; changing price, or increasing size, sends you to the
back and may cross the spread.

Market orders are **price-protected** — converted to a marketable limit a
configurable number of ticks beyond the touch. Without this one oversized
order sweeps the entire book and relocates the market, which is why every real
venue does it (CME protection points, Nasdaq market-order collars).

---

## Performance

Apple M4, 10 cores, macOS 26.5, Apple clang 17, `-O2 -mcpu=native`, single
thread. Reproduce with `scripts/run_benchmarks.sh`.

| scenario | events/sec | mean ns/event | p50 | p99 | p99.9 |
|---|---|---|---|---|---|
| `add_limit` — passive adds, never crossing | 5.47 M | 183 | 182 | 266 | 1,551 |
| `add_cancel_churn` — 50/50 add and cancel | **18.46 M** | 54 | 51 | 112 | 503 |
| `match_sweep` — alternating crossing IOC and passive add | 13.56 M | 73 | 70 | 155 | 751 |
| `realistic_zi_flow` — mixed flow, market data published | **5.99 M** | 173 | 160 | 339 | 1,423 |

Median of 7 runs. Observed spread across those runs: `add_cancel_churn`
17.2–19.1M, `match_sweep` 13.4–14.0M, `realistic_zi_flow` 5.6–6.1M — all tight.
`add_limit` is the noisy one at 5.3–7.5M, and for a legible reason: adding two
million orders without ever removing one grows the working set to roughly
200 MB, so that scenario is bound by memory bandwidth and page faults rather
than by the engine. It is a real number, just not a measurement of matching.

**Quote the 6.0M figure.** It is the only scenario that runs a realistic mix of
adds, cancels and marketable orders *with the execution-report and trade feeds
switched on* — a real engine cannot skip publishing market data. The other
three isolate individual code paths and are correspondingly flattering.

One measurement worth recording, because it is the reason this table reports
medians and ranges rather than a single run. An earlier draft quoted
`add_limit` at 12.0M/s, taken from one pass. Repeated on an idle machine it
lands between 5.3M and 7.5M and never reaches 12M again. The other three
scenarios reproduced within a few percent across every run, before and after.

The likely cause is allocator and page-fault state — that scenario is the one
that grows a ~200 MB working set — but the honest position is that a single
pass of it is not evidence, so it is quoted as a median of seven with its range
stated. The three scenarios that *are* stable are the ones worth reading, and
the headline number comes from the most stable of them.

### How the latency numbers were measured, and why they are not 12 ns

This machine's monotonic clock ticks at **41 ns** (the 24 MHz Apple Silicon
timebase, measured by the harness itself and printed in its output). A single
book operation is *faster than one clock tick*, so per-operation timing cannot
resolve the median — it can only ever report 0 or 1 ticks. Any project claiming
a sub-20 ns p50 from `steady_clock` on this hardware is reporting quantisation
noise.

So three separate measurements are taken, each answering a different question:

- **throughput** — one clock read for the whole batch, then divide. The only
  trustworthy mean cost per operation.
- **p50 / p99** — blocks of 64 operations timed together and divided by 64,
  giving an effective resolution of ~0.65 ns. A real median, without the
  stopwatch costing more than the thing being timed.
- **p99.9 / max** — per-operation timing. Useless below ~41 ns, but these tail
  events are much longer than a clock tick and are genuinely resolved. This is
  where hash-table growth and page faults show up; the `max` column is
  dominated by exactly that.

`scripts/run_benchmarks.sh` runs the whole suite twice and reports both passes,
because the first pass on a laptop warms caches and pulls the CPU out of a
low-power state. Quoting only the better run is how benchmark numbers stop
being reproducible.

Google Benchmark micro-benchmarks (`build/lob_gbench`) isolate individual
operations and show how cost scales with book size — best-price lookup is
0.57–0.64 ns and flat in the number of occupied levels, which is the point of
the bitmap.

---

## Correctness

100 C++ tests and 22 Python tests. `scripts/run_tests.sh` runs everything.

The interesting ones are not the example-based tests:

**Differential testing against a naive reference.** A second order book built
from `std::map` + `std::list`, slow and allocation-happy but obviously correct
by inspection, is driven with the same 40,000-operation random stream. Every
trade must match — same price, same size, **same maker order id**, same order.
That last field is what catches queue-priority inversions, which are the bug
class that actually matters and which aggregate checks miss entirely.

**Whole-book invariants after every operation.** `check_invariants()` verifies
that every bitmap bit corresponds to a non-empty level, that each level's
cached quantity equals the sum of its orders, that FIFO links are consistent in
both directions, that the id index and the slab pool agree on how many orders
exist, that the book is not crossed, and that the cached top-of-book is not
stale. A 60,000-step randomised stream of adds, cancels, modifies, IOCs and
market orders checks all of it continuously.

**Quantity conservation.** Everything submitted ends up resting, traded, or
explicitly cancelled. Nothing evaporates, and the two sides of every trade
agree.

**Determinism.** The same input stream produces a byte-identical trade log.

**Price-time priority, directly.** Orders are placed with a known arrival
order, an aggressor sweeps, and the makers it hits must be exactly the
best-priced first and earliest-arrived within a price.

**No look-ahead.** A strategy that submits an order and immediately inspects
the book must not see it. And increasing the strategy's latency must not
improve its P&L — if it does, information is leaking backwards through the
event queue.

Three real bugs were found this way and are fixed:

- Self-trade prevention in cancel-taker mode zeroed the aggressor's remaining
  quantity, which made `filled = qty - leaves` report the entire order as
  executed when in fact nothing had traded.
- The zero-intelligence generator used a single participant id, so every
  aggressive order collided with its own resting liquidity and self-trade
  prevention cancelled the whole far side of the book.
- The fill-or-kill pre-check ignored how self-trade prevention changes what
  liquidity is *reachable*. Under cancel-taker the first own resting order
  kills the rest of the aggressor, so nothing behind it can be taken — the
  check counted it anyway, letting a FOK partially fill and then die, which is
  precisely what all-or-nothing forbids.

All tests also pass under UndefinedBehaviorSanitizer (`scripts/build.sh` with
`-DLOB_UBSAN=ON`) and in a Debug build with internal assertions enabled.
AddressSanitizer is wired up as `-DLOB_ASAN=ON` but its runtime hangs inside
its own initialiser on macOS 26 — before `main()` is reached — so it is only
usable on Linux.

---

## The simulated market

A backtest is only as honest as the market it runs against, so the flow model
gets as much attention as the engine.

**Zero-intelligence flow** (Smith, Farmer, Gillemot & Krishnamurthy 2003):
Poisson limit orders at a geometric offset from the mid, Poisson market orders,
and cancellations at a rate proportional to the resting population. It
reproduces the qualitative facts a book should have — a hump-shaped depth
profile, a mean-reverting spread, a diffusive mid — with nobody being clever.

**Hawkes flow** for the aggressive side: a bivariate self- and cross-exciting
process simulated by Ogata thinning, with the intensity kept in closed form
through the exponential kernel's recursion so each draw is O(1). Its
unconditional rate is calibrated to match the Poisson model's, so the two
differ only in how the volume is *clustered* — which is the comparison worth
making. Its branching ratio is 0.45; the tests check that arrivals are
genuinely over-dispersed relative to Poisson.

**Informed flow**, which is the part that matters. A latent efficient price
follows a jump-diffusion nobody in the book can see; informed traders arrive as
a Poisson process and, when it has drifted far enough from the visible mid,
send **marketable limits priced at their own valuation** — taking everything
mispriced in their favour and stopping exactly there.

Getting this right took several iterations, and the failures were instructive:

- With market orders instead of limits, informed traders swept *past* the
  efficient price, the mid overshot, the next trader pushed it back, and the
  simulation produced a high-frequency oscillation that looked like volatility
  but was a modelling artefact.
- With new limit orders anchored to the *opposite* touch (the textbook ZI
  rule), any aggressive buy was immediately undone — fresh asks were quoted
  relative to a bid that never moved, so every trade was purely transient, the
  price had no permanent impact, and a market maker was paid to absorb noise
  while never suffering adverse selection. Anchoring placement to the mid fixes
  it.
- Without jumps, information arrives in infinitesimal slices that the book
  absorbs harmlessly and no maker is ever picked off.

---

## Strategy results

40 independent 5-minute sessions, 250 µs strategy-to-exchange latency, 2.0 bps
taker fee and 0.5 bps maker rebate. Reproduce with `scripts/run_backtest.sh`.

| | |
|---|---|
| mean net P&L per session | **4,442 ticks** (stderr 89) |
| volume | 5,387 lots |
| gross spread capture | **+1.176 ticks/lot** |
| 1-second adverse drift | **−0.793 ticks/lot** |
| mean peak inventory | 25.9 lots (limits: 40 soft, 70 hard) |
| maker fill fraction | > 99% |

Adverse selection eats **67% of the gross spread**, which is the right order of
magnitude for a real market-making business.

That decomposition is the number worth reporting, not the P&L. Reporting only
the total mark-out hides the interesting half: a passive strategy quotes away
from the mid, so its mark-out is positive by construction and tells you nothing
about whether it is being picked off. Splitting it into what you are paid up
front and what you give back over the next second does.

![adverse selection](results/adverse_selection.png)

Sweeping the size of jumps in the latent efficient price traces the boundary of
the business. Gross spread capture is flat at ~1.2 ticks/lot; adverse drift
grows from −0.47 to −3.05; net edge per lot falls from +1.14 to −1.31 and
crosses zero at a jump size of about 6 ticks. That is the Glosten–Milgrom
result reproduced from the mechanics: **the spread a maker must quote is set by
the probability that the counterparty knows something.**

### Caveats stated up front

**No annualized Sharpe is reported**, and the tooling deliberately refuses to
headline one. Scaling a 5-minute sample to a year multiplies the estimate by
√(5.9 million minutes / 5 minutes) ≈ 1,100 — and multiplies the sampling error
by the same factor. The runner prints what the naive number *would* be,
labelled as not a result, alongside the session-level Sharpe and the
across-seed t-statistic, which are statements the data can actually support.

**The P&L is an upper bound.** The simulated market has one strategic agent in
it. Real venues have many market makers competing for the same queue positions,
and that competition is what compresses the spread to where marginal profit is
near zero. The across-seed t-statistic is large not because the edge is large
but because the simulated environment is stationary and free of competitors.

**The tick regime matters.** These parameters produce a large-tick market —
spread locked at 1–2 ticks with deep queues, like a large-tick US equity. In
that regime queue position dominates, which is why the book exposes exact
`queue_ahead()`. A small-tick instrument would give quite different results.

### Latency sensitivity

![latency sensitivity](results/latency_sensitivity.png)

A market maker's edge should be a decreasing function of how fast it can pull a
quote; if a backtest does not show that, its latency model is decorative. Over
16 seeds per point, mean P&L falls from 2,831 ticks at 50 µs to 1,205 at
100 ms, and 1-second adverse drift worsens monotonically from −0.76 to −0.98
ticks/lot. The mechanism is visible in the second panel: slower quotes are
staler, and stale quotes are what informed flow picks off.

### TWAP execution

A 1,500-lot parent sliced 30 ways with marketable IOC children pays a positive
implementation shortfall against the arrival mid — roughly half the quoted
spread plus impact, which is what crossing should cost. It exists mainly to
exercise the aggressive path and to put an honest number on the cost of taking
liquidity.

---

## Further reading

`docs/DESIGN.md` covers the data-structure trade-offs in detail, the exact
matching semantics for each time-in-force, and a frank account of the three
ways the flow model was wrong before it was right — each of which produced a
plausible-looking but meaningless market-making result.

## Layout

```
cpp/include/lob/    bitmap_index.hpp   three-level O(1) best-price index
                    order.hpp          cache-line order + slab pool
                    order_map.hpp      flat open-addressing id index
                    order_book.hpp     the matching engine
                    analytics.hpp      microprice, imbalance, OFI
                    generators.hpp     ZI / Hawkes / informed flow
                    backtest.hpp       event loop, portfolio, strategies
                    latency.hpp        log-linear latency histogram
cpp/tests/          100 unit, property and differential tests
cpp/bench/          Google Benchmark micro-benchmarks
cpp/apps/           bench_throughput, run_backtest, replay
python/             pybind11 bindings + lobkit package + tests
scripts/            build, test, benchmark, figures
```

## Replaying real data

The replay tool reads its own native CSV and the LOBSTER message format:

```bash
build/lob_replay --generate 500000 --in data/synthetic_flow.csv   # make data
build/lob_replay --in data/synthetic_flow.csv                     # replay it
build/lob_replay --in AAPL_message_1.csv --format lobster --tick-divisor 100
```

LOBSTER executions are replayed as *aggressive orders* so the engine does the
matching itself rather than being told the answer — which is the entire point
of replaying through a real book. `--micro-out` writes a microstructure time
series (mid, microprice, spread, imbalance, OFI) for analysis.

## Requirements

C++20 (clang 15+ / gcc 12+), CMake 3.20+. googletest and Google Benchmark are
fetched automatically. Python bindings need pybind11, NumPy and pandas
(`pip install -r requirements.txt`).

## References

- Smith, Farmer, Gillemot & Krishnamurthy (2003), *Statistical theory of the continuous double auction*
- Cont, Kukanov & Stoikov (2014), *The price impact of order book events*
- Avellaneda & Stoikov (2008), *High-frequency trading in a limit order book*
- Stoikov (2018), *The micro-price*
- Bacry, Mastromatteo & Muzy (2015), *Hawkes processes in finance*
- Glosten & Milgrom (1985), *Bid, ask and transaction prices in a specialist market*

MIT licensed.

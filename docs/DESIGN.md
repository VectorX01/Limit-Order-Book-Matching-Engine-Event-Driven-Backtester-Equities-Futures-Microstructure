# Design notes

Detail that would clutter the README: why particular structures were chosen,
what the alternatives cost, and where the remaining sharp edges are.

## 1. Integer prices

Every price in the engine is an `int32` tick. Nothing in the matching path
touches a float.

Two reasons. First, exact equality: matching is built on "is this resting price
at or better than the aggressor's limit", and that comparison has to be exact
and transitive. Second, reproducibility: floating-point contraction and
reassociation differ between compilers, optimisation levels and architectures,
so a float-priced engine can produce different fills on different machines from
identical input. A backtest you cannot reproduce bit-for-bit is not evidence.

Quantities are `int64` lots. Notional accumulates as `int64` ticks×lots. The
only doubles in the system are in the analytics and P&L layers, where they
cannot affect which orders match.

## 2. Price levels: flat array, both sides sharing it

`std::vector<PriceLevel>` indexed by `price - min_price`, covering 262,144
ticks — one array, used by both sides.

Sharing is safe because a *matched* book is always uncrossed: after `submit()`
returns, no tick has both a resting bid and a resting ask. The invariant check
asserts this directly. Sharing halves the memory (6.3 MB instead of 12.6 MB)
and, more usefully, keeps the levels around the touch — the only ones anybody
touches — in the same few cache lines for both sides.

The cost is that the price band is bounded and its size is fixed at compile
time. For a single instrument that is the right trade: a $100 stock on a
1-cent tick uses 10,000 of the available 262,144 slots. An instrument that
needs a wider band, or a multi-asset engine, would want a rebased or sharded
index. The band is checked on every order and violations are rejected with
`PriceOutOfBand` rather than being allowed to corrupt memory.

## 3. Best-price lookup: the hierarchical bitmap

This is the operation that separates a fast book from a slow one, because it
runs every time a level empties — which, at real cancel-to-trade ratios, is
constantly.

The options:

| approach | best bid/ask | cancel emptying a level | notes |
|---|---|---|---|
| `std::map<Price, Level>` | O(log n) | O(log n) + rebalance | a node allocation per new level |
| sorted vector of levels | O(1) | O(n) shift | fine until the book is deep |
| linear scan of the price array | O(band) | O(1) | degrades badly on a sparse book |
| **hierarchical bitmap** | **O(1)** | **O(1)** | 33 KB per side |

The bitmap is three levels of 64-bit words: 4096 words at L0 (one bit per
tick), 64 at L1 (one bit per L0 word), and a single L2 word. A set bit at a
level means the word below it is non-zero. `find_max` is three `countl_zero`
instructions; `set`/`clear` touch at most three words and short-circuit when a
summary does not change.

Measured: **0.57–0.64 ns for `find_max`, flat in the number of occupied
levels** from 1 to 83,000. That flatness is the whole point.

`prev_below` / `next_above` walk the book for depth snapshots. They use the
summaries to skip empty regions, so they are effectively constant time on the
dense region near the touch where snapshots are actually taken.

The bitmap is verified by a differential test against `std::set` over 200,000
randomised operations, comparing `find_min`, `find_max`, and both navigation
directions against `lower_bound`/`upper_bound`. Three levels of bit twiddling
is not something to trust by inspection.

## 4. Orders: slab pool and intrusive links

`Order` is exactly 64 bytes — one cache line, asserted at compile time — and
carries its own `next`/`prev` links. Orders are handed out from a slab with an
intrusive free list, so the hot path never calls the allocator, and a cancel is
a pointer splice rather than a container erase.

Links are 32-bit indices into the pool, not pointers. Half the size, and they
stay valid when the pool's backing vector reallocates.

## 5. Order index: flat open addressing

`OrderId -> OrderRef` through a flat table with linear probing, Fibonacci
hashing, and **backward-shift deletion** rather than tombstones.

Tombstones are the wrong choice here specifically because of the workload: an
order book sees enormous add/cancel churn, so a tombstoned table degrades
continuously and needs periodic rehashing. Backward-shift keeps probe
sequences tight indefinitely.

`std::unordered_map` would cost a pointer chase per lookup plus a node
allocation per insert. This is one cache miss on a hit.

The table is pre-sized through `BookConfig::map_reserve`. Growth rehashes
everything, and that shows up clearly as the `max` column in the latency
table — an honest artefact worth leaving visible rather than tuning away.

`clear()` is `O(capacity)` because a flat table cannot know which slots are
live. This was originally the single most expensive operation in the engine:
`OrderBook::clear()` also memset the entire 6.3 MB level array, so resets cost
milliseconds and dominated one benchmark by a factor of 200. `clear()` now
walks the bitmaps and resets only occupied levels.

## 6. Matching

```
while the aggressor has quantity left:
    take the best contra level                      -- O(1), bitmap
    stop if it is worse than the aggressor's limit  -- price priority
    walk its FIFO from the head                     -- time priority
        apply self-trade prevention
        trade min(leaves, maker.qty_open) at the MAKER's price
        unlink and recycle the maker if it is filled
```

Trades print at the resting order's price: the passive side sets the price and
the aggressor keeps any improvement. That is standard and it is also what makes
the maker's spread capture well defined.

Every accepted event increments a monotone sequence number, so orders with
identical timestamps still have a total order and replays are byte-identical.

### Time in force

- **GTC** rests.
- **IOC** matches, then the remainder is cancelled rather than resting.
- **FOK** is checked *before* any mutation by `available_against()`, which
  walks the reachable liquidity read-only. The policy changes what is
  reachable, and this is subtle: under `CancelResting` your own resting orders
  are pulled aside and simply do not count, but under `CancelTaker` the first
  own order you meet kills the rest of your order, so nothing behind it is
  reachable and the scan must stop there. Getting that wrong lets a FOK
  partially fill and then die, which is exactly what all-or-nothing forbids.
- **PostOnly** is rejected if it would cross, checked against cached
  top-of-book before anything is touched.

### Modify

Exchange convention: reducing quantity at the same price is applied in place
and keeps queue position; changing price or increasing quantity is a genuine
cancel/replace that goes to the back of the new queue and may cross. The
replacement keeps the original order id and the terminal acknowledgement is
relabelled `Replaced`, so downstream consumers see one amend rather than a
cancel followed by an unrelated new order.

### Market-order price protection

A market order is converted to a marketable limit a configurable number of
ticks beyond the touch (default 5). Every major venue does this — CME calls
them protection points, Nasdaq uses market-order collars.

This was not a design flourish; it was a bug fix. Without it a single oversized
market order sweeps every resting level, and in the simulation the touch would
jump to a stale price hundreds of ticks away, producing a 200-tick spread and
nonsense P&L.

## 7. The backtester

One priority queue merges four time sources onto a single simulated clock:
market flow, the strategy's delayed order requests, strategy timers, and the
equity-sampling grid. Ties break deterministically.

**Latency is the point.** A strategy request is stamped with
`now + order_latency_ns` and only reaches the book then. A strategy cannot
react to a print at zero cost, which is where most naive backtests manufacture
their alpha. Two tests guard this: an order submitted at *t* must not be
visible in the book at *t*, and increasing latency must not increase P&L.

**P&L is cash plus mark-to-market**, not average cost. Average-cost accounting
is ambiguous when a position flips sign intraday; cash accounting is not. Fees
are basis points of notional, signed so a maker rebate is negative.

**Mark-out is decomposed**, and this matters more than it sounds:

```
spread capture = mid(t) - fill_price,  signed by side
adverse drift  = mid(t+h) - mid(t),    signed by side
```

Reporting only their sum is close to useless. A passive strategy quotes away
from the mid, so its total mark-out is positive by construction whether or not
it is being picked off. Splitting it separates what you were paid up front from
what you gave back.

The pre-trade mid is used, not the post-trade one. By the time a fill is
dispatched the aggressor has already moved the book, so measuring against the
post-trade mid books part of your own spread capture as if it were adverse
selection — a mistake that made adverse selection look 2× worse than it was.

## 8. Flow models, and three ways they went wrong

The engine is easy to be confident about; the market it runs against is not.
These are the failures worth recording, because each looked plausible.

**Single participant id.** The zero-intelligence generator initially used one
client id for all its orders. With self-trade prevention on, every aggressive
order collided with its own resting liquidity and cancelled the entire far side
of the book. The book emptied, the price drifted 1,000 ticks, and the spread
blew out to 200 ticks. Fixed by spreading the noise flow across 64
participants — which is also just more realistic.

**Additive aggressive models.** Hawkes flow was added *on top of* the ZI market
orders rather than replacing them, so total take rate outran passive supply and
the book was swept clean. The two arrival models are now alternatives, with the
Hawkes baseline calibrated so its unconditional rate matches the Poisson
model's. They then differ only in clustering, which is the comparison worth
making.

**Placement anchored to the opposite touch.** The textbook ZI rule places a new
buy relative to the best *ask*. Under that rule an aggressive buy that lifts
the offer is immediately undone — fresh asks are quoted against a bid that
never moved — so trades have no permanent price impact at all. A market maker
in that world is paid to absorb noise and is *never* adversely selected; it
posted a positive mark-out and an absurd Sharpe. Anchoring placement to the mid
lets the book follow a genuine move.

**Informed traders needed to be priced, not sized.** As unbounded market
orders they swept past the efficient price, the mid overshot, the next informed
trader pushed it back, and the result was a high-frequency oscillation that
looked like volatility but was pure artefact. Sending marketable limits priced
at the trader's own valuation fixes it: they take everything mispriced in their
favour and stop exactly there. Size scales with the perceived edge, which is
safe precisely *because* the limit price bounds it.

**Diffusion alone is not information.** With a purely diffusive latent price,
information arrives in infinitesimal slices the book absorbs harmlessly and no
maker is ever picked off. Adding Poisson jumps — news — is what creates real
adverse selection, and the jump size is the knob that traces the boundary of
the market-making business.

## 9. Known limitations

- **One instrument, one thread.** No cross-product risk, no matching across
  venues, no concurrency. Adding a second book is easy; sharing an order index
  across books is not.
- **No hidden liquidity.** No iceberg orders, no reserve quantity, no
  mid-point pegs. LOBSTER type-5 hidden executions are replayed as ordinary
  aggressive orders, which is an approximation.
- **No auctions.** Continuous trading only: no opening or closing cross, no
  halts, no limit-up/limit-down bands beyond the market-order collar.
- **The strategy is the only strategic agent.** Real venues have competing
  market makers fighting for the same queue positions, and that competition is
  what drives marginal profit toward zero. Its absence is why the reported
  t-statistic is large, and it is the single biggest reason the P&L should be
  read as an upper bound.
- **Fixed price band.** 262,144 ticks, `min_price` configurable at
  construction. Instruments that move outside their band would need rebasing.
- **AddressSanitizer is unusable on macOS 26** — its runtime hangs in its own
  initialiser before `main()`. UBSan works, and both work on Linux.

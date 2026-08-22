// SPDX-License-Identifier: MIT
//
// Google Benchmark micro-benchmarks. These isolate individual operations and
// show how cost scales with book size; cpp/apps/bench_throughput.cpp is the
// end-to-end capacity number.

#include <benchmark/benchmark.h>

#include <random>
#include <vector>

#include "lob/analytics.hpp"
#include "lob/bitmap_index.hpp"
#include "lob/generators.hpp"
#include "lob/order_book.hpp"

using namespace lob;

// ---------------------------------------------------------------------------
// Bitmap index: the O(1) best-price lookup.
// ---------------------------------------------------------------------------
static void BM_BitmapFindMax(benchmark::State& state) {
    BitmapIndex bm;
    std::mt19937_64 rng(1);
    for (int i = 0; i < state.range(0); ++i) bm.set(rng() % BitmapIndex::kCapacity);
    for (auto _ : state) benchmark::DoNotOptimize(bm.find_max());
    state.SetLabel(std::to_string(bm.count()) + " occupied slots");
}
BENCHMARK(BM_BitmapFindMax)->Arg(1)->Arg(64)->Arg(4096)->Arg(100000);

static void BM_BitmapSetClear(benchmark::State& state) {
    BitmapIndex bm;
    std::size_t i = 0;
    for (auto _ : state) {
        const std::size_t slot = (i++ * 7919) % BitmapIndex::kCapacity;
        bm.set(slot);
        bm.clear(slot);
    }
}
BENCHMARK(BM_BitmapSetClear);

// ---------------------------------------------------------------------------
// Order book operations.
// ---------------------------------------------------------------------------
static BookConfig fast_cfg(std::size_t pool = 1u << 20) {
    BookConfig c;
    c.stp = STP::None;
    c.collect_events = false;
    c.collect_trades = false;
    c.pool_reserve = pool;
    c.map_reserve = 1u << 21;
    return c;
}

// Passive add with no crossing. Reported per operation.
static void BM_SubmitResting(benchmark::State& state) {
    const Price band = static_cast<Price>(state.range(0));
    OrderBook book(fast_cfg());
    std::mt19937_64 rng(2);
    for (auto _ : state) {
        const bool buy = rng() & 1;
        const Price px = buy ? static_cast<Price>(9000 + rng() % band)
                             : static_cast<Price>(11000 + rng() % band);
        benchmark::DoNotOptimize(book.submit(
            NewOrder{1, buy ? Side::Buy : Side::Sell, OrdType::Limit, TIF::GTC, px, 10,
                     kInvalidOrderId}));
        if (book.live_orders() > 900000) { book.clear(); }
    }
    state.SetItemsProcessed(state.iterations());
    // The book grows for the whole run, so this measures the cost of an add
    // into a large book -- roughly two cache misses, one in the order pool and
    // one in the id index. The cost at a realistic book size is lower; see
    // cpp/apps/bench_throughput.cpp.
    state.SetLabel(std::to_string(band) + "-tick band, book grows to ~1M orders");
}
BENCHMARK(BM_SubmitResting)->Arg(1)->Arg(64)->Arg(1024)->Arg(20000);

// Add + cancel as one unit of work, at a fixed resting population.
//
// Deliberately NOT using state.PauseTiming()/ResumeTiming() to isolate the
// cancel: each pause/resume pair costs on the order of a microsecond, which is
// twenty times the operation being measured. Timing the pair and halving it is
// far more accurate than timing one op through a stopwatch that costs more
// than the op does.
static void BM_AddCancelPair(benchmark::State& state) {
    const std::size_t depth = static_cast<std::size_t>(state.range(0));
    OrderBook book(fast_cfg());
    std::mt19937_64 rng(3);
    std::vector<OrderId> live;
    live.reserve(depth * 2);
    auto push = [&] {
        const bool buy = rng() & 1;
        const Price px = buy ? static_cast<Price>(9000 + rng() % 500)
                             : static_cast<Price>(11000 + rng() % 500);
        auto r = book.submit(NewOrder{1, buy ? Side::Buy : Side::Sell, OrdType::Limit,
                                      TIF::GTC, px, 10, kInvalidOrderId});
        if (r.resting) live.push_back(r.order_id);
    };
    while (live.size() < depth) push();

    for (auto _ : state) {
        push();
        const std::size_t k = rng() % live.size();
        const OrderId id = live[k];
        live[k] = live.back();
        live.pop_back();
        benchmark::DoNotOptimize(book.cancel(id));
    }
    state.SetItemsProcessed(state.iterations() * 2);   // two engine operations
    state.SetLabel(std::to_string(depth) + " resting orders; ns/iter covers add+cancel");
}
BENCHMARK(BM_AddCancelPair)->Arg(1000)->Arg(100000);

// Aggressive order sweeping a fixed number of resting orders. The book is
// rebuilt in bulk only when it runs dry, so the rebuild is amortised across
// many iterations rather than paid (through a stopwatch) on every one.
static void BM_MatchSweep(benchmark::State& state) {
    const int victims = static_cast<int>(state.range(0));
    const int refill_batches = 256;
    OrderBook book(fast_cfg());
    // Top the book up WITHOUT clearing it. book.clear() rebuilds the order
    // index, which memsets tens of megabytes; amortised over the sweeps
    // between refills that alone dominated the measurement and reported 47us
    // for a benchmark whose real cost is a few hundred nanoseconds.
    auto refill = [&] {
        for (int b = 0; b < refill_batches; ++b) {
            for (int i = 0; i < victims; ++i) {
                book.submit(NewOrder{1, Side::Sell, OrdType::Limit, TIF::GTC,
                                     static_cast<Price>(10000 + i % 16), 10,
                                     kInvalidOrderId});
            }
        }
    };
    refill();
    for (auto _ : state) {
        if (book.live_orders() < static_cast<std::size_t>(victims) * 2) refill();
        benchmark::DoNotOptimize(book.submit(
            NewOrder{2, Side::Buy, OrdType::Limit, TIF::IOC, 10100,
                     static_cast<Qty>(10 * victims), kInvalidOrderId}));
    }
    state.SetItemsProcessed(state.iterations() * victims);
    state.SetLabel(std::to_string(victims) + " resting orders consumed per sweep");
}
BENCHMARK(BM_MatchSweep)->Arg(1)->Arg(8)->Arg(64)->Arg(512);

// Top-of-book read: what a strategy hits on every market data update.
static void BM_TopOfBook(benchmark::State& state) {
    OrderBook book(fast_cfg(1u << 16));
    ZIFlowGenerator gen(ZIConfig{});
    gen.seed_book(book);
    for (auto _ : state) benchmark::DoNotOptimize(book.top());
}
BENCHMARK(BM_TopOfBook);

static void BM_DepthSnapshot(benchmark::State& state) {
    OrderBook book(fast_cfg(1u << 16));
    ZIFlowGenerator gen(ZIConfig{});
    gen.seed_book(book);
    for (int i = 0; i < 20000; ++i) { gen.step(book); book.clear_events(); }
    const std::size_t levels = static_cast<std::size_t>(state.range(0));
    for (auto _ : state) {
        auto d = book.depth(Side::Buy, levels);
        benchmark::DoNotOptimize(d.data());
        benchmark::ClobberMemory();
    }
    state.SetLabel(std::to_string(levels) + " levels");
}
BENCHMARK(BM_DepthSnapshot)->Arg(1)->Arg(5)->Arg(20);

static void BM_MicroState(benchmark::State& state) {
    OrderBook book(fast_cfg(1u << 16));
    ZIFlowGenerator gen(ZIConfig{});
    gen.seed_book(book);
    for (int i = 0; i < 20000; ++i) { gen.step(book); book.clear_events(); }
    for (auto _ : state) benchmark::DoNotOptimize(compute_micro_state(book, 5));
}
BENCHMARK(BM_MicroState);

// Realistic mixed flow, including publishing the market data feed.
static void BM_ZIFlowStep(benchmark::State& state) {
    BookConfig c;
    c.pool_reserve = 1u << 18;
    c.map_reserve = 1u << 19;
    OrderBook book(c);
    ZIFlowGenerator gen(ZIConfig{});
    gen.seed_book(book);
    book.clear_events();
    std::uint64_t i = 0;
    for (auto _ : state) {
        gen.step(book);
        if ((++i & 0xFF) == 0) book.clear_events();
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ZIFlowStep);

BENCHMARK_MAIN();

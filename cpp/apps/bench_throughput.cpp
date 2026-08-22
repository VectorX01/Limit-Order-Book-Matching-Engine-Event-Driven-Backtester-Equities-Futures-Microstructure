// SPDX-License-Identifier: MIT
//
// Throughput and latency harness for the matching engine.
//
// MEASUREMENT NOTES (read these before quoting any number)
//
//  * This machine's monotonic clock ticks at ~41.7ns (the 24MHz Apple Silicon
//    timebase). A single book operation is faster than one tick, so per-op
//    timing cannot resolve the median -- it can only report 0 or 1 ticks. Any
//    project claiming a "12ns p50" from a steady_clock read on this hardware is
//    reporting quantisation noise.
//
//    So three separate measurements are taken, each answering a different
//    question:
//
//      throughput  : timer read once for the whole batch. Divide. This is the
//                    only trustworthy mean cost per operation, and the number
//                    that matters for capacity.
//      batched p50 : time blocks of 64 operations and divide by 64. Effective
//                    resolution ~0.65ns. Gives a real median without the timer
//                    dominating the thing being timed.
//      per-op tail : timer on every operation. Useless below ~42ns, but the
//                    p99.9 and max ARE meaningful, because those events are
//                    much longer than a clock tick. This is where hash-table
//                    growth and page faults show up.
//
//  * All scenarios are single-threaded and warm the cache first.
//  * Turn the machine's turbo/thermal state into part of the report by running
//    it twice; scripts/run_benchmarks.sh does that.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "lob/generators.hpp"
#include "lob/latency.hpp"
#include "lob/order_book.hpp"

using namespace lob;

namespace {

constexpr std::uint64_t kBatch = 64;

struct ScenarioResult {
    std::string   name;
    std::string   description;
    std::uint64_t events{0};
    double        seconds{0.0};
    double        events_per_sec{0.0};
    double        ns_per_event{0.0};       // authoritative mean, from batch timing
    double        batched_p50{0.0};        // ns, batch-averaged
    double        batched_p99{0.0};
    std::uint64_t tail_p99{0}, tail_p999{0}, tail_max{0};
    std::size_t   final_orders{0};
    std::size_t   final_levels{0};
};

// ---------------------------------------------------------------------------
// Scenarios. Each owns a book plus whatever state it needs and exposes one
// step() that performs exactly one engine operation.
// ---------------------------------------------------------------------------

// Passive adds only, two disjoint price bands so nothing ever crosses.
// Best case: pool acquire, hash insert, one list splice, one bitmap set.
struct AddOnly {
    static constexpr const char* kName = "add_limit";
    static constexpr const char* kDesc = "passive limit adds, never crossing";
    OrderBook book;
    std::mt19937_64 rng{1234};

    explicit AddOnly(std::uint64_t n)
        : book(BookConfig{.stp = STP::None,
                          .collect_events = false,
                          .collect_trades = false,
                          .pool_reserve = static_cast<std::size_t>(n) + 1024,
                          .map_reserve  = next_pow2(static_cast<std::size_t>(n) * 2 + 1024)}) {}

    void step() {
        const bool buy = (rng() & 1);
        const Price px = buy ? static_cast<Price>(9000 + (rng() % 500))
                             : static_cast<Price>(11000 + (rng() % 500));
        book.submit(NewOrder{7, buy ? Side::Buy : Side::Sell, OrdType::Limit, TIF::GTC,
                             px, 10, kInvalidOrderId});
    }
    static std::size_t next_pow2(std::size_t v) {
        std::size_t p = 1; while (p < v) p <<= 1; return p;
    }
};

// 50/50 add and cancel around a steady resting population. This is what a real
// venue sees -- cancel-to-trade ratios well north of 20:1 -- and it is the
// scenario that punishes a std::map-based book, where every cancel that empties
// a level costs a tree erase and rebalance.
struct AddCancelChurn {
    static constexpr const char* kName = "add_cancel_churn";
    static constexpr const char* kDesc = "50/50 add and cancel at steady depth";
    OrderBook book;
    std::mt19937_64 rng{99};
    std::vector<OrderId> live;

    AddCancelChurn(std::uint64_t)
        : book(BookConfig{.stp = STP::None, .collect_events = false, .collect_trades = false,
                          .pool_reserve = 1u << 18, .map_reserve = 1u << 19}) {
        live.reserve(1u << 17);
        for (int i = 0; i < 20000; ++i) add();     // warm to a realistic depth
    }
    void add() {
        const bool buy = (rng() & 1);
        const Price px = buy ? static_cast<Price>(9500 + (rng() % 400))
                             : static_cast<Price>(10500 + (rng() % 400));
        auto r = book.submit(NewOrder{7, buy ? Side::Buy : Side::Sell, OrdType::Limit,
                                      TIF::GTC, px, 10, kInvalidOrderId});
        if (r.resting) live.push_back(r.order_id);
    }
    void step() {
        if ((rng() & 1) || live.empty()) { add(); return; }
        const std::size_t k = rng() % live.size();
        const OrderId id = live[k];
        live[k] = live.back();
        live.pop_back();
        book.cancel(id);
    }
};

// Aggressive flow: every step crosses the spread and consumes resting
// liquidity, then puts one passive order back so the book stays in steady
// state. Replenishing one order per step (rather than in periodic bulk
// batches) keeps the work per step uniform -- otherwise the refill batch shows
// up as a fake 20us spike in the tail and the p99.9 measures the harness
// instead of the engine.
struct AggressiveMatch {
    static constexpr const char* kName = "match_sweep";
    static constexpr const char* kDesc = "alternating crossing IOC and passive add";
    OrderBook book;
    std::mt19937_64 rng{2024};
    bool aggressive{false};

    AggressiveMatch(std::uint64_t)
        : book(BookConfig{.stp = STP::None, .collect_events = false, .collect_trades = false,
                          .pool_reserve = 1u << 18, .map_reserve = 1u << 19}) {
        for (int i = 0; i < 20; ++i) {
            for (int k = 0; k < 20; ++k) {
                book.submit(NewOrder{7, Side::Buy,  OrdType::Limit, TIF::GTC,
                                     static_cast<Price>(9990 - i), 25, kInvalidOrderId});
                book.submit(NewOrder{7, Side::Sell, OrdType::Limit, TIF::GTC,
                                     static_cast<Price>(10010 + i), 25, kInvalidOrderId});
            }
        }
    }
    // One engine operation per step, alternating take and make, so that
    // "events/sec" counts the same unit in every scenario.
    void step() {
        aggressive = !aggressive;
        const bool buy = (rng() & 1);
        if (aggressive) {
            // Sized to sweep one to three resting orders, exercising both the
            // matching loop and the level-emptying path.
            book.submit(NewOrder{8, buy ? Side::Buy : Side::Sell, OrdType::Limit, TIF::IOC,
                                 buy ? static_cast<Price>(10030) : static_cast<Price>(9970),
                                 static_cast<Qty>(10 + (rng() % 60)), kInvalidOrderId});
        } else {
            const Price px = buy ? static_cast<Price>(9990 - (rng() % 20))
                                 : static_cast<Price>(10010 + (rng() % 20));
            book.submit(NewOrder{7, buy ? Side::Buy : Side::Sell, OrdType::Limit, TIF::GTC,
                                 px, 45, kInvalidOrderId});
        }
    }
};

// The honest one: realistic mixed flow from the zero-intelligence model, with
// the private event feed and the public trade tape switched ON. This is the
// number to quote, because it includes the cost of publishing market data --
// which a real engine cannot skip.
struct RealisticFlow {
    static constexpr const char* kName = "realistic_zi_flow";
    static constexpr const char* kDesc = "mixed ZI flow, market-data publication on";
    OrderBook book;
    ZIFlowGenerator gen;
    std::uint64_t i{0};

    RealisticFlow(std::uint64_t)
        : book(BookConfig{.stp = STP::CancelResting, .collect_events = true,
                          .collect_trades = true, .pool_reserve = 1u << 18,
                          .map_reserve = 1u << 19}),
          gen(ZIConfig{}) {
        gen.seed_book(book);
        book.clear_events();
    }
    void step() {
        gen.step(book);
        // A downstream consumer drains the feed periodically; without this the
        // event vector would grow without bound and we would be benchmarking
        // realloc.
        if ((++i & 0xFF) == 0) book.clear_events();
    }
};

// ---------------------------------------------------------------------------
// Driver
// ---------------------------------------------------------------------------
template <class Scenario>
ScenarioResult run_scenario(std::uint64_t n) {
    ScenarioResult r;
    r.name = Scenario::kName;
    r.description = Scenario::kDesc;
    r.events = n;

    // -- pass 1: raw throughput, one clock read for the whole run ------------
    {
        Scenario s(n);
        for (std::uint64_t i = 0; i < 50'000 && i < n; ++i) s.step();  // warm
        Scenario s2(n);
        const std::uint64_t t0 = now_ns();
        for (std::uint64_t i = 0; i < n; ++i) s2.step();
        const std::uint64_t t1 = now_ns();
        r.seconds = static_cast<double>(t1 - t0) / 1e9;
        r.events_per_sec = static_cast<double>(n) / r.seconds;
        r.final_orders = s2.book.live_orders();
        r.final_levels = s2.book.num_price_levels(Side::Buy) +
                         s2.book.num_price_levels(Side::Sell);
    }

    // -- pass 2: batch-averaged latency, kBatch ops per clock read -----------
    {
        Scenario s(n);
        LatencyHistogram h;   // stores tenths of a ns to keep sub-ns resolution
        const std::uint64_t batches = std::max<std::uint64_t>(1, n / kBatch);
        for (std::uint64_t b = 0; b < batches; ++b) {
            const std::uint64_t t0 = now_ns();
            for (std::uint64_t k = 0; k < kBatch; ++k) s.step();
            const std::uint64_t dt = now_ns() - t0;
            h.record((dt * 10) / kBatch);
        }
        r.batched_p50 = static_cast<double>(h.percentile(0.50)) / 10.0;
        r.batched_p99 = static_cast<double>(h.percentile(0.99)) / 10.0;
        r.ns_per_event = h.mean() / 10.0;
    }

    // -- pass 3: per-op timing, for the tail only ----------------------------
    {
        Scenario s(n);
        LatencyHistogram h;
        const std::uint64_t m = std::min<std::uint64_t>(n, 1'000'000);
        for (std::uint64_t i = 0; i < m; ++i) {
            const std::uint64_t t0 = now_ns();
            s.step();
            h.record(now_ns() - t0);
        }
        r.tail_p99  = h.percentile(0.99);
        r.tail_p999 = h.percentile(0.999);
        r.tail_max  = h.max();
    }
    return r;
}

void print_header() {
    std::printf("%-20s %12s %9s %13s %11s %10s %10s %10s %10s\n",
                "scenario", "events", "seconds", "events/sec", "ns/event",
                "p50(b)ns", "p99(b)ns", "p99.9ns", "max_ns");
    std::printf("%s\n", std::string(112, '-').c_str());
}
void print_row(const ScenarioResult& r) {
    std::printf("%-20s %12llu %9.3f %13.0f %11.1f %10.1f %10.1f %10llu %10llu\n",
                r.name.c_str(), (unsigned long long)r.events, r.seconds, r.events_per_sec,
                r.ns_per_event, r.batched_p50, r.batched_p99,
                (unsigned long long)r.tail_p999, (unsigned long long)r.tail_max);
}

void write_json(const std::vector<ScenarioResult>& rs, const std::string& path,
                double clock_res_ns) {
    std::ofstream f(path);
    if (!f) { std::fprintf(stderr, "could not write %s\n", path.c_str()); return; }
    f << "{\n  \"clock_resolution_ns\": " << clock_res_ns << ",\n  \"batch_size\": " << kBatch
      << ",\n  \"scenarios\": [\n";
    for (std::size_t i = 0; i < rs.size(); ++i) {
        const auto& r = rs[i];
        f << "    {\n"
          << "      \"name\": \"" << r.name << "\",\n"
          << "      \"description\": \"" << r.description << "\",\n"
          << "      \"events\": " << r.events << ",\n"
          << "      \"seconds\": " << r.seconds << ",\n"
          << "      \"events_per_sec\": " << r.events_per_sec << ",\n"
          << "      \"ns_per_event_mean\": " << r.ns_per_event << ",\n"
          << "      \"batched_p50_ns\": " << r.batched_p50 << ",\n"
          << "      \"batched_p99_ns\": " << r.batched_p99 << ",\n"
          << "      \"tail_p99_ns\": " << r.tail_p99 << ",\n"
          << "      \"tail_p999_ns\": " << r.tail_p999 << ",\n"
          << "      \"tail_max_ns\": " << r.tail_max << ",\n"
          << "      \"final_resting_orders\": " << r.final_orders << ",\n"
          << "      \"final_price_levels\": " << r.final_levels << "\n"
          << "    }" << (i + 1 < rs.size() ? "," : "") << "\n";
    }
    f << "  ]\n}\n";
    std::printf("\nwrote %s\n", path.c_str());
}

// Smallest non-zero delta the clock can report: its true resolution.
double measure_clock_resolution() {
    std::uint64_t best = ~0ULL;
    for (int i = 0; i < 100000; ++i) {
        const std::uint64_t a = now_ns();
        std::uint64_t b = now_ns();
        while (b == a) b = now_ns();
        best = std::min(best, b - a);
    }
    return static_cast<double>(best);
}

}  // namespace

int main(int argc, char** argv) {
    std::uint64_t n = 2'000'000;
    std::string out = "results/throughput.json";
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "-n") && i + 1 < argc) n = std::strtoull(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!std::strcmp(argv[i], "-h")) {
            std::printf("usage: %s [-n events] [-o results.json]\n", argv[0]);
            return 0;
        }
    }

    const double res = measure_clock_resolution();
    std::printf("Limit order book -- matching engine throughput and latency\n");
    std::printf("events per scenario : %llu\n", (unsigned long long)n);
    std::printf("clock resolution    : %.1f ns  (per-op medians below this are unresolvable,\n"
                "                      hence the batch-averaged p50 over %llu ops)\n\n",
                res, (unsigned long long)kBatch);

    print_header();
    std::vector<ScenarioResult> rs;
    rs.push_back(run_scenario<AddOnly>(n));         print_row(rs.back());
    rs.push_back(run_scenario<AddCancelChurn>(n));  print_row(rs.back());
    rs.push_back(run_scenario<AggressiveMatch>(n)); print_row(rs.back());
    rs.push_back(run_scenario<RealisticFlow>(n));   print_row(rs.back());

    std::printf("\np50(b)/p99(b) are batch-averaged over %llu ops; p99.9 and max are per-op\n"
                "(the tail is the only part per-op timing can resolve here).\n",
                (unsigned long long)kBatch);
    write_json(rs, out, res);
    return 0;
}

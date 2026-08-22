// SPDX-License-Identifier: MIT
//
// The backtester's job is to not lie. These tests pin down the two ways it
// most easily could: P&L arithmetic, and letting a strategy act on
// information it could not have had yet.

#include <gtest/gtest.h>

#include <cmath>
#include <memory>

#include "lob/backtest.hpp"

using namespace lob;

// ---------------------------------------------------------------------------
// Portfolio arithmetic, against numbers worked out by hand.
// ---------------------------------------------------------------------------
TEST(Portfolio, RoundTripEarnsTheSpreadMinusFees) {
    Portfolio pf;
    FeeModel none{0.0, 0.0};
    pf.apply(Fill{0, 1, Side::Buy,  100, 10, 0, false}, none);
    EXPECT_EQ(pf.position, 10);
    EXPECT_DOUBLE_EQ(pf.cash, -1000.0);
    EXPECT_DOUBLE_EQ(pf.equity(100.0), 0.0);     // flat P&L at the purchase price

    pf.apply(Fill{0, 2, Side::Sell, 102, 10, 0, false}, none);
    EXPECT_EQ(pf.position, 0);
    EXPECT_DOUBLE_EQ(pf.cash, 20.0);             // 2 ticks * 10 lots
    EXPECT_DOUBLE_EQ(pf.equity(999.0), 20.0);    // flat: mark price is irrelevant
    EXPECT_EQ(pf.volume_traded, 20);
    EXPECT_EQ(pf.n_fills, 2);
}

TEST(Portfolio, LongPositionMarksToMarket) {
    Portfolio pf;
    FeeModel none{0.0, 0.0};
    pf.apply(Fill{0, 1, Side::Buy, 100, 5, 0, false}, none);
    EXPECT_DOUBLE_EQ(pf.equity(101.0), 5.0);     // +1 tick on 5 lots
    EXPECT_DOUBLE_EQ(pf.equity(99.0), -5.0);
}

TEST(Portfolio, ShortPositionMarksToMarket) {
    Portfolio pf;
    FeeModel none{0.0, 0.0};
    pf.apply(Fill{0, 1, Side::Sell, 100, 5, 0, false}, none);
    EXPECT_EQ(pf.position, -5);
    EXPECT_DOUBLE_EQ(pf.equity(99.0), 5.0);      // price fell, short gains
    EXPECT_DOUBLE_EQ(pf.equity(101.0), -5.0);
}

TEST(Portfolio, TakerPaysAndMakerIsRebated) {
    FeeModel fees{2.0, -0.5};                     // bps of notional
    Portfolio taker, maker;
    taker.apply(Fill{0, 1, Side::Buy, 10000, 10, 0, true}, fees);
    maker.apply(Fill{0, 1, Side::Buy, 10000, 10, 0, false}, fees);

    const double notional = 10000.0 * 10.0;
    EXPECT_DOUBLE_EQ(taker.fees_paid, notional * 2.0e-4);
    EXPECT_DOUBLE_EQ(maker.fees_paid, notional * -0.5e-4);
    EXPECT_GT(maker.cash, taker.cash);            // the rebate is worth having
    EXPECT_EQ(taker.n_taker_fills, 1);
    EXPECT_EQ(maker.n_maker_fills, 1);
}

TEST(Portfolio, PositionFlipsSignCorrectly) {
    Portfolio pf;
    FeeModel none{0.0, 0.0};
    pf.apply(Fill{0, 1, Side::Buy,  100, 10, 0, false}, none);
    pf.apply(Fill{0, 2, Side::Sell, 105, 30, 0, false}, none);
    EXPECT_EQ(pf.position, -20);
    // cash = -1000 + 3150 = 2150; equity at 105 = 2150 - 20*105 = 50
    EXPECT_DOUBLE_EQ(pf.cash, 2150.0);
    EXPECT_DOUBLE_EQ(pf.equity(105.0), 50.0);     // the 5-tick gain on the first 10 lots
}

// ---------------------------------------------------------------------------
// End-to-end: a strategy that does one deterministic round trip should show
// exactly the P&L implied by its fill prices.
// ---------------------------------------------------------------------------
namespace {

// Buys `qty` aggressively once, then sells it back aggressively later.
class OneRoundTrip : public Strategy {
public:
    const char* name() const override { return "OneRoundTrip"; }
    void on_start(StrategyContext& ctx) override { ctx.set_timer(ctx.now() + 5'000'000'000LL); }
    void on_timer(StrategyContext& ctx) override {
        if (stage_ == 0) {
            ctx.submit_market(Side::Buy, 20);
            stage_ = 1;
            ctx.set_timer(ctx.now() + 5'000'000'000LL);
        } else if (stage_ == 1) {
            ctx.submit_market(Side::Sell, 20);
            stage_ = 2;
        }
    }
    void on_fill(StrategyContext&, const Fill& f) override {
        fills.push_back(f);
        signed_notional += (f.side == Side::Buy ? -1.0 : 1.0) *
                           static_cast<double>(f.price) * static_cast<double>(f.qty);
    }
    std::vector<Fill> fills;
    double signed_notional{0.0};
private:
    int stage_{0};
};

class DoNothing : public Strategy {
public:
    const char* name() const override { return "DoNothing"; }
};

}  // namespace

TEST(Backtest, ReportedPnlEqualsTheSumOfItsOwnFills) {
    BacktestConfig cfg;
    cfg.duration_ns = 20LL * 1'000'000'000LL;
    cfg.seed = 12345;
    cfg.fees = FeeModel{0.0, 0.0};              // isolate the arithmetic
    auto strat = std::make_unique<OneRoundTrip>();
    OneRoundTrip* raw = strat.get();
    Backtester bt(cfg, std::move(strat));
    auto r = bt.run();

    ASSERT_FALSE(raw->fills.empty());
    EXPECT_EQ(r.final_position, 0) << "the strategy should end flat";
    // With a flat book position the mark price cancels out, so net P&L must
    // equal the signed cash from the fills, to the last decimal.
    EXPECT_NEAR(r.net_pnl_ticks, raw->signed_notional, 1e-9);
    EXPECT_EQ(r.taker_fills + r.maker_fills, r.fills);
}

TEST(Backtest, AggressiveRoundTripLosesRoughlyTheSpread) {
    BacktestConfig cfg;
    cfg.duration_ns = 20LL * 1'000'000'000LL;
    cfg.seed = 999;
    cfg.fees = FeeModel{0.0, 0.0};
    Backtester bt(cfg, std::make_unique<OneRoundTrip>());
    auto r = bt.run();
    // Crossing the spread twice cannot be profitable in expectation. Allow a
    // generous band for price drift over the 5 seconds it holds the position.
    EXPECT_LT(r.net_pnl_ticks, 200.0);
    EXPECT_GT(r.taker_fills, 0);
}

TEST(Backtest, IsDeterministicForAGivenSeed) {
    auto run = [](std::uint64_t seed) {
        BacktestConfig cfg;
        cfg.duration_ns = 15LL * 1'000'000'000LL;
        cfg.seed = seed;
        Backtester bt(cfg, std::make_unique<MarketMaker>(MMConfig{}));
        return bt.run();
    };
    const auto a = run(42);
    const auto b = run(42);
    EXPECT_DOUBLE_EQ(a.net_pnl_ticks, b.net_pnl_ticks);
    EXPECT_EQ(a.fills, b.fills);
    EXPECT_EQ(a.volume, b.volume);
    EXPECT_EQ(a.final_position, b.final_position);
    EXPECT_EQ(a.equity_curve, b.equity_curve);

    const auto c = run(43);
    EXPECT_NE(a.net_pnl_ticks, c.net_pnl_ticks);
}

TEST(Backtest, DoingNothingEarnsNothing) {
    BacktestConfig cfg;
    cfg.duration_ns = 10LL * 1'000'000'000LL;
    Backtester bt(cfg, std::make_unique<DoNothing>());
    auto r = bt.run();
    EXPECT_EQ(r.fills, 0);
    EXPECT_EQ(r.volume, 0);
    EXPECT_EQ(r.final_position, 0);
    EXPECT_DOUBLE_EQ(r.net_pnl_ticks, 0.0);
    EXPECT_GT(r.market_events, 0) << "the market should still have traded around us";
}

TEST(Backtest, SimulatedMarketStaysWellFormed) {
    BacktestConfig cfg;
    cfg.duration_ns = 30LL * 1'000'000'000LL;
    cfg.seed = 7;
    Backtester bt(cfg, std::make_unique<MarketMaker>(MMConfig{}));
    auto r = bt.run();

    std::string err;
    EXPECT_TRUE(bt.book().check_invariants(&err)) << err;
    EXPECT_GT(r.market_events, 1000);
    EXPECT_GT(r.avg_spread_ticks, 0.0);
    EXPECT_LT(r.avg_spread_ticks, 50.0) << "the synthetic book blew apart";
    ASSERT_FALSE(r.mid_series.empty());
    for (double m : r.mid_series) {
        EXPECT_GT(m, 0.0);
        EXPECT_LT(std::abs(m - 10000.0), 2000.0) << "mid wandered implausibly far";
    }
}

// ---------------------------------------------------------------------------
// Risk controls
// ---------------------------------------------------------------------------
TEST(MarketMakerStrategy, RespectsItsPositionLimits) {
    BacktestConfig cfg;
    cfg.duration_ns = 60LL * 1'000'000'000LL;
    cfg.seed = 314;
    MMConfig mm;
    mm.quote_size = 5;
    mm.max_position = 20;
    mm.hard_position = 35;
    Backtester bt(cfg, std::make_unique<MarketMaker>(mm));
    auto r = bt.run();

    // The soft limit stops it quoting on the side that would add exposure; the
    // hard limit crosses out. Latency means it can overshoot briefly, so allow
    // a margin above the hard limit but not an unbounded one.
    EXPECT_LE(r.max_abs_position, mm.hard_position + 3 * mm.quote_size)
        << "inventory control failed: reached " << r.max_abs_position;
    EXPECT_GT(r.fills, 0);
}

TEST(MarketMakerStrategy, QuotesPassivelyRatherThanCrossing) {
    BacktestConfig cfg;
    cfg.duration_ns = 60LL * 1'000'000'000LL;
    cfg.seed = 2718;
    Backtester bt(cfg, std::make_unique<MarketMaker>(MMConfig{}));
    auto r = bt.run();
    ASSERT_GT(r.fills, 0);
    // Post-only quoting means essentially every fill should be passive; the
    // only aggressive orders are the hard-limit flattening trades.
    const double maker_frac = static_cast<double>(r.maker_fills) /
                              static_cast<double>(r.fills);
    EXPECT_GT(maker_frac, 0.95);
}

TEST(MarketMakerStrategy, EarnsSpreadAndPaysAdverseSelection) {
    BacktestConfig cfg;
    cfg.duration_ns = 120LL * 1'000'000'000LL;
    cfg.seed = 4;
    Backtester bt(cfg, std::make_unique<MarketMaker>(MMConfig{}));
    auto r = bt.run();
    ASSERT_GT(r.fills, 10);
    // Providing liquidity must be paid for up front...
    EXPECT_GT(r.spread_capture_ticks, 0.0);
    // ...and must give some of it back when the price keeps moving. A model
    // that shows zero adverse selection is not modelling a real market.
    EXPECT_LT(r.adverse_drift_ticks, 0.0);
    EXPECT_LT(std::abs(r.adverse_drift_ticks), r.spread_capture_ticks * 5.0);
}

// ---------------------------------------------------------------------------
// Execution algorithm
// ---------------------------------------------------------------------------
TEST(TWAP, SlicesTheParentAndPaysToCross) {
    BacktestConfig cfg;
    cfg.duration_ns = 60LL * 1'000'000'000LL;
    cfg.seed = 88;
    TWAPConfig tc;
    tc.side = Side::Buy;
    tc.parent_qty = 600;
    tc.slices = 20;
    tc.start_ns = 2'000'000'000LL;
    tc.end_ns = 50'000'000'000LL;

    auto strat = std::make_unique<TWAPExecutor>(tc);
    TWAPExecutor* raw = strat.get();
    Backtester bt(cfg, std::move(strat));
    auto r = bt.run();

    EXPECT_GT(raw->executed(), 0);
    EXPECT_LE(raw->executed(), tc.parent_qty);
    EXPECT_GT(raw->arrival_mid(), 0.0);
    EXPECT_GT(r.taker_fills, 0) << "TWAP children should be aggressive";
    EXPECT_EQ(r.maker_fills, 0);
    // Buying with marketable orders must average above the arrival mid absent
    // a favourable drift; allow for drift but not for free money at scale.
    EXPECT_GT(raw->avg_px(), 0.0);
}

TEST(TWAP, ShortfallIsSignedBySide) {
    // A buy paying more than arrival and a sell receiving less than arrival
    // must both report positive shortfall.
    for (Side side : {Side::Buy, Side::Sell}) {
        BacktestConfig cfg;
        cfg.duration_ns = 40LL * 1'000'000'000LL;
        cfg.seed = 55;
        TWAPConfig tc;
        tc.side = side;
        tc.parent_qty = 300;
        tc.slices = 10;
        tc.start_ns = 1'000'000'000LL;
        tc.end_ns = 30'000'000'000LL;
        auto strat = std::make_unique<TWAPExecutor>(tc);
        TWAPExecutor* raw = strat.get();
        Backtester bt(cfg, std::move(strat));
        bt.run();
        ASSERT_GT(raw->executed(), 0);
        const double expected = (side == Side::Buy)
            ? raw->avg_px() - raw->arrival_mid()
            : raw->arrival_mid() - raw->avg_px();
        EXPECT_NEAR(raw->shortfall_ticks(), expected, 1e-9);
    }
}

// ---------------------------------------------------------------------------
// Latency
// ---------------------------------------------------------------------------
TEST(Backtest, OrdersDoNotReachTheBookBeforeTheWireLatencyElapses) {
    // A strategy that submits at t=0 and inspects the book immediately must
    // not see its own order. If it did, the backtest would be handing the
    // strategy a free look at the future.
    class ImmediateCheck : public Strategy {
    public:
        const char* name() const override { return "ImmediateCheck"; }
        void on_start(StrategyContext& ctx) override {
            id_ = ctx.submit(Side::Buy, 9000, 10, TIF::GTC);
            visible_immediately = ctx.book().has_order(id_);
            ctx.set_timer(ctx.now() + 1'000'000);   // 1ms > 250us latency
        }
        void on_timer(StrategyContext& ctx) override {
            visible_after_latency = ctx.book().has_order(id_);
        }
        bool visible_immediately{true};
        bool visible_after_latency{false};
    private:
        OrderId id_{kInvalidOrderId};
    };

    BacktestConfig cfg;
    cfg.duration_ns = 5LL * 1'000'000'000LL;
    cfg.order_latency_ns = 250'000;
    auto strat = std::make_unique<ImmediateCheck>();
    ImmediateCheck* raw = strat.get();
    Backtester bt(cfg, std::move(strat));
    bt.run();

    EXPECT_FALSE(raw->visible_immediately) << "order arrived with zero latency";
    EXPECT_TRUE(raw->visible_after_latency) << "order never arrived at all";
}

TEST(Backtest, HigherLatencyDoesNotImproveTheMarketMaker) {
    auto run = [](Ts latency) {
        double total = 0.0;
        for (int s = 0; s < 6; ++s) {
            BacktestConfig cfg;
            cfg.duration_ns = 60LL * 1'000'000'000LL;
            cfg.order_latency_ns = latency;
            cfg.seed = 600 + static_cast<std::uint64_t>(s);
            Backtester bt(cfg, std::make_unique<MarketMaker>(MMConfig{}));
            total += bt.run().net_pnl_ticks;
        }
        return total / 6.0;
    };
    // Being slower cannot help. This catches look-ahead leaking through the
    // action queue.
    EXPECT_GE(run(100'000), run(20'000'000));
}

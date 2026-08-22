// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include "lob/analytics.hpp"
#include "lob/generators.hpp"
#include "lob/order_book.hpp"

using namespace lob;

namespace {
OrderBook two_sided(Price bid, Qty bq, Price ask, Qty aq) {
    BookConfig cfg;
    cfg.stp = STP::None;
    OrderBook b(cfg);
    b.submit(NewOrder{1, Side::Buy,  OrdType::Limit, TIF::GTC, bid, bq, kInvalidOrderId});
    b.submit(NewOrder{2, Side::Sell, OrdType::Limit, TIF::GTC, ask, aq, kInvalidOrderId});
    return b;
}
}  // namespace

TEST(Analytics, MicroStateOnAnEmptyBookIsInvalid) {
    BookConfig cfg;
    OrderBook b(cfg);
    auto s = compute_micro_state(b);
    EXPECT_FALSE(s.valid);
}

TEST(Analytics, MidAndSpread) {
    auto b = two_sided(100, 10, 104, 10);
    auto s = compute_micro_state(b);
    ASSERT_TRUE(s.valid);
    EXPECT_DOUBLE_EQ(s.mid, 102.0);
    EXPECT_DOUBLE_EQ(s.spread, 4.0);
    EXPECT_NEAR(s.spread_bps, 1e4 * 4.0 / 102.0, 1e-9);
}

TEST(Analytics, BalancedBookGivesZeroImbalanceAndMidEqualsMicroprice) {
    auto b = two_sided(100, 50, 102, 50);
    auto s = compute_micro_state(b);
    EXPECT_DOUBLE_EQ(s.imbalance, 0.0);
    EXPECT_DOUBLE_EQ(s.microprice, s.mid);
}

TEST(Analytics, MicropriceLeansTowardTheThinSide) {
    // Heavy bid, light ask: the next trade is more likely to lift the offer,
    // so fair value should sit above the arithmetic mid.
    auto heavy_bid = two_sided(100, 900, 102, 100);
    auto s1 = compute_micro_state(heavy_bid);
    EXPECT_GT(s1.imbalance, 0.0);
    EXPECT_GT(s1.microprice, s1.mid);
    EXPECT_LT(s1.microprice, 102.0);      // still inside the spread

    auto heavy_ask = two_sided(100, 100, 102, 900);
    auto s2 = compute_micro_state(heavy_ask);
    EXPECT_LT(s2.imbalance, 0.0);
    EXPECT_LT(s2.microprice, s2.mid);
    EXPECT_GT(s2.microprice, 100.0);
}

TEST(Analytics, ImbalanceIsBounded) {
    auto s = compute_micro_state(two_sided(100, 1'000'000, 101, 1));
    EXPECT_LE(s.imbalance, 1.0);
    EXPECT_GE(s.imbalance, -1.0);
    EXPECT_NEAR(s.imbalance, 1.0, 1e-5);
}

TEST(Analytics, DepthImbalanceAggregatesLevels) {
    BookConfig cfg; cfg.stp = STP::None;
    OrderBook b(cfg);
    for (Price p = 96; p <= 100; ++p)
        b.submit(NewOrder{1, Side::Buy, OrdType::Limit, TIF::GTC, p, 100, kInvalidOrderId});
    b.submit(NewOrder{2, Side::Sell, OrdType::Limit, TIF::GTC, 101, 100, kInvalidOrderId});
    auto s = compute_micro_state(b, 5);
    EXPECT_EQ(s.depth_bid, 500);
    EXPECT_EQ(s.depth_ask, 100);
    EXPECT_NEAR(s.depth_imbalance, 400.0 / 600.0, 1e-12);
}

// ---------------------------------------------------------------------------
// Order flow imbalance
// ---------------------------------------------------------------------------
TEST(OFI, FirstUpdateIsZero) {
    OFICalculator ofi;
    TopOfBook t{100, 101, 10, 10};
    EXPECT_DOUBLE_EQ(ofi.update(t), 0.0);
}

TEST(OFI, AddingToTheBidIsPositive) {
    OFICalculator ofi;
    ofi.update(TopOfBook{100, 101, 10, 10});
    // Same prices, bid queue grows by 5: buy pressure.
    const double e = ofi.update(TopOfBook{100, 101, 15, 10});
    EXPECT_GT(e, 0.0);
    EXPECT_DOUBLE_EQ(e, 5.0);
}

TEST(OFI, AddingToTheAskIsNegative) {
    OFICalculator ofi;
    ofi.update(TopOfBook{100, 101, 10, 10});
    const double e = ofi.update(TopOfBook{100, 101, 10, 15});
    EXPECT_LT(e, 0.0);
    EXPECT_DOUBLE_EQ(e, -5.0);
}

TEST(OFI, BidSteppingUpIsPositive) {
    OFICalculator ofi;
    ofi.update(TopOfBook{100, 102, 10, 10});
    const double e = ofi.update(TopOfBook{101, 102, 8, 10});   // new, better bid
    EXPECT_GT(e, 0.0);
}

TEST(OFI, BidSteppingDownIsNegative) {
    OFICalculator ofi;
    ofi.update(TopOfBook{100, 102, 10, 10});
    const double e = ofi.update(TopOfBook{99, 102, 12, 10});   // bid pulled
    EXPECT_LT(e, 0.0);
}

TEST(OFI, CumulativeAccumulates) {
    OFICalculator ofi;
    ofi.update(TopOfBook{100, 101, 10, 10});
    ofi.update(TopOfBook{100, 101, 15, 10});
    ofi.update(TopOfBook{100, 101, 20, 10});
    EXPECT_DOUBLE_EQ(ofi.cumulative(), 10.0);
    ofi.reset();
    EXPECT_DOUBLE_EQ(ofi.cumulative(), 0.0);
}

// The headline empirical claim about OFI is that it is contemporaneously and
// close to linearly related to the price change -- but that relationship lives
// at the level of time buckets, not individual messages. Per event the mid
// usually does not move at all, and the top-of-book queue is churned by adds
// and cancels that carry no information, so the per-event correlation is
// almost zero. Cont, Kukanov & Stoikov aggregate over 10-second intervals.
//
// The test therefore asserts the property that actually matters: the
// relationship is positive, and it strengthens substantially with aggregation.
// Pinning a single correlation number would be pinning a property of these
// particular flow parameters rather than of the metric.
TEST(OFI, RelationshipToPriceChangeStrengthensWithAggregation) {
    BookConfig cfg;
    cfg.collect_events = false;
    cfg.pool_reserve = 1u << 17;
    OrderBook book(cfg);
    ZIConfig zc; zc.seed = 991;
    ZIFlowGenerator gen(zc);
    gen.seed_book(book);

    OFICalculator ofi;
    std::vector<double> e_series, mid_series;
    e_series.reserve(200000);
    mid_series.reserve(200000);
    for (int i = 0; i < 200000; ++i) {
        gen.step(book);
        book.clear_events();
        const double e = ofi.update(book.top());
        const auto s = compute_micro_state(book);
        if (!s.valid) continue;
        e_series.push_back(e);
        mid_series.push_back(s.mid);
    }
    ASSERT_GT(e_series.size(), 100000u);

    auto correlation_at = [&](std::size_t bucket) {
        double sxy = 0.0, sx2 = 0.0, sy2 = 0.0;
        for (std::size_t i = 0; i + bucket < e_series.size(); i += bucket) {
            double ofi_sum = 0.0;
            for (std::size_t k = 0; k < bucket; ++k) ofi_sum += e_series[i + k];
            const double dmid = mid_series[i + bucket] - mid_series[i];
            sxy += ofi_sum * dmid;
            sx2 += ofi_sum * ofi_sum;
            sy2 += dmid * dmid;
        }
        return sxy / (std::sqrt(sx2) * std::sqrt(sy2) + 1e-12);
    };

    const double fine   = correlation_at(10);
    const double medium = correlation_at(200);
    const double coarse = correlation_at(1000);

    EXPECT_GT(fine, 0.0)   << "OFI should never be negatively related to the mid change";
    EXPECT_GT(coarse, 0.20) << "aggregated OFI should track the mid, got " << coarse;
    EXPECT_GT(coarse, medium) << "aggregation should strengthen the relationship";
    EXPECT_GT(medium, fine)   << "aggregation should strengthen the relationship";
}

// ---------------------------------------------------------------------------
// Rolling statistics
// ---------------------------------------------------------------------------
TEST(RollingStatsTest, ConstantPriceHasZeroVolatility) {
    RollingStats rs(64);
    for (int i = 0; i < 100; ++i) rs.on_mid(100.0);
    EXPECT_NEAR(rs.realized_vol(), 0.0, 1e-15);
    EXPECT_NEAR(rs.mean_mid(), 100.0, 1e-12);
}

TEST(RollingStatsTest, VolatilityRisesWithDispersion) {
    RollingStats calm(64), wild(64);
    for (int i = 0; i < 200; ++i) {
        calm.on_mid(100.0 + (i % 2) * 0.01);
        wild.on_mid(100.0 + (i % 2) * 1.00);
    }
    EXPECT_GT(wild.realized_vol(), calm.realized_vol());
}

TEST(RollingStatsTest, TradeFlowImbalanceIsSignedAndBounded) {
    RollingStats rs(100);
    for (int i = 0; i < 50; ++i)
        rs.on_trade(Trade{0, 0, 100, 10, Side::Buy, 0, 0});
    EXPECT_NEAR(rs.trade_flow_imbalance(), 1.0, 1e-12);
    for (int i = 0; i < 50; ++i)
        rs.on_trade(Trade{0, 0, 100, 10, Side::Sell, 0, 0});
    EXPECT_NEAR(rs.trade_flow_imbalance(), 0.0, 1e-12);
    EXPECT_LE(rs.trade_flow_imbalance(), 1.0);
    EXPECT_GE(rs.trade_flow_imbalance(), -1.0);
}

TEST(RollingStatsTest, WindowEviction) {
    RollingStats rs(10);
    for (int i = 0; i < 100; ++i) rs.on_mid(static_cast<double>(i));
    EXPECT_LE(rs.samples(), 10u);
    EXPECT_NEAR(rs.mean_mid(), (90 + 99) / 2.0, 1e-9);
}

// ---------------------------------------------------------------------------
// Generators
// ---------------------------------------------------------------------------
TEST(Generators, ZeroIntelligenceKeepsTheBookTwoSidedAndUncrossed) {
    BookConfig cfg; cfg.collect_events = false; cfg.pool_reserve = 1u << 16;
    OrderBook book(cfg);
    ZIConfig zc; zc.seed = 4242;
    ZIFlowGenerator gen(zc);
    gen.seed_book(book);

    int two_sided_samples = 0;
    std::string err;
    for (int i = 0; i < 40000; ++i) {
        gen.step(book);
        book.clear_events();
        if (book.top().two_sided()) {
            ++two_sided_samples;
            ASSERT_LT(book.best_bid(), book.best_ask());
        }
        if ((i & 0x7FF) == 0) ASSERT_TRUE(book.check_invariants(&err)) << err;
    }
    // A sane flow model leaves the book quoted essentially all the time.
    EXPECT_GT(two_sided_samples, 39000);
}

TEST(Generators, ZeroIntelligenceIsReproducibleForAGivenSeed) {
    auto run = [](std::uint64_t seed) {
        BookConfig cfg; cfg.collect_events = false;
        OrderBook book(cfg);
        ZIConfig zc; zc.seed = seed;
        ZIFlowGenerator gen(zc);
        gen.seed_book(book);
        for (int i = 0; i < 5000; ++i) { gen.step(book); book.clear_events(); }
        return std::make_tuple(book.best_bid(), book.best_ask(), book.live_orders());
    };
    EXPECT_EQ(run(7), run(7));
    EXPECT_NE(run(7), run(8));
}

TEST(Generators, HawkesIsStableAndClustered) {
    HawkesConfig hc;
    hc.seed = 5;
    ASSERT_LT((hc.a_self + hc.a_cross) / hc.beta, 1.0) << "unstable parameters";
    HawkesFlowGenerator gen(hc);
    EXPECT_NEAR(gen.branching_ratio(), 0.45, 1e-12);

    std::vector<double> gaps;
    Ts prev = 0;
    for (int i = 0; i < 20000; ++i) {
        auto ev = gen.next();
        gaps.push_back(static_cast<double>(ev.ts - prev) / 1e9);
        prev = ev.ts;
    }
    double mean = 0.0;
    for (double g : gaps) mean += g;
    mean /= static_cast<double>(gaps.size());
    double var = 0.0;
    for (double g : gaps) var += (g - mean) * (g - mean);
    var /= static_cast<double>(gaps.size() - 1);

    // The unconditional rate should be mu/(1-n) per side.
    const double expected_rate = 2.0 * hc.mu / (1.0 - gen.branching_ratio());
    EXPECT_NEAR(1.0 / mean, expected_rate, expected_rate * 0.15);

    // Clustering: the coefficient of variation of inter-arrival gaps exceeds 1
    // for a Hawkes process, whereas it equals 1 for a Poisson process.
    const double cv = std::sqrt(var) / mean;
    EXPECT_GT(cv, 1.05) << "arrivals are not clustered; kernel may be inert";
}

TEST(Generators, InformedFlowTradesTowardTheEfficientPrice) {
    BookConfig cfg; cfg.collect_events = false;
    OrderBook book(cfg);
    ZIConfig zc; zc.seed = 1;
    ZIFlowGenerator zi(zc);
    zi.seed_book(book);

    InformedConfig ic;
    ic.seed = 3;
    ic.sigma_ticks_s = 5.0;      // large, so the direction is unambiguous
    ic.jump_rate_s = 0.0;
    InformedFlowGenerator gen(ic, static_cast<double>(zc.initial_mid));

    int agree = 0, total = 0;
    for (int i = 0; i < 4000; ++i) {
        auto ev = gen.next(book);
        if (ev.qty == 0) continue;
        const auto s = compute_micro_state(book);
        if (!s.valid) continue;
        ++total;
        const bool should_buy = gen.efficient_price() > s.mid;
        if ((ev.side == Side::Buy) == should_buy) ++agree;
    }
    ASSERT_GT(total, 100);
    EXPECT_EQ(agree, total) << "informed traders must always trade toward P*";
}

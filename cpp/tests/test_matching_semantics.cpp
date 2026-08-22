// SPDX-License-Identifier: MIT
//
// The rules that make it a matching engine rather than a container:
// price priority, then time priority, trade pricing, TIF handling and
// self-trade prevention.

#include <gtest/gtest.h>

#include <vector>

#include "lob/order_book.hpp"

using namespace lob;

namespace {

OrderBook make_book(STP stp = STP::None) {
    BookConfig cfg;
    cfg.stp = stp;
    return OrderBook(cfg);
}

SubmitResult add(OrderBook& b, ClientId c, Side s, Price px, Qty q, TIF tif = TIF::GTC) {
    return b.submit(NewOrder{c, s, OrdType::Limit, tif, px, q, kInvalidOrderId});
}

std::vector<Trade> tape(OrderBook& b) { return b.trades(); }

void expect_sane(const OrderBook& b) {
    std::string err;
    ASSERT_TRUE(b.check_invariants(&err)) << err;
}

}  // namespace

// ---------------------------------------------------------------------------
// Price priority
// ---------------------------------------------------------------------------
TEST(Matching, BestPriceFillsFirst) {
    auto b = make_book();
    add(b, 1, Side::Sell, 105, 10);
    add(b, 2, Side::Sell, 103, 10);   // best offer
    add(b, 3, Side::Sell, 104, 10);
    b.clear_events();

    auto r = add(b, 9, Side::Buy, 110, 25);
    EXPECT_EQ(r.filled, 25);
    const auto t = tape(b);
    ASSERT_EQ(t.size(), 3u);
    EXPECT_EQ(t[0].price, 103);
    EXPECT_EQ(t[1].price, 104);
    EXPECT_EQ(t[2].price, 105);
    EXPECT_EQ(t[0].qty, 10);
    EXPECT_EQ(t[2].qty, 5);
    expect_sane(b);
}

TEST(Matching, StopsAtTheLimitPrice) {
    auto b = make_book();
    add(b, 1, Side::Sell, 100, 10);
    add(b, 2, Side::Sell, 101, 10);
    add(b, 3, Side::Sell, 102, 10);
    b.clear_events();

    auto r = add(b, 9, Side::Buy, 101, 30);
    EXPECT_EQ(r.filled, 20);          // 100 and 101 only
    EXPECT_EQ(r.leaves, 10);
    EXPECT_TRUE(r.resting);
    EXPECT_EQ(b.best_bid(), 101);
    EXPECT_EQ(b.best_ask(), 102);
    expect_sane(b);
}

// ---------------------------------------------------------------------------
// Time priority
// ---------------------------------------------------------------------------
TEST(Matching, FifoWithinAPriceLevel) {
    auto b = make_book();
    b.set_time(1); auto first  = add(b, 1, Side::Sell, 100, 10);
    b.set_time(2); auto second = add(b, 2, Side::Sell, 100, 10);
    b.set_time(3); auto third  = add(b, 3, Side::Sell, 100, 10);
    b.clear_events();

    b.set_time(4);
    add(b, 9, Side::Buy, 100, 15);

    // First fully filled, second half filled, third untouched.
    EXPECT_FALSE(b.has_order(first.order_id));
    ASSERT_TRUE(b.has_order(second.order_id));
    EXPECT_EQ(b.get_order(second.order_id)->qty_open, 5);
    ASSERT_TRUE(b.has_order(third.order_id));
    EXPECT_EQ(b.get_order(third.order_id)->qty_open, 10);
    expect_sane(b);
}

TEST(Matching, EqualTimestampsStillHaveATotalOrder) {
    auto b = make_book();
    b.set_time(100);                       // same clock for all three
    auto a = add(b, 1, Side::Sell, 100, 10);
    auto c = add(b, 2, Side::Sell, 100, 10);
    auto d = add(b, 3, Side::Sell, 100, 10);
    b.clear_events();

    add(b, 9, Side::Buy, 100, 10);
    EXPECT_FALSE(b.has_order(a.order_id));   // arrival order breaks the tie
    EXPECT_TRUE(b.has_order(c.order_id));
    EXPECT_TRUE(b.has_order(d.order_id));
    expect_sane(b);
}

TEST(Matching, ReplenishedLevelKeepsArrivalOrder) {
    auto b = make_book();
    auto a = add(b, 1, Side::Sell, 100, 10);
    add(b, 9, Side::Buy, 100, 10);           // clears the level entirely
    EXPECT_FALSE(b.has_order(a.order_id));
    EXPECT_TRUE(b.side_empty(Side::Sell));

    auto c = add(b, 2, Side::Sell, 100, 10);
    auto d = add(b, 3, Side::Sell, 100, 10);
    b.clear_events();
    add(b, 9, Side::Buy, 100, 10);
    EXPECT_FALSE(b.has_order(c.order_id));
    EXPECT_TRUE(b.has_order(d.order_id));
    expect_sane(b);
}

// ---------------------------------------------------------------------------
// Trade pricing
// ---------------------------------------------------------------------------
TEST(Matching, TradesPrintAtTheRestingOrdersPrice) {
    auto b = make_book();
    add(b, 1, Side::Sell, 100, 10);
    b.clear_events();
    // Aggressor is willing to pay 110 but the book only asks 100: the passive
    // side sets the price and the taker keeps the improvement.
    auto r = add(b, 9, Side::Buy, 110, 10);
    ASSERT_EQ(tape(b).size(), 1u);
    EXPECT_EQ(tape(b)[0].price, 100);
    EXPECT_EQ(r.notional, 1000);
    EXPECT_DOUBLE_EQ(r.avg_fill_px(), 100.0);
    expect_sane(b);
}

TEST(Matching, VwapAcrossMultipleLevels) {
    auto b = make_book();
    add(b, 1, Side::Sell, 100, 10);
    add(b, 2, Side::Sell, 102, 10);
    b.clear_events();
    auto r = add(b, 9, Side::Buy, 105, 20);
    EXPECT_EQ(r.filled, 20);
    EXPECT_EQ(r.notional, 100 * 10 + 102 * 10);
    EXPECT_DOUBLE_EQ(r.avg_fill_px(), 101.0);
    expect_sane(b);
}

TEST(Matching, BothSidesGetAFillReportForEveryTrade) {
    auto b = make_book();
    auto maker = add(b, 1, Side::Sell, 100, 10);
    b.clear_events();
    auto taker = add(b, 2, Side::Buy, 100, 10);

    int maker_fills = 0, taker_fills = 0;
    for (const auto& e : b.events()) {
        if (e.type != EventType::Fill) continue;
        if (e.order_id == maker.order_id) {
            ++maker_fills;
            EXPECT_FALSE(e.aggressor);
            EXPECT_EQ(e.contra_id, taker.order_id);
            EXPECT_EQ(e.side, Side::Sell);
        }
        if (e.order_id == taker.order_id) {
            ++taker_fills;
            EXPECT_TRUE(e.aggressor);
            EXPECT_EQ(e.contra_id, maker.order_id);
        }
    }
    EXPECT_EQ(maker_fills, 1);
    EXPECT_EQ(taker_fills, 1);
}

TEST(Matching, TapeRecordsTheAggressorSide) {
    auto b = make_book();
    add(b, 1, Side::Sell, 100, 10);
    add(b, 2, Side::Buy,   99, 10);
    b.clear_events();

    add(b, 9, Side::Buy, 100, 5);
    ASSERT_EQ(tape(b).size(), 1u);
    EXPECT_EQ(tape(b)[0].aggressor_side, Side::Buy);

    b.clear_events();
    add(b, 9, Side::Sell, 99, 5);
    ASSERT_EQ(tape(b).size(), 1u);
    EXPECT_EQ(tape(b)[0].aggressor_side, Side::Sell);
}

TEST(Matching, BookIsNeverCrossedAfterMatching) {
    auto b = make_book();
    add(b, 1, Side::Sell, 100, 10);
    add(b, 2, Side::Buy, 105, 50);      // crosses, remainder rests at 105
    EXPECT_EQ(b.best_bid(), 105);
    EXPECT_TRUE(b.side_empty(Side::Sell));
    add(b, 3, Side::Sell, 101, 10);     // now sits above the bid? no -- it crosses
    EXPECT_LT(b.best_bid(), b.best_ask() == kInvalidPrice ? Price{1 << 30} : b.best_ask());
    expect_sane(b);
}

// ---------------------------------------------------------------------------
// Time in force
// ---------------------------------------------------------------------------
TEST(Matching, IocFillsWhatItCanAndCancelsTheRest) {
    auto b = make_book();
    add(b, 1, Side::Sell, 100, 10);
    b.clear_events();
    auto r = add(b, 9, Side::Buy, 100, 25, TIF::IOC);
    EXPECT_EQ(r.filled, 10);
    EXPECT_EQ(r.leaves, 15);
    EXPECT_FALSE(r.resting);
    EXPECT_TRUE(b.side_empty(Side::Buy));

    bool saw_cancel = false;
    for (const auto& e : b.events())
        if (e.type == EventType::Canceled && e.order_id == r.order_id) saw_cancel = true;
    EXPECT_TRUE(saw_cancel);
    expect_sane(b);
}

TEST(Matching, IocWithNoLiquidityFillsNothing) {
    auto b = make_book();
    auto r = add(b, 9, Side::Buy, 100, 10, TIF::IOC);
    EXPECT_EQ(r.filled, 0);
    EXPECT_FALSE(r.resting);
    EXPECT_EQ(b.live_orders(), 0u);
    expect_sane(b);
}

TEST(Matching, FokFillsCompletelyOrNotAtAll) {
    auto b = make_book();
    add(b, 1, Side::Sell, 100, 10);
    add(b, 2, Side::Sell, 101, 10);
    b.clear_events();

    auto too_big = add(b, 9, Side::Buy, 101, 25, TIF::FOK);
    EXPECT_FALSE(too_big.accepted);
    EXPECT_EQ(too_big.reason, RejectReason::FillOrKillUnfillable);
    EXPECT_EQ(too_big.filled, 0);
    EXPECT_EQ(b.qty_at(Side::Sell, 100), 10);   // book untouched
    EXPECT_EQ(b.qty_at(Side::Sell, 101), 10);

    auto ok = add(b, 9, Side::Buy, 101, 20, TIF::FOK);
    EXPECT_TRUE(ok.accepted);
    EXPECT_EQ(ok.filled, 20);
    EXPECT_TRUE(b.side_empty(Side::Sell));
    expect_sane(b);
}

TEST(Matching, FokIgnoresLiquidityBeyondItsLimitPrice) {
    auto b = make_book();
    add(b, 1, Side::Sell, 100, 10);
    add(b, 2, Side::Sell, 105, 100);
    auto r = add(b, 9, Side::Buy, 100, 20, TIF::FOK);
    EXPECT_FALSE(r.accepted);
    EXPECT_EQ(r.reason, RejectReason::FillOrKillUnfillable);
    expect_sane(b);
}

TEST(Matching, PostOnlyRejectsRatherThanTakingLiquidity) {
    auto b = make_book();
    add(b, 1, Side::Sell, 100, 10);
    b.clear_events();

    auto crossing = add(b, 9, Side::Buy, 100, 5, TIF::PostOnly);
    EXPECT_FALSE(crossing.accepted);
    EXPECT_EQ(crossing.reason, RejectReason::PostOnlyWouldCross);
    EXPECT_EQ(b.qty_at(Side::Sell, 100), 10);

    auto passive = add(b, 9, Side::Buy, 99, 5, TIF::PostOnly);
    EXPECT_TRUE(passive.accepted);
    EXPECT_TRUE(passive.resting);
    EXPECT_EQ(b.best_bid(), 99);
    expect_sane(b);
}

// ---------------------------------------------------------------------------
// Market orders
// ---------------------------------------------------------------------------
TEST(Matching, MarketOrderSweepsUntilFilled) {
    auto b = make_book();
    add(b, 1, Side::Sell, 100, 10);
    add(b, 2, Side::Sell, 101, 10);
    b.clear_events();
    auto r = b.submit(NewOrder{9, Side::Buy, OrdType::Market, TIF::IOC, kInvalidPrice, 15,
                               kInvalidOrderId});
    EXPECT_EQ(r.filled, 15);
    EXPECT_EQ(b.qty_at(Side::Sell, 101), 5);
    expect_sane(b);
}

TEST(Matching, MarketOrderIntoAnEmptyBookIsRejected) {
    auto b = make_book();
    auto r = b.submit(NewOrder{9, Side::Buy, OrdType::Market, TIF::IOC, kInvalidPrice, 10,
                               kInvalidOrderId});
    EXPECT_FALSE(r.accepted);
    EXPECT_EQ(r.reason, RejectReason::MarketOrderNoLiquidity);
    expect_sane(b);
}

TEST(Matching, MarketOrderNeverRests) {
    auto b = make_book();
    add(b, 1, Side::Sell, 100, 5);
    auto r = b.submit(NewOrder{9, Side::Buy, OrdType::Market, TIF::IOC, kInvalidPrice, 50,
                               kInvalidOrderId});
    EXPECT_EQ(r.filled, 5);
    EXPECT_FALSE(r.resting);
    EXPECT_TRUE(b.side_empty(Side::Buy));
    expect_sane(b);
}

TEST(Matching, PriceProtectionBoundsHowFarAMarketOrderSweeps) {
    BookConfig cfg;
    cfg.stp = STP::None;
    cfg.market_protection = 3;
    OrderBook b(cfg);
    add(b, 1, Side::Sell, 100, 10);
    add(b, 2, Side::Sell, 102, 10);
    add(b, 3, Side::Sell, 110, 10);     // far away: must not trade
    b.clear_events();

    auto r = b.submit(NewOrder{9, Side::Buy, OrdType::Market, TIF::IOC, kInvalidPrice, 30,
                               kInvalidOrderId});
    EXPECT_EQ(r.filled, 20);            // 100 and 102 are within 100+3
    EXPECT_EQ(b.qty_at(Side::Sell, 110), 10);
    expect_sane(b);
}

// ---------------------------------------------------------------------------
// Self-trade prevention
// ---------------------------------------------------------------------------
TEST(STPTest, NoneAllowsTheWashTrade) {
    auto b = make_book(STP::None);
    add(b, 7, Side::Sell, 100, 10);
    b.clear_events();
    auto r = add(b, 7, Side::Buy, 100, 10);
    EXPECT_EQ(r.filled, 10);
    EXPECT_EQ(tape(b).size(), 1u);
    expect_sane(b);
}

TEST(STPTest, CancelRestingPullsTheOldOrderAndLetsTheAggressorContinue) {
    auto b = make_book(STP::CancelResting);
    auto own   = add(b, 7, Side::Sell, 100, 10);
    auto other = add(b, 8, Side::Sell, 101, 10);
    b.clear_events();

    auto r = add(b, 7, Side::Buy, 101, 10);
    EXPECT_FALSE(b.has_order(own.order_id));      // our resting order was pulled
    EXPECT_EQ(r.filled, 10);                      // and we traded with client 8
    EXPECT_FALSE(b.has_order(other.order_id));
    ASSERT_EQ(tape(b).size(), 1u);
    EXPECT_EQ(tape(b)[0].price, 101);

    bool stp_cancel = false;
    for (const auto& e : b.events())
        if (e.type == EventType::Canceled && e.reason == RejectReason::SelfTradePrevented &&
            e.order_id == own.order_id) stp_cancel = true;
    EXPECT_TRUE(stp_cancel);
    expect_sane(b);
}

TEST(STPTest, CancelTakerStopsTheIncomingOrder) {
    auto b = make_book(STP::CancelTaker);
    auto own = add(b, 7, Side::Sell, 100, 10);
    b.clear_events();

    auto r = add(b, 7, Side::Buy, 100, 10);
    EXPECT_EQ(r.filled, 0);
    EXPECT_FALSE(r.resting);
    EXPECT_TRUE(b.has_order(own.order_id));       // resting order survives
    EXPECT_TRUE(tape(b).empty());
    expect_sane(b);
}

TEST(STPTest, CancelBothRemovesEachSide) {
    auto b = make_book(STP::CancelBoth);
    auto own = add(b, 7, Side::Sell, 100, 10);
    b.clear_events();
    auto r = add(b, 7, Side::Buy, 100, 10);
    EXPECT_EQ(r.filled, 0);
    EXPECT_FALSE(b.has_order(own.order_id));
    EXPECT_FALSE(r.resting);
    EXPECT_TRUE(b.side_empty(Side::Sell));
    EXPECT_TRUE(b.side_empty(Side::Buy));
    expect_sane(b);
}

TEST(STPTest, DifferentClientsAreUnaffected) {
    auto b = make_book(STP::CancelResting);
    add(b, 7, Side::Sell, 100, 10);
    b.clear_events();
    auto r = add(b, 8, Side::Buy, 100, 10);
    EXPECT_EQ(r.filled, 10);
    EXPECT_EQ(tape(b).size(), 1u);
    expect_sane(b);
}

TEST(STPTest, FokAccountsForVolumeItCannotTake) {
    auto b = make_book(STP::CancelResting);
    add(b, 7, Side::Sell, 100, 10);   // our own -- unavailable to us
    add(b, 8, Side::Sell, 100, 5);
    b.clear_events();
    // Only 5 lots are really takeable, so a 10-lot FOK must be rejected.
    auto r = add(b, 7, Side::Buy, 100, 10, TIF::FOK);
    EXPECT_FALSE(r.accepted);
    EXPECT_EQ(r.reason, RejectReason::FillOrKillUnfillable);
    EXPECT_TRUE(b.has_order(0) || b.live_orders() == 2u);   // book untouched
    expect_sane(b);
}

TEST(STPTest, FokUnderCancelTakerStopsCountingAtTheFirstOwnOrder) {
    // Under cancel-taker the aggressor dies the moment it meets its own
    // resting order, so nothing behind that order is reachable. A fill-or-kill
    // that would need it must be rejected up front -- otherwise it partially
    // fills and is then killed, which is exactly what all-or-nothing forbids.
    auto b = make_book(STP::CancelTaker);
    add(b, 8, Side::Sell, 100, 5);    // reachable
    add(b, 7, Side::Sell, 101, 5);    // ours: the aggressor stops here
    add(b, 8, Side::Sell, 102, 50);   // behind it, unreachable
    b.clear_events();

    auto r = add(b, 7, Side::Buy, 102, 20, TIF::FOK);
    EXPECT_FALSE(r.accepted);
    EXPECT_EQ(r.reason, RejectReason::FillOrKillUnfillable);
    EXPECT_EQ(r.filled, 0);
    EXPECT_EQ(b.live_orders(), 3u) << "the book must be untouched by a rejected FOK";

    // Sized to what is actually reachable, it goes through.
    auto ok = add(b, 7, Side::Buy, 102, 5, TIF::FOK);
    EXPECT_TRUE(ok.accepted);
    EXPECT_EQ(ok.filled, 5);
    expect_sane(b);
}

TEST(STPTest, FokUnderCancelRestingSkipsOwnLiquidity) {
    auto b = make_book(STP::CancelResting);
    add(b, 8, Side::Sell, 100, 5);
    add(b, 7, Side::Sell, 101, 5);    // ours: pulled aside, does not count
    add(b, 8, Side::Sell, 102, 5);
    b.clear_events();

    // 10 lots are reachable (5 + 5), not 15.
    EXPECT_FALSE(add(b, 7, Side::Buy, 102, 15, TIF::FOK).accepted);
    auto ok = add(b, 7, Side::Buy, 102, 10, TIF::FOK);
    EXPECT_TRUE(ok.accepted);
    EXPECT_EQ(ok.filled, 10);
    EXPECT_TRUE(b.side_empty(Side::Sell)) << "our own order should have been pulled";
    expect_sane(b);
}

// ---------------------------------------------------------------------------
// Conservation
// ---------------------------------------------------------------------------
TEST(Matching, QuantityIsConservedAcrossACross) {
    auto b = make_book();
    add(b, 1, Side::Sell, 100, 40);
    add(b, 2, Side::Sell, 101, 40);
    const Qty before = b.total_qty(Side::Sell);
    b.clear_events();

    auto r = add(b, 9, Side::Buy, 101, 55);
    Qty traded = 0;
    for (const auto& t : tape(b)) traded += t.qty;
    EXPECT_EQ(traded, r.filled);
    EXPECT_EQ(b.total_qty(Side::Sell) + traded, before);
    EXPECT_EQ(b.total_qty(Side::Buy), r.leaves);
    expect_sane(b);
}

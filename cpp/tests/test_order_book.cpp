// SPDX-License-Identifier: MIT
//
// Basic book mechanics: resting, cancelling, modifying, depth and top-of-book.

#include <gtest/gtest.h>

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

void expect_sane(const OrderBook& b) {
    std::string err;
    ASSERT_TRUE(b.check_invariants(&err)) << err;
}

}  // namespace

TEST(OrderBook, StartsEmpty) {
    auto b = make_book();
    EXPECT_TRUE(b.side_empty(Side::Buy));
    EXPECT_TRUE(b.side_empty(Side::Sell));
    EXPECT_EQ(b.best_bid(), kInvalidPrice);
    EXPECT_EQ(b.best_ask(), kInvalidPrice);
    EXPECT_FALSE(b.top().two_sided());
    expect_sane(b);
}

TEST(OrderBook, RestingOrderShowsAtTop) {
    auto b = make_book();
    auto r = add(b, 1, Side::Buy, 100, 50);
    EXPECT_TRUE(r.accepted);
    EXPECT_TRUE(r.resting);
    EXPECT_EQ(r.filled, 0);
    EXPECT_EQ(r.leaves, 50);
    EXPECT_EQ(b.best_bid(), 100);
    EXPECT_EQ(b.best_bid_qty(), 50);
    EXPECT_EQ(b.live_orders(), 1u);
    expect_sane(b);
}

TEST(OrderBook, AggregatesQuantityAtOnePriceLevel) {
    auto b = make_book();
    add(b, 1, Side::Buy, 100, 10);
    add(b, 2, Side::Buy, 100, 20);
    add(b, 3, Side::Buy, 100, 30);
    EXPECT_EQ(b.qty_at(Side::Buy, 100), 60);
    EXPECT_EQ(b.orders_at(Side::Buy, 100), 3u);
    EXPECT_EQ(b.num_price_levels(Side::Buy), 1u);
    expect_sane(b);
}

TEST(OrderBook, BestPriceTracksAcrossLevels) {
    auto b = make_book();
    add(b, 1, Side::Buy, 100, 10);
    add(b, 1, Side::Buy, 102, 10);
    add(b, 1, Side::Buy,  99, 10);
    EXPECT_EQ(b.best_bid(), 102);
    add(b, 1, Side::Sell, 110, 10);
    add(b, 1, Side::Sell, 108, 10);
    add(b, 1, Side::Sell, 115, 10);
    EXPECT_EQ(b.best_ask(), 108);
    EXPECT_EQ(b.top().spread(), 6);
    expect_sane(b);
}

TEST(OrderBook, CancelRemovesAndRestoresPreviousBest) {
    auto b = make_book();
    auto top = add(b, 1, Side::Buy, 102, 10);
    add(b, 1, Side::Buy, 100, 10);
    EXPECT_EQ(b.best_bid(), 102);
    EXPECT_TRUE(b.cancel(top.order_id));
    EXPECT_EQ(b.best_bid(), 100);
    EXPECT_EQ(b.live_orders(), 1u);
    expect_sane(b);
}

TEST(OrderBook, CancelUnknownOrderIsRejectedNotFatal) {
    auto b = make_book();
    EXPECT_FALSE(b.cancel(999999));
    ASSERT_FALSE(b.events().empty());
    EXPECT_EQ(b.events().back().type, EventType::Rejected);
    EXPECT_EQ(b.events().back().reason, RejectReason::UnknownOrder);
    expect_sane(b);
}

TEST(OrderBook, DoubleCancelIsRejectedTheSecondTime) {
    auto b = make_book();
    auto r = add(b, 1, Side::Buy, 100, 10);
    EXPECT_TRUE(b.cancel(r.order_id));
    EXPECT_FALSE(b.cancel(r.order_id));
    expect_sane(b);
}

TEST(OrderBook, DuplicateOrderIdRejected) {
    auto b = make_book();
    b.submit(NewOrder{1, Side::Buy, OrdType::Limit, TIF::GTC, 100, 10, 4242});
    auto dup = b.submit(NewOrder{1, Side::Buy, OrdType::Limit, TIF::GTC, 101, 10, 4242});
    EXPECT_FALSE(dup.accepted);
    EXPECT_EQ(dup.reason, RejectReason::DuplicateOrderId);
    EXPECT_EQ(b.live_orders(), 1u);
    expect_sane(b);
}

TEST(OrderBook, RejectsNonPositiveQuantity) {
    auto b = make_book();
    auto r = add(b, 1, Side::Buy, 100, 0);
    EXPECT_FALSE(r.accepted);
    EXPECT_EQ(r.reason, RejectReason::InvalidQuantity);
    auto r2 = add(b, 1, Side::Buy, 100, -5);
    EXPECT_EQ(r2.reason, RejectReason::InvalidQuantity);
    expect_sane(b);
}

TEST(OrderBook, RejectsPriceOutsideTheBand) {
    auto b = make_book();
    auto lo = add(b, 1, Side::Buy, b.min_price() - 1, 10);
    EXPECT_EQ(lo.reason, RejectReason::PriceOutOfBand);
    auto hi = add(b, 1, Side::Sell, b.max_price() + 1, 10);
    EXPECT_EQ(hi.reason, RejectReason::PriceOutOfBand);
    expect_sane(b);
}

TEST(OrderBook, DepthSnapshotIsOrderedBestFirst) {
    auto b = make_book();
    for (Price p = 95; p <= 100; ++p) add(b, 1, Side::Buy, p, p);
    for (Price p = 101; p <= 106; ++p) add(b, 1, Side::Sell, p, p);

    auto bids = b.depth(Side::Buy, 4);
    ASSERT_EQ(bids.size(), 4u);
    EXPECT_EQ(bids[0].price, 100);
    EXPECT_EQ(bids[3].price, 97);
    for (std::size_t i = 1; i < bids.size(); ++i)
        EXPECT_LT(bids[i].price, bids[i - 1].price);

    auto asks = b.depth(Side::Sell, 4);
    ASSERT_EQ(asks.size(), 4u);
    EXPECT_EQ(asks[0].price, 101);
    for (std::size_t i = 1; i < asks.size(); ++i)
        EXPECT_GT(asks[i].price, asks[i - 1].price);

    // Asking for more levels than exist returns what there is.
    EXPECT_EQ(b.depth(Side::Buy, 100).size(), 6u);
    expect_sane(b);
}

TEST(OrderBook, QueueAheadReportsQuantityInFrontOfYou) {
    auto b = make_book();
    auto first  = add(b, 1, Side::Buy, 100, 10);
    auto second = add(b, 2, Side::Buy, 100, 20);
    auto third  = add(b, 3, Side::Buy, 100, 30);
    EXPECT_EQ(b.queue_ahead(first.order_id), 0);
    EXPECT_EQ(b.queue_ahead(second.order_id), 10);
    EXPECT_EQ(b.queue_ahead(third.order_id), 30);
    EXPECT_EQ(b.queue_ahead(123456), -1);
    expect_sane(b);
}

TEST(OrderBook, ModifyDownSizeKeepsQueuePosition) {
    auto b = make_book();
    auto a = add(b, 1, Side::Buy, 100, 50);
    auto c = add(b, 2, Side::Buy, 100, 50);
    auto res = b.modify(a.order_id, 20, 100);
    EXPECT_TRUE(res.accepted);
    EXPECT_EQ(b.qty_at(Side::Buy, 100), 70);
    // `a` is still in front of `c`.
    EXPECT_EQ(b.queue_ahead(a.order_id), 0);
    EXPECT_EQ(b.queue_ahead(c.order_id), 20);
    expect_sane(b);
}

TEST(OrderBook, ModifyUpSizeLosesQueuePosition) {
    auto b = make_book();
    auto a = add(b, 1, Side::Buy, 100, 50);
    auto c = add(b, 2, Side::Buy, 100, 50);
    b.modify(a.order_id, 80, 100);
    EXPECT_EQ(b.qty_at(Side::Buy, 100), 130);
    // `a` went to the back: everything that was behind it is now ahead.
    EXPECT_EQ(b.queue_ahead(c.order_id), 0);
    EXPECT_EQ(b.queue_ahead(a.order_id), 50);
    expect_sane(b);
}

TEST(OrderBook, ModifyPriceMovesTheOrder) {
    auto b = make_book();
    auto a = add(b, 1, Side::Buy, 100, 50);
    b.modify(a.order_id, 50, 103);
    EXPECT_EQ(b.qty_at(Side::Buy, 100), 0);
    EXPECT_EQ(b.qty_at(Side::Buy, 103), 50);
    EXPECT_EQ(b.best_bid(), 103);
    expect_sane(b);
}

TEST(OrderBook, ModifyToZeroCancels) {
    auto b = make_book();
    auto a = add(b, 1, Side::Buy, 100, 50);
    b.modify(a.order_id, 0, 100);
    EXPECT_FALSE(b.has_order(a.order_id));
    EXPECT_TRUE(b.side_empty(Side::Buy));
    expect_sane(b);
}

TEST(OrderBook, ModifyUnknownOrderIsRejected) {
    auto b = make_book();
    auto res = b.modify(777, 10, 100);
    EXPECT_FALSE(res.accepted);
    EXPECT_EQ(res.reason, RejectReason::UnknownOrder);
    expect_sane(b);
}

TEST(OrderBook, ModifyAcrossTheSpreadMatches) {
    auto b = make_book();
    add(b, 1, Side::Sell, 105, 30);
    auto bid = add(b, 2, Side::Buy, 100, 40);
    // Repricing the bid up through the offer must execute, not rest crossed.
    auto res = b.modify(bid.order_id, 40, 105);
    EXPECT_EQ(res.filled, 30);
    EXPECT_EQ(res.leaves, 10);
    EXPECT_EQ(b.best_bid(), 105);
    EXPECT_EQ(b.best_bid_qty(), 10);
    EXPECT_TRUE(b.side_empty(Side::Sell));
    expect_sane(b);
}

TEST(OrderBook, ClearResetsEverything) {
    auto b = make_book();
    add(b, 1, Side::Buy, 100, 10);
    add(b, 1, Side::Sell, 101, 10);
    b.clear();
    EXPECT_EQ(b.live_orders(), 0u);
    EXPECT_TRUE(b.side_empty(Side::Buy));
    EXPECT_TRUE(b.side_empty(Side::Sell));
    EXPECT_EQ(b.seq(), 0u);
    expect_sane(b);
}

TEST(OrderBook, EngineAssignsMonotonicIdsAndSequenceNumbers) {
    auto b = make_book();
    auto a = add(b, 1, Side::Buy, 100, 10);
    auto c = add(b, 1, Side::Buy, 100, 10);
    EXPECT_LT(a.order_id, c.order_id);
    EXPECT_GT(b.seq(), 0u);

    SeqNum last = 0;
    for (const auto& e : b.events()) {
        EXPECT_GE(e.seq, last);
        last = e.seq;
    }
}

// The published event stream must be strictly increasing in sequence number,
// including when an order fills part of itself and then rests: the fills
// happen first and must be numbered first. Getting this wrong would let a
// downstream consumer reorder an acknowledgement ahead of its own executions.
TEST(OrderBook, EventSequenceIsMonotoneEvenWhenAnOrderFillsThenRests) {
    auto b = make_book();
    add(b, 1, Side::Sell, 100, 10);
    add(b, 2, Side::Sell, 101, 10);
    b.clear_events();

    // Crosses two levels, then rests the remainder at 102.
    auto r = b.submit(NewOrder{9, Side::Buy, OrdType::Limit, TIF::GTC, 102, 50,
                               kInvalidOrderId});
    ASSERT_EQ(r.filled, 20);
    ASSERT_TRUE(r.resting);

    SeqNum last = 0;
    bool saw_fill = false, saw_accept = false;
    for (const auto& e : b.events()) {
        EXPECT_GE(e.seq, last) << "event stream went backwards at " << to_string(e.type);
        last = e.seq;
        if (e.type == EventType::Fill) saw_fill = true;
        if (e.type == EventType::Accepted) {
            saw_accept = true;
            EXPECT_TRUE(saw_fill) << "the ack must not precede its own fills";
        }
    }
    EXPECT_TRUE(saw_fill && saw_accept);
    expect_sane(b);
}

TEST(OrderBook, TotalQuantityMatchesTheSumOfLevels) {
    auto b = make_book();
    Qty expect_bid = 0;
    for (Price p = 90; p < 110; ++p) { add(b, 1, Side::Buy, p, p); expect_bid += p; }
    EXPECT_EQ(b.total_qty(Side::Buy), expect_bid);
    expect_sane(b);
}

// SPDX-License-Identifier: MIT
//
// Property-based and differential testing.
//
// Example-based tests only find the bugs you thought of. A matching engine's
// interesting failures -- a stale bitmap bit after the last order at a level
// is cancelled, a priority inversion after a partial fill, a level whose
// cached quantity drifts from the sum of its orders -- show up under long
// random sequences and are caught by invariants, not by assertions about
// specific outcomes.
//
// Two complementary strategies here:
//   1. randomised operation streams checked against whole-book invariants
//   2. a differential test against a deliberately slow, obviously-correct
//      reference book built from std::map + std::list

#include <gtest/gtest.h>

#include <algorithm>
#include <list>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "lob/order_book.hpp"

using namespace lob;

namespace {

// ---------------------------------------------------------------------------
// Reference implementation. Slow and allocation-happy, but the price-time
// semantics are obvious by inspection, which is exactly what a test oracle
// needs to be.
// ---------------------------------------------------------------------------
class ReferenceBook {
public:
    struct Ord { OrderId id; ClientId client; Qty qty; };
    // bids: highest price first. asks: lowest price first.
    std::map<Price, std::list<Ord>, std::greater<Price>> bids;
    std::map<Price, std::list<Ord>, std::less<Price>>    asks;

    struct TradeRec { Price px; Qty qty; OrderId maker; };

    std::vector<TradeRec> submit(OrderId id, ClientId client, Side side, Price px, Qty qty,
                                 bool ioc) {
        std::vector<TradeRec> out;
        Qty leaves = qty;
        if (side == Side::Buy) {
            while (leaves > 0 && !asks.empty() && asks.begin()->first <= px) {
                auto lvl = asks.begin();
                auto& q = lvl->second;
                while (leaves > 0 && !q.empty()) {
                    Ord& m = q.front();
                    const Qty t = std::min(leaves, m.qty);
                    out.push_back(TradeRec{lvl->first, t, m.id});
                    m.qty -= t;
                    leaves -= t;
                    if (m.qty == 0) q.pop_front();
                }
                if (q.empty()) asks.erase(lvl);
            }
            if (leaves > 0 && !ioc) bids[px].push_back(Ord{id, client, leaves});
        } else {
            while (leaves > 0 && !bids.empty() && bids.begin()->first >= px) {
                auto lvl = bids.begin();
                auto& q = lvl->second;
                while (leaves > 0 && !q.empty()) {
                    Ord& m = q.front();
                    const Qty t = std::min(leaves, m.qty);
                    out.push_back(TradeRec{lvl->first, t, m.id});
                    m.qty -= t;
                    leaves -= t;
                    if (m.qty == 0) q.pop_front();
                }
                if (q.empty()) bids.erase(lvl);
            }
            if (leaves > 0 && !ioc) asks[px].push_back(Ord{id, client, leaves});
        }
        return out;
    }

    bool cancel(OrderId id) {
        auto try_side = [&](auto& book) {
            for (auto it = book.begin(); it != book.end(); ++it) {
                auto& q = it->second;
                for (auto o = q.begin(); o != q.end(); ++o) {
                    if (o->id == id) {
                        q.erase(o);
                        if (q.empty()) book.erase(it);
                        return true;
                    }
                }
            }
            return false;
        };
        return try_side(bids) || try_side(asks);
    }

    Price best_bid() const { return bids.empty() ? kInvalidPrice : bids.begin()->first; }
    Price best_ask() const { return asks.empty() ? kInvalidPrice : asks.begin()->first; }
    Qty qty_at(Side s, Price px) const {
        Qty sum = 0;
        if (s == Side::Buy) {
            auto it = bids.find(px);
            if (it != bids.end()) for (const auto& o : it->second) sum += o.qty;
        } else {
            auto it = asks.find(px);
            if (it != asks.end()) for (const auto& o : it->second) sum += o.qty;
        }
        return sum;
    }
    std::size_t live() const {
        std::size_t n = 0;
        for (const auto& [p, q] : bids) n += q.size();
        for (const auto& [p, q] : asks) n += q.size();
        return n;
    }
};

}  // namespace

// ---------------------------------------------------------------------------
// Property 1: invariants hold after every single operation, forever.
// ---------------------------------------------------------------------------
TEST(Property, InvariantsHoldUnderRandomOperations) {
    BookConfig cfg;
    cfg.stp = STP::None;
    cfg.market_protection = 0;
    OrderBook book(cfg);

    std::mt19937_64 rng(0xC0FFEE);
    std::uniform_int_distribution<Price> px(9900, 10100);
    std::uniform_int_distribution<Qty>   qty(1, 50);
    std::uniform_int_distribution<int>   pick(0, 99);
    std::vector<OrderId> live;

    std::string err;
    for (int step = 0; step < 60000; ++step) {
        book.set_time(step);
        const int roll = pick(rng);
        if (roll < 45 || live.empty()) {
            const Side s = (rng() & 1) ? Side::Buy : Side::Sell;
            const TIF tif = (roll < 5) ? TIF::IOC : TIF::GTC;
            auto r = book.submit(NewOrder{static_cast<ClientId>(rng() % 8), s, OrdType::Limit,
                                          tif, px(rng), qty(rng), kInvalidOrderId});
            if (r.resting) live.push_back(r.order_id);
        } else if (roll < 80) {
            const std::size_t k = rng() % live.size();
            book.cancel(live[k]);
            live[k] = live.back();
            live.pop_back();
        } else if (roll < 92) {
            const std::size_t k = rng() % live.size();
            const OrderId id = live[k];
            const Order* o = book.get_order(id);
            if (o) {
                book.modify(id, qty(rng), px(rng));
            } else {
                live[k] = live.back();
                live.pop_back();
            }
        } else {
            const Side s = (rng() & 1) ? Side::Buy : Side::Sell;
            if (!book.side_empty(opposite(s))) {
                book.submit(NewOrder{99, s, OrdType::Market, TIF::IOC, kInvalidPrice,
                                     qty(rng), kInvalidOrderId});
            }
        }
        book.clear_events();

        // Full structural check every step for the first thousand (cheap while
        // the book is small), then sampled -- the check is O(orders).
        if (step < 1000 || (step & 0xFF) == 0) {
            ASSERT_TRUE(book.check_invariants(&err)) << "step " << step << ": " << err;
        }
        // Purge ids that were consumed by matching.
        if ((step & 0x1FF) == 0) {
            live.erase(std::remove_if(live.begin(), live.end(),
                                      [&](OrderId id) { return !book.has_order(id); }),
                       live.end());
        }
    }
    EXPECT_TRUE(book.check_invariants(&err)) << err;
}

// ---------------------------------------------------------------------------
// Property 2: the fast book agrees with the obvious book, trade for trade.
// ---------------------------------------------------------------------------
TEST(Property, MatchesTheReferenceImplementationTradeForTrade) {
    BookConfig cfg;
    cfg.stp = STP::None;          // the reference has no STP; compare like for like
    cfg.market_protection = 0;
    OrderBook fast(cfg);
    ReferenceBook slow;

    std::mt19937_64 rng(20240614);
    std::uniform_int_distribution<Price> px(995, 1005);   // tight band => lots of crossing
    std::uniform_int_distribution<Qty>   qty(1, 20);
    std::uniform_int_distribution<int>   pick(0, 99);
    std::vector<OrderId> live;

    for (int step = 0; step < 40000; ++step) {
        fast.set_time(step);
        fast.clear_events();

        const int roll = pick(rng);
        if (roll < 70 || live.empty()) {
            const Side s = (rng() & 1) ? Side::Buy : Side::Sell;
            const bool ioc = (roll < 10);
            const Price p = px(rng);
            const Qty q = qty(rng);

            auto r = fast.submit(NewOrder{1, s, OrdType::Limit, ioc ? TIF::IOC : TIF::GTC,
                                          p, q, kInvalidOrderId});
            auto ref_trades = slow.submit(r.order_id, 1, s, p, q, ioc);

            // Same number of prints, same prices, same sizes, same makers, same order.
            const auto& fast_trades = fast.trades();
            ASSERT_EQ(fast_trades.size(), ref_trades.size())
                << "step " << step << " side=" << to_string(s) << " px=" << p << " q=" << q;
            for (std::size_t i = 0; i < ref_trades.size(); ++i) {
                ASSERT_EQ(fast_trades[i].price, ref_trades[i].px) << "step " << step << " i=" << i;
                ASSERT_EQ(fast_trades[i].qty,   ref_trades[i].qty) << "step " << step << " i=" << i;
                ASSERT_EQ(fast_trades[i].maker_id, ref_trades[i].maker)
                    << "step " << step << " i=" << i << " (queue priority diverged)";
            }
            if (r.resting) live.push_back(r.order_id);
        } else {
            const std::size_t k = rng() % live.size();
            const OrderId id = live[k];
            live[k] = live.back();
            live.pop_back();
            const bool a = fast.cancel(id);
            const bool b = slow.cancel(id);
            ASSERT_EQ(a, b) << "step " << step << " cancel " << id;
        }

        ASSERT_EQ(fast.best_bid(), slow.best_bid()) << "step " << step;
        ASSERT_EQ(fast.best_ask(), slow.best_ask()) << "step " << step;
        ASSERT_EQ(fast.live_orders(), slow.live()) << "step " << step;

        if ((step & 0x7F) == 0) {
            for (Price p = 995; p <= 1005; ++p) {
                ASSERT_EQ(fast.qty_at(Side::Buy, p),  slow.qty_at(Side::Buy, p))
                    << "step " << step << " px " << p;
                ASSERT_EQ(fast.qty_at(Side::Sell, p), slow.qty_at(Side::Sell, p))
                    << "step " << step << " px " << p;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Property 3: quantity is conserved. Everything submitted is either resting,
// traded, or explicitly cancelled -- nothing evaporates.
// ---------------------------------------------------------------------------
TEST(Property, QuantityIsConserved) {
    BookConfig cfg;
    cfg.stp = STP::None;
    cfg.market_protection = 0;
    OrderBook book(cfg);

    std::mt19937_64 rng(31415);
    std::uniform_int_distribution<Price> px(1000, 1010);
    std::uniform_int_distribution<Qty>   qty(1, 30);

    Qty submitted = 0, traded_buy = 0, traded_sell = 0, cancelled = 0;
    std::vector<OrderId> live;

    for (int step = 0; step < 30000; ++step) {
        book.set_time(step);
        book.clear_events();

        if ((rng() % 100) < 75 || live.empty()) {
            const Side s = (rng() & 1) ? Side::Buy : Side::Sell;
            const Qty q = qty(rng);
            submitted += q;
            auto r = book.submit(NewOrder{1, s, OrdType::Limit, TIF::GTC, px(rng), q,
                                          kInvalidOrderId});
            if (r.resting) live.push_back(r.order_id);
        } else {
            const std::size_t k = rng() % live.size();
            const OrderId id = live[k];
            live[k] = live.back();
            live.pop_back();
            if (const Order* o = book.get_order(id)) {
                const Qty leaves = o->qty_open;
                if (book.cancel(id)) cancelled += leaves;
            }
        }
        for (const auto& e : book.events()) {
            if (e.type != EventType::Fill) continue;
            if (e.side == Side::Buy) traded_buy += e.qty;
            else                     traded_sell += e.qty;
        }
    }

    // Every trade is reported once from each side, so the two must agree.
    EXPECT_EQ(traded_buy, traded_sell);
    const Qty resting = book.total_qty(Side::Buy) + book.total_qty(Side::Sell);
    // submitted = still resting + bought + sold + cancelled
    EXPECT_EQ(submitted, resting + traded_buy + traded_sell + cancelled);
}

// ---------------------------------------------------------------------------
// Property 4: determinism. The same input stream must produce byte-identical
// output, every time. Without this a backtest is not reproducible and no
// result from it can be trusted.
// ---------------------------------------------------------------------------
TEST(Property, ReplayIsBitwiseDeterministic) {
    auto run_once = [] {
        BookConfig cfg;
        cfg.stp = STP::CancelResting;
        OrderBook book(cfg);
        std::mt19937_64 rng(777);
        std::uniform_int_distribution<Price> px(990, 1010);
        std::uniform_int_distribution<Qty>   qty(1, 25);
        std::vector<std::string> log;
        std::vector<OrderId> live;

        for (int step = 0; step < 20000; ++step) {
            book.set_time(step * 1000);
            book.clear_events();
            if ((rng() % 100) < 70 || live.empty()) {
                const Side s = (rng() & 1) ? Side::Buy : Side::Sell;
                auto r = book.submit(NewOrder{static_cast<ClientId>(rng() % 4), s,
                                              OrdType::Limit, TIF::GTC, px(rng), qty(rng),
                                              kInvalidOrderId});
                if (r.resting) live.push_back(r.order_id);
            } else {
                const std::size_t k = rng() % live.size();
                book.cancel(live[k]);
                live[k] = live.back();
                live.pop_back();
            }
            for (const auto& t : book.trades()) {
                log.push_back(std::to_string(t.seq) + ":" + std::to_string(t.price) + ":" +
                              std::to_string(t.qty) + ":" + std::to_string(t.maker_id) + ":" +
                              std::to_string(t.taker_id));
            }
        }
        return log;
    };

    const auto a = run_once();
    const auto b = run_once();
    ASSERT_FALSE(a.empty()) << "the scenario should generate trades";
    EXPECT_EQ(a, b);
}

// ---------------------------------------------------------------------------
// Property 5: price-time priority, checked directly. Among the orders resting
// at the moment an aggressor arrives, the ones it consumes must be exactly the
// best-priced, and within a price, the earliest-arrived.
// ---------------------------------------------------------------------------
TEST(Property, AggressorAlwaysConsumesTheHighestPriorityOrders) {
    BookConfig cfg;
    cfg.stp = STP::None;
    cfg.market_protection = 0;
    OrderBook book(cfg);

    std::mt19937_64 rng(24680);
    std::uniform_int_distribution<Price> px(1000, 1006);
    std::uniform_int_distribution<Qty>   qty(1, 12);

    for (int round = 0; round < 3000; ++round) {
        // Build a random ask book and remember insertion order per level.
        book.clear();
        std::map<Price, std::vector<OrderId>> queue;
        for (int i = 0; i < 12; ++i) {
            book.set_time(i);
            const Price p = px(rng);
            auto r = book.submit(NewOrder{1, Side::Sell, OrdType::Limit, TIF::GTC, p,
                                          qty(rng), kInvalidOrderId});
            if (r.resting) queue[p].push_back(r.order_id);
        }
        // Flatten into the exact order a taker should consume them.
        std::vector<OrderId> expected;
        for (const auto& [p, ids] : queue)          // std::map => ascending price
            for (OrderId id : ids) expected.push_back(id);

        book.clear_events();
        book.set_time(100);
        book.submit(NewOrder{2, Side::Buy, OrdType::Limit, TIF::IOC, 1006, qty(rng) * 4,
                             kInvalidOrderId});

        // Collect the makers in the order they were hit.
        std::vector<OrderId> hit;
        for (const auto& t : book.trades())
            if (hit.empty() || hit.back() != t.maker_id) hit.push_back(t.maker_id);

        ASSERT_LE(hit.size(), expected.size()) << "round " << round;
        for (std::size_t i = 0; i < hit.size(); ++i) {
            ASSERT_EQ(hit[i], expected[i])
                << "round " << round << ": priority inversion at position " << i;
        }
    }
}

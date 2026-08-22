// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <string>
#include <vector>

#include "lob/bitmap_index.hpp"
#include "lob/events.hpp"
#include "lob/order.hpp"
#include "lob/order_map.hpp"
#include "lob/types.hpp"

namespace lob {

// One resting price level: an intrusive FIFO queue plus cached aggregates.
struct PriceLevel {
    OrderRef      head{kNullRef};
    OrderRef      tail{kNullRef};
    Qty           total_qty{0};
    std::uint32_t order_count{0};

    [[nodiscard]] bool empty() const noexcept { return head == kNullRef; }
};

// Everything needed to submit an order.
struct NewOrder {
    ClientId client{0};
    Side     side{Side::Buy};
    OrdType  type{OrdType::Limit};
    TIF      tif{TIF::GTC};
    Price    price{kInvalidPrice};   // ignored for Market
    Qty      qty{0};
    OrderId  id{kInvalidOrderId};    // 0 => engine assigns the next id
};

struct BookConfig {
    Price       min_price{1};             // lowest representable tick (inclusive)
    // Market-order price protection, in ticks beyond the opposite touch. A
    // market order is converted to a marketable limit at (touch +/- this), so
    // one oversized order cannot sweep the entire book and print a trade
    // hundreds of ticks away. Every major venue does this (CME calls it
    // protection points, Nasdaq market-order price collars); without it a
    // single fat finger relocates the whole market. Set to 0 to disable.
    Price       market_protection{5};
    // Self-trade prevention is a per-venue policy, so it is off unless asked
    // for. Defaulting it ON is a trap: every order submitted without an
    // explicit client id shares the same participant, and the first crossing
    // order silently cancels the resting side instead of trading with it.
    STP         stp{STP::None};
    bool        collect_events{true};     // push ExecReports (off for raw throughput runs)
    bool        collect_trades{true};     // push public tape prints
    std::size_t pool_reserve{1u << 16};
    std::size_t map_reserve {1u << 17};   // pre-size the id index; growing it rehashes
};

// ---------------------------------------------------------------------------
// Single-instrument limit order book with a price-time priority matching
// engine.
//
// Layout
//   * prices are integer ticks mapped to a dense slot: slot = price - min_price
//   * one flat array of PriceLevel shared by both sides -- legal because a
//     matched book is always uncrossed, so no tick is ever both a bid and an
//     ask at rest
//   * two hierarchical bitmaps (one per side) give O(1) best-bid / best-ask
//   * OrderId -> OrderRef through a flat open-addressing map
//   * orders live in a slab pool and carry their own FIFO links
//
// Complexity
//   add resting order      O(1)
//   cancel                 O(1)   (hash lookup + list splice + maybe bitmap clear)
//   modify (qty down)      O(1)   in place, priority preserved
//   modify (price/qty up)  O(1)   cancel + re-add at the back of the new queue
//   match                  O(k)   in the number of resting orders actually consumed
//   best bid/ask           O(1)
//
// Determinism: integer arithmetic only, FIFO within a level, and a monotone
// engine sequence number on every accepted event. The same input stream always
// produces byte-identical output.
// ---------------------------------------------------------------------------
class OrderBook {
public:
    static constexpr std::size_t kNumSlots = BitmapIndex::kCapacity;

    explicit OrderBook(BookConfig cfg = {})
        : cfg_(cfg), pool_(cfg.pool_reserve), order_map_(cfg.map_reserve),
          levels_(kNumSlots) {
        events_.reserve(1024);
        trades_.reserve(1024);
    }

    // -- configuration -------------------------------------------------------
    [[nodiscard]] const BookConfig& config() const noexcept { return cfg_; }
    void set_stp(STP s) noexcept { cfg_.stp = s; }
    void set_collect_events(bool b) noexcept { cfg_.collect_events = b; }
    void set_collect_trades(bool b) noexcept { cfg_.collect_trades = b; }

    // -- clocking ------------------------------------------------------------
    // The engine timestamps events from a caller-driven clock so that replays
    // and simulations are reproducible independent of wall time.
    void set_time(Ts t) noexcept { now_ = t; }
    [[nodiscard]] Ts now() const noexcept { return now_; }
    [[nodiscard]] SeqNum seq() const noexcept { return seq_; }

    // -- event buffers -------------------------------------------------------
    [[nodiscard]] const std::vector<ExecReport>& events() const noexcept { return events_; }
    [[nodiscard]] const std::vector<Trade>&      trades() const noexcept { return trades_; }
    void clear_events() noexcept { events_.clear(); trades_.clear(); }

    // =======================================================================
    // Order entry
    // =======================================================================
    SubmitResult submit(const NewOrder& req) {
        SubmitResult res;
        res.order_id = (req.id == kInvalidOrderId) ? next_id() : req.id;

        if (req.qty <= 0) return reject(res, req, RejectReason::InvalidQuantity);
        if (order_map_.find(res.order_id) != kNullRef)
            return reject(res, req, RejectReason::DuplicateOrderId);

        // A market order is a limit order priced through the whole band; that
        // keeps one matching path instead of two.
        const bool is_market = (req.type == OrdType::Market);
        Price limit_px = req.price;
        if (is_market) {
            if (side_empty(opposite(req.side)))
                return reject(res, req, RejectReason::MarketOrderNoLiquidity);
            if (cfg_.market_protection > 0) {
                limit_px = (req.side == Side::Buy)
                    ? std::min<Price>(max_price(), top_.ask_px + cfg_.market_protection)
                    : std::max<Price>(cfg_.min_price, top_.bid_px - cfg_.market_protection);
            } else {
                limit_px = (req.side == Side::Buy) ? max_price() : cfg_.min_price;
            }
        }

        if (!is_market && !price_in_band(limit_px))
            return reject(res, req, RejectReason::PriceOutOfBand);

        // --- pre-trade checks that must not mutate the book ------------------
        if (req.tif == TIF::PostOnly && would_cross(req.side, limit_px))
            return reject(res, req, RejectReason::PostOnlyWouldCross);

        if (req.tif == TIF::FOK &&
            available_against(req.side, limit_px, req.client) < req.qty)
            return reject(res, req, RejectReason::FillOrKillUnfillable);

        // Arrival sequence: identifies this inbound message and breaks ties
        // between orders that reach the engine in the same nanosecond. It is
        // NOT the sequence number the resulting events carry -- those are
        // drawn as each event is emitted, so the published stream stays
        // strictly increasing even when an order fills before it rests.
        ++seq_;
        const SeqNum arrival_seq = seq_;

        // --- cross against the far side --------------------------------------
        Qty leaves = req.qty;
        bool taker_stp_killed = false;
        match(req, res.order_id, limit_px, leaves, res, taker_stp_killed);

        res.filled = req.qty - leaves;
        res.leaves = leaves;
        res.accepted = true;

        const bool wants_rest = (req.tif == TIF::GTC || req.tif == TIF::PostOnly) && !is_market;

        if (leaves > 0 && wants_rest && !taker_stp_killed) {
            rest_order(req, res.order_id, limit_px, leaves, arrival_seq);
            res.resting = true;
            emit(EventType::Accepted, ++seq_, res.order_id, kInvalidOrderId, req.client, 0,
                 req.side, limit_px, req.qty, leaves, false, RejectReason::None);
        } else if (leaves > 0) {
            // IOC / FOK / market remainder, or an STP-killed aggressor.
            const RejectReason why = taker_stp_killed ? RejectReason::SelfTradePrevented
                                                      : RejectReason::None;
            emit(EventType::Canceled, ++seq_, res.order_id, kInvalidOrderId, req.client, 0,
                 req.side, limit_px, leaves, 0, false, why);
            res.leaves = leaves;
            res.resting = false;
        }
        refresh_top();
        return res;
    }

    // Cancel a resting order. O(1). Returns false if the id is unknown (already
    // filled, already cancelled, or never existed) -- a normal race at a real
    // venue, not an error.
    bool cancel(OrderId id) {
        const OrderRef ref = order_map_.find(id);
        if (ref == kNullRef) {
            emit(EventType::Rejected, ++seq_, id, kInvalidOrderId, 0, 0, Side::Buy,
                 kInvalidPrice, 0, 0, false, RejectReason::UnknownOrder);
            return false;
        }
        Order& o = pool_[ref];
        const Qty leaves = o.qty_open;
        const Side side = o.side;
        const Price px = o.price;
        const ClientId cl = o.client;
        unlink(ref);
        order_map_.erase(id);
        pool_.release(ref);
        emit(EventType::Canceled, ++seq_, id, kInvalidOrderId, cl, 0, side, px, leaves, 0,
             false, RejectReason::None);
        refresh_top();
        return true;
    }

    // Modify (cancel/replace). Exchange-standard priority rules:
    //   * quantity strictly decreased at the same price -> keeps queue position
    //   * price change, or quantity increase           -> goes to the back of
    //     the (new) queue, and may cross the spread
    // `new_qty` is the desired remaining open quantity.
    SubmitResult modify(OrderId id, Qty new_qty, Price new_price) {
        SubmitResult res;
        res.order_id = id;
        const OrderRef ref = order_map_.find(id);
        if (ref == kNullRef) {
            res.reason = RejectReason::UnknownOrder;
            emit(EventType::Rejected, ++seq_, id, kInvalidOrderId, 0, 0, Side::Buy,
                 kInvalidPrice, 0, 0, false, RejectReason::UnknownOrder);
            return res;
        }
        if (new_qty <= 0) {
            cancel(id);
            res.accepted = true;
            return res;
        }
        Order& o = pool_[ref];
        if (!price_in_band(new_price)) {
            res.reason = RejectReason::PriceOutOfBand;
            emit(EventType::Rejected, ++seq_, id, kInvalidOrderId, o.client, 0, o.side,
                 new_price, new_qty, o.qty_open, false, RejectReason::PriceOutOfBand);
            return res;
        }

        if (new_price == o.price && new_qty < o.qty_open) {
            // Priority-preserving down-size.
            const Qty delta = o.qty_open - new_qty;
            o.qty_open = new_qty;
            levels_[slot_of(o.price)].total_qty -= delta;
            res.accepted = true;
            res.leaves = new_qty;
            res.resting = true;
            emit(EventType::Replaced, ++seq_, id, kInvalidOrderId, o.client, 0, o.side,
                 o.price, new_qty, new_qty, false, RejectReason::None);
            refresh_top();
            return res;
        }

        // Everything else is a true cancel/replace: lose priority, re-enter.
        const NewOrder repl{o.client, o.side, OrdType::Limit, o.tif, new_price, new_qty,
                            kInvalidOrderId};
        unlink(ref);
        order_map_.erase(id);
        pool_.release(ref);
        SubmitResult sub = submit_replacement(repl, id);
        return sub;
    }

    // =======================================================================
    // Book state / market data
    // =======================================================================
    [[nodiscard]] const TopOfBook& top() const noexcept { return top_; }

    [[nodiscard]] Price best_bid() const noexcept { return top_.bid_px; }
    [[nodiscard]] Price best_ask() const noexcept { return top_.ask_px; }
    [[nodiscard]] Qty   best_bid_qty() const noexcept { return top_.bid_qty; }
    [[nodiscard]] Qty   best_ask_qty() const noexcept { return top_.ask_qty; }

    [[nodiscard]] bool side_empty(Side s) const noexcept {
        return (s == Side::Buy ? bids_ : asks_).empty();
    }
    [[nodiscard]] std::size_t num_price_levels(Side s) const noexcept {
        return (s == Side::Buy ? bids_ : asks_).count();
    }
    [[nodiscard]] std::size_t live_orders() const noexcept { return pool_.live(); }

    [[nodiscard]] Qty qty_at(Side s, Price px) const noexcept {
        if (!price_in_band(px)) return 0;
        const std::size_t slot = slot_of(px);
        if (!(s == Side::Buy ? bids_ : asks_).test(slot)) return 0;
        return levels_[slot].total_qty;
    }
    [[nodiscard]] std::uint32_t orders_at(Side s, Price px) const noexcept {
        if (!price_in_band(px)) return 0;
        const std::size_t slot = slot_of(px);
        if (!(s == Side::Buy ? bids_ : asks_).test(slot)) return 0;
        return levels_[slot].order_count;
    }

    struct Level { Price price; Qty qty; std::uint32_t orders; };

    // Top `depth` price levels of one side, best first. O(depth).
    [[nodiscard]] std::vector<Level> depth(Side s, std::size_t levels) const {
        std::vector<Level> out;
        out.reserve(levels);
        const BitmapIndex& bm = (s == Side::Buy) ? bids_ : asks_;
        std::size_t slot = (s == Side::Buy) ? bm.find_max() : bm.find_min();
        while (slot != BitmapIndex::kNone && out.size() < levels) {
            const PriceLevel& lvl = levels_[slot];
            out.push_back(Level{price_of(slot), lvl.total_qty, lvl.order_count});
            slot = (s == Side::Buy) ? bm.prev_below(slot) : bm.next_above(slot);
        }
        return out;
    }

    // Queue position of an order: quantity ahead of it at its own price level.
    // This is the number that actually decides whether a passive quote gets
    // filled, so the backtester needs it.
    [[nodiscard]] Qty queue_ahead(OrderId id) const {
        const OrderRef ref = order_map_.find(id);
        if (ref == kNullRef) return -1;
        const Order& target = pool_[ref];
        Qty ahead = 0;
        for (OrderRef r = levels_[slot_of(target.price)].head; r != kNullRef && r != ref;
             r = pool_[r].next) {
            ahead += pool_[r].qty_open;
        }
        return ahead;
    }

    [[nodiscard]] bool has_order(OrderId id) const noexcept {
        return order_map_.find(id) != kNullRef;
    }
    [[nodiscard]] const Order* get_order(OrderId id) const noexcept {
        const OrderRef ref = order_map_.find(id);
        return ref == kNullRef ? nullptr : &pool_[ref];
    }

    [[nodiscard]] Price min_price() const noexcept { return cfg_.min_price; }
    [[nodiscard]] Price max_price() const noexcept {
        return cfg_.min_price + static_cast<Price>(kNumSlots) - 1;
    }
    [[nodiscard]] bool price_in_band(Price p) const noexcept {
        return p >= cfg_.min_price && p <= max_price();
    }

    // Total resting quantity on a side. O(levels) -- diagnostics, not hot path.
    [[nodiscard]] Qty total_qty(Side s) const {
        Qty sum = 0;
        const BitmapIndex& bm = (s == Side::Buy) ? bids_ : asks_;
        for (std::size_t slot = bm.find_min(); slot != BitmapIndex::kNone;
             slot = bm.next_above(slot)) {
            sum += levels_[slot].total_qty;
        }
        return sum;
    }

    void clear() {
        pool_.reset();
        order_map_.clear();
        // Reset only the levels that are actually occupied. Blanking the whole
        // array would touch 6 MB every time, which turns a reset into the most
        // expensive operation in the engine -- and tests reset constantly.
        for (int s = 0; s < 2; ++s) {
            const BitmapIndex& bm = (s == 0) ? bids_ : asks_;
            for (std::size_t slot = bm.find_min(); slot != BitmapIndex::kNone;
                 slot = bm.next_above(slot)) {
                levels_[slot] = PriceLevel{};
            }
        }
        bids_.clear_all();
        asks_.clear_all();
        events_.clear();
        trades_.clear();
        top_ = TopOfBook{};
        seq_ = 0;
        next_id_ = 1;
    }

    // Full internal consistency check. Used by the property tests and the
    // fuzz harness; O(orders).
    [[nodiscard]] bool check_invariants(std::string* err = nullptr) const;

private:
    // -- slot <-> price ------------------------------------------------------
    [[nodiscard]] std::size_t slot_of(Price p) const noexcept {
        return static_cast<std::size_t>(p - cfg_.min_price);
    }
    [[nodiscard]] Price price_of(std::size_t slot) const noexcept {
        return cfg_.min_price + static_cast<Price>(slot);
    }

    [[nodiscard]] OrderId next_id() noexcept { return next_id_++; }

    SubmitResult reject(SubmitResult res, const NewOrder& req, RejectReason why) {
        res.reason = why;
        res.accepted = false;
        res.leaves = 0;
        emit(EventType::Rejected, ++seq_, res.order_id, kInvalidOrderId, req.client, 0,
             req.side, req.price, req.qty, 0, false, why);
        return res;
    }

    void emit(EventType type, SeqNum s, OrderId oid, OrderId contra, ClientId cl,
              ClientId contra_cl, Side side, Price px, Qty qty, Qty leaves, bool aggressor,
              RejectReason why) {
        if (!cfg_.collect_events) return;
        ExecReport r;
        r.seq = s; r.ts = now_; r.order_id = oid; r.contra_id = contra;
        r.client = cl; r.contra_client = contra_cl;
        r.price = px; r.qty = qty; r.leaves = leaves;
        r.type = type; r.side = side; r.aggressor = aggressor; r.reason = why;
        events_.push_back(r);
    }

    [[nodiscard]] bool would_cross(Side side, Price px) const noexcept {
        if (side == Side::Buy) {
            return top_.has_ask() && px >= top_.ask_px;
        }
        return top_.has_bid() && px <= top_.bid_px;
    }

    // Liquidity an aggressor at `px` could actually take, given the venue's
    // self-trade-prevention policy. Read-only; used for the fill-or-kill
    // pre-check, which must not mutate the book.
    //
    // The policy changes the answer, and getting this wrong breaks the
    // all-or-nothing guarantee:
    //   CancelResting  own resting orders are pulled aside, so the aggressor
    //                  skips them and carries on -- they simply do not count.
    //   CancelTaker /  the first own order encountered kills the rest of the
    //   CancelBoth     aggressor, so nothing beyond that point is reachable
    //                  and the scan has to stop there.
    [[nodiscard]] Qty available_against(Side side, Price px, ClientId taker) const {
        const BitmapIndex& bm = (side == Side::Buy) ? asks_ : bids_;
        const bool skip_own  = (cfg_.stp == STP::CancelResting);
        const bool stop_at_own = (cfg_.stp == STP::CancelTaker || cfg_.stp == STP::CancelBoth);
        Qty sum = 0;
        std::size_t slot = (side == Side::Buy) ? bm.find_min() : bm.find_max();
        while (slot != BitmapIndex::kNone) {
            const Price lvl_px = price_of(slot);
            if (side == Side::Buy ? (lvl_px > px) : (lvl_px < px)) break;
            if (cfg_.stp == STP::None) {
                sum += levels_[slot].total_qty;
            } else {
                for (OrderRef r = levels_[slot].head; r != kNullRef; r = pool_[r].next) {
                    if (pool_[r].client == taker) {
                        if (stop_at_own) return sum;
                        if (skip_own) continue;
                    }
                    sum += pool_[r].qty_open;
                }
            }
            slot = (side == Side::Buy) ? bm.next_above(slot) : bm.prev_below(slot);
        }
        return sum;
    }

    // -- intrusive level list ------------------------------------------------
    void link_back(std::size_t slot, OrderRef ref) {
        PriceLevel& lvl = levels_[slot];
        Order& o = pool_[ref];
        o.prev = lvl.tail;
        o.next = kNullRef;
        if (lvl.tail != kNullRef) pool_[lvl.tail].next = ref;
        else                      lvl.head = ref;
        lvl.tail = ref;
        lvl.total_qty += o.qty_open;
        ++lvl.order_count;
        o.resting = true;
        if (lvl.order_count == 1) {
            (o.side == Side::Buy ? bids_ : asks_).set(slot);
        }
    }

    void unlink(OrderRef ref) {
        Order& o = pool_[ref];
        if (!o.resting) return;
        const std::size_t slot = slot_of(o.price);
        PriceLevel& lvl = levels_[slot];
        if (o.prev != kNullRef) pool_[o.prev].next = o.next;
        else                    lvl.head = o.next;
        if (o.next != kNullRef) pool_[o.next].prev = o.prev;
        else                    lvl.tail = o.prev;
        lvl.total_qty -= o.qty_open;
        --lvl.order_count;
        o.resting = false;
        o.prev = o.next = kNullRef;
        if (lvl.order_count == 0) {
            lvl.total_qty = 0;   // defensive: exact zero, no drift
            (o.side == Side::Buy ? bids_ : asks_).clear(slot);
        }
    }

    void rest_order(const NewOrder& req, OrderId oid, Price px, Qty leaves, SeqNum s) {
        const OrderRef ref = pool_.acquire();
        Order& o = pool_[ref];
        o.id = oid;
        o.qty_open = leaves;
        o.qty_orig = req.qty;
        o.ts_entry = now_;
        o.seq = s;
        o.price = px;
        o.client = req.client;
        o.side = req.side;
        o.tif = req.tif;
        order_map_.insert(oid, ref);
        link_back(slot_of(px), ref);
    }

    // Re-submit the surviving half of a modify under the original order id.
    SubmitResult submit_replacement(const NewOrder& repl, OrderId keep_id) {
        NewOrder r = repl;
        r.id = keep_id;
        SubmitResult res = submit(r);
        if (res.accepted && cfg_.collect_events && !events_.empty()) {
            // Relabel the terminal ack as a Replace so downstream sees one
            // logical amend rather than a cancel followed by a new order.
            for (auto it = events_.rbegin(); it != events_.rend(); ++it) {
                if (it->order_id == keep_id && it->type == EventType::Accepted) {
                    it->type = EventType::Replaced;
                    break;
                }
                if (it->type == EventType::Fill) break;
            }
        }
        return res;
    }

    // -- the matching loop ---------------------------------------------------
    void match(const NewOrder& req, OrderId taker_id, Price limit_px, Qty& leaves,
               SubmitResult& res, bool& taker_killed) {
        const Side taker_side = req.side;
        BitmapIndex& bm = (taker_side == Side::Buy) ? asks_ : bids_;

        while (leaves > 0) {
            const std::size_t slot =
                (taker_side == Side::Buy) ? bm.find_min() : bm.find_max();
            if (slot == BitmapIndex::kNone) break;
            const Price lvl_px = price_of(slot);
            // Price priority: stop as soon as the best contra level is worse
            // than the aggressor's limit.
            if (taker_side == Side::Buy ? (lvl_px > limit_px) : (lvl_px < limit_px)) break;

            PriceLevel& lvl = levels_[slot];
            // Time priority: always consume from the head of the FIFO.
            while (leaves > 0 && lvl.head != kNullRef) {
                const OrderRef mref = lvl.head;
                Order& maker = pool_[mref];

                if (cfg_.stp != STP::None && maker.client == req.client) {
                    handle_stp(mref, maker, leaves, taker_id, req, taker_killed);
                    if (taker_killed) return;
                    continue;   // resting order was pulled; look at the new head
                }

                const Qty traded = std::min(leaves, maker.qty_open);
                maker.qty_open -= traded;
                lvl.total_qty  -= traded;
                leaves         -= traded;
                res.notional   += static_cast<std::int64_t>(lvl_px) * traded;

                ++seq_;
                // Trade price is the resting order's price: the passive side
                // sets the price, and the aggressor gets any improvement.
                emit(EventType::Fill, seq_, maker.id, taker_id, maker.client, req.client,
                     maker.side, lvl_px, traded, maker.qty_open, false, RejectReason::None);
                emit(EventType::Fill, seq_, taker_id, maker.id, req.client, maker.client,
                     taker_side, lvl_px, traded, leaves, true, RejectReason::None);
                if (cfg_.collect_trades) {
                    trades_.push_back(Trade{seq_, now_, lvl_px, traded, taker_side,
                                            maker.id, taker_id});
                }

                if (maker.qty_open == 0) {
                    const OrderId mid = maker.id;
                    unlink(mref);
                    order_map_.erase(mid);
                    pool_.release(mref);
                }
            }
        }
    }

    void handle_stp(OrderRef mref, Order& maker, Qty& leaves, OrderId taker_id,
                    const NewOrder& req, bool& taker_killed) {
        const bool kill_resting = (cfg_.stp == STP::CancelResting || cfg_.stp == STP::CancelBoth);
        const bool kill_taker   = (cfg_.stp == STP::CancelTaker   || cfg_.stp == STP::CancelBoth);
        if (kill_resting) {
            const OrderId mid = maker.id;
            const Qty mleaves = maker.qty_open;
            const Price mpx = maker.price;
            const Side mside = maker.side;
            const ClientId mcl = maker.client;
            unlink(mref);
            order_map_.erase(mid);
            pool_.release(mref);
            emit(EventType::Canceled, ++seq_, mid, kInvalidOrderId, mcl, 0, mside, mpx,
                 mleaves, 0, false, RejectReason::SelfTradePrevented);
        }
        // NOTE: `leaves` is deliberately left untouched. Zeroing it here would
        // make submit() compute filled = qty - leaves = qty and report the whole
        // order as executed when in fact none of it traded. The caller sees
        // taker_killed and emits the cancellation for the remainder itself.
        if (kill_taker) taker_killed = true;
        (void)leaves;
        (void)taker_id;
    }

    void refresh_top() noexcept {
        const std::size_t b = bids_.find_max();
        const std::size_t a = asks_.find_min();
        if (b == BitmapIndex::kNone) { top_.bid_px = kInvalidPrice; top_.bid_qty = 0; }
        else { top_.bid_px = price_of(b); top_.bid_qty = levels_[b].total_qty; }
        if (a == BitmapIndex::kNone) { top_.ask_px = kInvalidPrice; top_.ask_qty = 0; }
        else { top_.ask_px = price_of(a); top_.ask_qty = levels_[a].total_qty; }
    }

    BookConfig              cfg_;
    OrderPool               pool_;
    OrderMap                order_map_;
    std::vector<PriceLevel> levels_;
    BitmapIndex             bids_;
    BitmapIndex             asks_;
    TopOfBook               top_;
    std::vector<ExecReport> events_;
    std::vector<Trade>      trades_;
    Ts                      now_{0};
    SeqNum                  seq_{0};
    OrderId                 next_id_{1};
};

}  // namespace lob

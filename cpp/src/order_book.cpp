// SPDX-License-Identifier: MIT
#include "lob/order_book.hpp"

#include <sstream>
#include <unordered_set>

namespace lob {

// ---------------------------------------------------------------------------
// Whole-book consistency check. Every structural claim the fast paths rely on
// is asserted here, so the property tests can call it after each operation and
// catch a corrupted level list or a stale bitmap bit the moment it happens
// rather than 10,000 events later.
// ---------------------------------------------------------------------------
bool OrderBook::check_invariants(std::string* err) const {
    std::ostringstream os;
    auto fail = [&](const std::string& msg) {
        if (err) *err = msg;
        return false;
    };

    std::size_t counted_orders = 0;
    std::unordered_set<OrderId> seen_ids;

    for (int s = 0; s < 2; ++s) {
        const Side side = (s == 0) ? Side::Buy : Side::Sell;
        const BitmapIndex& bm = (s == 0) ? bids_ : asks_;

        for (std::size_t slot = bm.find_min(); slot != BitmapIndex::kNone;
             slot = bm.next_above(slot)) {
            const PriceLevel& lvl = levels_[slot];
            if (lvl.head == kNullRef || lvl.order_count == 0) {
                os << "bitmap bit set for empty level at slot " << slot;
                return fail(os.str());
            }
            Qty sum = 0;
            std::uint32_t n = 0;
            OrderRef prev = kNullRef;
            for (OrderRef r = lvl.head; r != kNullRef; r = pool_[r].next) {
                const Order& o = pool_[r];
                if (o.prev != prev) {
                    os << "broken back-link at order " << o.id;
                    return fail(os.str());
                }
                if (!o.resting)          { os << "order " << o.id << " in list but not resting"; return fail(os.str()); }
                if (o.side != side)      { os << "order " << o.id << " on the wrong side"; return fail(os.str()); }
                if (o.price != price_of(slot)) {
                    os << "order " << o.id << " price " << o.price << " != level price "
                       << price_of(slot);
                    return fail(os.str());
                }
                if (o.qty_open <= 0)     { os << "order " << o.id << " resting with qty " << o.qty_open; return fail(os.str()); }
                if (o.qty_open > o.qty_orig) { os << "order " << o.id << " open > original"; return fail(os.str()); }
                if (!seen_ids.insert(o.id).second) {
                    os << "duplicate order id " << o.id << " in the book";
                    return fail(os.str());
                }
                if (order_map_.find(o.id) != r) {
                    os << "order " << o.id << " not indexed to its own slot";
                    return fail(os.str());
                }
                sum += o.qty_open;
                ++n;
                prev = r;
                if (n > 1u << 24) return fail("cycle detected in level list");
            }
            if (lvl.tail != prev)        { os << "tail mismatch at slot " << slot; return fail(os.str()); }
            if (sum != lvl.total_qty) {
                os << "level qty " << lvl.total_qty << " != sum of orders " << sum
                   << " at slot " << slot;
                return fail(os.str());
            }
            if (n != lvl.order_count) {
                os << "level order_count " << lvl.order_count << " != " << n;
                return fail(os.str());
            }
            counted_orders += n;
        }
    }

    if (counted_orders != order_map_.size()) {
        os << "index holds " << order_map_.size() << " ids but " << counted_orders
           << " orders are linked";
        return fail(os.str());
    }
    if (counted_orders != pool_.live()) {
        os << "pool has " << pool_.live() << " live slots but " << counted_orders
           << " orders are linked";
        return fail(os.str());
    }

    // The book must never be crossed at rest: every buy price strictly below
    // every sell price.
    const std::size_t b = bids_.find_max();
    const std::size_t a = asks_.find_min();
    if (b != BitmapIndex::kNone && a != BitmapIndex::kNone && price_of(b) >= price_of(a)) {
        os << "book is crossed: bid " << price_of(b) << " >= ask " << price_of(a);
        return fail(os.str());
    }

    // Cached top-of-book must agree with the bitmaps.
    const Price want_bid = (b == BitmapIndex::kNone) ? kInvalidPrice : price_of(b);
    const Price want_ask = (a == BitmapIndex::kNone) ? kInvalidPrice : price_of(a);
    if (top_.bid_px != want_bid || top_.ask_px != want_ask) {
        os << "cached top-of-book is stale";
        return fail(os.str());
    }
    if (want_bid != kInvalidPrice && top_.bid_qty != levels_[b].total_qty)
        return fail("cached bid qty is stale");
    if (want_ask != kInvalidPrice && top_.ask_qty != levels_[a].total_qty)
        return fail("cached ask qty is stale");

    if (err) err->clear();
    return true;
}

}  // namespace lob

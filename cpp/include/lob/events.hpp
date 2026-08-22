// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <string_view>

#include "lob/types.hpp"

namespace lob {

enum class EventType : std::uint8_t {
    Accepted = 0,   // order acknowledged and (possibly) resting
    Rejected,       // order refused, never entered the book
    Fill,           // (partial) execution
    Canceled,       // removed by request, IOC remainder, or STP
    Replaced,       // modify applied
};

inline constexpr std::string_view to_string(EventType e) noexcept {
    switch (e) {
        case EventType::Accepted: return "ACCEPTED";
        case EventType::Rejected: return "REJECTED";
        case EventType::Fill:     return "FILL";
        case EventType::Canceled: return "CANCELED";
        case EventType::Replaced: return "REPLACED";
    }
    return "?";
}

// ---------------------------------------------------------------------------
// One private execution report, per order per state change. POD so it can be
// batched into a vector and memcpy'd across the pybind boundary.
// ---------------------------------------------------------------------------
struct ExecReport {
    SeqNum       seq{0};
    Ts           ts{0};
    OrderId      order_id{kInvalidOrderId};
    OrderId      contra_id{kInvalidOrderId};  // Fill only: the other side's order
    ClientId     client{0};
    ClientId     contra_client{0};
    Price        price{kInvalidPrice};        // Fill: trade price. Else: order price.
    Qty          qty{0};                      // Fill: executed qty. Else: order qty.
    Qty          leaves{0};                   // remaining open qty after this event
    EventType    type{EventType::Accepted};
    Side         side{Side::Buy};
    bool         aggressor{false};            // Fill only: this order removed liquidity
    RejectReason reason{RejectReason::None};
};

// Public tape print -- what the market data feed would publish.
struct Trade {
    SeqNum  seq{0};
    Ts      ts{0};
    Price   price{kInvalidPrice};
    Qty     qty{0};
    Side    aggressor_side{Side::Buy};   // sign of the trade, for order-flow stats
    OrderId maker_id{kInvalidOrderId};
    OrderId taker_id{kInvalidOrderId};
};

// Top-of-book snapshot after an event -- the L1 feed.
struct TopOfBook {
    Price bid_px{kInvalidPrice};
    Price ask_px{kInvalidPrice};
    Qty   bid_qty{0};
    Qty   ask_qty{0};

    [[nodiscard]] bool has_bid() const noexcept { return bid_px != kInvalidPrice; }
    [[nodiscard]] bool has_ask() const noexcept { return ask_px != kInvalidPrice; }
    [[nodiscard]] bool two_sided() const noexcept { return has_bid() && has_ask(); }
    [[nodiscard]] Price spread() const noexcept {
        return two_sided() ? (ask_px - bid_px) : 0;
    }
};

// Result of submitting one order (the synchronous return; the detailed
// per-execution reports land in the book's event buffer).
struct SubmitResult {
    OrderId      order_id{kInvalidOrderId};
    Qty          filled{0};
    Qty          leaves{0};
    std::int64_t notional{0};      // sum(price * qty) over the fills, in ticks*lots
    bool         accepted{false};
    bool         resting{false};
    RejectReason reason{RejectReason::None};

    // Volume-weighted average fill price in ticks (0 if nothing traded).
    [[nodiscard]] double avg_fill_px() const noexcept {
        return filled > 0 ? static_cast<double>(notional) / static_cast<double>(filled) : 0.0;
    }
};

}  // namespace lob

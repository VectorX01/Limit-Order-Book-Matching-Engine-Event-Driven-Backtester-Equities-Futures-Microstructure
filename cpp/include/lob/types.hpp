// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <limits>
#include <string_view>

namespace lob {

// ---------------------------------------------------------------------------
// Fixed-point money. All prices are integer ticks; the book never sees a float.
// This is what real matching engines do: floating point makes matching
// non-deterministic across compilers/platforms and breaks exact price equality.
// ---------------------------------------------------------------------------
using Price   = std::int32_t;   // price in ticks (tick size lives in the venue config)
using Qty     = std::int64_t;   // quantity in lots
using OrderId = std::uint64_t;  // exchange-assigned, monotonically increasing
using ClientId= std::uint32_t;  // participant / trading account (for self-trade prevention)
using SeqNum  = std::uint64_t;  // engine sequence number, one per accepted event
using Ts      = std::int64_t;   // nanoseconds since epoch (simulated or wall clock)

inline constexpr Price kInvalidPrice = std::numeric_limits<Price>::min();
inline constexpr OrderId kInvalidOrderId = 0;

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };

inline constexpr Side opposite(Side s) noexcept {
    return s == Side::Buy ? Side::Sell : Side::Buy;
}
inline constexpr int sign_of(Side s) noexcept { return s == Side::Buy ? +1 : -1; }
inline constexpr std::string_view to_string(Side s) noexcept {
    return s == Side::Buy ? "BUY" : "SELL";
}

// Order type -----------------------------------------------------------------
enum class OrdType : std::uint8_t {
    Limit  = 0,
    Market = 1,
};

// Time in force --------------------------------------------------------------
enum class TIF : std::uint8_t {
    GTC      = 0,  // rest until cancelled
    IOC      = 1,  // fill what you can, cancel the rest
    FOK      = 2,  // all-or-nothing, immediately
    PostOnly = 3,  // reject if it would take liquidity (maker-only)
};

// Self-trade prevention ------------------------------------------------------
// When an incoming order would match resting liquidity from the same ClientId.
enum class STP : std::uint8_t {
    None         = 0,  // allow the wash trade (used only in tests)
    CancelResting= 1,  // cancel the resting order, aggressor continues  (a.k.a. cancel-oldest)
    CancelTaker  = 2,  // cancel remainder of the aggressor              (a.k.a. cancel-newest)
    CancelBoth   = 3,
};

// Reasons an order can be rejected or removed --------------------------------
enum class RejectReason : std::uint8_t {
    None = 0,
    UnknownOrder,        // cancel/modify for an id the book never had (or already gone)
    DuplicateOrderId,
    PriceOutOfBand,      // outside the engine's representable tick range
    InvalidQuantity,
    PostOnlyWouldCross,
    FillOrKillUnfillable,
    MarketOrderNoLiquidity,
    SelfTradePrevented,
};

inline constexpr std::string_view to_string(RejectReason r) noexcept {
    switch (r) {
        case RejectReason::None:                  return "NONE";
        case RejectReason::UnknownOrder:          return "UNKNOWN_ORDER";
        case RejectReason::DuplicateOrderId:      return "DUPLICATE_ORDER_ID";
        case RejectReason::PriceOutOfBand:        return "PRICE_OUT_OF_BAND";
        case RejectReason::InvalidQuantity:       return "INVALID_QUANTITY";
        case RejectReason::PostOnlyWouldCross:    return "POST_ONLY_WOULD_CROSS";
        case RejectReason::FillOrKillUnfillable:  return "FOK_UNFILLABLE";
        case RejectReason::MarketOrderNoLiquidity:return "MARKET_NO_LIQUIDITY";
        case RejectReason::SelfTradePrevented:    return "SELF_TRADE_PREVENTED";
    }
    return "?";
}

// Cache line, for padding hot structures.
inline constexpr std::size_t kCacheLine = 64;

}  // namespace lob

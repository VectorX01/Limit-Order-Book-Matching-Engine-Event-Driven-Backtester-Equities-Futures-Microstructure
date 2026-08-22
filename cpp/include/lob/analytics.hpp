// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <deque>
#include <vector>

#include "lob/events.hpp"
#include "lob/order_book.hpp"
#include "lob/types.hpp"

namespace lob {

// ---------------------------------------------------------------------------
// Point-in-time microstructure state, all in tick units except where noted.
// ---------------------------------------------------------------------------
struct MicroState {
    Ts     ts{0};
    Price  bid{kInvalidPrice};
    Price  ask{kInvalidPrice};
    Qty    bid_qty{0};
    Qty    ask_qty{0};
    double mid{0.0};          // (bid+ask)/2, ticks
    double microprice{0.0};   // size-weighted mid -- leans toward the thin side
    double spread{0.0};       // ticks
    double spread_bps{0.0};   // basis points of mid
    double imbalance{0.0};    // (bq-aq)/(bq+aq) in [-1,1], L1 queue imbalance
    double depth_imbalance{0.0};  // same but summed over `depth_levels`
    Qty    depth_bid{0};
    Qty    depth_ask{0};
    bool   valid{false};
};

// Microprice (Stoikov): the size-weighted mid. If the bid queue is much larger
// than the ask queue, the next trade is more likely to lift the offer, so fair
// value sits above the arithmetic mid. This is the single most useful
// short-horizon predictor a market maker has.
[[nodiscard]] MicroState compute_micro_state(const OrderBook& book, std::size_t depth_levels = 5);

// ---------------------------------------------------------------------------
// Order Flow Imbalance (Cont, Kukanov & Stoikov 2014).
//
// Between consecutive top-of-book updates,
//   e = 1{Pb>=Pb'} * Qb  -  1{Pb<=Pb'} * Qb'
//     - 1{Pa<=Pa'} * Qa  +  1{Pa>=Pa'} * Qa'
// where primes are the previous snapshot. OFI aggregates additions, removals
// and price moves on both sides into one signed number that is close to
// linearly related to the contemporaneous price change.
// ---------------------------------------------------------------------------
class OFICalculator {
public:
    // Feed each top-of-book update; returns the OFI contribution of this tick.
    double update(const TopOfBook& tob);
    void reset() noexcept { has_prev_ = false; cumulative_ = 0.0; }
    [[nodiscard]] double cumulative() const noexcept { return cumulative_; }

private:
    TopOfBook prev_{};
    bool      has_prev_{false};
    double    cumulative_{0.0};
};

// ---------------------------------------------------------------------------
// Rolling aggregates over a fixed-size window of book/trade updates: realized
// volatility of the mid, signed trade flow, and trade-count intensity.
// ---------------------------------------------------------------------------
class RollingStats {
public:
    explicit RollingStats(std::size_t window = 256) : window_(window) {}

    void on_mid(double mid);
    void on_trade(const Trade& t);

    // Realized volatility of mid log-returns over the window, per observation.
    [[nodiscard]] double realized_vol() const;
    // Signed volume / total volume in the window, in [-1, 1].
    [[nodiscard]] double trade_flow_imbalance() const;
    [[nodiscard]] double mean_mid() const;
    [[nodiscard]] std::size_t samples() const noexcept { return mids_.size(); }
    void reset() noexcept { mids_.clear(); rets_.clear(); buy_vol_ = sell_vol_ = 0; signed_vol_.clear(); }

private:
    std::size_t        window_;
    std::deque<double> mids_;
    std::deque<double> rets_;
    std::deque<std::pair<Side, Qty>> signed_vol_;
    Qty buy_vol_{0}, sell_vol_{0};
};

// ---------------------------------------------------------------------------
// Convenience recorder: attach to a simulation and it accumulates a time
// series of MicroState + OFI that Python can pull out as columns for plotting.
// ---------------------------------------------------------------------------
class MicroRecorder {
public:
    explicit MicroRecorder(std::size_t depth_levels = 5, std::size_t stride = 1)
        : depth_levels_(depth_levels), stride_(stride == 0 ? 1 : stride) {}

    void observe(const OrderBook& book);
    void reset() noexcept { rows_.clear(); ofi_.reset(); n_ = 0; }

    [[nodiscard]] const std::vector<MicroState>& rows() const noexcept { return rows_; }
    [[nodiscard]] const std::vector<double>& ofi() const noexcept { return ofi_series_; }

private:
    std::size_t             depth_levels_;
    std::size_t             stride_;
    std::size_t             n_{0};
    std::vector<MicroState> rows_;
    std::vector<double>     ofi_series_;
    OFICalculator           ofi_;
};

}  // namespace lob

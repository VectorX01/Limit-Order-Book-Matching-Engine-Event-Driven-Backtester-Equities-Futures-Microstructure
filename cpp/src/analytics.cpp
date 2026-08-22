// SPDX-License-Identifier: MIT
#include "lob/analytics.hpp"

#include <cmath>

namespace lob {

MicroState compute_micro_state(const OrderBook& book, std::size_t depth_levels) {
    MicroState s;
    const TopOfBook& t = book.top();
    s.bid = t.bid_px;
    s.ask = t.ask_px;
    s.bid_qty = t.bid_qty;
    s.ask_qty = t.ask_qty;
    s.ts = book.now();
    if (!t.two_sided()) return s;

    s.valid  = true;
    s.mid    = 0.5 * (static_cast<double>(t.bid_px) + static_cast<double>(t.ask_px));
    s.spread = static_cast<double>(t.ask_px - t.bid_px);
    s.spread_bps = s.mid > 0.0 ? 1e4 * s.spread / s.mid : 0.0;

    const double bq = static_cast<double>(t.bid_qty);
    const double aq = static_cast<double>(t.ask_qty);
    if (bq + aq > 0.0) {
        s.imbalance  = (bq - aq) / (bq + aq);
        // Weighting each side by the OPPOSITE queue is the point: a heavy bid
        // pulls fair value up toward the ask.
        s.microprice = (static_cast<double>(t.bid_px) * aq +
                        static_cast<double>(t.ask_px) * bq) / (bq + aq);
    } else {
        s.microprice = s.mid;
    }

    for (const auto& l : book.depth(Side::Buy, depth_levels))  s.depth_bid += l.qty;
    for (const auto& l : book.depth(Side::Sell, depth_levels)) s.depth_ask += l.qty;
    const double db = static_cast<double>(s.depth_bid), da = static_cast<double>(s.depth_ask);
    if (db + da > 0.0) s.depth_imbalance = (db - da) / (db + da);
    return s;
}

double OFICalculator::update(const TopOfBook& tob) {
    if (!has_prev_) {
        prev_ = tob;
        has_prev_ = true;
        return 0.0;
    }
    double e = 0.0;
    if (tob.has_bid() && prev_.has_bid()) {
        if (tob.bid_px >= prev_.bid_px) e += static_cast<double>(tob.bid_qty);
        if (tob.bid_px <= prev_.bid_px) e -= static_cast<double>(prev_.bid_qty);
    }
    if (tob.has_ask() && prev_.has_ask()) {
        if (tob.ask_px <= prev_.ask_px) e -= static_cast<double>(tob.ask_qty);
        if (tob.ask_px >= prev_.ask_px) e += static_cast<double>(prev_.ask_qty);
    }
    prev_ = tob;
    cumulative_ += e;
    return e;
}

void RollingStats::on_mid(double mid) {
    if (!mids_.empty() && mids_.back() > 0.0 && mid > 0.0) {
        rets_.push_back(std::log(mid / mids_.back()));
        if (rets_.size() > window_) rets_.pop_front();
    }
    mids_.push_back(mid);
    if (mids_.size() > window_) mids_.pop_front();
}

void RollingStats::on_trade(const Trade& t) {
    signed_vol_.emplace_back(t.aggressor_side, t.qty);
    (t.aggressor_side == Side::Buy ? buy_vol_ : sell_vol_) += t.qty;
    while (signed_vol_.size() > window_) {
        const auto& f = signed_vol_.front();
        (f.first == Side::Buy ? buy_vol_ : sell_vol_) -= f.second;
        signed_vol_.pop_front();
    }
}

double RollingStats::realized_vol() const {
    if (rets_.size() < 2) return 0.0;
    double mean = 0.0;
    for (double r : rets_) mean += r;
    mean /= static_cast<double>(rets_.size());
    double var = 0.0;
    for (double r : rets_) var += (r - mean) * (r - mean);
    var /= static_cast<double>(rets_.size() - 1);
    return std::sqrt(var);
}

double RollingStats::trade_flow_imbalance() const {
    const double tot = static_cast<double>(buy_vol_ + sell_vol_);
    if (tot <= 0.0) return 0.0;
    return static_cast<double>(buy_vol_ - sell_vol_) / tot;
}

double RollingStats::mean_mid() const {
    if (mids_.empty()) return 0.0;
    double s = 0.0;
    for (double m : mids_) s += m;
    return s / static_cast<double>(mids_.size());
}

void MicroRecorder::observe(const OrderBook& book) {
    if (n_++ % stride_ != 0) return;
    MicroState s = compute_micro_state(book, depth_levels_);
    if (!s.valid) return;
    rows_.push_back(s);
    ofi_series_.push_back(ofi_.update(book.top()));
}

}  // namespace lob

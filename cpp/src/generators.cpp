// SPDX-License-Identifier: MIT
#include "lob/generators.hpp"

#include <algorithm>
#include <cmath>

namespace lob {
namespace {
constexpr double kNsPerSec = 1e9;

// Exponential inter-arrival time in nanoseconds for a Poisson process.
inline Ts exp_interval_ns(double rate_per_sec, std::mt19937_64& rng) {
    if (rate_per_sec <= 0.0) return static_cast<Ts>(kNsPerSec);
    std::exponential_distribution<double> d(rate_per_sec);
    const double secs = d(rng);
    return static_cast<Ts>(std::max(1.0, secs * kNsPerSec));
}
}  // namespace

// ===========================================================================
// Zero-intelligence flow
// ===========================================================================
ZIFlowGenerator::ZIFlowGenerator(ZIConfig cfg) : cfg_(cfg), rng_(cfg.seed) {
    last_mid_ = cfg_.initial_mid;
    live_.reserve(1u << 14);
}

Price ZIFlowGenerator::draw_offset() {
    // Geometric: P(k) = p(1-p)^k, k = 0,1,2,... ticks inside/outside the touch.
    std::geometric_distribution<int> g(cfg_.offset_decay);
    return std::min<Price>(static_cast<Price>(g(rng_)), cfg_.max_offset);
}

ClientId ZIFlowGenerator::draw_client() {
    std::uniform_int_distribution<std::uint32_t> u(0, std::max(1u, cfg_.n_traders) - 1);
    return cfg_.client_base + u(rng_);
}

Qty ZIFlowGenerator::draw_qty(Qty lo, Qty hi) {
    std::uniform_int_distribution<std::int64_t> u(lo, std::max(lo, hi));
    return u(rng_);
}

void ZIFlowGenerator::forget(OrderId id) {
    auto it = std::find(live_.begin(), live_.end(), id);
    if (it != live_.end()) {
        *it = live_.back();
        live_.pop_back();
    }
}

void ZIFlowGenerator::seed_book(OrderBook& book) {
    const Price half = std::max<Price>(1, cfg_.initial_spread / 2);
    const Price bid0 = cfg_.initial_mid - half;
    const Price ask0 = cfg_.initial_mid + half;
    book.set_time(now_);
    for (int i = 0; i < cfg_.initial_depth_levels; ++i) {
        // Slight qty ramp away from the touch -- the classic hump.
        const Qty q = cfg_.initial_qty_per_level + static_cast<Qty>(i) * 5;
        auto rb = book.submit(NewOrder{draw_client(), Side::Buy, OrdType::Limit, TIF::GTC,
                                       bid0 - static_cast<Price>(i), q, kInvalidOrderId});
        if (rb.resting) live_.push_back(rb.order_id);
        auto ra = book.submit(NewOrder{draw_client(), Side::Sell, OrdType::Limit, TIF::GTC,
                                       ask0 + static_cast<Price>(i), q, kInvalidOrderId});
        if (ra.resting) live_.push_back(ra.order_id);
    }
    last_mid_ = cfg_.initial_mid;
}

FlowEvent ZIFlowGenerator::next(const OrderBook& book) {
    // Total cancellation rate scales with the number of resting orders, which
    // is what keeps the book from growing without bound.
    const double n_rest = static_cast<double>(live_.size());
    const double r_limit  = 2.0 * cfg_.lambda_limit;
    const double r_market = cfg_.enable_market_orders ? 2.0 * cfg_.mu_market : 0.0;
    const double r_cancel = cfg_.theta_cancel * n_rest;
    const double r_total  = r_limit + r_market + r_cancel;

    FlowEvent ev;
    now_ += exp_interval_ns(r_total, rng_);
    ev.ts = now_;

    std::uniform_real_distribution<double> u01(0.0, 1.0);
    const double u = u01(rng_) * r_total;
    std::uniform_int_distribution<int> coin(0, 1);
    ev.side   = coin(rng_) ? Side::Buy : Side::Sell;
    ev.client = draw_client();

    const TopOfBook& tob = book.top();
    if (tob.two_sided()) last_mid_ = (tob.bid_px + tob.ask_px) / 2;

    if (u < r_cancel && !live_.empty()) {
        ev.kind = FlowEvent::Kind::Cancel;
        std::uniform_int_distribution<std::size_t> pick(0, live_.size() - 1);
        ev.target = live_[pick(rng_)];
        return ev;
    }
    if (u < r_cancel + r_market) {
        ev.kind = FlowEvent::Kind::Market;
        ev.qty  = draw_qty(cfg_.market_lot_min, cfg_.market_lot_max);
        return ev;
    }

    ev.kind = FlowEvent::Kind::Limit;
    ev.qty  = draw_qty(cfg_.limit_lot_min, cfg_.limit_lot_max);

    // Placement is centred on the MID, offset outward by a geometric draw, and
    // then clipped so the order is never marketable.
    //
    // Anchoring to the mid rather than to the opposite touch is what gives
    // trades permanent price impact. Anchor new sell orders to the bid, and an
    // aggressive buy that lifts the offer is immediately undone -- fresh asks
    // are quoted relative to a bid that never moved, so the price snaps back
    // and every trade is purely transient. A market maker in that world is
    // paid to absorb noise and never suffers adverse selection, which is a
    // property of the placement rule, not of market making. Centring on the
    // mid lets the whole book follow a genuine move.
    const Price ref_bid = tob.has_bid() ? tob.bid_px : last_mid_ - 1;
    const Price ref_ask = tob.has_ask() ? tob.ask_px : last_mid_ + 1;
    const Price mid_lo = (ref_bid + ref_ask) / 2;            // floor of the mid
    const Price mid_hi = (ref_bid + ref_ask + 1) / 2;        // ceil of the mid
    const Price off = draw_offset();
    ev.price = (ev.side == Side::Buy) ? (mid_lo - off) : (mid_hi + off);
    // Never cross: a passive order that would take liquidity is pulled back to
    // just inside the far touch.
    if (ev.side == Side::Buy)  ev.price = std::min(ev.price, static_cast<Price>(ref_ask - 1));
    else                       ev.price = std::max(ev.price, static_cast<Price>(ref_bid + 1));
    ev.price = std::clamp(ev.price, book.min_price(), book.max_price());
    return ev;
}

FlowEvent ZIFlowGenerator::step(OrderBook& book) {
    FlowEvent ev = next(book);
    apply(book, ev);
    return ev;
}


OrderId ZIFlowGenerator::apply(OrderBook& book, const FlowEvent& ev) {
    book.set_time(ev.ts);
    OrderId rested = kInvalidOrderId;
    switch (ev.kind) {
        case FlowEvent::Kind::Cancel:
            if (book.cancel(ev.target)) forget(ev.target);
            else                        forget(ev.target);  // already gone; drop the id
            break;
        case FlowEvent::Kind::Market: {
            book.submit(NewOrder{ev.client, ev.side, OrdType::Market, TIF::IOC,
                                 kInvalidPrice, ev.qty, kInvalidOrderId});
            break;
        }
        case FlowEvent::Kind::Limit: {
            auto r = book.submit(NewOrder{ev.client, ev.side, OrdType::Limit, TIF::GTC,
                                          ev.price, ev.qty, kInvalidOrderId});
            if (r.resting) { live_.push_back(r.order_id); rested = r.order_id; }
            break;
        }
    }
    // Reap ids that have since been fully filled, so the cancel rate tracks
    // the real resting population rather than drifting upward as the list
    // fills with ghosts.
    if ((++applied_ & 0xFFF) == 0) {
        live_.erase(std::remove_if(live_.begin(), live_.end(),
                                   [&](OrderId id) { return !book.has_order(id); }),
                    live_.end());
    }
    return rested;
}

// ===========================================================================
// Hawkes flow
// ===========================================================================
HawkesFlowGenerator::HawkesFlowGenerator(HawkesConfig cfg) : cfg_(cfg), rng_(cfg.seed) {}

ClientId HawkesFlowGenerator::draw_client() {
    std::uniform_int_distribution<std::uint32_t> u(0, std::max(1u, cfg_.n_traders) - 1);
    return cfg_.client_base + u(rng_);
}

void HawkesFlowGenerator::decay_to(double dt) noexcept {
    const double decay = std::exp(-cfg_.beta * dt);
    lam_b_ *= decay;
    lam_s_ *= decay;
}

FlowEvent HawkesFlowGenerator::next() {
    std::uniform_real_distribution<double> u01(0.0, 1.0);
    std::exponential_distribution<double> unit_exp(1.0);

    // Ogata thinning: propose from a homogeneous process at the current
    // (upper bound) total intensity, then accept with probability
    // lambda(t+w)/lambda_bar. Because the kernel is exponential and
    // monotonically decaying between events, the intensity right after the
    // last event is a valid upper bound.
    double t_elapsed = 0.0;
    for (int guard = 0; guard < 10000; ++guard) {
        const double lam_bar = 2.0 * cfg_.mu + lam_b_ + lam_s_;
        const double w = unit_exp(rng_) / lam_bar;
        t_elapsed += w;
        decay_to(w);
        const double lam_b = cfg_.mu + lam_b_;
        const double lam_s = cfg_.mu + lam_s_;
        const double lam_total = lam_b + lam_s;
        if (u01(rng_) * lam_bar <= lam_total) {
            const bool is_buy = (u01(rng_) * lam_total) < lam_b;
            // The new event excites its own side by a_self and the other by a_cross.
            if (is_buy) { lam_b_ += cfg_.a_self; lam_s_ += cfg_.a_cross; }
            else        { lam_s_ += cfg_.a_self; lam_b_ += cfg_.a_cross; }

            now_ += static_cast<Ts>(std::max(1.0, t_elapsed * kNsPerSec));
            std::uniform_int_distribution<std::int64_t> lot(cfg_.lot_min, cfg_.lot_max);
            FlowEvent ev;
            ev.ts   = now_;
            ev.kind   = FlowEvent::Kind::Market;
            ev.side   = is_buy ? Side::Buy : Side::Sell;
            ev.qty    = lot(rng_);
            ev.client = draw_client();
            return ev;
        }
    }
    // Degenerate parameters (intensity ~ 0): fall back to a fixed tick.
    now_ += static_cast<Ts>(kNsPerSec);
    FlowEvent ev;
    ev.ts = now_;
    ev.kind   = FlowEvent::Kind::Market;
    ev.side   = Side::Buy;
    ev.qty    = cfg_.lot_min;
    ev.client = draw_client();
    return ev;
}

// ===========================================================================
// Informed flow
// ===========================================================================
InformedFlowGenerator::InformedFlowGenerator(InformedConfig cfg, double initial_price)
    : cfg_(cfg), rng_(cfg.seed), p_star_(initial_price) {}

FlowEvent InformedFlowGenerator::next(const OrderBook& book) {
    const Ts dt_ns = exp_interval_ns(cfg_.lambda, rng_);
    now_ += dt_ns;
    const double dt_s = static_cast<double>(dt_ns) / kNsPerSec;

    // Jump-diffusion increment of the latent efficient price.
    std::normal_distribution<double> z(0.0, 1.0);
    p_star_ += cfg_.sigma_ticks_s * std::sqrt(dt_s) * z(rng_);
    if (cfg_.jump_rate_s > 0.0 && cfg_.jump_size_ticks > 0.0) {
        // Poisson jumps over the elapsed interval; at these rates the
        // probability of more than one jump per interval is negligible, but
        // draw the count properly rather than assuming it.
        std::poisson_distribution<int> np(cfg_.jump_rate_s * dt_s);
        const int k = np(rng_);
        for (int i = 0; i < k; ++i) p_star_ += cfg_.jump_size_ticks * z(rng_);
    }

    FlowEvent ev;
    ev.ts   = now_;
    ev.kind = FlowEvent::Kind::Market;
    std::uniform_int_distribution<std::uint32_t> cu(0, std::max(1u, cfg_.n_traders) - 1);
    ev.client = cfg_.client_base + cu(rng_);

    const TopOfBook& t = book.top();
    if (!t.two_sided()) { ev.qty = 0; return ev; }
    const double mid = 0.5 * (static_cast<double>(t.bid_px) + static_cast<double>(t.ask_px));
    const double edge = p_star_ - mid;
    if (std::abs(edge) < static_cast<double>(cfg_.threshold)) { ev.qty = 0; return ev; }

    ev.side = (edge > 0.0) ? Side::Buy : Side::Sell;
    // Priced at the trader's own valuation, not sent as an unbounded market
    // order. This is the economically right behaviour -- you buy everything
    // offered below what you think it is worth, and nothing above it -- and it
    // is also what keeps the simulation stable: a market order would sweep
    // past P*, the mid would overshoot, and the next informed trader would
    // push it back, producing a high-frequency oscillation that looks like
    // volatility but is really a modelling artefact.
    ev.price = static_cast<Price>(std::llround(p_star_));
    std::uniform_int_distribution<std::int64_t> lot(cfg_.lot_min, cfg_.lot_max);
    const double scale = std::clamp(std::abs(edge) /
                                    std::max(1.0, static_cast<double>(cfg_.threshold)),
                                    1.0, cfg_.size_edge_cap);
    ev.qty = std::max<Qty>(1, static_cast<Qty>(static_cast<double>(lot(rng_)) * scale));
    return ev;
}

}  // namespace lob

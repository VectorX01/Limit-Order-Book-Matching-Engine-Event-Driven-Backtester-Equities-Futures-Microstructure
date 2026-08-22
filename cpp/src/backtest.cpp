// SPDX-License-Identifier: MIT
#include "lob/backtest.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace lob {
namespace {
constexpr Ts kNever = std::numeric_limits<Ts>::max();
constexpr double kNsPerYear = 252.0 * 6.5 * 3600.0 * 1e9;  // equity trading year
}  // namespace

// ---------------------------------------------------------------------------
// StrategyContext -> Backtester forwarding
// ---------------------------------------------------------------------------
const OrderBook&   StrategyContext::book()      const { return bt_.book_; }
Ts                 StrategyContext::now()       const { return bt_.book_.now(); }
const MicroState&  StrategyContext::micro()     const { return bt_.micro_; }
const RollingStats& StrategyContext::stats()    const { return bt_.stats_; }
const Portfolio&   StrategyContext::portfolio() const { return bt_.pf_; }
ClientId           StrategyContext::client_id() const { return bt_.cfg_.strategy_client; }

OrderId StrategyContext::submit(Side side, Price price, Qty qty, TIF tif) {
    return bt_.ctx_submit(side, price, qty, tif, OrdType::Limit);
}
OrderId StrategyContext::submit_market(Side side, Qty qty) {
    return bt_.ctx_submit(side, kInvalidPrice, qty, TIF::IOC, OrdType::Market);
}
void StrategyContext::cancel(OrderId id) { bt_.ctx_cancel(id); }
void StrategyContext::set_timer(Ts at)   { bt_.ctx_set_timer(at); }

// ---------------------------------------------------------------------------
// Backtester
// ---------------------------------------------------------------------------
Backtester::Backtester(BacktestConfig cfg, std::unique_ptr<Strategy> strat)
    : cfg_(cfg),
      strat_(std::move(strat)),
      book_(BookConfig{.stp = STP::CancelResting, .pool_reserve = 1u << 17}),
      zi_(cfg.zi),
      hawkes_(cfg.hawkes),
      informed_(cfg.informed, static_cast<double>(cfg.zi.initial_mid)),
      recorder_(5, cfg.micro_stride),
      stats_(512),
      ctx_(*this) {
    // Keep the two generators' RNGs distinguishable but tied to one seed.
    ZIConfig z = cfg.zi;
    z.seed = cfg.seed;
    // With the Hawkes model active it owns the entire aggressive stream.
    if (cfg.flow == FlowModel::ZIPlusHawkes) z.enable_market_orders = false;
    zi_ = ZIFlowGenerator(z);
    HawkesConfig h = cfg.hawkes;
    h.seed = cfg.seed ^ 0x9E3779B9ULL;
    hawkes_ = HawkesFlowGenerator(h);
    InformedConfig inf = cfg.informed;
    inf.seed = cfg.seed ^ 0x85EBCA6BULL;
    informed_ = InformedFlowGenerator(inf, static_cast<double>(cfg.zi.initial_mid));
    markouts_.reserve(4096);
}

OrderId Backtester::ctx_submit(Side side, Price price, Qty qty, TIF tif, OrdType type) {
    const OrderId id = next_client_order_id_++;
    PendingAction a;
    a.at   = book_.now() + cfg_.order_latency_ns;
    a.seq  = action_seq_++;
    a.kind = PendingAction::Kind::Submit;
    a.id   = id;
    a.order = NewOrder{cfg_.strategy_client, side, type, tif, price, qty, id};
    actions_.push(a);
    ++orders_sent_;
    return id;
}

void Backtester::ctx_cancel(OrderId id) {
    PendingAction a;
    a.at   = book_.now() + cfg_.order_latency_ns;
    a.seq  = action_seq_++;
    a.kind = PendingAction::Kind::Cancel;
    a.id   = id;
    actions_.push(a);
    ++cancels_sent_;
}

void Backtester::ctx_set_timer(Ts at) {
    if (next_timer_ < 0 || at < next_timer_) next_timer_ = at;
}

double Backtester::mark_price() const {
    const TopOfBook& t = book_.top();
    if (t.two_sided()) return 0.5 * (static_cast<double>(t.bid_px) + static_cast<double>(t.ask_px));
    if (t.has_bid())   return static_cast<double>(t.bid_px);
    if (t.has_ask())   return static_cast<double>(t.ask_px);
    return micro_.mid > 0.0 ? micro_.mid : static_cast<double>(cfg_.zi.initial_mid);
}

// Route every execution report belonging to the strategy back into the
// portfolio and the strategy callback, then drop the batch.
void Backtester::drain_book_events() {
    const auto& evs = book_.events();
    for (const auto& e : evs) {
        if (e.type == EventType::Fill && e.client == cfg_.strategy_client) {
            Fill f{e.ts, e.order_id, e.side, e.price, e.qty, e.leaves, e.aggressor};
            pf_.apply(f, cfg_.fees);
            if (!f.aggressor && micro_pre_.valid) {
                markouts_.push_back(PendingMarkout{f.ts + mark_out_ns_, f.price,
                                                   micro_pre_.mid, f.side, f.qty});
            }
            strat_->on_fill(ctx_, f);
        }
    }
    for (const auto& t : book_.trades()) stats_.on_trade(t);
    book_.clear_events();
}

// Retire mark-out observations whose horizon has elapsed. Signed by side, so
// a positive sum means the price moved in our favour after the fill.
void Backtester::settle_markouts(Ts now) {
    if (!micro_.valid) return;
    while (markout_head_ < markouts_.size() && markouts_[markout_head_].due <= now) {
        const PendingMarkout& m = markouts_[markout_head_];
        const double sgn = (m.side == Side::Buy) ? 1.0 : -1.0;
        capture_sum_ += sgn * (m.mid_at_fill - static_cast<double>(m.px)) *
                        static_cast<double>(m.qty);
        drift_sum_   += sgn * (micro_.mid - m.mid_at_fill) * static_cast<double>(m.qty);
        markout_qty_ += m.qty;
        ++markout_head_;
    }
    // Compact occasionally so the vector does not grow without bound.
    if (markout_head_ > 4096) {
        markouts_.erase(markouts_.begin(),
                        markouts_.begin() + static_cast<std::ptrdiff_t>(markout_head_));
        markout_head_ = 0;
    }
}

void Backtester::sample_equity(Ts t) {
    const double mark = mark_price();
    equity_curve_.push_back(pf_.equity(mark));
    equity_ts_.push_back(t);
    position_series_.push_back(pf_.position);
    mid_series_.push_back(mark);
    sum_abs_pos_ += static_cast<double>(std::abs(pf_.position));
    if (micro_.valid) { sum_spread_ += micro_.spread; ++n_quoted_samples_; }
    ++n_samples_;
}

BacktestResult Backtester::run() {
    book_.clear();
    zi_.set_clock(0);
    hawkes_.set_clock(0);
    informed_.reset(static_cast<double>(cfg_.zi.initial_mid));
    book_.set_time(0);
    zi_.seed_book(book_);
    book_.clear_events();

    micro_ = compute_micro_state(book_);
    strat_->on_start(ctx_);

    const bool use_hawkes   = (cfg_.flow == FlowModel::ZIPlusHawkes || cfg_.flow == FlowModel::Full);
    const bool use_informed = (cfg_.flow == FlowModel::Full);

    FlowEvent zi_next       = zi_.next(book_);
    FlowEvent hawkes_next   = hawkes_.next();
    FlowEvent informed_next = informed_.next(book_);
    next_sample_ = cfg_.sample_interval_ns;

    while (true) {
        const Ts t_zi     = zi_next.ts;
        const Ts t_hawkes = use_hawkes ? hawkes_next.ts : kNever;
        const Ts t_inf    = use_informed ? informed_next.ts : kNever;
        const Ts t_act    = actions_.empty() ? kNever : actions_.top().at;
        const Ts t_timer  = next_timer_ < 0 ? kNever : next_timer_;
        const Ts t_next   = std::min({t_zi, t_hawkes, t_inf, t_act, t_timer});
        if (t_next > cfg_.duration_ns || t_next == kNever) break;

        // Sample the equity curve on its own grid, before advancing past it.
        while (next_sample_ <= t_next && next_sample_ <= cfg_.duration_ns) {
            book_.set_time(next_sample_);
            sample_equity(next_sample_);
            next_sample_ += cfg_.sample_interval_ns;
        }

        book_.set_time(t_next);
        micro_pre_ = micro_;

        // Order of precedence at an identical timestamp: strategy actions
        // already in flight land first (they were sent earlier), then timers,
        // then market flow. Ties are broken deterministically.
        if (t_act == t_next) {
            const PendingAction a = actions_.top();
            actions_.pop();
            if (a.kind == PendingAction::Kind::Submit) book_.submit(a.order);
            else                                       book_.cancel(a.id);
        } else if (t_timer == t_next) {
            next_timer_ = -1;
            strat_->on_timer(ctx_);
        } else if (t_inf == t_next) {
            if (informed_next.qty > 0) {
                // Marketable limit at the informed trader's valuation: takes
                // everything mispriced in its favour and stops exactly there.
                book_.submit(NewOrder{informed_next.client, informed_next.side,
                                      OrdType::Limit, TIF::IOC, informed_next.price,
                                      informed_next.qty, kInvalidOrderId});
                ++informed_trades_;
                ++market_events_;
            }
            informed_next = informed_.next(book_);
        } else if (t_hawkes == t_next) {
            // An aggressive order from the informed/impatient flow.
            book_.submit(NewOrder{hawkes_next.client, hawkes_next.side, OrdType::Market,
                                  TIF::IOC, kInvalidPrice, hawkes_next.qty, kInvalidOrderId});
            hawkes_next = hawkes_.next();
            ++market_events_;
        } else {
            zi_.apply(book_, zi_next);
            zi_next = zi_.next(book_);
            ++market_events_;
        }

        micro_ = compute_micro_state(book_);
        if (micro_.valid) stats_.on_mid(micro_.mid);
        if (cfg_.record_micro) recorder_.observe(book_);
        drain_book_events();
        settle_markouts(t_next);
        strat_->on_book(ctx_);
    }

    book_.set_time(cfg_.duration_ns);
    micro_ = compute_micro_state(book_);
    strat_->on_finish(ctx_);
    drain_book_events();
    sample_equity(cfg_.duration_ns);

    BacktestResult r;
    r.strategy = strat_->name();
    finalize(r);
    return r;
}

void Backtester::finalize(BacktestResult& r) const {
    const double mark = mark_price();
    r.net_pnl_ticks   = pf_.equity(mark);
    r.fees_ticks      = pf_.fees_paid;
    r.gross_pnl_ticks = r.net_pnl_ticks + pf_.fees_paid;
    r.pnl_currency    = r.net_pnl_ticks * cfg_.tick_value;
    r.final_position  = pf_.position;
    r.volume          = pf_.volume_traded;
    r.fills           = pf_.n_fills;
    r.maker_fills     = pf_.n_maker_fills;
    r.taker_fills     = pf_.n_taker_fills;
    r.orders_sent     = orders_sent_;
    r.cancels_sent    = cancels_sent_;
    r.market_events   = market_events_;
    r.informed_trades = informed_trades_;
    if (markout_qty_ > 0) {
        const double q = static_cast<double>(markout_qty_);
        r.spread_capture_ticks = capture_sum_ / q;
        r.adverse_drift_ticks  = drift_sum_ / q;
        r.markout_total_ticks  = r.spread_capture_ticks + r.adverse_drift_ticks;
    }
    r.sim_duration_ns = cfg_.duration_ns;
    r.fill_ratio      = orders_sent_ > 0
        ? static_cast<double>(pf_.n_fills) / static_cast<double>(orders_sent_) : 0.0;
    r.pnl_per_round_trip = pf_.volume_traded > 0
        ? r.net_pnl_ticks / static_cast<double>(pf_.volume_traded) : 0.0;
    r.mean_abs_position = n_samples_ > 0 ? sum_abs_pos_ / static_cast<double>(n_samples_) : 0.0;
    r.avg_spread_ticks  = n_quoted_samples_ > 0
        ? sum_spread_ / static_cast<double>(n_quoted_samples_) : 0.0;
    r.time_in_market_frac = n_samples_ > 0
        ? static_cast<double>(n_quoted_samples_) / static_cast<double>(n_samples_) : 0.0;

    Qty maxpos = 0;
    for (Qty p : position_series_) maxpos = std::max(maxpos, std::abs(p));
    r.max_abs_position = maxpos;

    // Sharpe from the sampled equity increments, annualized by the actual
    // sampling interval. With a 60s simulation this is a wide-error-bar number
    // and is reported as such -- it is a sanity check, not a track record.
    if (equity_curve_.size() > 2) {
        std::vector<double> d;
        d.reserve(equity_curve_.size() - 1);
        for (std::size_t i = 1; i < equity_curve_.size(); ++i)
            d.push_back(equity_curve_[i] - equity_curve_[i - 1]);
        double mean = 0.0;
        for (double x : d) mean += x;
        mean /= static_cast<double>(d.size());
        double var = 0.0;
        for (double x : d) var += (x - mean) * (x - mean);
        var /= static_cast<double>(d.size() - 1);
        const double sd = std::sqrt(var);
        const double n  = static_cast<double>(d.size());
        if (sd > 1e-12) {
            // Sharpe over the horizon actually simulated. This is the number
            // with any claim to being estimated rather than extrapolated.
            r.sharpe_per_session = (mean / sd) * std::sqrt(n);
            r.pnl_t_stat = r.sharpe_per_session;   // same statistic, named for what it is
            const double per_year = kNsPerYear / static_cast<double>(cfg_.sample_interval_ns);
            r.sharpe_annualized = (mean / sd) * std::sqrt(per_year);
        }
        double peak = equity_curve_.front(), mdd = 0.0;
        for (double e : equity_curve_) {
            peak = std::max(peak, e);
            mdd  = std::max(mdd, peak - e);
        }
        r.max_drawdown_ticks = mdd;
    }
    r.equity_curve    = equity_curve_;
    r.equity_ts       = equity_ts_;
    r.position_series = position_series_;
    r.mid_series      = mid_series_;
}

// ===========================================================================
// MarketMaker
// ===========================================================================
void MarketMaker::on_start(StrategyContext& ctx) {
    ctx.set_timer(ctx.now() + c_.requote_interval_ns);
}

void MarketMaker::on_book(StrategyContext& ctx) {
    // React immediately only if our quote is no longer at a sane price;
    // otherwise wait for the refresh timer. Real market makers throttle for
    // exactly this reason -- unlimited requoting is free only in a backtest.
    const MicroState& m = ctx.micro();
    if (!m.valid) return;
    const bool bid_stale = bid_px_ != kInvalidPrice && bid_px_ >= m.ask;
    const bool ask_stale = ask_px_ != kInvalidPrice && ask_px_ <= m.bid;
    if (bid_stale || ask_stale) requote(ctx);
}

void MarketMaker::on_timer(StrategyContext& ctx) {
    requote(ctx);
    ctx.set_timer(ctx.now() + c_.requote_interval_ns);
}

void MarketMaker::on_fill(StrategyContext& ctx, const Fill& f) {
    if (f.leaves == 0) {
        if (f.order_id == bid_id_) { bid_id_ = kInvalidOrderId; bid_px_ = kInvalidPrice; }
        if (f.order_id == ask_id_) { ask_id_ = kInvalidOrderId; ask_px_ = kInvalidPrice; }
    }
    // Getting run over is the failure mode: if inventory blew through the hard
    // limit, cross out immediately rather than waiting for the next quote.
    // The cooldown covers the round trip, so a burst of fills produces one
    // flattening order rather than one per fill.
    const Qty pos = ctx.portfolio().position;
    if (std::abs(pos) > c_.hard_position && ctx.now() >= flatten_until_) {
        const Qty excess = std::abs(pos) - c_.max_position;
        ctx.submit_market(pos > 0 ? Side::Sell : Side::Buy, excess);
        flatten_until_ = ctx.now() + 4 * c_.requote_interval_ns;
    }
}

void MarketMaker::requote(StrategyContext& ctx) {
    const MicroState& m = ctx.micro();
    if (!m.valid) return;

    const Qty q = ctx.portfolio().position;
    // sigma in ticks per sample, floored so the width never degenerates.
    const double sigma = std::max(c_.vol_floor_ticks,
                                  ctx.stats().realized_vol() * std::max(1.0, m.mid));
    const double var = sigma * sigma;

    // Avellaneda-Stoikov, infinite-horizon flavour: T is a fixed lookahead
    // rather than time-to-close, which is the right form for a continuous
    // intraday maker.
    const double inv_term = static_cast<double>(q) * c_.gamma * var * c_.horizon_sec;
    const double reservation = m.microprice - inv_term;
    double half = 0.5 * c_.gamma * var * c_.horizon_sec
                + (1.0 / c_.gamma) * std::log1p(c_.gamma / c_.kappa);
    half = std::clamp(half, static_cast<double>(c_.min_half_spread),
                      static_cast<double>(c_.max_half_spread));

    Price want_bid = static_cast<Price>(std::floor(reservation - half));
    Price want_ask = static_cast<Price>(std::ceil (reservation + half));
    // Never quote through the touch: we are a maker, not a taker.
    if (m.valid) {
        want_bid = std::min(want_bid, static_cast<Price>(m.ask - 1));
        want_ask = std::max(want_ask, static_cast<Price>(m.bid + 1));
    }
    if (want_ask <= want_bid) want_ask = want_bid + 1;

    const bool allow_bid = q < c_.max_position;
    const bool allow_ask = q > -c_.max_position;

    if (!allow_bid || want_bid != bid_px_) {
        if (bid_id_ != kInvalidOrderId) { ctx.cancel(bid_id_); bid_id_ = kInvalidOrderId; }
        bid_px_ = kInvalidPrice;
    }
    if (!allow_ask || want_ask != ask_px_) {
        if (ask_id_ != kInvalidOrderId) { ctx.cancel(ask_id_); ask_id_ = kInvalidOrderId; }
        ask_px_ = kInvalidPrice;
    }
    if (allow_bid && bid_id_ == kInvalidOrderId) {
        bid_id_ = ctx.submit(Side::Buy, want_bid, c_.quote_size, TIF::PostOnly);
        bid_px_ = want_bid;
    }
    if (allow_ask && ask_id_ == kInvalidOrderId) {
        ask_id_ = ctx.submit(Side::Sell, want_ask, c_.quote_size, TIF::PostOnly);
        ask_px_ = want_ask;
    }
    last_quote_ = ctx.now();
}

// ===========================================================================
// TWAPExecutor
// ===========================================================================
void TWAPExecutor::on_start(StrategyContext& ctx) {
    arrival_mid_ = ctx.micro().valid ? ctx.micro().mid : 0.0;
    ctx.set_timer(c_.start_ns);
}

void TWAPExecutor::on_timer(StrategyContext& ctx) {
    if (slice_ >= c_.slices) return;
    const Qty remaining = c_.parent_qty - done_;
    if (remaining <= 0) return;

    const Qty child = std::max<Qty>(
        1, (c_.parent_qty + c_.slices - 1) / c_.slices);
    const Qty send = std::min(child, remaining);

    if (c_.use_market) {
        ctx.submit_market(c_.side, send);
    } else {
        const MicroState& m = ctx.micro();
        if (m.valid) {
            // Marketable limit: reach `cross_ticks` through the far touch and
            // let IOC clean up, which caps slippage on a thin book.
            const Price px = (c_.side == Side::Buy) ? (m.ask + c_.cross_ticks)
                                                    : (m.bid - c_.cross_ticks);
            ctx.submit(c_.side, px, send, TIF::IOC);
        }
    }
    ++slice_;
    if (slice_ < c_.slices) {
        const Ts step = (c_.end_ns - c_.start_ns) / std::max(1, c_.slices);
        ctx.set_timer(ctx.now() + step);
    }
}

void TWAPExecutor::on_fill(StrategyContext&, const Fill& f) {
    done_ += f.qty;
    notional_ += static_cast<double>(f.price) * static_cast<double>(f.qty);
}

double TWAPExecutor::shortfall_ticks() const {
    if (done_ == 0 || arrival_mid_ <= 0.0) return 0.0;
    const double avg = notional_ / static_cast<double>(done_);
    // Positive = worse than arrival, in ticks per lot, sign-corrected for side.
    return (c_.side == Side::Buy) ? (avg - arrival_mid_) : (arrival_mid_ - avg);
}

}  // namespace lob

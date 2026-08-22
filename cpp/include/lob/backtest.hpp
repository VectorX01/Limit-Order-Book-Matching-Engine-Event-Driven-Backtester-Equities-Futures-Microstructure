// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <memory>
#include <queue>
#include <string>
#include <vector>

#include "lob/analytics.hpp"
#include "lob/generators.hpp"
#include "lob/order_book.hpp"
#include "lob/types.hpp"

namespace lob {

// A fill as the strategy sees it.
struct Fill {
    Ts      ts{0};
    OrderId order_id{kInvalidOrderId};
    Side    side{Side::Buy};
    Price   price{kInvalidPrice};
    Qty     qty{0};
    Qty     leaves{0};
    bool    aggressor{false};   // true = we crossed the spread and paid the fee
};

// ---------------------------------------------------------------------------
// Mark-to-market book-keeping in tick*lot units, converted to currency at the
// end using tick_value. Cash accounting rather than average-cost: equity is
// cash + position marked at the mid, which is the only definition that stays
// consistent when the position flips sign intraday.
// ---------------------------------------------------------------------------
struct FeeModel {
    double taker_bps{2.0};    // cost, basis points of notional
    double maker_bps{-0.5};   // negative = rebate
};

struct Portfolio {
    Qty    position{0};
    double cash{0.0};           // ticks*lots, fees included
    double fees_paid{0.0};
    Qty    volume_traded{0};
    std::int64_t n_fills{0};
    std::int64_t n_maker_fills{0};
    std::int64_t n_taker_fills{0};

    void apply(const Fill& f, const FeeModel& fees) {
        const double notional = static_cast<double>(f.price) * static_cast<double>(f.qty);
        const double bps = f.aggressor ? fees.taker_bps : fees.maker_bps;
        const double fee = notional * bps * 1e-4;
        if (f.side == Side::Buy) { position += f.qty; cash -= notional; }
        else                     { position -= f.qty; cash += notional; }
        cash -= fee;
        fees_paid += fee;
        volume_traded += f.qty;
        ++n_fills;
        (f.aggressor ? n_taker_fills : n_maker_fills)++;
    }

    [[nodiscard]] double equity(double mark_px) const {
        return cash + static_cast<double>(position) * mark_px;
    }
};

class Backtester;   // fwd

// ---------------------------------------------------------------------------
// What a strategy is allowed to do. Every order request goes through here and
// is delayed by the configured wire latency before it reaches the book, so a
// strategy cannot react to a print at zero cost -- which is where most naive
// backtests manufacture their alpha.
// ---------------------------------------------------------------------------
class StrategyContext {
public:
    explicit StrategyContext(Backtester& bt) : bt_(bt) {}

    [[nodiscard]] const OrderBook& book() const;
    [[nodiscard]] Ts now() const;
    [[nodiscard]] const MicroState& micro() const;
    [[nodiscard]] const RollingStats& stats() const;
    [[nodiscard]] const Portfolio& portfolio() const;
    [[nodiscard]] ClientId client_id() const;

    // Returns the order id the engine will use once the request lands.
    OrderId submit(Side side, Price price, Qty qty, TIF tif = TIF::GTC);
    OrderId submit_market(Side side, Qty qty);
    void    cancel(OrderId id);
    // Schedule on_timer(ctx) at an absolute engine timestamp.
    void    set_timer(Ts at);

private:
    Backtester& bt_;
};

class Strategy {
public:
    virtual ~Strategy() = default;
    virtual const char* name() const = 0;
    virtual void on_start (StrategyContext&) {}
    virtual void on_book  (StrategyContext&) {}          // after every book change
    virtual void on_fill  (StrategyContext&, const Fill&) {}
    virtual void on_timer (StrategyContext&) {}
    virtual void on_finish(StrategyContext&) {}
};

// ---------------------------------------------------------------------------
// Results
// ---------------------------------------------------------------------------
struct BacktestResult {
    std::string strategy;
    double  gross_pnl_ticks{0.0};      // before fees
    double  net_pnl_ticks{0.0};        // after fees, marked at final mid
    double  fees_ticks{0.0};
    double  pnl_currency{0.0};         // net_pnl_ticks * tick_value
    Qty     final_position{0};
    Qty     max_abs_position{0};
    double  mean_abs_position{0.0};
    Qty     volume{0};
    std::int64_t fills{0};
    std::int64_t maker_fills{0};
    std::int64_t taker_fills{0};
    std::int64_t orders_sent{0};
    std::int64_t cancels_sent{0};
    double  fill_ratio{0.0};           // fills / orders sent
    double  sharpe_per_session{0.0};   // over the simulated horizon; the honest one
    double  sharpe_annualized{0.0};    // scaled up; see the caveat in the README
    double  pnl_t_stat{0.0};           // mean/stderr of the sampled increments
    double  max_drawdown_ticks{0.0};
    double  pnl_per_round_trip{0.0};   // net ticks per lot traded (x2 for round trip)
    double  avg_spread_ticks{0.0};
    double  time_in_market_frac{0.0};  // fraction of samples with a live quote
    std::int64_t market_events{0};
    std::int64_t informed_trades{0};
    // Decomposition of maker P&L per lot. The two add up to the realised edge:
    //   markout_total = spread_capture + adverse_drift
    double  spread_capture_ticks{0.0};  // mid at fill time - fill price, signed
    double  adverse_drift_ticks{0.0};   // mid move over the mark-out horizon, signed
    double  markout_total_ticks{0.0};
    Ts      sim_duration_ns{0};
    std::vector<double> equity_curve;  // sampled net equity, ticks
    std::vector<Ts>     equity_ts;
    std::vector<Qty>    position_series;
    std::vector<double> mid_series;
};

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
// Which arrival models supply the aggressive side of the flow.
//   ZeroIntelligence  Poisson market orders, side by coin flip. No information.
//   ZIPlusHawkes      clustered aggressive arrivals, still uninformed.
//   Full              adds informed traders trading a latent efficient price,
//                     which is the only configuration that produces realistic
//                     adverse selection for a market maker.
enum class FlowModel : std::uint8_t { ZeroIntelligence, ZIPlusHawkes, Full };

struct BacktestConfig {
    Ts        duration_ns      {60LL * 1'000'000'000LL};  // 60 simulated seconds
    Ts        order_latency_ns {250'000};                 // 250us strategy -> exchange
    Ts        sample_interval_ns{100'000'000};            // equity sampled at 10Hz
    ClientId  strategy_client  {1};
    FeeModel  fees             {};
    double    tick_value       {0.01};   // currency per tick per lot
    FlowModel flow             {FlowModel::Full};
    ZIConfig  zi               {};
    HawkesConfig hawkes        {};
    InformedConfig informed    {};
    bool      record_micro     {false};
    std::size_t micro_stride   {50};
    std::uint64_t seed         {42};
};

// ---------------------------------------------------------------------------
// The event loop. Three time-ordered sources -- synthetic market flow, the
// strategy's delayed order requests, and strategy timers -- are merged into a
// single simulated clock so results are fully deterministic for a given seed.
// ---------------------------------------------------------------------------
class Backtester {
public:
    Backtester(BacktestConfig cfg, std::unique_ptr<Strategy> strat);

    BacktestResult run();

    [[nodiscard]] const OrderBook& book() const noexcept { return book_; }
    [[nodiscard]] const MicroRecorder& recorder() const noexcept { return recorder_; }

private:
    friend class StrategyContext;

    struct PendingAction {
        Ts       at{0};
        std::uint64_t seq{0};
        enum class Kind : std::uint8_t { Submit, Cancel } kind{Kind::Submit};
        NewOrder order{};
        OrderId  id{kInvalidOrderId};

        bool operator>(const PendingAction& o) const noexcept {
            return at != o.at ? at > o.at : seq > o.seq;
        }
    };

    // StrategyContext plumbing
    OrderId ctx_submit(Side side, Price price, Qty qty, TIF tif, OrdType type);
    void    ctx_cancel(OrderId id);
    void    ctx_set_timer(Ts at);

    void drain_book_events();
    void settle_markouts(Ts now);
    void sample_equity(Ts t);
    [[nodiscard]] double mark_price() const;
    void finalize(BacktestResult& r) const;

    BacktestConfig            cfg_;
    std::unique_ptr<Strategy> strat_;
    OrderBook                 book_;
    ZIFlowGenerator           zi_;
    HawkesFlowGenerator       hawkes_;
    InformedFlowGenerator     informed_;
    MicroRecorder             recorder_;
    RollingStats              stats_;
    MicroState                micro_{};
    // Book state as it was BEFORE the event currently being processed. Mark-out
    // must be measured against the pre-trade mid: by the time a fill is
    // dispatched the aggressor has already moved the book, so using the
    // post-trade mid silently books part of your own spread capture as if it
    // were adverse selection.
    MicroState                micro_pre_{};
    Portfolio                 pf_{};
    StrategyContext           ctx_;

    std::priority_queue<PendingAction, std::vector<PendingAction>,
                        std::greater<PendingAction>> actions_;
    std::uint64_t action_seq_{0};
    OrderId       next_client_order_id_{1'000'000'000ULL};
    Ts            next_timer_{-1};
    Ts            next_sample_{0};

    // running result accumulators
    std::vector<double> equity_curve_;
    std::vector<Ts>     equity_ts_;
    std::vector<Qty>    position_series_;
    std::vector<double> mid_series_;
    double        sum_abs_pos_{0.0};
    double        sum_spread_{0.0};
    std::int64_t  n_samples_{0};
    std::int64_t  n_quoted_samples_{0};
    std::int64_t  orders_sent_{0};
    std::int64_t  cancels_sent_{0};
    std::int64_t  market_events_{0};
    std::int64_t  informed_trades_{0};

    // Mark-out, decomposed. For each maker fill we record the mid at the
    // moment of the fill and the mid one horizon later.
    //
    //   spread capture = mid(t) - fill_price, signed by side. Always positive
    //                    for a passive fill: it is the half-spread (or more)
    //                    you were paid to provide liquidity.
    //   adverse drift  = mid(t+h) - mid(t), signed by side. Negative when the
    //                    price keeps moving away after you are filled.
    //
    // Reporting only their sum hides the interesting half: the sum is positive
    // for any passive strategy simply because it quotes away from the mid, so
    // it cannot tell you whether you are being picked off.
    struct PendingMarkout { Ts due; Price px; double mid_at_fill; Side side; Qty qty; };
    std::vector<PendingMarkout> markouts_;
    std::size_t   markout_head_{0};
    double        capture_sum_{0.0};   // mid(fill) - price, signed: the spread earned
    double        drift_sum_{0.0};     // mid(fill+h) - mid(fill), signed: adverse selection
    Qty           markout_qty_{0};
    Ts            mark_out_ns_{1'000'000'000LL};  // 1 second horizon
};

// ===========================================================================
// Bundled strategies
// ===========================================================================

// Avellaneda-Stoikov style two-sided quoting.
//
//   reservation price  r = micro - q * gamma * sigma^2 * T
//   optimal half-width d = gamma*sigma^2*T/2 + (1/gamma) ln(1 + gamma/kappa)
//
// The inventory term is what makes it a market maker rather than a coin flip:
// as the position grows long the quotes slide down, so the ask becomes more
// attractive and the book hands the inventory back. Hard position limits sit
// on top as a circuit breaker.
struct MMConfig {
    Qty    quote_size        {5};
    Qty    max_position      {50};    // soft limit: stop adding on that side
    Qty    hard_position     {80};    // hard limit: cross out to flatten
    double gamma             {0.06};  // risk aversion
    double kappa             {1.4};   // order-arrival decay (liquidity)
    double horizon_sec       {30.0};  // A-S terminal horizon T
    Price  min_half_spread   {1};
    Price  max_half_spread   {12};
    Ts     requote_interval_ns{5'000'000};   // 5ms quote refresh
    double vol_floor_ticks   {0.15};  // sigma floor so d never collapses
};

class MarketMaker : public Strategy {
public:
    explicit MarketMaker(MMConfig c = {}) : c_(c) {}
    const char* name() const override { return "AvellanedaStoikovMM"; }
    void on_start(StrategyContext& ctx) override;
    void on_book(StrategyContext& ctx) override;
    void on_fill(StrategyContext& ctx, const Fill& f) override;
    void on_timer(StrategyContext& ctx) override;

private:
    void requote(StrategyContext& ctx);

    MMConfig c_;
    OrderId  bid_id_{kInvalidOrderId};
    OrderId  ask_id_{kInvalidOrderId};
    Price    bid_px_{kInvalidPrice};
    Price    ask_px_{kInvalidPrice};
    Ts       last_quote_{-1};
    // Emergency flattening is fired from on_fill, which can run several times
    // before the flattening order has travelled the wire. Without a cooldown
    // the strategy stacks up duplicate market orders, overshoots through flat
    // and ends up long when it was trying to get short -- a real failure mode
    // that a zero-latency backtest would never show you.
    Ts       flatten_until_{-1};
};

// TWAP execution of a parent order, measured by implementation shortfall
// against the arrival mid. The point of including it is that it exercises the
// aggressive path and gives an honest number for what crossing costs.
struct TWAPConfig {
    Side   side          {Side::Buy};
    Qty    parent_qty    {2000};
    int    slices        {40};
    Ts     start_ns      {1'000'000'000LL};
    Ts     end_ns        {50'000'000'000LL};
    Price  cross_ticks   {1};    // how far through the touch each child reaches
    bool   use_market    {false};
};

class TWAPExecutor : public Strategy {
public:
    explicit TWAPExecutor(TWAPConfig c = {}) : c_(c) {}
    const char* name() const override { return "TWAP"; }
    void on_start(StrategyContext& ctx) override;
    void on_timer(StrategyContext& ctx) override;
    void on_fill(StrategyContext& ctx, const Fill& f) override;

    [[nodiscard]] double arrival_mid() const noexcept { return arrival_mid_; }
    [[nodiscard]] double shortfall_ticks() const;
    [[nodiscard]] Qty    executed() const noexcept { return done_; }
    [[nodiscard]] double avg_px() const noexcept {
        return done_ > 0 ? notional_ / static_cast<double>(done_) : 0.0;
    }

private:
    TWAPConfig c_;
    Qty    done_{0};
    double notional_{0.0};
    double arrival_mid_{0.0};
    int    slice_{0};
};

}  // namespace lob

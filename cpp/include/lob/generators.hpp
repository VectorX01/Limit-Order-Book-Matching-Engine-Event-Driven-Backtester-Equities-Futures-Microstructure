// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <random>
#include <vector>

#include "lob/order_book.hpp"
#include "lob/types.hpp"

namespace lob {

// One synthetic order-flow action, timestamped in nanoseconds.
struct FlowEvent {
    enum class Kind : std::uint8_t { Limit, Market, Cancel };
    Ts      ts{0};
    Kind    kind{Kind::Limit};
    Side    side{Side::Buy};
    Price   price{kInvalidPrice};
    Qty     qty{0};
    OrderId target{kInvalidOrderId};   // Cancel only
    ClientId client{0};
};

// ---------------------------------------------------------------------------
// Zero-intelligence order flow, after Smith, Farmer, Gillemot & Krishnamurthy
// (2003). Three independent Poisson streams:
//
//   * limit orders   at rate `lambda_limit` per side, placed at a geometric
//                    offset from the opposite best (fat-tailed, mass near the
//                    touch, which is what real books look like)
//   * market orders  at rate `mu_market` per side
//   * cancellations  at rate `theta_cancel` per resting order
//
// It reproduces the qualitative facts you want a book to have -- a hump-shaped
// depth profile, mean-reverting spread, diffusive mid-price -- without any
// agent actually being smart. That makes it the right null model to benchmark
// a strategy against: any P&L has to beat what you get from pure noise.
// ---------------------------------------------------------------------------
struct ZIConfig {
    double lambda_limit  {120.0};  // limit orders / second / side
    double mu_market     {12.0};   // market orders / second / side
    // When an external model supplies the aggressive flow (see HawkesFlowGenerator)
    // this stream is switched off, so the two arrival models are alternatives
    // rather than additive -- otherwise the combined take rate outruns the
    // passive supply and the book gets swept empty.
    bool   enable_market_orders{true};
    double theta_cancel  {0.6};    // cancels / second / resting order
    double offset_decay  {0.25};   // geometric p for the price offset (bigger = tighter)
    Price  max_offset    {40};     // clamp, in ticks from the opposite best

    // Passive and aggressive orders are drawn from different size
    // distributions. This matters: if market orders are the same size as the
    // resting ones they can never clear a price level, the touch never breaks,
    // and the mid-price sits frozen for the whole simulation. Real aggressive
    // orders are a multiple of the average passive order for exactly this
    // reason -- that is where price discovery comes from.
    Qty    limit_lot_min {1};
    Qty    limit_lot_max {20};
    Qty    market_lot_min{5};
    Qty    market_lot_max{25};

    Price  initial_mid   {10000};  // ticks
    Price  initial_spread{2};      // ticks
    int    initial_depth_levels{12};
    Qty    initial_qty_per_level{60};
    // The noise flow is spread across many distinct participants. This is not
    // cosmetic: with a single client id every aggressive order would collide
    // with its own resting liquidity and self-trade prevention would cancel
    // the whole far side of the book.
    ClientId client_base {1000};
    std::uint32_t n_traders{64};
    std::uint64_t seed   {42};
};

class ZIFlowGenerator {
public:
    explicit ZIFlowGenerator(ZIConfig cfg = {});

    // Seed the book with a plausible two-sided ladder so the simulation does
    // not start from an empty book (which would produce a nonsense first hour).
    void seed_book(OrderBook& book);

    // Draw the next event. Advances internal time. Reads the book to place
    // prices relative to the touch and to pick a cancellation victim.
    [[nodiscard]] FlowEvent next(const OrderBook& book);

    // Apply an event previously returned by next(). Kept separate so a
    // scheduler can interleave this flow with other event sources on one
    // timeline without the generator's clock running ahead.
    //
    // Returns the engine order id for a Limit event that came to rest (so a
    // recorder can write a message file whose cancels reference real ids),
    // and kInvalidOrderId otherwise.
    OrderId apply(OrderBook& book, const FlowEvent& ev);

    // Convenience: draw and apply in one call.
    FlowEvent step(OrderBook& book);

    [[nodiscard]] Ts clock() const noexcept { return now_; }
    void set_clock(Ts t) noexcept { now_ = t; }
    [[nodiscard]] std::size_t resting_count() const noexcept { return live_.size(); }
    [[nodiscard]] const ZIConfig& config() const noexcept { return cfg_; }

private:
    [[nodiscard]] Price    draw_offset();
    [[nodiscard]] Qty      draw_qty(Qty lo, Qty hi);
    [[nodiscard]] ClientId draw_client();
    void forget(OrderId id);

    ZIConfig cfg_;
    std::mt19937_64 rng_;
    Ts   now_{0};
    Price last_mid_{0};
    std::uint64_t applied_{0};
    std::vector<OrderId> live_;     // ids this generator owns and may cancel
};

// ---------------------------------------------------------------------------
// Bivariate Hawkes process for aggressive (market) order arrivals.
//
//   lambda_b(t) = mu + SUM_{buy  t_i<t} a_self *exp(-beta (t-t_i))
//                     + SUM_{sell t_i<t} a_cross*exp(-beta (t-t_i))
//
// Self-excitation reproduces the order-splitting and momentum-ignition
// clustering seen in real tapes; cross-excitation reproduces the
// liquidity-taking response of the other side. Simulated by Ogata's thinning
// algorithm, with the intensity kept in closed form via the exponential
// kernel's recursion (so each step is O(1), not O(history)).
//
// Stability requires (a_self + a_cross) / beta < 1; the branching ratio
// n = (a_self+a_cross)/beta is the expected number of children per event.
// ---------------------------------------------------------------------------
struct HawkesConfig {
    // Defaults are calibrated so the UNCONDITIONAL arrival rate,
    // mu / (1 - branching_ratio), matches ZIConfig::mu_market. The two models
    // then deliver the same average aggressive volume and differ only in how
    // it is clustered in time, which is the comparison worth making.
    double mu      {6.6};    // baseline intensity, events/second/side
    double a_self  {6.0};    // self-excitation jump
    double a_cross {3.0};    // cross-excitation jump
    double beta    {20.0};   // decay rate (1/s); mean memory 1/beta
    Qty    lot_min {5};
    Qty    lot_max {25};
    ClientId client_base{2000};
    std::uint32_t n_traders{32};
    std::uint64_t seed{7};
};

class HawkesFlowGenerator {
public:
    explicit HawkesFlowGenerator(HawkesConfig cfg = {});

    // Next aggressive order (always Kind::Market). Advances internal time.
    [[nodiscard]] FlowEvent next();

    // Aggressive flow also comes from many participants, for the same reason.
    [[nodiscard]] ClientId draw_client();

    [[nodiscard]] double intensity(Side s) const noexcept {
        return cfg_.mu + (s == Side::Buy ? lam_b_ : lam_s_);
    }
    [[nodiscard]] double branching_ratio() const noexcept {
        return (cfg_.a_self + cfg_.a_cross) / cfg_.beta;
    }
    [[nodiscard]] Ts clock() const noexcept { return now_; }
    void set_clock(Ts t) noexcept { now_ = t; }

private:
    void decay_to(double dt) noexcept;

    HawkesConfig cfg_;
    std::mt19937_64 rng_;
    double lam_b_{0.0};   // excitation component only (baseline added on read)
    double lam_s_{0.0};
    Ts     now_{0};
};

// ---------------------------------------------------------------------------
// Informed order flow -- the source of adverse selection.
//
// A latent "efficient price" P* follows a random walk that nobody in the book
// can see. Informed traders arrive as a Poisson process and, when P* has
// drifted more than `threshold` ticks away from the visible mid, cross the
// spread in that direction. The book's mid then chases P*.
//
// This matters more than any other piece of the simulation. Zero-intelligence
// and Hawkes flow both pick their side by coin flip, so they carry no
// information: a market maker quoting against them captures the spread almost
// risk-free and posts a Sharpe in the thousands, which is an artefact of the
// null model rather than a result. Informed flow is what makes passive
// liquidity provision genuinely risky -- you get filled on the buy side
// precisely when the price is about to fall -- and it is what forces the
// inventory term in Avellaneda-Stoikov to earn its keep.
//
// This is the Glosten-Milgrom picture: the spread a maker must quote is set by
// the probability that the counterparty knows something.
// ---------------------------------------------------------------------------
struct InformedConfig {
    double   lambda         {20.0};  // informed arrivals / second (both sides)
    double   sigma_ticks_s  {0.9};   // diffusive volatility of P*, ticks/sqrt(second)
    // Jump component. Pure diffusion makes information arrive in infinitesimal
    // slices that the book absorbs without anyone getting hurt; real adverse
    // selection is concentrated in news, where the fair price relocates faster
    // than a maker can pull its quotes. Without jumps a market maker in this
    // simulation is never actually picked off.
    double   jump_rate_s    {0.50};  // jumps per second
    double   jump_size_ticks{4.0};   // standard deviation of a jump, ticks
    Price    threshold      {1};     // minimum edge, in ticks, before trading
    Qty      lot_min        {5};
    Qty      lot_max        {25};
    // Order size scales with the perceived mispricing, capped at this
    // multiple of the base draw. A trader who knows the price is 30 ticks
    // wrong does not send 10 lots -- and it is precisely those size-scaled,
    // information-driven sweeps that inflict adverse selection on a maker.
    // The limit price at P* is what keeps the size safe: however large the
    // order, it stops buying the moment the book is no longer cheap.
    double   size_edge_cap  {25.0};
    ClientId client_base    {3000};
    std::uint32_t n_traders {16};
    std::uint64_t seed      {11};
};

class InformedFlowGenerator {
public:
    explicit InformedFlowGenerator(InformedConfig cfg = {}, double initial_price = 10000.0);

    // Advances the latent price and returns the next informed arrival, as a
    // marketable limit priced at the trader's valuation. `qty` is zero when
    // the edge did not clear the threshold -- the trader looked and passed,
    // which keeps the arrival process independent of the book.
    [[nodiscard]] FlowEvent next(const OrderBook& book);

    [[nodiscard]] double efficient_price() const noexcept { return p_star_; }
    [[nodiscard]] Ts clock() const noexcept { return now_; }
    void set_clock(Ts t) noexcept { now_ = t; }
    void reset(double initial_price) noexcept { p_star_ = initial_price; now_ = 0; }

private:
    InformedConfig cfg_;
    std::mt19937_64 rng_;
    double p_star_;
    Ts     now_{0};
};

}  // namespace lob

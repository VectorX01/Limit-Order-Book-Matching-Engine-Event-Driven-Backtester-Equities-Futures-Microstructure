// SPDX-License-Identifier: MIT
//
// Runs the bundled strategies against synthetic order flow and prints a
// results table. Multiple seeds are run per strategy because a single 60s
// simulation of a market maker is mostly noise -- reporting one lucky path as
// if it were a track record is the classic backtest sin.

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <numeric>
#include <algorithm>
#include <string>
#include <vector>

#include "lob/backtest.hpp"

using namespace lob;

namespace {

struct Agg {
    std::vector<double> pnl, sharpe_sess, sharpe_ann, mdd, mean_pos, fill_ratio, edge_per_lot;
    std::vector<double> volume, fills, maker_frac, markout, capture, spread;
};

double mean(const std::vector<double>& v) {
    return v.empty() ? 0.0 : std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
}
double stdev(const std::vector<double>& v) {
    if (v.size() < 2) return 0.0;
    const double m = mean(v);
    double s = 0.0;
    for (double x : v) s += (x - m) * (x - m);
    return std::sqrt(s / static_cast<double>(v.size() - 1));
}

void print_stat(const char* label, const std::vector<double>& v, const char* fmt = "%10.3f") {
    std::printf("  %-26s ", label);
    std::printf(fmt, mean(v));
    std::printf("  +/- ");
    std::printf(fmt, stdev(v));
    std::printf("   [");
    double lo = v.empty() ? 0 : *std::min_element(v.begin(), v.end());
    double hi = v.empty() ? 0 : *std::max_element(v.begin(), v.end());
    std::printf(fmt, lo); std::printf(", "); std::printf(fmt, hi);
    std::printf("]\n");
}

BacktestConfig base_config(Ts duration_ns) {
    BacktestConfig cfg;
    cfg.duration_ns = duration_ns;
    cfg.order_latency_ns = 250'000;      // 250us round trip -- colo-ish, not fantasy
    cfg.sample_interval_ns = 50'000'000; // 20 Hz
    cfg.flow = FlowModel::Full;
    cfg.tick_value = 0.01;
    cfg.fees.taker_bps = 2.0;
    cfg.fees.maker_bps = -0.5;
    return cfg;
}

void run_market_maker(int seeds, Ts duration_ns, std::ofstream* csv) {
    Agg a;
    BacktestResult last;
    std::printf("\n=== Market maker (Avellaneda-Stoikov, inventory-skewed) ===\n");
    for (int s = 0; s < seeds; ++s) {
        BacktestConfig cfg = base_config(duration_ns);
        cfg.seed = 1000 + static_cast<std::uint64_t>(s);
        MMConfig mm;
        mm.quote_size = 5;
        mm.max_position = 40;
        mm.hard_position = 70;
        Backtester bt(cfg, std::make_unique<MarketMaker>(mm));
        BacktestResult r = bt.run();
        a.pnl.push_back(r.net_pnl_ticks);
        a.sharpe_sess.push_back(r.sharpe_per_session);
        a.sharpe_ann.push_back(r.sharpe_annualized);
        a.markout.push_back(r.adverse_drift_ticks);
        a.capture.push_back(r.spread_capture_ticks);
        a.spread.push_back(r.avg_spread_ticks);
        a.mdd.push_back(r.max_drawdown_ticks);
        a.mean_pos.push_back(r.mean_abs_position);
        a.fill_ratio.push_back(r.fill_ratio);
        a.edge_per_lot.push_back(r.pnl_per_round_trip);
        a.volume.push_back(static_cast<double>(r.volume));
        a.fills.push_back(static_cast<double>(r.fills));
        a.maker_frac.push_back(r.fills ? static_cast<double>(r.maker_fills) /
                                         static_cast<double>(r.fills) : 0.0);
        last = std::move(r);
    }
    std::printf("  seeds: %d, simulated seconds each: %.1f\n", seeds,
                static_cast<double>(duration_ns) / 1e9);
    std::printf("  %-26s %10s      %10s   [%s]\n", "metric", "mean", "stdev", "min, max");
    print_stat("net P&L (ticks)",        a.pnl);
    print_stat("edge per lot (ticks)",   a.edge_per_lot, "%10.4f");
    print_stat("spread capture (ticks/lot)", a.capture, "%10.4f");
    print_stat("1s adverse drift (tk/lot)",  a.markout, "%10.4f");
    print_stat("max drawdown (ticks)",   a.mdd);
    print_stat("mean |inventory| (lots)",a.mean_pos);
    print_stat("volume (lots)",          a.volume, "%10.0f");
    print_stat("fills",                  a.fills, "%10.0f");
    print_stat("maker fill fraction",    a.maker_frac);
    print_stat("order fill ratio",       a.fill_ratio, "%10.4f");
    print_stat("book spread (ticks)",    a.spread);
    print_stat("Sharpe over the session",a.sharpe_sess);

    // Across-seed inference. Each seed is an independent path, so the mean
    // P&L and its standard error are the only defensible statement about
    // whether there is an edge at all.
    const double m = mean(a.pnl), sd = stdev(a.pnl);
    const double se = sd / std::sqrt(static_cast<double>(a.pnl.size()));
    const double t  = se > 0 ? m / se : 0.0;
    std::printf("\n  across %zu seeds: mean P&L %.1f ticks, stderr %.1f, t = %.2f\n",
                a.pnl.size(), m, se, t);
    std::printf("  naive annualized Sharpe would read %.0f -- NOT reported as a result.\n"
                "  Scaling a %.0f-second sample to a year multiplies the estimate by\n"
                "  sqrt(%.0f); the sampling error scales with it. The session Sharpe and\n"
                "  the across-seed t-statistic above are the honest statements.\n",
                mean(a.sharpe_ann), static_cast<double>(duration_ns) / 1e9,
                (252.0 * 6.5 * 3600.0) / (static_cast<double>(duration_ns) / 1e9));
    std::printf("  last run: fees %.1f ticks, final position %lld, informed trades %lld,\n"
                "            total market events %lld\n",
                last.fees_ticks, (long long)last.final_position,
                (long long)last.informed_trades, (long long)last.market_events);

    if (csv && csv->is_open()) {
        *csv << "# market_maker equity curve, last seed\n";
        *csv << "t_ns,equity_ticks,position,mid\n";
        for (std::size_t i = 0; i < last.equity_curve.size(); ++i) {
            *csv << last.equity_ts[i] << "," << last.equity_curve[i] << ","
                 << last.position_series[i] << "," << last.mid_series[i] << "\n";
        }
    }
}

void run_twap(int seeds, Ts duration_ns) {
    std::printf("\n=== TWAP execution (implementation shortfall) ===\n");
    std::vector<double> shortfall, filled, aggr_bps;
    for (int s = 0; s < seeds; ++s) {
        BacktestConfig cfg = base_config(duration_ns);
        cfg.seed = 2000 + static_cast<std::uint64_t>(s);
        TWAPConfig tc;
        tc.side = Side::Buy;
        tc.parent_qty = 1500;
        tc.slices = 30;
        tc.start_ns = duration_ns / 20;
        tc.end_ns   = duration_ns - duration_ns / 10;
        auto strat = std::make_unique<TWAPExecutor>(tc);
        TWAPExecutor* raw = strat.get();
        Backtester bt(cfg, std::move(strat));
        BacktestResult r = bt.run();
        shortfall.push_back(raw->shortfall_ticks());
        filled.push_back(static_cast<double>(raw->executed()));
        const double mid = raw->arrival_mid();
        aggr_bps.push_back(mid > 0 ? 1e4 * raw->shortfall_ticks() / mid : 0.0);
        (void)r;
    }
    std::printf("  parent order: BUY 1500 lots sliced 30 ways, marketable IOC children\n");
    std::printf("  %-26s %10s      %10s   [%s]\n", "metric", "mean", "stdev", "min, max");
    print_stat("shortfall vs arrival (ticks)", shortfall, "%10.4f");
    print_stat("shortfall (bps)",              aggr_bps,  "%10.3f");
    print_stat("filled (lots)",                filled,    "%10.0f");
    std::printf("  (positive shortfall = paid more than the arrival mid, which is what\n"
                "   crossing the spread should cost. Half the quoted spread is the floor.)\n");
}

}  // namespace

int main(int argc, char** argv) {
    int seeds = 20;
    double seconds = 60.0;
    std::string csv_path = "results/equity_curve.csv";
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--seeds") && i + 1 < argc) seeds = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = std::atof(argv[++i]);
        else if (!std::strcmp(argv[i], "--csv") && i + 1 < argc) csv_path = argv[++i];
        else if (!std::strcmp(argv[i], "-h")) {
            std::printf("usage: %s [--seeds N] [--seconds S] [--csv path]\n", argv[0]);
            return 0;
        }
    }
    const Ts duration = static_cast<Ts>(seconds * 1e9);

    std::printf("Event-driven backtest on synthetic order flow\n");
    std::printf("flow model: zero-intelligence limit/cancel + Hawkes-clustered aggressive flow\n"
                "          + informed traders following a latent efficient price\n");
    std::printf("latency: 250us strategy->exchange | fees: 2.0bps taker, -0.5bps maker rebate\n");

    std::ofstream csv(csv_path);
    run_market_maker(seeds, duration, &csv);
    run_twap(seeds, duration);
    if (csv.is_open()) std::printf("\nwrote %s\n", csv_path.c_str());
    return 0;
}

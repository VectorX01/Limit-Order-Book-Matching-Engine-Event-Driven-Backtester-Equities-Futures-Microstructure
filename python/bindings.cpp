// SPDX-License-Identifier: MIT
//
// pybind11 bindings for the matching engine.
//
// The boundary is drawn so that Python drives *scenarios* and C++ runs the
// inner loop. Per-order calls from Python cost a few microseconds of interop,
// which would swamp the ~50ns the engine actually takes -- so the bulk paths
// (running a simulation, replaying a batch of messages, pulling a time series)
// all cross the boundary once and return NumPy arrays.

#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <memory>
#include <vector>

#include "lob/analytics.hpp"
#include "lob/backtest.hpp"
#include "lob/generators.hpp"
#include "lob/latency.hpp"
#include "lob/order_book.hpp"

namespace py = pybind11;
using namespace lob;
using namespace pybind11::literals;

namespace {

// Copy a vector into a fresh NumPy array (owned by Python).
template <class T>
py::array_t<T> to_numpy(const std::vector<T>& v) {
    py::array_t<T> a(static_cast<py::ssize_t>(v.size()));
    if (!v.empty()) std::memcpy(a.mutable_data(), v.data(), v.size() * sizeof(T));
    return a;
}

// A Strategy whose callbacks are Python callables. Slower than a C++ strategy
// (one interop round trip per event) but it lets you prototype a quoting rule
// in a notebook against the real engine.
class PyStrategy : public Strategy {
public:
    PyStrategy(std::string name, py::object on_book, py::object on_fill, py::object on_timer,
               py::object on_start)
        : name_(std::move(name)), on_book_(std::move(on_book)), on_fill_(std::move(on_fill)),
          on_timer_(std::move(on_timer)), on_start_(std::move(on_start)) {}

    const char* name() const override { return name_.c_str(); }

    void on_start(StrategyContext& ctx) override { call(on_start_, ctx); }
    void on_book(StrategyContext& ctx) override  { call(on_book_, ctx); }
    void on_timer(StrategyContext& ctx) override { call(on_timer_, ctx); }
    void on_fill(StrategyContext& ctx, const Fill& f) override {
        if (on_fill_.is_none()) return;
        py::gil_scoped_acquire gil;
        on_fill_(py::cast(&ctx, py::return_value_policy::reference), f);
    }

private:
    void call(const py::object& fn, StrategyContext& ctx) {
        if (fn.is_none()) return;
        py::gil_scoped_acquire gil;
        fn(py::cast(&ctx, py::return_value_policy::reference));
    }
    std::string name_;
    py::object on_book_, on_fill_, on_timer_, on_start_;
};

}  // namespace

PYBIND11_MODULE(_lobcore, m) {
    m.doc() = "Limit order book, matching engine and event-driven backtester (C++ core)";
    m.attr("__version__") = "0.1.0";

    // -- enums ---------------------------------------------------------------
    py::enum_<Side>(m, "Side")
        .value("BUY", Side::Buy)
        .value("SELL", Side::Sell);

    py::enum_<OrdType>(m, "OrdType")
        .value("LIMIT", OrdType::Limit)
        .value("MARKET", OrdType::Market);

    py::enum_<TIF>(m, "TIF", "Time in force")
        .value("GTC", TIF::GTC, "rest until cancelled")
        .value("IOC", TIF::IOC, "fill what you can, cancel the rest")
        .value("FOK", TIF::FOK, "all or nothing, immediately")
        .value("POST_ONLY", TIF::PostOnly, "reject if it would take liquidity");

    py::enum_<STP>(m, "STP", "Self-trade prevention policy")
        .value("NONE", STP::None)
        .value("CANCEL_RESTING", STP::CancelResting)
        .value("CANCEL_TAKER", STP::CancelTaker)
        .value("CANCEL_BOTH", STP::CancelBoth);

    py::enum_<RejectReason>(m, "RejectReason")
        .value("NONE", RejectReason::None)
        .value("UNKNOWN_ORDER", RejectReason::UnknownOrder)
        .value("DUPLICATE_ORDER_ID", RejectReason::DuplicateOrderId)
        .value("PRICE_OUT_OF_BAND", RejectReason::PriceOutOfBand)
        .value("INVALID_QUANTITY", RejectReason::InvalidQuantity)
        .value("POST_ONLY_WOULD_CROSS", RejectReason::PostOnlyWouldCross)
        .value("FOK_UNFILLABLE", RejectReason::FillOrKillUnfillable)
        .value("MARKET_NO_LIQUIDITY", RejectReason::MarketOrderNoLiquidity)
        .value("SELF_TRADE_PREVENTED", RejectReason::SelfTradePrevented);

    py::enum_<EventType>(m, "EventType")
        .value("ACCEPTED", EventType::Accepted)
        .value("REJECTED", EventType::Rejected)
        .value("FILL", EventType::Fill)
        .value("CANCELED", EventType::Canceled)
        .value("REPLACED", EventType::Replaced);

    py::enum_<FlowModel>(m, "FlowModel")
        .value("ZERO_INTELLIGENCE", FlowModel::ZeroIntelligence)
        .value("ZI_PLUS_HAWKES", FlowModel::ZIPlusHawkes)
        .value("FULL", FlowModel::Full);

    // -- value types ---------------------------------------------------------
    py::class_<TopOfBook>(m, "TopOfBook")
        .def_readonly("bid", &TopOfBook::bid_px)
        .def_readonly("ask", &TopOfBook::ask_px)
        .def_readonly("bid_qty", &TopOfBook::bid_qty)
        .def_readonly("ask_qty", &TopOfBook::ask_qty)
        .def_property_readonly("two_sided", &TopOfBook::two_sided)
        .def_property_readonly("spread", &TopOfBook::spread)
        .def("__repr__", [](const TopOfBook& t) {
            return "<TopOfBook " + std::to_string(t.bid_qty) + " @ " + std::to_string(t.bid_px) +
                   " | " + std::to_string(t.ask_px) + " x " + std::to_string(t.ask_qty) + ">";
        });

    py::class_<SubmitResult>(m, "SubmitResult")
        .def_readonly("order_id", &SubmitResult::order_id)
        .def_readonly("filled", &SubmitResult::filled)
        .def_readonly("leaves", &SubmitResult::leaves)
        .def_readonly("notional", &SubmitResult::notional)
        .def_readonly("accepted", &SubmitResult::accepted)
        .def_readonly("resting", &SubmitResult::resting)
        .def_readonly("reason", &SubmitResult::reason)
        .def_property_readonly("avg_fill_price", &SubmitResult::avg_fill_px)
        .def("__repr__", [](const SubmitResult& r) {
            return "<SubmitResult id=" + std::to_string(r.order_id) +
                   " filled=" + std::to_string(r.filled) +
                   " leaves=" + std::to_string(r.leaves) +
                   (r.accepted ? "" : std::string(" rejected=") +
                                      std::string(to_string(r.reason))) + ">";
        });

    py::class_<ExecReport>(m, "ExecReport")
        .def_readonly("seq", &ExecReport::seq)
        .def_readonly("ts", &ExecReport::ts)
        .def_readonly("order_id", &ExecReport::order_id)
        .def_readonly("contra_id", &ExecReport::contra_id)
        .def_readonly("client", &ExecReport::client)
        .def_readonly("price", &ExecReport::price)
        .def_readonly("qty", &ExecReport::qty)
        .def_readonly("leaves", &ExecReport::leaves)
        .def_readonly("type", &ExecReport::type)
        .def_readonly("side", &ExecReport::side)
        .def_readonly("aggressor", &ExecReport::aggressor)
        .def_readonly("reason", &ExecReport::reason);

    py::class_<Trade>(m, "Trade")
        .def_readonly("seq", &Trade::seq)
        .def_readonly("ts", &Trade::ts)
        .def_readonly("price", &Trade::price)
        .def_readonly("qty", &Trade::qty)
        .def_readonly("aggressor_side", &Trade::aggressor_side)
        .def_readonly("maker_id", &Trade::maker_id)
        .def_readonly("taker_id", &Trade::taker_id)
        .def("__repr__", [](const Trade& t) {
            return "<Trade " + std::to_string(t.qty) + " @ " + std::to_string(t.price) + ">";
        });

    py::class_<OrderBook::Level>(m, "Level")
        .def_readonly("price", &OrderBook::Level::price)
        .def_readonly("qty", &OrderBook::Level::qty)
        .def_readonly("orders", &OrderBook::Level::orders)
        .def("__repr__", [](const OrderBook::Level& l) {
            return "<Level " + std::to_string(l.qty) + " @ " + std::to_string(l.price) + " (" +
                   std::to_string(l.orders) + " orders)>";
        });

    py::class_<MicroState>(m, "MicroState")
        .def_readonly("ts", &MicroState::ts)
        .def_readonly("bid", &MicroState::bid)
        .def_readonly("ask", &MicroState::ask)
        .def_readonly("bid_qty", &MicroState::bid_qty)
        .def_readonly("ask_qty", &MicroState::ask_qty)
        .def_readonly("mid", &MicroState::mid)
        .def_readonly("microprice", &MicroState::microprice)
        .def_readonly("spread", &MicroState::spread)
        .def_readonly("spread_bps", &MicroState::spread_bps)
        .def_readonly("imbalance", &MicroState::imbalance)
        .def_readonly("depth_imbalance", &MicroState::depth_imbalance)
        .def_readonly("valid", &MicroState::valid);

    py::class_<Fill>(m, "Fill")
        .def_readonly("ts", &Fill::ts)
        .def_readonly("order_id", &Fill::order_id)
        .def_readonly("side", &Fill::side)
        .def_readonly("price", &Fill::price)
        .def_readonly("qty", &Fill::qty)
        .def_readonly("leaves", &Fill::leaves)
        .def_readonly("aggressor", &Fill::aggressor);

    // -- configuration -------------------------------------------------------
    py::class_<BookConfig>(m, "BookConfig")
        .def(py::init<>())
        .def_readwrite("min_price", &BookConfig::min_price)
        .def_readwrite("market_protection", &BookConfig::market_protection)
        .def_readwrite("stp", &BookConfig::stp)
        .def_readwrite("collect_events", &BookConfig::collect_events)
        .def_readwrite("collect_trades", &BookConfig::collect_trades)
        .def_readwrite("pool_reserve", &BookConfig::pool_reserve)
        .def_readwrite("map_reserve", &BookConfig::map_reserve);

    // -- the book ------------------------------------------------------------
    py::class_<OrderBook>(m, "OrderBook")
        .def(py::init<BookConfig>(), py::arg("config") = BookConfig{})
        .def("submit",
             [](OrderBook& b, Side side, Price price, Qty qty, TIF tif, ClientId client,
                OrdType type, OrderId order_id) {
                 return b.submit(NewOrder{client, side, type, tif, price, qty, order_id});
             },
             py::arg("side"), py::arg("price"), py::arg("qty"), py::arg("tif") = TIF::GTC,
             py::arg("client") = 1, py::arg("type") = OrdType::Limit,
             py::arg("order_id") = kInvalidOrderId,
             "Submit an order. Returns a SubmitResult.\n\n"
             "client identifies the participant and only matters for self-trade\n"
             "prevention, which is off by default (BookConfig.stp = STP.NONE).\n"
             "Turn it on and orders sharing a client id will not trade with\n"
             "each other.")
        .def("submit_market",
             [](OrderBook& b, Side side, Qty qty, ClientId client) {
                 return b.submit(NewOrder{client, side, OrdType::Market, TIF::IOC,
                                          kInvalidPrice, qty, kInvalidOrderId});
             },
             py::arg("side"), py::arg("qty"), py::arg("client") = 1)
        .def("cancel", &OrderBook::cancel, py::arg("order_id"),
             "Cancel a resting order. False if the id is unknown.")
        .def("modify", &OrderBook::modify, py::arg("order_id"), py::arg("qty"), py::arg("price"),
             "Cancel/replace. Reducing quantity at the same price keeps queue priority.")
        .def("depth", &OrderBook::depth, py::arg("side"), py::arg("levels") = 10)
        .def("qty_at", &OrderBook::qty_at, py::arg("side"), py::arg("price"))
        .def("orders_at", &OrderBook::orders_at, py::arg("side"), py::arg("price"))
        .def("queue_ahead", &OrderBook::queue_ahead, py::arg("order_id"),
             "Quantity ahead of this order in its price level's FIFO queue.")
        .def("has_order", &OrderBook::has_order, py::arg("order_id"))
        .def("total_qty", &OrderBook::total_qty, py::arg("side"))
        .def("clear", &OrderBook::clear)
        .def("clear_events", &OrderBook::clear_events)
        .def("set_time", &OrderBook::set_time, py::arg("ts_ns"))
        .def("check_invariants",
             [](const OrderBook& b) {
                 std::string err;
                 const bool ok = b.check_invariants(&err);
                 return py::make_tuple(ok, err);
             },
             "Full structural self-check. Returns (ok, message).")
        .def("micro_state", [](const OrderBook& b, std::size_t levels) {
                 return compute_micro_state(b, levels);
             }, py::arg("depth_levels") = 5)
        .def_property_readonly("top", &OrderBook::top)
        .def_property_readonly("best_bid", &OrderBook::best_bid)
        .def_property_readonly("best_ask", &OrderBook::best_ask)
        .def_property_readonly("best_bid_qty", &OrderBook::best_bid_qty)
        .def_property_readonly("best_ask_qty", &OrderBook::best_ask_qty)
        .def_property_readonly("live_orders", &OrderBook::live_orders)
        .def_property_readonly("now", &OrderBook::now)
        .def_property_readonly("seq", &OrderBook::seq)
        .def_property_readonly("events", &OrderBook::events)
        .def_property_readonly("trades", &OrderBook::trades)
        .def("num_price_levels", &OrderBook::num_price_levels, py::arg("side"))
        .def("__repr__", [](const OrderBook& b) {
            return "<OrderBook " + std::to_string(b.best_bid_qty()) + " @ " +
                   std::to_string(b.best_bid()) + " | " + std::to_string(b.best_ask()) + " x " +
                   std::to_string(b.best_ask_qty()) + ", " +
                   std::to_string(b.live_orders()) + " orders>";
        });

    // -- flow generators -----------------------------------------------------
    py::class_<ZIConfig>(m, "ZIConfig")
        .def(py::init<>())
        .def_readwrite("lambda_limit", &ZIConfig::lambda_limit)
        .def_readwrite("mu_market", &ZIConfig::mu_market)
        .def_readwrite("theta_cancel", &ZIConfig::theta_cancel)
        .def_readwrite("offset_decay", &ZIConfig::offset_decay)
        .def_readwrite("limit_lot_min", &ZIConfig::limit_lot_min)
        .def_readwrite("limit_lot_max", &ZIConfig::limit_lot_max)
        .def_readwrite("market_lot_min", &ZIConfig::market_lot_min)
        .def_readwrite("market_lot_max", &ZIConfig::market_lot_max)
        .def_readwrite("initial_mid", &ZIConfig::initial_mid)
        .def_readwrite("initial_spread", &ZIConfig::initial_spread)
        .def_readwrite("enable_market_orders", &ZIConfig::enable_market_orders)
        .def_readwrite("seed", &ZIConfig::seed);

    py::class_<HawkesConfig>(m, "HawkesConfig")
        .def(py::init<>())
        .def_readwrite("mu", &HawkesConfig::mu)
        .def_readwrite("a_self", &HawkesConfig::a_self)
        .def_readwrite("a_cross", &HawkesConfig::a_cross)
        .def_readwrite("beta", &HawkesConfig::beta)
        .def_readwrite("lot_min", &HawkesConfig::lot_min)
        .def_readwrite("lot_max", &HawkesConfig::lot_max)
        .def_readwrite("seed", &HawkesConfig::seed);

    py::class_<InformedConfig>(m, "InformedConfig")
        .def(py::init<>())
        .def_readwrite("lambda_", &InformedConfig::lambda)
        .def_readwrite("sigma_ticks_s", &InformedConfig::sigma_ticks_s)
        .def_readwrite("jump_rate_s", &InformedConfig::jump_rate_s)
        .def_readwrite("jump_size_ticks", &InformedConfig::jump_size_ticks)
        .def_readwrite("threshold", &InformedConfig::threshold)
        .def_readwrite("lot_min", &InformedConfig::lot_min)
        .def_readwrite("lot_max", &InformedConfig::lot_max)
        .def_readwrite("size_edge_cap", &InformedConfig::size_edge_cap)
        .def_readwrite("seed", &InformedConfig::seed);

    py::class_<ZIFlowGenerator>(m, "ZIFlowGenerator")
        .def(py::init<ZIConfig>(), py::arg("config") = ZIConfig{})
        .def("seed_book", &ZIFlowGenerator::seed_book, py::arg("book"),
             "Populate an empty book with a plausible opening ladder.")
        .def("step", &ZIFlowGenerator::step, py::arg("book"),
             "Draw and apply one event. Returns nothing useful; use run() for bulk.")
        .def("run",
             [](ZIFlowGenerator& g, OrderBook& book, std::uint64_t n, std::size_t drain_every) {
                 py::gil_scoped_release release;
                 for (std::uint64_t i = 0; i < n; ++i) {
                     g.step(book);
                     if (drain_every && (i % drain_every) == 0) book.clear_events();
                 }
             },
             py::arg("book"), py::arg("events"), py::arg("drain_every") = 256,
             "Run `events` synthetic events through the book. Stays in C++ throughout.")
        .def_property_readonly("clock", &ZIFlowGenerator::clock);

    py::class_<HawkesFlowGenerator>(m, "HawkesFlowGenerator")
        .def(py::init<HawkesConfig>(), py::arg("config") = HawkesConfig{})
        .def("next", &HawkesFlowGenerator::next)
        .def_property_readonly("branching_ratio", &HawkesFlowGenerator::branching_ratio)
        .def("intensity", &HawkesFlowGenerator::intensity, py::arg("side"));

    py::class_<FlowEvent> flow_event(m, "FlowEvent");
    py::enum_<FlowEvent::Kind>(flow_event, "Kind")
        .value("LIMIT", FlowEvent::Kind::Limit)
        .value("MARKET", FlowEvent::Kind::Market)
        .value("CANCEL", FlowEvent::Kind::Cancel);
    flow_event.def_readonly("ts", &FlowEvent::ts)
        .def_readonly("kind", &FlowEvent::kind)
        .def_readonly("side", &FlowEvent::side)
        .def_readonly("price", &FlowEvent::price)
        .def_readonly("qty", &FlowEvent::qty);

    // -- analytics -----------------------------------------------------------
    py::class_<OFICalculator>(m, "OFICalculator",
        "Order flow imbalance (Cont, Kukanov & Stoikov 2014).")
        .def(py::init<>())
        .def("update", &OFICalculator::update, py::arg("top_of_book"))
        .def("reset", &OFICalculator::reset)
        .def_property_readonly("cumulative", &OFICalculator::cumulative);

    py::class_<RollingStats>(m, "RollingStats")
        .def(py::init<std::size_t>(), py::arg("window") = 256)
        .def("on_mid", &RollingStats::on_mid, py::arg("mid"))
        .def("on_trade", &RollingStats::on_trade, py::arg("trade"))
        .def_property_readonly("realized_vol", &RollingStats::realized_vol)
        .def_property_readonly("trade_flow_imbalance", &RollingStats::trade_flow_imbalance)
        .def_property_readonly("mean_mid", &RollingStats::mean_mid);

    m.def("compute_micro_state", &compute_micro_state, py::arg("book"),
          py::arg("depth_levels") = 5);

    // -- latency histogram ---------------------------------------------------
    py::class_<LatencyHistogram>(m, "LatencyHistogram")
        .def(py::init<>())
        .def("record", &LatencyHistogram::record, py::arg("ns"))
        .def("percentile", &LatencyHistogram::percentile, py::arg("q"))
        .def("reset", &LatencyHistogram::reset)
        .def_property_readonly("count", &LatencyHistogram::count)
        .def_property_readonly("mean", &LatencyHistogram::mean)
        .def_property_readonly("max", &LatencyHistogram::max);

    // -- backtester ----------------------------------------------------------
    py::class_<FeeModel>(m, "FeeModel")
        .def(py::init<>())
        .def(py::init([](double taker_bps, double maker_bps) {
                 return FeeModel{taker_bps, maker_bps};
             }), py::arg("taker_bps"), py::arg("maker_bps"))
        .def_readwrite("taker_bps", &FeeModel::taker_bps)
        .def_readwrite("maker_bps", &FeeModel::maker_bps);

    py::class_<Portfolio>(m, "Portfolio")
        .def_readonly("position", &Portfolio::position)
        .def_readonly("cash", &Portfolio::cash)
        .def_readonly("fees_paid", &Portfolio::fees_paid)
        .def_readonly("volume_traded", &Portfolio::volume_traded)
        .def_readonly("n_fills", &Portfolio::n_fills)
        .def("equity", &Portfolio::equity, py::arg("mark_price"));

    py::class_<BacktestConfig>(m, "BacktestConfig")
        .def(py::init<>())
        .def_readwrite("duration_ns", &BacktestConfig::duration_ns)
        .def_readwrite("order_latency_ns", &BacktestConfig::order_latency_ns)
        .def_readwrite("sample_interval_ns", &BacktestConfig::sample_interval_ns)
        .def_readwrite("fees", &BacktestConfig::fees)
        .def_readwrite("tick_value", &BacktestConfig::tick_value)
        .def_readwrite("flow", &BacktestConfig::flow)
        .def_readwrite("zi", &BacktestConfig::zi)
        .def_readwrite("hawkes", &BacktestConfig::hawkes)
        .def_readwrite("informed", &BacktestConfig::informed)
        .def_readwrite("seed", &BacktestConfig::seed)
        .def_readwrite("strategy_client", &BacktestConfig::strategy_client);

    py::class_<MMConfig>(m, "MMConfig")
        .def(py::init<>())
        .def_readwrite("quote_size", &MMConfig::quote_size)
        .def_readwrite("max_position", &MMConfig::max_position)
        .def_readwrite("hard_position", &MMConfig::hard_position)
        .def_readwrite("gamma", &MMConfig::gamma)
        .def_readwrite("kappa", &MMConfig::kappa)
        .def_readwrite("horizon_sec", &MMConfig::horizon_sec)
        .def_readwrite("min_half_spread", &MMConfig::min_half_spread)
        .def_readwrite("max_half_spread", &MMConfig::max_half_spread)
        .def_readwrite("requote_interval_ns", &MMConfig::requote_interval_ns);

    py::class_<TWAPConfig>(m, "TWAPConfig")
        .def(py::init<>())
        .def_readwrite("side", &TWAPConfig::side)
        .def_readwrite("parent_qty", &TWAPConfig::parent_qty)
        .def_readwrite("slices", &TWAPConfig::slices)
        .def_readwrite("start_ns", &TWAPConfig::start_ns)
        .def_readwrite("end_ns", &TWAPConfig::end_ns)
        .def_readwrite("cross_ticks", &TWAPConfig::cross_ticks)
        .def_readwrite("use_market", &TWAPConfig::use_market);

    py::class_<BacktestResult>(m, "BacktestResult")
        .def_readonly("strategy", &BacktestResult::strategy)
        .def_readonly("net_pnl_ticks", &BacktestResult::net_pnl_ticks)
        .def_readonly("gross_pnl_ticks", &BacktestResult::gross_pnl_ticks)
        .def_readonly("fees_ticks", &BacktestResult::fees_ticks)
        .def_readonly("pnl_currency", &BacktestResult::pnl_currency)
        .def_readonly("final_position", &BacktestResult::final_position)
        .def_readonly("max_abs_position", &BacktestResult::max_abs_position)
        .def_readonly("mean_abs_position", &BacktestResult::mean_abs_position)
        .def_readonly("volume", &BacktestResult::volume)
        .def_readonly("fills", &BacktestResult::fills)
        .def_readonly("maker_fills", &BacktestResult::maker_fills)
        .def_readonly("taker_fills", &BacktestResult::taker_fills)
        .def_readonly("orders_sent", &BacktestResult::orders_sent)
        .def_readonly("cancels_sent", &BacktestResult::cancels_sent)
        .def_readonly("fill_ratio", &BacktestResult::fill_ratio)
        .def_readonly("sharpe_per_session", &BacktestResult::sharpe_per_session)
        .def_readonly("sharpe_annualized", &BacktestResult::sharpe_annualized)
        .def_readonly("max_drawdown_ticks", &BacktestResult::max_drawdown_ticks)
        .def_readonly("pnl_per_lot_ticks", &BacktestResult::pnl_per_round_trip)
        .def_readonly("spread_capture_ticks", &BacktestResult::spread_capture_ticks)
        .def_readonly("adverse_drift_ticks", &BacktestResult::adverse_drift_ticks)
        .def_readonly("markout_total_ticks", &BacktestResult::markout_total_ticks)
        .def_readonly("avg_spread_ticks", &BacktestResult::avg_spread_ticks)
        .def_readonly("market_events", &BacktestResult::market_events)
        .def_readonly("informed_trades", &BacktestResult::informed_trades)
        .def_property_readonly("equity_curve",
            [](const BacktestResult& r) { return to_numpy(r.equity_curve); })
        .def_property_readonly("equity_ts",
            [](const BacktestResult& r) { return to_numpy(r.equity_ts); })
        .def_property_readonly("position_series",
            [](const BacktestResult& r) { return to_numpy(r.position_series); })
        .def_property_readonly("mid_series",
            [](const BacktestResult& r) { return to_numpy(r.mid_series); })
        .def("__repr__", [](const BacktestResult& r) {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "<BacktestResult %s pnl=%.1f ticks fills=%lld vol=%lld pos=%lld>",
                          r.strategy.c_str(), r.net_pnl_ticks, (long long)r.fills,
                          (long long)r.volume, (long long)r.final_position);
            return std::string(buf);
        });

    py::class_<StrategyContext>(m, "StrategyContext")
        .def("submit", &StrategyContext::submit, py::arg("side"), py::arg("price"),
             py::arg("qty"), py::arg("tif") = TIF::GTC)
        .def("submit_market", &StrategyContext::submit_market, py::arg("side"), py::arg("qty"))
        .def("cancel", &StrategyContext::cancel, py::arg("order_id"))
        .def("set_timer", &StrategyContext::set_timer, py::arg("at_ns"))
        .def_property_readonly("now", &StrategyContext::now)
        .def_property_readonly("book", &StrategyContext::book,
                               py::return_value_policy::reference_internal)
        .def_property_readonly("micro", &StrategyContext::micro,
                               py::return_value_policy::reference_internal)
        .def_property_readonly("portfolio", &StrategyContext::portfolio,
                               py::return_value_policy::reference_internal);

    // Run one of the built-in C++ strategies. The whole simulation stays in
    // C++, so a 10-minute backtest takes milliseconds.
    m.def("run_market_maker",
          [](BacktestConfig cfg, MMConfig mm) {
              py::gil_scoped_release release;
              Backtester bt(cfg, std::make_unique<MarketMaker>(mm));
              return bt.run();
          },
          py::arg("config") = BacktestConfig{}, py::arg("mm") = MMConfig{},
          "Run the Avellaneda-Stoikov market maker against synthetic flow.");

    m.def("run_twap",
          [](BacktestConfig cfg, TWAPConfig tc) {
              auto strat = std::make_unique<TWAPExecutor>(tc);
              TWAPExecutor* raw = strat.get();
              BacktestResult r;
              double shortfall = 0.0, avg_px = 0.0, arrival = 0.0;
              Qty done = 0;
              {
                  py::gil_scoped_release release;
                  Backtester bt(cfg, std::move(strat));
                  r = bt.run();
                  shortfall = raw->shortfall_ticks();
                  avg_px = raw->avg_px();
                  arrival = raw->arrival_mid();
                  done = raw->executed();
              }
              return py::make_tuple(r, py::dict("shortfall_ticks"_a = shortfall,
                                                "avg_price"_a = avg_px,
                                                "arrival_mid"_a = arrival,
                                                "executed"_a = done));
          },
          py::arg("config") = BacktestConfig{}, py::arg("twap") = TWAPConfig{},
          "Run the TWAP executor. Returns (BacktestResult, execution metrics dict).");

    // Run a strategy written in Python. Convenient, but roughly two orders of
    // magnitude slower per event than the C++ path.
    m.def("run_python_strategy",
          [](BacktestConfig cfg, const std::string& name, py::object on_book, py::object on_fill,
             py::object on_timer, py::object on_start) {
              Backtester bt(cfg, std::make_unique<PyStrategy>(name, on_book, on_fill, on_timer,
                                                              on_start));
              return bt.run();
          },
          py::arg("config") = BacktestConfig{}, py::arg("name") = "PyStrategy",
          py::arg("on_book") = py::none(), py::arg("on_fill") = py::none(),
          py::arg("on_timer") = py::none(), py::arg("on_start") = py::none(),
          "Run a backtest driving Python callbacks. Each callback receives a StrategyContext.");
}

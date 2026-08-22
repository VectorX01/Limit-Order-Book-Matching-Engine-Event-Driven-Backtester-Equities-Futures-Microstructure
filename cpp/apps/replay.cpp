// SPDX-License-Identifier: MIT
//
// Market-data replay: drive the matching engine from a recorded message file
// and dump a microstructure time series.
//
// Two input formats:
//
//   native   ts_ns,action,order_id,side,price_ticks,qty
//            action = N(ew) | C(ancel) | M(odify) | T(ake, marketable IOC)
//            side   = B | S
//
//   lobster  time_sec,type,order_id,size,price_1e4,direction
//            LOBSTER's public sample files. type 1 = submit, 2 = partial
//            cancel, 3 = delete, 4/5 = execution, 6 = cross, 7 = halt.
//            Executions are replayed as aggressive IOC orders so the engine
//            does the matching itself rather than being told the answer --
//            which is the whole point of replaying through a real book.
//
// `--generate N` writes a native file from the built-in synthetic flow model,
// so the tool is runnable with no external data.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "lob/analytics.hpp"
#include "lob/generators.hpp"
#include "lob/latency.hpp"
#include "lob/order_book.hpp"

using namespace lob;

namespace {

struct Msg {
    Ts      ts{0};
    char    action{'N'};
    OrderId id{kInvalidOrderId};
    Side    side{Side::Buy};
    Price   price{kInvalidPrice};
    Qty     qty{0};
};

std::vector<std::string> split(const std::string& s, char d) {
    std::vector<std::string> out;
    std::string cur;
    std::istringstream is(s);
    while (std::getline(is, cur, d)) out.push_back(cur);
    return out;
}

bool load_native(const std::string& path, std::vector<Msg>& out) {
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#' || line[0] == 't') continue;
        auto c = split(line, ',');
        if (c.size() < 6) continue;
        Msg m;
        m.ts     = std::strtoll(c[0].c_str(), nullptr, 10);
        m.action = c[1].empty() ? 'N' : c[1][0];
        m.id     = std::strtoull(c[2].c_str(), nullptr, 10);
        m.side   = (!c[3].empty() && (c[3][0] == 'S' || c[3][0] == 's')) ? Side::Sell : Side::Buy;
        m.price  = static_cast<Price>(std::strtol(c[4].c_str(), nullptr, 10));
        m.qty    = std::strtoll(c[5].c_str(), nullptr, 10);
        out.push_back(m);
    }
    return true;
}

// LOBSTER prices are in 1/10000 dollars; a US equity tick is 1 cent = 100 of
// those units, so dividing by 100 gives whole ticks.
bool load_lobster(const std::string& path, std::vector<Msg>& out, Price tick_divisor) {
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        auto c = split(line, ',');
        if (c.size() < 6) continue;
        const double t_sec = std::strtod(c[0].c_str(), nullptr);
        const int    type  = std::atoi(c[1].c_str());
        const OrderId oid  = std::strtoull(c[2].c_str(), nullptr, 10);
        const Qty    size  = std::strtoll(c[3].c_str(), nullptr, 10);
        const long   praw  = std::strtol(c[4].c_str(), nullptr, 10);
        const int    dir   = std::atoi(c[5].c_str());
        if (type == 6 || type == 7) continue;   // cross / halt: not a book event

        Msg m;
        m.ts    = static_cast<Ts>(t_sec * 1e9);
        m.id    = oid;
        m.side  = (dir == 1) ? Side::Buy : Side::Sell;
        m.price = static_cast<Price>(praw / tick_divisor);
        m.qty   = size;
        switch (type) {
            case 1: m.action = 'N'; break;
            case 2: m.action = 'M'; break;   // partial cancel -> reduce qty
            case 3: m.action = 'C'; break;
            case 4:
            case 5:
                // A visible execution: the resting order was on `dir`, so the
                // aggressor came from the other side.
                m.action = 'T';
                m.side   = opposite(m.side);
                break;
            default: continue;
        }
        out.push_back(m);
    }
    return true;
}

void generate_native(const std::string& path, std::uint64_t n, std::uint64_t seed) {
    ZIConfig zc;
    zc.seed = seed;
    ZIFlowGenerator gen(zc);
    BookConfig bc;
    bc.collect_events = false;
    bc.collect_trades = false;
    bc.pool_reserve = 1u << 18;
    bc.map_reserve = 1u << 19;
    OrderBook book(bc);
    gen.seed_book(book);

    std::ofstream f(path);
    f << "ts_ns,action,order_id,side,price_ticks,qty\n";
    std::uint64_t n_new = 0, n_cancel = 0, n_take = 0;

    for (std::uint64_t i = 0; i < n; ++i) {
        const FlowEvent ev = gen.next(book);
        // apply() (not a hand-rolled submit) so the generator keeps tracking
        // the orders it owns -- otherwise it can only ever cancel the handful
        // it seeded the book with, no liquidity is ever withdrawn, and the
        // book grows without bound.
        const OrderId rested = gen.apply(book, ev);
        switch (ev.kind) {
            case FlowEvent::Kind::Limit:
                if (rested == kInvalidOrderId) break;
                f << ev.ts << ",N," << rested << ","
                  << (ev.side == Side::Buy ? 'B' : 'S') << "," << ev.price << ","
                  << ev.qty << "\n";
                ++n_new;
                break;
            case FlowEvent::Kind::Market:
                f << ev.ts << ",T,0," << (ev.side == Side::Buy ? 'B' : 'S') << ",0,"
                  << ev.qty << "\n";
                ++n_take;
                break;
            case FlowEvent::Kind::Cancel:
                f << ev.ts << ",C," << ev.target << ",B,0,0\n";
                ++n_cancel;
                break;
        }
    }
    std::printf("generated %llu messages -> %s  (%llu new, %llu cancel, %llu take)\n",
                (unsigned long long)(n_new + n_cancel + n_take), path.c_str(),
                (unsigned long long)n_new, (unsigned long long)n_cancel,
                (unsigned long long)n_take);
}

}  // namespace

int main(int argc, char** argv) {
    std::string in_path, format = "native", micro_out = "results/micro_series.csv";
    std::uint64_t gen_n = 0;
    std::uint64_t seed = 4242;
    std::size_t stride = 20;
    Price tick_div = 100;

    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--in") && i + 1 < argc) in_path = argv[++i];
        else if (!std::strcmp(argv[i], "--format") && i + 1 < argc) format = argv[++i];
        else if (!std::strcmp(argv[i], "--generate") && i + 1 < argc) gen_n = std::strtoull(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--seed") && i + 1 < argc) seed = std::strtoull(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--micro-out") && i + 1 < argc) micro_out = argv[++i];
        else if (!std::strcmp(argv[i], "--stride") && i + 1 < argc) stride = std::strtoull(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--tick-divisor") && i + 1 < argc) tick_div = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "-h")) {
            std::printf(
                "usage: %s [--generate N --in file] | [--in file --format native|lobster]\n"
                "       [--micro-out csv] [--stride K] [--tick-divisor D] [--seed S]\n", argv[0]);
            return 0;
        }
    }

    if (gen_n > 0) {
        if (in_path.empty()) in_path = "data/synthetic_flow.csv";
        generate_native(in_path, gen_n, seed);
    }
    if (in_path.empty()) {
        std::fprintf(stderr, "no input: pass --in <file> (or --generate N to make one)\n");
        return 1;
    }

    std::vector<Msg> msgs;
    const bool ok = (format == "lobster") ? load_lobster(in_path, msgs, tick_div)
                                          : load_native(in_path, msgs);
    if (!ok) { std::fprintf(stderr, "could not read %s\n", in_path.c_str()); return 1; }
    if (msgs.empty()) { std::fprintf(stderr, "no messages parsed from %s\n", in_path.c_str()); return 1; }

    // Centre the price band on the data so LOBSTER-scale prices fit.
    Price pmin = kInvalidPrice, pmax = 0;
    for (const auto& m : msgs) {
        if (m.price == kInvalidPrice || m.price <= 0) continue;
        if (pmin == kInvalidPrice || m.price < pmin) pmin = m.price;
        if (m.price > pmax) pmax = m.price;
    }
    BookConfig bc;
    bc.min_price = (pmin == kInvalidPrice) ? 1 : std::max<Price>(1, pmin - 1000);
    bc.collect_events = false;
    bc.collect_trades = true;
    bc.stp = STP::None;      // replaying a real tape: do not second-guess it
    bc.pool_reserve = 1u << 18;
    OrderBook book(bc);
    MicroRecorder rec(5, stride);

    std::unordered_map<OrderId, OrderId> id_map;   // file id -> engine id
    id_map.reserve(msgs.size());

    std::uint64_t applied = 0, skipped = 0, n_trades = 0;
    Qty traded_volume = 0;
    const std::uint64_t t0 = now_ns();
    for (const auto& m : msgs) {
        book.set_time(m.ts);
        switch (m.action) {
            case 'N': {
                if (!book.price_in_band(m.price) || m.qty <= 0) { ++skipped; break; }
                auto r = book.submit(NewOrder{5, m.side, OrdType::Limit, TIF::GTC,
                                              m.price, m.qty, kInvalidOrderId});
                if (r.accepted) { id_map[m.id] = r.order_id; ++applied; } else ++skipped;
                break;
            }
            case 'C': {
                auto it = id_map.find(m.id);
                if (it != id_map.end() && book.cancel(it->second)) { id_map.erase(it); ++applied; }
                else ++skipped;
                break;
            }
            case 'M': {
                auto it = id_map.find(m.id);
                if (it == id_map.end()) { ++skipped; break; }
                const Order* o = book.get_order(it->second);
                if (!o) { id_map.erase(it); ++skipped; break; }
                // LOBSTER type 2 gives the cancelled size, not the new size.
                const Qty target = o->qty_open - m.qty;
                book.modify(it->second, target, o->price);
                if (target <= 0) id_map.erase(it);
                ++applied;
                break;
            }
            case 'T': {
                if (m.qty <= 0) { ++skipped; break; }
                if (book.side_empty(opposite(m.side))) { ++skipped; break; }
                book.submit(NewOrder{6, m.side, OrdType::Market, TIF::IOC, kInvalidPrice,
                                     m.qty, kInvalidOrderId});
                ++applied;
                break;
            }
            default: ++skipped; break;
        }
        rec.observe(book);
        // Drain the tape into running totals before clearing it -- reading
        // book.trades() at the end would only see the final message's prints.
        for (const auto& tr : book.trades()) { ++n_trades; traded_volume += tr.qty; }
        book.clear_events();
    }
    const std::uint64_t t1 = now_ns();
    const double secs = static_cast<double>(t1 - t0) / 1e9;

    std::printf("replay: %s (%s)\n", in_path.c_str(), format.c_str());
    std::printf("  messages read      %zu\n", msgs.size());
    std::printf("  applied / skipped  %llu / %llu\n",
                (unsigned long long)applied, (unsigned long long)skipped);
    std::printf("  wall time          %.3f s  (%.0f messages/sec)\n",
                secs, static_cast<double>(msgs.size()) / secs);
    std::printf("  final book         bid %d x %lld | ask %d x %lld, %zu resting orders\n",
                book.best_bid(), (long long)book.best_bid_qty(),
                book.best_ask(), (long long)book.best_ask_qty(), book.live_orders());
    std::printf("  price levels       %zu bid / %zu ask\n",
                book.num_price_levels(Side::Buy), book.num_price_levels(Side::Sell));
    std::printf("  trades printed     %llu  (%lld lots)\n",
                (unsigned long long)n_trades, (long long)traded_volume);

    std::string err;
    std::printf("  invariants         %s%s\n", book.check_invariants(&err) ? "OK" : "FAILED: ",
                err.c_str());

    std::ofstream f(micro_out);
    if (f) {
        f << "ts_ns,bid,ask,bid_qty,ask_qty,mid,microprice,spread,spread_bps,"
             "imbalance,depth_imbalance,ofi\n";
        const auto& rows = rec.rows();
        const auto& ofi  = rec.ofi();
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const auto& s = rows[i];
            f << s.ts << "," << s.bid << "," << s.ask << "," << s.bid_qty << "," << s.ask_qty
              << "," << s.mid << "," << s.microprice << "," << s.spread << "," << s.spread_bps
              << "," << s.imbalance << "," << s.depth_imbalance << "," << ofi[i] << "\n";
        }
        std::printf("  wrote              %s (%zu rows)\n", micro_out.c_str(), rows.size());
    }
    return 0;
}

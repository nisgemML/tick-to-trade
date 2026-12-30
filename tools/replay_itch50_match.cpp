// Does our engine trade the same resting orders NASDAQ did?
//
// Replays every execution in a real ITCH 5.0 file as an incoming order and
// compares the order our engine picks with the one NASDAQ reported. See
// include/hft/itch50_match_replay.hpp for exactly what is and is not checked.
//
//   gzip -dc 01302020.NASDAQ_ITCH50.gz |
//       ./replay_itch50_match - AAPL --start-ns 34230000000000 --stop-ns 57540000000000
//
// --start-ns skips the pre-open period, when the displayed book may be crossed
// (34230000000000 is 09:30:30). --stop-ns ends before the closing cross
// (57540000000000 is 15:59:00). --max-msgs limits the messages read. --explain N
// summarises the "not first in queue" cases and prints N of them in detail.
//
// Exit code: 0 = finished and the books match, 1 = the final books differ or
// orders were refused, 2 = usage or file error, 3 = symbol not found.
// Disagreements about single executions are printed, not turned into an error.
#include "hft/itch50_match_replay.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

using namespace hft::itch50;

int main(int argc, char** argv) {
    if (argc < 3 || argc % 2 == 0) {
        std::fprintf(stderr, "usage: %s <file|-> SYMBOL [--start-ns T] [--stop-ns T] [--max-msgs N] [--explain N]\n", argv[0]);
        return 2;
    }
    uint64_t start = 0, stop = ~uint64_t{0}, max_msgs = 0, explain = 0;
    for (int i = 3; i < argc; i += 2) {
        const std::string a = argv[i];
        const uint64_t    v = std::strtoull(argv[i + 1], nullptr, 10);
        if (a == "--start-ns") start = v;
        else if (a == "--stop-ns") stop = v;
        else if (a == "--max-msgs") max_msgs = v;
        else if (a == "--explain") explain = v;
        else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    const std::string path = argv[1];
    std::FILE* f = path == "-" ? stdin : std::fopen(path.c_str(), "rb");
    if (!f) { std::perror("open"); return 2; }

    MatchReplayer rp;
    if (start == 0) rp.begin();
    uint64_t malformed = 0;
    const int64_t read = for_each_order_message(f, argv[2], max_msgs, [&](const Header& h, const uint8_t* b, std::size_t n) {
        if (h.timestamp_ns >= stop) return;
        if (!rp.live() && h.timestamp_ns >= start) rp.begin();
        rp.set_time(h.timestamp_ns);
        switch (h.type) {
        case 'A': case 'F': { AddOrder m;      if (AddOrder::parse(b, n, m))      { rp.add(m.order_ref, m.side, m.price, m.shares, char(h.type)); return; } break; }
        case 'E': case 'C': { OrderExecuted m; if (OrderExecuted::parse(b, n, m)) { rp.execute(m.order_ref, m.shares, h.type == 'C'); return; } break; }
        case 'X':           { OrderCancel m;   if (OrderCancel::parse(b, n, m))   { rp.cancel(m.order_ref, m.canceled_shares); return; } break; }
        case 'D':           { OrderDelete m;   if (OrderDelete::parse(b, n, m))   { rp.remove(m.order_ref); return; } break; }
        case 'U':           { OrderReplace m;  if (OrderReplace::parse(b, n, m))  { rp.replace(m.orig_ref, m.new_ref, m.shares, m.price); return; } break; }
        }
        ++malformed;
    });
    if (f != stdin) std::fclose(f);
    if (read < 0) { std::fprintf(stderr, "symbol %s not found\n", argv[2]); return 3; }
    if (!rp.live()) { std::fprintf(stderr, "no messages for %s after --start-ns\n", argv[2]); return 2; }

    const MatchStats& s = rp.stats();
    std::size_t compared = 0;
    const std::size_t bad = rp.mismatched_levels(&compared);
    auto U = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    std::printf("symbol                 : %s (%lld messages read, %llu malformed)\n", argv[2], (long long)read, U(malformed));
    std::printf("executions replayed    : %llu\n", U(s.executions));
    std::printf("same order as NASDAQ   : %llu (%.4f%%)\n", U(s.agreed), s.executions ? 100.0 * double(s.agreed) / double(s.executions) : 0.0);
    std::printf("  not our best price   : %llu\n", U(s.not_best_price));
    std::printf("  not first in queue   : %llu\n", U(s.not_first));
    std::printf("  wrong fill           : %llu\n", U(s.wrong_fill));
    std::printf("lowest order number    : %llu (%.4f%%)  <- NASDAQ traded the lowest number resting at that price\n", U(s.lowest_ref),
                s.executions ? 100.0 * double(s.lowest_ref) / double(s.executions) : 0.0);
    std::printf("not checked ('C')      : %llu\n", U(s.other_price));
    std::printf("trades caused by adds  : %llu\n", U(s.unexpected));
    std::printf("orders refused         : %llu\n", U(s.rejected_adds));
    std::printf("final book vs reference: %zu levels compared, %zu differ\n", compared, bad);
    std::printf("largest book           : %zu bid levels, %zu ask levels, %zu orders (engine limits: %zu levels a side, %zu orders)\n",
                s.peak_bid_levels, s.peak_ask_levels, s.peak_orders, engine::OrderBook::kMaxLevels, engine::OrderBook::kMaxOrders);
    auto clock = [](uint64_t ns) {
        char b[32];
        const uint64_t t = ns / 1000000000ull;
        std::snprintf(b, sizeof b, "%02llu:%02llu:%02llu.%06llu", (unsigned long long)(t / 3600), (unsigned long long)(t / 60 % 60),
                      (unsigned long long)(t % 60), (unsigned long long)(ns % 1000000000ull / 1000));
        return std::string(b);
    };
    if (s.rejected_adds) std::printf("first order refused at : %s (nothing after this is meaningful)\n", clock(s.first_reject_ns).c_str());

    if (explain) {
        const auto& all = rp.disagreements();
        uint64_t same = 0, traded_newer = 0, traded_older = 0, lower = 0, redisplayed = 0, moved = 0;
        std::map<uint64_t, uint64_t> by_ahead;
        std::map<std::string, uint64_t> kinds;
        std::map<uint64_t, uint64_t> by_half_hour;
        for (const auto& d : all) {
            if (d.same_order) { ++same; continue; }
            ++(d.traded_info.since > d.ahead_info.since ? traded_newer : traded_older);
            lower += d.traded < d.ahead;
            redisplayed += d.traded_info.removed_at != 0;
            moved += d.traded_info.removed_at != 0 && d.traded_info.removed_price != d.traded_info.price;
            ++by_ahead[d.ahead];
            ++by_half_hour[d.time / 1800000000000ull];
            std::string k = std::string("ahead=") + d.ahead_info.origin + " traded=" + d.traded_info.origin;
            if (d.traded_info.origin == 'U')
                k += d.traded_info.prev_price == d.traded_info.price
                         ? (d.traded_info.qty <= d.traded_info.prev_qty ? " (same price, size not increased)" : " (same price, size increased)")
                         : " (price changed)";
            ++kinds[k];
        }
        std::printf("\nWhy 'not first in queue'\n");
        std::printf("  right order, too few shares left : %llu\n", U(same));
        std::printf("  traded order joined after ours   : %llu\n", U(traded_newer));
        std::printf("  traded order joined before ours  : %llu\n", U(traded_older));
        std::printf("  traded order has the lower number: %llu\n", U(lower));
        std::printf("  traded order was displayed before, removed, then shown again: %llu (at another price: %llu)\n", U(redisplayed), U(moved));
        std::printf("  different orders found ahead     : %zu\n", by_ahead.size());
        for (const auto& [k, n] : kinds) std::printf("  %-55s %llu\n", k.c_str(), U(n));
        for (const auto& [h, n] : by_half_hour) std::printf("  from %s : %llu\n", clock(h * 1800000000000ull).substr(0, 5).c_str(), U(n));
        std::vector<std::pair<uint64_t, uint64_t>> top(by_ahead.begin(), by_ahead.end());
        std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.second > b.second; });
        for (std::size_t i = 0; i < top.size() && i < 5; ++i)
            std::printf("  order %llu was wrongly ahead %llu times\n", U(top[i].first), U(top[i].second));
        std::vector<std::pair<uint64_t, uint64_t>> late(rp.late_add_times().begin(), rp.late_add_times().end());
        std::sort(late.begin(), late.end(), [](auto& a, auto& b) { return a.second > b.second; });
        std::printf("  orders shown after a higher number: %llu, at %zu instants; largest:\n", U(s.late_adds), late.size());
        for (std::size_t i = 0; i < late.size() && i < 5; ++i)
            std::printf("    %s : %llu orders\n", clock(late[i].first).c_str(), U(late[i].second));
        for (std::size_t i = 0; i < all.size() && i < explain; ++i) {
            const auto& d = all[i];
            if (d.traded_info.removed_at)
                std::printf("  (%llu: first shown %s, removed %s at %.4f)\n", U(d.traded), clock(d.traded_info.first_seen).c_str(),
                            clock(d.traded_info.removed_at).c_str(), d.traded_info.removed_price / 1e4);
            std::printf("  %s %c %.4f x%u | NASDAQ traded %llu (%c, since %s, prev %llu %.4f x%u, now x%u) | we had %llu first (%c, since %s, prev %llu, x%u)\n",
                        clock(d.time).c_str(), d.traded_info.side, d.traded_info.price / 1e4, d.shares, U(d.traded), d.traded_info.origin,
                        clock(d.traded_info.since).c_str(), U(d.traded_info.prev), d.traded_info.prev_price / 1e4, d.traded_info.prev_qty,
                        d.traded_info.qty, U(d.ahead), d.ahead_info.origin ? d.ahead_info.origin : '?', clock(d.ahead_info.since).c_str(),
                        U(d.ahead_info.prev), d.ahead_qty);
        }
    }
    return (bad == 0 && s.rejected_adds == 0) ? 0 : 1;
}

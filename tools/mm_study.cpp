// Runs the market-making study in docs/mm-study.md on one symbol of an ITCH file.
//
//   gzip -dc 01302020.NASDAQ_ITCH50.gz |
//       ./mm_study - AAPL --start-ns 34230000000000 --stop-ns 57540000000000
//
// Eight makers watch the same day: with and without inventory skew, at four
// reaction times. They never affect each other or the market.
// Exit code: 0 = ok, 1 = an internal check failed, 2 = usage or file, 3 = symbol not found.
#include "hft/itch50_match_replay.hpp"
#include "hft/mm_study.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

using namespace hft::itch50;
using namespace hft::study;

int main(int argc, char** argv) {
    if (argc < 3 || argc % 2 == 0) {
        std::fprintf(stderr, "usage: %s <file|-> SYMBOL [--start-ns T] [--stop-ns T] [--size N] [--limit N]\n", argv[0]);
        return 2;
    }
    uint64_t start = 0, stop = ~uint64_t{0};
    MakerConfig base;
    for (int i = 3; i < argc; i += 2) {
        const std::string a = argv[i];
        if (a == "--start-ns") start = std::strtoull(argv[i + 1], nullptr, 10);
        else if (a == "--stop-ns") stop = std::strtoull(argv[i + 1], nullptr, 10);
        else if (a == "--size") base.size = uint32_t(std::atoi(argv[i + 1]));
        else if (a == "--limit") base.limit = std::atoll(argv[i + 1]);
        else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    if (base.size == 0 || base.limit <= 0) { std::fprintf(stderr, "size and limit must be positive\n"); return 2; }
    const std::string path = argv[1];
    std::FILE* f = path == "-" ? stdin : std::fopen(path.c_str(), "rb");
    if (!f) { std::perror("open"); return 2; }

    std::vector<MakerConfig> configs;
    for (int64_t skew : {0, 4})
        for (uint64_t ns : {10'000ULL, 100'000ULL, 1'000'000ULL, 10'000'000ULL}) {
            MakerConfig c = base; c.skew = skew; c.latency_ns = ns; configs.push_back(c);
        }
    std::vector<Maker> makers;
    for (const auto& c : configs) makers.emplace_back(c);

    RefBook ref;
    std::unordered_map<uint64_t, std::pair<char, uint32_t>> info;    // order -> side, price
    uint64_t max_ref = 0, last = 0, traded = 0, spread_ns = 0, open_ns = 0;
    Bbo book;

    const int64_t read = for_each_order_message(f, argv[2], 0, [&](const Header& h, const uint8_t* b, std::size_t n) {
        if (h.timestamp_ns >= stop) return;
        const bool     live = h.timestamp_ns >= start;
        const uint64_t now  = h.timestamp_ns;
        if (live) {
            if (last != 0 && book.bid_px != 0 && book.bid_px < book.ask_px) {
                spread_ns += (now - last) * (book.ask_px - book.bid_px);   // 64 bits hold a full day at $20
                open_ns   += now - last;
            }
            last = now;
            for (Maker& m : makers) m.before(now, book, max_ref);
        }
        auto rests = [&](uint64_t r, char side, uint32_t price, uint32_t shares) {
            if (live) for (Maker& m : makers) m.on_new_order(now, side, price, shares);
            info[r] = {side, price};
            max_ref = std::max(max_ref, r);
        };
        switch (h.type) {
        case 'A': case 'F': {
            AddOrder m;
            if (!AddOrder::parse(b, n, m)) break;
            rests(m.order_ref, m.side, m.price, m.shares);
            ref.add(m.order_ref, m.side, m.price, m.shares);
            break;
        }
        case 'E': case 'C': {
            OrderExecuted m;
            if (!OrderExecuted::parse(b, n, m)) break;
            const auto it = info.find(m.order_ref);
            // 'C' trades happen at another price than the displayed one: they never fill us.
            if (live && h.type == 'E' && it != info.end()) {
                traded += m.shares;
                for (Maker& k : makers) k.on_execution(now, m.order_ref, it->second.first, it->second.second, m.shares);
            }
            ref.reduce(m.order_ref, m.shares);
            break;
        }
        case 'X': { OrderCancel m; if (OrderCancel::parse(b, n, m)) ref.reduce(m.order_ref, m.canceled_shares); break; }
        case 'D': { OrderDelete m; if (OrderDelete::parse(b, n, m)) { ref.remove(m.order_ref); info.erase(m.order_ref); } break; }
        case 'U': {
            OrderReplace m;
            if (!OrderReplace::parse(b, n, m)) break;
            const auto it = info.find(m.orig_ref);
            if (it == info.end()) break;
            const char side = it->second.first;
            info.erase(it);
            rests(m.new_ref, side, m.price, m.shares);
            ref.replace(m.orig_ref, m.new_ref, m.shares, m.price);
            break;
        }
        }
        book = ref.bbo();
        if (live) for (Maker& m : makers) m.after(now, book);
    });
    if (f != stdin) std::fclose(f);
    if (read < 0) { std::fprintf(stderr, "symbol %s not found\n", argv[2]); return 3; }
    if (open_ns == 0) { std::fprintf(stderr, "no two-sided book for %s in the window\n", argv[2]); return 2; }

    std::printf("%s: %llu shares traded against displayed orders, average spread %.2f cents\n", argv[2],
                (unsigned long long)traded, double(spread_ns) / double(open_ns) / 100.0);
    std::printf("quote size %u, position limit %lld. Before fees and rebates.\n\n", base.size, (long long)base.limit);
    std::printf("%-5s %8s %7s %8s | %10s = %9s %10s %10s | %9s %6s %6s\n", "skew", "latency", "fills", "shares",
                "P&L $", "spread", "adverse", "carry", "cents/sh", "maxpos", "endpos");
    bool ok = true;
    std::vector<MakerResult> results;
    for (std::size_t i = 0; i < makers.size(); ++i) {
        const MakerResult r = makers[i].finish(std::min(stop, last));
        ok &= r.pnl == r.spread + r.adverse + r.carry && r.max_position <= base.limit;
        std::printf("%-5s %6lluus %7llu %8llu | %10.2f = %9.2f %+10.2f %+10.2f | %+9.4f %6lld %6lld\n",
                    configs[i].skew ? "yes" : "no", (unsigned long long)configs[i].latency_ns / 1000,
                    (unsigned long long)r.fills, (unsigned long long)r.shares, dollars(r.pnl), dollars(r.spread),
                    dollars(r.adverse), dollars(r.carry), r.shares ? 100.0 * dollars(r.pnl) / double(r.shares) : 0.0,
                    (long long)r.max_position, (long long)r.position);
        results.push_back(r);
    }
    std::printf("\nMid move after a fill, cents per share (minus = against us)\n%-5s %8s", "skew", "latency");
    for (const char* n : {"10ms", "100ms", "1s", "10s", "60s"}) std::printf(" %9s", n);
    std::printf("  spread earned\n");
    for (std::size_t i = 0; i < results.size(); ++i) {
        const auto& r = results[i];
        const double sh = r.shares ? double(r.shares) : 1.0;
        std::printf("%-5s %6lluus", configs[i].skew ? "yes" : "no", (unsigned long long)configs[i].latency_ns / 1000);
        for (int64_t m : r.markout) std::printf(" %+9.4f", 100.0 * dollars(m) / sh);
        std::printf("  %+9.4f\n", 100.0 * dollars(r.spread) / sh);
    }
    std::printf("\nP&L of each 30 minutes, $\n");
    for (std::size_t i = 0; i < results.size(); ++i) {
        std::printf("%-5s %6lluus", configs[i].skew ? "yes" : "no", (unsigned long long)configs[i].latency_ns / 1000);
        for (int64_t v : results[i].per_bucket) std::printf(" %8.0f", dollars(v));
        std::printf("\n");
    }
    std::printf("\nquotes %llu, refused as crossing %llu, fills by a new order reaching our price %llu (no skew, 10us)\n",
                (unsigned long long)results[0].quotes, (unsigned long long)results[0].rejected, (unsigned long long)results[0].crossed_fills);
    std::printf("checks (P&L = spread + adverse + carry, position within limit): %s\n", ok ? "ok" : "FAILED");
    std::printf("One day, and history does not react to these quotes: not evidence of a profitable strategy.\n");
    return ok ? 0 : 1;
}

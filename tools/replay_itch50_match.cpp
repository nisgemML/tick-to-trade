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
// (57540000000000 is 15:59:00). --max-msgs limits the messages read.
//
// Exit code: 0 = finished and the books match, 1 = the final books differ or
// orders were refused, 2 = usage or file error, 3 = symbol not found.
// Disagreements about single executions are printed, not turned into an error.
#include "hft/itch50_match_replay.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace hft::itch50;

int main(int argc, char** argv) {
    if (argc < 3 || argc % 2 == 0) {
        std::fprintf(stderr, "usage: %s <file|-> SYMBOL [--start-ns T] [--stop-ns T] [--max-msgs N]\n", argv[0]);
        return 2;
    }
    uint64_t start = 0, stop = ~uint64_t{0}, max_msgs = 0;
    for (int i = 3; i < argc; i += 2) {
        const std::string a = argv[i];
        const uint64_t    v = std::strtoull(argv[i + 1], nullptr, 10);
        if (a == "--start-ns") start = v;
        else if (a == "--stop-ns") stop = v;
        else if (a == "--max-msgs") max_msgs = v;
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
        switch (h.type) {
        case 'A': case 'F': { AddOrder m;      if (AddOrder::parse(b, n, m))      { rp.add(m.order_ref, m.side, m.price, m.shares); return; } break; }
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
    std::printf("not checked ('C')      : %llu\n", U(s.other_price));
    std::printf("trades caused by adds  : %llu\n", U(s.unexpected));
    std::printf("orders refused         : %llu\n", U(s.rejected_adds));
    std::printf("final book vs reference: %zu levels compared, %zu differ\n", compared, bad);
    return (bad == 0 && s.rejected_adds == 0) ? 0 : 1;
}

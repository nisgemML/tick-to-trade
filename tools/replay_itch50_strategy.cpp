// Runs the two-sender pipeline with a real NASDAQ order book as the feed: the
// market maker quotes into the replayed book from its own thread.
//
//   gzip -dc 01302020.NASDAQ_ITCH50.gz |
//       ./replay_itch50_strategy - AAPL --start-ns 34230000000000 --stop-ns 57540000000000
//
// Executions are replayed as incoming orders (see itch50_match_replay.hpp), so
// the maker can be filled by real trades, in price-time priority with the real
// resting orders. After each one, the historical order is set to its recorded
// size, so the replayed book follows history whatever the maker does.
//
// THIS IS NOT A BACKTEST, and it prints no P&L on purpose:
//   - History does not react to our quotes. When the maker takes a fill, the
//     historical order still shrinks as recorded, so volume is counted twice.
//   - Messages are replayed as fast as possible, so the maker's reaction time
//     is not realistic, and results change from run to run.
// It shows that the mechanics (threads, fills, position, limit) hold up on a
// real order book.
//
// Exit code: 0 = ok, 1 = a fill was lost or the limit was exceeded,
//            2 = usage or file error, 3 = symbol not found.
#include "hft/itch50_match_replay.hpp"
#include "hft/strategy_pipeline.hpp"
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>

using namespace hft::itch50;

int main(int argc, char** argv) {
    if (argc < 3 || argc % 2 == 0) {
        std::fprintf(stderr, "usage: %s <file|-> SYMBOL [--start-ns T] [--stop-ns T] [--max-msgs N]"
                             " [--limit SHARES] [--half-spread DOLLARS]\n", argv[0]);
        return 2;
    }
    uint64_t start = 0, stop = ~uint64_t{0}, max_msgs = 0;
    hft::StrategyPipelineConfig cfg;
    cfg.log_path          = "itch50_strategy_fills.log";
    cfg.maker.half_spread = engine::to_price(0.01);
    for (int i = 3; i < argc; i += 2) {
        const std::string a = argv[i];
        const char*       v = argv[i + 1];
        if (a == "--start-ns") start = std::strtoull(v, nullptr, 10);
        else if (a == "--stop-ns") stop = std::strtoull(v, nullptr, 10);
        else if (a == "--max-msgs") max_msgs = std::strtoull(v, nullptr, 10);
        else if (a == "--limit") cfg.maker.position_limit = cfg.risk.max_position = std::atoll(v);
        else if (a == "--half-spread") cfg.maker.half_spread = engine::to_price(std::atof(v));
        else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    const std::string path = argv[1];
    std::FILE* f = path == "-" ? stdin : std::fopen(path.c_str(), "rb");
    if (!f) { std::perror("open"); return 2; }

    RefBook    ref;
    Translator tr(cfg.symbol);
    std::unordered_map<uint64_t, std::pair<char, uint32_t>> info;   // ref -> side, price
    std::unique_ptr<hft::StrategyPipeline<>> pipe;
    engine::OrderId next_id = kFirstAggressorId;
    uint64_t executions = 0;
    bool failed = false;

    auto submit = [&](const engine::MarketDataMsg& m) {
        while (!pipe->submit_feed(m)) std::this_thread::yield();
    };
    auto send = [&](const Translator::Out& out) {
        if (pipe) for (int i = 0; i < out.n; ++i) submit(out.msgs[i]);
    };
    // Starts once both sides of the book exist, quoting around its midpoint.
    auto try_begin = [&] {
        const Bbo b = ref.bbo();
        if (pipe || failed || b.bid_px == 0 || b.ask_px == 0 || b.bid_px >= b.ask_px) return;
        cfg.initial_mid = (engine::Price(b.bid_px) + engine::Price(b.ask_px)) * 100 / 2;
        pipe = std::make_unique<hft::StrategyPipeline<>>(cfg);
        if (!pipe->start()) { failed = true; pipe.reset(); return; }
        for (const auto& m : tr.snapshot()) submit(m);
    };

    const int64_t read = for_each_order_message(f, argv[2], max_msgs, [&](const Header& h, const uint8_t* b, std::size_t n) {
        if (h.timestamp_ns >= stop || failed) return;
        switch (h.type) {
        case 'A': case 'F': {
            AddOrder m;
            if (!AddOrder::parse(b, n, m)) break;
            ref.add(m.order_ref, m.side, m.price, m.shares);
            info[m.order_ref] = {m.side, m.price};
            send(tr.on_add(m.order_ref, m.side, m.price, m.shares));
            break;
        }
        case 'E': case 'C': {
            OrderExecuted m;
            if (!OrderExecuted::parse(b, n, m)) break;
            const auto it = info.find(m.order_ref);
            if (it == info.end()) break;
            ref.reduce(m.order_ref, m.shares);
            if (pipe && h.type == 'E') {
                ++executions;
                submit(aggressor_for(next_id++, cfg.symbol, it->second.first, it->second.second, m.shares));
            }
            send(tr.on_reduce(m.order_ref, m.shares, true));
            break;
        }
        case 'X': {
            OrderCancel m;
            if (!OrderCancel::parse(b, n, m)) break;
            ref.reduce(m.order_ref, m.canceled_shares);
            send(tr.on_reduce(m.order_ref, m.canceled_shares, false));
            break;
        }
        case 'D': {
            OrderDelete m;
            if (!OrderDelete::parse(b, n, m)) break;
            ref.remove(m.order_ref);
            info.erase(m.order_ref);
            send(tr.on_delete(m.order_ref));
            break;
        }
        case 'U': {
            OrderReplace m;
            if (!OrderReplace::parse(b, n, m)) break;
            const auto it = info.find(m.orig_ref);
            if (it == info.end()) break;
            const char side = it->second.first;
            info.erase(it);
            info[m.new_ref] = {side, m.price};
            ref.replace(m.orig_ref, m.new_ref, m.shares, m.price);
            send(tr.on_replace(m.orig_ref, m.new_ref, m.shares, m.price));
            break;
        }
        }
        if (h.timestamp_ns >= start) try_begin();
    });
    if (f != stdin) std::fclose(f);
    if (failed) { std::fprintf(stderr, "pipeline start failed\n"); return 2; }
    if (read < 0) { std::fprintf(stderr, "symbol %s not found\n", argv[2]); return 3; }
    if (!pipe) { std::fprintf(stderr, "no two-sided, uncrossed book for %s after --start-ns\n", argv[2]); return 2; }
    pipe->stop();

    const auto& r = pipe->result();
    auto U = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    const bool ok = r.reports_dropped == 0 && r.reports_received == r.engine_matches &&
                    r.log_failures == 0 && r.max_abs_position <= cfg.maker.position_limit &&
                    r.risk_position == r.maker.position && r.kill_reason == hft::KillReason::None;
    std::printf("symbol             : %s (%lld messages read)\n", argv[2], (long long)read);
    std::printf("engine messages    : %llu feed + %llu maker\n", U(r.feed_accepted), U(r.strategy_sent));
    std::printf("trades replayed    : %llu historical, %llu engine matches, %llu reports lost\n",
                U(executions), U(r.engine_matches), U(r.engine_matches - r.reports_received));
    std::printf("maker              : %llu quotes, %llu fills\n", U(r.quotes_sent), U(r.maker.fills));
    std::printf("largest position   : %lld (limit %lld): %s\n", (long long)r.max_abs_position,
                (long long)cfg.maker.position_limit, ok ? "ok" : "PROBLEM");
    std::printf("Not a backtest: history does not react to our quotes. See the file header.\n");
    return ok ? 0 : 1;
}

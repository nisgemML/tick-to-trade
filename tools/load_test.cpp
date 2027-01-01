// How does the pipeline behave when the market is busy?
//
//   gzip -dc 01302020.NASDAQ_ITCH50.gz |
//       ./load_test - AAPL --start-ns 34230000000000 --seconds 60 --speeds 1,2,5,10
//
// Plays back a window of a real ITCH file at its original timing, bursts
// included, or faster. The feed thread gets EVERY symbol's messages, as a real
// one would, and passes on one symbol's. The engine, the market maker and the
// log run on their own threads (StrategyPipeline).
//
// Two latencies, both counted from when the message was due (hft/load_test.hpp):
//   book   until the engine has applied the message to the book
//   trade  for a trade, until the maker sends its first order message after
//          seeing the fill: feed, engine and strategy threads, and both queues
//
// "book, from pickup" starts the clock when the feed thread reaches the message
// instead. It is printed to show what that common shortcut hides.
//
// Where the time goes, for the same messages:
//   notice  from due to pickup, only when the feed thread was idle and waiting
//   feed    parse, translate and queue
//   engine  queue and book; "working" is without the wait in the queue
//
// Each row is the median over the runs, except max, which is the largest.
//
// What is not in it: a network card, a socket or a kernel. Messages are already
// in memory when they are due.
//
// --check-book  first plays the window once with quoting off and compares the
//               engine's book with an independent one. Meant for AAPL or MSFT,
//               where the engine agrees with NASDAQ on every execution.
// --no-pause    waiting loops do not execute PAUSE (the engine's, rarely). Under a
//               hypervisor a long run of PAUSEs can hand the CPU to the host.
// --prefetch    read a little ahead in the input. A network card can place packets
//               in the cache; here they would come from main memory.
// --stall-us N  stops the feed thread for N us halfway, to show that the test
//               notices. Fails if the largest latency is below 90% of N us.
//               (The first message due in the stall may belong to another symbol.)
//
// Exit code: 0 = ok, 1 = a check failed, 2 = usage or file error,
//            3 = symbol not found.
#include "hft/itch50_match_replay.hpp"
#include "hft/load_test.hpp"
#include "hft/pin.hpp"
#include "hft/strategy_pipeline.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace hft::itch50;
namespace load = hft::load;
using Pipe = hft::StrategyPipeline<load::TimedIngress, load::MemorySink>;

static_assert(load::TimedIngress::kFirstQuoteId == Pipe::kFirstQuoteId);

static bool g_pause = true;
static void relax() { if (g_pause) __builtin_ia32_pause(); }

// One symbol's order message -> engine messages. Used for the timed runs, so it
// does only what a feed handler has to.
struct FeedHandler {
    Translator      tr;
    uint16_t        locate;
    engine::OrderId next_id = kFirstAggressorId;

    template <typename Send>
    void on_message(const Header& h, const uint8_t* b, std::size_t n, Send&& send) {
        auto all = [&](const Translator::Out& out) { for (int i = 0; i < out.n; ++i) send(out.msgs[i]); };
        switch (h.type) {
        case 'A': case 'F': { AddOrder m;     if (AddOrder::parse(b, n, m))     all(tr.on_add(m.order_ref, m.side, m.price, m.shares)); break; }
        case 'X':           { OrderCancel m;  if (OrderCancel::parse(b, n, m))  all(tr.on_reduce(m.order_ref, m.canceled_shares, false)); break; }
        case 'D':           { OrderDelete m;  if (OrderDelete::parse(b, n, m))  all(tr.on_delete(m.order_ref)); break; }
        case 'U':           { OrderReplace m; if (OrderReplace::parse(b, n, m)) all(tr.on_replace(m.orig_ref, m.new_ref, m.shares, m.price)); break; }
        case 'E': case 'C': {
            OrderExecuted m;
            if (!OrderExecuted::parse(b, n, m)) break;
            const auto out = tr.on_reduce(m.order_ref, m.shares, true);
            if (out.n != 0 && h.type == 'E')   // the order that must have arrived to cause it
                send(aggressor_for(next_id++, out.msgs[0].symbol, out.msgs[0].side == engine::Side::Buy ? 'B' : 'S',
                                   uint32_t(out.msgs[0].price / 100), m.shares));
            all(out);
            break;
        }
        default: break;
        }
    }
};

static void apply_to_reference(RefBook& ref, const Header& h, const uint8_t* b, std::size_t n) {
    switch (h.type) {
    case 'A': case 'F': { AddOrder m;      if (AddOrder::parse(b, n, m))      ref.add(m.order_ref, m.side, m.price, m.shares); break; }
    case 'E': case 'C': { OrderExecuted m; if (OrderExecuted::parse(b, n, m)) ref.reduce(m.order_ref, m.shares); break; }
    case 'X':           { OrderCancel m;   if (OrderCancel::parse(b, n, m))   ref.reduce(m.order_ref, m.canceled_shares); break; }
    case 'D':           { OrderDelete m;   if (OrderDelete::parse(b, n, m))   ref.remove(m.order_ref); break; }
    case 'U':           { OrderReplace m;  if (OrderReplace::parse(b, n, m))  ref.replace(m.orig_ref, m.new_ref, m.shares, m.price); break; }
    default: break;
    }
}

struct Window {
    std::vector<uint8_t>  bytes;      // every symbol, as in the file: [2-byte length][message]
    std::size_t           messages = 0;
    std::size_t           ours     = 0;
    uint64_t              first_ts = 0, last_ts = 0;
    FeedHandler           before;     // state when the window starts
    RefBook               ref_before, ref_after;
    std::size_t           engine_messages = 0;   // what the window turns into
    std::unordered_map<uint64_t, std::size_t> order_at;   // order id -> which of our messages sent it
};

struct Options {
    std::vector<double> speeds{1, 2, 5, 10};
    int      runs = 1, cpus[4] = {-1, -1, -1, -1};   // feed, engine, strategy, log
    bool     pinned = false, check_book = false, prefetch = false;
    uint64_t stall_ns = 0;
};

struct Result {
    load::Percentiles book, pickup, trade, notice, feed, engine, working;
    std::size_t unanswered = 0;
    uint64_t    late_ns    = 0;       // how late the last message was finished
    uint64_t    feed_full  = 0;       // times the feed found its queue full
    std::size_t bad_levels = 0, levels = 0;
    bool        ok = false;
};

// speed 0: as fast as possible. quoting false: the risk gate refuses every quote.
static Result run(const Window& w, load::Recorder& rec, const Options& opt, double speed, bool quoting) {
    Result res;
    rec.reset();
    load::TimedIngress::rec = load::MemorySink::rec = &rec;
    FeedHandler feed = w.before;

    hft::StrategyPipelineConfig cfg;
    cfg.symbol            = 1;
    cfg.maker.half_spread = engine::to_price(0.01);
    cfg.engine_cpu        = opt.cpus[1];
    cfg.strategy_cpu      = opt.cpus[2];
    cfg.log_cpu           = opt.cpus[3];
    if (!quoting) cfg.risk.max_order_qty = 0;
    const Bbo b = w.ref_before.bbo();
    cfg.initial_mid = (engine::Price(b.bid_px) + engine::Price(b.ask_px)) * 100 / 2;
    auto pipe = std::make_unique<Pipe>(cfg);
    if (!pipe->start()) { std::fprintf(stderr, "pipeline start failed\n"); return res; }

    std::vector<uint64_t> due(w.ours, 1), picked(w.ours, 1), queued(w.ours, 1);
    std::vector<char>     waited(w.ours, 1);          // the feed thread was idle when it was due
    std::vector<std::size_t> first(w.ours, 1), last(w.ours, 1);   // the engine messages each one became
    std::size_t sent = 0, snapshot = 0;
    uint64_t    full = 0;
    bool pinned = true;

    std::thread feeder([&] {
        pinned = hft::pin_self(opt.cpus[0]);
        auto submit = [&](const engine::MarketDataMsg& m) {
            if (!pipe->submit_feed(m)) {
                ++full;
                while (!pipe->submit_feed(m)) relax();
            }
            ++sent;
        };
        for (const auto& m : feed.tr.snapshot()) submit(m);
        snapshot = sent;
        full     = 0;   // the snapshot is sent in one go and always fills the queue
        std::this_thread::sleep_for(std::chrono::milliseconds(50));   // let the engine take it in

        load::Schedule plan{w.first_ts, load::now_ns() + 1'000'000, speed};
        const uint8_t* p = w.bytes.data();
        std::size_t ours = 0;
        for (std::size_t i = 0; i < w.messages; ++i) {
            const std::size_t n = be16(p);
            const uint8_t*    m = p + 2;
            p = m + n;
            if (opt.prefetch) __builtin_prefetch(p + 512);
            Header h;
            (void)parse_header(m, n, h);
            uint64_t t = load::now_ns();
            const uint64_t d = speed > 0 ? plan.due(h.timestamp_ns) : t;
            const bool idle = t < d;
            while (t < d) { relax(); t = load::now_ns(); }
            if (opt.stall_ns != 0 && i == w.messages / 2)
                std::this_thread::sleep_for(std::chrono::nanoseconds(opt.stall_ns));
            if (h.locate != feed.locate || h.type == 'R') continue;
            const std::size_t before = sent;
            feed.on_message(h, m, n, submit);
            if (sent == before) continue;
            due[ours] = d; picked[ours] = t; first[ours] = before; last[ours] = sent - 1;
            queued[ours] = load::now_ns(); waited[ours] = idle;
            ++ours;
        }
    });
    feeder.join();
    pipe->stop();
    // The engine's last poll() finds nothing, and stamps the last message.

    const auto& r = pipe->result();
    std::vector<uint64_t> book(w.ours), pickup(w.ours), notice, feed_work(w.ours), engine_work(w.ours), working(w.ours, 0);
    if (rec.n_done != sent || sent - snapshot != w.engine_messages ||
        rec.n_reports > rec.reports.size() || rec.n_sent > rec.orders_sent.size()) {
        std::fprintf(stderr, "INVALID RUN: %zu sent, %zu finished, %zu expected\n", sent - snapshot, rec.n_done, w.engine_messages);
        return res;
    }
    for (std::size_t i = 0; i < w.ours; ++i) {
        book[i]   = rec.engine_done[last[i]] - due[i];
        pickup[i] = rec.engine_done[last[i]] - picked[i];
        if (waited[i]) notice.push_back(picked[i] - due[i]);
        feed_work[i] = queued[i] - picked[i];
        // The engine can finish before the feed thread has read the clock.
        engine_work[i] = rec.engine_done[last[i]] - std::min(rec.engine_done[last[i]], queued[i]);
        for (std::size_t k = first[i]; k <= last[i]; ++k) working[i] += rec.engine_done[k] - rec.engine_began[k];
    }
    res.late_ns = book.back();
    std::unordered_map<uint64_t, uint64_t> due_by_order;
    for (const auto& [id, i] : w.order_at) due_by_order[id] = due[i];
    const auto trades = load::trade_to_order(rec.reports, rec.n_reports, rec.orders_sent, rec.n_sent, due_by_order, res.unanswered);
    res.book   = load::percentiles(std::move(book));
    res.pickup = load::percentiles(std::move(pickup));
    res.trade  = load::percentiles(trades);
    res.notice = load::percentiles(std::move(notice));
    res.feed   = load::percentiles(std::move(feed_work));
    res.engine = load::percentiles(std::move(engine_work));
    res.working = load::percentiles(std::move(working));
    res.feed_full = full;

    std::vector<engine::PriceLevel> lv(engine::OrderBook::kMaxLevels);
    for (const char side : {'B', 'S'}) {
        const std::size_t n = side == 'B' ? pipe->book()->bid_depth(lv) : pipe->book()->ask_depth(lv);
        const auto want = w.ref_after.depth(side);
        res.levels += std::max(n, want.size());
        for (std::size_t i = 0; i < std::max(n, want.size()); ++i)
            res.bad_levels += i >= n || i >= want.size() || lv[i].price != engine::Price(want[i].price) * 100 ||
                              lv[i].total_qty != want[i].qty || lv[i].order_count != want[i].orders;
    }
    if (!pinned) std::fprintf(stderr, "could not pin the feed thread\n");
    res.ok = pinned && r.reports_dropped == 0 && r.reports_received == r.engine_matches &&
             rec.n_reports == r.engine_matches && r.kill_reason == hft::KillReason::None &&
             r.risk_position == r.maker.position && (quoting || r.quotes_sent == 0);
    if (!res.ok) std::fprintf(stderr, "INVALID RUN: a fill was lost, or the gate stopped the maker\n");
    return res;
}

static bool parse_list(const char* s, std::vector<double>& out) {
    out.clear();
    for (const char* p = s; *p != 0;) {
        char* end = nullptr;
        const double v = std::strtod(p, &end);
        if (end == p || (*end != 0 && *end != ',')) return false;
        out.push_back(v);
        p = *end == ',' ? end + 1 : end;
    }
    return !out.empty();
}

int main(int argc, char** argv) {
    Options  opt;
    uint64_t start = 0;
    double   seconds = 60;
    bool     bad = argc < 3;
    for (int i = 3; i < argc && !bad; ++i) {
        const std::string a = argv[i];
        if (a == "--check-book") { opt.check_book = true; continue; }
        if (a == "--prefetch") { opt.prefetch = true; continue; }
        if (a == "--no-pause") { g_pause = false; load::TimedIngress::extra_looks = 1000; continue; }
        if (i + 1 >= argc) { bad = true; break; }
        const char* v = argv[++i];
        std::vector<double> list;
        if (a == "--start-ns") start = std::strtoull(v, nullptr, 10);
        else if (a == "--seconds") seconds = std::atof(v);
        else if (a == "--runs") opt.runs = std::atoi(v);
        else if (a == "--stall-us") opt.stall_ns = std::strtoull(v, nullptr, 10) * 1000;
        else if (a == "--speeds") { bad = !parse_list(v, opt.speeds); for (double s : opt.speeds) bad |= !(s > 0); }
        else if (a == "--cpus") {
            bad = !parse_list(v, list) || list.size() != 4;
            for (std::size_t c = 0; c < 4 && !bad; ++c) opt.cpus[c] = int(list[c]);
            opt.pinned = true;
        } else bad = true;
    }
    if (bad || seconds <= 0 || opt.runs < 1) {
        std::fprintf(stderr, "usage: %s <file|-> SYMBOL [--start-ns T] [--seconds S] [--speeds 1,2,5] [--runs N]\n"
                             "       [--cpus FEED,ENGINE,STRATEGY,LOG] [--check-book] [--no-pause] [--prefetch] [--stall-us N]\n", argv[0]);
        return 2;
    }
    const std::string path = argv[1];
    std::FILE* f = path == "-" ? stdin : std::fopen(path.c_str(), "rb");
    if (!f) { std::perror("open"); return 2; }

    // Read up to the window, keeping the book; then keep the window's bytes.
    Window w{{}, 0, 0, 0, 0, FeedHandler{Translator(1), 0}, {}, {}, 0, {}};
    bool found = false, in_window = false;
    uint64_t stop = 0;
    std::vector<uint8_t> buf(65536 + 2);
    while (std::fread(buf.data(), 1, 2, f) == 2) {
        const std::size_t n = be16(buf.data());
        if (n == 0) continue;
        if (std::fread(buf.data() + 2, 1, n, f) != n) break;
        const uint8_t* m = buf.data() + 2;
        Header h;
        if (!parse_header(m, n, h)) continue;
        StockDirectory d;
        if (h.type == 'R') {
            if (StockDirectory::parse(m, n, d) && trim_symbol(d.stock) == argv[2]) { w.before.locate = h.locate; found = true; }
            continue;
        }
        if (found && !in_window && h.timestamp_ns >= start) {
            const Bbo b = w.ref_before.bbo();
            if (b.bid_px != 0 && b.ask_px != 0 && b.bid_px < b.ask_px) {
                in_window  = true;
                w.first_ts = h.timestamp_ns;
                stop       = h.timestamp_ns + uint64_t(seconds * 1e9);
            }
        }
        const bool ours = found && h.locate == w.before.locate;
        if (!in_window) {
            if (ours) { apply_to_reference(w.ref_before, h, m, n); w.before.on_message(h, m, n, [](const auto&) {}); }
            continue;
        }
        if (h.timestamp_ns >= stop) break;
        w.bytes.insert(w.bytes.end(), buf.begin(), buf.begin() + long(n) + 2);
        w.last_ts = std::max(w.last_ts, h.timestamp_ns);
        ++w.messages;
    }
    if (f != stdin) std::fclose(f);
    if (!found) { std::fprintf(stderr, "symbol %s not found\n", argv[2]); return 3; }
    if (!in_window) { std::fprintf(stderr, "no two-sided, uncrossed book for %s after --start-ns\n", argv[2]); return 2; }

    // What the window should turn into, and the busiest moments in it.
    w.ref_after = w.ref_before;
    uint64_t busiest_ms = 0, busiest_10us = 0;
    {
        FeedHandler h2 = w.before;
        std::vector<uint64_t> ts;
        ts.reserve(w.messages);
        const uint8_t* p = w.bytes.data();
        for (std::size_t i = 0; i < w.messages; ++i) {
            const std::size_t n = be16(p);
            const uint8_t* m = p + 2;
            p = m + n;
            Header h;
            (void)parse_header(m, n, h);
            ts.push_back(h.timestamp_ns);
            if (h.locate != h2.locate) continue;
            apply_to_reference(w.ref_after, h, m, n);
            const std::size_t before = w.engine_messages;
            h2.on_message(h, m, n, [&](const engine::MarketDataMsg& e) {
                if (e.msg_type == engine::MarketDataMsg::Type::NewOrder) w.order_at[e.order_id] = w.ours;
                ++w.engine_messages;
            });
            w.ours += w.engine_messages != before;
        }
        for (const auto& [width, out] : {std::pair{uint64_t{1'000'000}, &busiest_ms}, {uint64_t{10'000}, &busiest_10us}})
            for (std::size_t lo = 0, hi = 0; hi < ts.size(); ++hi) {
                while (ts[lo] + width <= ts[hi]) ++lo;
                *out = std::max<uint64_t>(*out, hi - lo + 1);
            }
    }
    if (w.ours == 0) { std::fprintf(stderr, "no %s messages in the window\n", argv[2]); return 2; }

    const double span = double(w.last_ts - w.first_ts) / 1e9;
    std::printf("%s, %.1f s of the feed from %.3f s after midnight\n", argv[2], span, double(w.first_ts) / 1e9);
    std::printf("feed: %zu messages for all symbols, %.0f a second on average\n", w.messages, double(w.messages) / span);
    std::printf("      busiest 1 ms: %llu messages, busiest 10 us: %llu\n", (unsigned long long)busiest_ms, (unsigned long long)busiest_10us);
    std::printf("book: %zu of them change the %s book\n", w.ours, argv[2]);
    if (opt.pinned) std::printf("pinned: feed %d, engine %d, strategy %d, log %d\n", opt.cpus[0], opt.cpus[1], opt.cpus[2], opt.cpus[3]);
    else            std::printf("threads not pinned\n");
    if (!g_pause)   std::printf("waiting without PAUSE\n");
    if (opt.prefetch) std::printf("reading ahead in the input\n");

    load::Recorder rec(w.engine_messages + w.before.tr.resting());
    bool ok = true;
    if (opt.check_book) {
        Options plain = opt;
        plain.stall_ns = 0;
        const Result r = run(w, rec, plain, 0, false);
        const bool good = r.ok && r.bad_levels == 0 && r.levels > 0;
        std::printf("check: engine book against an independent one: %zu price levels, %zu differ\n", r.levels, r.bad_levels);
        ok &= good;
    }

    std::printf("\nnanoseconds, median of %d runs (max: largest of them)\n", opt.runs);
    std::printf("%6s %-18s %9s %9s %9s %10s %12s\n", "speed", "", "samples", "p50", "p99", "p99.9", "max");
    for (const double speed : opt.speeds) {
        std::vector<Result> runs;
        for (int i = 0; i < opt.runs; ++i) {
            runs.push_back(run(w, rec, opt, speed, true));
            if (!runs.back().ok) { ok = false; runs.pop_back(); }
        }
        if (runs.empty()) continue;
        auto row = [&](const char* name, load::Percentiles Result::* which) {
            auto median = [&](auto field) {
                std::vector<uint64_t> v;
                for (const Result& r : runs) v.push_back(uint64_t((r.*which).*field));
                return load::percentiles(std::move(v));
            };
            std::printf("%5gx %-18s %9llu %9llu %9llu %10llu %12llu\n", speed, name,
                        (unsigned long long)median(&load::Percentiles::n).p50, (unsigned long long)median(&load::Percentiles::p50).p50,
                        (unsigned long long)median(&load::Percentiles::p99).p50, (unsigned long long)median(&load::Percentiles::p999).p50,
                        (unsigned long long)median(&load::Percentiles::max).max);
        };
        row("book", &Result::book);
        row("book, from pickup", &Result::pickup);
        row("  notice", &Result::notice);
        row("  feed", &Result::feed);
        row("  engine", &Result::engine);
        row("  engine, working", &Result::working);
        row("trade", &Result::trade);
        for (const Result& r : runs) {
            if (r.unanswered != 0) std::printf("%6s %zu trades at the end had no order after them\n", "", r.unanswered);
            if (r.feed_full != 0)  std::printf("%6s the feed found its queue to the engine full %llu times\n", "", (unsigned long long)r.feed_full);
            if (r.late_ns > 1'000'000) std::printf("%6s FELL BEHIND: the last message was finished %.1f ms late\n", "", double(r.late_ns) / 1e6);
            if (opt.stall_ns != 0 && r.book.max < opt.stall_ns / 10 * 9) { ok = false; std::printf("STALL NOT NOTICED\n"); }
        }
        std::fflush(stdout);
    }
    if (!ok) std::printf("\nA CHECK FAILED\n");
    return ok ? 0 : 1;
}

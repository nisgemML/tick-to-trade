// The risk gate inside the running pipeline, with the feed still flowing.
#include "hft/check.hpp"
#include "hft/feed.hpp"
#include "hft/strategy_pipeline.hpp"
#include <chrono>
#include <cstdio>
#include <functional>
#include <thread>
#include <vector>

using Pipe   = hft::StrategyPipeline<>;
using Stream = std::vector<engine::MarketDataMsg>;
using hft::KillReason;

struct Run {
    hft::StrategyPipelineResult r;
    int64_t  position_from_book = 0;   // the maker's position, from the engine's side
    bool     halted = false;
    uint64_t strategy_messages_at_halt = 0, strategy_messages_at_end = 0;
};

// Sends the first half of the feed, calls `middle` on a third thread while the
// feed keeps going, and waits for the halt, if one is expected, before the last
// quarter. Nothing of ours may reach the engine in that last quarter.
static Run run(hft::StrategyPipelineConfig cfg, bool expect_halt, std::function<void(Pipe&)> middle = {},
               std::function<void(Stream&)> edit = {}) {
    hft::SyntheticFeedConfig fc;
    fc.symbol   = 1;
    fc.n_events = 40'000;
    auto stream = hft::make_synthetic_stream(fc);
    if (edit) edit(stream);
    cfg.initial_mid       = fc.mid;
    cfg.maker.half_spread = engine::to_price(0.004);
    Pipe pipe(cfg);
    CHECK(pipe.start(), "pipeline starts");

    Run out;
    auto feed = [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i)
            while (!pipe.submit_feed(stream[i])) std::this_thread::yield();
    };
    const std::size_t n = stream.size();
    feed(0, n / 2);
    std::thread other([&] { if (middle) middle(pipe); });
    feed(n / 2, n * 3 / 4);
    other.join();
    if (expect_halt) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!pipe.halted() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    }
    out.halted = pipe.halted();
    out.strategy_messages_at_halt = pipe.strategy_messages_processed();
    feed(n * 3 / 4, n);
    pipe.stop();
    out.strategy_messages_at_end = pipe.strategy_messages_processed();
    out.r = pipe.result();

    int64_t bought = 0, sold = 0;
    for (const auto& m : stream) (m.side == engine::Side::Buy ? bought : sold) += m.qty;
    std::vector<engine::PriceLevel> levels(engine::OrderBook::kMaxLevels);
    for (std::size_t i = 0, k = pipe.book()->bid_depth(levels); i < k; ++i) bought -= levels[i].total_qty;
    for (std::size_t i = 0, k = pipe.book()->ask_depth(levels); i < k; ++i) sold -= levels[i].total_qty;
    out.position_from_book = sold - bought;

    CHECK(out.r.reports_received == out.r.engine_matches, "no fill report was lost");
    CHECK(out.r.maker.position == out.position_from_book, "position agrees with the engine's book, so no quote was left behind");
    CHECK(out.r.risk_position == out.r.maker.position, "the gate counted the same position");
    return out;
}

static void check_halted(const Run& x, KillReason why) {
    std::printf("  %-24s quotes=%llu fills=%llu position=%lld\n", hft::to_string(x.r.kill_reason),
                (unsigned long long)x.r.quotes_sent, (unsigned long long)x.r.maker.fills, (long long)x.r.maker.position);
    CHECK(x.r.kill_reason == why, "killed for the expected reason");
    CHECK(x.halted, "the pipeline reports the halt");
    CHECK(x.strategy_messages_at_end == x.strategy_messages_at_halt, "nothing of ours was sent after the halt");
}

int main() {
    for (int i = 0; i < 5; ++i) {
        const Run x = run({}, true, [](Pipe& p) { p.kill(); });
        check_halted(x, KillReason::Manual);
        CHECK(x.r.maker.fills > 0, "it was trading before the kill");
    }
    {   // A loss limit of minus one unit: the first trade, worth exactly 0, is
        // already past it. So this does not depend on how the maker does.
        hft::StrategyPipelineConfig cfg;
        cfg.risk.max_loss = -1;
        check_halted(run(cfg, true), KillReason::MaxLoss);
    }
    check_halted(run({}, true, {}, [](Stream& stream) {
        // An order that trades at once, under an id that only we may use.
        auto& m    = stream[stream.size() / 2];
        m.order_id = Pipe::kFirstQuoteId + 1'000'000;
        m.side     = engine::Side::Buy;
        m.price    = m.price + engine::to_price(1.0);
        m.qty      = 1;
    }), KillReason::UnknownFill);
    {   // The maker may reach 500 but the gate allows 100. Everyone sells, so
        // only our bid trades, and after its first fill every new bid must be
        // refused. Message 5 is the ask that follows the first refused bid.
        hft::StrategyPipelineConfig cfg;
        cfg.maker.position_limit = 500;
        cfg.risk.max_position    = 100;
        const Run x = run(cfg, false,
            [](Pipe& p) { while (p.strategy_messages_processed() < 5) std::this_thread::yield(); },
            [](Stream& stream) { for (auto& m : stream) m.side = engine::Side::Sell; });
        CHECK(x.r.quotes_refused > 0, "the gate refused quotes the maker wanted");
        CHECK(x.r.maker.position > 0 && x.r.max_abs_position <= 100, "and its limit held");
        CHECK(x.r.kill_reason == KillReason::None, "a refusal is not a kill");
    }
    {   // No trades arrive to wake the maker up: the kill must still work.
        Pipe pipe({});
        CHECK(pipe.start(), "pipeline starts");
        pipe.kill();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!pipe.halted() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        CHECK(pipe.halted(), "a kill works in a silent market");
        pipe.stop();
        std::vector<engine::PriceLevel> levels(engine::OrderBook::kMaxLevels);
        CHECK(pipe.book()->bid_depth(levels) == 0 && pipe.book()->ask_depth(levels) == 0, "and the book is empty");
    }
    {   // Every quote refused: start() must still return, and stop() must finish.
        hft::StrategyPipelineConfig cfg;
        cfg.risk.max_order_qty = 1;
        const Run x = run(cfg, false);
        CHECK(x.r.quotes_sent == 0 && x.r.maker.fills == 0 && x.r.quotes_refused > 0, "nothing got past the gate");
    }
    TEST_EXIT();
}

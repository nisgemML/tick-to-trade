// Feed and market maker trading through one engine from two threads.
//
// The main check does not trust the market maker's own bookkeeping. Every
// trade has one buyer and one seller, so whatever the feed bought in total and
// did not buy from itself, the maker sold. The feed's traded quantity is known
// from what it sent and what is still resting in the engine's book.
#include "hft/check.hpp"
#include "hft/feed.hpp"
#include "hft/strategy_pipeline.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

// An ingress that keeps the strategy's messages waiting: 500 feed messages go
// first whenever that many are queued. Cancels then take a long time to reach
// the engine while the old quotes keep filling. With a normal ingress that
// window is under a microsecond and a missing wait would go unnoticed.
class DelayedStrategyIngress : public hft::CompletionCounters<2> {
public:
    static constexpr const char* kName = "delayed";
    [[nodiscard]] bool try_send(std::size_t s, const engine::MarketDataMsg& m) noexcept {
        return lanes_[s].try_push(m);
    }
    [[nodiscard]] bool poll(engine::MarketDataMsg& out) noexcept {
        finish_previous();
        if (feed_run_ < 500 && lanes_[0].try_pop(out)) { ++feed_run_; begin(0); return true; }
        feed_run_ = 0;
        if (lanes_[1].try_pop(out)) { begin(1); return true; }
        if (lanes_[0].try_pop(out)) { begin(0); return true; }
        return false;
    }
private:
    engine::SPSCQueue<engine::MarketDataMsg, 4096> lanes_[2];
    int feed_run_ = 0;
};

template <typename Ingress>
static void run(uint64_t n_events, int64_t limit) {
    hft::SyntheticFeedConfig fc;
    fc.symbol   = 1;
    fc.n_events = n_events;
    const auto stream = hft::make_synthetic_stream(fc);

    hft::StrategyPipelineConfig cfg;
    cfg.log_path             = std::string("test_strategy_") + Ingress::kName + ".log";
    cfg.initial_mid          = fc.mid;
    cfg.maker.half_spread    = engine::to_price(0.004);   // inside the feed's price band
    cfg.maker.position_limit = limit;
    hft::StrategyPipeline<Ingress> pipe(cfg);
    CHECK(pipe.start(), "pipeline starts");

    std::thread feed([&] {
        for (const auto& m : stream)
            while (!pipe.submit_feed(m)) std::this_thread::yield();
    });
    feed.join();
    pipe.stop();

    const auto& r = pipe.result();
    int64_t bought = 0, sold = 0;
    for (const auto& m : stream) (m.side == engine::Side::Buy ? bought : sold) += m.qty;
    std::vector<engine::PriceLevel> levels(engine::OrderBook::kMaxLevels);
    const std::size_t nb = pipe.book()->bid_depth(levels);
    for (std::size_t i = 0; i < nb; ++i) bought -= levels[i].total_qty;
    const std::size_t na = pipe.book()->ask_depth(levels);
    for (std::size_t i = 0; i < na; ++i) sold -= levels[i].total_qty;
    const int64_t expected_position = sold - bought;

    std::printf("  %s: matches=%llu maker fills=%llu quotes=%llu position=%lld expected=%lld max|pos|=%lld\n",
                Ingress::kName, (unsigned long long)r.engine_matches,
                (unsigned long long)r.maker.fills, (unsigned long long)r.quotes_sent,
                (long long)r.maker.position, (long long)expected_position,
                (long long)r.max_abs_position);

    CHECK(r.feed_accepted == n_events, "every feed message was accepted");
    CHECK(r.engine_messages == n_events + r.strategy_sent, "every message from both senders was processed");
    CHECK(r.reports_dropped == 0 && r.reports_received == r.engine_matches, "no fill report was lost");
    CHECK(r.log_failures == 0, "every fill was logged");
    CHECK(r.maker.fills > 0, "the maker actually traded");
    CHECK(r.maker.position == expected_position, "maker position agrees with the engine's book");
    CHECK(r.max_abs_position <= limit, "position limit was never exceeded");
    CHECK(r.risk_position == r.maker.position, "the risk gate counted the same position on its own");
    CHECK(r.kill_reason == hft::KillReason::None && r.quotes_refused == 0, "the gate stays out of the way");
}

// A log sink that blocks until the test releases it, like a stalled disk.
struct StalledSink {
    static inline std::atomic<bool>     released{false};
    static inline std::atomic<uint64_t> written{0};
    bool open(const char*) { return true; }
    bool log(const hft::LogEntry&) {
        while (!released.load(std::memory_order_acquire)) std::this_thread::yield();
        ++written;
        return true;
    }
    void close() {}
};

// With the disk stalled, the maker must still see fills and react to them.
static void test_stalled_log_does_not_stop_quoting() {
    hft::SyntheticFeedConfig fc;
    fc.symbol   = 1;
    fc.n_events = 2'000;
    const auto stream = hft::make_synthetic_stream(fc);
    hft::StrategyPipelineConfig cfg;
    cfg.initial_mid       = fc.mid;
    cfg.maker.half_spread = engine::to_price(0.004);
    hft::StrategyPipeline<hft::LaneIngress<2, hft::kIngressDepth>, StalledSink> pipe(cfg);
    CHECK(pipe.start(), "pipeline starts");
    CHECK(pipe.strategy_messages_processed() == 2, "start() returns with both quotes in the market");
    for (const auto& m : stream)
        while (!pipe.submit_feed(m)) std::this_thread::yield();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (pipe.strategy_messages_processed() <= 2 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    CHECK(pipe.strategy_messages_processed() > 2, "maker keeps working while the log is stalled");

    StalledSink::released.store(true, std::memory_order_release);
    pipe.stop();
    CHECK(StalledSink::written == pipe.result().engine_matches, "every fill is logged once the disk recovers");
}

int main() {
    test_stalled_log_does_not_stop_quoting();
    for (int i = 0; i < 3; ++i) {
        run<hft::LaneIngress<2, hft::kIngressDepth>>(60'000, 500);
        run<hft::MpscIngress<2, hft::kIngressDepth>>(60'000, 500);
    }
    // Tiny ingress, so the maker trades far more often, and a limit equal to
    // one quote, so the limit is actually reached.
    // Fewer events: on a single core every few messages cost a thread switch.
    run<hft::LaneIngress<2, 4>>(10'000, 100);
    run<hft::MpscIngress<2, 4>>(10'000, 100);
    for (int i = 0; i < 3; ++i) run<DelayedStrategyIngress>(60'000, 100);
    TEST_EXIT();
}

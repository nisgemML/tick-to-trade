// Runs the two-sender pipeline once and prints what happened.
// Usage: run_strategy_pipeline [events] [lanes|mpsc] [position_limit]
#include "hft/feed.hpp"
#include "hft/strategy_pipeline.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

template <typename Ingress>
static int run(uint64_t n, int64_t limit) {
    hft::SyntheticFeedConfig fc;
    fc.symbol   = 1;
    fc.n_events = n;
    const auto stream = hft::make_synthetic_stream(fc);

    hft::StrategyPipelineConfig cfg;
    cfg.initial_mid          = fc.mid;
    cfg.maker.half_spread    = engine::to_price(0.004);
    cfg.maker.position_limit = limit;
    cfg.risk.max_position    = limit;
    hft::StrategyPipeline<Ingress> pipe(cfg);
    if (!pipe.start()) { std::fprintf(stderr, "start failed\n"); return 1; }

    const auto t0 = std::chrono::steady_clock::now();
    std::thread feed([&] {
        for (const auto& m : stream)
            while (!pipe.submit_feed(m)) std::this_thread::yield();
    });
    feed.join();
    pipe.stop();
    const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    const auto& r = pipe.result();
    std::printf("ingress          : %s\n", Ingress::kName);
    std::printf("messages         : %llu feed + %llu strategy\n",
                (unsigned long long)r.feed_accepted, (unsigned long long)r.strategy_sent);
    std::printf("throughput       : %.2f M msg/s\n", double(r.engine_messages) / sec / 1e6);
    std::printf("matches          : %llu, reports lost: %llu\n", (unsigned long long)r.engine_matches,
                (unsigned long long)(r.engine_matches - r.reports_received));
    std::printf("quotes, cancels  : %llu, %llu\n", (unsigned long long)r.quotes_sent,
                (unsigned long long)r.cancels_sent);
    std::printf("risk gate        : %llu quotes refused, kill: %s\n", (unsigned long long)r.quotes_refused,
                hft::to_string(r.kill_reason));
    std::printf("maker fills      : %llu\n", (unsigned long long)r.maker.fills);
    std::printf("position         : %lld (largest %lld, limit %lld)\n", (long long)r.maker.position,
                (long long)r.max_abs_position, (long long)limit);
    std::printf("Synthetic flow: this exercises the mechanics, it is not a trading result.\n");
    return 0;
}

int main(int argc, char** argv) {
    const uint64_t    n     = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 60'000;
    const std::string kind  = argc > 2 ? argv[2] : "lanes";
    const int64_t     limit = argc > 3 ? std::atoll(argv[3]) : 500;
    if (kind == "lanes") return run<hft::LaneIngress<2, hft::kIngressDepth>>(n, limit);
    if (kind == "mpsc")  return run<hft::MpscIngress<2, hft::kIngressDepth>>(n, limit);
    std::fprintf(stderr, "unknown ingress '%s' (use lanes or mpsc)\n", kind.c_str());
    return 2;
}

// Compares the two ingress designs without the matching engine.
//
// 1. Throughput: N senders push as fast as they can, one consumer polls.
// 2. Delay of an urgent message: a feed sender runs flat out while a strategy
//    sender sends one message every 20 us. The consumer does ~100 ns of work
//    per message, standing in for matching. Reported: time from send to poll.
//
//    Capacity 1,024 per sender, as in StrategyPipeline.
//
// Usage: bench_ingress [runs]   (default 5; needs one free core per thread,
// so senders + 1, for the numbers to mean much)
#include "hft/ingress.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>

using engine::MarketDataMsg;
using Clock = std::chrono::steady_clock;

static int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
static void spin_ns(int64_t ns) {
    const int64_t end = now_ns() + ns;
    while (now_ns() < end) {}
}
template <typename T> static T median(std::vector<T> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

template <typename Ingress, std::size_t Senders>
static double throughput(uint64_t per_sender) {
    auto in = std::make_unique<Ingress>();
    std::atomic<bool> go{false};
    std::vector<std::thread> senders;
    for (std::size_t s = 0; s < Senders; ++s)
        senders.emplace_back([&, s] {
            MarketDataMsg m{};
            while (!go.load(std::memory_order_acquire)) {}
            for (uint64_t i = 0; i < per_sender; ++i) {
                m.seq = i;
                while (!in->try_send(s, m)) std::this_thread::yield();
            }
        });
    MarketDataMsg m{};
    const uint64_t total = per_sender * Senders;
    const auto t0 = Clock::now();
    go.store(true, std::memory_order_release);
    for (uint64_t got = 0; got < total;)
        if (in->poll(m)) ++got;
    const double sec = std::chrono::duration<double>(Clock::now() - t0).count();
    for (auto& t : senders) t.join();
    return double(total) / sec / 1e6;
}

struct Delay { double p50, p99; };

template <typename Ingress>
static Delay urgent_delay(bool feed_busy) {
    constexpr int kUrgent = 5'000;
    auto in = std::make_unique<Ingress>();
    std::atomic<bool> stop{false};
    std::thread feed([&] {
        MarketDataMsg m{};
        m.symbol = 0;
        while (feed_busy && !stop.load(std::memory_order_relaxed))
            if (!in->try_send(0, m)) std::this_thread::yield();
    });
    std::thread strategy([&] {
        MarketDataMsg m{};
        m.symbol = 1;
        spin_ns(20'000'000);   // let the feed build its backlog
        for (int i = 0; i < kUrgent; ++i) {
            m.price = now_ns();
            while (!in->try_send(1, m)) std::this_thread::yield();
            spin_ns(20'000);
        }
    });
    std::vector<int64_t> d;
    d.reserve(kUrgent);
    MarketDataMsg m{};
    while (int(d.size()) < kUrgent) {
        if (!in->poll(m)) continue;
        if (m.symbol == 1) d.push_back(now_ns() - m.price);
        spin_ns(100);
    }
    stop.store(true);
    strategy.join();
    feed.join();
    std::sort(d.begin(), d.end());
    return {double(d[d.size() / 2]), double(d[d.size() * 99 / 100])};
}

template <typename Ingress, std::size_t Senders>
static void report_throughput(int runs) {
    std::vector<double> v;
    for (int i = 0; i < runs; ++i) v.push_back(throughput<Ingress, Senders>(2'000'000));
    const auto [lo, hi] = std::minmax_element(v.begin(), v.end());
    std::printf("  %-6s %zu sender(s): %7.1f M msg/s  [%.1f - %.1f]\n", Ingress::kName, Senders,
                median(v), *lo, *hi);
}

template <typename Ingress>
static void report_delay(bool busy, int runs) {
    std::vector<double> p50, p99;
    for (int i = 0; i < runs; ++i) {
        const Delay d = urgent_delay<Ingress>(busy);
        p50.push_back(d.p50);
        p99.push_back(d.p99);
    }
    std::printf("  %-6s feed %-5s p50 %10.0f ns   p99 %10.0f ns\n", Ingress::kName,
                busy ? "busy:" : "idle:", median(p50), median(p99));
}

int main(int argc, char** argv) {
    const int runs = argc > 1 ? std::max(1, std::atoi(argv[1])) : 5;
    std::printf("CPUs: %u, runs: %d (medians shown)\n", std::thread::hardware_concurrency(), runs);
    std::printf("Throughput\n");
    report_throughput<hft::LaneIngress<1>, 1>(runs);
    report_throughput<hft::MpscIngress<1>, 1>(runs);
    report_throughput<hft::LaneIngress<2>, 2>(runs);
    report_throughput<hft::MpscIngress<2>, 2>(runs);
    report_throughput<hft::LaneIngress<4>, 4>(runs);
    report_throughput<hft::MpscIngress<4>, 4>(runs);
    std::printf("Delay of an urgent message (send to poll)\n");
    for (bool busy : {false, true}) {
        report_delay<hft::LaneIngress<2, 1024>>(busy, runs);
        report_delay<hft::MpscIngress<2, 1024>>(busy, runs);
    }
}

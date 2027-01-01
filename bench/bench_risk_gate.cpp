// What does the risk gate cost?
//
// One operation is an order's whole life in the gate: admit, one partial fill,
// close. Prices, sizes and sides come from a table, so they cannot be guessed at
// compile time. The same loop without the gate is timed and subtracted.
//
// Usage: bench_risk_gate [cpu]
#include "hft/risk_gate.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>
#include <random>
#include <sched.h>
#include <vector>

struct In { engine::Price price; engine::Qty qty; engine::Side side; };
static constexpr std::size_t kTable = 4096;
static constexpr uint64_t    kOps   = 20'000'000;
static constexpr int         kRuns  = 7;

template <typename T> static void keep(const T& v) { asm volatile("" : : "r,m"(v) : "memory"); }

template <typename F>
static double ns_per_op(F&& op) {
    std::vector<double> runs;
    for (int r = 0; r < kRuns; ++r) {
        const auto t0 = std::chrono::steady_clock::now();
        for (uint64_t i = 0; i < kOps; ++i) op(i);
        runs.push_back(std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / double(kOps));
    }
    std::sort(runs.begin(), runs.end());
    return runs[kRuns / 2];
}

int main(int argc, char** argv) {
    if (argc > 1) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(std::atoi(argv[1]), &set);
        if (pthread_setaffinity_np(pthread_self(), sizeof set, &set) != 0) { std::fprintf(stderr, "cannot pin\n"); return 2; }
    }
    std::mt19937_64 rng(1);
    std::vector<In> in(kTable);
    for (In& x : in)
        x = {engine::to_price(100.0) + engine::to_price(0.01) * (int64_t(rng() % 101) - 50),
             engine::Qty(2 + rng() % 99), rng() % 2 ? engine::Side::Buy : engine::Side::Sell};

    hft::RiskLimits l;
    l.max_position = 1'000'000'000;       // the position wanders; it must not stop the run
    l.max_loss     = hft::kNoLimit - 1;   // on, but never reached
    l.max_orders   = 1'000;
    l.window_ns    = 1'000;               // on: each order is 1 "ns" apart
    hft::RiskGate g(l);
    g.set_reference(engine::to_price(100.0));

    uint64_t id = 0;
    const double loop = ns_per_op([&](uint64_t i) { const In& x = in[i % kTable]; keep(x.price); keep(x.qty); keep(x.side); ++id; keep(id); });
    const double life = ns_per_op([&](uint64_t i) {
        const In& x = in[i % kTable];
        ++id;
        keep(g.admit(id, x.side, x.price, x.qty, id));
        g.on_fill(id, x.price, 1);
        g.on_closed(id);
    });
    const uint64_t ok = g.count(hft::RiskResult::Ok);
    l.max_order_qty = 0;
    hft::RiskGate no(l);
    no.set_reference(engine::to_price(100.0));
    const double refused = ns_per_op([&](uint64_t i) { const In& x = in[i % kTable]; ++id; keep(no.admit(id, x.side, x.price, x.qty, id)); });

    if (ok != kOps * kRuns || g.killed() || no.count(hft::RiskResult::OrderQty) != kOps * kRuns) {
        std::fprintf(stderr, "INVALID RUN: orders did not take the path their label says\n");
        return 1;
    }
    std::printf("empty loop                      %6.2f ns (subtracted below)\n", loop);
    std::printf("admit + partial fill + close    %6.2f ns\n", life - loop);
    std::printf("admit, refused on quantity      %6.2f ns\n", refused - loop);
    std::printf("Median of %d runs of %llu million, one thread, limits all on. An average cost, not a tail latency.\n",
                kRuns, (unsigned long long)(kOps / 1'000'000));
    return 0;
}

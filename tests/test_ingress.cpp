// Both ingress designs must deliver every message exactly once, keep each
// sender's order, and stay bounded. A tiny capacity makes the queues fill and
// the MPSC nodes get reused constantly, which is where lifetime bugs show up.
#include "hft/check.hpp"
#include "hft/ingress.hpp"
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

using engine::MarketDataMsg;

template <typename Ingress, std::size_t Senders>
static void test_order_and_delivery(uint64_t per_sender) {
    auto in = std::make_unique<Ingress>();
    std::vector<std::thread> senders;
    for (std::size_t s = 0; s < Senders; ++s) {
        senders.emplace_back([&, s] {
            MarketDataMsg m{};
            m.symbol = engine::SymbolId(s);
            for (uint64_t i = 0; i < per_sender; ++i) {
                m.seq = i;
                m.order_id = i * 7 + s;   // checked too: catches torn messages
                while (!in->try_send(s, m)) std::this_thread::yield();
            }
        });
    }

    std::vector<uint64_t> next(Senders, 0);
    uint64_t received = 0, out_of_order = 0, torn = 0;
    MarketDataMsg m{};
    while (received < per_sender * Senders) {
        if (!in->poll(m)) { std::this_thread::yield(); continue; }
        const std::size_t s = m.symbol;
        if (m.seq != next[s]) ++out_of_order;
        if (m.order_id != m.seq * 7 + s) ++torn;
        next[s] = m.seq + 1;
        ++received;
    }
    for (auto& t : senders) t.join();

    CHECK(out_of_order == 0, "each sender's messages arrive in order, none lost or repeated");
    CHECK(torn == 0, "no message is mixed up with another");
    CHECK(!in->poll(m), "nothing extra is left");
    uint64_t done = 0;
    for (std::size_t s = 0; s < Senders; ++s) done += in->completed(s);
    CHECK(done == received, "every message is counted as completed");
    std::printf("  %s: %zu senders, %llu messages\n", Ingress::kName, Senders,
                (unsigned long long)received);
}

template <typename Ingress>
static void test_bounded_and_independent() {
    auto in = std::make_unique<Ingress>();   // capacity 8
    MarketDataMsg m{};
    int sent = 0;
    while (sent < 100 && in->try_send(0, m)) ++sent;
    CHECK(sent > 0 && sent <= 8, "a sender is refused once its backlog is full");
    CHECK(in->try_send(1, m), "one sender's full backlog does not block another");

    // completed() must lag poll(): the message is done only at the next poll.
    CHECK(in->poll(m), "a message is available");
    CHECK(in->completed(0) + in->completed(1) == 0, "being processed, not completed");
    CHECK(in->poll(m), "another message is available");
    CHECK(in->completed(0) + in->completed(1) == 1, "the first one is now completed");
}

// The reason to prefer lanes when senders differ in urgency.
static void test_queueing_behind_a_backlog() {
    auto position_of_urgent = [](auto& in) {
        MarketDataMsg feed{}, urgent{};
        feed.symbol = 0;
        urgent.symbol = 1;
        for (int i = 0; i < 100; ++i) (void)in.try_send(0, feed);
        (void)in.try_send(1, urgent);
        MarketDataMsg out{};
        for (int n = 1; in.poll(out); ++n)
            if (out.symbol == 1) return n;
        return -1;
    };
    auto lanes = std::make_unique<hft::LaneIngress<2, 256>>();
    auto mpsc  = std::make_unique<hft::MpscIngress<2, 256>>();
    CHECK(position_of_urgent(*lanes) <= 2, "lanes: served within one turn");
    CHECK(position_of_urgent(*mpsc) == 101, "mpsc: waits behind all 100 earlier messages");
}

int main() {
    test_order_and_delivery<hft::LaneIngress<2, 8>, 2>(200'000);
    test_order_and_delivery<hft::MpscIngress<2, 8>, 2>(200'000);
    test_order_and_delivery<hft::LaneIngress<4, 1024>, 4>(200'000);
    test_order_and_delivery<hft::MpscIngress<4, 1024>, 4>(200'000);
    test_bounded_and_independent<hft::LaneIngress<2, 8>>();
    test_bounded_and_independent<hft::MpscIngress<2, 8>>();
    test_queueing_behind_a_backlog();
    TEST_EXIT();
}

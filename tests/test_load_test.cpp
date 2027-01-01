// The load test's own arithmetic, on cases small enough to work out by hand.
#include "hft/check.hpp"
#include "hft/load_test.hpp"
#include <numeric>
#include <vector>

using namespace hft::load;

static void test_schedule() {
    Schedule s{1'000, 50'000, 1};
    CHECK(s.due(1'000) == 50'000, "the first message is due at the start");
    CHECK(s.due(1'700) == 50'700, "original gaps at speed 1");
    s.speed = 2;
    CHECK(s.due(1'700) == 50'350, "half the gap at speed 2");
}

static void test_percentiles() {
    std::vector<uint64_t> v(1'000);
    std::iota(v.rbegin(), v.rend(), 1);   // 1000 ... 1
    const auto p = percentiles(v);
    CHECK(p.n == 1'000 && p.p50 == 500 && p.p99 == 990 && p.p999 == 999 && p.max == 1'000, "1 to 1000");
    const auto one = percentiles({7});
    CHECK(one.p50 == 7 && one.p99 == 7 && one.p999 == 7 && one.max == 7, "one sample");
    CHECK(percentiles({}).n == 0, "no samples");
    // With 100 samples, p99.9 must be the largest, not the one before it.
    std::vector<uint64_t> few(100, 1);
    few[3] = 9;
    CHECK(percentiles(few).p99 == 1 && percentiles(few).p999 == 9, "few samples");
}

static void test_trade_to_order() {
    // Trades 1, 2, 3, 4 were due at 100, 200, 300, 900.
    const std::unordered_map<uint64_t, uint64_t> due{{1, 100}, {2, 200}, {3, 300}, {4, 900}};
    // Order 1 filled in two pieces. 77 is not a trade from the feed.
    const std::vector<Recorder::Report> reports{{150, 1}, {151, 1}, {250, 2}, {260, 77}, {320, 3}, {950, 4}};
    const std::vector<uint64_t> sent{10, 120, 160, 161, 330, 331};
    std::size_t unanswered = 9;
    const auto got = trade_to_order(reports, reports.size(), sent, sent.size(), due, unanswered);
    // 1 -> the order at 160 (the one at 120 left before the maker saw the fill),
    // 2 and 3 -> the order at 330, 4 -> nothing after it.
    CHECK((got == std::vector<uint64_t>{60, 130, 30}), "first order after each fill was seen");
    CHECK(unanswered == 1, "a trade with no order after it is counted, not dropped silently");
}

static void test_timed_ingress() {
    Recorder rec(2, 4);
    TimedIngress::rec = &rec;
    TimedIngress in;
    engine::MarketDataMsg feed{}, ours{}, out{};
    feed.order_id = 5;
    ours.order_id = TimedIngress::kFirstQuoteId + 1;
    CHECK(in.try_send(0, feed) && in.try_send(1, ours) && in.try_send(0, feed), "sent");
    CHECK(rec.n_sent == 1, "only our own orders are stamped when sent");
    const uint64_t t0 = now_ns();
    CHECK(in.poll(out) && rec.n_done == 0, "a message is not finished when it is taken");
    CHECK(in.poll(out) && rec.n_done == 1, "it is finished at the next poll");
    CHECK(in.poll(out) && rec.n_done == 1, "our own orders are not counted as feed messages");
    CHECK(!in.poll(out) && rec.n_done == 2, "the last one is finished by an empty poll");
    CHECK(!in.poll(out) && rec.n_done == 2, "once");
    CHECK(rec.engine_done[0] >= t0 && rec.engine_done[1] >= rec.engine_done[0], "in order");
    CHECK(rec.engine_began[0] >= t0 && rec.engine_began[0] <= rec.engine_done[0] &&
          rec.engine_done[0] <= rec.engine_began[1] && rec.engine_began[1] <= rec.engine_done[1], "taken, then finished");
}

int main() {
    test_schedule();
    test_percentiles();
    test_trade_to_order();
    test_timed_ingress();
    TEST_EXIT();
}

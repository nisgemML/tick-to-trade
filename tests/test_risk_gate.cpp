// The risk gate alone: every limit at its exact edge, extreme inputs, its own
// bookkeeping, and random orders compared with a simple second version.
#include "hft/check.hpp"
#include "hft/risk_gate.hpp"
#include <cstdint>
#include <map>
#include <random>
#include <vector>

using engine::Side;
using engine::to_price;
using hft::KillReason;
using hft::RiskGate;
using hft::RiskLimits;
using R = hft::RiskResult;

static constexpr engine::Price kRef = to_price(100.0);

static RiskLimits limits() {
    RiskLimits l;
    l.max_order_qty      = 500;
    l.max_order_notional = to_price(20'000.0);
    l.max_price_move_bps = 100;   // $1 from $100
    l.max_position       = 300;
    return l;
}

static RiskGate gate(const RiskLimits& l) { return RiskGate(l, kRef); }

static void test_edges() {
    { auto l = limits(); l.max_position = 1'000; l.max_order_notional = hft::kNoLimit;
      auto g = gate(l);
      CHECK(g.admit(1, Side::Buy, kRef, 500, 0) == R::Ok, "quantity at the limit");
      CHECK(g.admit(2, Side::Sell, kRef, 501, 0) == R::OrderQty, "quantity one over"); }
    { auto g = gate(limits());
      CHECK(g.admit(1, Side::Buy, kRef, 200, 0) == R::Ok, "notional at the limit");
      CHECK(g.admit(2, Side::Sell, kRef + 1, 200, 0) == R::OrderNotional, "notional one tick over"); }
    for (Side s : {Side::Buy, Side::Sell}) {
        auto g = gate(limits());
        CHECK(g.admit(1, s, to_price(101.0), 1, 0) == R::Ok, "price at the upper collar");
        CHECK(g.admit(2, s, to_price(99.0), 1, 0) == R::Ok, "price at the lower collar");
        CHECK(g.admit(3, s, to_price(101.0) + 1, 1, 0) == R::PriceCollar, "price above the collar");
        CHECK(g.admit(4, s, to_price(99.0) - 1, 1, 0) == R::PriceCollar, "price below the collar");
    }
    RiskGate none(limits());
    CHECK(none.admit(1, Side::Buy, kRef, 1, 0) == R::NoReference, "no reference price, no orders");
}

static void test_bad_and_extreme_orders() {
    auto l = limits();
    l.max_order_qty = l.max_position = l.max_price_move_bps = hft::kNoLimit;
    constexpr auto kMaxPrice = std::numeric_limits<engine::Price>::max();
    constexpr auto kMaxQty   = std::numeric_limits<engine::Qty>::max();
    auto g = gate(l);
    CHECK(g.admit(1, Side::Buy, kRef, 0, 0) == R::BadOrder, "zero quantity");
    CHECK(g.admit(1, Side::Buy, 0, 1, 0) == R::BadOrder, "zero price");
    CHECK(g.admit(1, Side::Buy, -kRef, 1, 0) == R::BadOrder, "negative price");
    CHECK(g.admit(1, Side::Buy, engine::PRICE_INVALID, 1, 0) == R::BadOrder, "invalid price");
    // In 64 bits 2^62 * 4 wraps to 0, which is under any limit.
    CHECK(g.admit(1, Side::Buy, engine::Price{1} << 62, 4, 0) == R::OrderNotional, "a product that wraps to 0");
    CHECK(g.admit(1, Side::Buy, kMaxPrice, kMaxQty, 0) == R::OrderNotional, "largest price and quantity");
    l.max_order_notional = hft::kNoLimit;
    l.max_price_move_bps = 100;
    auto h = gate(l);
    CHECK(h.admit(1, Side::Buy, kMaxPrice, 1, 0) == R::PriceCollar, "largest price, collar");
    CHECK(h.admit(7, Side::Buy, kRef, 1, 0) == R::Ok, "first use of an id");
    CHECK(h.admit(7, Side::Sell, kRef, 1, 0) == R::BadOrder, "id already open");
}

static void test_position_counts_open_orders() {
    auto g = gate(limits());   // limit 300
    CHECK(g.admit(1, Side::Buy, kRef, 200, 0) == R::Ok, "200 open");
    CHECK(g.admit(2, Side::Buy, kRef, 101, 0) == R::Position, "200 open + 101 could reach 301");
    CHECK(g.admit(3, Side::Buy, kRef, 100, 0) == R::Ok, "200 open + 100 is exactly the limit");
    CHECK(g.admit(4, Side::Sell, kRef, 200, 0) == R::Ok, "the other side has its own room");
    g.on_fill(1, kRef, 150);
    CHECK(g.position() == 150 && g.open_buy() == 150, "a fill moves open to position");
    CHECK(g.admit(5, Side::Buy, kRef, 1, 0) == R::Position, "a fill frees no room");
    g.on_closed(1);
    CHECK(g.open_buy() == 100, "only the unfilled 50 is released");
    CHECK(g.admit(6, Side::Buy, kRef, 50, 0) == R::Ok, "and can be used again");
    CHECK(g.admit(7, Side::Buy, kRef, 1, 0) == R::Position, "but no more than that");
    g.on_fill(4, kRef, 200);
    CHECK(g.position() == -50, "a sell fill lowers the position");
    g.on_closed(4);
    CHECK(g.position() == -50 && g.open_sell() == 0, "closing a filled order changes nothing");
    CHECK(!g.killed(), "none of this is an error");
}

static void test_rate() {
    auto l = limits();
    l.max_orders = 3;
    l.window_ns  = 1'000;
    auto g = gate(l);
    CHECK(g.admit(1, Side::Buy, kRef, 1, 100) == R::Ok, "1st");
    CHECK(g.admit(2, Side::Buy, kRef, 1, 200) == R::Ok, "2nd");
    CHECK(g.admit(3, Side::Buy, kRef, 1, 300) == R::Ok, "3rd");
    CHECK(g.admit(4, Side::Buy, kRef, 1, 1'099) == R::OrderRate, "4th, 999 ns after the 1st");
    CHECK(g.admit(4, Side::Buy, kRef, 1, 1'100) == R::Ok, "4th, a full window after the 1st");
    CHECK(g.admit(5, Side::Buy, kRef, 1, 1'199) == R::OrderRate, "the window slides, it does not reset");
    CHECK(g.admit(5, Side::Buy, kRef, 1, 50) == R::OrderRate, "a clock that goes back does not help");
    l.max_orders = 0;
    auto h = gate(l);
    CHECK(h.admit(1, Side::Buy, kRef, 1, 0) == R::OrderRate, "a window with 0 orders allows none");
}

static void test_open_order_slots() {
    auto g = gate(limits());
    for (std::size_t i = 0; i < RiskGate::kMaxOpen; ++i)
        CHECK(g.admit(i + 1, Side::Buy, kRef, 1, 0) == R::Ok, "a free slot");
    CHECK(g.admit(100, Side::Buy, kRef, 1, 0) == R::OpenOrders, "no slot left");
    g.on_closed(5);
    CHECK(g.admit(100, Side::Buy, kRef, 1, 0) == R::Ok, "a closed order frees its slot");
}

static void test_kills() {
    { auto g = gate(limits());
      g.kill(KillReason::Manual);
      g.kill(KillReason::MaxLoss);
      CHECK(g.kill_reason() == KillReason::Manual, "the first reason is kept");
      CHECK(g.admit(1, Side::Buy, kRef, 1, 0) == R::Killed, "no orders after a kill"); }
    { auto g = gate(limits());
      g.on_fill(1, kRef, 1);
      CHECK(g.kill_reason() == KillReason::UnknownFill, "a fill on an order we never sent"); }
    { auto g = gate(limits());
      CHECK(g.admit(1, Side::Buy, kRef, 10, 0) == R::Ok, "order");
      g.on_fill(1, kRef, 10);
      CHECK(!g.killed(), "a complete fill");
      g.on_fill(1, kRef, 1);
      CHECK(g.kill_reason() == KillReason::UnknownFill, "a fill after the order was complete"); }
    { auto g = gate(limits());
      CHECK(g.admit(1, Side::Buy, kRef, 10, 0) == R::Ok, "order");
      g.on_fill(1, kRef, 11);
      CHECK(g.kill_reason() == KillReason::Overfill, "more than the order had left"); }
    // Loss limit $50, long and short: 100 shares, so 50 cents a share.
    for (int dir : {1, -1}) {
        auto l = limits();
        l.max_loss = to_price(50.0);
        auto g = gate(l);
        CHECK(g.admit(1, dir > 0 ? Side::Buy : Side::Sell, kRef, 100, 0) == R::Ok, "order");
        g.on_fill(1, kRef, 100);
        g.set_reference(kRef - dir * to_price(0.5));
        CHECK(!g.killed(), "a loss equal to the limit");
        g.set_reference(kRef - dir * (to_price(0.5) + 1));
        CHECK(g.kill_reason() == KillReason::MaxLoss, "a loss one tick past the limit");
        g.set_reference(kRef);
        CHECK(g.killed(), "a kill does not lift when the price recovers");
    }
    { auto l = limits();   // realized loss counts too, with no position left
      l.max_loss = to_price(50.0);
      auto g = gate(l);
      CHECK(g.admit(1, Side::Buy, kRef, 100, 0) == R::Ok && g.admit(2, Side::Sell, kRef, 100, 0) == R::Ok, "orders");
      g.on_fill(1, kRef, 100);
      g.on_fill(2, to_price(99.0), 100);
      CHECK(g.position() == 0 && g.kill_reason() == KillReason::MaxLoss, "a realized loss"); }
}

// A second version, written the slow and obvious way: it keeps every order and
// every send time, and adds everything up again for each question.
struct Model {
    RiskLimits l;
    struct Order { Side side; int64_t left; };
    std::map<engine::OrderId, Order> open;
    std::vector<uint64_t> sent;
    int64_t position = 0;
    engine::Price ref = kRef;

    R admit(engine::OrderId id, Side side, engine::Price px, engine::Qty qty, uint64_t now) {
        R r = R::Ok;
        int64_t worst = side == Side::Buy ? position : -position;
        for (auto& [i, o] : open) if (o.side == side) worst += o.left;
        uint64_t recent = 0;
        for (uint64_t t : sent) recent += (now < t + l.window_ns);
        if (qty == 0 || open.count(id))                       r = R::BadOrder;
        else if (qty > l.max_order_qty)                       r = R::OrderQty;
        else if (double(px) * qty > double(l.max_order_notional)) r = R::OrderNotional;   // exact below 2^53
        else if (px > ref + ref / 100 || px < ref - ref / 100) r = R::PriceCollar;
        else if (worst + qty > l.max_position)                r = R::Position;
        else if (recent >= l.max_orders)                      r = R::OrderRate;
        else if (open.size() == RiskGate::kMaxOpen)           r = R::OpenOrders;
        if (r == R::Ok) { open[id] = {side, qty}; sent.push_back(now); }
        return r;
    }
};

static void test_against_model() {
    std::mt19937_64 rng(7);
    auto pick = [&](uint64_t n) { return rng() % n; };
    uint64_t seen[std::size_t(R::kCount)] = {};
    bool same = true;
    for (int round = 0; round < 200 && same; ++round) {
        Model m;
        m.l = limits();
        m.l.max_orders = 1 + uint32_t(pick(40));
        m.l.window_ns  = 1'000;
        RiskGate g = gate(m.l);
        uint64_t now = 0;
        engine::OrderId next = 1;
        for (int step = 0; step < 1'000 && same; ++step) {
            now += pick(100);
            const auto what = pick(10);
            if (what < 6) {
                const auto id  = pick(50) == 0 && !m.open.empty() ? m.open.begin()->first : next++;
                const auto sd  = pick(2) ? Side::Buy : Side::Sell;
                const auto px  = m.ref - to_price(1.02) + to_price(0.01) * engine::Price(pick(205));
                const auto qty = engine::Qty(pick(20) == 0 ? pick(700) : pick(40));
                const R a = g.admit(id, sd, px, qty, now), b = m.admit(id, sd, px, qty, now);
                same &= a == b;
                ++seen[std::size_t(a)];
            } else if (!m.open.empty()) {
                auto it = std::next(m.open.begin(), long(pick(m.open.size())));
                if (what < 9) {
                    const int64_t q = 1 + int64_t(pick(uint64_t(it->second.left)));
                    g.on_fill(it->first, m.ref, engine::Qty(q));
                    m.position += it->second.side == Side::Buy ? q : -q;
                    if ((it->second.left -= q) == 0) m.open.erase(it);
                } else {
                    g.on_closed(it->first);
                    m.open.erase(it);
                }
            }
            if (pick(50) == 0) { m.ref = to_price(90.0) + to_price(0.01) * engine::Price(100 * pick(21)); g.set_reference(m.ref); }
            int64_t buy = 0, sell = 0;
            for (auto& [i, o] : m.open) (o.side == Side::Buy ? buy : sell) += o.left;
            same &= g.position() == m.position && g.open_buy() == buy && g.open_sell() == sell && !g.killed();
            same &= std::abs(g.position()) <= m.l.max_position;
        }
    }
    CHECK(same, "gate and model agree on every order");
    for (R r : {R::Ok, R::BadOrder, R::OrderQty, R::OrderNotional, R::PriceCollar, R::Position, R::OrderRate, R::OpenOrders}) {
        std::printf("  %-16s %llu\n", hft::to_string(r), (unsigned long long)seen[std::size_t(r)]);
        CHECK(seen[std::size_t(r)] > 0, "the random orders reached every outcome");
    }
}

int main() {
    test_edges();
    test_bad_and_extreme_orders();
    test_position_counts_open_orders();
    test_rate();
    test_open_order_slots();
    test_kills();
    test_against_model();
    TEST_EXIT();
}

// The study's fill rules and accounting: worked examples, then a random market
// where every fill must equal what the real matching engine gives an order
// resting in the same place.
#include "core/order_book.hpp"
#include "hft/check.hpp"
#include "hft/mm_study.hpp"
#include <cstdio>
#include <map>
#include <memory>
#include <random>
#include <vector>

using namespace hft::study;
using hft::itch50::Bbo;

static Bbo bbo(uint32_t bid, uint32_t ask) { Bbo b; b.bid_px = bid; b.ask_px = ask; return b; }

static void fill_rules() {
    QuoteSim s;
    s.place('B', 100'0000, 100, 50);
    CHECK(s.on_execution(40, 'B', 100'0000, 80) == 0, "an order with a lower number is ahead of us");
    CHECK(s.on_execution(60, 'B', 100'0000, 30) == 30, "one with a higher number is behind us");
    CHECK(s.on_execution(60, 'S', 100'0000, 30) == 0, "the other side does not fill our bid");
    CHECK(s.on_execution(10, 'B', 99'9900, 50) == 50, "a trade at a worse price passes us first");
    CHECK(s.on_execution(60, 'B', 100'0000, 90) == 20 && s.quote('B').price == 0, "never more than we have");
    s.place('S', 101'0000, 100, 50);
    CHECK(s.on_new_order('B', 100'9900, 10) == 0, "a bid below our ask does not trade");
    CHECK(s.on_new_order('B', 101'0000, 10) == 10, "a bid at our ask does");
    CHECK(s.on_new_order('S', 100'0000, 10) == 0, "nor does an order on our own side");
}

static void worked_day() {
    MakerConfig c; c.latency_ns = 1'000; c.limit = 200;
    Maker m(c);
    const Bbo b1 = bbo(100'0000, 100'0200);
    m.after(0, b1);                                       // wants 100.00 / 100.02
    m.before(999, b1, 7);
    CHECK(m.quotes().quote('B').price == 0, "the quote is still on its way");
    m.before(1'000, b1, 7);
    CHECK(m.quotes().quote('B').price == 100'0000 && m.quotes().quote('S').price == 100'0200, "it arrives after the latency");
    m.on_execution(1'000, 8, 'B', 100'0000, 100);         // buy 100 at 100.00, mid 100.01
    CHECK(m.position() == 100, "filled");
    const Bbo b2 = bbo(99'9800, 100'0000);
    m.after(1'000, b2);                                   // mid falls to 99.99
    m.before(2'000'000'000, b2, 9);                       // 1 s has passed
    const Bbo b3 = bbo(100'0400, 100'0600);
    m.after(2'000'000'000, b3);                           // mid rises to 100.05
    const auto r = m.finish(3'000'000'000);
    CHECK(dollars(r.spread) == 1.0, "earned 1 cent x 100 against the mid");
    CHECK(dollars(r.adverse) == -2.0, "the mid then fell 2 cents within 1 s");
    CHECK(dollars(r.carry) == 6.0, "and rose 6 cents later");
    CHECK(dollars(r.pnl) == 5.0, "bought at 100.00, worth 100.05");
}

static void slow_quote_is_hit() {
    MakerConfig c; c.latency_ns = 1'000'000;
    Maker m(c);
    m.after(0, bbo(100'0000, 100'0200));
    m.before(1'000'000, bbo(100'0000, 100'0200), 1);
    m.after(1'000'000, bbo(99'9500, 99'9700));            // the market drops; our cancel is 1 ms away
    m.before(1'500'000, bbo(99'9500, 99'9700), 2);
    m.on_new_order(1'500'000, 'S', 99'9600, 500);
    CHECK(m.position() == 100, "the old bid is still there and gets hit");
    m.before(2'000'000, bbo(99'9500, 99'9600), 3);
    CHECK(m.quotes().quote('B').price == 99'9500 || m.quotes().quote('B').price == 0, "after 1 ms the old bid is gone");
}

static void window_starts_at_the_fill() {
    MakerConfig c; c.latency_ns = 0;
    Maker m(c);
    const uint64_t t = 5'000'000'000;
    const Bbo b = bbo(100'0000, 100'0200);
    m.after(t, b); m.before(t, b, 1);
    m.on_execution(t, 9, 'B', 100'0000, 100);
    m.after(t, b);
    m.before(t + 500'000'000, b, 9);
    m.after(t + 500'000'000, bbo(99'9900, 100'0100));     // -1 cent inside the 1 s
    m.before(t + 2'000'000'000, b, 9);
    m.after(t + 2'000'000'000, bbo(99'9000, 99'9200));    // -9 more after it
    const auto r = m.finish(t + 3'000'000'000);
    CHECK(dollars(r.adverse) == -1.0 && dollars(r.carry) == -9.0, "1 s is counted from the fill");
    CHECK(r.markout[0] == 0 && dollars(r.markout[3]) == -10.0, "and so are the other horizons");
}

static void refused_replacement() {
    MakerConfig c; c.latency_ns = 1'000;
    Maker m(c);
    m.after(0, bbo(100'0000, 100'0200));
    m.before(1'000, bbo(100'0000, 100'0200), 1);
    m.after(1'000, bbo(99'9500, 99'9700));                // both quotes should follow the market down
    m.before(2'000, bbo(99'9800, 100'0000), 2);           // but it has bounced before they arrive
    CHECK(m.quotes().quote('S').price == 0, "an ask that would trade is refused, and the old one is gone too");
    CHECK(m.quotes().quote('B').price == 99'9500, "the bid is fine");
    CHECK(m.finish(2'000).rejected == 1, "and it is counted");
}

static void skew_and_limit() {
    MakerConfig c; c.latency_ns = 0; c.limit = 200; c.skew = 4;
    Maker m(c);
    const Bbo b = bbo(100'0000, 100'0200);
    m.after(0, b); m.before(0, b, 1);
    m.on_execution(1, 9, 'B', 100'0000, 100);             // long 100 of 200: shift 4 x 2c x 1/2 = 4c
    m.after(1, b); m.before(1, b, 9);
    CHECK(m.quotes().quote('B').price == 99'9700, "the bid backs off to mid - 4 cents");
    CHECK(m.quotes().quote('S').price == 100'0200, "the ask stays at the best price");
    m.on_execution(2, 9, 'B', 99'9600, 100);
    m.after(2, b); m.before(2, b, 9);
    CHECK(m.position() == 200 && m.quotes().quote('B').price == 0, "no bid at the limit");
    c.skew = 0;
    Maker s(c);
    s.after(0, b); s.before(0, b, 1);
    s.on_execution(1, 9, 'S', 100'0200, 100);
    s.after(1, b); s.before(1, b, 9);
    CHECK(s.position() == -100 && s.quotes().quote('S').price == 100'0200, "without skew it keeps joining the best price");
}

// The same random market, with our quotes as real orders in the matching engine.
static void against_engine(uint64_t seed) {
    std::mt19937_64 rng(seed);
    uint64_t ours_filled = 0;
    auto sink = [&](const engine::ExecutionReport& e) {
        if (e.order_id >= 1'000'000'000 || e.contra_order_id >= 1'000'000'000) ours_filled += e.exec_qty;
    };
    auto book = std::make_unique<engine::OrderBook>(0, sink);
    auto send = [&](uint64_t id, char side, uint32_t px, uint32_t q, engine::OrderType t) {
        engine::Order o{};
        o.id = id; o.price = engine::Price(px) * 100; o.qty = q; o.qty_remaining = q; o.type = t;
        o.side = side == 'B' ? engine::Side::Buy : engine::Side::Sell; o.status = engine::OrderStatus::New;
        return book->add_order(o);
    };
    struct H { char side; uint32_t px, qty; };
    std::map<uint64_t, H> live;
    std::map<uint32_t, std::map<uint64_t, uint32_t>> side_book[2];   // price -> order -> qty
    auto sb = [&](char s) -> auto& { return side_book[s == 'S']; };
    auto erase = [&](uint64_t id) {
        const H h = live[id]; auto& lv = sb(h.side)[h.px]; lv.erase(id); if (lv.empty()) sb(h.side).erase(h.px); live.erase(id);
    };
    QuoteSim sim;
    uint64_t next = 1, our_id = 6'000'000'000, bid_id = 0, ask_id = 0, max_ref = 0, bad = 0, fills = 0, aggr = 100'000'000;
    auto drop = [&](char s) {
        uint64_t& id = s == 'B' ? bid_id : ask_id;
        if (id) (void)book->cancel_order(id);
        id = 0; sim.cancel(s);
    };
    auto compare = [&](uint32_t from_sim) {
        bad += ours_filled != from_sim; fills += from_sim > 0; ours_filled = 0;
        if (sim.quote('B').price == 0) bid_id = 0;
        if (sim.quote('S').price == 0) ask_id = 0;
    };
    for (int i = 0; i < 200'000; ++i) {
        const int      roll = int(rng() % 100);
        const char     side = rng() & 1 ? 'B' : 'S';
        const uint32_t q    = 1 + uint32_t(rng() % 150);
        const uint32_t hi_bid = sb('B').empty() ? 0 : sb('B').rbegin()->first;
        const uint32_t lo_ask = sb('S').empty() ? ~0u : sb('S').begin()->first;
        if (roll < 45) {                                  // a new resting order that does not cross history
            const uint32_t px = side == 'B' ? 100'0000 - uint32_t(rng() % 6) * 100 + 200 : 100'0000 + uint32_t(rng() % 6) * 100;
            if (side == 'B' ? px >= lo_ask : px <= hi_bid) continue;
            const char     opp   = side == 'B' ? 'S' : 'B';
            const uint32_t reach = sim.quote(opp).price;
            if (reach != 0 && (side == 'B' ? px >= reach : px <= reach)) {
                (void)send(aggr++, side, px, q, engine::OrderType::IOC);
                compare(sim.on_new_order(side, px, q));
                drop(opp);                                // history rests here, so ours cannot stay
            }
            const uint64_t id = next++;
            if (!send(id, side, px, q, engine::OrderType::Limit)) { ++bad; break; }
            live[id] = {side, px, q}; sb(side)[px][id] = q; max_ref = id;
        } else if (roll < 65 && !live.empty()) {          // cancel
            auto it = live.lower_bound(rng() % next); if (it == live.end()) it = live.begin();
            (void)book->cancel_order(it->first); erase(it->first);
        } else if (roll < 90 && !sb(side).empty()) {      // history trades its first order
            auto  lvl = side == 'B' ? std::prev(sb(side).end()) : sb(side).begin();
            const uint32_t px = lvl->first;
            const uint64_t id = lvl->second.begin()->first;
            const uint32_t n  = std::min(q, live[id].qty);
            (void)send(aggr++, side == 'B' ? 'S' : 'B', px, n, engine::OrderType::IOC);
            compare(sim.on_execution(id, side, px, n));
            live[id].qty -= n; lvl->second[id] = live[id].qty;
            if (live[id].qty == 0) { (void)book->cancel_order(id); erase(id); }
            else (void)book->modify_order(id, live[id].qty);
        } else {                                          // move our quote
            drop(side);
            const uint32_t best = side == 'B' ? hi_bid : lo_ask;
            if (best == 0 || best == ~0u) continue;
            const uint32_t px = side == 'B' ? best - uint32_t(rng() % 3) * 100 : best + uint32_t(rng() % 3) * 100;
            const uint32_t other = sim.quote(side == 'B' ? 'S' : 'B').price;
            if (other != 0 && (side == 'B' ? px >= other : px <= other)) continue;
            const uint64_t id = our_id++;
            if (!send(id, side, px, 100, engine::OrderType::Limit)) { ++bad; break; }
            (side == 'B' ? bid_id : ask_id) = id;
            sim.place(side, px, 100, max_ref);
            bad += ours_filled != 0; ours_filled = 0;
        }
    }
    CHECK(bad == 0, "every fill equals the matching engine's");
    CHECK(fills > 1'500, "and there were plenty of them");
    std::printf("seed %llu: %llu fills compared, %llu differ\n", (unsigned long long)seed, (unsigned long long)fills, (unsigned long long)bad);
}

static void random_accounting() {
    for (int64_t skew : {0, 4}) {
        std::mt19937_64 rng(7);
        MakerConfig c; c.latency_ns = 50'000; c.skew = skew;
        Maker m(c);
        uint64_t now = 0, ref = 1; uint32_t mid = 100'0000;
        for (int i = 0; i < 300'000; ++i) {
            now += rng() % 20'000'000;
            const Bbo b = bbo(mid - 100, mid + 100);
            m.before(now, b, ref);
            const char side = rng() & 1 ? 'B' : 'S';
            if (rng() % 3 == 0) m.on_execution(now, ref + 1, side, side == 'B' ? b.bid_px : b.ask_px, 1 + uint32_t(rng() % 200));
            if (rng() % 10 == 0) mid += rng() & 1 ? 100 : -100;
            m.after(now, bbo(mid - 100, mid + 100));
            ref += 2;
        }
        const auto r = m.finish(now);
        int64_t sum = 0; for (int64_t v : r.per_bucket) sum += v;
        CHECK(r.fills > 1'000, "it traded");
        CHECK(r.pnl == r.spread + r.adverse + r.carry, "the three parts add up to the P&L exactly");
        CHECK(sum == r.pnl, "so do the half hours");
        CHECK(r.max_position <= c.limit, "the limit held");
    }
}

int main() {
    fill_rules();
    worked_day();
    slow_quote_is_hit();
    window_starts_at_the_fill();
    refused_replacement();
    skew_and_limit();
    for (uint64_t seed : {1, 2, 3}) against_engine(seed);
    random_accounting();
    std::printf("%d passed, %d failed\n", hft::test::passes(), hft::test::failures());
    return hft::test::failures() ? 1 : 0;
}

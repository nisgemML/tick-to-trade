// Checks MatchReplayer against a small, separate model of an exchange: a map
// of price to FIFO queue. The model decides which resting order each incoming
// order hits and emits ITCH-style events. Our engine must then pick the same
// orders. The model shares no code with the engine.
#include "hft/check.hpp"
#include "hft/itch50_match_replay.hpp"
#include <algorithm>
#include <cstdio>
#include <deque>
#include <map>
#include <random>

using hft::itch50::MatchReplayer;

namespace {
struct Exchange {
    struct O { uint64_t ref; uint32_t qty; };
    std::map<uint32_t, std::deque<O>> bids, asks;
    std::map<uint64_t, std::pair<char, uint32_t>> where;
    MatchReplayer* out = nullptr;
    uint64_t next_ref = 1, executions = 0;
    bool lifo = false;   // broken on purpose: newest order trades first

    auto& book(char s) { return s == 'B' ? bids : asks; }
    void rest(char s, uint32_t px, uint32_t q) {
        const uint64_t r = next_ref++;
        book(s)[px].push_back({r, q});
        where[r] = {s, px};
        out->add(r, s, px, q);
    }
    // An incoming order on side s: trade against the other side, rest the rest.
    void order(char s, uint32_t px, uint32_t q) {
        auto& opp = book(s == 'B' ? 'S' : 'B');
        while (q > 0 && !opp.empty()) {
            auto lvl = (s == 'B') ? opp.begin() : std::prev(opp.end());
            if (s == 'B' ? lvl->first > px : lvl->first < px) break;
            auto& queue = lvl->second;
            O& o = lifo ? queue.back() : queue.front();
            const uint32_t n = std::min(q, o.qty);
            out->execute(o.ref, n, false);
            ++executions;
            q -= n;
            o.qty -= n;
            if (o.qty == 0) { where.erase(o.ref); if (lifo) queue.pop_back(); else queue.pop_front(); }
            if (queue.empty()) opp.erase(lvl);
        }
        if (q > 0) rest(s, px, q);
    }
    O* find(uint64_t r) {
        auto it = where.find(r);
        if (it == where.end()) return nullptr;
        for (auto& o : book(it->second.first)[it->second.second]) if (o.ref == r) return &o;
        return nullptr;
    }
    void erase(uint64_t r) {
        const auto [s, px] = where.at(r);
        auto& q = book(s)[px];
        q.erase(std::find_if(q.begin(), q.end(), [&](const O& o) { return o.ref == r; }));
        if (q.empty()) book(s).erase(px);
        where.erase(r);
    }
};

void drive(Exchange& ex, int events, unsigned seed) {
    std::mt19937_64 rng(seed);
    for (int i = 0; i < events; ++i) {
        const uint64_t dice = rng() % 100;
        // Refs are handed out in order, so recent ones are likely to be live.
        const uint64_t r = ex.next_ref > 1 ? ex.next_ref - 1 - rng() % std::min<uint64_t>(ex.next_ref - 1, 200) : 0;
        if (dice < 55) {
            const char s = (rng() & 1) ? 'B' : 'S';
            const int  off = int(rng() % 21) - 7;   // sometimes crosses
            ex.order(s, uint32_t(1'000'000 + (s == 'B' ? -off : off) * 100), 1 + uint32_t(rng() % 300));
        } else if (auto* o = ex.find(r)) {
            if (dice < 70 && o->qty > 1) {              // partial cancel keeps priority
                const uint32_t n = 1 + uint32_t(rng() % (o->qty - 1));
                o->qty -= n;
                ex.out->cancel(r, n);
            } else if (dice < 88) {
                ex.erase(r);
                ex.out->remove(r);
            } else {                                    // replace loses priority
                const auto [s, px] = ex.where.at(r);
                const uint32_t q = 1 + uint32_t(rng() % 300);
                ex.erase(r);
                const uint64_t n = ex.next_ref++;
                ex.book(s)[px].push_back({n, q});
                ex.where[n] = {s, px};
                ex.out->replace(r, n, q, px);
            }
        }
    }
}
} // namespace

int main() {
    for (unsigned seed = 1; seed <= 5; ++seed) {
        MatchReplayer rp;
        rp.begin();
        Exchange ex;
        ex.out = &rp;
        drive(ex, 200'000, seed);
        const auto& s = rp.stats();
        std::size_t compared = 0;
        const std::size_t bad = rp.mismatched_levels(&compared);
        if (seed == 1)
            std::printf("  executions=%llu agreed=%llu levels compared=%zu\n",
                        (unsigned long long)s.executions, (unsigned long long)s.agreed, compared);
        CHECK(s.executions == ex.executions && s.executions > 10'000, "every execution was replayed");
        CHECK(s.agreed == s.executions, "engine picks the same order as the model every time");
        CHECK(s.unexpected == 0 && s.rejected_adds == 0 && s.unknown_ref == 0, "nothing else happened");
        CHECK(bad == 0 && compared > 0, "final books are identical");
        CHECK(s.lowest_ref == s.executions && s.late_adds == 0, "arrival order and order number agree here");
    }
    {   // Joining mid-stream from a snapshot must not change the answer.
        MatchReplayer rp;
        Exchange ex;
        ex.out = &rp;
        drive(ex, 50'000, 9);
        CHECK(rp.stats().executions == 0, "nothing is checked before begin()");
        rp.begin();
        drive(ex, 50'000, 10);
        CHECK(rp.stats().executions > 1'000 && rp.stats().agreed == rp.stats().executions, "agrees after a snapshot start");
        CHECK(rp.mismatched_levels() == 0, "books identical after a snapshot start");
    }
    {   // An order taken off the book and shown again later under its old number,
        // which the exchange still ranks first. Our engine puts it last. The tool
        // must report the disagreement and the evidence for the reason.
        MatchReplayer rp;
        rp.begin();
        rp.set_time(1); rp.add(10, 'S', 1'000'000, 100);
        rp.set_time(2); rp.remove(10);
        rp.set_time(3); rp.add(20, 'S', 1'000'000, 100);
        rp.set_time(4); rp.add(10, 'S', 1'000'000, 100);
        rp.set_time(5); rp.execute(10, 100, false);
        const auto& s = rp.stats();
        CHECK(s.not_first == 1 && s.agreed == 0, "reported as not first in our queue");
        CHECK(s.lowest_ref == 1 && s.late_adds == 1, "but it has the lowest order number");
        CHECK(rp.disagreements().size() == 1 && rp.disagreements()[0].traded_info.first_seen == 1 &&
              rp.disagreements()[0].traded_info.removed_at == 2, "with its earlier history");
        CHECK(rp.mismatched_levels() == 0, "books still aligned");
    }
    {   // The check must be able to fail: an exchange without time priority.
        MatchReplayer rp;
        rp.begin();
        Exchange ex;
        ex.out = &rp;
        ex.lifo = true;
        drive(ex, 50'000, 3);
        CHECK(rp.stats().not_first > 100, "an exchange with different priority is reported as disagreeing");
        CHECK(rp.mismatched_levels() == 0, "and the books stay aligned anyway");
    }
    TEST_EXIT();
}

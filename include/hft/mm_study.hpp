#pragma once
// A market maker replayed against one real NASDAQ day, in feed time.
//
// Question: does a passive maker keep the spread it earns, or lose it to
// traders who know more? docs/mm-study.md has the rules and the predictions
// written down before the first run.
//
// Fills come from NASDAQ's own executions. When NASDAQ traded an order that
// joined the queue after ours, or one at a worse price, that trade would have
// reached us first. "After" means a higher order number, because that is how
// NASDAQ ranks its queue (BENCHMARK_RESULTS.md: 213,331 of 213,331 executions).
//
// Everything runs on one thread in the order of the feed, so a run gives the
// same answer every time. All money is integer: prices are ITCH units (1/10,000
// dollar), mids are doubled so that half a tick stays whole.
//
// What this cannot show: history does not react to us. A trade that fills us
// also fills the order it really filled. See LIMITATIONS.md.
#include "hft/itch50.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <vector>

namespace hft::study {

// Our one order on one side of the book.
struct Quote {
    uint32_t price = 0;     // 0 = no order
    uint32_t qty   = 0;
    uint64_t ref   = 0;     // highest order number on the book when we joined
    void clear() { *this = Quote{}; }
};

// Which historical events would have filled our resting quotes.
class QuoteSim {
public:
    void place(char side, uint32_t price, uint32_t qty, uint64_t ref) { at(side) = {price, qty, ref}; }
    void cancel(char side) { at(side).clear(); }
    [[nodiscard]] const Quote& quote(char side) const { return side == 'B' ? bid_ : ask_; }

    // NASDAQ traded `shares` of a resting order. Returns how much of it we get.
    uint32_t on_execution(uint64_t ref, char side, uint32_t price, uint32_t shares) {
        const Quote& q = at(side);
        if (q.price == 0) return 0;
        const bool better = side == 'B' ? q.price > price : q.price < price;
        const bool ahead  = q.price == price && q.ref < ref;
        return better || ahead ? take(side, shares) : 0;
    }
    // A new resting order on `side`. If its price reaches our quote on the other
    // side, it would have traded with us before resting.
    uint32_t on_new_order(char side, uint32_t price, uint32_t shares) {
        const char   ours = side == 'B' ? 'S' : 'B';
        const Quote& q    = at(ours);
        if (q.price == 0) return 0;
        const bool reaches = side == 'B' ? price >= q.price : price <= q.price;
        return reaches ? take(ours, shares) : 0;
    }

private:
    Quote&       at(char side)       { return side == 'B' ? bid_ : ask_; }
    uint32_t take(char side, uint32_t shares) {
        Quote& q = at(side);
        const uint32_t n = std::min(q.qty, shares);
        q.qty -= n;
        if (q.qty == 0) q.clear();
        return n;
    }
    Quote bid_, ask_;
};

struct MakerConfig {
    uint64_t latency_ns = 10'000;   // from an event to our reaction reaching the book
    uint32_t size       = 100;      // shares per quote
    int64_t  limit      = 1'000;    // hard cap on |position|
    int64_t  skew       = 0;        // 0 = always join the best price; see target()
    uint32_t tick       = 100;      // one cent
};

inline constexpr std::array<uint64_t, 5> kHorizons = {
    10'000'000ULL, 100'000'000ULL, 1'000'000'000ULL, 10'000'000'000ULL, 60'000'000'000ULL};
inline constexpr std::size_t kMain    = 2;                      // 1 s: the horizon in the P&L split
inline constexpr uint64_t    kBucket  = 1'800'000'000'000ULL;   // 30 minutes

struct MakerResult {
    // Money is in 1/20,000 dollar (half an ITCH price unit).
    int64_t  pnl = 0;        // cash + position x final mid
    int64_t  spread = 0;     // filled this much better than the mid
    int64_t  adverse = 0;    // mid moved against (-) or for (+) us within 1 s
    int64_t  carry = 0;      // mid moves after that 1 s, until the end
    std::array<int64_t, kHorizons.size()> markout{};
    uint64_t fills = 0, shares = 0, quotes = 0, rejected = 0, crossed_fills = 0;
    int64_t  position = 0, max_position = 0;
    std::vector<int64_t> per_bucket;    // P&L of each 30 minutes
};
inline double dollars(int64_t v) { return double(v) / 20'000.0; }

class Maker {
public:
    explicit Maker(MakerConfig cfg) : cfg_(cfg) {}

    // Call order for every feed message: before(), then on_execution() or
    // on_new_order(), then after() once the historical book has been updated.
    void before(uint64_t now, const itch50::Bbo& book, uint64_t max_ref) {
        roll(now);
        while (!flight_.empty() && flight_.front().at <= now) {
            arrive(flight_.front(), book, max_ref);
            flight_.pop_front();
        }
    }
    void on_execution(uint64_t now, uint64_t ref, char side, uint32_t price, uint32_t shares) {
        const uint32_t our_price = sim_.quote(side).price;
        fill(now, side, our_price, sim_.on_execution(ref, side, price, shares));
    }
    void on_new_order(uint64_t now, char side, uint32_t price, uint32_t shares) {
        const char     ours      = side == 'B' ? 'S' : 'B';
        const uint32_t our_price = sim_.quote(ours).price;
        const uint32_t n         = sim_.on_new_order(side, price, shares);
        r_.crossed_fills += n > 0;
        fill(now, ours, our_price, n);
    }
    void after(uint64_t now, const itch50::Bbo& book) {
        if (book.bid_px == 0 || book.ask_px == 0 || book.bid_px >= book.ask_px) return;
        mid2_ = int64_t(book.bid_px) + int64_t(book.ask_px);
        if (bucket_end_ == 0) bucket_end_ = now + kBucket;
        for (char side : {'B', 'S'}) {
            uint32_t& sent = side == 'B' ? sent_bid_ : sent_ask_;
            const uint32_t want = target(side, book);
            if (want == sent) continue;
            flight_.push_back({now + cfg_.latency_ns, side, want});
            sent = want;
            ++r_.quotes;
        }
    }
    MakerResult finish(uint64_t now) {
        roll(now);
        for (Fill& f : fills_)
            for (std::size_t h = 0; h < kHorizons.size(); ++h)
                if (!f.done[h]) settle(f, h);       // window ended first: use the last mid
        r_.pnl = equity();
        for (const Fill& f : fills_) r_.carry += f.qty * (mid2_ - f.mid_main);
        r_.adverse  = r_.markout[kMain];
        r_.position = position_;
        r_.per_bucket.push_back(r_.pnl - bucket_start_);
        return r_;
    }
    [[nodiscard]] const QuoteSim& quotes() const { return sim_; }
    [[nodiscard]] int64_t position() const { return position_; }

private:
    struct Action { uint64_t at; char side; uint32_t price; };
    struct Fill { uint64_t at; int64_t qty, mid; int64_t mid_main = 0; std::array<bool, kHorizons.size()> done{}; };

    [[nodiscard]] int64_t equity() const { return cash_ + position_ * mid2_; }

    // The price we want on one side: the best price, never better. With skew,
    // the side that would grow our position backs off by up to skew x spread
    // as the position nears the limit. 0 = no quote.
    [[nodiscard]] uint32_t target(char side, const itch50::Bbo& b) const {
        const int64_t toward = side == 'B' ? position_ : -position_;   // > 0: a fill adds to it
        if (toward >= cfg_.limit) return 0;
        const uint32_t best = side == 'B' ? b.bid_px : b.ask_px;
        if (cfg_.skew == 0 || toward <= 0) return best;
        const int64_t spread = int64_t(b.ask_px) - int64_t(b.bid_px);
        const int64_t shift2 = 2 * cfg_.skew * spread * toward / cfg_.limit;
        const int64_t tick   = cfg_.tick;
        if (side == 'B') {
            const int64_t px = (mid2_ - shift2) / 2 / tick * tick;
            return px <= 0 ? 0 : uint32_t(std::min<int64_t>(px, best));
        }
        const int64_t px = ((mid2_ + shift2 + 1) / 2 + tick - 1) / tick * tick;
        return uint32_t(std::max<int64_t>(px, best));
    }
    void arrive(const Action& a, const itch50::Bbo& b, uint64_t max_ref) {
        sim_.cancel(a.side);
        if (a.price == 0) return;
        const bool    crosses = a.side == 'B' ? (b.ask_px != 0 && a.price >= b.ask_px)
                                              : (b.bid_px != 0 && a.price <= b.bid_px);
        const int64_t room    = a.side == 'B' ? cfg_.limit - position_ : cfg_.limit + position_;
        const int64_t qty     = std::min<int64_t>(cfg_.size, room);
        if (crosses || qty <= 0) {              // post-only: refused, so quote again
            r_.rejected += crosses;
            (a.side == 'B' ? sent_bid_ : sent_ask_) = 0;
            return;
        }
        sim_.place(a.side, a.price, uint32_t(qty), max_ref);
    }
    void fill(uint64_t now, char side, uint32_t price, uint32_t n) {
        if (n == 0) return;
        const int64_t q = side == 'B' ? int64_t(n) : -int64_t(n);
        cash_     -= q * 2 * int64_t(price);
        position_ += q;
        r_.spread += q * (mid2_ - 2 * int64_t(price));
        ++r_.fills;
        r_.shares += n;
        r_.max_position = std::max<int64_t>(r_.max_position, std::abs(position_));
        fills_.push_back({now, q, mid2_, 0, {}});
        if (sim_.quote(side).price == 0) (side == 'B' ? sent_bid_ : sent_ask_) = 0;   // gone: quote again
    }
    // Time moves to `now`; the mid that held until now settles what fell due.
    void roll(uint64_t now) {
        for (std::size_t h = 0; h < kHorizons.size(); ++h)
            while (next_[h] < fills_.size() && fills_[next_[h]].at + kHorizons[h] <= now) settle(fills_[next_[h]++], h);
        while (bucket_end_ != 0 && bucket_end_ <= now) {
            r_.per_bucket.push_back(equity() - bucket_start_);
            bucket_start_ = equity();
            bucket_end_ += kBucket;
        }
    }
    void settle(Fill& f, std::size_t h) {
        f.done[h] = true;
        if (h == kMain) f.mid_main = mid2_;
        r_.markout[h] += f.qty * (mid2_ - f.mid);
    }

    MakerConfig        cfg_;
    QuoteSim           sim_;
    std::deque<Action> flight_;
    std::vector<Fill>  fills_;
    std::array<std::size_t, kHorizons.size()> next_{};
    MakerResult        r_;
    int64_t            cash_ = 0, position_ = 0, mid2_ = 0, bucket_start_ = 0;
    uint64_t           bucket_end_ = 0;
    uint32_t           sent_bid_ = 0, sent_ask_ = 0;   // price last asked for on each side
};

} // namespace hft::study

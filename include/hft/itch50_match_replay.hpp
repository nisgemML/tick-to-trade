#pragma once
// Replays NASDAQ executions as real incoming orders, to test MATCHING against
// what NASDAQ's own matching engine did.
//
// replay_itch50 turns executions ('E') into quantity reductions, so it checks
// book maintenance but never makes the engine match anything. Here an 'E'
// becomes an immediate-or-cancel order on the opposite side, at the resting
// order's price and for the executed quantity. The engine then has to choose
// which resting order trades, and ITCH says which one NASDAQ chose. Agreement
// is evidence that price-time priority is implemented correctly.
//
// Not replayed as orders:
//   'C'  executed at a different price than displayed (for example in a
//        cross). Continuous matching could not reproduce it.
//   any 'E' where NASDAQ's order is not the front of our queue. It is counted
//        as a disagreement, then applied as a reduction, so one disagreement
//        does not corrupt everything after it.

#include "core/order_book.hpp"
#include "hft/itch50.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hft::itch50 {

// Ids for the incoming orders. ITCH references are small day-unique integers,
// and StrategyPipeline's quotes start at 2^62.
inline constexpr engine::OrderId kFirstAggressorId = engine::OrderId{1} << 61;

// The order that must have arrived to cause this execution.
[[nodiscard]] inline engine::MarketDataMsg aggressor_for(engine::OrderId id, engine::SymbolId sym,
                                                         char resting_side, uint32_t price, uint32_t shares) {
    engine::MarketDataMsg m{};
    m.order_id   = id;
    m.symbol     = sym;
    m.side       = (resting_side == 'B') ? engine::Side::Sell : engine::Side::Buy;
    m.price      = engine::Price(price) * 100;
    m.qty        = shares;
    m.msg_type   = engine::MarketDataMsg::Type::NewOrder;
    m.order_type = engine::OrderType::IOC;
    return m;
}

struct MatchStats {
    uint64_t executions      = 0;   // 'E' messages for the symbol
    uint64_t agreed          = 0;   // engine traded the same order, price and quantity
    uint64_t not_best_price  = 0;   // NASDAQ traded a price that is not our best
    uint64_t not_first       = 0;   // right price, but another order is ahead in our queue
    uint64_t wrong_fill      = 0;   // front order was right, the engine's fill was not
    uint64_t other_price     = 0;   // 'C' messages, not checked
    uint64_t unexpected      = 0;   // trades caused by an add: the book was crossed
    uint64_t unknown_ref     = 0;
    uint64_t rejected_adds   = 0;   // capacity: results after this are not meaningful
    uint64_t first_reject_ns = 0;
    uint64_t lowest_ref      = 0;   // NASDAQ traded the lowest order number resting at that price
    uint64_t late_adds       = 0;   // orders displayed after an order with a higher number
    // Largest reference book seen, to compare with the engine's fixed limits.
    std::size_t peak_bid_levels = 0, peak_ask_levels = 0, peak_orders = 0;
};

// An order's history, kept so a disagreement can be explained.
struct OrderInfo {
    char     side   = 0;
    uint32_t price  = 0;
    uint64_t since  = 0;     // when it joined the queue at this price
    char     origin = 0;     // 'A', 'F' (attributed) or 'U' (replacement)
    uint64_t prev   = 0;     // for 'U': the order it replaced
    uint32_t prev_price = 0, prev_qty = 0, qty = 0;
    uint64_t first_seen = 0;   // first time this order number was ever displayed
    uint64_t removed_at = 0;   // if it was displayed before: when it was last taken off
    uint32_t removed_price = 0;
};

// One execution where NASDAQ traded an order that was not first in our queue.
struct Disagreement {
    uint64_t  time = 0, traded = 0, ahead = 0;
    uint32_t  shares = 0, ahead_qty = 0;
    bool      same_order = false;   // right order, but we hold fewer shares than traded
    OrderInfo traded_info{}, ahead_info{};
};

class MatchReplayer {
public:
    explicit MatchReplayer(engine::SymbolId sym = 1)
        : sym_(sym), tr_(sym), sink_{&fills_},
          book_(std::make_unique<engine::OrderBook>(sym, engine::OrderBook::MatchCallback(sink_))) {}
    MatchReplayer(const MatchReplayer&)            = delete;
    MatchReplayer& operator=(const MatchReplayer&) = delete;

    // Until begin(), messages only update the reference book, so a replay can
    // skip the pre-open period, when the displayed book may be crossed.
    void begin() {
        if (live_) return;
        live_ = true;
        for (const auto& m : tr_.snapshot()) apply(m);
    }

    void set_time(uint64_t ns) { now_ = ns; }

    void add(uint64_t ref, char side, uint32_t price, uint32_t shares, char origin = 'A') {
        ref_.add(ref, side, price, shares);
        OrderInfo in{side, price, now_, origin, 0, 0, 0, shares};
        if (auto g = gone_.find(ref); g != gone_.end()) {
            in.first_seen = g->second.first_seen; in.removed_at = g->second.removed_at;
            in.removed_price = g->second.price;
        } else in.first_seen = now_;
        info_[ref] = in;
        queue_[{side, price}].insert(ref);
        if (ref < max_ref_) { ++stats_.late_adds; ++late_at_[now_]; }
        max_ref_ = std::max(max_ref_, ref);
        track_peak();
        send(tr_.on_add(ref, side, price, shares));
    }
    void execute(uint64_t ref, uint32_t shares, bool other_price) {
        ref_.reduce(ref, shares);
        const auto out = tr_.on_reduce(ref, shares, true);
        const auto it  = info_.find(ref);
        if (it == info_.end()) { ++stats_.unknown_ref; return; }
        const auto& q = queue_[{it->second.side, it->second.price}];
        const bool lowest = !q.empty() && *q.begin() == ref;
        const bool done   = out.n == 1 && out.msgs[0].msg_type == engine::MarketDataMsg::Type::CancelOrder;
        if (live_ && !other_price && lowest) ++stats_.lowest_ref;
        check(ref, shares, other_price, out, it->second);
        if (done) leave(ref);
    }
    void cancel(uint64_t ref, uint32_t shares) {
        ref_.reduce(ref, shares);
        const auto out = tr_.on_reduce(ref, shares, false);
        send(out);
        if (out.n == 1 && out.msgs[0].msg_type == engine::MarketDataMsg::Type::CancelOrder) leave(ref);
    }
    void remove(uint64_t ref) { ref_.remove(ref); send(tr_.on_delete(ref)); leave(ref); }
    void replace(uint64_t orig, uint64_t nref, uint32_t shares, uint32_t price) {
        const auto it = info_.find(orig);
        if (it == info_.end()) { ++stats_.unknown_ref; return; }
        const OrderInfo old = it->second;
        leave(orig);
        info_[nref] = {old.side, price, now_, 'U', orig, old.price, old.qty, shares, now_, 0, 0};
        queue_[{old.side, price}].insert(nref);
        max_ref_ = std::max(max_ref_, nref);
        ref_.replace(orig, nref, shares, price);
        send(tr_.on_replace(orig, nref, shares, price));
        track_peak();
    }

private:
    void check(uint64_t ref, uint32_t shares, bool other_price, const Translator::Out& out, const OrderInfo& info) {
        if (!live_) return;
        if (other_price) { ++stats_.other_price; send(out); return; }
        ++stats_.executions;

        const char side = info.side;
        const uint32_t price = info.price;
        const auto front = book_->front_order(side == 'B' ? engine::Side::Buy : engine::Side::Sell);
        const engine::Price px = engine::Price(price) * 100;
        if (front.price != px)                          { ++stats_.not_best_price; send(out); return; }
        if (front.id != ref || front.qty < shares)      {
            ++stats_.not_first;
            note(ref, shares, front);
            send(out);
            return;
        }

        fills_.clear();
        apply(aggressor_for(next_id_++, sym_, side, price, shares));
        if (fills_.size() == 1 && fills_[0].contra_order_id == ref &&
            fills_[0].exec_price == px && fills_[0].exec_qty == shares) ++stats_.agreed;
        else ++stats_.wrong_fill;
        fills_.clear();
    }

public:
    // Price levels (price, quantity, order count) that differ from the
    // reference book. 0 means the two books are identical.
    [[nodiscard]] std::size_t mismatched_levels(std::size_t* compared = nullptr) const {
        std::vector<engine::PriceLevel> lv(engine::OrderBook::kMaxLevels);
        std::size_t bad = 0, total = 0;
        for (const char side : {'B', 'S'}) {
            const std::size_t n = side == 'B' ? book_->bid_depth(lv) : book_->ask_depth(lv);
            const auto want = ref_.depth(side);
            const std::size_t m = std::max(n, want.size());
            total += m;
            for (std::size_t i = 0; i < m; ++i)
                if (i >= n || i >= want.size() || lv[i].price != engine::Price(want[i].price) * 100 ||
                    lv[i].total_qty != want[i].qty || lv[i].order_count != want[i].orders) ++bad;
        }
        if (compared) *compared = total;
        return bad;
    }

    [[nodiscard]] const MatchStats& stats() const { return stats_; }
    [[nodiscard]] const RefBook&    reference() const { return ref_; }
    [[nodiscard]] bool              live() const { return live_; }
    [[nodiscard]] const std::vector<Disagreement>& disagreements() const { return notes_; }
    // How many late_adds arrived at each instant.
    [[nodiscard]] const std::map<uint64_t, uint64_t>& late_add_times() const { return late_at_; }

private:
    // Take an order off the book-keeping, remembering when and where it was.
    void leave(uint64_t ref) {
        const auto it = info_.find(ref);
        if (it == info_.end()) return;
        const auto q = queue_.find({it->second.side, it->second.price});
        if (q != queue_.end()) { q->second.erase(ref); if (q->second.empty()) queue_.erase(q); }
        it->second.removed_at = now_;
        gone_[ref] = it->second;
        info_.erase(it);
    }
    void track_peak() {
        const Bbo b = ref_.bbo();
        stats_.peak_bid_levels = std::max(stats_.peak_bid_levels, b.bid_levels);
        stats_.peak_ask_levels = std::max(stats_.peak_ask_levels, b.ask_levels);
        stats_.peak_orders     = std::max(stats_.peak_orders, b.orders);
    }
    void note(uint64_t ref, uint32_t shares, const engine::OrderBook::FrontOrder& front) {
        Disagreement d;
        d.time = now_; d.traded = ref; d.ahead = front.id;
        d.shares = shares; d.ahead_qty = front.qty;
        d.same_order = front.id == ref;
        d.traded_info = info_[ref];
        if (auto f = info_.find(front.id); f != info_.end()) d.ahead_info = f->second;
        notes_.push_back(d);
    }
    struct Sink {
        std::vector<engine::ExecutionReport>* out;
        void operator()(const engine::ExecutionReport& r) const { out->push_back(r); }
    };

    void send(const Translator::Out& out) {
        if (!live_) return;
        for (int i = 0; i < out.n; ++i) apply(out.msgs[i]);
    }
    void apply(const engine::MarketDataMsg& m) {
        using T = engine::MarketDataMsg::Type;
        if (m.msg_type == T::CancelOrder) { book_->cancel_order(m.order_id); return; }
        if (m.msg_type == T::ModifyOrder) { book_->modify_order(m.order_id, m.qty); return; }
        engine::Order o{};
        o.id = m.order_id; o.price = m.price; o.qty = o.qty_remaining = m.qty;
        o.symbol = m.symbol; o.side = m.side; o.type = m.order_type;
        const std::size_t before = fills_.size();
        if (!book_->add_order(o)) {
            if (stats_.rejected_adds++ == 0) stats_.first_reject_ns = now_;
        }
        if (m.order_type == engine::OrderType::Limit) {
            stats_.unexpected += fills_.size() - before;
            fills_.resize(before);
        }
    }

    engine::SymbolId sym_;
    Translator       tr_;
    RefBook          ref_;
    std::unordered_map<uint64_t, OrderInfo> info_;
    std::unordered_map<uint64_t, OrderInfo> gone_;      // no longer displayed
    std::map<std::pair<char, uint32_t>, std::set<uint64_t>> queue_;   // resting order numbers per price
    std::map<uint64_t, uint64_t>         late_at_;
    uint64_t                             max_ref_ = 0;
    std::vector<Disagreement>            notes_;
    uint64_t                             now_ = 0;
    std::vector<engine::ExecutionReport> fills_;
    Sink             sink_;
    std::unique_ptr<engine::OrderBook>   book_;
    engine::OrderId  next_id_ = kFirstAggressorId;
    MatchStats       stats_{};
    bool             live_ = false;
};

// Reads a real ITCH 5.0 file ([2-byte length][message]...) and calls
// on_event(type, body, length, header) for one symbol's order messages.
// Returns messages read, or -1 if the symbol never appeared.
template <typename F>
int64_t for_each_order_message(std::FILE* f, const std::string& symbol, uint64_t max_msgs, F&& on_event) {
    std::vector<uint8_t> buf(65536);
    int64_t  locate = -1;
    uint64_t read   = 0;
    uint8_t  lb[2];
    while ((max_msgs == 0 || read < max_msgs) && std::fread(lb, 1, 2, f) == 2) {
        const uint16_t len = be16(lb);
        if (len == 0) continue;
        if (std::fread(buf.data(), 1, len, f) != len) break;
        ++read;
        Header h;
        if (!parse_header(buf.data(), len, h)) continue;
        if (h.type == 'R') {
            StockDirectory d;
            if (StockDirectory::parse(buf.data(), len, d) && trim_symbol(d.stock) == symbol) locate = h.locate;
            continue;
        }
        if (locate >= 0 && h.locate == locate && std::strchr("AFECXDU", h.type)) on_event(h, buf.data(), len);
    }
    return locate < 0 ? -1 : int64_t(read);
}

} // namespace hft::itch50

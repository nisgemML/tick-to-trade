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

#include <cstdint>
#include <memory>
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

    void add(uint64_t ref, char side, uint32_t price, uint32_t shares) {
        ref_.add(ref, side, price, shares);
        info_[ref] = {side, price};
        send(tr_.on_add(ref, side, price, shares));
    }
    void execute(uint64_t ref, uint32_t shares, bool other_price) {
        ref_.reduce(ref, shares);
        const auto out = tr_.on_reduce(ref, shares, true);
        const auto it  = info_.find(ref);
        if (it == info_.end()) { ++stats_.unknown_ref; return; }
        if (!live_) return;
        if (other_price) { ++stats_.other_price; send(out); return; }
        ++stats_.executions;

        const auto [side, price] = it->second;
        const auto front = book_->front_order(side == 'B' ? engine::Side::Buy : engine::Side::Sell);
        const engine::Price px = engine::Price(price) * 100;
        if (front.price != px)                          { ++stats_.not_best_price; send(out); return; }
        if (front.id != ref || front.qty < shares)      { ++stats_.not_first;      send(out); return; }

        fills_.clear();
        apply(aggressor_for(next_id_++, sym_, side, price, shares));
        if (fills_.size() == 1 && fills_[0].contra_order_id == ref &&
            fills_[0].exec_price == px && fills_[0].exec_qty == shares) ++stats_.agreed;
        else ++stats_.wrong_fill;
        fills_.clear();
    }
    void cancel(uint64_t ref, uint32_t shares) { ref_.reduce(ref, shares); send(tr_.on_reduce(ref, shares, false)); }
    void remove(uint64_t ref)                  { ref_.remove(ref); send(tr_.on_delete(ref)); info_.erase(ref); }
    void replace(uint64_t orig, uint64_t nref, uint32_t shares, uint32_t price) {
        const auto it = info_.find(orig);
        if (it == info_.end()) { ++stats_.unknown_ref; return; }
        const char side = it->second.side;
        info_.erase(it);
        info_[nref] = {side, price};
        ref_.replace(orig, nref, shares, price);
        send(tr_.on_replace(orig, nref, shares, price));
    }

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

private:
    struct Info { char side; uint32_t price; };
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
        if (!book_->add_order(o)) ++stats_.rejected_adds;
        if (m.order_type == engine::OrderType::Limit) {
            stats_.unexpected += fills_.size() - before;
            fills_.resize(before);
        }
    }

    engine::SymbolId sym_;
    Translator       tr_;
    RefBook          ref_;
    std::unordered_map<uint64_t, Info>   info_;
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

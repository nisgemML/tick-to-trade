#pragma once
// Pre-trade risk: every new order passes through here before it is sent.
//
// It is a second opinion. It shares no state with the strategy, keeps its own
// position and open orders, and so still works when the strategy is wrong.
//
// Rules:
// - Cancels are never checked. Nothing may stop us from getting out.
// - The position check assumes every open order fills completely.
// - Integers only. Products use 128 bits, so no input can overflow a limit.
// - No allocation, locks or system calls. The caller passes the time in.
// - A kill is final. Only a new gate, so a restart, can trade again.
// - When our books cannot be right, kill: a fill on an order we do not have, or
//   for more than it had left.
//
// One thread owns the gate. kill() and killed() may be called from any thread.

#include "core/types.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace hft {

enum class RiskResult : uint8_t {
    Ok, Killed, BadOrder, OrderQty, OrderNotional, NoReference, PriceCollar,
    Position, OrderRate, OpenOrders, kCount
};

enum class KillReason : uint8_t { None, Manual, MaxLoss, UnknownFill, Overfill, PositionMismatch };

[[nodiscard]] constexpr const char* to_string(RiskResult r) noexcept {
    constexpr const char* names[] = {"ok", "killed", "bad order", "order quantity", "order notional",
                                     "no reference price", "price collar", "position", "order rate",
                                     "open orders"};
    return r < RiskResult::kCount ? names[std::size_t(r)] : "?";
}

[[nodiscard]] constexpr const char* to_string(KillReason r) noexcept {
    constexpr const char* names[] = {"none", "manual", "max loss", "fill on unknown order", "overfill",
                                     "position mismatch"};
    return r <= KillReason::PositionMismatch ? names[std::size_t(r)] : "?";
}

inline constexpr int64_t kNoLimit = std::numeric_limits<int64_t>::max();

// Prices and money are fixed point, like engine::Price: dollars * 10^6.
struct RiskLimits {
    int64_t  max_order_qty      = 1'000;
    int64_t  max_order_notional = engine::to_price(1'000'000.0);
    int64_t  max_price_move_bps = 500;        // from the reference price, either way
    int64_t  max_position       = 1'000;      // either way, counting open orders
    int64_t  max_loss           = kNoLimit;   // realized and unrealized; kills
    uint32_t max_orders         = 0;          // new orders per window...
    uint64_t window_ns          = 0;          // ...0 means no rate limit
};

class RiskGate {
public:
    static constexpr std::size_t kMaxOpen = 16;     // open orders
    static constexpr std::size_t kMaxRate = 1024;   // largest max_orders

    // Without a reference price every order is refused.
    explicit RiskGate(const RiskLimits& limits, engine::Price reference = 0)
        : lim_(limits), reference_(reference) {
        if (lim_.max_orders > kMaxRate) lim_.max_orders = uint32_t(kMaxRate);   // stricter, never looser
    }

    // Checks a new order. On Ok it is recorded as open, so send it.
    [[nodiscard]] RiskResult admit(engine::OrderId id, engine::Side side, engine::Price price,
                                   engine::Qty qty, uint64_t now_ns) noexcept {
        const RiskResult r = check(id, side, price, qty, now_ns);
        ++counts_[std::size_t(r)];
        if (r != RiskResult::Ok) return r;
        for (Open& o : open_) {
            if (o.left != 0) continue;
            o = {id, int64_t(qty), side};
            break;
        }
        (side == engine::Side::Buy ? open_buy_ : open_sell_) += qty;
        if (lim_.window_ns != 0 && lim_.max_orders != 0) {
            sent_at_[next_sent_] = now_ns;
            next_sent_ = (next_sent_ + 1) % lim_.max_orders;
            if (sent_ < lim_.max_orders) ++sent_;
        }
        return r;
    }

    // One of our orders traded. Call it for our own orders only.
    void on_fill(engine::OrderId id, engine::Price price, engine::Qty qty) noexcept {
        Open* o = find(id);
        if (o == nullptr) { kill(KillReason::UnknownFill); return; }
        int64_t q = qty;
        if (q > o->left) { kill(KillReason::Overfill); q = o->left; }
        o->left -= q;
        const bool buy = o->side == engine::Side::Buy;
        (buy ? open_buy_ : open_sell_) -= q;
        position_ += buy ? q : -q;
        cash_     -= Wide(buy ? q : -q) * price;
        check_loss();
    }

    // The order can no longer fill: its cancel is done and every earlier fill
    // has been passed to on_fill.
    void on_closed(engine::OrderId id) noexcept {
        Open* o = find(id);
        if (o == nullptr) return;   // it had filled completely
        (o->side == engine::Side::Buy ? open_buy_ : open_sell_) -= o->left;
        o->left = 0;
    }

    void set_reference(engine::Price price) noexcept {
        reference_ = price;
        check_loss();
    }

    // Any thread. The first reason is kept.
    void kill(KillReason why) noexcept {
        KillReason none = KillReason::None;
        killed_.compare_exchange_strong(none, why, std::memory_order_acq_rel);
    }
    [[nodiscard]] bool       killed()      const noexcept { return kill_reason() != KillReason::None; }
    [[nodiscard]] KillReason kill_reason() const noexcept { return killed_.load(std::memory_order_acquire); }

    // Owner thread only.
    [[nodiscard]] int64_t  position()           const noexcept { return position_; }
    [[nodiscard]] int64_t  open_buy()           const noexcept { return open_buy_; }
    [[nodiscard]] int64_t  open_sell()          const noexcept { return open_sell_; }
    [[nodiscard]] uint64_t count(RiskResult r)  const noexcept { return counts_[std::size_t(r)]; }

private:
    __extension__ using Wide = __int128;
    struct Open { engine::OrderId id; int64_t left; engine::Side side; };   // free when left == 0

    [[nodiscard]] RiskResult check(engine::OrderId id, engine::Side side, engine::Price price,
                                   engine::Qty qty, uint64_t now_ns) noexcept {
        if (killed())                                        return RiskResult::Killed;
        if (qty == 0 || price <= 0 || find(id) != nullptr)   return RiskResult::BadOrder;
        if (int64_t(qty) > lim_.max_order_qty)               return RiskResult::OrderQty;
        if (Wide(price) * qty > lim_.max_order_notional)     return RiskResult::OrderNotional;
        if (reference_ <= 0)                                 return RiskResult::NoReference;
        const Wide move = price > reference_ ? Wide(price) - reference_ : Wide(reference_) - price;
        if (move * 10'000 > Wide(reference_) * lim_.max_price_move_bps) return RiskResult::PriceCollar;
        // Only an order that could make the position worse is refused, so a
        // position over the limit can still be reduced.
        const int64_t worst = side == engine::Side::Buy ? position_ + open_buy_ + int64_t(qty)
                                                        : -position_ + open_sell_ + int64_t(qty);
        if (worst > lim_.max_position)                       return RiskResult::Position;
        if (lim_.window_ns != 0) {
            if (lim_.max_orders == 0)                        return RiskResult::OrderRate;
            // next_sent_ is the oldest of the last max_orders sends.
            if (sent_ == lim_.max_orders && now_ns < sent_at_[next_sent_] + lim_.window_ns)
                return RiskResult::OrderRate;
        }
        for (const Open& o : open_)
            if (o.left == 0) return RiskResult::Ok;
        return RiskResult::OpenOrders;
    }

    [[nodiscard]] Open* find(engine::OrderId id) noexcept {
        for (Open& o : open_)
            if (o.left != 0 && o.id == id) return &o;
        return nullptr;
    }

    void check_loss() noexcept {
        if (lim_.max_loss == kNoLimit || reference_ <= 0) return;
        if (cash_ + Wide(position_) * reference_ < -Wide(lim_.max_loss)) kill(KillReason::MaxLoss);
    }

    RiskLimits    lim_;
    engine::Price reference_;
    int64_t       position_  = 0;
    int64_t       open_buy_  = 0;
    int64_t       open_sell_ = 0;
    Wide          cash_      = 0;
    std::array<Open, kMaxOpen>     open_{};
    std::array<uint64_t, kMaxRate> sent_at_{};
    uint32_t      next_sent_ = 0;
    uint32_t      sent_      = 0;
    std::array<uint64_t, std::size_t(RiskResult::kCount)> counts_{};
    // Written by other threads: on its own cache line.
    alignas(64) std::atomic<KillReason> killed_{KillReason::None};
};

} // namespace hft

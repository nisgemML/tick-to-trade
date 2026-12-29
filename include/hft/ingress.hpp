#pragma once
// Two ways to let several threads feed one matching engine.
//
//   LaneIngress  one single-producer queue per sender; the engine takes one
//                message from each in turn.
//   MpscIngress  one shared multi-producer queue (third_party/mpsc-queue).
//
// Both give each sender first-in-first-out order and a bounded backlog
// (try_send returns false when full), so either can be used for the other.
//
// They differ in what one sender's backlog does to the others. In the shared
// queue a message waits behind everything sent before it, by anyone. With
// lanes it waits for at most one message from each other sender, plus its own
// lane. Which order messages from DIFFERENT senders are matched in depends on
// timing in both designs.
//
// Threading: try_send(s, ...) from sender s's thread only; poll() from one
// consumer thread only; completed() from any thread.

#include "core/spsc_queue.hpp"
#include "core/types.hpp"
#include "mpsc/queue.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace hft {

// Counts, per sender, how many messages the consumer has finished with. A
// poll() means the message returned by the previous poll() is done.
template <std::size_t Senders>
class CompletionCounters {
public:
    // Everything the consumer did for those messages is visible to a thread
    // that reads the count (release/acquire).
    [[nodiscard]] uint64_t completed(std::size_t sender) const noexcept {
        return done_[sender].count.load(std::memory_order_acquire);
    }

protected:
    void finish_previous() noexcept {
        if (in_progress_ == kNone) return;
        auto& c = done_[in_progress_].count;
        c.store(c.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        in_progress_ = kNone;
    }
    void begin(std::size_t sender) noexcept { in_progress_ = sender; }

private:
    static constexpr std::size_t kNone = ~std::size_t{0};
    struct alignas(64) Counter { std::atomic<uint64_t> count{0}; };
    std::array<Counter, Senders> done_{};
    alignas(64) std::size_t in_progress_ = kNone;   // consumer only
};

template <std::size_t Senders, std::size_t Capacity = (1u << 16)>
class LaneIngress : public CompletionCounters<Senders> {
public:
    static constexpr const char* kName = "lanes";

    [[nodiscard]] bool try_send(std::size_t sender, const engine::MarketDataMsg& msg) noexcept {
        return lanes_[sender].try_push(msg);
    }

    [[nodiscard]] bool poll(engine::MarketDataMsg& out) noexcept {
        this->finish_previous();
        for (std::size_t tried = 0; tried < Senders; ++tried) {
            const std::size_t s = next_;
            next_ = (next_ + 1 == Senders) ? 0 : next_ + 1;
            if (lanes_[s].try_pop(out)) {
                this->begin(s);
                return true;
            }
        }
        return false;
    }

private:
    std::array<engine::SPSCQueue<engine::MarketDataMsg, Capacity>, Senders> lanes_;
    alignas(64) std::size_t next_ = 0;              // consumer only
};

// The MPSC queue is intrusive and unbounded, so this class adds what an order
// path needs: a fixed pool of nodes per sender, which bounds the backlog.
//
// When a node can be reused is the subtle part. A popped node stays the
// queue's sentinel until a LATER pop() returns another node (see pop() in
// mpsc/queue.hpp), so it is released then, not when it is popped. The last
// node popped is therefore always held back, and a sender may be able to queue
// one message fewer than Capacity.
template <std::size_t Senders, std::size_t Capacity = (1u << 16)>
class MpscIngress : public CompletionCounters<Senders> {
    static_assert(Capacity > 1 && (Capacity & (Capacity - 1)) == 0, "power of two");

public:
    static constexpr const char* kName = "mpsc";

    MpscIngress() {
        for (std::size_t s = 0; s < Senders; ++s) {
            pools_[s].nodes = std::make_unique<Node[]>(Capacity);
            for (std::size_t i = 0; i < Capacity; ++i) pools_[s].nodes[i].sender = s;
        }
    }

    [[nodiscard]] bool try_send(std::size_t sender, const engine::MarketDataMsg& msg) noexcept {
        Pool& pool = pools_[sender];
        // One sender's nodes are consumed in the order it sent them, so if the
        // next node in the ring is still in use, all of them are.
        Node& n = pool.nodes[pool.next & (Capacity - 1)];
        if (n.in_use.load(std::memory_order_acquire)) return false;
        n.msg = msg;
        n.in_use.store(true, std::memory_order_relaxed);   // push() publishes it
        queue_.push(&n);
        ++pool.next;
        return true;
    }

    // May return false while a sender is between push()'s two steps, even if
    // later messages are queued. Senders must have finished before the engine
    // is stopped, or the engine could take that for an empty queue.
    [[nodiscard]] bool poll(engine::MarketDataMsg& out) noexcept {
        this->finish_previous();
        Node* n = queue_.pop();
        if (n == nullptr) return false;
        out = n->msg;
        if (held_ != nullptr) held_->in_use.store(false, std::memory_order_release);
        held_ = n;
        this->begin(n->sender);
        return true;
    }

private:
    struct alignas(64) Node : mpsc::MpscNode {
        engine::MarketDataMsg msg{};
        std::size_t           sender = 0;
        std::atomic<bool>     in_use{false};
    };
    struct alignas(64) Pool {
        std::unique_ptr<Node[]> nodes;
        std::size_t             next = 0;           // sender only
    };

    std::array<Pool, Senders> pools_;               // must outlive queue_
    mpsc::MpscQueue<Node>     queue_;
    alignas(64) Node*         held_ = nullptr;      // consumer only
};

} // namespace hft

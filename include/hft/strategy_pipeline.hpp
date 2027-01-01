#pragma once
// Feed and market maker on separate threads, both sending to one engine.
//
//   feed thread ------> ingress ---> engine thread ---> outbound queue
//   (caller)               ^                                 |
//                          +------- strategy thread <--------+
//                                   (position, quotes)
//                                          |
//                                          +---> log thread ---> disk
//
// Three rules keep this correct.
//
// 1. The strategy thread never blocks on sending. It both reads fills and
//    sends orders. If it waited for ingress space while the engine waited for
//    outbound space, neither would move again. So while it cannot send, it
//    keeps reading.
//
// 2. It quotes only when its position is exact. After sending cancels it waits
//    until the engine has processed them, reads every report produced up to
//    then, and only then sends new quotes. At that moment none of its orders
//    are live and no fill is unseen, so the position limit is a hard limit.
//    The cost is one round trip with no quotes in the market.
//
// 3. Logging has its own thread. On the strategy thread, a slow log sink would
//    leave the maker reading old fills instead of quoting (BUGS_FOUND.md #24).
//
// Every quote also passes a RiskGate, which keeps its own position and open
// orders (risk_gate.hpp). When the gate is killed, by kill() or by itself, the
// strategy thread cancels its quotes and never quotes again. A quote already on
// its way when kill() is called still goes out, and is cancelled right after.

#include "core/matching_engine.hpp"
#include "hft/ingress.hpp"
#include "hft/log_sink.hpp"
#include "hft/market_maker.hpp"
#include "hft/pin.hpp"
#include "hft/risk_gate.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace hft {

struct StrategyPipelineConfig {
    engine::SymbolId  symbol       = 1;
    int               engine_cpu   = -1;   // -1: not pinned
    int               strategy_cpu = -1;
    int               log_cpu      = -1;
    std::string       log_path     = "strategy_fills.log";
    engine::Price     initial_mid  = engine::to_price(100.0);
    MarketMakerConfig maker{};
    RiskLimits        risk{};
};

struct StrategyPipelineResult {
    uint64_t feed_accepted       = 0;
    uint64_t feed_rejected_full  = 0;
    uint64_t strategy_sent       = 0;
    uint64_t quotes_sent         = 0;
    uint64_t quotes_refused      = 0;   // by the risk gate
    uint64_t cancels_sent        = 0;
    uint64_t engine_messages     = 0;
    uint64_t engine_matches      = 0;
    uint64_t reports_received    = 0;
    uint64_t reports_dropped     = 0;
    uint64_t log_failures        = 0;
    uint64_t log_waits           = 0;   // strategy had to wait for a full log queue
    int64_t  max_abs_position    = 0;
    engine::Price last_trade     = 0;
    KillReason kill_reason       = KillReason::None;
    int64_t  risk_position       = 0;   // the gate's own count
    MarketMakerStats maker{};
};

// A short backlog on purpose. A deep one would let the feed run far ahead of
// the engine, and quotes would be based on, and queue behind, old data.
inline constexpr std::size_t kIngressDepth = 1024;
inline constexpr std::size_t kLogDepth     = 1u << 16;

template <typename Ingress = LaneIngress<2, kIngressDepth>, typename Sink = LogSink>
class StrategyPipeline {
public:
    static constexpr std::size_t     kFeed         = 0;
    static constexpr std::size_t     kStrategy     = 1;
    // Our ids must never collide with feed ids.
    static constexpr engine::OrderId kFirstQuoteId = engine::OrderId{1} << 62;

    explicit StrategyPipeline(StrategyPipelineConfig cfg)
        : cfg_(std::move(cfg)),
          ingress_(std::make_unique<Ingress>()),
          engine_(std::make_unique<engine::MatchingEngine>()),
          log_queue_(std::make_unique<LogQueue>()),
          maker_(cfg_.symbol, cfg_.maker, /*account_id=*/999),
          risk_(cfg_.risk, cfg_.initial_mid) {}

    ~StrategyPipeline() { stop(); }
    StrategyPipeline(const StrategyPipeline&)            = delete;
    StrategyPipeline& operator=(const StrategyPipeline&) = delete;

    // Returns once the first quotes are in the market (or refused), so the feed
    // cannot finish before the maker has begun.
    bool start() {
        if (started_) return false;
        if (!engine_->register_symbol(cfg_.symbol)) return false;
        if (!sink_.open(cfg_.log_path.c_str())) return false;
        result_.last_trade = cfg_.initial_mid;
        engine_->set_inbound_source({ingress_.get(), [](void* in, engine::MarketDataMsg& m) {
            return static_cast<Ingress*>(in)->poll(m);
        }});
        engine_->set_wait_when_outbound_full(true);   // strategy_ reads until stop() ends
        engine_->start(cfg_.engine_cpu);
        logger_   = std::thread([this] { pin_self(cfg_.log_cpu); log_loop(); });
        strategy_ = std::thread([this] { pin_self(cfg_.strategy_cpu); strategy_loop(); });
        started_ = true;
        while (!first_quotes_sent_.load(std::memory_order_acquire) ||
               ingress_->completed(kStrategy) < first_quotes_) {
            std::this_thread::yield();
        }
        return true;
    }

    // Feed thread only. False means the feed's backlog is full: retry or shed.
    [[nodiscard]] bool submit_feed(const engine::MarketDataMsg& msg) noexcept {
        if (!ingress_->try_send(kFeed, msg)) {
            ++result_.feed_rejected_full;
            return false;
        }
        ++result_.feed_accepted;
        return true;
    }

    // Any thread: cancel our quotes and stop quoting for good.
    void kill() noexcept { risk_.kill(KillReason::Manual); }

    // True once a kill has taken full effect: no order of ours is in the market
    // and every fill has been read.
    [[nodiscard]] bool halted() const noexcept { return halted_.load(std::memory_order_acquire); }

    // Call after the feed thread has finished.
    void stop() {
        if (!started_ || stopped_) return;
        stopped_ = true;
        // 1. Engine finishes the feed with our quotes still in the market.
        while (ingress_->completed(kFeed) < result_.feed_accepted) std::this_thread::yield();
        // 2. Strategy pulls its quotes, then keeps reading reports.
        stop_quoting_.store(true, std::memory_order_release);
        while (!quotes_pulled_.load(std::memory_order_acquire)) std::this_thread::yield();
        // 3. Engine stops, with strategy_ still reading.
        engine_->stop();
        // 4. Nothing more will be produced: read the rest and exit.
        engine_stopped_.store(true, std::memory_order_release);
        strategy_.join();
        strategy_done_.store(true, std::memory_order_release);
        logger_.join();
        sink_.close();
        result_.engine_messages = ingress_->completed(kFeed) + ingress_->completed(kStrategy);
        result_.engine_matches  = engine_->matches_generated();
        result_.reports_dropped = engine_->reports_dropped();
        result_.kill_reason     = risk_.kill_reason();
        result_.risk_position   = risk_.position();
        result_.maker           = maker_.stats();
    }

    // Quotes and cancels the engine has finished with. Safe while running.
    [[nodiscard]] uint64_t strategy_messages_processed() const noexcept {
        return ingress_->completed(kStrategy);
    }

    // Valid after stop().
    [[nodiscard]] const StrategyPipelineResult& result() const { return result_; }
    [[nodiscard]] const engine::OrderBook* book() const { return engine_->book_for(cfg_.symbol); }

private:
    enum class State { Quoting, Cancelling, Halted, Done };
    using LogQueue = engine::SPSCQueue<LogEntry, kLogDepth>;

    void strategy_loop() {
        State    state          = State::Quoting;
        bool     need_requote   = true;
        uint64_t cancelled_upto = 0;

        for (;;) {
            const bool last_pass = engine_stopped_.load(std::memory_order_acquire);

            if (state == State::Cancelling &&
                ingress_->completed(kStrategy) >= cancelled_upto) {
                // The engine is past our cancels, so every report that involves
                // our old quotes is among the matches it has made by now. Read
                // that many rather than "until empty": under constant flow the
                // queue may never be empty.
                const uint64_t seen_by_cancel = engine_->matches_generated();
                while (result_.reports_received < seen_by_cancel) {
                    if (read_reports() == 0) std::this_thread::yield();
                }
                forget_quotes();
                if (stop_quoting_.load(std::memory_order_acquire)) {
                    state = State::Done;
                    quotes_pulled_.store(true, std::memory_order_release);
                } else {
                    if (risk_.killed()) {
                        state = State::Halted;
                        halted_.store(true, std::memory_order_release);
                    } else {
                        send_quotes();
                        need_requote = false;
                        state = State::Quoting;
                    }
                    if (!first_quotes_sent_.load(std::memory_order_relaxed)) {
                        first_quotes_ = result_.strategy_sent;
                        first_quotes_sent_.store(true, std::memory_order_release);
                    }
                }
            }
            if (state == State::Halted && stop_quoting_.load(std::memory_order_acquire)) {
                state = State::Done;
                quotes_pulled_.store(true, std::memory_order_release);
            }

            const uint64_t n = read_reports();
            need_requote |= (n != 0);

            if (state == State::Quoting &&
                (need_requote || risk_.killed() || stop_quoting_.load(std::memory_order_acquire))) {
                send_cancels();
                cancelled_upto = result_.strategy_sent;
                state = State::Cancelling;
            }

            if (last_pass && n == 0) return;
            if (n == 0) std::this_thread::yield();
        }
    }

    // One bounded batch, so a busy queue cannot keep us from quoting.
    uint64_t read_reports() {
        constexpr uint64_t kBatch = 256;
        engine::ExecutionReport rpt{};
        uint64_t n = 0;
        while (n < kBatch && engine_->poll_report(rpt)) {
            ++n;
            ++result_.reports_received;
            result_.last_trade = rpt.exec_price;
            maker_.on_fill(rpt);
            // Ours or not is decided by the id alone, not by what the maker knows.
            for (engine::OrderId id : {rpt.order_id, rpt.contra_order_id})
                if (id >= kFirstQuoteId) risk_.on_fill(id, rpt.exec_price, rpt.exec_qty);
            risk_.set_reference(rpt.exec_price);
            if (risk_.position() != maker_.stats().position) risk_.kill(KillReason::PositionMismatch);
            result_.max_abs_position =
                std::max<int64_t>(result_.max_abs_position, std::abs(maker_.stats().position));
            log(rpt);
        }
        return n;
    }

    void send(const engine::MarketDataMsg& m) {
        // Rule 1: read while waiting for space.
        while (!ingress_->try_send(kStrategy, m)) {
            if (read_reports() == 0) std::this_thread::yield();
        }
        ++result_.strategy_sent;
    }

    void send_quotes() {
        const Quote q = maker_.compute_quote(result_.last_trade);
        bid_id_ = send_quote(engine::Side::Buy, q.bid);
        ask_id_ = send_quote(engine::Side::Sell, q.ask);
    }

    engine::OrderId send_quote(engine::Side side, engine::Price px) {
        if (px == engine::PRICE_INVALID) return 0;
        if (risk_.admit(next_id_, side, px, cfg_.maker.quote_qty, now_ns()) != RiskResult::Ok) {
            ++result_.quotes_refused;
            return 0;
        }
        engine::MarketDataMsg m{};
        m.msg_type   = engine::MarketDataMsg::Type::NewOrder;
        m.order_type = engine::OrderType::Limit;
        m.order_id   = next_id_++;
        m.symbol     = cfg_.symbol;
        m.side       = side;
        m.price      = px;
        m.qty        = cfg_.maker.quote_qty;
        maker_.register_order(m.order_id, side, m.qty);   // before it can fill
        send(m);
        ++result_.quotes_sent;
        return m.order_id;
    }

    void send_cancels() {
        for (engine::OrderId id : {bid_id_, ask_id_}) {
            if (id == 0) continue;
            engine::MarketDataMsg m{};
            m.msg_type = engine::MarketDataMsg::Type::CancelOrder;
            m.order_id = id;
            m.symbol   = cfg_.symbol;
            send(m);   // harmless if it already filled
            ++result_.cancels_sent;
        }
    }

    void forget_quotes() {
        for (engine::OrderId id : {bid_id_, ask_id_}) {
            maker_.forget_order(id);
            risk_.on_closed(id);
        }
        bid_id_ = ask_id_ = 0;
    }

    static uint64_t now_ns() {
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    void log(const engine::ExecutionReport& rpt) {
        LogEntry e{};
        e.timestamp_ns = now_ns();
        e.order_id   = rpt.order_id;
        e.price      = rpt.exec_price;
        e.qty        = rpt.exec_qty;
        e.side       = (rpt.side == engine::Side::Buy) ? 'B' : 'S';
        e.event_type = 'F';
        e.symbol[0]  = 'X';
        // Waiting cannot deadlock: logger_ depends on nothing but the disk.
        if (log_queue_->try_push(e)) [[likely]] return;
        ++result_.log_waits;
        while (!log_queue_->try_push(e)) std::this_thread::yield();
    }

    void log_loop() {
        LogEntry e{};
        for (;;) {
            const bool last_pass = strategy_done_.load(std::memory_order_acquire);
            bool any = false;
            while (log_queue_->try_pop(e)) {
                any = true;
                if (!sink_.log(e)) ++result_.log_failures;
            }
            if (last_pass) return;
            if (!any) std::this_thread::yield();
        }
    }

    StrategyPipelineConfig cfg_;
    std::unique_ptr<Ingress> ingress_;
    std::unique_ptr<engine::MatchingEngine> engine_;   // joins its thread first
    std::unique_ptr<LogQueue> log_queue_;
    Sink        sink_;
    MarketMaker maker_;
    RiskGate    risk_;
    std::thread strategy_;
    std::thread logger_;
    bool started_ = false;
    bool stopped_ = false;
    std::atomic<bool> stop_quoting_{false};
    std::atomic<bool> quotes_pulled_{false};
    std::atomic<bool> engine_stopped_{false};
    std::atomic<bool> strategy_done_{false};
    std::atomic<bool> first_quotes_sent_{false};
    std::atomic<bool> halted_{false};
    uint64_t          first_quotes_ = 0;   // published by first_quotes_sent_

    // Strategy thread only, until stop() has joined it.
    engine::OrderId next_id_ = kFirstQuoteId;
    engine::OrderId bid_id_  = 0;
    engine::OrderId ask_id_  = 0;

    // Each field has one writer: feed_* the feed thread, log_failures the log
    // thread, the rest the strategy thread, or stop() after joining them.
    StrategyPipelineResult result_{};
};

} // namespace hft

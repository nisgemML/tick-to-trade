#pragma once
// Parts of tools/load_test.cpp that can be tested on their own.
//
// The idea: every message has a time at which it is DUE, fixed before the run
// by NASDAQ's own timestamps. Latency is counted from then, not from when we got
// round to the message. If the pipeline stalls for 5 ms, everything that was due
// in those 5 ms is charged for its wait. A test that starts the clock when it
// picks a message up would report one slow message and hide all the others
// ("coordinated omission").

#include "hft/ingress.hpp"
#include "hft/log_sink.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace hft::load {

[[nodiscard]] inline uint64_t now_ns() noexcept {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// When a message with timestamp `ts` is due. Speed 2 halves every gap.
struct Schedule {
    uint64_t first_ts = 0;   // timestamp of the first message
    uint64_t start    = 0;   // when it is due on our clock
    double   speed    = 1;
    [[nodiscard]] uint64_t due(uint64_t ts) const noexcept {
        return start + uint64_t(double(ts - first_ts) / speed);
    }
};

// Times taken on the engine and strategy threads during a run. The memory is
// written once beforehand, so the run does not take page faults on it.
struct Recorder {
    std::vector<uint64_t> engine_began;    // engine thread: n-th feed message taken
    std::vector<uint64_t> engine_done;     // engine thread: ... and finished
    std::vector<uint64_t> orders_sent;     // strategy thread: each order message we sent
    struct Report { uint64_t seen, aggressor; };
    std::vector<Report>   reports;         // log thread: when the strategy saw each fill
    std::size_t n_done = 0, n_sent = 0, n_reports = 0;
    bool        overflow = false;

    explicit Recorder(std::size_t feed_messages, std::size_t others = std::size_t{1} << 21)
        : engine_began(feed_messages, 1), engine_done(feed_messages, 1), orders_sent(others, 1), reports(others, Report{1, 1}) {}
    void reset() { n_done = n_sent = n_reports = 0; overflow = false; }
};

// Lanes as in StrategyPipeline, plus time stamps. A poll() means the engine has
// finished the message before it. The clock read is part of what is measured.
class TimedIngress : public LaneIngress<2, 1024> {
    using Base = LaneIngress<2, 1024>;
public:
    static constexpr const char*     kName         = "timed lanes";
    static constexpr engine::OrderId kFirstQuoteId = engine::OrderId{1} << 62;   // as in StrategyPipeline
    static inline Recorder*          rec           = nullptr;
    // How often to look again before telling the engine there is nothing. The
    // engine then executes one PAUSE. 0 is the normal behaviour.
    static inline int                extra_looks   = 0;

    [[nodiscard]] bool try_send(std::size_t sender, const engine::MarketDataMsg& m) noexcept {
        if (sender == 0) return Base::try_send(sender, m);
        const uint64_t t = now_ns();
        if (!Base::try_send(sender, m)) return false;
        if (rec->n_sent < rec->orders_sent.size()) rec->orders_sent[rec->n_sent++] = t;
        else ++rec->n_sent;
        return true;
    }
    [[nodiscard]] bool poll(engine::MarketDataMsg& out) noexcept {
        if (feed_in_progress_) {
            if (rec->n_done < rec->engine_done.size()) rec->engine_done[rec->n_done] = now_ns();
            ++rec->n_done;
            feed_in_progress_ = false;
        }
        bool found = Base::poll(out);
        for (int i = 0; !found && i < extra_looks; ++i) found = Base::poll(out);
        if (!found) return false;
        feed_in_progress_ = out.order_id < kFirstQuoteId;
        if (feed_in_progress_ && rec->n_done < rec->engine_began.size()) rec->engine_began[rec->n_done] = now_ns();
        return true;
    }
private:
    bool feed_in_progress_ = false;
};

// Keeps fills in memory instead of on disk. `timestamp_ns` was taken on the
// strategy thread, as soon as it had applied the fill.
struct MemorySink {
    static inline Recorder* rec = nullptr;
    bool open(const char*) { return true; }
    bool log(const LogEntry& e) {
        if (rec->n_reports < rec->reports.size()) rec->reports[rec->n_reports] = {e.timestamp_ns, e.order_id};
        ++rec->n_reports;
        return true;
    }
    void close() {}
};

struct Percentiles { std::size_t n = 0; uint64_t p50 = 0, p99 = 0, p999 = 0, max = 0; };

[[nodiscard]] inline Percentiles percentiles(std::vector<uint64_t> v) {
    Percentiles p;
    p.n = v.size();
    if (v.empty()) return p;
    std::sort(v.begin(), v.end());
    // Nearest rank: the smallest sample that at least this share does not exceed.
    auto at = [&](uint64_t per_mille) { return v[(v.size() * per_mille + 999) / 1000 - 1]; };
    p.p50 = at(500); p.p99 = at(990); p.p999 = at(999); p.max = v.back();
    return p;
}

// Trade to order: from when a trade was due to the first order message the maker
// sent after it had seen the fill. `unanswered` counts trades with nothing after.
[[nodiscard]] inline std::vector<uint64_t> trade_to_order(
        const std::vector<Recorder::Report>& reports, std::size_t n_reports,
        const std::vector<uint64_t>& sent, std::size_t n_sent,
        const std::unordered_map<uint64_t, uint64_t>& due_by_order, std::size_t& unanswered) {
    std::vector<uint64_t> out;
    unanswered = 0;
    std::size_t s = 0;
    uint64_t    previous = 0;
    for (std::size_t i = 0; i < n_reports; ++i) {
        if (reports[i].aggressor == previous) continue;   // one incoming order, several fills: first one counts
        previous = reports[i].aggressor;
        const auto it = due_by_order.find(reports[i].aggressor);
        if (it == due_by_order.end()) continue;           // the maker's own order took liquidity
        while (s < n_sent && sent[s] < reports[i].seen) ++s;
        if (s == n_sent) { ++unanswered; continue; }
        out.push_back(sent[s] - it->second);
    }
    return out;
}

} // namespace hft::load

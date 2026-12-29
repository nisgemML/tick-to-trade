// Every match must reach the drain thread, even when reports are produced
// faster than they can be logged. Enough events to overflow the 65,536-slot
// outbound queue: with the old drop-on-full behaviour, fills < matches here.
#include "hft/check.hpp"
#include "hft/feed.hpp"
#include "hft/pipeline.hpp"
#include <cstdio>

static void run(bool wait_before_stop) {
    hft::SyntheticFeedConfig fc;
    fc.symbol = 1;
    fc.n_events = 500'000;
    const auto stream = hft::make_synthetic_stream(fc);

    hft::PipelineConfig cfg;
    cfg.symbol = 1;
    cfg.log_path = "test_no_lost_fills.log";
    hft::Pipeline pipe(cfg);
    CHECK(pipe.start(), "pipeline starts");
    pipe.submit_stream(stream);
    // Without the wait, stop() runs while the engine still has a backlog and
    // may be blocked on a full outbound queue. It must finish, not deadlock.
    if (wait_before_stop) pipe.wait_until_drained(stream.size(), 60'000);
    pipe.stop();

    const auto& r = pipe.result();
    std::printf("fills=%llu matches=%llu dropped=%llu\n",
                (unsigned long long)r.fills, (unsigned long long)r.engine_matches,
                (unsigned long long)r.reports_dropped);
    CHECK(r.engine_matches > 65'536, "enough matches to overflow the outbound queue");
    CHECK(r.reports_dropped == 0, "no report dropped");
    CHECK(r.fills == r.engine_matches, "every match reached the drain thread");
}

int main() {
    run(true);
    run(false);
    TEST_EXIT();
}

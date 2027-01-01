# tick-to-trade

[![CI](https://github.com/nisgemML/tick-to-trade/actions/workflows/ci.yml/badge.svg)](https://github.com/nisgemML/tick-to-trade/actions/workflows/ci.yml)

**Integrated low-latency trading stack.** A market-data feed handler, a
matching engine and an async logger, each developed as its own repo,
composed into one measurable, failure-aware pipeline. A second pipeline runs
the feed and an inventory-aware market maker on separate threads, both sending
to one engine.

**In 30 seconds**
- **Checked against NASDAQ:** on a real main-venue day (2020-01-30, 423M
  messages), the engine trades the same resting order as NASDAQ on **99.76% of
  213,331 executions** in AAPL, MSFT and TSLA. All 503 differences have one
  identified cause. See
  [Testing matching against NASDAQ](#testing-matching-against-nasdaq).
- **Two senders, one engine:** with the feed busy, a queue per sender cuts the
  median urgent-cancel delay from 138 µs to 0.3 µs against one shared queue.
- **Market-making study on the same day:** a passive maker lost more to adverse
  selection than it earned in spread on AAPL and MSFT. Predictions were committed
  first, and one was right for the wrong reason. See
  [docs/mm-study.md](docs/mm-study.md).
- **Measured under real load:** 60 seconds of that day at up to 100 times its speed.
  It exposed a slow path in the engine. Fixing it took the slowest 1% of messages,
  in the queue and the book, from 2.1 ms to 14 us at 100x. See
  [the load test](#how-does-it-behave-when-the-market-is-busy).
- **26 issues found and documented,** each with how it was caught.

| Layer | Component | Location |
|-------|-----------|----------|
| Matching / LOB | SoA engine, differential testing vs. an independent reference model | `third_party/options-engine` |
| Concurrency | Lock-free SPSC queues between threads. For two senders into one engine: one queue per sender (default), or a shared MPSC queue as the measured alternative | `include/hft/ingress.hpp`, `third_party/mpsc-queue` |
| Logging | Blocking write() by default; real io_uring async logger via `-DHFT_WITH_IOURING=ON` (needs liburing) | `third_party/io-uring-queue` |
| Market data | MoldUDP64/ITCH decode, gap detection (incl. heartbeat-revealed tail loss), session/end-of-session handling, and **UDP re-request recovery** (`feed/retransmit_client.hpp`, BUGS_FOUND.md #20); real UDP multicast receive (`SO_TIMESTAMPING`) verified end-to-end on a local group, not just synthetic replay — see `tools/run_live_pipeline.cpp` and BUGS_FOUND.md #13 | `third_party/udp-multicast-receiver` |
| Real-data replay | NASDAQ TotalView-ITCH 5.0 files (`replay_itch50`): spec-accurate parser, independent reference book, checked against a third-party ITCH implementation — see BUGS_FOUND.md #15-17 | `include/hft/itch50.hpp`, `tools/replay_itch50.cpp` |
| Strategy | Inventory-aware market maker: correct P&L, skew, position limits. Runs live in `StrategyPipeline`, and single-threaded in `run_market_maker_demo` | `include/hft/market_maker.hpp` |
| Pre-trade risk | Independent gate in front of every maker quote: size, notional, price collar, position, order rate, loss limit, kill switch | `include/hft/risk_gate.hpp` |
| Allocation | GapBuffer's real ~6MB backing store NUMA-node-bound and explicitly hugepage-backed via `-DHFT_WITH_NUMA=ON` (needs libnuma); independently verified against the kernel, not trusted from return codes — see BUGS_FOUND.md #14 | `include/hft/numa_support.hpp`, `third_party/cpp26-alloc` |
| Integration | Feed boundary, pipeline, benches, failure tests | `include/hft`, `tests`, `bench`, `tools` |

## Architecture

```mermaid
flowchart LR
    subgraph Feed
        A[MoldUDP / ITCH bytes] -->|GapBuffer| B[ItchAdapter]
    end
    B -->|"MarketDataMsg (SPSC)"| C[MatchingEngine thread]
    C -->|"ExecutionReport (SPSC)"| D[Drain thread]
    D --> E["LogSink<br/>FileLogSink (default) or IOURingLogSink (-DHFT_WITH_IOURING=ON)"]
```

`run_market_maker_demo` drives the same engine differently: one thread
submits the synthetic flow, reads execution reports, and sends the market
maker's quotes and cancels.

```mermaid
flowchart LR
    F["Demo thread<br/>synthetic flow + MarketMaker"] -->|"orders and cancels (SPSC)"| C[MatchingEngine thread]
    C -->|"ExecutionReport (SPSC)"| F
```

Matching stays single-threaded (options-engine's own contract, preserved
at the composition boundary — never violated to make the market maker
faster). Logging happens off the match thread, on the drain thread.

### Two senders, one engine (`StrategyPipeline`)

```mermaid
flowchart LR
    F[Feed thread] --> I["Ingress<br/>one lane per sender"]
    I --> C[MatchingEngine thread]
    C -->|"ExecutionReport (SPSC)"| S["Strategy thread<br/>position, quotes"]
    S -->|"quotes and cancels"| I
    S -->|"LogEntry (SPSC)"| L[Log thread]
```

The engine's own inbound queue allows one producer, so two senders need
something in front of it. `include/hft/ingress.hpp` has two answers behind the
same interface:

- **Lanes (default):** one SPSC queue per sender, polled in turn. A cancel
  waits for at most one feed message, however long the feed's backlog is.
- **MPSC:** one shared queue. Simpler for many senders, but a cancel waits
  behind everything the feed has already queued.

With two senders of very different urgency, lanes fit better; see
`bench_ingress` in [BENCHMARK_RESULTS.md](BENCHMARK_RESULTS.md).

Three rules keep the loop correct, all explained in
`include/hft/strategy_pipeline.hpp`: the strategy thread never blocks on
sending (it would deadlock with an engine waiting to report fills), logging has
its own thread so a slow disk cannot stop quoting, and the strategy thread
quotes only after its cancels are processed and every earlier fill is read, so
the position limit is a hard limit.

### Pre-trade risk and kill switch

Every quote passes a `RiskGate` before it is sent. The gate shares no state with
the strategy and keeps its own position and open orders, so a strategy bug does
not disable it.

- **Refuses an order** over the size, notional, price-collar, position or
  order-rate limit. The position check assumes every open order fills.
- **Stops for good** on `kill()` from any thread, a loss past the limit, a fill
  on an order we never sent, a fill for more than an order had left, or a position
  that differs from the strategy's. The strategy thread then cancels its quotes
  and never quotes again.
- **Never blocks a cancel.** Nothing may stop us from getting out.

It uses integers only, with 128-bit products: in 64 bits, a price of 2^62 times a
quantity of 4 wraps to 0 and would pass any notional limit. Its cost on a laptop
is in [docs/risk-gate-bench.txt](docs/risk-gate-bench.txt).

## Quick start

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure

./build/run_pipeline 50000
./build/bench_pipeline 100000
./build/run_feed_pipeline 10000        # MoldUDP synthetic -> GapBuffer -> match
./build/run_market_maker_demo 20000    # feed -> match -> inventory-aware quoting
./build/run_strategy_pipeline 60000 lanes   # feed and market maker on separate threads (or: mpsc)
./build/bench_ingress                  # compares the two ingress designs

# Real UDP multicast, not a function call -- two terminals:
./build/run_live_pipeline 239.1.1.1 15001 lo 10   # listens, prints stats on exit
./build/send_live_itch   239.1.1.1 15001 lo 2000  # sends real MoldUDP64/ITCH packets

# Same, with 15% of packets deliberately never sent and recovered over UDP
# from send_live_itch's built-in MoldUDP64 re-request server:
./build/run_live_pipeline 239.1.1.1 15001 lo 5 127.0.0.1:16001 &
./build/send_live_itch   239.1.1.1 15001 lo 2000 200 15 16001
```

CI builds and tests this repo three ways (`Release`, ASan+UBSan, TSan) and
separately builds and tests all four vendored components on their own —
so a broken vendored snapshot fails CI here too, not just quietly ships.

## Why this repo exists

Specialized repos prove **depth**. This one also answers whether you can
**compose** systems without losing correctness, back-pressure discipline,
or measurement honesty.

1. Real matching engine (not a toy book)
2. Explicit queue-full behaviour: inbound rejects and counts; outbound makes the engine wait, so no fill report is lost
3. Deterministic stream -> conservation across two runs
4. Drain/log off the match thread (hot-path invariant preserved)
5. Honest benchmark policy (software path != wire time — stated plainly, not glossed over)
6. A real strategy component — correct P&L, correct fill attribution, enforced risk limits — not just infrastructure

## Replaying a real NASDAQ ITCH 5.0 day

NASDAQ publishes free full-day samples of **real** order-level data at `ftp://emi.nasdaq.com/ITCH/` (several GB each, framed as `[2-byte big-endian length][message]`). `replay_itch50` streams one symbol of such a file through the pipeline and matching engine and checks the engine's resulting book against an independent reference book built from the same messages:

```bash
# reference book only -- a fast pass over the whole file
gzip -dc 01302020.NASDAQ_ITCH50.gz | ./build/replay_itch50 - --symbol AAPL --no-engine --json

# engine from a book snapshot at 09:30:30 ET (after the opening cross)
gzip -dc 01302020.NASDAQ_ITCH50.gz | ./build/replay_itch50 - --symbol AAPL --engine-start-ns 34230000000000 --json
```

Exit codes: `0` engine book matches the reference, `1` it disagrees, `2` usage/IO, `3` symbol not found, `4` the symbol's book exceeded the engine's fixed capacity of 65,536 orders or 8,192 price levels per side (use `--no-engine`, or a less active symbol). The pre-open book on a real day is legitimately crossed until the opening cross runs, which is why `--engine-start-ns` exists.

**Reproduce on any real file** (compares the engine's *full* book, every level's price, quantity and order count, with the reference at 25/50/75/90% of the day):

```bash
scripts/real_day_check.sh ~/itch/20191230.BX_ITCH_50.gz ./build/replay_itch50 AAPL SPY
# main venue: start the engine after the opening cross
ENGINE_START_NS=34200000000000 scripts/real_day_check.sh ~/itch/01302020.NASDAQ_ITCH50.gz ./build/replay_itch50 AAPL MSFT TSLA
```

**Honest status.** Run on a real NASDAQ file: **Nasdaq BX, 2019-12-30** (`20191230.BX_ITCH_50.gz`, 29,156,757 messages). The whole file parses with 0 malformed/truncated frames; AAPL's reference book sees 34,509 adds, 1,452 executions, 265 replaces and 33,425 deletes with 0 unknown references, 0 over-reductions and 0 crossed states, and **ends the day empty** (which it must -- a misread shares field anywhere would leave orders behind). Replayed through the real pipeline and matching engine for AAPL and SPY at 25/50/75/90% of the day, **the engine's full book -- every price level's price, total quantity and resting-order count, 193 levels in all -- equals the independent reference at all 8 cut points**, with 0 fills. See BENCHMARK_RESULTS.md for the table.

**And on a main-venue day: NASDAQ, 2020-01-30** (`01302020.NASDAQ_ITCH50.gz`, **423,285,709 messages**). For AAPL, MSFT and TSLA at 25/50/75/90% of the day, the engine's full book equals the independent reference at **all 12 cut points: 52,745 price levels compared, 0 mismatched, 12.8M messages through the real matching engine**. Books here are around 3,700-5,100 price levels deep per cut point, against BX's 14-35. The engine starts from a reference snapshot at 09:30 (`ENGINE_START_NS`), because a main-venue pre-open book is legitimately crossed. Table in BENCHMARK_RESULTS.md.

What that does **not** show: **every run has 0 fills**, because a replay rebuilds the book from NASDAQ's own messages. So this validates book maintenance at real depth, not crossing. Matching is checked separately, in "Testing matching against NASDAQ" below. None of the main-venue books reached the 65,536-order capacity at these cut points, so the overflow path is still validated only synthetically (BUGS_FOUND.md #17). Levels are compared on price, quantity and order count, **not FIFO order within a level** (the engine tracks queue priority; the reference does not). Partial cancels are rare in this file, so that path is exercised but thinly. BUGS_FOUND.md #15-17 are what the preparation turned up. The later matching replay found #25.

## Tests

| Test | What it proves |
|------|----------------|
| `pipeline_smoke` | End-to-end events -> fills |
| `backpressure` | Inbound SPSC rejects when full, and it's counted |
| `conservation` | Same stream twice -> identical fill counts/qty |
| `no_lost_fills` | 500,000 events, enough to overflow the outbound queue: every match reaches the drain thread, including when `stop()` runs with a backlog (BUGS_FOUND.md #21) |
| `ingress` | Both ingress designs, 2 and 4 senders, capacities down to 8: exactly-once delivery, per-sender order, bounded backlog |
| `itch50_match_replay` | Executions replayed as incoming orders: the engine must trade the same resting orders as an independent model of an exchange, and must be reported as disagreeing with one that has no time priority |
| `mm_study` | The study's fills equal the matching engine's on 5,700 random fills; P&L parts add up exactly; worked examples for delay, skew and limits |
| `mm_study_smoke` | The study tool runs on a synthetic ITCH file and its internal checks pass |
| `itch50_strategy_smoke` | The market maker quoting into a replayed ITCH book: no fill lost, position limit held |
| `strategy_pipeline` | Feed and maker on separate threads: no fill lost, position limit never exceeded, and the maker's position equals one derived independently from the engine's book. Includes an ingress that delays cancels on purpose, and a stalled log that must not stop quoting |
| `load_test`, `load_test_e2e` | The load test itself: percentiles and latencies worked out by hand, a 50 ms stall that must show, a wrong book that must fail |
| `risk_gate` | Every limit at its exact edge, inputs that overflow 64 bits, and about 120,000 random orders checked against a simple second version |
| `kill_switch` | Inside the running pipeline: a manual kill, a loss limit and a fill on an unknown order each pull the quotes, and nothing of ours is sent afterwards. Also works in a silent market |
| `feed_adapter` | ITCH A/X/E/U/D -> MarketDataMsg via the real GapBuffer: partial cancel and execution become remaining-size modifies, replace becomes cancel + new with inherited side, unknown refs are counted (BUGS_FOUND.md #16) |
| `gap_injection` | A real sequence gap is detected, held, and correctly reordered on fill |
| `market_maker` | Exact round-trip P&L, orders filled in pieces, correct fill-side attribution (aggressor *and* passive), skew direction, position-limit enforcement |
| `live_multicast` | Real UDP multicast socket (not a function call) delivers every packet correctly through GapBuffer -> ItchAdapter -> Pipeline -> fills |
| `live_retransmit` | Same, with ~10% of packets (including the first and the tail) never sent: heartbeats reveal tail loss, `RetransmitClient` recovers every message over UDP from a real re-request server, 1000/1000 in order, session complete after End of Session (BUGS_FOUND.md #20) |
| `itch50_oracle` | `itch50.hpp` vs an independent third-party ITCH 5.0 implementation: 1,214 messages, 10,327 field checks incl. boundary values; also requires the vendored feed parser to agree with it (BUGS_FOUND.md #15, fixed upstream) |
| `itch50_replay_e2e` | Real NASDAQ file framing through the real pipeline and engine, 3 symbols x (from start / mid-day snapshot / reference only): engine book == independently derived book, 0 fills, capacity-overflow detection |
| `check_macro_fails` (CI-only, not ctest) | Proves the test framework itself can't silently no-op under `-DNDEBUG` |

## Testing matching against NASDAQ

`replay_itch50` checks the book: executions are applied as size reductions, so
the engine never matches anything. `replay_itch50_match` checks matching. Each
execution is sent as an incoming order, and the engine has to pick the same
resting order, at the same price and quantity, that NASDAQ reported:

```bash
gzip -dc 01302020.NASDAQ_ITCH50.gz |
    ./build/replay_itch50_match - AAPL --start-ns 34230000000000 --stop-ns 57540000000000
```

On NASDAQ's main venue, 2020-01-30, from 09:30:30 to 15:59:00, the engine chose
the same resting order as NASDAQ for **212,828 of 213,331 executions (99.76%)**:

| Symbol | Executions | Same resting order |
|--------|-----------:|-------------------:|
| AAPL | 50,953 | 50,953 (100%) |
| MSFT | 80,087 | 80,087 (100%) |
| TSLA | 82,291 | 81,788 (99.39%) |

A Nasdaq BX day agrees on all 8,740 for AAPL and SPY. The 503 TSLA differences
have one cause. Some orders appear in the feed later than orders with higher
order numbers, and NASDAQ still trades them first. The engine ranks by arrival
in the feed, so it puts them last. In all 213,331 executions, NASDAQ traded the
lowest order number resting at that price. Details are in
[BENCHMARK_RESULTS.md](BENCHMARK_RESULTS.md).

`--explain N` prints N disagreements and what they have in common.

`replay_itch50_strategy` takes the same arguments and runs the market maker
against that book from its own thread. It is not a backtest: history does not
react to the maker's quotes, so it prints no P&L.

## How does it behave when the market is busy?

`load_test` plays 60 seconds of the same NASDAQ day at its original timing, just
after the open, then at up to 100 times the speed. The feed thread gets every
symbol's messages and the engine, market maker and log run on their own threads.

Every message has a time at which it is **due**, and latency is counted from then.
If the pipeline stalls, every message that was due meanwhile is charged for its
wait. Starting the clock when a message is picked up would hide that, so the
output shows both.

```bash
scripts/record_load_test.sh ~/itch/01302020.NASDAQ_ITCH50.gz AAPL   # about ten minutes
```

**It found a flaw.** At 100x the 1,024-message queue to the engine filled up and
took 2 ms to clear: about 2 us a message, against 50 ns in the engine's own
benchmarks. When an order came at a new price, the engine read every price level
to learn that it was not there. The benchmarks used 200 levels; AAPL has about
5,000. It now searches instead (BUGS_FOUND.md #26).

<picture><source media="(prefers-color-scheme: dark)" srcset="docs/load-test-dark.svg"><img alt="Slowest 1% of messages, in the queue and the order book, by playback speed. Before the fix 46 microseconds at 1x and 2.1 milliseconds at 100x. After it 11 and 14 microseconds." src="docs/load-test-light.svg" width="800"></picture>

Core Ultra 7 155H laptop under WSL2, threads pinned but not isolated, p99, median
of three runs. More from the same runs:

| | Typical (p50) before | after | Slowest 1% (p99) before | after |
|---|---:|---:|---:|---:|
| Queue and book, 1x | 2.8 us | **1.0 us** | 46 us | **11 us** |
| Queue and book, 100x | 7.6 us | **1.7 us** | 2,081 us | **14 us** |
| From due to booked, 1x | 12.8 us | 10.2 us | 94 us | 106 us |
| From due to booked, 100x | 12.4 us | **5.0 us** | 2,738 us | **140 us** |
| Trade to the maker's next order, 1x | 2.5 us | 3.1 us | 79 us | 90 us |

**What did not improve.** At the original speed most of the delay comes before a
message reaches the engine: the feed thread is still busy with the burst in front
of it. So the total barely moved, and neither did the time from a trade to the
maker's next order. Three guesses about that remaining delay were tested and are
not the answer: waiting threads notice a message within tens of nanoseconds,
pinning threads made no clear difference, and reading ahead in the input did not
help reliably.

Full output: [before](docs/load-test-before.txt) (section 2), [after](docs/load-test.txt)
(section 1). Only the waiting loop differs between them, and the first file shows
that it does not matter. What is left out: [LIMITATIONS.md](LIMITATIONS.md).

## Does a passive market maker keep the spread it earns?

[docs/mm-study.md](docs/mm-study.md) replays a maker against the same real
NASDAQ day, using NASDAQ's own executions to decide when it is filled. It splits
the P&L into spread earned, adverse selection and inventory carry, with and
without inventory skew, at four reaction times. Rules and predictions were
committed before the first run.

**It mostly did not.** On AAPL and MSFT, within one second the price moved against
the maker by at least 1.4 times the spread it earned. Inventory skew cut the swings in
half-hour P&L by 60 to 86% at 10 us. Reacting in 1 ms instead of 10 us cost 0.15 to 3 cents
a share. It is one day, and history does not react to the maker's quotes.

## Twenty-six issues found composing this stack

Found by building, running and sanitizing the integration. Most were
invisible until the pieces were wired together, and one appeared only on
GitHub's multi-core CI hardware. Root cause and fix for each is in
[`BUGS_FOUND.md`](BUGS_FOUND.md). The first eleven:

1. Queue-full silently discarded unless explicitly counted
2. Drain-after-`stop()` could lose the tail of execution reports on the wrong join order
3. Design pressure to log inside the match callback — resisted at the composition boundary
4. A non-deterministic synthetic stream silently broke conservation testing
5. Every test used `assert()` — a no-op under this repo's own documented `-DNDEBUG` Release build; proved by deliberately breaking one and watching it still report "PASS"
6. `bench_pipeline` timed a fixed 200ms sleep as if it were pipeline throughput — the real number was off by ~10x
7. The feed integration path never actually exercised a sequence gap
8. `Pipeline::running_`, a plain `bool` read and written across threads — a genuine TSan-confirmed data race
9. `recv_by_order_`, an `unordered_map` raced across threads *and* leaked unboundedly — also TSan-confirmed
10. `run_market_maker_demo` read live book state from the wrong thread — a real TSan-confirmed race in code that was, at the time, brand new
11. The vendored `io-uring-queue`'s SQPOLL path lost 1,113 writes under real multi-core contention on GitHub's own CI runner — a weak retry-once-then-give-up path, invisible on a single-core dev sandbox, caught the first time this exact composition ran on real hardware

## Layout

```
tick-to-trade/
├── third_party/options-engine/
├── third_party/mpsc-queue/
├── third_party/io-uring-queue/
├── third_party/udp-multicast-receiver/
├── include/hft/
│   ├── pipeline.hpp          # orchestration: submit -> match -> drain -> log
│   ├── feed.hpp              # synthetic + pcap-style deterministic streams
│   ├── itch_adapter.hpp      # MoldUDP/ITCH bytes -> MarketDataMsg, via GapBuffer
│   ├── log_sink.hpp          # off-hot-path file logging
│   ├── itch50_match_replay.hpp # replays real executions to test matching
│   ├── ingress.hpp           # two senders into one engine: lanes or MPSC
│   ├── strategy_pipeline.hpp # feed + market maker on separate threads
│   ├── mm_study.hpp          # a maker replayed against a real NASDAQ day
│   ├── market_maker.hpp      # inventory-aware quoting, P&L, position limits
│   ├── load_test.hpp         # when messages are due, and time stamps
│   ├── risk_gate.hpp         # pre-trade limits and kill switch
│   └── check.hpp             # NDEBUG-independent test assertions
├── tools/
│   ├── run_pipeline.cpp
│   ├── run_feed_pipeline.cpp
│   └── run_market_maker_demo.cpp
├── bench/{bench_pipeline,bench_tick_to_trade}.cpp
├── tests/                    # 21 ctest suites + 1 CI-only negative test
├── docs/{design,strategy-notes,mm-study,mm-study-predictions}.md
├── BUGS_FOUND.md
├── BENCHMARK_RESULTS.md
└── LIMITATIONS.md
```

## Quantitative notes

[`docs/strategy-notes.md`](docs/strategy-notes.md) covers the
Avellaneda-Stoikov reasoning `market_maker.hpp` is built from, and is
explicit about the line between what's real (correct mechanics, tested
against a live matching engine) and what isn't (no calibrated
risk parameters, no live alpha signal, no claim of profit).

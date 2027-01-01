# Limitations

| Area | Current | Not claimed |
|------|---------|-------------|
| Feed | Real UDP multicast socket (`feed::MulticastReceiver`, SO_TIMESTAMPING) on a local group, verified end-to-end (`tests/test_live_multicast.cpp`, see BUGS_FOUND.md #13); also supports the original deterministic synthetic stream | A real exchange's actual multicast feed, co-lo wire latency, real packet loss/reordering under production conditions |
| Real exchange data | `replay_itch50`: spec-accurate NASDAQ ITCH 5.0 parsing, checked against a third-party implementation, at 1.5M-message scale, **and on a real day: Nasdaq BX 2019-12-30 (29.2M messages, 0 anomalies, book ends empty; the engine's full book -- 193 price levels' price/quantity/order count -- equals an independent reference at 8 checkpoints for AAPL and SPY)** | Matching on real data: a replay produces 0 fills, so the real-day runs (BX 2019-12-30, and **NASDAQ main venue 2020-01-30: 423M messages, AAPL/MSFT/TSLA full book == reference at 12 cut points, 52,745 levels**) validate book maintenance at real depth, not crossing. Which resting order trades is checked separately, see "Matching replay" below. The 65,536-order capacity on real data: no main-venue book reached it at those cut points. FIFO order *within* a price level (compared: price, total quantity, order count only). The live-multicast path's `ItchAdapter` keeps per-order state in an `unordered_map` (needed to map X/E/C to a remaining-size modify), so it allocates on the feed thread; it shares `itch50::Translator` with the replay path |
| Book size | The engine rests at most 65,536 live orders and 8,192 price levels per side (options-engine); replay detects either overflow and reports it (exit 4) | A liquid real symbol that exceeds either limit — use `--no-engine` for the reference book |
| Match | Full options-engine core | Multi-venue SOR |
| Log | Blocking `write()` by default; real `ioq::IOURingLogger` via `-DHFT_WITH_IOURING=ON` (see BUGS_FOUND.md #12) | Default build using io_uring with no opt-in step |
| Latency | Software pipeline throughput | NIC HW timestamp to exchange ACK |
| GapBuffer allocation | NUMA-node-bound, explicitly hugepage-backed via `-DHFT_WITH_NUMA=ON` (see BUGS_FOUND.md #14); independently verified against the kernel, not just the allocator's own return code | A measured cross-NUMA-node latency penalty — this sandbox has 1 node, same honest constraint as [cpp26-alloc](https://github.com/nisgemML/cpp26-alloc)'s own NUMA work |

- Matching stays single-threaded (options-engine contract)
- Logging never runs inside the match loop, in either sink configuration
- submit failure under load is visible (queue_full_rejects)
- Unpinned numbers are not wire latency
- The io_uring sink is opt-in, not default, specifically so the zero-extra-dependency
  build keeps working on any Linux box without liburing installed; CI builds and
  tests both configurations (see `.github/workflows/ci.yml`), so "opt-in" doesn't
  mean "untested"
- `tools/run_live_pipeline.cpp` / `tools/send_live_itch.cpp` prove the receive path
  (real socket, real kernel timestamps, real gap buffer) composes correctly — on a
  local multicast group (default `239.1.1.1` on `lo`), not a real exchange's network.
  Zero packet loss observed up to a 5,000-packet zero-delay burst in this environment;
  that is a statement about this specific test, not a latency or loss guarantee under
  real network conditions
- The NUMA-aware GapBuffer allocator is opt-in (`HFT_WITH_NUMA`), same reasoning as
  `HFT_WITH_IOURING`; CI builds and runs the real live two-process multicast path under
  it (`integration-numa`, `integration-numa-tsan`), not just a unit test in isolation
- `bench/bench_gapbuffer_numa.cpp` measures whether hugepage backing actually changes
  anything under realistic gap-recovery load (see BENCHMARK_RESULTS.md) — this sandbox's
  honest result is reported there, not assumed from the standalone cpp26-alloc number

## Two-sender pipeline

- `replay_itch50_strategy` runs it on a real ITCH book, but as fast as possible and without market impact: history does not react to the maker, and a trade the maker takes also happens to the historical order. It exercises the mechanics; it is not a backtest. The live multicast path is still separate.
- Fills are logged from a separate thread through a 65,536-entry queue. If the log falls further behind than that, quoting waits for it (`log_waits`).
- Results vary from run to run, because matching order between the two senders depends on timing.
- The maker is out of the market for one round trip each time it requotes.
- It requotes after any fill it sees, not on a price or queue-position signal.
- Expects at least one core each for the feed, engine and strategy threads. The engine spins when idle, so on one core it still gives correct results but runs very slowly.

## Risk gate and kill switch

- In use in `StrategyPipeline` only. `run_market_maker_demo` and the market-making study do not go through it.
- One symbol and one strategy. There are no limits across symbols or accounts.
- The price collar is measured from the last trade, the same price the maker quotes around. It catches a wrong spread, skew or price scale, but not a feed that is itself wrong.
- A quote already on its way when `kill()` is called still goes out, and is cancelled right after. It can fill in between.
- A kill cancels quotes. It does not trade out of the position that is left.
- The position is not saved. After a restart the gate starts from zero, and nothing is reconciled with an exchange.
- The comparison with the strategy's own position can only fire if there is another bug, so no test triggers it.
- The default limits are examples, not a recommendation.

## Load test (`load_test`)

- Software only. Messages are already in memory when they are due, so there is no network card, socket or kernel in the numbers.
- The feed thread sees every symbol, but only one symbol reaches the engine.
- The engine stands in for both our own book and the exchange, so "trade" includes matching the trade. It is not time to an exchange and back.
- Faster than 1x is a stress test, not a market that happened: gaps shrink, but nobody reacts to the higher speed.
- One 60-second window of one day, just after the open.
- Each run has about 450 trades, so p99 for trades rests on five of them and p99.9 is the largest one.
- Recorded under WSL2, where Windows can take a core away at any time. That shows in p99.9 and the maximum.

## Market-making study (`mm_study`)

- It is a replay, not a backtest: history does not react to our quotes, and a trade that fills us also fills the order it really filled. Fills are therefore too generous.
- One day, three large stocks, no fees or rebates, no hidden orders, and a fixed reaction time. See [docs/mm-study.md](docs/mm-study.md).

## Matching replay (`replay_itch50_match`)

- `C` executions (at a price other than the displayed one, such as in a cross) are counted but not checked.
- It checks which resting order trades, not order types, auctions or hidden liquidity. ITCH does not show the incoming order, so its price is taken from the execution.
- The engine ranks orders at a price by arrival in the feed. NASDAQ ranks them by order number, which differs when an order is displayed late: 503 of 82,291 TSLA executions on 2020-01-30. The feed does not say why those orders were displayed late.
- Real-data results cover AAPL, MSFT and TSLA on one NASDAQ day and AAPL and SPY on one BX day, from 09:30:30 to 15:59:00. The opening and closing crosses are left out.
- The bundled test files are synthetic and execute orders at random, so agreement on them is close to zero by construction. Only a real NASDAQ file gives a meaningful percentage.

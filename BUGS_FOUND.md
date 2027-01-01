# Bugs found during integration

Integration is where composition bugs appear. Record them here the same way
options-engine and io-uring-queue document component bugs.

## Integration session

### 1. Queue full is silent unless counted
**Symptom:** `MatchingEngine::submit` returns false under burst; easy to ignore.  
**Fix:** Pipeline increments `queue_full_rejects`; `test_backpressure` asserts rejects > 0 when engine is not started and >65536 messages are pushed.  
**Lesson:** Back-pressure must be a first-class metric, not a bool you discard.

### 2. Draining after `stop()` races if join order is wrong
**Symptom:** Losing tail execution reports if the drain thread exits before outbound is empty.  
**Fix:** Drain loop continues `poll_report` after `running_=false` until empty; `engine.stop()` joined before final stats snapshot.  
**Lesson:** `stop()` join on the engine thread is the happens-before edge — not sleep.

### 3. Logger on the match thread would violate OE hot-path contract
**Symptom:** Design pressure to log inside match callback.  
**Fix:** Dedicated drain thread owns all log I/O; match path only pushes `ExecutionReport`.  
**Lesson:** Preserve component invariants at the composition boundary.

### 4. Non-deterministic synthetic stream breaks conservation tests
**Symptom:** Random prices → two runs differ in fill counts.  
**Fix:** `make_synthetic_stream` is pure function of `(n, seed, mid, symbol)`.  
**Lesson:** Determinism is a prerequisite for pipeline-level conservation.

## Component bugs (already fixed upstream)

See:

- `third_party/options-engine/README.md` — 15 bugs found via differential testing / sanitizers / real multi-core hardware
- `third_party/io-uring-queue/README.md` — silent data-loss in flush / buffer reuse
- `third_party/mpsc-queue/proof/` — memory-ordering claims under TSan

## Still open (roadmap)

- True `recv_ns` from SO_TIMESTAMPING once UDP feed is adapted
- GapBuffer (~6MB) must be heap-allocated; stack local caused SIGSEGV in test_feed_adapter.
- `MarketMaker` (added this session — see `include/hft/market_maker.hpp`,
  `docs/strategy-notes.md`) demonstrates correct inventory/P&L mechanics
  against a real, tested implementation — it is not a calibrated strategy.
  No fitted \(\sigma, k, \gamma\), no adverse-selection model, no backtest
  harness. Those remain open, deliberately, as a separate and larger piece
  of work — see strategy-notes.md's "What this stack does not claim."

### 5. assert() compiled out under Release (-DNDEBUG)
**Symptom:** All tests used `assert()`. Default `CMAKE_BUILD_TYPE=Release` defines `NDEBUG`, so every CHECK was a no-op; ctest always "Passed" even with impossible conditions.  
**Fix:** `hft/check.hpp` CHECK/TEST_EXIT macros that always evaluate; CI Release job plus a deliberate-fail binary that must exit non-zero.  
**Lesson:** Composition-layer tests must not rely on assert() if the documented build is Release.

### 6. bench_pipeline timed a fixed 200ms sleep
**Symptom:** `run_stream` slept 40×5ms inside the timed region; reported throughput was dominated by sleep (~10× low).  
**Fix:** `submit_stream` + `wait_until_drained` (poll); bench reports submit-only and e2e separately.

### 7. feed path never exercised GapBuffer gaps
**Symptom:** sequential seq only; gap/duplicate paths untested in integration.  
**Fix:** `test_gap_injection` skips seq2, asserts on_gap, then fills gap and checks delivery order + duplicate drop.

### 8. Pipeline `running_` was a plain bool across threads
**Symptom:** `start`/`stop` wrote `running_` from the control thread while `drain_loop` read it on the drain thread — data race under the C++ memory model; TSan-visible and undefined behavior.  
**Fix:** `std::atomic<bool> running_` with acquire loads / release stores so stop's store synchronizes with the drain loop's load before join.  
**Lesson:** Any flag that crosses threads is an atomic (or mutex), even if "it usually works" on x86.

### 9. `recv_by_order_` — an unordered_map raced across threads, and leaked
**Symptom:** `submit_with_ts()` (control thread) writes `recv_by_order_[order_id]`; `on_fill()` (drain thread) reads/looks it up — a full STL container mutated and read from two threads with zero synchronization, worse than bug #8 (this one includes internal rehashing, not a single scalar). Invisible to every registered ctest: `Pipeline::submit()` always calls `submit_with_ts(msg, 0)`, and the write is gated on `recv_ns != 0`, so no test ever touched the racy code path — only `run_feed_pipeline` and `bench_tick_to_trade` (neither wired into ctest) pass a real timestamp. Confirmed directly under TSan on both tools. Also never erased anything, so the map grew unbounded for the life of the process — harmless for a short benchmark, a genuine leak for any long-running use.  
**Fix:** `std::mutex recv_mu_` guarding both the insert and the find/erase; entries erased on first use (trade-off: a partially-filled order's *later* fills no longer get a tick-to-trade sample, only its first — the more common definition of the metric anyway, and the honest cost of not leaking).  
**Fix, CI:** `run_feed_pipeline` and `bench_tick_to_trade` added directly to the ASan/TSan CI jobs (not just ctest), so this class of bug can't hide behind "the registered tests don't happen to exercise the racy path" again.  
**Lesson:** A side-table that isn't part of the SPSC-protected hot path is easy to forget needs its own protection — "the queues are lock-free and correct" doesn't extend automatically to bookkeeping built on top of them.

### 10. `run_market_maker_demo` read `OrderBook::best_quote()` from the wrong thread
**Symptom:** The demo's quote loop called `mkt_engine.book_for(symbol)->best_quote()` directly from its own thread while the engine's matching thread was still running — exactly the hazard `MatchingEngine::book_for()`'s own doc comment already warned about (added earlier, in options-engine itself, after `examples/recovery_demo.cpp` hit the same class of bug there). `docs/strategy-notes.md` even already said "book state: available via matching engine after stop (not concurrent-safe while running)" — this file was written before the doc that already contained the answer was checked. TSan caught it on the very first run of the tool under a sanitizer; no ctest entry touches this code path at all.  
**Fix:** Derive the quote's reference price only from `last_trade`, updated exclusively through the engine's own thread-safe `ExecutionReport`/SPSC channel — never touch `OrderBook` memory from a second thread while the engine is live.  
**Fix, CI:** `run_market_maker_demo` added to both the ASan and TSan "exercise non-ctest tools" steps.  
**Lesson:** A documented constraint in a doc file doesn't enforce itself — new code has to actually be checked against it, not just assumed to comply because it was written after the doc existed.

### 11. Vendored io-uring-queue's SQPOLL path lost writes on real multi-core CI
**Symptom:** `third_party/io-uring-queue`'s `IOURingLogger::log()` checks two different resources before submitting a write: whether this process's own buffer slot is free (handled correctly, blocks and retries), and separately whether `io_uring_get_sqe()` can get a submission-queue entry from the actual ring — that second check only got a single non-blocking drain attempt, then gave up. Every local dev/test run (single-core sandbox) passed clean. The first real run on GitHub's own multi-core CI runner — testing this exact vendored snapshot, composed into this exact repo — reported `1113 log() call failures` in SQPOLL mode, and the resulting file was short by exactly `1113 * sizeof(LogEntry)` bytes: not a flaky test, a real, reproducible gap that only real multi-core hardware exposed. Root cause: under SQPOLL, the kernel's own polling thread updates the SQ ring's actual state asynchronously — there's a real window where this process's own bookkeeping says "there's room" while the ring, still being drained by the kernel on its own schedule, genuinely isn't caught up yet.  
**Fix:** Gave the SQ-ring-full case the same blocking-retry treatment as the buffer-slot check right above it in the same function — keep waiting via the existing completion-wait helper until `io_uring_get_sqe()` succeeds or the ring is genuinely unrecoverable, instead of giving up after one weak attempt. Full detail in `third_party/io-uring-queue/docs/failure-modes-and-batching.md` §7.  
**Lesson:** vendoring a component doesn't mean its every code path has been exercised under every condition it will actually run under — a real CI run on genuinely different (multi-core) hardware than this repo's own development environment found a bug the vendored source's own prior single-core testing never could.

### 12. The README advertised io_uring logging; the pipeline only ever built the blocking path
**Symptom:** `include/hft/log_sink.hpp`'s own comment promised a `CMake option HFT_WITH_IOURING` to swap in `ioq::IOURingLogger`; that option did not exist anywhere in `CMakeLists.txt`. `grep -rn IOURingLogger` across the whole repo matched only that one comment — the vendored `third_party/io-uring-queue` (including the real, hard-won SQPOLL fix in bug #11 above) was never linked into this pipeline at all. The README's feature table listed "io_uring async logger" as if it were the active path; `LIMITATIONS.md` was more honest ("File sink on drain thread") but the inconsistency between the two was never resolved — this is exactly the "advertised vs. actually wired" gap a technical reviewer would find by grepping the source, not reading the prose.
**Fix:** Added the actual `HFT_WITH_IOURING` CMake option (`OFF` by default, so the zero-extra-dependency build keeps working everywhere); `IOURingLogSink` in `log_sink.hpp` wraps the real `ioq::IOURingLogger` behind the same four-method surface as `FileLogSink`, selected via a `LogSink` type alias so `Pipeline`'s own code needs no branching. `hft::LogEntry` and `ioq::LogEntry` are independently-defined but byte-identical 40-byte layouts; `convert_entry()` does an explicit field copy rather than a `reinterpret_cast`, so a future layout change in either struct fails to compile instead of silently aliasing.
**Verified, not just compiled:** ran `run_feed_pipeline` under both configurations with identical input and diffed the two 7,236-record output logs field-by-field, excluding `timestamp_ns` (which cannot match between two separate process runs by construction) — zero mismatches across every other field. Both configurations also pass the full test suite and run clean under TSan, including the specific tools (`run_feed_pipeline`, `bench_tick_to_trade`, `run_market_maker_demo`) that caught bugs #8-#10 above.
**Lesson:** a vendored dependency with its own real bug-fix history (bug #11) is still dead weight if nothing in the composing repo actually calls it — "we found and fixed a real bug in X" and "X is wired into this pipeline" are two separate claims, and only one of them was true here until now.

### 13. The first draft of the live-multicast tool repeated an already-documented bug, in the same file that documents it
**Symptom:** Writing `tools/run_live_pipeline.cpp` — the live `feed::MulticastReceiver` wiring this entry's own roadmap had listed as open — the first draft declared `feed::GapBuffer gap_buf(gcfg);` as a stack local in `main()`. Immediate segfault, zero output, not even the first `printf`, exit code 139. This is the *exact* ~6MB-stack-local issue already on record two paragraphs above this one in this same file's "Still open (roadmap)" section at the time, from `test_feed_adapter`'s own history — documenting a pitfall didn't stop it from almost happening again in new code written by someone who had, in principle, already read the file.
**Fix:** `auto gap_buf = std::make_unique<feed::GapBuffer>();`, matching the pattern `tools/run_feed_pipeline.cpp` already used correctly. One-line fix once caught; the point of this entry is that it needed catching at all.
**Verified, not just fixed:** ran the real end-to-end path — a separate `tools/send_live_itch.cpp` process emitting real MoldUDP64/ITCH packets over an actual UDP multicast socket (`239.1.1.1:15001` on `lo`, `SO_TIMESTAMPING` enabled) into `run_live_pipeline` — 5 repeated runs, byte-identical results every time (2,000/2,000 packets received and delivered, 0 parse errors, 1,591 fills), then a 5,000-packet burst with zero send delay to check for drops (none), then the same path again under ThreadSanitizer (clean). A new, single-process automated version (`tests/test_live_multicast.cpp`) now runs this for real on every CI push across Release/ASan/TSan, rather than relying on the two standalone tools being run by hand.
**Lesson:** a documented bug in a bugs-found file is a record, not a guardrail — it doesn't prevent the same mistake in a different file, written later, by someone (human or not) who hasn't specifically cross-checked new code against it. The actual guardrail is the test that now runs on every push, not the paragraph that explains what went wrong last time.

### 14. A real correctness bug in a different repo, found only by actually using it for something real
**Symptom:** Wiring [cpp26-alloc](third_party/cpp26-alloc)'s `alloc::numa::alloc_on_node` (NUMA-aware, explicitly hugepage-backed allocation) in to back `GapBuffer`'s real ~6MB backing storage — `-DHFT_WITH_NUMA=ON`, see `include/hft/numa_support.hpp` and `CMakeLists.txt` — the allocation failed outright with `BindFailed`, every time, on a structure that fit comfortably within the reserved hugepage budget.
**Root cause, found in the other repo, not this one:** `mbind()` requires its length argument aligned to the *governing* page size of the mapping — the real hugepage size (2MB on this hardware, read from `/proc/meminfo`, not hardcoded), not the regular 4KB page size, for a `MAP_HUGETLB` region. `cpp26-alloc`'s `alloc_on_node()` passed the raw, unaligned requested size straight through to `mbind()`. Its own test (`test_numa.cpp`) never caught this because the test region was exactly 2MB — accidentally already aligned. `GapBuffer` at ~5.97MB is not a multiple of 2MB, which is the ordinary case for any real structure, not an edge case.
**Fix (in `cpp26-alloc`, re-vendored here afterward):** round the `mbind()` length up to a multiple of the real hugepage size, queried from `/proc/meminfo` rather than assumed, only on the hugepage-backed path (the regular-page fallback needs no such alignment). Added a regression test there using a deliberately non-2MB-aligned size, so this specific failure mode can't silently return.
**Verified, not just fixed:** the fixed allocator correctly reports `hugepage_backed=1` for the real `GapBuffer` allocation, confirmed stable across 3 repeated full two-process live-multicast runs (`run_live_pipeline` + `send_live_itch`, 2,000/2,000 packets, 1,591 fills every time, identical to the non-NUMA path's results) and clean under TSan. CI (`integration-numa`, `integration-numa-tsan`) now exercises this exact path — real hugepages reserved, real `HFT_WITH_NUMA=ON` build, real live two-process multicast run — on every push.
**Lesson:** this is exactly the kind of bug a standalone unit test can miss by coincidence — a test input that happens to already satisfy an alignment constraint the code never actually enforces, passing not because the code is correct but because the test never exercised the constraint. It took a second, independent, real use of the same code (a genuinely differently-shaped allocation, in a different repo, for a different purpose) to find it. That's also the argument for actually wiring NUMA-aware allocation into something real instead of leaving it as a standalone utility nobody calls with a real workload — the bug was there in `cpp26-alloc` the whole time; nothing found it until something needed it for real.

### 15. The "ITCH 5.0" parser used across this portfolio doesn't read the real ITCH 5.0 layout
**Symptom:** none — which is the problem. Preparing to replay a real NASDAQ sample file (free daily dumps at `ftp://emi.nasdaq.com/ITCH/`), I read the official spec (TotalView-ITCH 5.0, v5.0 03/06/2015, section 4) instead of the vendored header's own comments, and compared offsets. Every message begins `type@0, stock locate@1 (2 bytes), tracking number@3 (2 bytes), timestamp@5 (6 bytes)`; an Add Order continues `order_ref@11, side@19, shares@20, stock@24, price@32` (36 bytes). The vendored `feed::ItchAddOrder::parse` (from udp-multicast-receiver) reads `timestamp@1, order_ref@7, side@15, shares@16, stock@20, price@28` — no locate/tracking fields, every field shifted four bytes. Its own header comment ("All message bodies start: type(1) + timestamp(6)"; "= 31 bytes + type = 36 - 1 = 35") didn't add up, and its `len < 36` check shows the 36-byte total was known while the offsets weren't. For one identical 36-byte message the spec-accurate parser reads order ref 123456789, side `B`, 100 shares, `AAPL`; the legacy parser reads order ref 6,646,221,234,952,470,528, side `0x07`, 1,540,166,978 shares and an empty symbol.
**Why nothing caught it:** every ITCH test in this portfolio feeds the parser bytes produced by the portfolio's *own* encoder (`make_mold_add_packet`), which writes the same simplified layout — so encoder and decoder agreed with each other and with nothing external. Two implementations sharing one wrong assumption is a self-consistency check, not a differential test, and that includes tests I wrote.
**Fix (this repo):** `include/hft/itch50.hpp` — spec-accurate decoders for `R/A/F/E/C/X/D/U`, an independent reference book, and an engine translator, used by `tools/replay_itch50.cpp`. Deliberately *not* patched into the vendored parser: that would silently change what every synthetic encoder and test across several repos means.
**Verified against something independent:** `tests/test_itch50_oracle.cpp` checks 1,214 messages / 10,327 field comparisons (including all-zero and all-max boundary vectors for every field width) against data generated by `scripts/gen_itch50_oracle.py` using the third-party `itchfeed` package — bytes packed with *its* `struct` format strings, expected values read back out of *its* parser. That library's formats independently reproduce the spec's message lengths (36/31/23/19/35/39). Mutation-checked, since a suite that passes first time proves little: pointing the price offset back at the legacy `+28` makes it fail 304 checks. A final assertion pins that the legacy parser does *not* agree on spec bytes, so any later fix to the vendored parser forces this entry to be revisited.
**Resolved upstream (later):** udp-multicast-receiver's parser now uses the spec layout, pinned by hand-typed golden byte vectors for A/D/X/E/U (checked to fail 11 assertions against the old decoder), and its encoders, tests and benchmarks were moved to the spec layout with it. The fixed version is vendored here; `make_mold_add_packet` and `bench_gapbuffer_numa` now emit spec bytes, and `test_itch50_oracle`'s final section — previously a tripwire asserting the vendored parser *disagreed* — now requires it to agree with `itch50.hpp` on every Add Order field of an oracle message. Every ITCH path in this repo (live multicast, synthetic feed, real-day replay) now reads NASDAQ's layout.
**Lesson:** "tested against a reference" is only as strong as the reference's independence from the thing under test.

### 16. The existing ItchAdapter would corrupt a real order book: partial cancel became a full cancel, executions and replaces were dropped
**Symptom:** reading the spec for #15 also showed what the messages *mean*. ITCH `X` (Order Cancel) is a **partial** cancel — "the number of shares being removed from the display size" (section 4.4.3); `E` and `C` reduce display shares cumulatively (4.4.1-2); `U` kills the original order and creates a new one under a new reference (4.4.5). `hft::ItchAdapter` maps `X` to a full `CancelOrder` and ignores `E`, `C` and `U`. Harmless on the synthetic feed (adds and deletes only), wrong on real data.
**Shown, not asserted:** making the new `Translator` behave the way the old adapter does (reductions become full cancels) makes the engine's ask level hold 290 shares where the independent model says 32, and the end-to-end test fails.
**Fix:** `Translator` emits `ModifyOrder(remaining)` for reductions (options-engine's `modify_order` keeps queue priority on a reduction — read in `order_book.cpp` before relying on it), `CancelOrder` when an order reaches zero, and cancel-plus-new for replaces, inheriting side and symbol. **Follow-up:** the live-multicast/synthetic path's `hft::ItchAdapter` kept its own wrong mapping until the upstream parser fix (#15) landed; it now delegates decoding and mapping to `itch50::Translator`, so there is one ITCH -> engine mapping in the repo. `test_feed_adapter` drives X, E, U, D and an unknown ref through the real GapBuffer into the adapter (29 checks); restoring the old "X = full cancel" behaviour fails 11 of them.

### 17. A scale test found what the unit tests structurally couldn't: real books outgrow the engine's fixed capacity
**Symptom:** the 3,004-message synthetic day (~330 resting orders) passed everything, and always would have. The first run at realistic size (1.5M messages, ~125K resting orders per symbol) did not: the reference book matched the independent Python model exactly, but the engine's book held 131,840 shares at the best bid against 255,960 expected — with zero fills and every message "processed".
**Root cause:** not an engine bug. `OrderBook::kMaxOrders` is 65,536 live orders per book, documented in options-engine's `LIMITATIONS.md`; adds beyond that cannot rest. The bug was in *my tool*: its first version printed a bare "engine book DISAGREES" — least useful on exactly the case it exists for, a liquid real symbol whose book is large.
**Fix:** `replay_itch50` now tracks peak resting orders against the engine's capacity, prints an explicit diagnosis (peak, capacity, message index where it first overflowed), reports `capacity_exceeded` in its JSON, and exits 4 (distinct from "disagrees" = 1). Covered by the end-to-end test through a capacity override hook.
**Validated in both regimes:** capped at 40,000 resting orders per symbol, 1.5M messages: engine and reference agree with Python's independent expectation exactly (59,523 / 55,607 at the touch; 550,137 messages through the real engine; 0 fills; 0.42 s). Uncapped: overflow detected at message 787,096, exit 4.
**Process lesson:** the larger lesson is about test *shape*, not the capacity constant — an invariant that holds at 330 orders can be silently false at 125,000, and only a test at the size the real data will have can say so.

### 18. A test harness that could pass on nothing
**Symptom:** found in the sibling repo fpga-itch-parser (its BUGS_FOUND.md #6): a crashed upstream step left an empty vector file and the test printed `0 ... checks, 0 failures` then PASS. `test_itch50_oracle` here had the same shape — an empty vector file would have printed PASS — and `scripts/real_day_check.sh` given a file that yields no messages would have computed a cut point of 0, which `replay_itch50` reads as "no limit", and re-run the whole file for every cell.
**Fix:** the oracle test exits 2 on an empty file (verified: empty and blank-line files are refused, the real vector file still passes 10,327 field checks); `real_day_check.sh` stops with an explicit message when the first pass reads no messages.
**Lesson:** "0 failures" and "everything passed" are different claims; a check is only evidence if it can fail for want of input too.

### 19. The engine's order index collapsed under sequential order ids
**Symptom:** found upstream in options-engine/lob-engine (its README bug #16) while measuring add/cancel cost against book depth. Its order-id index hashed with `(id * 2654435761) >> 32`, which is about `0.618 × id`, so consecutive ids land in overlapping adjacent slots. Delete re-probed the whole following cluster, O(cluster²). With 8,000 live orders a single cancel took **3.5 ms**, and 60,000 sequential ids formed one 60,000-slot probe cluster. This repo runs that exact engine.

*Correction (after the main-venue run):* an earlier version of this entry said the bug would be "fatal on a main-venue day" and that #17 had shown real main-venue books approaching capacity. Neither is established. #17's 125K-order books came from a *synthetic* scale test. On the real NASDAQ day (2020-01-30) no book reached capacity at any cut point. And in a real ITCH feed, order refs are assigned across *all* symbols, so one symbol's refs are not consecutive: other symbols' orders space them out, and the old hash's clustering depends on exactly that spacing. Its effect on real interleaved refs was never measured. What *is* established: consecutive ids, which the engine's own tests and benchmarks use, collapse it completely.
**Fix:** a Fibonacci top-bits hash and true single-pass backward-shift deletion, synced into `third_party/options-engine`. Cancel is ~55 ns flat to 60,000 live orders. The book also prefaults its 4.4 MiB at construction (previously ~500 page faults during its first 1M events). Upstream's `test_order_index` asserts the longest cluster stays small, and the old hash fails it with 60,000. Here: 9/9 tests under Release and ASan+UBSan, and `run_feed_pipeline` produces identical fills before and after.
**Lesson:** a correctness test (book equals reference) can pass on data that never reaches the regime where performance collapses. The structure needs its own test at its own worst case (`test_order_index`), not just a realistic one.

### 20. MoldUDP64 "handled" meant receive-side only: gaps were requested into a log line, tail loss was invisible, and session boundaries didn't exist
**Symptom:** auditing the feed path against the MoldUDP64 spec, not against its own tests, turned up five gaps between "decodes MoldUDP64" and "is a MoldUDP64 receiver":
1. **No recovery.** `GapBuffer` built a correct `RetransmitRequest`, and nothing sent it. `receiver`'s `on_retransmit` printed `[retx] requesting...`; `run_live_pipeline` didn't set one. A gap that both A/B lines missed was permanent. The header comments also said requests go "over TCP to port 1236"; MoldUDP64 re-requests are UDP datagrams answered with ordinary downstream packets (TCP replay is SoupBinTCP/GLIMPSE, a different service).
2. **Heartbeats never revealed a gap.** A heartbeat's sequence is the *next* sequence the server will send; `ingest()` counted heartbeats and returned without looking at it. Lose the last packets before the feed goes quiet and nothing notices until the next data packet — possibly minutes later, or never at session end.
3. **End of Session (count `0xFFFF`) was parsed as 65,535 messages:** `stat_messages` jumped by 65,535 per EOS packet, and an EOS arriving behind a gap was buffered as data.
4. **The session was checked once, then never again.** After a rollover (new session, sequence restarts at 1) every packet was `< next_expected` and silently dropped as a duplicate. Stray traffic from another session on the group was mixed into this one's sequence space.
5. **Buffering per packet made re-packetised retransmits unsafe.** Slots were keyed by a packet's first sequence and the flush only looked for a slot at exactly `next_expected`. A replay of [2..6] over a buffered original [5..8] left next_expected at 7 with the buffered packet sitting in slot 5 forever. Separately, closing one hole cleared the gap tracker even when a second hole remained, so the second hole was only requested if more data happened to arrive.

**Why nothing caught it:** every test drove `ingest()` with the shape of traffic the repo's own sender produces — data packets, heartbeats with sequence 0 (itself not spec-valid), one session, retransmits packetised exactly like the originals. The live test had zero loss. Same lesson as #15: tests that share the implementation's assumptions about the protocol are a self-consistency check.

**Fix:**
- `GapBuffer` rewritten around one per-message walk (`s < next` skip, `== next` deliver + flush, `> next` buffer) with **per-message slots**, so any overlap between originals and replays is just duplicates. Heartbeats and EOS update a sequence high-water mark and open gaps. EOS fires `OnEndOfSession` and `session_complete()` reports when everything before it has been delivered. Sessions are pinned (from config, or learned from the first packet); mismatches are dropped and counted, or — with `accept_session_change` — treated as a rollover that discards old state and fires `OnSessionChange`. Requests are bounded by the high-water mark (no asking for sequences that don't exist) and, once a reply has fully arrived, a remaining hole is requested immediately rather than after `retry_interval_ns`. New `expected_first_seq` lets a receiver that is up before session open recover a lost *first* packet instead of silently late-joining past it.
- `feed/retransmit_client.hpp`: the UDP re-request client. `MulticastReceiver::attach_retransmit_client()` polls its reply socket inside `run()`, so replies are ingested on the GapBuffer's own thread.
- `feed/rerequest_server.hpp`: a venue-side simulator (partial replies, wrong-session rejection, deliberate reply loss) for tests and `send_live_itch`.
- `run_live_pipeline [...] host:port`, `send_live_itch [...] drop_pct rerequest_port`, `receiver --rerequest host:port --from-start`.

**Verified:** `test_gap_buffer` 45 → 108 checks (tail loss via heartbeat, EOS, session pin/mismatch/rollover, re-packetised overlap in both directions, multi-hole, partial-reply pacing, window overflow recovered via retransmit, truncation). `test_retransmit` (real UDP on loopback): 3,000 messages with 10% line loss, tail loss, every third reply dropped and replies capped at ~18 messages — all recovered once, in order, content-checked. `live_retransmit` (ctest): real multicast with ~10% of packets never sent, 1000/1000 recovered in order through the full pipeline; clean under ASan+UBSan and TSan. Two-process `run_live_pipeline` + `send_live_itch` at 15% loss produces **1,591 fills — identical to the lossless run**. `bench_gapbuffer_numa` scattered-recovery p50 ~133 ns → ~47–80 ns per packet (copying a message, not a 1.5 KB slot); in-order `tick_to_trade_bench` within run-to-run noise.

**Found on the way, by the first run of the new live test:** the dropped packet was sequence 1. The buffer synced to the first packet it *saw* and never asked for 1 — hence `expected_first_seq`. `bench_gapbuffer_numa` had the same latent issue: its first shuffled packet is a random sequence, so it had always delivered 2,084 fewer messages than it sent (the 817,116 in BENCHMARK_RESULTS.md; 819,200 now).

**Still not done:** the order book does not yet react to `OnSessionChange` (a rollover should clear it — see `docs/loss-handling.md` §4), and a gap the server can no longer serve has no escalation beyond retrying.

### 21. Fill reports were silently dropped under sustained load
**Symptom:** with 1,000,000 synthetic events the engine made 768,825 matches but the drain thread received only about 300,000 reports. `MatchingEngine::on_execution` ignored the result of `try_push` when the 65,536-slot outbound queue was full. Nothing counted the loss, and the README claimed queue-full was "counted, not silently dropped".  
**Why nothing caught it:** every test and the documented benchmark run (30,000 events) produced fewer reports than the queue holds.  
**Fix:** the engine counts dropped reports (`reports_dropped()`), and `Pipeline` now makes it wait for space instead. The inbound queue then fills, so producers see back-pressure. Waiting is opt-in because it needs a separate thread that keeps reading: a caller that submits and polls on one thread could deadlock.  
**Also changed:** `Pipeline::stop()` told the drain thread to exit before stopping the engine. With a waiting engine that order could hang, so the engine now stops first.  
**Trade-off:** a slow log sink now slows matching. A lost fill means a wrong position, which is worse.  
**Test:** `no_lost_fills`, which fails without the fix.

### 22. `bench_pipeline` timed a 5ms sleep, a smaller repeat of #6
**Symptom:** `wait_until_drained` slept 5ms before returning, inside the timed region, while the benchmark's own comment said it contained no fixed sleep. At 30,000 events that was a large share of the total.  
**Fix:** removed. `stop()` already reads every remaining report. Throughput measured before #21 is not comparable either, because dropped reports were never logged.

### 23. The market maker forgot its own order after the first partial fill
**Symptom:** a resting bid for 100, filled by ten sells of 10, left the maker with a position of 10 instead of 100. `on_fill` stopped tracking an order when `rpt.leaves_qty == 0`, but that field is what the *aggressor* has left. For a resting order hit by a smaller one it is 0 on the first fill, so every later fill was treated as someone else's.  
**Effect:** wrong position and P&L, and a position limit checked against the wrong number. The 20,000-event demo reported 2,098 maker fills; with the fix it reports 4,890.  
**Why nothing caught it:** every test filled a resting order with a single report. The class comment warned about exactly this kind of confusion for `rpt.side`, but not for `leaves_qty`.  
**Fix:** the maker records each order's size and counts down its own remaining quantity.  
**Test:** `market_maker` case 7, and `strategy_pipeline`, which compares the maker's position with one derived from the engine's book.

### 24. Logging on the strategy thread stopped the market maker from quoting
**Symptom:** CI's io_uring job failed `strategy_pipeline` with "the maker actually traded". Across 60,000 feed events the maker sent between 0 and 4 quotes. Positions and fills were still correct.  
**Root cause:** the strategy thread logged each fill before moving on. With a slower log sink it was always working through old fills, so it almost never got to quote.  
**Why nothing caught it earlier:** with the default sink on a developer machine, logging was fast enough to hide it. It took a different sink on CI's hardware.  
**Fix:** a log thread fed by its own SPSC queue. `start()` also now returns only once the first quotes are in the market, so a short feed cannot finish before the maker begins.  
**Test:** `strategy_pipeline` runs with a log sink that is completely stalled and requires the maker to keep reacting to fills.

### 25. The engine's book was too small for a real AAPL day
**Symptom:** `replay_itch50_match` on NASDAQ 2020-01-30 agreed with 98.09% of AAPL executions, against 100% for MSFT, and the engine refused 11,006 orders.  
**Root cause:** the book held 4,096 price levels per side. AAPL's bid side reached 4,232 at 15:45, and from then on orders at new prices were refused.  
**Why nothing caught it earlier:** `replay_itch50` reported when a symbol exceeded the engine's order limit, but not its level limit, and the earlier AAPL runs compared books at three times of day that were all below it.  
**Fix:** 8,192 levels per side, and `replay_itch50` now checks both limits. With enough levels, AAPL agrees on 50,953 of 50,953 executions.  
**Test:** `itch50_replay_e2e` replays a book with too many levels and requires exit code 4. The engine's `test_order_book` builds and sweeps 5,000 levels on a side.

### 26. An order at a new price read every price level in the book

**Found by** the load test on real NASDAQ timing. At 100 times the speed the queue to the engine
filled, and 1,024 messages took about 2 ms to clear: 2 us each. The engine's own benchmarks said 50 ns.

**Cause:** the level search stopped only on a match, and an order at a price without a level matches
nothing. Those benchmarks used 200 levels or fewer. AAPL had 4,953 at the end of the test window.

**Wrong guess on the way:** the first suspect was the waiting loop, because a long run of PAUSE
instructions can make a hypervisor give the CPU away. Measuring how long a waiting thread takes to
notice a message (tens of ns, with PAUSE and without) ruled that out.

**Fix, upstream in lob-engine (#25 there):** use the sort order. Add and cancel at a new price near
the best, with 5,000 levels, went from 1,854 to 63 ns in `bench_deep_book` in a shared container.

**Result on the real data:** at 100x the engine's queue no longer fills, and p99 for queue and book fell
from 2,081 to 14 us. At 1x it fell from 46 to 11 us, but the total from when a message was due barely
changed, because most of that delay comes before the engine (README, load test).

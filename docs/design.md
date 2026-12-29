# Design

Preserve component invariants: no syscalls on match path; explicit queue full; logger off hot path.

```
Producer -> submit(MarketDataMsg) -> SPSC inbound
Engine thread -> match -> SPSC outbound
Drain thread -> poll_report -> log sink
```

Conservation requires pure event generation: make_synthetic_stream(seed, n, mid, symbol).

Stop: running_=false; engine.stop() joins; drain exhausts outbound; close sink. Sleep is not synchronization.

## Two senders (StrategyPipeline)

```
Feed thread ---> ingress ---> engine thread ---> SPSC outbound ---> strategy thread
                    ^                                                     |
                    +--------------- quotes and cancels ------------------+
                                                                          |
                                             log thread <--- SPSC log queue
```

**Why lanes by default.** The MPSC queue is a good fit when there are many
senders, or when arrival order across senders matters. Here there are two, and
one (cancels) is far more urgent than the other. In a shared queue a cancel
waits behind the feed's backlog. With lanes it waits for at most one feed
message. Lanes also avoid the shared cache line every MPSC producer writes to,
and need no node recycling.

**What the MPSC version needs on top of the queue.** The queue is intrusive and
unbounded. `MpscIngress` gives each sender a fixed ring of nodes, which bounds
the backlog. A popped node stays the queue's sentinel until a later pop returns
another node, so it is released then and not before.

**Avoiding deadlock.** The engine waits when the outbound queue is full. If the
strategy thread also waited, for ingress space, neither would move. So while it
cannot send, it keeps reading reports.

**A hard position limit.** Quotes go out only when none of the maker's orders
are live and no fill is unseen: cancel, wait until the engine has processed the
cancels (`completed()`), read every report made by then, then quote. The price
is one round trip without quotes.

**Shutdown.** Finish the feed, pull the quotes, stop the engine while the
strategy thread is still reading, then read what is left.

**Logging has its own thread.** The first version logged on the strategy
thread. With a slower log sink the maker spent the run logging old fills and
sent two to four quotes (BUGS_FOUND.md #24). A full log queue still makes the
strategy wait, since losing a fill record is worse, but that wait cannot
deadlock: the log thread depends only on the disk.

**Not solved.** Matching order between the two senders depends on timing, so unlike
the single-sender pipeline, two runs differ.

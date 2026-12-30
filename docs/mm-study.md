# Does a passive market maker keep the spread it earns?

A market maker buys at the bid and sells at the ask, so each fill starts out
ahead by half the spread. But it does not choose when it trades. Someone who
knows more picks it off just before the price moves. This study measures both
sides of that on one real NASDAQ day.

**Status:** rules fixed and tests passing. Predictions are in
[mm-study-predictions.md](mm-study-predictions.md), committed before the first
real run. Results are added below them, whatever they show.

## Data

NASDAQ TotalView-ITCH, 2020-01-30, AAPL, MSFT and TSLA, 09:30:30 to 15:59:00.
The auctions are left out.

## Rules, fixed before the first run

- **Quotes:** 100 shares a side at the best bid and best ask, never better.
  Post-only: a quote that would trade on arrival is refused.
- **Position limit:** 1,000 shares. A quote that could break it is not sent.
- **Skew:** either none, or the side that would grow the position backs off by
  4 x spread x position / limit. The other side stays at the best price. The 4
  was chosen in advance and is not tuned.
- **Reaction time:** 10 us, 100 us, 1 ms or 10 ms from an event to our quote
  reaching the book. It covers seeing, deciding and sending. The old quote stays
  live, and can be hit, until then.
- **What the maker knows:** the displayed book and its own fills up to that
  moment. Nothing later, and no signal.

## When does a quote fill?

- NASDAQ traded an order that ranks behind ours: a worse price, or the same price
  and a higher order number. That is the rule NASDAQ followed in 213,331 of
  213,331 executions ([BENCHMARK_RESULTS.md](../BENCHMARK_RESULTS.md)).
- A new order arrived at a price that reaches our quote.

We never get more shares than that event traded.

## Splitting the P&L

For each fill, with `m` the middle of the best bid and ask:

| Part | Meaning |
|---|---|
| Spread | how much better than `m` we traded |
| Adverse selection | how `m` moved in the next 1 second |
| Carry | how `m` moved from then until the end |

These add up to cash plus the final position valued at `m`. The two sides are
computed separately in integers, and the program fails if they differ at all.

## What will be compared

1. P&L and its three parts, for each stock.
2. With skew against without.
3. The four reaction times.
4. The P&L of each half hour. One total from one day can hide one lucky hour.

## What this cannot show

- **That the strategy makes money.** It is one day and three large stocks.
- **Our effect on the market.** History does not react. A trade that fills us also
  fills the order it really filled, so our fills are too generous.
- **Fees and rebates.** They are left out. The P&L per share shows how large a
  rebate would be needed to break even.
- **Hidden orders.** Trades against them do not fill us.
- **A varying reaction time.** Real delays are random, and longest when it is busy.

## How it is tested

`tests/test_mm_study.cpp` checks worked examples by hand, then runs a random
market where our quotes are also real orders in the matching engine. Every fill
must be the same in both. Breaking a rule on purpose (queue position, delay,
position limit, any part of the P&L) makes a test fail.

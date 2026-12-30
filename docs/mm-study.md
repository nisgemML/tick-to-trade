# Does a passive market maker keep the spread it earns?

A market maker buys at the bid and sells at the ask, so each fill starts out
ahead by half the spread. But it does not choose when it trades. Someone who
knows more picks it off just before the price moves. This study measures both
sides of that on one real NASDAQ day.

**Answer: no, not in this setup.** On AAPL and MSFT the price moved against the
maker within one second by at least 1.4 times the spread it had earned. On TSLA
the fastest maker kept a little of the spread and lost it on inventory instead. Seven of the eight
makers lost money on TSLA, and all eight on AAPL and MSFT.

The rules below and the [predictions](mm-study-predictions.md) were committed
before the first real run (`5422cc5`, `ab5b492`). The full output is in
[mm-study-output.txt](mm-study-output.txt).

## Results

At the fastest reaction, 10 us, before fees and rebates:

| | Skew | Shares | Spread | Adverse, 1 s | Carry | P&L | Cents/share |
|---|---|---:|---:|---:|---:|---:|---:|
| AAPL | no | 395,580 | $5,663 | -$8,028 | -$1,413 | **-$3,778** | -0.96 |
| AAPL | yes | 312,715 | $4,435 | -$6,138 | -$1,064 | **-$2,767** | -0.88 |
| MSFT | no | 976,946 | $6,443 | -$10,367 | -$3,152 | **-$7,076** | -0.72 |
| MSFT | yes | 794,039 | $5,266 | -$8,370 | -$1,280 | **-$4,384** | -0.55 |
| TSLA | no | 313,841 | $40,892 | -$37,504 | -$7,170 | **-$3,783** | -1.21 |
| TSLA | yes | 235,013 | $28,688 | -$26,287 | -$1,145 | **+$1,257** | +0.53 |

P&L in cents per share, by reaction time:

| | Skew | 10 us | 100 us | 1 ms | 10 ms |
|---|---|---:|---:|---:|---:|
| AAPL | no | -0.96 | -1.49 | -1.30 | -1.51 |
| AAPL | yes | -0.88 | -1.02 | -1.09 | -1.28 |
| MSFT | no | -0.72 | -0.74 | -0.87 | -0.97 |
| MSFT | yes | -0.55 | -0.64 | -0.73 | -0.78 |
| TSLA | no | -1.21 | -2.59 | -4.21 | -4.71 |
| TSLA | yes | +0.53 | -3.60 | -4.50 | -4.27 |

## The predictions, scored

1. **Small loss, about 0.2 cents a share on AAPL and MSFT. Right direction, wrong
   size.** They lost 0.96 and 0.72. Adverse selection did not cost "slightly more"
   than the spread. It cost about one and a half times as much.
2. **TSLA worst, losing 1 cent a share or more. Right number, wrong reason.** The
   prediction was that its wider spread would not cover its bigger moves. Over one
   second it did: TSLA is the only one of the three where adverse selection cost
   less than the spread earned (0.92 of it). The loss came from inventory.
3. **Skew mostly lowers risk. Supported.** The standard deviation of half-hour P&L
   fell from $724 to $115 on AAPL, $647 to $256 on MSFT and $4,512 to $616 on TSLA.
   P&L also improved in all three at 10 us, but see the TSLA note below.
4. **1 ms worse than 10 us by 0.1 cents on AAPL and MSFT and 0.5 on TSLA. Supported,
   and TSLA was far worse than predicted.** Without skew the gaps were 0.35, 0.15
   and 3.0 cents.

## Three things the totals hide

**The one profit is mostly one half hour.** Without skew, TSLA lost $12,745 in the
first 30 minutes and made $8,962 in the rest of the day. With skew it lost only
$1,355 at the start but made just $2,611 afterwards. So skew helped by avoiding one
bad stretch, and cost money the rest of the time. One day cannot say which matters
more. This split was looked at after the results, so it is a question for another
day of data, not a finding.

**Being slow shows up in the spread, not in the price move afterwards.** On AAPL,
going from 10 us to 1 ms cut the spread earned from 1.43 to 0.52 cents a share,
while the move after the fill got smaller. By the time the old quote is hit, the
price has already moved.

**Slower is not always worse.** AAPL without skew did worse at 100 us than at 1 ms.
With four settings on one day, differences that small should not be read closely.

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

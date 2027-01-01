#!/usr/bin/env python3
"""Writes a synthetic ITCH 5.0 file in which executions follow price-time priority and messages
come in bursts, for testing tools/load_test without a real file. NOT market data.
Usage: gen_itch50_fifo.py OUT.itch [EVENTS=30000] [EVENTS_PER_SECOND=100000]"""
import random, struct, sys

out   = sys.argv[1]
n     = int(sys.argv[2]) if len(sys.argv) > 2 else 30_000
rate  = float(sys.argv[3]) if len(sys.argv) > 3 else 100_000
rnd   = random.Random(11)
ts    = 34_200_000_000_000
NAMES = {1: b"SYNA    ", 2: b"SYNB    "}
MID   = 1_000_000                                            # $100, in 1/10,000 dollars
books = {loc: {"B": {}, "S": {}} for loc in NAMES}           # side -> price -> [[ref, shares], ...] oldest first
ref   = 0

with open(out, "wb") as f:
    def put(kind, loc, body):
        m = kind + struct.pack(">HH", loc, 0) + ts.to_bytes(6, "big") + body
        f.write(struct.pack(">H", len(m)) + m)

    def add(loc, side):
        global ref
        ref += 1
        # Never crosses: bids stay below the middle, asks above.
        px     = MID + (100 if side == "S" else -100) * rnd.randint(1, 30)
        shares = 100 * rnd.randint(1, 5)
        books[loc][side].setdefault(px, []).append([ref, shares])
        put(b"A", loc, struct.pack(">Q", ref) + side.encode() + struct.pack(">I", shares) + NAMES[loc] + struct.pack(">I", px))

    for loc, name in NAMES.items():
        put(b"R", loc, name + bytes(20))
    for loc in NAMES:
        for side in "BS":
            for _ in range(200):
                ts += 1_000
                add(loc, side)

    burst = 0
    for _ in range(n):
        if burst == 0:                                       # a burst, then a pause that keeps the average rate
            burst = rnd.choice([1, 1, 2, 5, 40])
            ts += int(rnd.expovariate(rate / 9.8) * 1e9)
        burst -= 1
        ts  += rnd.randint(20, 400)
        loc  = rnd.choice(list(NAMES)); side = rnd.choice("BS"); book = books[loc][side]
        x, orders = rnd.random(), sum(map(len, book.values()))
        if x < 0.45 or orders < 50:
            add(loc, side)
        elif x < 0.55:                                       # the oldest order at the best price trades
            px = max(book) if side == "B" else min(book)
            first = book[px][0]
            shares = rnd.randint(1, first[1])
            put(b"E", loc, struct.pack(">QIQ", first[0], shares, 1))
            first[1] -= shares
            if first[1] == 0:
                book[px].pop(0)
                if not book[px]: del book[px]
        else:                                                # any order is deleted
            px = rnd.choice(list(book)); i = rnd.randrange(len(book[px]))
            put(b"D", loc, struct.pack(">Q", book[px].pop(i)[0]))
            if not book[px]: del book[px]

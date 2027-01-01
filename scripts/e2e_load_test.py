#!/usr/bin/env python3
"""Runs tools/load_test on a generated file. It checks the checks, not the speed:
the machine running this may be slow or busy. Usage: e2e_load_test.py LOAD_TEST TEST_DATA_DIR"""
import os, re, subprocess, sys, tempfile

tool, data = sys.argv[1:3]
here = os.path.dirname(os.path.abspath(__file__))

def run(*args):
    p = subprocess.run([tool, *args], capture_output=True, text=True, timeout=120)
    return p.returncode, p.stdout + p.stderr

def expect(name, ok, text):
    print(("ok    " if ok else "FAIL  ") + name)
    if not ok: print(text); sys.exit(1)

def row(text, name):       # samples, p50, p99, p99.9, max
    return [int(x) for x in re.search(r"x " + re.escape(name) + r"  +(\d+) +(\d+) +(\d+) +(\d+) +(\d+)", text).groups()]

with tempfile.TemporaryDirectory() as d:
    f = os.path.join(d, "fifo.itch")
    subprocess.run([sys.executable, os.path.join(here, "gen_itch50_fifo.py"), f, "60000"], check=True)

    code, out = run(f, "SYNA", "--speeds", "1,4", "--check-book")
    expect("plays at two speeds and the book matches", code == 0 and " 0 differ" in out, out)
    book, pickup = row(out, "book"), row(out, "book, from pickup")
    in_window = int(re.search(r"book: (\d+) of them", out).group(1))
    expect("every message is measured", book[0] == pickup[0] == in_window > 5000, out)
    expect("counting from when it was due is never shorter", all(a >= b for a, b in zip(book[1:], pickup[1:])), out)
    expect("so are its parts", row(out, "  feed")[0] == row(out, "  engine")[0] == in_window >= row(out, "  notice")[0], out)
    work, both = row(out, "  engine, working"), row(out, "  engine")
    expect("the engine's work is not zero and not more than work and waiting", work[0] == in_window and 0 < work[1] <= both[1] + 200, out)
    expect("trades are measured", row(out, "trade")[0] > 100, out)

    code, out = run(f, "SYNA", "--speeds", "2", "--runs", "3", "--no-pause", "--prefetch")
    expect("several runs, waiting without PAUSE", code == 0 and out.count("x book ") == 1, out)

    code, out = run(f, "SYNA", "--speeds", "1", "--stall-us", "50000")
    expect("a 50 ms stall is noticed", code == 0 and row(out, "book")[4] >= 45_000_000, out)

    code, out = run(f, "SYNA", "--speeds", "1000000")
    expect("falling behind is reported", code == 0 and "FELL BEHIND" in out, out)

    # Executions in this file hit random orders, so the engine must disagree.
    code, out = run(os.path.join(data, "synth_day.itch"), "SYNA", "--speeds", "100", "--check-book")
    expect("a wrong book fails the check", code == 1 and "A CHECK FAILED" in out, out)

    expect("unknown symbol", run(f, "NOPE")[0] == 3, "")
    expect("bad usage", run(f, "SYNA", "--speeds", "0")[0] == 2, "")

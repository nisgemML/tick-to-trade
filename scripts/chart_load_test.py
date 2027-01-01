#!/usr/bin/env python3
"""Draws docs/load-test-{light,dark}.svg from docs/load-test-before.txt and docs/load-test.txt:
the slowest 1% of "engine" (queue and book) at each speed, before and after BUGS_FOUND.md #26.
Usage: scripts/chart_load_test.py"""
import math, re
from pathlib import Path

DOCS = Path(__file__).resolve().parent.parent / "docs"
THEMES = {"light": {"ink": "#1f2328", "muted": "#59636e", "grid": "#d1d9e0", "before": "#b3261e", "after": "#1955a5"},
          "dark":  {"ink": "#f0f6fc", "muted": "#9198a1", "grid": "#3d444d", "before": "#ff7b72", "after": "#79b8ff"}}
W, H, L, R, T, B = 800, 400, 76, 150, 64, 46


def p99(path: Path, section: str) -> dict[int, int]:
    """Speed -> p99 in ns of the "engine" rows in one section of a recorded run."""
    part = path.read_text().split(section, 1)[1].split("\n== ", 1)[0]
    rows = re.findall(r"^ *(\d+)x   engine +\d+ +\d+ +(\d+) ", part, re.M)
    return {int(speed): int(v) for speed, v in rows}


def label(ns: float) -> str:
    return f"{ns / 1e6:.1f} ms" if ns >= 1e6 else f"{ns / 1e3:.0f} µs"


def draw(c: dict, before: dict, after: dict) -> str:
    speeds = sorted(after)
    assert sorted(before) == speeds, "the two runs must cover the same speeds"
    lo, hi = 3.7, 6.6                                        # log10 of 5 us and 4 ms
    x = lambda s: L + (W - L - R) * speeds.index(s) / (len(speeds) - 1)
    y = lambda v: T + (H - T - B) * (hi - math.log10(v)) / (hi - lo)
    t = lambda px, py, s, size, fill, anchor="start", weight=400: (
        f'<text x="{px:.1f}" y="{py:.1f}" font-size="{size}" fill="{fill}" text-anchor="{anchor}" font-weight="{weight}">{s}</text>')
    out = [t(0, 20, "Slowest 1% of messages, queue and order book", 18, c["ink"], weight=600),
           t(0, 42, "AAPL, real NASDAQ messages just after the open. Each gridline is 10 times the one below.", 14, c["muted"])]
    for v in (1e4, 1e5, 1e6):
        out += [f'<line x1="{L}" x2="{W - R}" y1="{y(v):.1f}" y2="{y(v):.1f}" stroke="{c["grid"]}"/>',
                t(L - 10, y(v) + 5, label(v).replace(".0", ""), 14, c["muted"], "end")]
    for s in speeds:
        out.append(t(x(s), H - 20, f"{s}x", 14, c["muted"], "middle"))
    out.append(t((L + W - R) / 2, H - 2, "playback speed", 14, c["muted"], "middle"))
    for name, data in (("before", before), ("after", after)):
        pts = " ".join(f"{x(s):.1f},{y(data[s]):.1f}" for s in speeds)
        out.append(f'<polyline points="{pts}" fill="none" stroke="{c[name]}" stroke-width="2.5" stroke-linejoin="round"/>')
        out += [f'<circle cx="{x(s):.1f}" cy="{y(data[s]):.1f}" r="4" fill="{c[name]}"/>' for s in speeds]
        end = speeds[-1]
        out += [t(x(end) + 14, y(data[end]) + 2, label(data[end]), 20, c["ink"], weight=700),
                t(x(end) + 14, y(data[end]) + 20, f"{name} the fix", 14, c["muted"])]
        out.append(t(x(speeds[0]) + 8, y(data[speeds[0]]) - 12, label(data[speeds[0]]), 14, c["ink"], "start", 600))
    font = "-apple-system, 'Segoe UI', Helvetica, Arial, sans-serif"
    return f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" font-family="{font}">{"".join(out)}</svg>\n'


if __name__ == "__main__":
    old = p99(DOCS / "load-test-before.txt", "== 2. The same, waiting without PAUSE")
    new = p99(DOCS / "load-test.txt", "== 1. Each thread on its own core")
    for theme, colors in THEMES.items():
        (DOCS / f"load-test-{theme}.svg").write_text(draw(colors, old, new))
    print("before", old, "\nafter ", new)

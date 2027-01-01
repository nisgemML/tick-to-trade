#!/usr/bin/env bash
# Records how the pipeline behaves under real load in docs/load-test.txt.
# Usage: scripts/record_load_test.sh <NASDAQ file.gz> [SYMBOL]   (after a Release build in build/)
# Takes about fifteen minutes. Plug the laptop in and close other programs.
set -eu
cd "$(dirname "$0")/.."
FILE="${1:?usage: scripts/record_load_test.sh <file.gz> [SYMBOL]}"; SYM="${2:-AAPL}"
START=34230000000000      # 09:30:30, after the opening cross
[ -r "$FILE" ] || { echo "cannot read $FILE"; exit 1; }

# One CPU from each of four physical cores. CPU 0 often has other work to do, so it is
# left out if there is a choice, and otherwise gets the log thread, which can wait.
CPUS=$(python3 - <<'PY'
import glob, os
seen, first = set(), []
allowed = os.sched_getaffinity(0)
for c in sorted(allowed):
    try: s = open(f"/sys/devices/system/cpu/cpu{c}/topology/thread_siblings_list").read().strip()
    except OSError: s = str(c)
    if s not in seen: seen.add(s); first.append(c)
if len(first) >= 4: first = (first[1:] + first[:1])[:4]
print(",".join(map(str, first)) if len(first) == 4 else "")
PY
)
OUT=docs/load-test.txt
run() { gzip -dc "$FILE" 2>/dev/null | ./build/load_test - "$SYM" --start-ns $START --seconds 60 "$@"; }
{
    echo "Load test (tools/load_test.cpp), $(date +%Y-%m-%d), $(basename "$FILE")"
    grep -m1 "model name" /proc/cpuinfo | sed 's/.*: //'
    echo "$(g++ --version | head -1), Linux $(uname -r), $(nproc) CPUs"
    grep -qi microsoft /proc/version && echo "WSL2: not isolated"
    echo "clock: $(cat /sys/devices/system/clocksource/clocksource0/current_clocksource 2>/dev/null || echo unknown)"
    echo
    if [ -n "$CPUS" ]; then
        echo "== 1. Each thread on its own core"
        run --check-book --speeds 1,10 --runs 3 --cpus "$CPUS"
        echo
        echo "== 2. The same, waiting without PAUSE"
        run --speeds 1,2,5,10,20,50,100 --runs 3 --cpus "$CPUS" --no-pause
        echo
        echo "== 3. Without PAUSE, threads not pinned"
        run --speeds 1,10 --runs 3 --no-pause
    else
        echo "== Fewer than four physical cores: threads not pinned"
        run --check-book --speeds 1,2,5,10,20,50,100 --runs 3
    fi
} 2>&1 | tee "$OUT.tmp"
[ "${PIPESTATUS[0]}" = 0 ] || { echo "STOP: the load test failed, $OUT not written"; rm -f "$OUT.tmp"; exit 1; }
mv "$OUT.tmp" "$OUT"

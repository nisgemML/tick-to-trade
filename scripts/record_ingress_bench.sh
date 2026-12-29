#!/usr/bin/env bash
# Runs bench_ingress and appends the raw output, with the machine it ran on, to
# BENCHMARK_RESULTS.md. Usage: scripts/record_ingress_bench.sh <build_dir> [runs]
set -euo pipefail
BUILD="${1:?usage: record_ingress_bench.sh <build_dir> [runs]}"
RUNS="${2:-5}"
OUT="$("$BUILD/bench_ingress" "$RUNS")"
ENVIRONMENT="host: Linux"
grep -qi microsoft /proc/version && ENVIRONMENT="host: WSL2"
{
    printf '\n## Two senders: lanes vs MPSC (`bench_ingress %s`)\n\n' "$RUNS"
    printf '%s, %s, %s, threads not pinned, %s.\n\n' \
        "$(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | xargs)" \
        "$ENVIRONMENT" "$(g++ --version | head -1)" "$(date +%F)"
    printf '```\n%s\n```\n\n' "$OUT"
    printf '"Feed busy" is the case that decides the default: a cancel sent while the\n'
    printf 'feed has a backlog. See docs/design.md, "Two senders".\n'
} >> BENCHMARK_RESULTS.md
echo "$OUT"

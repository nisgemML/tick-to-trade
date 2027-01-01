#!/usr/bin/env bash
# Records what the risk gate costs on this machine in docs/risk-gate-bench.txt.
# Usage: scripts/record_risk_bench.sh [cpu]    (after a Release build in build/)
set -euo pipefail
cd "$(dirname "$0")/.."
CPU="${1:-2}"
{
    echo "Cost of the risk gate (bench/bench_risk_gate.cpp), $(date +%Y-%m-%d)"
    grep -m1 "model name" /proc/cpuinfo | sed 's/.*: //'
    echo "$(g++ --version | head -1), Linux $(uname -r)"
    if grep -qi microsoft /proc/version; then echo "WSL2: pinned to CPU $CPU, not isolated"
    else echo "pinned to CPU $CPU; isolated CPUs: $(cat /sys/devices/system/cpu/isolated | grep . || echo none)"; fi
    for i in 1 2 3; do echo; ./build/bench_risk_gate "$CPU"; done
} > docs/risk-gate-bench.txt.tmp
mv docs/risk-gate-bench.txt.tmp docs/risk-gate-bench.txt
cat docs/risk-gate-bench.txt

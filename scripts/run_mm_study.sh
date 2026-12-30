#!/usr/bin/env bash
# Runs the market-making study on a full NASDAQ file.
# Usage: scripts/run_mm_study.sh <file.gz> [build_dir]
# Refuses to run until the predictions are committed.
set -euo pipefail
cd "$(dirname "$0")/.."
FILE="${1:?usage: scripts/run_mm_study.sh <file.gz> [build_dir]}"
BUILD="${2:-build}"
P=docs/mm-study-predictions.md
if ! git ls-files --error-unmatch "$P" >/dev/null 2>&1 || ! git diff --quiet HEAD -- "$P"; then
    echo "Write your predictions in $P and commit them first."; exit 1
fi
echo "predictions committed: $(git log -1 --format='%h %ad' --date=iso -- "$P")"
for s in AAPL MSFT TSLA; do
    gzip -dc "$FILE" | "$BUILD/mm_study" - "$s" --start-ns 34230000000000 --stop-ns 57540000000000 > "mm_study_$s.txt" 2>&1 &
done
wait
cat mm_study_AAPL.txt mm_study_MSFT.txt mm_study_TSLA.txt

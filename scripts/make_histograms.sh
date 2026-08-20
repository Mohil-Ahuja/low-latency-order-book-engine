#!/usr/bin/env bash
# Produces a matched pair of latency histograms -- optimized book and naive
# book on identical feeds -- for the published results page. The two runs use
# the same seed and rate so the only difference is the book.
set -uo pipefail
BUILD=${BUILD:-build/release}
OUT=${OUT:-bench/out}
RATE=${RATE:-200000}
DURATION=${DURATION:-5}
mkdir -p "$OUT"

for BOOK in fast naive; do
    "$BUILD/src/bookengine" --queue spsc --book "$BOOK" --rx recvmmsg \
        --symbols 64 --idle-timeout 2 --csv "$OUT/hist-$BOOK.csv" \
        > "$OUT/hist-$BOOK.log" 2>&1 &
    sleep 1
    "$BUILD/src/feedsim" --rate "$RATE" --duration "$DURATION" --symbols 64 \
        --seed 0x5EED1234ABCD0001 > /dev/null 2>&1
    wait
    echo "$BOOK: $(wc -l < "$OUT/hist-$BOOK.csv") buckets, p50 $(awk '/book-apply/{f=1} f&&/^p50/{print $2; exit}' "$OUT/hist-$BOOK.log") ns"
done

#!/usr/bin/env bash
# Sweeps the message rate to find where the engine stops keeping up.
#
# The receive-backend comparison is meaningless until datagrams actually queue:
# if the engine drains the socket faster than packets arrive, every receive
# returns exactly one datagram and the batching backends have nothing to batch.
# This finds the rate at which that stops being true.
set -uo pipefail

BUILD=${BUILD:-build/release}
OUT=${OUT:-bench/out}
RX=${RX:-recvmmsg}
DURATION=${DURATION:-4}
SYMBOLS=${SYMBOLS:-64}
mkdir -p "$OUT"

printf '%10s %12s %10s %8s %8s %8s %10s\n' \
    rate achieved batch kdrops qdrops gaps p50
for RATE in "$@"; do
    "$BUILD/src/bookengine" --queue spsc --book fast --rx "$RX" \
        --symbols "$SYMBOLS" --idle-timeout 2 \
        --dump "$OUT/rate-$RATE.book" > "$OUT/rate-$RATE.log" 2>&1 &
    sleep 1
    "$BUILD/src/feedsim" --rate "$RATE" --duration "$DURATION" \
        --symbols "$SYMBOLS" --dump "$OUT/rate-truth.book" \
        > "$OUT/rate-$RATE-sim.log" 2>&1
    wait

    achieved=$(grep -oP 'achieved rate\s*:\s*\K[0-9]+' "$OUT/rate-$RATE-sim.log" || echo 0)
    batch=$(grep -oP 'mean batch \K[0-9.]+' "$OUT/rate-$RATE.log" || echo 0)
    kdrops=$(grep -oP 'kernel drops\s*:\s*\K[0-9]+' "$OUT/rate-$RATE.log" || echo 0)
    qdrops=$(grep -oP 'queue-full drops\s*:\s*\K[0-9]+' "$OUT/rate-$RATE.log" || echo 0)
    gaps=$(grep -oP 'sequence gaps\s*:\s*\K[0-9]+' "$OUT/rate-$RATE.log" || echo 0)
    p50=$(awk '/book-apply/{f=1} f&&/^p50/{print $2; exit}' "$OUT/rate-$RATE.log")

    printf '%10s %12s %10s %8s %8s %8s %10s\n' \
        "$RATE" "$achieved" "$batch" "$kdrops" "$qdrops" "$gaps" "${p50:-?}"
done

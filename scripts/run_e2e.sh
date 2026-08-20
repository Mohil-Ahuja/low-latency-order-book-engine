#!/usr/bin/env bash
# End-to-end run: start the engine, publish a feed at it, then verify that the
# reconstructed book matches the simulator's ground truth exactly.
#
# The comparison is the point. Latency numbers from an engine that rebuilds the
# book incorrectly are worthless, so correctness is established first and the
# timings are only reported if the books agree.
set -uo pipefail

BUILD=${BUILD:-build/release}
OUT=${OUT:-bench/out}
RATE=${RATE:-200000}
DURATION=${DURATION:-5}
SYMBOLS=${SYMBOLS:-64}
QUEUE=${QUEUE:-spsc}
BOOK=${BOOK:-fast}
DROP_RATE=${DROP_RATE:-0}
SEED=${SEED:-0x5EED1234ABCD0001}

mkdir -p "$OUT"

bash "$(dirname "$0")/enable_multicast_lo.sh" >/dev/null 2>&1 || {
    echo "WARNING: could not enable multicast on lo; run as root." >&2
}

echo "=== engine (queue=$QUEUE, book=$BOOK) ==="
"$BUILD/src/bookengine" \
    --queue "$QUEUE" \
    --book "$BOOK" \
    --symbols "$SYMBOLS" \
    --idle-timeout 2 \
    --dump "$OUT/engine.book" \
    --csv "$OUT/latency-$QUEUE-$BOOK.csv" \
    > "$OUT/engine-$QUEUE-$BOOK.log" 2>&1 &
ENGINE_PID=$!

# Let the engine join the multicast group before anything is published;
# a receiver that joins late misses the head of the stream and would report
# a sequence gap that the feed never actually had.
sleep 1

echo "=== feedsim (rate=$RATE msg/s, ${DURATION}s, drop=$DROP_RATE) ==="
"$BUILD/src/feedsim" \
    --rate "$RATE" \
    --duration "$DURATION" \
    --symbols "$SYMBOLS" \
    --seed "$SEED" \
    --drop-rate "$DROP_RATE" \
    --dump "$OUT/truth.book" \
    | tee "$OUT/feedsim.log"

wait $ENGINE_PID
cat "$OUT/engine-$QUEUE-$BOOK.log"

echo
echo "=== book reconstruction check ==="
if [ ! -s "$OUT/truth.book" ] || [ ! -s "$OUT/engine.book" ]; then
    echo "FAIL: one of the dumps is missing or empty"
    exit 1
fi

if diff -q "$OUT/truth.book" "$OUT/engine.book" >/dev/null; then
    echo "PASS: reconstructed book is identical to the simulator's ground truth"
    echo "      ($(wc -l < "$OUT/truth.book") price levels across $SYMBOLS symbols)"
else
    echo "FAIL: reconstruction differs from ground truth"
    echo "--- first 30 differing lines ---"
    diff "$OUT/truth.book" "$OUT/engine.book" | head -30
    exit 1
fi

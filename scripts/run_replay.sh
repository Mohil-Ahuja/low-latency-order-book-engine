#!/usr/bin/env bash
#
# Replays a real NASDAQ ITCH capture through the engine and validates the
# reconstruction.
#
# Real data has no ground truth file to compare against -- the exchange does
# not publish the book it built, only the messages it sent. So correctness is
# established differentially instead: the same capture is replayed twice, once
# through the optimized book and once through the naive std::map reference, and
# the two reconstructions are compared.
#
# That is a stronger check than it looks. The two implementations share no
# code, and real captures contain message sequences no generator produces --
# cancels for orders that were never added (because the capture starts
# mid-session), replaces chained several deep, prices far outside any window a
# synthetic feed would pick. If both books agree across a real trading session,
# they agree on input neither author anticipated.
#
set -uo pipefail

BUILD=${BUILD:-build/release}
OUT=${OUT:-bench/out/replay}
CAPTURE=${CAPTURE:-data/sample.itch}
RATE=${RATE:-500000}
LIMIT=${LIMIT:-$((256 * 1024 * 1024))}
# Real ITCH stock locate values run into the thousands; sizing this too small
# silently routes most of the feed to no book at all.
SYMBOLS=${SYMBOLS:-10000}

mkdir -p "$OUT"

if [ ! -s "$CAPTURE" ]; then
    echo "No capture at $CAPTURE."
    echo "Fetch one with scripts/fetch_itch_sample.sh, or set CAPTURE=<path>."
    exit 1
fi

echo "capture : $CAPTURE ($(du -h "$CAPTURE" | cut -f1))"
echo "limit   : $((LIMIT / 1024 / 1024)) MB"
echo

bash "$(dirname "$0")/enable_multicast_lo.sh" >/dev/null 2>&1 || true

for BOOK in fast naive; do
    echo "=== replay through $BOOK book ==="
    "$BUILD/src/bookengine" --queue spsc --book "$BOOK" --rx recvmmsg \
        --symbols "$SYMBOLS" --idle-timeout 3 \
        --dump "$OUT/$BOOK.book" > "$OUT/$BOOK.log" 2>&1 &
    ENGINE=$!
    sleep 1
    "$BUILD/src/feedsim" --replay "$CAPTURE" --replay-limit "$LIMIT" \
        --rate "$RATE" > "$OUT/sim-$BOOK.log" 2>&1
    wait $ENGINE

    grep -E 'replaying|message mix|messages applied|unknown msg types|sequence gaps|kernel drops|queue-full' \
        "$OUT/sim-$BOOK.log" "$OUT/$BOOK.log" | sed 's/^[^:]*:/  /'
    awk '/book-apply/{f=1} f&&/^(p50|p99 |p99\.9 )/{printf "  %-8s %s ns\n", $1, $2} f&&/^max/{exit}' \
        "$OUT/$BOOK.log"
    echo
done

echo "=== differential check on real data ==="
if [ ! -s "$OUT/fast.book" ] || [ ! -s "$OUT/naive.book" ]; then
    echo "FAIL: one of the reconstructions is missing or empty"
    exit 1
fi

if diff -q "$OUT/fast.book" "$OUT/naive.book" >/dev/null; then
    echo "PASS: the optimized and reference books agree exactly on real market data"
    echo "      ($(grep -c '^  [BA]' "$OUT/fast.book") price levels)"
else
    echo "FAIL: the two implementations disagree on real data"
    diff "$OUT/fast.book" "$OUT/naive.book" | head -30
    exit 1
fi

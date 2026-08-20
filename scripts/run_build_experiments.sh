#!/usr/bin/env bash
#
# Experiments that cannot be a runtime flag, because they change how the code
# is compiled: cache-line padding, memory ordering, and huge pages.
#
# Each is a separate build of the same source tree with one option flipped, so
# the comparison isolates that option and nothing else. The point of putting
# them behind build options in the first place was that the "before" number
# stays reproducible from any commit without reverting history.
#
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

REPS=${REPS:-7}
RATE=${RATE:-200000}
DURATION=${DURATION:-5}
SYMBOLS=${SYMBOLS:-64}
OUT=${OUT:-bench/out/build-experiments}
mkdir -p "$OUT"

bash scripts/enable_multicast_lo.sh >/dev/null 2>&1 || true

# name : cmake flags
CONFIGS=(
  "baseline|-DLOB_RING_PADDED=1 -DLOB_RING_SEQ_CST=0 -DLOB_HUGEPAGES=ON"
  "unpadded|-DLOB_RING_PADDED=0 -DLOB_RING_SEQ_CST=0 -DLOB_HUGEPAGES=ON"
  "seq_cst|-DLOB_RING_PADDED=1 -DLOB_RING_SEQ_CST=1 -DLOB_HUGEPAGES=ON"
  "no_hugepages|-DLOB_RING_PADDED=1 -DLOB_RING_SEQ_CST=0 -DLOB_HUGEPAGES=OFF"
  "no_branch_hints|-DLOB_RING_PADDED=1 -DLOB_RING_SEQ_CST=0 -DLOB_HUGEPAGES=ON -DLOB_BRANCH_HINTS=0"
)

printf '%-14s %9s %9s %9s %9s %9s %8s %6s\n' \
    config 'p50 med' 'p50 min' 'p50 max' 'p99 med' 'p99.9 med' hugeKB drops

for entry in "${CONFIGS[@]}"; do
    name="${entry%%|*}"
    flags="${entry#*|}"
    dir="build/exp-$name"

    # LOB_RING_* are preprocessor defines rather than CMake options, so they
    # go through CMAKE_CXX_FLAGS; LOB_HUGEPAGES is a real option.
    padded=$(echo "$flags" | grep -oP 'LOB_RING_PADDED=\K[01]')
    seqcst=$(echo "$flags" | grep -oP 'LOB_RING_SEQ_CST=\K[01]')
    huge=$(echo "$flags"   | grep -oP 'LOB_HUGEPAGES=\K(ON|OFF)')
    hints=$(echo "$flags"  | grep -oP 'LOB_BRANCH_HINTS=\K[01]')
    [ -z "$hints" ] && hints=1

    cmake -S . -B "$dir" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DLOB_HUGEPAGES="$huge" \
        -DLOB_BUILD_TESTS=OFF \
        -DCMAKE_CXX_FLAGS="-DLOB_RING_PADDED=$padded -DLOB_RING_SEQ_CST=$seqcst -DLOB_BRANCH_HINTS=$hints" \
        > "$OUT/$name-cmake.log" 2>&1
    cmake --build "$dir" > "$OUT/$name-build.log" 2>&1 || {
        echo "$name: BUILD FAILED (see $OUT/$name-build.log)"; continue; }

    # Median across repetitions, since a single run cannot separate a real
    # effect from the 1.4-1.8x the tail moves between identical runs.
    p50s=(); p90s=(); p99s=(); p999s=(); maxs=(); hugekb=0; drops=0
    for ((r = 0; r < REPS; r++)); do
        "$dir/src/bookengine" --queue spsc --book fast --rx recvmmsg \
            --symbols "$SYMBOLS" --idle-timeout 2 \
            > "$OUT/$name-run$r.log" 2>&1 &
        sleep 1
        "$dir/src/feedsim" --rate "$RATE" --duration "$DURATION" \
            --symbols "$SYMBOLS" --seed "0x5EED000$r" > /dev/null 2>&1
        wait

        log="$OUT/$name-run$r.log"
        p50s+=("$(awk '/book-apply/{f=1} f&&/^p50/{print $2; exit}' "$log")")
        p90s+=("$(awk '/book-apply/{f=1} f&&/^p90/{print $2; exit}' "$log")")
        p99s+=("$(awk '/book-apply/{f=1} f&&/^p99 /{print $2; exit}' "$log")")
        p999s+=("$(awk '/book-apply/{f=1} f&&/^p99.9 /{print $2; exit}' "$log")")
        maxs+=("$(awk '/book-apply/{f=1} f&&/^max/{print $2; exit}' "$log")")
        drops=$(( drops + $(grep -oP 'queue-full drops\s*:\s*\K[0-9]+' "$log" || echo 0) ))
        # Take the largest seen across repetitions: MADV_HUGEPAGE is advisory
        # and the kernel grants it inconsistently, so the last run alone is
        # not representative of whether the option did anything.
        thisrun=$(grep -oP 'anon huge pages\s*:\s*\K[0-9]+' "$log" || echo 0)
        [ "$thisrun" -gt "$hugekb" ] && hugekb=$thisrun
    done

    med() { printf '%s\n' "$@" | sort -n | awk '{a[NR]=$1} END{print a[int((NR+1)/2)]}'; }
    lo()  { printf '%s\n' "$@" | sort -n | head -1; }
    hi()  { printf '%s\n' "$@" | sort -n | tail -1; }

    # The min and max of p50 across repetitions are printed, not just the
    # median, because the between-run spread on this machine turned out to be
    # comparable to the effects being measured. A median alone would have let a
    # 20% "result" be reported that the spread cannot actually support.
    printf '%-14s %9.0f %9.0f %9.0f %9.0f %9.0f %8s %6s\n' \
        "$name" \
        "$(med "${p50s[@]}")" "$(lo "${p50s[@]}")" "$(hi "${p50s[@]}")" \
        "$(med "${p99s[@]}")" "$(med "${p999s[@]}")" "$hugekb" "$drops"
done

echo
echo "All figures are nanoseconds, book work only, median of $REPS runs."
echo "Run-to-run spread on p99.9 is 1.4-1.8x; treat anything smaller as noise."

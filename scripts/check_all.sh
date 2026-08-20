#!/usr/bin/env bash
#
# Everything that has to pass before a measurement is worth reporting.
#
# Ordered deliberately: correctness first, then sanitizers, then the end-to-end
# book comparison, and only then anything about speed. A configuration that is
# fast and wrong is not a result, so the fast part is checked last.
#
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

FAILURES=0
step() { printf '\n\033[1m=== %s ===\033[0m\n' "$1"; }
ok()   { printf '  \033[32mPASS\033[0m %s\n' "$1"; }
bad()  { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAILURES=$((FAILURES + 1)); }

# ---------------------------------------------------------------------------
step "Release build (warnings are failures)"
cmake --preset release > /dev/null 2>&1
BUILD_LOG=$(cmake --build build/release --clean-first 2>&1)
if echo "$BUILD_LOG" | grep -qiE '\bwarning\b'; then
    bad "build produced warnings"
    echo "$BUILD_LOG" | grep -iE '\bwarning\b' | head -10
elif echo "$BUILD_LOG" | grep -qiE '\berror\b|FAILED'; then
    bad "build failed"
    echo "$BUILD_LOG" | tail -20
else
    ok "clean build, no warnings"
fi

# ---------------------------------------------------------------------------
step "Unit and differential tests (Release)"
if (cd build/release && ctest --output-on-failure > /tmp/ctest-release.log 2>&1); then
    ok "$(grep -oP '\d+% tests passed.*' /tmp/ctest-release.log | head -1)"
else
    bad "release tests"
    tail -20 /tmp/ctest-release.log
fi

# ---------------------------------------------------------------------------
# ThreadSanitizer is the one that matters for the lock-free ring: on x86's
# strong memory model a missing release barrier usually still works, so a
# wrong memory order is invisible without it.
#
# Ubuntu 24.04 defaults to vm.mmap_rnd_bits=32, which exceeds what TSan's
# shadow memory mapping can handle; it aborts with "unexpected memory mapping"
# before running a single test. Lowering the randomization and disabling ASLR
# for the test process is the documented workaround.
step "ThreadSanitizer"
if [ "$(sysctl -n vm.mmap_rnd_bits 2>/dev/null || echo 28)" -gt 28 ]; then
    sudo sysctl -w vm.mmap_rnd_bits=28 > /dev/null 2>&1 || \
        echo "  note: could not lower vm.mmap_rnd_bits; TSan may abort"
fi
cmake --preset tsan > /dev/null 2>&1 && cmake --build build/tsan > /dev/null 2>&1
if (cd build/tsan && setarch -R ctest --output-on-failure > /tmp/ctest-tsan.log 2>&1); then
    ok "no data races"
else
    bad "thread sanitizer"
    tail -20 /tmp/ctest-tsan.log
fi

# ---------------------------------------------------------------------------
step "AddressSanitizer + UndefinedBehaviorSanitizer"
cmake --preset asan > /dev/null 2>&1 && cmake --build build/asan > /dev/null 2>&1
if (cd build/asan && setarch -R ctest --output-on-failure > /tmp/ctest-asan.log 2>&1); then
    ok "no memory or UB errors"
else
    bad "address sanitizer"
    tail -20 /tmp/ctest-asan.log
fi

# ---------------------------------------------------------------------------
# The check the unit tests cannot make: does the engine, as a whole program
# reading real datagrams off a real socket, rebuild the same book the
# simulator built?
step "End-to-end book reconstruction"
if ! ip link show lo | head -1 | grep -q MULTICAST; then
    sudo bash scripts/enable_multicast_lo.sh > /dev/null 2>&1 || \
        echo "  note: loopback multicast not enabled; run this step as root"
fi
if RATE=200000 DURATION=3 bash scripts/run_e2e.sh > /tmp/e2e.log 2>&1; then
    ok "$(grep -A1 'PASS:' /tmp/e2e.log | tail -1 | xargs)"
else
    bad "end-to-end reconstruction"
    tail -20 /tmp/e2e.log
fi

# ---------------------------------------------------------------------------
step "Timing capability"
if ./build/release/bench/tsc_probe > /tmp/tsc.log 2>&1; then
    ok "$(grep 'verdict' /tmp/tsc.log | xargs)"
    grep -E 'worst deviation|timer overhead' /tmp/tsc.log | sed 's/^/       /'
else
    bad "this machine cannot produce trustworthy latency measurements"
    tail -10 /tmp/tsc.log
fi

# ---------------------------------------------------------------------------
printf '\n'
if [ "$FAILURES" -eq 0 ]; then
    printf '\033[32mAll checks passed.\033[0m Measurements from this tree are worth reporting.\n'
    exit 0
fi
printf '\033[31m%d check(s) failed.\033[0m Do not report measurements from this tree.\n' "$FAILURES"
exit 1

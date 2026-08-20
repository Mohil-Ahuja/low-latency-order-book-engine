#!/usr/bin/env python3
"""
Fails the build if the engine has become dramatically slower.

The point of this check is deliberately narrow. CI runners are virtualized,
unpinned and share hardware with other tenants; their absolute latencies mean
nothing and their tails are dominated by neighbours. A threshold tight enough
to catch a 10% regression would fail at random, and a test that fails at random
gets ignored within a week and then deleted.

So this catches the thing worth catching: someone swaps the flat book back for
a std::map, reintroduces an allocation on the hot path, or drops a memory
barrier and lands a 3x regression. It compares p50 of the *book work* only,
since queue wait on a noisy shared runner is not attributable to the code.

Baselines live in docs/results/baseline.json and are intended to be updated
deliberately, in a commit that says why.
"""

import argparse
import json
import os
import statistics
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
DEFAULT_BASELINE = os.path.join(ROOT, "docs", "results", "baseline.json")

# How much slower than baseline a configuration may get before the build fails.
# Loose on purpose -- see the module docstring.
TOLERANCE = 3.0


def load(path):
    with open(path) as f:
        return json.load(f)


def median_p50(runs):
    vals = [r["book_apply"]["p50"] for r in runs if r.get("book_apply", {}).get("p50")]
    return statistics.median(vals) if vals else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--results", required=True, help="results.json from run_experiments.py")
    ap.add_argument("--baseline", default=DEFAULT_BASELINE)
    ap.add_argument("--tolerance", type=float, default=TOLERANCE)
    ap.add_argument("--update", action="store_true",
                    help="overwrite the baseline with these results")
    args = ap.parse_args()

    results = load(args.results)
    measured = {k: median_p50(v) for k, v in results.items()}
    measured = {k: v for k, v in measured.items() if v is not None}

    if args.update:
        with open(args.baseline, "w") as f:
            json.dump(measured, f, indent=2, sort_keys=True)
        print(f"baseline updated: {args.baseline}")
        return 0

    if not os.path.exists(args.baseline):
        print(f"no baseline at {args.baseline}; run with --update to create one")
        return 0

    baseline = load(args.baseline)

    # Correctness is not negotiable and is not a threshold. A configuration
    # that rebuilt the book incorrectly fails regardless of how fast it was.
    incorrect = [k for k, runs in results.items()
                 if any(r.get("correct") is False for r in runs)]
    if incorrect:
        print("FAIL: book reconstruction was incorrect for: " + ", ".join(incorrect))
        return 1

    failures = []
    print(f"{'configuration':<34} {'baseline':>10} {'measured':>10} {'ratio':>8}")
    for key, value in sorted(measured.items()):
        base = baseline.get(key)
        if base is None:
            print(f"{key:<34} {'(new)':>10} {value / 1000:>9.1f}u {'-':>8}")
            continue
        ratio = value / base
        flag = ""
        if ratio > args.tolerance:
            flag = "  <-- REGRESSION"
            failures.append((key, ratio))
        print(f"{key:<34} {base / 1000:>9.1f}u {value / 1000:>9.1f}u {ratio:>7.2f}x{flag}")

    if failures:
        print()
        for key, ratio in failures:
            print(f"FAIL: {key} is {ratio:.1f}x slower than baseline "
                  f"(tolerance {args.tolerance}x)")
        return 1

    print("\nno regression beyond tolerance")
    return 0


if __name__ == "__main__":
    sys.exit(main())

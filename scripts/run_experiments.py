#!/usr/bin/env python3
"""
Runs the experiment matrix and emits a results table.

Every configuration is run several times, because a single latency run is not
a result. Percentiles in the tail move between runs on a machine that is also
running an operating system, and a comparison drawn from one run of each arm
cannot distinguish a real effect from that movement. Medians across runs are
reported, with the full spread, so the reader can see how much of any
difference is signal.

Each run also re-verifies that the reconstructed book matches the simulator's
ground truth. A configuration that is fast and wrong is not a data point.
"""

import argparse
import json
import os
import re
import subprocess
import statistics
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

SECTION_RE = re.compile(r"=== (.+?) ===")
ROW_RE = re.compile(r"^\s*(p[\d.]+|min|max|mean)\s+([\d.]+)\s")

# Quantiles pulled out of the engine's report for the summary table.
QUANTILES = ["p50", "p90", "p99", "p99.9", "p99.99", "max"]


def parse_engine_output(text):
    """Extract {section: {quantile: nanoseconds}} from the engine's report."""
    sections = {}
    current = None
    for line in text.splitlines():
        m = SECTION_RE.search(line)
        if m:
            current = m.group(1)
            sections[current] = {}
            continue
        if current is None:
            continue
        m = ROW_RE.match(line)
        if m:
            sections[current][m.group(1)] = float(m.group(2))
    return sections


def scalar(text, pattern, cast=int, default=0):
    m = re.search(pattern, text)
    return cast(m.group(1)) if m else default


def run_once(build, out_dir, queue, book, rx, rate, duration, symbols, drop_rate,
             seed, batch=40):
    """One engine+simulator pair. Returns a dict of metrics, or None on failure."""
    engine_log = os.path.join(out_dir, f"engine-{queue}-{book}-{rx}.log")
    truth = os.path.join(out_dir, "truth.book")
    recon = os.path.join(out_dir, "engine.book")

    engine = subprocess.Popen(
        [os.path.join(build, "src", "bookengine"),
         "--queue", queue, "--book", book, "--rx", rx,
         "--symbols", str(symbols),
         "--idle-timeout", "2",
         "--dump", recon],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    # The engine must have joined the group before anything is published, or it
    # misses the head of the stream and reports a gap the feed never had.
    time.sleep(1.0)

    sim = subprocess.run(
        [os.path.join(build, "src", "feedsim"),
         "--rate", str(rate), "--duration", str(duration),
         "--symbols", str(symbols), "--seed", str(seed),
         "--drop-rate", str(drop_rate),
         "--batch", str(batch),
         "--dump", truth],
        capture_output=True, text=True)

    engine_out, _ = engine.communicate(timeout=120)
    with open(engine_log, "w") as f:
        f.write(engine_out)

    sections = parse_engine_output(engine_out)

    # Correctness gate. With deliberate drops the books are expected to differ,
    # so the check only applies to a lossless run.
    correct = None
    if drop_rate == 0:
        with open(truth) as a, open(recon) as b:
            correct = a.read() == b.read()

    return {
        "queue": queue,
        "book": book,
        "rx": rx,
        "mean_batch": scalar(engine_out, r"mean batch ([\d.]+)", float, 0.0),
        "correct": correct,
        "book_apply": sections.get("book-apply (framing + decode + book, no queue wait)", {}),
        "end_to_end": sections.get(
            "parse-to-book (rx -> book updated, includes queue wait)", {}),
        "kernel_drops": scalar(engine_out, r"kernel drops\s*:\s*(\d+)"),
        "queue_drops": scalar(engine_out, r"queue-full drops\s*:\s*(\d+)"),
        "gaps": scalar(engine_out, r"sequence gaps\s*:\s*(\d+)"),
        "messages": scalar(engine_out, r"messages applied\s*:\s*(\d+)"),
        "sim_behind": scalar(sim.stdout, r"behind schedule\s*:\s*(\d+)"),
    }


def fmt_ns(v):
    """Nanoseconds, rendered at a scale a reader can compare at a glance."""
    if v is None:
        return "-"
    if v >= 1000:
        return f"{v / 1000:.1f} us"
    return f"{v:.0f} ns"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default=os.path.join(ROOT, "build", "release"))
    ap.add_argument("--out", default=os.path.join(ROOT, "bench", "out"))
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--rate", type=int, default=200000)
    ap.add_argument("--duration", type=float, default=5.0)
    ap.add_argument("--symbols", type=int, default=64)
    ap.add_argument("--drop-rate", type=float, default=0.0)
    ap.add_argument("--markdown", default=None, help="write a markdown table here")
    ap.add_argument("--batch", type=int, default=40,
                    help="messages per datagram. Small values raise the PACKET "
                         "rate for a given message rate, which is what actually "
                         "stresses the receive path.")
    ap.add_argument("--sweep", choices=["matrix", "rx"], default="matrix",
                    help="matrix: queue x book. rx: receive backends, best book/queue.")
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)

    if args.sweep == "matrix":
        # Vary the book and the handoff, holding the receive path fixed.
        configs = [("spsc", "fast", "recvmmsg"), ("spsc", "naive", "recvmmsg"),
                   ("mutex", "fast", "recvmmsg"), ("mutex", "naive", "recvmmsg")]
    else:
        # Vary only the receive path, holding everything downstream at its
        # best-known configuration so the backend is the only thing moving.
        configs = [("spsc", "fast", "recv"), ("spsc", "fast", "recvmmsg"),
                   ("spsc", "fast", "iouring"), ("spsc", "fast", "iouring-sqpoll")]
    results = {}

    for queue, book, rx in configs:
        runs = []
        for rep in range(args.reps):
            label = f"{queue}/{book}/{rx}"
            print(f"  {label:>28}  run {rep + 1}/{args.reps} ...", end="", flush=True)
            r = run_once(args.build, args.out, queue, book, rx, args.rate, args.duration,
                         args.symbols, args.drop_rate,
                         # A different seed per repetition, so repeated runs
                         # explore different message streams rather than
                         # re-measuring the same one.
                         hex(0x5EED0000 + rep), args.batch)
            ok = "ok" if r["correct"] in (True, None) else "BOOK MISMATCH"
            print(f" p50={fmt_ns(r['book_apply'].get('p50')):>8}  {ok}")
            runs.append(r)
        results[(queue, book, rx)] = runs

    lines = []

    def emit(s=""):
        lines.append(s)
        print(s)

    emit()
    emit(f"Configuration: {args.rate:,} msg/s for {args.duration}s across "
         f"{args.symbols} symbols, {args.batch} messages per datagram "
         f"({args.rate // args.batch:,} datagrams/s), {args.reps} repetitions each.")
    emit()

    for label, key in (("Book work only (no queue wait)", "book_apply"),
                       ("End to end (rx to book updated)", "end_to_end")):
        emit(f"### {label}")
        emit()
        emit("| queue | book | rx | " + " | ".join(QUANTILES) + " |")
        emit("|---|---|---|" + "---|" * len(QUANTILES))
        for (queue, book, rx), runs in results.items():
            cells = []
            for q in QUANTILES:
                vals = [r[key].get(q) for r in runs if r[key].get(q) is not None]
                cells.append(fmt_ns(statistics.median(vals)) if vals else "-")
            emit(f"| {queue} | {book} | {rx} | " + " | ".join(cells) + " |")
        emit()

    # Run-to-run spread, so the reader can judge which differences are real.
    emit("### Run-to-run spread (book work, p99.9)")
    emit()
    emit("| queue | book | rx | min | median | max | spread |")
    emit("|---|---|---|---|---|---|---|")
    for (queue, book, rx), runs in results.items():
        vals = [r["book_apply"].get("p99.9") for r in runs
                if r["book_apply"].get("p99.9") is not None]
        if not vals:
            continue
        lo, hi = min(vals), max(vals)
        ratio = hi / lo if lo > 0 else float("inf")
        emit(f"| {queue} | {book} | {rx} | {fmt_ns(lo)} | {fmt_ns(statistics.median(vals))} | "
             f"{fmt_ns(hi)} | {ratio:.1f}x |")
    emit()

    # Health flags. If any of these are non-zero the latency numbers above
    # describe a different experiment than the one requested.
    emit("### Run health")
    emit()
    emit("| queue | book | rx | correct | mean batch | kernel drops | queue drops | gaps | sim behind |")
    emit("|---|---|---|---|---|---|---|---|---|")
    for (queue, book, rx), runs in results.items():
        correct = all(r["correct"] in (True, None) for r in runs)
        emit(f"| {queue} | {book} | {rx} | {'yes' if correct else 'NO'} | "
             f"{max(r['mean_batch'] for r in runs):.2f} | "
             f"{max(r['kernel_drops'] for r in runs)} | "
             f"{max(r['queue_drops'] for r in runs)} | "
             f"{max(r['gaps'] for r in runs)} | "
             f"{max(r['sim_behind'] for r in runs)} |")
    emit()

    with open(os.path.join(args.out, "results.json"), "w") as f:
        json.dump({f"{q}-{b}-{x}": runs for (q, b, x), runs in results.items()}, f, indent=2)

    if args.markdown:
        with open(args.markdown, "w") as f:
            f.write("\n".join(lines) + "\n")
        print(f"markdown written to {args.markdown}")

    all_correct = all(r["correct"] in (True, None)
                      for runs in results.values() for r in runs)
    return 0 if all_correct else 1


if __name__ == "__main__":
    sys.exit(main())

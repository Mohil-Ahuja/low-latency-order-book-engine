# Low-Latency Order Book Engine

A market data feed handler and order book reconstruction engine in C++23.
Reads NASDAQ ITCH 5.0 over MoldUDP64 from a real UDP multicast socket,
rebuilds the limit order book, and reports latency as a distribution rather
than an average.

**3,000,000 messages/second sustained, zero loss. Book update p50 of 6 µs per
40-message datagram — about 150 ns per message.**

Every performance claim here was measured on the machine described below, with
the measurement methodology documented and the failures kept in.

---

## What it does

```
┌────────────────────────┐      UDP multicast 239.192.0.1:31337
│  feedsim (process A)   │  ─────  MoldUDP64 framed ITCH 5.0  ─────►
│  ITCH 5.0 encoder      │
│  open-loop rate control│
│  gap/reorder injector  │
└────────────────────────┘
                                             │
┌────────────────────────────────────────────▼───────────────────────┐
│  bookengine (process B)                                            │
│                                                                    │
│  RX thread (pinned)                  Book thread (pinned)          │
│  ├ recv / recvmmsg / io_uring        ├ MoldUDP64 unframe + seq gap │
│  ├ SO_TIMESTAMPNS kernel arrival     ├ ITCH decode (big-endian)    │
│  ├ rdtscp t0                         ├ apply to per-symbol book    │
│  └ push ──────► SPSC ring ─────────► ├ rdtscp t1                   │
│                 lock-free            └ histogram.record(t1 - t0)   │
└────────────────────────────────────────────────────────────────────┘
```

Two processes, real datagrams, real kernel. The engine is never fed by a
function call pretending to be a network.

- **Order book** — direct-mapped price level array indexed by tick offset,
  occupancy bitmap scanned with `countl_zero`/`countr_zero` for the touch,
  intrusive FIFO list per level preserving time priority, preallocated order
  pool, open-addressing `order_ref → slot` map. No allocation after startup.
- **Lock-free SPSC ring** between RX and book threads, cache-line padded with
  per-side cached opposite indices, so the contended line is touched only when
  the queue looks full or empty.
- **Gap detection** — MoldUDP64 sequence tracking distinguishing loss,
  duplication (normal on dual-line feeds) and reordering, marking the book
  `STALE` when messages are lost and cannot be recovered.
- **Latency measurement** — TSC calibrated against `CLOCK_MONOTONIC`, timer
  self-cost measured and reported, HdrHistogram-style buckets recorded in O(1)
  with no allocation on the hot path.

## Results

| | p50 | p99 | p99.9 |
|---|---|---|---|
| **Optimized book** | **7.4 µs** | 28.5 µs | 57.9 µs |
| Naive `std::map` book | 26.5 µs | 77.3 µs | 197.5 µs |

3.6× at p50, 3.4× at p99.9, against a run-to-run spread of 1.4–1.8×. Per
message: **662 ns → 185 ns**. The win is memory layout, not algorithms.

Full results, including the experiments that produced nothing:

- [`docs/results/00-tsc-probe.md`](docs/results/00-tsc-probe.md) — can this
  machine be timed at all?
- [`docs/results/01-naive-baseline.md`](docs/results/01-naive-baseline.md) —
  the "before"
- [`docs/results/02-experiment-matrix.md`](docs/results/02-experiment-matrix.md)
  — book and queue comparisons
- [`docs/results/03-throughput-and-backends.md`](docs/results/03-throughput-and-backends.md)
  — throughput ceiling, and why the receive-backend experiment has no winner

## What didn't work, and what was wrong

The measurement was wrong before the code was. In rough order of how much each
mattered:

**The platform lied about the clock.** Under WSL2 the kernel prints
`Marking TSC unstable due to running on Hyper-V` and hides `constant_tsc` and
`nonstop_tsc`, because Hyper-V synthesizes CPUID. A harness that trusted those
flags would refuse to run on a perfectly timeable CPU. Measuring directly
showed the tick rate varies by **0.9 parts per million** across ten windows.
Separately, calibration caught a **6.5% systematic error**: the guest TSC runs
at 2.7595 GHz against a 2.592 GHz nominal, and deriving nanoseconds from the
nominal figure would have been silently, self-consistently wrong everywhere.

**The simulator was the thing being measured.** Generating messages inside the
send loop made the sender miss its schedule by up to 12 ms, then burst to catch
up. The engine reported a p50 of 36 µs against a 4 µs floor — real latency, but
the generator's. The whole stream is now built before the timed loop starts.

**A result that didn't survive repetition.** One early run showed the mutex
queue beating the lock-free ring by 2.8× at p99.9 — a striking, publishable
finding. It came from the run above, where the tail being measured was the
simulator's. Three repetitions with a fixed generator reversed it. Kept in the
write-up, because a wrong measurement that produces a plausible result is the
more useful lesson.

**The fuzzer tested the happy path twice.** The direct-mapped book locates a
level with `(price - base) / tick`. Integer division silently merges any price
not on the tick grid into its neighbour. The differential fuzzer never caught
it because it only ever generated tick-aligned prices. The end-to-end
comparison found it immediately.

**Gap detection was catastrophically wrong.** 43 dropped datagrams were
reported as 24,022 gaps and 11.5 billion missing messages: the tracker recorded
a gap but never advanced past it, so every later packet looked like a fresh
one. Now exact — 43 drops, 43 gaps, 1,720 missing messages.

**Two experiments produced nothing, and are reported as nothing.** The receive
backends (`recv`, `recvmmsg`, `io_uring`, `io_uring`+SQPOLL) all show a mean
batch size of **1.00 datagrams per call**, so every batching mechanism is being
measured with its reason for existing switched off. On this workload the
receive path is never the bottleneck.

**A Linux trap worth knowing.** `recvmmsg`'s timeout is only checked *between*
datagrams, never before the first — on a silent feed it blocks forever no
matter what timespec you pass. The engine hung at shutdown until `SO_RCVTIMEO`
was also set.

## Correctness

Performance claims are worthless without this, so it gates the measurements
rather than following them.

- **End-to-end ground truth.** The simulator maintains its own book as it
  generates. Every run compares the engine's reconstruction against it — 10,761
  price levels across 64 symbols, byte-identical, or the run fails.
- **Differential fuzzing.** ~870,000 randomly generated but always-valid
  operations replayed through both the optimized book and the naive `std::map`
  reference, asserting identical state after every single one. The two share no
  code.
- **Sanitizers.** All suites clean under ThreadSanitizer (which validates the
  lock-free ring's memory ordering) and AddressSanitizer + UBSan, including the
  engine and simulator binaries running end to end.

## Building and running

Requires Linux. The hot path uses `sched_setaffinity`, `recvmmsg`, `io_uring`
and `SO_TIMESTAMPNS`; there is no Windows equivalent, so build under WSL2.

```bash
bash scripts/setup_env.sh          # toolchain, liburing, gtest
cmake --preset release
cmake --build build/release
```

First, check whether this machine can be trusted to measure anything:

```bash
./build/release/bench/tsc_probe
```

Then run the engine against a feed and verify the book:

```bash
sudo bash scripts/enable_multicast_lo.sh   # lo has no MULTICAST flag by default
bash scripts/run_e2e.sh
```

Reproduce the experiments:

```bash
python3 scripts/run_experiments.py --sweep matrix --reps 3   # book, queue
python3 scripts/run_experiments.py --sweep rx     --reps 3   # receive backends
bash scripts/rate_sweep.sh 1000000 2000000 3000000 3500000   # find the ceiling
```

Run everything, including sanitizers:

```bash
bash scripts/check_all.sh
```

## Measurement methodology

The part an interviewer should probe hardest.

- **Open-loop load generation.** Packet *N* is due at `start + N/rate`
  regardless of what the engine is doing. A closed-loop generator stalls when
  the consumer stalls and simply stops sampling the slow period — coordinated
  omission, and the reason many published latency figures are fiction. Schedule
  misses are counted and reported, never absorbed.
- **TSC validated by measurement, not by flags**, calibrated against
  `CLOCK_MONOTONIC`, with the timer's own cost measured and subtracted.
- **Measurement floor stated up front**: 8.0 ns p50, 9.4 ns p99.9 on this
  machine, with a 27.9 µs max caused by a single preemption — 3,000× the
  p99.9, and the entire argument for percentiles over averages.
- **Latency split into work and queue wait**, so "the book is slow" and "the
  consumer could not get to it" are never confused.
- **Every configuration run repeatedly**, with the spread reported. The tail
  moves by up to 1.8× between identical runs; any claimed effect smaller than
  that is not distinguishable from the machine.
- **Run-health columns** — kernel drops, queue drops, gaps, schedule misses —
  reported beside every latency table, because a fast wrong run must never be
  readable as a fast right one.

## Known limitations

Stated because they are real, not because they are minor.

- **One laptop, no real NIC, virtualized.** i7-9750HF (6C/12T mobile) under
  WSL2. No `isolcpus`, no kernel bypass hardware, no tuned network stack. Tail
  latencies contain OS scheduling events that pinning reduces and nothing here
  eliminates.
- **AF_XDP is not implemented.** `libxdp` is present but the WSL2 virtual NIC
  (`hv_netvsc`) makes a genuine zero-copy path impractical, and a fake one
  would be worse than none.
- **Real ITCH replay is not implemented.** All measurements use synthetic data.
  Real market bursts at the open and close are exactly where tail latency
  lives, so these numbers likely understate a real p99.9.
- **The receive-backend experiment is inconclusive**, for the reasons above.

## Layout

```
include/lob/     order_book.h  ring_buffer.h  itch.h  moldudp64.h  histogram.h
                 tsc.h  flat_hash_map.h  rx_backend.h  naive_book.h  affinity.h
src/feedsim/     generator, ITCH encoder, open-loop publisher
src/engine/      RX thread, book thread, reporting
src/core/        TSC calibration, histogram, sockets, receive backends
tests/           differential fuzz, ITCH round trip, ring buffer, sequence tracker
bench/           tsc_probe
scripts/         setup, experiments, rate sweep, end-to-end verification
docs/results/    measurements, with methodology and failures
```

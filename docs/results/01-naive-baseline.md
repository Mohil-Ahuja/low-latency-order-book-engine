# Baseline: the naive engine

The "before" for everything that follows. Correctness first: in every run below
the reconstructed book was **byte-identical to the simulator's ground truth** —
114,186 price levels across 64 symbols. Latency figures from an engine that
rebuilds the book incorrectly would be meaningless, so this check gates the
measurement rather than following it.

## Configuration

| | |
|---|---|
| Feed | 200,000 msg/s, 5 s, 64 symbols, 40 messages per datagram |
| Transport | real UDP multicast, 239.192.0.1:31337, two processes |
| Book | `std::map` price levels + `std::unordered_map` order lookup, one heap allocation per order |
| Threads | RX pinned to core 2, book pinned to core 4, both `SCHED_FIFO` |
| Machine | i7-9750HF, Ubuntu 24.04 under WSL2, TSC calibrated at 2.7595 GHz |

Both processes held their schedule: the simulator missed its send deadline on
109 of 25,002 datagrams (0.4%), worst case 443 µs. There were **zero kernel
drops and zero queue-full drops**, so nothing was lost and no measurement is
standing in for a packet that never arrived.

## Where the time actually goes

The end-to-end number alone cannot distinguish "the book is slow" from "the
consumer could not get to the packet". Measuring the work in isolation settles
it:

| | book-apply (work only) | parse-to-book (incl. queue wait) |
|---|---|---|
| p50 | 32.8 µs | 33.6 µs |
| p99 | 104.3 µs | 118.5 µs |

Queue wait is under 1 µs. There is no queueing problem at this rate — the book
itself is the cost, at roughly **820 ns per message**.

That figure is the target. For context, the measurement floor on this machine
is 8 ns, so there are three orders of magnitude of headroom between the timer
and the thing being timed.

## Experiment 2, first pass: lock-free ring vs mutex + condition variable

Identical book code, identical feed, only the handoff differs.

| quantile | SPSC ring | mutex + condvar | ratio |
|---|---|---|---|
| min | **4.4 µs** | 25.5 µs | 5.8× |
| p50 | **33.6 µs** | 57.8 µs | 1.7× |
| p90 | **51.4 µs** | 78.3 µs | 1.5× |
| p99 | **118.5 µs** | 138.4 µs | 1.2× |
| p99.9 | 594 µs | **216 µs** | 0.36× |
| p99.99 | 1492 µs | **338 µs** | 0.23× |

The expected part: the mutex path never gets below 25 µs, because every single
packet requires a futex wake and a scheduler decision before the consumer can
touch it. The lock-free path's floor is 4.4 µs, essentially the cost of the
work itself.

**The unexpected part: the mutex version is 2.8× better at p99.9 and 4.4×
better at p99.99.** Busy-polling appears to trade tail behaviour for median.

This inverts the usual claim and is therefore not being reported as a
conclusion yet. Before it goes in the write-up it needs repeated runs to
establish whether it survives run-to-run variance, and an explanation — the
leading candidate being that a spinning `SCHED_FIFO` thread is itself
vulnerable to long preemptions that a blocked thread avoids, since the
scheduler treats a woken sleeper more favourably than a runnable spinner. A
single run is not a result.

## What this baseline is for

Every optimization from here is measured against these numbers, one change at a
time, with the book-reconstruction check re-run each time. The naive
implementation stays in the tree permanently: it is both the "before" column
and the reference implementation the optimized book is differentially tested
against.

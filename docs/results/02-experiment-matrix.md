# Experiments 1 and 2: the book, and the handoff

200,000 msg/s for 5 s across 64 symbols, 40 messages per datagram, real UDP
multicast between two processes. **Three repetitions per configuration.** Every
run re-verified that the reconstructed book was byte-identical to the
simulator's ground truth; every run had zero kernel drops, zero queue-full
drops and zero sequence gaps.

## Book work only (queue wait excluded)

| queue | book | p50 | p90 | p99 | p99.9 | p99.99 | max |
|---|---|---|---|---|---|---|---|
| spsc | **fast** | **7.4 µs** | 11.6 µs | 28.5 µs | **57.9 µs** | 171.3 µs | 485.4 µs |
| spsc | naive | 26.5 µs | 40.3 µs | 77.3 µs | 197.5 µs | 412.5 µs | 889.5 µs |
| mutex | fast | 8.7 µs | 14.8 µs | 34.4 µs | 91.8 µs | 256.6 µs | 335.5 µs |
| mutex | naive | 25.0 µs | 46.2 µs | 98.0 µs | 218.6 µs | 524.6 µs | 783.4 µs |

## End to end (kernel receive to book updated, queue wait included)

| queue | book | p50 | p90 | p99 | p99.9 | p99.99 | max |
|---|---|---|---|---|---|---|---|
| **spsc** | **fast** | **8.1 µs** | 12.9 µs | 37.0 µs | 175.9 µs | 413.5 µs | 487.2 µs |
| spsc | naive | 27.7 µs | 43.1 µs | 98.6 µs | 448.9 µs | 1322.5 µs | 1493.4 µs |
| mutex | fast | 33.5 µs | 56.0 µs | 110.2 µs | 301.2 µs | 385.1 µs | 614.8 µs |
| mutex | naive | 53.9 µs | 90.2 µs | 175.4 µs | 385.6 µs | 936.1 µs | 1300.2 µs |

## Run-to-run spread, so the differences can be judged

| queue | book | min | median | max | spread |
|---|---|---|---|---|---|
| spsc | fast | 48.4 µs | 57.9 µs | 89.3 µs | 1.8× |
| spsc | naive | 158.0 µs | 197.5 µs | 224.5 µs | 1.4× |
| mutex | fast | 72.5 µs | 91.8 µs | 111.8 µs | 1.5× |
| mutex | naive | 215.7 µs | 218.6 µs | 256.0 µs | 1.2× |

The tail moves by up to 1.8× between identical runs. Any claimed effect smaller
than that is not distinguishable from the machine.

## Experiment 1: `std::map` vs direct-mapped array

**3.6× at p50 and 3.4× at p99.9** — comfortably larger than the 1.8× run-to-run
spread, so the effect is real. Per message that is **662 ns → 185 ns**.

Three changes contribute and were made together: price levels became an array
index rather than a red-black tree descent, the touch became a bitmap scan
rather than a leftmost-node dereference, and orders moved into a preallocated
pool so nothing is allocated after startup. The naive version pays two or three
dependent cache misses before it has even located the level to modify, on a
workload where cancels and deletes — which must first *find* an existing order —
are 40% of traffic.

Worth stating plainly: the win is not from a cleverer algorithm. Both are O(1)
or O(log n) with small constants at these depths. It is entirely from memory
layout.

## Experiment 2: mutex + condvar vs lock-free SPSC ring

End to end with the fast book: **8.1 µs vs 33.5 µs at p50, a 4.1× difference.**
The mutex path cannot do better, because every packet requires a futex wake and
a scheduler decision before the consumer can touch it; that cost is paid on
every single message regardless of load.

Note that the *book work* rows barely differ between queues (7.4 µs vs 8.7 µs).
That is the expected result and a useful sanity check: the queue should not
change how long the book takes, only how long the packet waits to reach it.

### A result that did not survive repetition

A single early run suggested the mutex queue was **2.8× better at p99.9** —
that busy-polling traded tail behaviour for median. It was a striking finding
and would have made a good story.

It did not reproduce. Across three repetitions with the corrected generator,
the lock-free ring is better at p99.9 with the fast book (175.9 µs vs 301.2 µs)
and only marginally worse with the naive one (448.9 µs vs 385.6 µs) — well
inside the run-to-run spread.

The original observation came from a run in which the simulator itself was
missing its schedule by up to 12 ms and bursting to catch up. The tail being
measured was the generator's, not the engine's.

This is recorded rather than deleted because it is the more useful lesson: the
first version of the measurement was wrong in a way that produced a
publishable-looking result, and only repetition and a fixed generator revealed
it. A single run is not a result.

## A bug the fuzzer missed, and the end-to-end run caught

The direct-mapped book locates a level with `(price - base) / tick`. Integer
division maps every price inside a tick to the same index, so a price *not* on
the tick grid is silently merged into its neighbour — the book reports one
price level where the feed described two.

The differential fuzzer did not catch this, because it only ever generated
tick-aligned prices. It was tested against exactly the input the implementation
assumed. The end-to-end comparison against the simulator found it immediately,
because the simulator's mid price was computed in floating point and cast
without snapping to the grid, so nearly every price was misaligned.

Both were fixed: the generator now snaps to the tick grid, which is what real
venues enforce above $1; the book verifies alignment by multiplying the index
back and routes anything unaligned to the exact fallback path, so it is slower
rather than wrong; and the fuzzer now deliberately emits misaligned prices one
time in eight.

The general lesson is worth more than the specific bug: **a fuzzer that only
generates well-formed input tests the happy path twice.**

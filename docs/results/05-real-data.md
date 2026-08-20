# Real market data, and what it did to the results

Source: NASDAQ TotalView-ITCH 5.0, 30 December 2019, a 229 MB prefix of the
published capture — **7,050,491 real messages**, 8,906 symbols.

## Correctness first

Real captures have no ground truth to compare against: the exchange publishes
the messages it sent, not the book it built. Correctness is therefore
established **differentially**, by replaying the capture through both the
optimized book and the naive `std::map` reference and comparing state.

`bench/replay_diff` does this in-process, one pass, both books fed the
identical message in the identical order, compared after every message:

```
replaying 7050491 messages from data/sample.itch through both books
no divergence across 7050491 messages (5723211 applied, 0 skipped)
```

Separately, end to end over real multicast, both reconstructions matched
exactly across **23,782 price levels**, with zero drops and zero gaps in both
runs.

That is a stronger statement than the synthetic fuzzer can make. Real captures
contain sequences no generator produces: cancels for orders added before the
capture began, replaces chained several deep, the `199999.99` sentinel price
used for orders with no limit, and prices scattered far outside any window a
synthetic feed would choose.

## The synthetic benchmark was overstating the result by 2.5x

Same engine, same machine, same measurement. Only the data differs.

| | synthetic p50 | real p50 | synthetic p99.9 | real p99.9 |
|---|---|---|---|---|
| optimized book | 7.4 µs | **4.74 µs** | 57.9 µs | **41.5 µs** |
| naive book | 26.5 µs | **6.74 µs** | 197.5 µs | **47.5 µs** |
| **speedup** | **3.6×** | **1.42×** | **3.4×** | **1.14×** |

The optimized book is still faster on real data. It is nowhere near 3.6× faster.

The cause is book *shape*, not speed. The synthetic feed ran 64 symbols and
ended with 10,761 price levels — about 168 levels per symbol. The real session
had 8,906 symbols and 23,782 levels, around **2.7 levels per symbol**. A
red-black tree with three nodes in it is not slow. Essentially all of the
`std::map` penalty the synthetic benchmark measured came from tree depth that
real books do not have, and the remaining advantage comes from allocation and
layout rather than from lookup.

Neither number is wrong. The synthetic one answers "how much faster is this on
a deep book", the real one answers "how much faster is this on NASDAQ". Only
the second is the question anyone actually asked, and it took real data to
notice the difference.

## Real message mix versus the synthetic guess

| message | real | synthetic (configured) |
|---|---|---|
| Add Order (`A`+`F`) | 38.4% | 50% |
| Order Delete (`D`) | 37.4% | 28% |
| Order Cancel (`X`) | 12.2% | 12% |
| Order Replace (`U`) | 5.0% | 2% |
| Order Executed (`E`+`C`) | 0.3% | 7% |
| Trade (`P`) | 0.0% | 1% |

Cancels were guessed almost exactly. Executions were overstated by more than
twentyfold: the synthetic feed traded 7% of its messages, the real session
0.3%. Real markets overwhelmingly post and cancel liquidity that never trades,
and a benchmark weighted the other way exercises a different code path
distribution than production would.

**232,883 messages were of types the book does not decode** — trading actions,
LULD bands, market participant positions, imbalance updates. They are counted
and skipped, which is the correct behaviour, and their existence is something
no synthetic feed would have surfaced.

## Three bugs real data found that synthetic data did not

### The engine discarded queued packets at shutdown

The consumer was stopped the instant the receive thread went idle, abandoning
whatever remained in the ring. A replay run finished with 2,470 of 170,780
datagrams unprocessed. The engine now drains the queue before stopping, and
reports any packets still stranded.

Invisible on synthetic runs because the consumer always kept up and the queue
was empty when the feed stopped.

### The price window was sized for an excursion no equity makes

The direct-mapped window was 4,096 ticks — a $40.96 band — costing 196 KB per
book. Fine for 64 symbols. On a real session that declares 8,906, allocating
them all meant **1.5 GB of zeroing before trading opened**, which stalled the
book thread long enough to overflow the ring and drop 4,339 datagrams.

Now 1,024 ticks, a $10.24 band, 48 KB per book. The overflow map handles
anything wider, correctly and more slowly.

### Latency measurement had no warmup

A real session opens with a Stock Directory message for every listed symbol,
and the engine allocates each book's storage as it sees them. That is the right
moment to do it — before trading — but it lands inside the measured path.
Book-apply p99.9 read **7.3 ms** and max **36 ms**, produced entirely by a few
thousand allocations in the first moments of the run, while the same run was
still 1.7× faster than the naive book at the median.

Warmup was in the plan from the beginning and had simply never been
implemented. The engine now excludes a configurable number of messages
(200,000 by default) and prints the excluded count, so the omission is visible
rather than silent.

## A capacity result worth keeping

At 500,000 msg/s the replay overflowed the ring: 2,275 datagrams dropped, 279
sequence gaps, 90,715 messages lost. The synthetic feed at the same rate
dropped nothing.

Real traffic is burstier than a Poisson process, and this is the concrete
demonstration. The engine reported it correctly — queue-full drops, gaps and a
`STALE` book state — but the comparison script diffed the two reconstructions
without checking those columns first and reported what looked exactly like a
book bug. It was not. Two runs that received different data cannot be compared,
and `run_replay.sh` now checks run health *before* comparing rather than after.

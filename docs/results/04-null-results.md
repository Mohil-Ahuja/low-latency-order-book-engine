# Experiments 6, 7, 8 and 9: four null results

Cache-line padding, memory ordering, branch hints, and huge pages. Each is a
separate build of the same source with one option flipped, five to seven
repetitions per configuration, 200,000 msg/s across 64 symbols.

| config | p50 median | p50 range | p99 median | p99.9 median | huge pages |
|---|---|---|---|---|---|
| baseline (padded, acq/rel, THP on) | 7,512 ns | 6,701 – 9,875 | 28,045 ns | 47,016 ns | 2,048 kB |
| **unpadded** (false sharing) | 7,308 ns | 7,079 – 9,143 | 28,319 ns | 48,522 ns | 0 |
| **seq_cst** memory ordering | 8,871 ns | 7,000 – 9,324 | 24,985 ns | 44,901 ns | 0 |
| **no huge pages** | 8,789 ns | 6,880 – 9,101 | 24,985 ns | 46,218 ns | 0 |

A later run including branch hints, five repetitions:

| config | p50 median | p50 range | p99 median | p99.9 median |
|---|---|---|---|---|
| baseline | 10,140 ns | 8,419 – 12,345 | 41,645 ns | 133,266 ns |
| unpadded | 10,592 ns | 9,868 – 12,131 | 38,748 ns | 114,435 ns |
| `seq_cst` | 10,049 ns | 9,868 – 11,950 | 39,727 ns | 118,797 ns |
| no huge pages | 10,502 ns | 9,958 – 11,045 | 39,472 ns | 119,981 ns |
| **no branch hints** | 10,502 ns | 10,140 – 11,431 | 38,386 ns | 114,435 ns |

**Every p50 range overlaps almost completely.** The medians differ by up to
18%, but each range is roughly 40% wide. None of these four changes produces an
effect this machine can resolve at this workload.

That is the finding. Four experiments, four null results, reported as null
rather than mined for whichever direction the median happened to fall on the
day.

## Why the median alone would have lied

The first run of this experiment used three repetitions and printed only the
median. It produced what looked like clean results: padding worth 21%, huge
pages worth 20%, memory ordering worth nothing.

Then the same `baseline` configuration measured **9,477 ns** in one invocation
and **7,308 ns** in the next — a 30% swing with nothing changed. The effects
being claimed were smaller than the noise between runs of the identical build.

Printing the min and max alongside the median is what made that visible, and it
is now the default in `scripts/run_build_experiments.sh`.

## Experiment 6 — false sharing: null, and the experiment is at fault

This was expected to be the dramatic one. Putting the producer's and consumer's
indices on the same cache line should mean every push invalidates the
consumer's copy and every pop invalidates the producer's.

It measured nothing, and the reason is visible elsewhere in the results: the
ring is essentially **uncontended** at these rates. Mean batch size is 1.00
datagrams per receive call and the consumer keeps up comfortably, so the
producer and consumer almost never touch their indices at the same moment.
False sharing is a cost of *simultaneous* access to a shared line. If the two
threads are never in the ring together, removing the padding removes a cost
that was never being paid.

The experiment as constructed does not create the condition it is testing for —
the same defect as the receive-backend comparison, where the batching backends
were measured with nothing to batch. Demonstrating false sharing here would
need a workload that keeps the ring genuinely busy: far higher packet rates, or
a deliberately slowed consumer so both ends are hammering the indices at once.

## Experiment 7 — memory ordering: null, and predicted

This one was expected to be null before it was run, and the prediction was
recorded in the plan rather than after the fact.

x86 has a strongly ordered memory model. Loads are already acquire and stores
are already release at the hardware level, so `memory_order_acquire` and
`memory_order_release` compile to plain `mov` instructions — identical
machine code to `memory_order_relaxed`. Upgrading to `seq_cst` adds a fence on
the store side only. At roughly 5,000 stores per second into the ring, that
fence is invisible.

The useful part of this result is what it implies for portability, which the
measurement cannot show: the same code on ARM, which has a weak memory model,
would compile the acquire/release version to explicit barrier instructions and
the difference would be real. **The null result here is a property of the
architecture, not of the code.** Reporting it as "memory ordering doesn't
matter" would be the wrong lesson.

## Experiment 9 — huge pages: null, and partly unmeasurable

Two separate problems.

First, `MADV_HUGEPAGE` is **advisory**. The kernel grants it when it can and
declines when memory is fragmented. Across these runs the same configuration —
huge pages explicitly enabled — reported anywhere between **0 and 2,048 kB** of
anonymous huge pages backing the process. The option was on; the pages
sometimes were not.

That inconsistency is itself the result worth reporting. A configuration that
only sometimes takes effect cannot support a latency conclusion in either
direction, and the reason it is visible at all is that the engine now prints
`anon huge pages` from `/proc/self/smaps_rollup`. Before that column existed,
this experiment reported a confident 20% improvement from a feature that had
not been applied.

Second, even when granted, there is a good reason to expect little: the working
set the book thread actually touches is the handful of price levels near the
touch, which fits comfortably in L1. The level arrays behind them are mostly
cold. TLB coverage matters when you stride across a large region; this workload
does not.

## Experiment 8 -- branch hints: null, and predicted in writing first

`__builtin_expect` on the predictable branches: the order lookup that almost
always hits, the price that almost always lands inside the window, the pool
that almost never needs to grow, the message length that is almost never
malformed.

Baseline 10,140 ns against 10,502 ns without hints -- a 3.5% difference, with
ranges (8,419-12,345 and 10,140-11,431) that overlap almost entirely.

The prediction was recorded in `include/lob/branch.h` before the measurement
rather than after, which is the only thing that makes a negative result mean
anything. The reasoning was that these branches are highly predictable and a
modern out-of-order core's predictor learns them within a few thousand
iterations regardless of what the source says; static hints mainly affect code
layout, and that matters little when the hot loop already fits in cache.

The hints stay in the tree. They cost nothing measurable, they document intent
for a reader, and on a colder or more branchy path they might matter. What
they do not do is justify a line in a performance write-up claiming they helped.

## What these four have in common

Each was a compile-time switch, chosen so the comparison would be cheap to run
— and then none was actually run until the whole project was otherwise
finished. When they finally were, all four came back null, and one of them
(huge pages) had been silently not applying at all.

The switches were the easy part. Actually running them, with enough
repetitions to know whether the answer meant anything, was the part that got
deferred — and deferring it is how a project ends up with four plausible
numbers in a table that the data does not support.

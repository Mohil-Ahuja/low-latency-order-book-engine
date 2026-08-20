# Experiments 6, 7 and 9: three null results

Cache-line padding, memory ordering, and huge pages. Each is a separate build
of the same source with one option flipped, seven repetitions per
configuration, 200,000 msg/s across 64 symbols.

| config | p50 median | p50 range | p99 median | p99.9 median | huge pages |
|---|---|---|---|---|---|
| baseline (padded, acq/rel, THP on) | 7,512 ns | 6,701 – 9,875 | 28,045 ns | 47,016 ns | 2,048 kB |
| **unpadded** (false sharing) | 7,308 ns | 7,079 – 9,143 | 28,319 ns | 48,522 ns | 0 |
| **seq_cst** memory ordering | 8,871 ns | 7,000 – 9,324 | 24,985 ns | 44,901 ns | 0 |
| **no huge pages** | 8,789 ns | 6,880 – 9,101 | 24,985 ns | 46,218 ns | 0 |

**All four p50 ranges overlap almost completely.** The medians differ by up to
18%, but every range is roughly 40% wide. None of these three changes produces
an effect this machine can resolve at this workload.

That is the finding. Three experiments, three null results, and they are
reported as null rather than mined for whichever direction the median happened
to fall in on the day.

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
touch, which fits comfortably in L1. The 12 MB of level arrays are mostly cold.
TLB coverage matters when you stride across a large region; this workload does
not.

## What these three have in common

Each was built as a compile-time switch in the very first commit specifically
so the comparison would be cheap to run — and then none of them was run until
the whole project was otherwise finished. When they finally were run, all three
came back null, and one of them (huge pages) had been silently not applying at
all.

The switches were the easy part. Actually running them, with enough
repetitions to know whether the answer meant anything, was the part that got
deferred — and deferring it is how a project ends up with three plausible
numbers in a table that the data does not support.

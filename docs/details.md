# Full write-up

The design, every experiment, and what went wrong along the way. The [README](../README.md) has the short version.

A market data feed handler and order book reconstruction engine in C++23.

It reads a NASDAQ ITCH 5.0 feed off a real UDP multicast socket, rebuilds the
live limit order book, and reports its own latency as a distribution rather
than an average.

**3,000,000 messages/second sustained with zero loss.** Validated against
**15,213,070 real NASDAQ ITCH messages** from an actual trading session.

Every number on this page was measured on the machine described in
[Limitations](#limitations), with the methodology written down and the failed
experiments kept in — including the one where **real data showed the synthetic
benchmark was overstating the headline result by 2.5×**.

---

## Contents

- [What this actually does](#what-this-actually-does)
- [Results](#results)
- [How it works](#how-it-works)
- [What was wrong](#what-was-wrong)
- [Correctness](#correctness)
- [How it was measured](#how-it-was-measured)
- [Building and running](#building-and-running)
- [Limitations](#limitations)
- [Repository layout](#repository-layout)

---

## What this actually does

An exchange does not send you the order book. It sends you a firehose of tiny
messages — *order added*, *order cancelled*, *order executed* — and you are
expected to rebuild the book yourself, in order, without falling behind, and
without ever being wrong.

That is the whole problem. Three things make it hard:

1. **Volume.** Millions of messages per second, most of which add or remove
   liquidity that never trades.
2. **Loss.** It arrives over UDP multicast, which has no delivery guarantee. If
   you miss one *order added* message and don't notice, every quote you publish
   for the rest of the day is quietly wrong.
3. **Latency that matters at the tail.** An average of 10 µs is useless
   information if one message in a thousand takes 500 µs — because that
   message is the one that arrives during the burst you actually needed to
   react to.

This project is two programs:

- **`feedsim`** — pretends to be the exchange. Generates ITCH 5.0 messages,
  wraps them in MoldUDP64 frames, and publishes them over real UDP multicast on
  a fixed schedule. It can deliberately drop packets so the loss-handling path
  gets exercised.
- **`bookengine`** — the feed handler. Reads the socket, decodes the messages,
  rebuilds a book per symbol, detects gaps, and measures how long every step
  took.

They run as separate processes and talk through the kernel. The engine is never
fed by a function call pretending to be a network.

---

## Results

### The headline, and the correction real data forced

On **synthetic** data — 64 symbols, 200,000 msg/s, three repetitions:

| | p50 | p99 | p99.9 | per message |
|---|---|---|---|---|
| **Optimized book** (direct-mapped array) | **7.4 µs** | 28.5 µs | 57.9 µs | **185 ns** |
| Naive book (`std::map`) | 26.5 µs | 77.3 µs | 197.5 µs | 662 ns |

**3.6× at p50.** Run-to-run spread on p99.9 is 1.4–1.8×, so that difference is
comfortably outside the noise.

Then the same engine ran against **15 million real NASDAQ messages**:

| | synthetic p50 | **real p50** | synthetic p99.9 | **real p99.9** |
|---|---|---|---|---|
| optimized book | 7.4 µs | **4.74 µs** | 57.9 µs | **41.5 µs** |
| naive book | 26.5 µs | **6.74 µs** | 197.5 µs | **47.5 µs** |
| **speedup** | **3.6×** | **1.42×** | 3.4× | **1.14×** |

**The synthetic benchmark was overstating the result by 2.5×.**

The optimized book is genuinely faster. It is not 3.6× faster on anything
resembling a real market. The cause is book *shape*: the synthetic feed ran 64
symbols to ~168 price levels each, while the real session had 8,906 symbols
averaging **2.7 levels each**. A red-black tree holding three nodes is not
slow, so most of the `std::map` penalty being measured was tree depth that real
books simply do not have.

Neither number is wrong. The synthetic one answers "how much faster on a deep
book"; the real one answers "how much faster on NASDAQ". Only the second is the
question anyone asked, and it took real data to notice the difference.

### The distribution

Both books, same feed, same seed. 25,002 datagrams each. This is measured data:

```
  latency  optimized (direct-mapped array)               naive (std::map)
      4us  .                                             .
      5us  #                                             .
      6us  ########                                      .
      7us  ############################################  #
      8us  ################################              #
     10us  #################                             ##
     12us  #########                                     ###
     14us  #####                                         ##########
     16us  ###                                           ###############################
     19us  ##                                            ###########################
     23us  ##                                            ##################
     28us  ##                                            ##########
     33us  #                                             #######
     39us  #                                             #####
     46us  .                                             ####
     55us  .                                             ###
     66us  .                                             ##
     78us  .                                             #
     93us  .                                             #
    110us  .                                             #
    131us  .                                             .
    156us  .                                             .
    185us  .                                             .
    220us  .                                             .
    262us  .                                             .
    312us  .                                             .
    371us  .                                             .
    441us  .                                             .
    524us  .                                             .
    623us                                                .
    741us                                                .
    882us                                                .
    1.0ms                                                .
    1.2ms                                                .
    1.5ms  .                                             .
    1.8ms  .                                             .
    2.1ms  .
    2.5ms  .
```

A `.` means the bucket is non-empty but too small to draw. Note that **both**
distributions have a tail running three orders of magnitude past their median.
That tail is why this project reports percentiles and never an average — and
those far-right buckets are OS scheduling events, not book work.

For the same data plotted properly, open `results-page.html` in a browser.

### Experiment 1 — the order book

`std::map` price levels with a heap allocation per order, versus a
direct-mapped array with an occupancy bitmap and a preallocated pool.

| Book | p50 | p90 | p99 | p99.9 | p99.99 | max |
|---|---|---|---|---|---|---|
| **Direct-mapped array** | **7.4 µs** | 11.6 µs | 28.5 µs | **57.9 µs** | 171 µs | 485 µs |
| `std::map` | 26.5 µs | 40.3 µs | 77.3 µs | 197.5 µs | 413 µs | 890 µs |

**The win is memory layout, not algorithms.** Both are O(1) or O(log n) with
small constants at these book depths. The naive one simply pays two or three
*dependent* cache misses before it has even located the level it needs to
change — and cancels and deletes, which must first *find* an existing order,
are about 40% of the traffic.

### Experiment 2 — the thread handoff

A mutex and condition variable, versus a lock-free single-producer
single-consumer ring. Same book code on both sides.

| Queue | Book | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|---|
| **Lock-free SPSC** | fast | **8.1 µs** | 12.9 µs | 37.0 µs | 176 µs |
| Lock-free SPSC | naive | 27.7 µs | 43.1 µs | 98.6 µs | 449 µs |
| Mutex + condvar | fast | 33.5 µs | 56.0 µs | 110 µs | 301 µs |
| Mutex + condvar | naive | 53.9 µs | 90.2 µs | 175 µs | 386 µs |

*End to end: kernel receive timestamp → book updated, queue wait included.*

**4.1× at p50** with the same book. The mutex version cannot do better: every
single packet requires a futex wake and a scheduler decision before the
consumer can touch it. Its floor is 25 µs. The lock-free floor is 4.4 µs.

A useful sanity check hides in this table — the *book work* figures barely move
between queues (7.4 µs vs 8.7 µs). The queue should change how long a packet
*waits*, not how long the book *takes*. It doesn't. Good.

### Throughput ceiling

Rate swept until the engine stopped keeping up:

| Requested | Achieved | Mean batch | Kernel drops | Queue drops | Gaps | Book p50 |
|---|---|---|---|---|---|---|
| 1,000,000 | 1,000,003 | 1.06 | 0 | 0 | 0 | 6.4 µs |
| 2,000,000 | 1,999,995 | 1.20 | 0 | 0 | 0 | 5.9 µs |
| 2,500,000 | 2,499,996 | 1.82 | 0 | 0 | 0 | 5.8 µs |
| **3,000,000** | **3,000,007** | 1.80 | **0** | **0** | **0** | **6.0 µs** |
| 3,500,000 | 3,499,958 | 1.79 | 0 | 2,309 | 465 | 7.8 µs |
| 4,000,000 | 3,999,987 | 1.80 | 0 | 2,277 | 197 | 8.4 µs |

**Three million messages per second, sustained, with nothing lost.** It breaks
somewhere between 3.0M and 3.5M.

Two details matter more than the headline:

- **Kernel drops stay at zero even past the breaking point.** The socket is
  never the bottleneck — the book thread is. That is the two-thread design
  working exactly as intended: the reader keeps draining the kernel no matter
  how far behind the consumer falls, so losses happen in *our* ring where we
  can count and attribute them, instead of invisibly inside the kernel.
- **The queue drops show up as sequence gaps.** 2,309 dropped datagrams became
  465 reported gaps. Those gaps are *ours*, not the feed's, and both numbers
  are reported separately so they can never be confused. A handler that
  reported only "465 gaps" would be blaming the network for its own slowness.

### Experiment 5 — receive backends

The first attempt produced nothing, and the reason was one column: **mean batch
size was 1.00 for every backend.** At 40 messages per datagram, 200,000 msg/s is
only 5,000 *datagrams* per second. `recvmmsg`, `io_uring` and SQPOLL all exist
to amortize kernel entry across many packets, and all were measured with that
mechanism switched off. **Message rate and packet rate are different things**,
and only the second one stresses the receive path.

Re-run at one message per datagram -- 120,000 datagrams/s, a 24x higher packet
rate. All correct, zero drops, zero gaps:

| backend | **mean batch** | book p50 | end-to-end p50 | end-to-end p99.9 |
|---|---|---|---|---|
| `recv` | 1.00 | 362 ns | **611 ns** | **117.3 us** |
| `recvmmsg` | 2.11 | 481 ns | 1.5 us | 153.5 us |
| `io_uring` | **28.89** | 359 ns | 2.0 us | 118.7 us |
| `io_uring` + SQPOLL | 4.19 | 503 ns | 2.5 us | 144.9 us |

**Batching works, and makes latency worse.** `io_uring` retrieves 29x more
packets per call and is **3.3x slower at p50**. The book work is identical
(359 vs 362 ns), so the entire difference is waiting: a batch of 29 is handed
over when the 29th arrives, meaning the first has been sitting in the kernel
since before the other 28 existed. Batching doesn't make packets arrive sooner
-- it makes the syscall cheaper by delaying the early ones.

For a feed handler, **the ordinary `recv()` loop is the right default**.
`io_uring` suits a receiver whose problem is syscall volume rather than
reaction time. That isn't this program.

**And SQPOLL delivers datagrams out of order.** An early run reported 68
sequence gaps while receiving all 600,000 datagrams with zero drops anywhere --
an impossible combination that turned out to be the evidence. With 64 receives
in flight and a kernel thread draining submissions asynchronously, completions
bear no relation to arrival order. That exposed a real hole in the *engine*:
UDP never promised ordering, the plan called for a reorder buffer from the
start, and it had never been built -- loopback had simply been delivering in
order. There is one now; against SQPOLL it rescued **326,376 packets** that
would otherwise have been reported as loss.

Full write-up:
[`docs/results/06-receive-backends-resolved.md`](results/06-receive-backends-resolved.md).

### Real market data

Source: NASDAQ TotalView-ITCH 5.0, 30 December 2019 — a prefix of the
published capture, **15,213,070 messages**, 8,906 symbols.

Real captures have no ground truth: the exchange publishes the messages it
sent, not the book it built. Correctness is therefore established
**differentially** — the capture is replayed through both books and their state
compared after every single message:

```
replaying 15213070 messages from data/sample.itch through both books
no divergence across 15213070 messages (13838945 applied, 0 skipped)
```

End to end over real multicast, both reconstructions matched exactly across
**23,782 price levels**, zero drops and zero gaps in both runs.

**The real message mix versus what the simulator had been guessing:**

| message | real | synthetic |
|---|---|---|
| Add Order (`A`+`F`) | 38.4% | 50% |
| Order Delete (`D`) | 37.4% | 28% |
| Order Cancel (`X`) | 12.2% | 12% |
| Order Replace (`U`) | 5.0% | 2% |
| Order Executed (`E`+`C`) | **0.3%** | **7%** |

Cancels were guessed almost exactly. **Executions were overstated more than
twentyfold** — real markets overwhelmingly post and cancel liquidity that never
trades. A further 232,883 messages were of types the book doesn't decode
(trading actions, LULD bands, imbalances); they're counted and skipped.

Full write-up, including three bugs only real data exposed:
[`docs/results/05-real-data.md`](results/05-real-data.md).

### Experiments 6, 7, 8 and 9 — four null results

Cache-line padding, memory ordering, branch hints, and huge pages. Separate
builds, one option flipped each, five to seven repetitions:

| config | p50 median | p50 range | p99.9 median | huge pages |
|---|---|---|---|---|
| baseline (padded, acq/rel, THP on) | 7,512 ns | 6,701 – 9,875 | 47,016 ns | 2,048 kB |
| unpadded — *false sharing* | 7,308 ns | 7,079 – 9,143 | 48,522 ns | 0 |
| `seq_cst` memory ordering | 8,871 ns | 7,000 – 9,324 | 44,901 ns | 0 |
| no huge pages | 8,789 ns | 6,880 – 9,101 | 46,218 ns | 0 |
| no branch hints | 10,502 ns | 10,140 – 11,431 | 114,435 ns | 8,192 kB |

**Every range overlaps almost completely.** The medians differ by up to 18%,
but each range is ~40% wide. None of these four changes produces an effect
this machine can resolve.

The first attempt used three repetitions and printed only the median. It gave
clean-looking answers: padding worth 21%, huge pages worth 20%. Then the
identical `baseline` build measured 9,477 ns in one invocation and 7,308 ns in
the next — a 30% swing with nothing changed. **The claimed effects were smaller
than the noise between runs of the same binary.** Printing min and max is what
made that visible.

Each null has a reason worth more than the number:

- **False sharing (6)** — the ring is essentially *uncontended*. Mean batch is
  1.00 and the consumer keeps up, so the two threads almost never touch the
  indices simultaneously. False sharing is a cost of *concurrent* access; the
  experiment doesn't create the condition it tests for. Same defect as the
  receive-backend comparison.
- **Memory ordering (7)** — predicted null *before* running, and correctly. On
  x86, acquire/release loads and stores compile to plain `mov`; `seq_cst` adds
  a fence only on stores. The result is a property of **the architecture, not
  the code** — the same source on ARM would emit real barriers and the
  difference would be real. "Memory ordering doesn't matter" would be the wrong
  lesson to draw.
- **Huge pages (9)** — `MADV_HUGEPAGE` is *advisory*. The same configuration
  with huge pages enabled reported anywhere between **0 and 2,048 kB** actually
  backed across runs. Before the engine printed `anon huge pages` from
  `/proc/self/smaps_rollup`, this experiment reported a confident 20%
  improvement **from a feature that had not been applied**.

- **Branch hints (8)** — `__builtin_expect` on the branches that are
  almost always taken one way. 10,140 ns against 10,502 ns without them,
  ranges overlapping. The prediction was written into `include/lob/branch.h`
  *before* the measurement, which is the only thing that makes a negative
  result mean anything: these branches are highly predictable and the
  hardware predictor learns them regardless of what the source says. The
  hints stay — they cost nothing and document intent — but they earn no
  line in a performance claim.

Full write-up: [`docs/results/04-null-results.md`](results/04-null-results.md).

## How it works

```
┌────────────────────────┐      UDP multicast 239.192.0.1:31337
│  feedsim (process A)   │  ─────  MoldUDP64 framed ITCH 5.0  ─────►
│  ITCH 5.0 encoder      │
│  open-loop rate control│
│  gap / reorder injector│
└────────────────────────┘
                                             │
┌────────────────────────────────────────────▼───────────────────────┐
│  bookengine (process B)                                            │
│                                                                    │
│  RX thread (pinned, core 2)          Book thread (pinned, core 4)  │
│  ├ recv / recvmmsg / io_uring        ├ MoldUDP64 unframe           │
│  ├ SO_TIMESTAMPNS kernel arrival     ├ sequence gap check          │
│  ├ rdtscp t0                         ├ ITCH decode (big-endian)    │
│  └ push ──────► SPSC ring ─────────► ├ apply to per-symbol book    │
│                 lock-free            ├ rdtscp t1                   │
│                 padded indices       └ histogram.record(t1 - t0)   │
└────────────────────────────────────────────────────────────────────┘
```

**Why two threads.** So a slow consumer can never stall the reader. If the book
thread falls behind, packets pile up in the ring and eventually drop — but the
kernel's receive buffer keeps being drained, so we always know exactly what we
lost and why.

**The order book.** Per symbol, per side:

- Price levels are a **direct-mapped array** indexed by tick offset —
  `(price - base) / tick` — so finding a level is an array index, not a
  red-black tree descent.
- An **occupancy bitmap** over those levels, scanned with `countl_zero` /
  `countr_zero`, so the best bid/ask is a couple of instructions rather than a
  pointer chase to the tree's leftmost node.
- Orders sit in a **preallocated pool**, linked into an **intrusive FIFO list**
  per level, which preserves time priority and makes "where am I in the queue"
  answerable.
- An **open-addressing hash map** from order reference to pool slot, so cancels
  and executions are one cache line instead of a chained-bucket walk.
- **Nothing is allocated after startup.**

Prices outside the window fall back to an exact (slower) path rather than being
silently merged — see [What was wrong](#what-was-wrong).

**The ring buffer.** Bounded, power-of-two, fixed 2 KB slots so nothing
allocates on the hot path. Producer and consumer indices are on separate cache
lines, and each side keeps a **cached copy of the other's index**, so the
contended line is only touched when the queue looks full or empty.

**Gap detection.** MoldUDP64 sequence numbers tell you what happened to a
datagram, and the three cases need different responses:

| Case | Response |
|---|---|
| **Loss** | Record it, resynchronize, mark the book `STALE` |
| **Duplicate** | Drop silently — normal on dual-line feeds |
| **Reorder** | Handled by the same sequence arithmetic |

When messages are lost and cannot be recovered, the book is marked stale and
says so. A handler that cannot distinguish "I am complete" from "I am missing
orders I will never see" will publish a confidently wrong book, which is the
worst failure mode available to it.

---

## What was wrong

The measurement was wrong before the code was. These are kept in because a
wrong measurement that produces a plausible-looking result is a more useful
lesson than a clean one.

### The platform lied about the clock

Under WSL2 the kernel prints `Marking TSC unstable due to running on Hyper-V`
and hides the `constant_tsc` and `nonstop_tsc` flags, because Hyper-V
synthesizes CPUID. A harness that trusted those flags would have refused to run
on a perfectly timeable CPU.

Measuring directly instead showed the tick rate varies by **0.9 parts per
million** across ten independent windows. It is invariant in practice.

Worse, calibration caught a **6.5% systematic error**: the guest TSC runs at
2.7595 GHz against a 2.592 GHz nominal, because the hypervisor scales it.
Deriving nanoseconds from the nominal figure would have put a silent,
self-consistent, completely invisible error into every latency in the project.

### The simulator was the thing being measured

Generating messages inside the send loop made the sender miss its schedule by
up to **12 ms**, then burst to catch up. The engine reported a p50 of 36 µs
against a 4 µs floor.

That latency was real — it just belonged to the generator, not the engine. The
whole message stream is now built *before* the timed loop starts, which does
nothing but pace and `sendto`.

### A result that did not survive repetition

One early run showed the mutex queue beating the lock-free ring by **2.8× at
p99.9** — that busy-polling trades tail behaviour for median. A striking,
counterintuitive, very publishable finding.

It came from the run above, where the tail being measured was the simulator's.
Three repetitions with a corrected generator reversed it completely. **A single
run is not a result.**

### The fuzzer tested the happy path twice

The direct-mapped book finds a level with `(price - base) / tick`. Integer
division silently merges any price *not* on the tick grid into its neighbour —
the book reports one price level where the feed described two.

The differential fuzzer never caught this, because it only ever generated
tick-aligned prices. It was testing the implementation against exactly the
input the implementation assumed. The end-to-end comparison against the
simulator found it in one run.

Fixed in three places: the generator now snaps to the tick grid (as real venues
require above $1), the book verifies alignment and routes anything unaligned to
an exact path so it is *slower rather than wrong*, and the fuzzer now emits
misaligned prices one time in eight.

### Gap detection was off by six orders of magnitude

43 deliberately dropped datagrams were reported as **24,022 gaps** and
**11,559,403,326 missing messages**.

The tracker recorded a gap but never advanced its expectation past it, so every
later packet was compared against a sequence number that had stopped moving and
looked like a fresh gap. The comment claimed a recovery path would resynchronize;
no such caller existed.

Now exact: 43 drops → 43 gaps → 1,720 missing messages.

### io_uring was starving itself

One SQPOLL run reported a sequence gap and a book mismatch while kernel drops
stayed at **zero** — a self-contradictory combination, since a packet the
kernel was never asked for cannot be dropped by the kernel.

The backend keeps 64 receive buffers in flight and re-arms each on completion.
`arm()` fetched a submission-queue entry and, if the queue happened to be full,
returned silently — permanently retiring that slot. Each failure shrank the
pool of posted receives until the backend had starved itself, and the packets
it never asked for appeared downstream as gaps.

### Real data found three bugs synthetic data could not

**The engine discarded queued packets at shutdown.** The consumer stopped the
instant the receive thread went idle, abandoning whatever was still in the
ring — one replay finished with 2,470 of 170,780 datagrams unprocessed.
Invisible synthetically, because the consumer always kept up and the queue was
empty when the feed stopped.

**The price window was sized for an excursion no equity makes.** 4,096 ticks,
196 KB per book — harmless at 64 symbols. On a session declaring 8,906 it meant
**1.5 GB of zeroing before the open**, stalling the book thread long enough to
overflow the ring and drop 4,339 datagrams. Now 1,024 ticks and 48 KB.

**Latency measurement had no warmup.** A real session opens with a Stock
Directory message for every listed symbol, and the engine allocates each book's
storage as it sees them. Correct timing — before trading — but it landed inside
the measured path: book-apply p99.9 read **7.3 ms** and max **36 ms**, in a run
that was simultaneously 1.7× faster than naive at the median. Warmup was in the
plan from the beginning and had simply never been implemented.

**And a comparison that reported a bug that wasn't there.** `run_replay.sh`
first diffed the two reconstructions immediately and reported a mismatch that
looked exactly like a book bug. The real cause was one run losing 90,715
messages to ring overflow — which the engine had reported plainly in its own
output. Two runs that received different data cannot be compared; run health is
now checked *before* the books are diffed, not after.

### I claimed a limitation I had never tested

The Limitations section used to say AF_XDP was "impractical" on this machine.
I never ran a check — I reasoned from the virtual NIC to a conclusion and wrote
it down as a finding. Probing it properly showed `socket(AF_XDP)` succeeds,
`xdpgeneric` attaches on `lo`, and bpffs is mounted.

The corrected statement is narrower and less flattering: AF_XDP is
unimplemented because it is a lot of work, not because it cannot run here.

Two build options had the same shape. `LOB_HUGEPAGES` and `LOB_ASSERT_NOALLOC`
were advertised in CMake from the first commit and wired to **nothing** —
`order_book.h` documented a zero-allocation guarantee that no code enforced.
Both are now implemented: huge pages are advised on the ring and level arrays
with the result verified from `/proc/self/smaps_rollup`, and the debug build
replaces global `operator new` to abort on any allocation once the engine
reaches steady state.

### A Linux trap worth knowing

`recvmmsg`'s timeout argument is only checked **between** received datagrams,
never before the first one. On a silent feed it blocks forever no matter what
timespec you pass. The engine hung indefinitely at shutdown until
`SO_RCVTIMEO` was also set on the socket.

---

## Correctness

Performance claims are worthless without this, so it **gates** the
measurements rather than following them.

**End-to-end ground truth.** The simulator maintains its own copy of the book
as it generates. Every run compares the engine's reconstruction against it —
12,772 price levels across 64 symbols, byte-identical, or the run fails.

**Differential fuzzing.** About 870,000 randomly generated but always-valid
operations replayed through *both* the optimized book and the naive `std::map`
reference, asserting identical state after every single operation. The two
implementations share no code. For them to agree, both have to be right.

This is also what found a bug in the *reference* implementation:
`cancel_shares` never decremented a level's order count when a partial cancel
consumed the whole order. The end-to-end check could not see it, because both
the simulator and the engine were running the same buggy code.

**Sanitizers.** All five suites run clean under ThreadSanitizer — which is the
only thing that actually validates the lock-free ring's memory ordering, since
on x86's strong model a missing release barrier usually still works — and under
AddressSanitizer + UBSan. The `feedsim` and `bookengine` binaries themselves
also run clean end-to-end under ASan with matching books.

```
$ bash scripts/check_all.sh

=== Release build (warnings are failures) ===
  PASS clean build, no warnings
=== Unit and differential tests (Release) ===
  PASS 100% tests passed, 0 tests failed out of 5
=== ThreadSanitizer ===
  PASS no data races
=== AddressSanitizer + UndefinedBehaviorSanitizer ===
  PASS no memory or UB errors
=== End-to-end book reconstruction ===
  PASS (12772 price levels across 64 symbols)
=== Timing capability ===
  PASS verdict : STABLE - deltas are trustworthy
       worst deviation    : 1.1 ppm
       timer overhead     : 34 ticks (13.1 ns)

All checks passed. Measurements from this tree are worth reporting.
```

The last two figures are re-measured on every run and do move — TSC stability
has come out between 0.9 and 1.7 ppm, and timer overhead between 8 and 13 ns,
depending on what else the machine is doing. Both are far below anything this
project draws a conclusion from, which is the point of printing them.

---

## How it was measured

The part worth probing hardest.

**Open-loop load generation.** Packet *N* is due at `start + N/rate` regardless
of what the engine is doing. A closed-loop generator — send, wait for the
consumer, send again — stalls when the consumer stalls and therefore *stops
sampling exactly the slow period you care about*. That is **coordinated
omission**, and it is why a great many published latency figures are quietly
fictional. Schedule misses here are counted and reported, never absorbed.

**The TSC is validated by measurement, not by flags**, calibrated against
`CLOCK_MONOTONIC`, with the timer's own cost measured and subtracted.

**The measurement floor is stated up front.** Back-to-back timestamp pairs with
nothing between them:

| | value |
|---|---|
| p50 | 8.0 ns |
| p99.9 | 9.4 ns |
| **max** | **27.9 µs** |

That maximum is **3,000× the p99.9**, caused by a single scheduler preemption
between two adjacent instructions. It is the entire argument for reporting
percentiles instead of averages or maxima, and it sets the honest expectation
that every tail on this machine contains events the code did not cause.

**Work and waiting are measured separately.** Without that split, the baseline
looked like a queueing problem. It wasn't — queue wait was under 1 µs and the
book was simply slow. Two problems with completely different fixes, and
indistinguishable in the end-to-end number alone.

**Every configuration is run repeatedly**, with the spread reported. The tail
moves by up to 1.8× between identical runs.

**Run-health columns** — kernel drops, queue drops, gaps, schedule misses — sit
beside every latency table, so a fast *wrong* run can never be read as a fast
*right* one.

---

## Building and running

Requires Linux. The hot path uses `sched_setaffinity`, `recvmmsg`, `io_uring`
and `SO_TIMESTAMPNS`; there is no Windows equivalent, so build under WSL2.

```bash
bash scripts/setup_env.sh          # toolchain, liburing, gtest
cmake --preset release
cmake --build build/release
```

**First, ask whether this machine can be trusted to measure anything:**

```bash
./build/release/bench/tsc_probe
```

**Then run the engine against a feed and verify the book:**

```bash
sudo bash scripts/enable_multicast_lo.sh   # lo has no MULTICAST flag by default
bash scripts/run_e2e.sh
```

**Reproduce the experiments:**

```bash
python3 scripts/run_experiments.py --sweep matrix --reps 3   # book, queue
python3 scripts/run_experiments.py --sweep rx     --reps 3   # receive backends
bash scripts/rate_sweep.sh 1000000 2000000 3000000 3500000   # find the ceiling
```

**Run every check, including sanitizers:**

```bash
bash scripts/check_all.sh
```

Useful flags on `bookengine`: `--book fast|naive`, `--queue spsc|mutex`,
`--rx recv|recvmmsg|iouring|iouring-sqpoll`. On `feedsim`: `--rate`,
`--duration`, `--symbols`, `--drop-rate`.

---

## Limitations

Stated because they are real, not because they are minor.

- **One laptop, no real NIC, virtualized.** An i7-9750HF (6C/12T mobile) under
  WSL2 — no `isolcpus`, no kernel-bypass hardware, no tuned network stack. Tail
  latencies contain OS scheduling events that pinning reduces and nothing here
  eliminates.
- **AF_XDP is not implemented.** An earlier version of this README claimed it
  was *impractical* under WSL2. That was an assumption stated as a finding, and
  testing it (`scripts/probe_afxdp.sh`) showed it was wrong: `socket(AF_XDP)`
  succeeds, `xdpgeneric` attaches on `lo`, and bpffs is mounted. What remains
  true is narrower — the `hv_netvsc` virtual NIC will not support *zero-copy*
  mode, so any implementation here would run in generic (SKB) mode, which sits
  after packet allocation and is typically **slower** than an ordinary socket.
  It is unimplemented because it is a substantial piece of work, not because it
  is impossible.
- **The real capture is a prefix, not a whole session.** It covers the open and
  early trading, which is the burstiest part, but not the close. A full day is
  3.5-16 GB compressed, and the reader maps a bounded prefix so disk I/O never
  lands on the timed path.
- **The guest has 3.9 GB of RAM**, half of a 7.9 GB host, so raising it would
  starve Windows. That ceiling is what forced the capture to be memory-mapped
  rather than read; an in-process differential over the whole file peaked at
  1.4 GB resident before that change.
- **Experiment 8 covers branch hints only.** The struct-of-arrays half of that
  row was not attempted: `Level` is 24 bytes and every field is touched
  together on an add, so splitting it would spread one cache line across four.


---

## Repository layout

```
include/lob/
  order_book.h      direct-mapped levels, occupancy bitmap, intrusive queues
  naive_book.h      std::map reference implementation and fuzzing oracle
  ring_buffer.h     lock-free SPSC ring, padded, cached opposite indices
  mutex_queue.h     the mutex + condvar baseline it is compared against
  itch.h            ITCH 5.0 decoder, template-dispatched
  itch_encode.h     the exact inverse, for the simulator
  moldudp64.h       framing and sequence tracking
  histogram.h       fixed 30 KB log-linear buckets, O(1) allocation-free
  tsc.h             rdtscp, capability probe, calibration, stability check
  flat_hash_map.h   open-addressing order_ref -> pool slot
  rx_backend.h      swappable receive paths
  affinity.h        pinning and SCHED_FIFO, with honest status reporting

src/feedsim/        generator, encoder, open-loop publisher
src/engine/         RX thread, book thread, reporting
src/core/           TSC, histogram, sockets, receive backends

tests/              differential fuzz, ITCH round trip, ring buffer,
                    sequence tracker, compile smoke
bench/              tsc_probe
scripts/            setup, experiments, rate sweep, end-to-end, check_all
docs/results/       per-experiment write-ups with methodology and failures
docs/results-page.html   the same results with the distribution plotted
```

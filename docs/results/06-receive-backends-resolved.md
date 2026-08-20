# Experiment 5, resolved: batching is a throughput trade, not a latency win

The first attempt at this experiment produced nothing, for a reason visible in
one column: **mean batch size was 1.00 datagrams per receive call for every
backend.** `recvmmsg`, `io_uring` and SQPOLL all exist to amortize the cost of
getting packets out of the kernel across many at once, and every one of them
was being measured with that mechanism switched off.

The mistake was in the experiment, not the code. At 40 messages per datagram,
200,000 msg/s is only **5,000 datagrams per second** — one every 200 µs. The
receive path was never under pressure, because *message* rate and *packet* rate
are different things and only the second one matters here.

## Re-run at a packet rate that actually stresses the receive path

One message per datagram, 120,000 msg/s — so **120,000 datagrams per second**,
a 24× higher packet rate. Three repetitions, all verified correct with zero
kernel drops, zero queue drops and zero sequence gaps.

| backend | **mean batch** | book p50 | end-to-end p50 | end-to-end p99 | end-to-end p99.9 |
|---|---|---|---|---|---|
| `recv` | 1.00 | 362 ns | **611 ns** | **10.4 µs** | **117.3 µs** |
| `recvmmsg` | 2.11 | 481 ns | 1.5 µs | 18.5 µs | 153.5 µs |
| `io_uring` | **28.89** | 359 ns | 2.0 µs | 29.7 µs | 118.7 µs |
| `io_uring` + SQPOLL | 4.19 | 503 ns | 2.5 µs | 23.0 µs | 144.9 µs |

Batching now engages properly: `io_uring` pulls **28.89 datagrams per call**
against `recv`'s one.

## And plain `recv()` still wins on latency

That is the result, and it is not the one the exercise was set up to find.

`io_uring` retrieves 29× more packets per call and is **3.3× slower at p50 end
to end**. The book work is identical (359 ns vs 362 ns), so the difference is
entirely in how long a packet waits before the engine sees it.

The mechanism is obvious in hindsight. A batch of 29 datagrams is handed over
when the 29th arrives — which means the first one has been sitting in the
kernel since before the other 28 showed up. Batching does not make packets
arrive sooner; it makes the *syscall* cheaper per packet by delaying the early
ones. That is an excellent trade for a system measured in packets per second
and a bad one for a system measured in time-to-first-packet.

At p99.9 the ordering collapses to noise: 117 µs for `recv` against 119 µs for
`io_uring`, well inside the 1.2–1.6× run-to-run spread.

The honest summary is therefore two findings, not one:

- **At realistic datagram rates** (40 messages per packet, ~5k datagrams/s),
  no backend batches at all and the choice is irrelevant.
- **At high datagram rates**, batching works exactly as designed and makes
  median latency worse. For a feed handler, the ordinary `recv()` loop is the
  right default.

`io_uring` would be the right choice for a receiver whose problem is syscall
volume rather than reaction time. That is not this program.

## SQPOLL delivers datagrams out of order

The finding that took longest to understand, and the most useful one.

An early SQPOLL run reported **68 sequence gaps** while the engine had received
all 600,000 datagrams the simulator sent, with zero drops at every layer.
Nothing had been lost. The packets were handed back **out of order**.

With 64 receives in flight and a kernel thread draining the submission queue
asynchronously, io_uring completions bear no relation to the order the
datagrams arrived in. Plain `io_uring` preserved order in every run; only
SQPOLL reordered.

The sequence tracker classified anything ahead of expectation as loss, so
reordering was reported as gaps and the book was marked `STALE` over data that
had arrived intact.

**This was a real hole in the engine, not just in the backend.** UDP makes no
ordering guarantee and a real multicast feed reorders too. The plan called for
a reorder buffer from the start and it had never been built; the engine had
been getting away with it because loopback happens to deliver in order.

There is now a bounded reorder buffer. A packet that arrives ahead of its turn
is held rather than acted on, and released once its predecessors arrive; only
when the buffer fills is the shortfall declared genuine loss. Against SQPOLL it
rescued **326,376 packets** that would otherwise have been reported as gaps.

Sizing it was itself instructive. The first guess of 64 slots sat pinned at its
limit and still declared 5,099 false gaps. At 256 slots every backend now
reports zero gaps and a correct book. Ordinary network reordering needs a small
fraction of that — the buffer is sized by the worst mechanism the engine has to
tolerate, not the typical one.

## What made this experiment resolvable

Three things, in order:

1. **Noticing the mean batch column.** Without it the first run's numbers
   looked publishable. They described four backends doing identical work.
2. **Separating packet rate from message rate.** The variable that matters was
   not the one being swept.
3. **Trusting the contradiction.** "68 gaps, zero drops, everything received"
   cannot all be true of a lossy feed, and the impossible combination was the
   evidence that pointed at ordering.

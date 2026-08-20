# Throughput ceiling, and why experiment 5 has no winner

## Where the engine breaks

Rate swept until the engine stopped keeping up. 64 symbols, 40 messages per
datagram, lock-free ring, optimized book, `recvmmsg` receive path.

| requested | achieved | mean batch | kernel drops | queue drops | gaps | book p50 |
|---|---|---|---|---|---|---|
| 200,000 | 200,007 | 1.02 | 0 | 0 | 0 | 6.6 µs |
| 500,000 | 500,006 | 1.03 | 0 | 0 | 0 | 6.7 µs |
| 1,000,000 | 1,000,003 | 1.06 | 0 | 0 | 0 | 6.4 µs |
| 2,000,000 | 1,999,995 | 1.20 | 0 | 0 | 0 | 5.9 µs |
| 2,500,000 | 2,499,996 | 1.82 | 0 | 0 | 0 | 5.8 µs |
| **3,000,000** | **3,000,007** | 1.80 | **0** | **0** | **0** | **6.0 µs** |
| 3,500,000 | 3,499,958 | 1.79 | 0 | 2,309 | 465 | 7.8 µs |
| 4,000,000 | 3,999,987 | 1.80 | 0 | 2,277 | 197 | 8.4 µs |

**Three million messages per second, sustained, with zero loss** and a book
update latency of about 6 µs per 40-message datagram — roughly 150 ns per
message. Between 3.0M and 3.5M the ring begins to fill and the engine starts
dropping.

Two details in that table matter more than the headline:

**Kernel drops stay at zero even past the breaking point.** The socket is never
the bottleneck; the book thread is. That is the design working as intended —
the RX thread keeps draining the kernel no matter how far behind the consumer
falls, so losses happen in our ring where we can count and attribute them,
rather than invisibly inside the kernel.

**The queue drops produce sequence gaps.** 2,309 dropped datagrams became 465
reported gaps at 3.5M. Those gaps are ours, not the feed's, and the engine
reports both numbers separately so the two can never be confused. A handler
that reported only "465 gaps" would be blaming the network for its own
slowness.

## Experiment 5: the receive backend, and an honest non-result

Four receive paths, three repetitions each, all verified correct:

| backend | book p50 | end-to-end p50 | end-to-end p99.9 | mean batch |
|---|---|---|---|---|
| recv | 8.2 µs | 10.0 µs | 408.7 µs | 1.00 |
| recvmmsg | 10.6 µs | 11.5 µs | 2063.3 µs | 1.01 |
| iouring | 9.6 µs | 10.4 µs | 222.8 µs | 1.00 |
| iouring-sqpoll | 10.5 µs | 11.5 µs | 335.4 µs | 1.00 |

**Mean batch size is 1.00 for every backend.** That single column invalidates
any conclusion one might want to draw from the rest of the table.

`recvmmsg`, `io_uring` and SQPOLL all exist to amortize the cost of getting
packets out of the kernel across many packets at once. If every receive call
returns exactly one datagram, none of them is doing the thing it was chosen
for — they are being measured on their fixed overhead alone, with their entire
benefit switched off. The differences above are within or near the run-to-run
spread and mean nothing.

The reason is visible in the rate sweep: batching only reaches 1.8 datagrams
per call at 2.5M msg/s, and by 3.5M the engine is already dropping for
unrelated reasons. On this workload **the receive path is never the
bottleneck**, so replacing it cannot help.

The correct conclusion is therefore a negative one: *at these rates, on this
machine, the choice of receive backend does not matter.* Reporting `io_uring`
as "1.8× better at p99.9" would be technically true of the numbers and
completely misleading about the cause.

What would make this experiment meaningful is a workload where the RX thread is
genuinely saturated — far higher packet rates, or many small datagrams instead
of 40-message batches. That is a change to the experiment, not a change to the
engine, and it is listed as future work rather than quietly presented as a
result.

## A bug the health columns caught

An early SQPOLL run reported a sequence gap and a book mismatch while kernel
drops stayed at zero. That combination is contradictory on its face: if we
never asked the kernel for the packet, the kernel had no reason to drop it.

The cause was in the io_uring backend's slot management. Sixty-four receive
buffers are kept in flight; when one completes it is re-armed and resubmitted.
`arm()` fetched a submission queue entry and, if the queue happened to be full,
returned silently. That slot was then never retried — permanently retired. Each
failure shrank the pool of posted receives until the backend was starving
itself, and the packets it never asked for showed up downstream as gaps.

It now returns a status, failed slots are retried on the next call, and the
count of deferred re-arms is reported in the backend's status line so the
condition stays visible even when it recovers.

The general point: the run-health columns exist precisely so that a fast,
wrong result cannot be mistaken for a fast, right one. This bug was invisible
in the latency numbers, which looked entirely reasonable.

# Low-latency order book engine

Rebuilds live stock order books from NASDAQ's binary market data feed (ITCH 5.0), in C++23.

- **Checked on real data:** replayed 15,213,070 messages from a real NASDAQ session through two separate book implementations and compared them after every message. They never disagreed.
- **Fast:** keeps up with 3 million messages a second over UDP multicast without losing one (simulated feed, on a laptop).
- **Measured honestly:** real data showed that my simulated benchmark had overstated the speedup by 2.5 times. Both results are below.

![Median time to apply one packet: on real NASDAQ messages 4.7 microseconds for the array book and 6.7 for std::map; on the simulated feed 7.4 and 26.5](docs/latency.svg)

## Results

| | Array book | `std::map` book | Speedup |
|:--|--:|--:|--:|
| Real NASDAQ messages, median | 4.7 µs | 6.7 µs | **1.4×** |
| Real NASDAQ messages, 99.9th percentile | 41.5 µs | 47.5 µs | 1.1× |
| Simulated feed, median | 7.4 µs | 26.5 µs | 3.6× |
| Simulated feed, 99.9th percentile | 57.9 µs | 197.5 µs | 3.4× |

Times are for one packet of many messages. The gap shrinks on real data because real books are shallow: 2.7 price levels per symbol on average, against 168 in my simulation. A small `std::map` is not slow.

Other things I measured:

- **Handing packets between threads:** a lock-free ring was 4.1 times faster at the median than a mutex and condition variable.
- **Receiving packets:** plain `recv()` beat `io_uring` by 3.3 times at the median. `io_uring` collects packets in batches, so the first one waits for the rest.
- **No effect:** cache-line padding, memory ordering, branch hints and huge pages made no difference this machine could detect.

## How it works

```
feedsim  ──UDP multicast──►  receive thread  ──lock-free ring──►  book thread
(replays a capture or                                             decodes ITCH, checks for
 makes a feed)                                                    gaps, updates the books
```

- **Books:** price levels sit in an array indexed by price, with a bitmap to find the best bid and ask. Orders come from a pool set up at the start, so nothing is allocated while running.
- **Lost packets:** sequence numbers show whether a packet was lost, repeated or out of order. After a loss that can't be repaired, the book is marked stale.
- **Timing:** packets are sent on a fixed schedule even when the engine falls behind, so slow moments are not hidden.

## How it's tested

- About 870,000 random operations run through both books, compared after each one.
- Every simulated run is compared with the sender's own copy of the book.
- The tests run under ThreadSanitizer, AddressSanitizer and UBSan in CI, along with a full run over a real socket.

## Run it

You need Linux or WSL2, because it uses Linux networking calls.

```bash
bash scripts/setup_env.sh                  # compiler, liburing, gtest
cmake --preset release && cmake --build build/release
sudo bash scripts/enable_multicast_lo.sh   # allow multicast on loopback
bash scripts/run_e2e.sh                    # send a feed and check the books
bash scripts/check_all.sh                  # every test, with sanitizers
```

To use real data, `scripts/fetch_itch_sample.sh` lists NASDAQ's sample files and `scripts/run_replay.sh` replays one.

## Limits

- Everything was measured on one laptop (i7-9750HF under WSL2) over loopback, with no real network card. The slowest times include pauses from the operating system.
- The real capture covers the open and early trading, not the full day.
- At 500,000 messages a second the bursts in real traffic overflowed the queue, which the simulated feed at that rate never did.
- Kernel bypass (AF_XDP) is not implemented.

The [full write-up](docs/details.md) has the design, all nine experiments and the bugs found on the way.

## License

MIT

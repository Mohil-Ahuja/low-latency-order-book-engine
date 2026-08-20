//
// Order book reconstruction engine.
//
// Two pinned threads. The RX thread does nothing but drain the socket and
// hand packets on; the book thread does all the parsing and book maintenance.
// The split exists so a slow consumer can never stall the reader -- if the
// book thread falls behind, packets queue or drop, but the kernel's receive
// buffer keeps being drained.
//
// The queue type is a template parameter rather than an interface so that the
// mutex and lock-free variants compile to genuinely different code with no
// indirect call in either. Experiment 2 compares them; if one of them paid for
// a virtual dispatch the comparison would be measuring the wrong thing.
//
#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "lob/affinity.h"
#include "lob/book_dump.h"
#include "lob/histogram.h"
#include "lob/hugepage.h"
#include "lob/itch.h"
#include "lob/moldudp64.h"
#include "lob/mutex_queue.h"
#include "lob/naive_book.h"
#include "lob/order_book.h"
#include "lob/net.h"
#include "lob/reorder.h"
#include "lob/ring_buffer.h"
#include "lob/rx_backend.h"
#include "lob/tsc.h"

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop.store(true, std::memory_order_relaxed); }

struct Options {
  std::string group = lob::net::kDefaultGroup;
  std::uint16_t port = lob::net::kDefaultPort;
  std::string iface = "127.0.0.1";
  std::string queue = "spsc";  // "spsc" or "mutex"
  std::string book = "fast";   // "fast" or "naive"
  std::string rx = "recvmmsg";  // receive backend (experiment 5)
  unsigned symbols = 64;
  double idle_timeout_s = 2.0;  // stop once the feed has been quiet this long
  std::uint64_t warmup_messages = 200000;
  std::string dump_path;
  std::string csv_path;
  bool realtime = true;
};

[[noreturn]] void usage(const char* argv0) {
  std::fprintf(stderr,
               "usage: %s [options]\n"
               "  --group ADDR      multicast group (default %s)\n"
               "  --port N          udp port (default %u)\n"
               "  --iface ADDR      interface to join on (default 127.0.0.1)\n"
               "  --queue KIND      spsc | mutex   (experiment 2)\n"
               "  --book KIND       fast | naive   (experiment 1)\n"
               "  --rx KIND         receive backend (experiment 5): %s\n"
               "  --symbols N       number of books to allocate (default 64)\n"
               "  --idle-timeout S  exit after this many quiet seconds (default 2)\n"
               "  --warmup N        messages to process before recording latency\n"
               "                    (default 200000)\n"
               "  --dump PATH       write reconstructed book state here on exit\n"
               "  --csv PATH        write the full latency histogram here\n"
               "  --no-realtime     do not request SCHED_FIFO\n",
               argv0, lob::net::kDefaultGroup, lob::net::kDefaultPort,
               lob::rx::available_backends().c_str());
  std::exit(2);
}

Options parse(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto need = [&](const char* name) -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s requires a value\n", name);
        usage(argv[0]);
      }
      return argv[++i];
    };
    if (a == "--group") o.group = need("--group");
    else if (a == "--port") o.port = static_cast<std::uint16_t>(std::atoi(need("--port")));
    else if (a == "--iface") o.iface = need("--iface");
    else if (a == "--queue") o.queue = need("--queue");
    else if (a == "--book") o.book = need("--book");
    else if (a == "--rx") o.rx = need("--rx");
    else if (a == "--symbols") o.symbols = static_cast<unsigned>(std::atoi(need("--symbols")));
    else if (a == "--idle-timeout") o.idle_timeout_s = std::atof(need("--idle-timeout"));
    else if (a == "--warmup")
      o.warmup_messages = std::strtoull(need("--warmup"), nullptr, 0);
    else if (a == "--dump") o.dump_path = need("--dump");
    else if (a == "--csv") o.csv_path = need("--csv");
    else if (a == "--no-realtime") o.realtime = false;
    else usage(argv[0]);
  }
  if (o.queue != "spsc" && o.queue != "mutex") usage(argv[0]);
  if (o.book != "fast" && o.book != "naive") usage(argv[0]);
  return o;
}

// Applies decoded ITCH messages to the per-symbol books. Templated on the
// book type so both implementations run through identical dispatch code and
// the comparison isolates the book itself rather than the plumbing.
template <typename BookT>
struct BookHandler {
  std::vector<BookT>* books = nullptr;

  std::uint64_t applied = 0;
  std::uint64_t trades = 0;
  std::uint64_t unknown = 0;
  std::uint64_t out_of_range = 0;
  std::uint64_t directories = 0;

  BookT* book_for(std::uint16_t locate) {
    if (locate >= books->size()) {
      ++out_of_range;
      return nullptr;
    }
    return &(*books)[locate];
  }

  void on_add_order(const lob::itch::AddOrder& m) {
    if (auto* b = book_for(m.hdr.stock_locate)) {
      b->add_order(m.order_ref, m.side, m.price, m.shares);
      ++applied;
    }
  }
  void on_order_executed(const lob::itch::OrderExecuted& m) {
    if (auto* b = book_for(m.hdr.stock_locate)) {
      b->execute(m.order_ref, m.executed_shares);
      ++applied;
    }
  }
  void on_order_executed_price(const lob::itch::OrderExecutedPrice& m) {
    if (auto* b = book_for(m.hdr.stock_locate)) {
      b->execute(m.order_ref, m.executed_shares);
      ++applied;
    }
  }
  void on_order_cancel(const lob::itch::OrderCancel& m) {
    if (auto* b = book_for(m.hdr.stock_locate)) {
      b->cancel_shares(m.order_ref, m.canceled_shares);
      ++applied;
    }
  }
  void on_order_delete(const lob::itch::OrderDelete& m) {
    if (auto* b = book_for(m.hdr.stock_locate)) {
      b->delete_order(m.order_ref);
      ++applied;
    }
  }
  void on_order_replace(const lob::itch::OrderReplace& m) {
    if (auto* b = book_for(m.hdr.stock_locate)) {
      b->replace(m.original_order_ref, m.new_order_ref, m.price, m.shares);
      ++applied;
    }
  }
  // A non-cross trade prints against hidden liquidity and must NOT touch the
  // book. Applying it here would be an easy and plausible mistake, and the
  // end-of-run comparison against the simulator's book is what would catch it.
  void on_trade(const lob::itch::TradeNonCross&) { ++trades; }
  void on_system_event(const lob::itch::SystemEvent&) {}
  // The exchange defines every symbol before trading opens. Allocating the
  // book's storage here keeps thousands of first-touch allocations off the
  // hot path once the session actually starts.
  void on_stock_directory(const lob::itch::Header& h, const std::uint8_t*) {
    if (auto* b = book_for(h.stock_locate)) {
      b->prepare();
      ++directories;
    }
  }
  void on_unknown(char, std::size_t) { ++unknown; }
};

struct Stats {
  lob::Histogram parse_to_book;  // rx_tsc -> book updated, in TSC ticks
  lob::Histogram wire_to_book;   // kernel timestamp -> book updated, in ns
  // Just the work: framing, decode and book application, with no queue wait
  // included. Subtracting this from parse_to_book gives the time a packet
  // spent sitting in the ring, which separates "the book is slow" from "the
  // consumer could not get to it" -- two problems with entirely different
  // fixes, and indistinguishable in the end-to-end number alone.
  lob::Histogram book_apply;
  std::uint64_t packets = 0;
  std::uint64_t messages = 0;
  std::uint64_t truncated = 0;
  std::uint64_t queue_full_drops = 0;
  std::uint64_t rx_packets = 0;
  std::uint64_t batches = 0;
  std::uint64_t largest_batch = 0;

  // Latency is not recorded until this many messages have been processed.
  //
  // A real session opens with a Stock Directory message for every symbol
  // the exchange lists -- around 8,000 of them -- and the engine allocates
  // each book's storage as it sees them. Before the open is the right
  // moment to do that, but it lands inside the measured path and dominated
  // the tail: book-apply p99.9 read 7.3 ms and max 36 ms, produced by a few
  // thousand 196 KB allocations in the first moments of the run.
  //
  // Excluding startup is standard practice and was always part of the plan;
  // it simply had not been implemented. What is reported below is therefore
  // steady-state latency, and the excluded count is printed so the omission
  // is visible rather than silent.
  std::uint64_t warmup_messages = 0;
  bool recording = false;

  // Checked once per packet, not once per message, so the branch costs nothing
  // measurable on the path it guards.
  bool past_warmup() noexcept {
    if (recording) return true;
    if (messages >= warmup_messages) recording = true;
    return recording;
  }
};

// Processes one datagram: framing, sequence tracking, then every message in it.
template <typename HandlerT>
void apply_messages(const std::uint8_t* data, std::uint32_t len, HandlerT& handler,
                    Stats& stats) {
  lob::mold::MessageIterator it(data + lob::mold::kHeaderSize,
                                len - lob::mold::kHeaderSize);
  std::uint16_t msg_len = 0;
  bool truncated = false;
  while (const std::uint8_t* msg = it.next(msg_len, truncated)) {
    lob::itch::decode(msg, msg_len, handler);
    ++stats.messages;
  }
  if (truncated) ++stats.truncated;
  ++stats.packets;
}

// Processes one datagram: framing, sequence continuity, then every message.
//
// A packet that arrives ahead of its turn is held rather than acted on, and
// released once the packets it was waiting for turn up. Only when the buffer
// fills is the shortfall declared genuine loss. Without that distinction,
// io_uring's out-of-order completions -- 64 receives in flight, completed in
// whatever order the kernel finishes them -- were reported as 68 sequence gaps
// in a run where all 600,000 datagrams arrived and none were dropped.
template <typename HandlerT>
void process_packet(const lob::PacketSlot& slot, HandlerT& handler,
                    lob::mold::SequenceTracker& tracker, Stats& stats,
                    lob::ReorderBuffer& reorder) {
  lob::mold::PacketHeader hdr;
  if (!lob::mold::parse_header(slot.data, slot.len, hdr)) return;

  using Kind = lob::mold::SequenceTracker::Verdict::Kind;
  const auto verdict = tracker.classify(hdr);

  if (verdict.kind == Kind::kDuplicate) return;

  if (verdict.kind == Kind::kGap) {
    // Early, not necessarily lost. Hold it and wait.
    if (reorder.stash(hdr.sequence, hdr.message_count, slot)) return;

    // The buffer is full, so the packets we are waiting for are not coming.
    // Give up on them, resynchronize to the oldest thing we are holding, and
    // let the drain loop below replay everything in order from there.
    tracker.declare_loss(verdict.missing_count);
    std::uint64_t lowest = 0;
    if (reorder.lowest_sequence(lowest) && lowest < hdr.sequence) {
      tracker.skip_to(lowest);
    } else {
      tracker.skip_to(hdr.sequence);
      apply_messages(slot.data, slot.len, handler, stats);
      tracker.accept(hdr);
    }
  } else {
    apply_messages(slot.data, slot.len, handler, stats);
    tracker.accept(hdr);
  }

  // Whatever was waiting on this packet can now run, and so on transitively.
  while (auto* held = reorder.take(tracker.expected())) {
    apply_messages(held->data, held->len, handler, stats);
    lob::mold::PacketHeader held_hdr{};
    held_hdr.sequence = held->sequence;
    held_hdr.message_count = held->count;
    tracker.accept(held_hdr);
    reorder.release(held);
  }
}

// ---------------------------------------------------------------------------

// How many packets are waiting to be processed. Used only at shutdown, to
// drain the queue before stopping the consumer.
template <std::size_t Capacity>
std::size_t queue_depth(const lob::SpscRing<Capacity>& q) {
  return q.size();
}
inline std::size_t queue_depth(lob::MutexQueue& q) { return q.size(); }

template <typename QueueT>
struct Consumer;

// Lock-free path: busy-poll. There is nothing to block on, and a sleeping
// consumer would add its own wakeup latency to every measurement.
template <std::size_t Capacity>
struct Consumer<lob::SpscRing<Capacity>> {
  template <typename HandlerT>
  static void run(lob::SpscRing<Capacity>& queue, HandlerT& handler,
                  lob::mold::SequenceTracker& tracker, Stats& stats,
                  lob::ReorderBuffer& reorder, const std::atomic<bool>& stop) {
    while (!stop.load(std::memory_order_relaxed)) {
      const lob::PacketSlot* slot = queue.peek();
      if (slot == nullptr) {
        // Nothing to do. The pause hint yields the pipeline to the sibling
        // hyperthread and avoids a memory-order-violation stall on exit from
        // the spin, without involving the scheduler.
        __builtin_ia32_pause();
        continue;
      }
      const std::uint64_t kernel_ns = slot->kernel_ns;
      const std::uint64_t rx_tsc = slot->rx_tsc;

      const std::uint64_t work_start = lob::tsc::now();
      process_packet(*slot, handler, tracker, stats, reorder);

      const std::uint64_t done = lob::tsc::now();
      if (stats.past_warmup()) {
        stats.book_apply.record(done - work_start);
        stats.parse_to_book.record(done - rx_tsc);
        if (kernel_ns != 0) {
          const std::uint64_t now_rt = lob::tsc::realtime_ns();
          if (now_rt > kernel_ns) stats.wire_to_book.record(now_rt - kernel_ns);
        }
      }
      queue.pop();
    }
  }
};

// Naive path: block on the condition variable, as the straightforward
// implementation would.
template <>
struct Consumer<lob::MutexQueue> {
  template <typename HandlerT>
  static void run(lob::MutexQueue& queue, HandlerT& handler,
                  lob::mold::SequenceTracker& tracker, Stats& stats,
                  lob::ReorderBuffer& reorder, const std::atomic<bool>& stop) {
    lob::PacketSlot slot{};
    while (!stop.load(std::memory_order_relaxed)) {
      if (!queue.pop(slot, stop)) continue;

      const std::uint64_t work_start = lob::tsc::now();
      process_packet(slot, handler, tracker, stats, reorder);

      const std::uint64_t done = lob::tsc::now();
      if (stats.past_warmup()) {
        stats.book_apply.record(done - work_start);
        stats.parse_to_book.record(done - slot.rx_tsc);
        if (slot.kernel_ns != 0) {
          const std::uint64_t now_rt = lob::tsc::realtime_ns();
          if (now_rt > slot.kernel_ns)
            stats.wire_to_book.record(now_rt - slot.kernel_ns);
        }
      }
    }
  }
};

template <typename QueueT, typename BookT>
int run(const Options& opt, QueueT& queue) {
  auto backend = lob::rx::make_backend(opt.rx);
  if (!backend) {
    std::fprintf(stderr, "engine: unknown receive backend '%s'. Available: %s\n",
                 opt.rx.c_str(), lob::rx::available_backends().c_str());
    return 2;
  }
  if (auto err = backend->open(opt.group, opt.port, opt.iface)) {
    std::fprintf(stderr, "engine: %s\n", err.what.c_str());
    return 1;
  }

  std::vector<BookT> books(opt.symbols);
  BookHandler<BookT> handler;
  handler.books = &books;
  lob::mold::SequenceTracker tracker;
  lob::ReorderBuffer reorder;
  Stats stats;
  stats.warmup_messages = opt.warmup_messages;

  const auto layout = lob::affinity::Layout::for_machine();
  std::atomic<bool> consumer_stop{false};

  std::thread book_thread([&] {
    const auto st = lob::affinity::apply(layout.book_core, "lob-book", opt.realtime);
    std::printf("engine: book thread pinned=%s core=%d realtime=%s\n",
                st.pinned ? "yes" : "no", st.core, st.realtime ? "yes" : "no");
    Consumer<QueueT>::run(queue, handler, tracker, stats, reorder, consumer_stop);
  });

  const auto rx_status = lob::affinity::apply(layout.rx_core, "lob-rx", opt.realtime);
  std::printf("engine: rx   thread pinned=%s core=%d realtime=%s\n",
              rx_status.pinned ? "yes" : "no", rx_status.core,
              rx_status.realtime ? "yes" : "no");
  std::printf("engine: listening on %s:%u, queue=%s, book=%s, rx=%s (%s)\n",
              opt.group.c_str(), opt.port, opt.queue.c_str(), opt.book.c_str(),
              backend->name(), backend->status().c_str());

  constexpr int kBatch = 32;
  lob::rx::RxPacket batch[kBatch];
  const auto idle_limit_ns = static_cast<std::uint64_t>(opt.idle_timeout_s * 1e9);
  std::uint64_t last_packet_ns = lob::tsc::monotonic_ns();
  bool saw_any = false;

  while (!g_stop.load(std::memory_order_relaxed)) {
    const int n = backend->receive(batch, kBatch, 100);
    // One timestamp for the whole batch. Stamping each packet individually
    // would charge later packets in a burst for the time spent copying earlier
    // ones, which flatters the measurement: those packets really did arrive
    // together and really are all waiting.
    const std::uint64_t rx_tsc = lob::tsc::now();

    if (n <= 0) {
      // Timeout. Only start the idle countdown after the first packet, so the
      // engine can be launched before the simulator without exiting early.
      if (saw_any && lob::tsc::monotonic_ns() - last_packet_ns > idle_limit_ns) break;
      continue;
    }

    saw_any = true;
    last_packet_ns = lob::tsc::monotonic_ns();
    stats.rx_packets += static_cast<std::uint64_t>(n);
    stats.batches += 1;
    stats.largest_batch = std::max(stats.largest_batch, static_cast<std::uint64_t>(n));

    for (int i = 0; i < n; ++i) {
      if (!queue.try_push(batch[i].data, batch[i].len, rx_tsc, batch[i].kernel_ns, 0)) {
        // The consumer is behind. Dropping here is a deliberate policy:
        // blocking would stall the reader and turn our own slowness into
        // kernel drops, which is both worse and harder to attribute.
        ++stats.queue_full_drops;
      }
    }
  }

  // Drain before stopping the consumer.
  //
  // Packets still sitting in the queue when the feed goes quiet are real
  // messages that were received and acknowledged; abandoning them leaves the
  // final book missing whatever they contained. The first version stopped the
  // consumer the instant the RX thread went idle, and a replay of real market
  // data showed the optimized book finishing with 2,470 of 170,780 datagrams
  // unprocessed while the naive book -- which happened to be scheduled
  // differently -- processed all of them. The two reconstructions then
  // disagreed, and the disagreement looked exactly like a book bug.
  //
  // Synthetic runs never exposed this because the consumer always kept up and
  // the queue was empty by the time the feed stopped.
  {
    const std::uint64_t deadline = lob::tsc::monotonic_ns() + 10'000'000'000ull;
    while (queue_depth(queue) > 0 && lob::tsc::monotonic_ns() < deadline &&
           !g_stop.load(std::memory_order_relaxed)) {
      __builtin_ia32_pause();
    }
    const std::size_t stranded = queue_depth(queue);
    if (stranded > 0) {
      std::fprintf(stderr,
                   "engine: %zu datagrams were still queued at shutdown and "
                   "were not applied; the final book is incomplete.\n",
                   stranded);
    }
  }

  consumer_stop.store(true, std::memory_order_relaxed);
  if constexpr (std::is_same_v<QueueT, lob::MutexQueue>) queue.wake_all();
  book_thread.join();

  // ---- reporting --------------------------------------------------------
  const auto clock = lob::tsc::Clock::calibrate(100);
  const std::uint32_t kdrops = backend->kernel_drops();

  std::printf("\nengine summary (queue=%s, book=%s)\n",
              opt.queue.c_str(), opt.book.c_str());
  std::printf("  datagrams received : %" PRIu64 "\n", stats.rx_packets);
  // Datagrams per receive call. This is the whole mechanism behind the
  // batching backends: a mean near 1.0 means the batch never filled and the
  // backend is doing the same work as plain recv with extra bookkeeping.
  std::printf("  receive calls      : %" PRIu64 " (mean batch %.2f, largest %" PRIu64 ")\n",
              stats.batches,
              stats.batches ? static_cast<double>(stats.rx_packets) /
                                  static_cast<double>(stats.batches)
                            : 0.0,
              stats.largest_batch);
  std::printf("  datagrams processed: %" PRIu64 "\n", stats.packets);
  std::printf("  messages applied   : %" PRIu64 "\n", handler.applied);
  std::printf("  symbols prepared   : %" PRIu64 " (from stock directory)\n",
              handler.directories);
  std::printf("  warmup excluded    : %" PRIu64 " messages\n", opt.warmup_messages);
  std::printf("  trades (not booked): %" PRIu64 "\n", handler.trades);
  std::printf("  unknown msg types  : %" PRIu64 "\n", handler.unknown);
  std::printf("  truncated packets  : %" PRIu64 "\n", stats.truncated);
  std::printf("  queue-full drops   : %" PRIu64 "\n", stats.queue_full_drops);
  std::printf("  kernel drops       : %u\n", kdrops);
  // Whether the huge-page advice actually took effect. Experiment 9 is
  // unsupportable without this: "huge pages did not help" and "huge pages were
  // never applied" are different findings that look identical in the latency
  // numbers alone.
  std::printf("  anon huge pages    : %zu kB\n", lob::anon_hugepage_kb());
  std::printf("  sequence gaps      : %" PRIu64 " (%" PRIu64 " messages missing)\n",
              tracker.gaps(), tracker.missing_messages());
  std::printf("  duplicates         : %" PRIu64 "\n", tracker.duplicates());
  // Packets that arrived early and were held until their turn. A non-zero
  // count here is loss that would have been reported as a gap without the
  // reorder buffer, which is exactly what io_uring's completion order caused.
  std::printf("  reordered rescued  : %" PRIu64 " (max %" PRIu64 " held at once)\n",
              reorder.recovered(), reorder.max_held());
  std::printf("  book state         : %s\n",
              tracker.stale() ? "STALE (messages lost, never recovered)" : "complete");

  if (tracker.stale()) {
    std::printf(
        "\n  NOTE: %" PRIu64 " messages were lost and never recovered, so the\n"
        "  reconstruction below is legitimately NOT expected to match the\n"
        "  simulator's ground truth. That divergence is the loss itself, not a\n"
        "  reconstruction bug -- and a handler that could not tell the two\n"
        "  apart would be reporting a confidently wrong book.\n",
        tracker.missing_messages());
  }

  if (kdrops > 0) {
    std::printf(
        "\n  NOTE: %u datagrams were dropped by the kernel because our receive\n"
        "  buffer filled. Those are our own losses, not the feed's, and the\n"
        "  sequence gaps above include them.\n",
        kdrops);
  }

  stats.book_apply.write_summary(stdout, "book-apply (framing + decode + book, no queue wait)",
                                 clock.ticks_per_ns());
  std::printf("  per message        : %.0f ns at p50 (packet p50 / %.0f msgs)\n",
              clock.to_ns(stats.book_apply.quantile(0.50)) /
                  std::max(1.0, static_cast<double>(stats.messages) /
                                    static_cast<double>(std::max<std::uint64_t>(stats.packets, 1))),
              static_cast<double>(stats.messages) /
                  static_cast<double>(std::max<std::uint64_t>(stats.packets, 1)));

  stats.parse_to_book.write_summary(stdout, "parse-to-book (rx -> book updated, includes queue wait)",
                                    clock.ticks_per_ns());
  // wire_to_book is recorded in nanoseconds already, so it needs no scaling.
  stats.wire_to_book.write_summary(
      stdout, "wire-to-book (kernel timestamp -> book updated)", 1.0);

  if (!opt.csv_path.empty()) {
    std::FILE* f = std::fopen(opt.csv_path.c_str(), "w");
    if (f) {
      stats.parse_to_book.write_csv(f, clock.ticks_per_ns());
      std::fclose(f);
      std::printf("\n  histogram          : %s\n", opt.csv_path.c_str());
    }
  }

  if (!opt.dump_path.empty()) {
    std::FILE* f = std::fopen(opt.dump_path.c_str(), "w");
    if (!f) {
      std::fprintf(stderr, "engine: cannot write %s\n", opt.dump_path.c_str());
      return 1;
    }
    for (std::size_t i = 0; i < books.size(); ++i) {
      // Reconstruct the generator's four-letter naming so the dumps line up.
      char name[4];
      unsigned idx = static_cast<unsigned>(i);
      for (int k = 3; k >= 0; --k) {
        name[k] = static_cast<char>('A' + (idx % 26));
        idx /= 26;
      }
      lob::dump_book(f, std::string(name, 4), books[i]);
    }
    std::fclose(f);
    std::printf("  reconstruction     : %s\n", opt.dump_path.c_str());
  }

  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const Options opt = parse(argc, argv);
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);

  // Four combinations, all instantiated, so any pairing can be measured. The
  // queue and the book are the two axes of the experiment matrix that change
  // the shape of the hot path rather than just its constants.
  if (opt.queue == "mutex") {
    static lob::MutexQueue queue(8192);
    if (opt.book == "naive")
      return run<lob::MutexQueue, lob::baseline::NaiveBook>(opt, queue);
    return run<lob::MutexQueue, lob::FastBook>(opt, queue);
  }
  // 2048 slots of 2KB is 4MB. Deliberately smaller than this CPU's 12MB L3:
  // a ring larger than the last-level cache turns every slot touch into a miss.
  static lob::SpscRing<2048> ring;
  if (opt.book == "naive")
    return run<lob::SpscRing<2048>, lob::baseline::NaiveBook>(opt, ring);
  return run<lob::SpscRing<2048>, lob::FastBook>(opt, ring);
}

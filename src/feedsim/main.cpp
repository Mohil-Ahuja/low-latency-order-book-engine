//
// Market data feed simulator.
//
// Publishes synthetic ITCH 5.0 inside MoldUDP64 frames over UDP multicast,
// paced by an open-loop schedule.
//
// The open-loop part is the detail that decides whether any latency this
// project reports is meaningful. A closed-loop generator -- send, wait for the
// consumer, send again -- cannot produce a queue, so it never measures what
// happens when the engine falls behind. Worse, when the engine stalls, a
// closed-loop generator stalls with it and simply stops sampling the slow
// period. That is coordinated omission, and it is why so many published
// latency figures are quietly fictional.
//
// Here, packet N is due at start + N/rate regardless of what the engine is
// doing. If we fall behind schedule that is recorded and reported, not
// absorbed.
//
// Messages are generated BEFORE the timed loop begins, not during it. The
// first version of this program generated as it sent, and the cost of
// maintaining the ground-truth book made the sender miss its schedule by up to
// 12 milliseconds; it then burst to catch up, and the engine's measured p50
// rose to 36 microseconds against a 4 microsecond minimum. That latency was
// real, but it belonged to the simulator, not to the engine under test. The
// generator is not the subject of the experiment and must not appear in it.
//
#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "lob/affinity.h"
#include "lob/book_dump.h"
#include "lob/itch_encode.h"
#include "lob/moldudp64.h"
#include "lob/net.h"
#include "lob/tsc.h"
#include "src/feedsim/generator.h"
#include "src/feedsim/replay.h"

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop.store(true, std::memory_order_relaxed); }

struct Options {
  std::string group = lob::net::kDefaultGroup;
  std::uint16_t port = lob::net::kDefaultPort;
  std::string iface = "127.0.0.1";
  double rate = 500'000.0;   // messages per second
  double duration_s = 10.0;
  unsigned symbols = 64;
  std::uint64_t seed = 0x5EED'1234'ABCD'0001ull;
  double drop_rate = 0.0;    // fraction of datagrams deliberately not sent
  unsigned pin_core = 1;
  unsigned msgs_per_packet = 40;
  std::string replay_path;   // real ITCH capture to publish instead of synthetic
  std::size_t replay_limit = 1500ull * 1024 * 1024;
  std::string dump_path;     // where to write ground truth
};

[[noreturn]] void usage(const char* argv0) {
  std::fprintf(stderr,
               "usage: %s [options]\n"
               "  --group ADDR       multicast group (default %s)\n"
               "  --port N           udp port (default %u)\n"
               "  --iface ADDR       outgoing interface (default 127.0.0.1)\n"
               "  --rate N           messages per second (default 500000)\n"
               "  --duration S       seconds to run (default 10)\n"
               "  --symbols N        number of symbols (default 64)\n"
               "  --seed N           rng seed\n"
               "  --drop-rate F      fraction of datagrams to drop deliberately,\n"
               "                     to exercise gap detection (default 0)\n"
               "  --batch N          messages per datagram (default 40)\n"
               "  --pin-core N       cpu to pin the sender to (default 1)\n"
               "  --dump PATH        write ground-truth book state here on exit\n"
               "  --replay PATH      publish a real ITCH BinaryFILE capture\n"
               "                     instead of synthetic data\n"
               "  --replay-limit N   bytes of the capture to load (default 1.5G)\n",
               argv0, lob::net::kDefaultGroup, lob::net::kDefaultPort);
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
    else if (a == "--rate") o.rate = std::atof(need("--rate"));
    else if (a == "--duration") o.duration_s = std::atof(need("--duration"));
    else if (a == "--symbols") o.symbols = static_cast<unsigned>(std::atoi(need("--symbols")));
    else if (a == "--seed") o.seed = std::strtoull(need("--seed"), nullptr, 0);
    else if (a == "--drop-rate") o.drop_rate = std::atof(need("--drop-rate"));
    else if (a == "--batch") o.msgs_per_packet = static_cast<unsigned>(std::atoi(need("--batch")));
    else if (a == "--pin-core") o.pin_core = static_cast<unsigned>(std::atoi(need("--pin-core")));
    else if (a == "--dump") o.dump_path = need("--dump");
    else if (a == "--replay") o.replay_path = need("--replay");
    else if (a == "--replay-limit")
      o.replay_limit = static_cast<std::size_t>(std::strtoull(need("--replay-limit"), nullptr, 0));
    else usage(argv[0]);
  }
  if (o.rate <= 0 || o.msgs_per_packet == 0) usage(argv[0]);
  return o;
}

// A pre-built datagram, ready to hand straight to sendto().
struct Packet {
  std::uint32_t offset;         // into the flat buffer
  std::uint32_t length;
  std::uint64_t first_message;  // index of its first message, for scheduling
  std::uint16_t count;
};

}  // namespace

int main(int argc, char** argv) {
  const Options opt = parse(argc, argv);

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);

  const auto status = lob::affinity::apply(opt.pin_core, "feedsim-tx");
  std::printf("feedsim: pinned=%s core=%d realtime=%s\n",
              status.pinned ? "yes" : "no", status.core,
              status.realtime ? "yes" : "no");

  lob::net::MulticastSender sender;
  if (auto err = sender.open(opt.group, opt.port, opt.iface)) {
    std::fprintf(stderr, "feedsim: %s\n", err.what.c_str());
    return 1;
  }
  std::printf("feedsim: publishing to %s:%u via %s\n", opt.group.c_str(), opt.port,
              opt.iface.c_str());

  lob::feedsim::Config cfg;
  cfg.symbol_count = opt.symbols;
  cfg.seed = opt.seed;
  lob::feedsim::Generator gen(cfg);

  // ---- phase 1: build the entire stream up front -------------------------

  const auto target_messages =
      static_cast<std::uint64_t>(opt.rate * opt.duration_s);
  const double ns_per_message = 1e9 / opt.rate;

  // Roughly 44 bytes per message plus framing; reserve generously so the
  // buffer never reallocates mid-generation.
  const std::size_t estimated_bytes =
      opt.replay_path.empty()
          ? static_cast<std::size_t>(target_messages) * 48 + (1u << 16)
          : std::size_t{1} << 16;
  if (estimated_bytes > (2ull << 30)) {
    std::fprintf(stderr,
                 "feedsim: %.1f GB of pre-generated traffic requested.\n"
                 "Lower --rate or --duration; generating during the send loop\n"
                 "would make the simulator, not the engine, the thing measured.\n",
                 static_cast<double>(estimated_bytes) / (1024.0 * 1024.0 * 1024.0));
    return 1;
  }

  if (opt.replay_path.empty()) {
    std::printf("feedsim: pre-generating %" PRIu64 " messages (%.0f MB)...\n",
                target_messages,
                static_cast<double>(estimated_bytes) / (1024.0 * 1024.0));
  }

  std::vector<std::uint8_t> flat;
  flat.reserve(estimated_bytes);
  std::vector<Packet> packets;
  packets.reserve(target_messages / opt.msgs_per_packet + 2);

  const std::uint64_t gen_start = lob::tsc::monotonic_ns();

  // Skipped entirely when replaying: generating a stream only to discard it
  // would waste minutes on a large --rate.
  if (opt.replay_path.empty()) {
    std::uint64_t sequence = 1;
    std::uint64_t message_index = 0;
    std::uint8_t msg[64];

    while (message_index < target_messages && !g_stop.load(std::memory_order_relaxed)) {
      lob::mold::PacketBuilder builder("LOBSIM0001", sequence);
      const std::uint64_t first_message = message_index;

      while (builder.count() < opt.msgs_per_packet && message_index < target_messages) {
        // Timestamp the message with the moment it is DUE, not the moment it
        // was built. The receiver sees a stream whose internal timestamps match
        // the schedule it was actually published on.
        const auto ts = static_cast<lob::itch::Timestamp>(
            static_cast<double>(message_index) * ns_per_message);

        const std::size_t n = gen.next(msg, ts);
        if (n == 0) break;

        std::uint8_t* slot = builder.reserve(n);
        if (slot == nullptr) {
          // The packet is full. The message has already been applied to the
          // ground-truth book, so it must not be discarded -- doing so was a
          // real bug here, and it desynchronized the reconstruction in both
          // directions: dropped adds left orders only the simulator knew about,
          // dropped deletes left orders only the engine still held.
          // The fix is to close this packet and place the message in the next.
          std::size_t len = 0;
          const std::uint8_t* data = builder.finish(len);
          const auto offset = static_cast<std::uint32_t>(flat.size());
          flat.insert(flat.end(), data, data + len);
          packets.push_back(Packet{offset, static_cast<std::uint32_t>(len),
                                   first_message, builder.count()});
          sequence += builder.count();

          builder = lob::mold::PacketBuilder("LOBSIM0001", sequence);
          slot = builder.reserve(n);
          if (slot == nullptr) break;  // message larger than a datagram: impossible here
        }
        std::memcpy(slot, msg, n);
        ++message_index;
      }

      if (builder.empty()) break;

      std::size_t len = 0;
      const std::uint8_t* data = builder.finish(len);
      const auto offset = static_cast<std::uint32_t>(flat.size());
      flat.insert(flat.end(), data, data + len);
      packets.push_back(Packet{offset, static_cast<std::uint32_t>(len), first_message,
                               builder.count()});
      sequence += builder.count();
    }
  }

  // ---- phase 1b: replay a real capture instead ---------------------------
  //
  // When --replay is given the synthetic stream above is discarded and the
  // packets are rebuilt from the file. The framing, pacing and send loop are
  // identical; only where the message bytes came from differs, so a replayed
  // run and a synthetic run are directly comparable.
  if (!opt.replay_path.empty()) {
    flat.clear();
    packets.clear();

    lob::feedsim::ItchFileReader reader;
    std::string error;
    if (!reader.map(opt.replay_path, opt.replay_limit, error)) {
      std::fprintf(stderr, "feedsim: %s\n", error.c_str());
      return 1;
    }

    const std::uint64_t total = reader.messages();
    std::printf("feedsim: replaying %llu messages from %s%s\n",
                static_cast<unsigned long long>(total), opt.replay_path.c_str(),
                reader.truncated() ? " (prefix of a larger capture)" : "");
    if (reader.unparseable_tail_bytes() > 0) {
      // Expected when the file is a truncated prefix: the last message is cut
      // mid-body. Reported rather than ignored, because the same symptom on a
      // complete file would mean the framing assumption is wrong.
      std::printf("feedsim: %llu trailing bytes were not a complete message\n",
                  static_cast<unsigned long long>(reader.unparseable_tail_bytes()));
    }

    // Real message mix, for comparison against the synthetic proportions.
    std::printf("feedsim: message mix ");
    for (const char t : {'A', 'F', 'E', 'C', 'X', 'D', 'U', 'P'}) {
      const auto c = reader.type_counts()[static_cast<unsigned char>(t)];
      if (c > 0)
        std::printf("%c=%.1f%% ", t,
                    100.0 * static_cast<double>(c) / static_cast<double>(total));
    }
    std::printf("\n");

    flat.reserve(static_cast<std::size_t>(total) * 48 + (1u << 16));
    packets.reserve(static_cast<std::size_t>(total) / opt.msgs_per_packet + 2);

    // Packed in a single streaming pass. The builder is kept across callbacks
    // and flushed whenever it fills, so no index of message offsets is needed
    // -- that index was 180 MB for a gigabyte of capture, storing what the
    // length prefix already says.
    std::uint64_t sequence = 1;
    std::uint64_t index = 0;
    lob::mold::PacketBuilder builder("NASDAQITCH", sequence);
    std::uint64_t first_message = 0;

    auto flush = [&]() {
      if (builder.empty()) return;
      std::size_t len = 0;
      const std::uint8_t* data = builder.finish(len);
      const auto offset = static_cast<std::uint32_t>(flat.size());
      flat.insert(flat.end(), data, data + len);
      packets.push_back(Packet{offset, static_cast<std::uint32_t>(len),
                               first_message, builder.count()});
      sequence += builder.count();
      builder = lob::mold::PacketBuilder("NASDAQITCH", sequence);
      first_message = index;
    };

    reader.for_each([&](const std::uint8_t* msg, std::uint16_t len) {
      if (builder.count() >= opt.msgs_per_packet) flush();
      std::uint8_t* dst = builder.reserve(len);
      if (dst == nullptr) {
        flush();
        dst = builder.reserve(len);
        if (dst == nullptr) return;  // larger than a datagram: impossible here
      }
      std::memcpy(dst, msg, len);
      ++index;
    });
    flush();
  }

  const double gen_seconds =
      static_cast<double>(lob::tsc::monotonic_ns() - gen_start) / 1e9;
  std::printf("feedsim: prepared %zu datagrams in %.2f s\n", packets.size(),
              gen_seconds);

  // ---- phase 2: send on schedule, doing nothing else ---------------------

  std::mt19937_64 drop_rng(opt.seed ^ 0xD40Bull);
  std::uniform_real_distribution<double> drop_pick(0.0, 1.0);

  std::uint64_t messages_sent = 0;
  std::uint64_t packets_sent = 0;
  std::uint64_t packets_dropped = 0;
  std::uint64_t send_errors = 0;
  std::uint64_t behind_schedule = 0;
  std::uint64_t worst_lateness_ns = 0;

  const std::uint64_t start_ns = lob::tsc::monotonic_ns();

  for (const Packet& p : packets) {
    if (g_stop.load(std::memory_order_relaxed)) break;

    // This packet's first message was due at a time fixed before the run
    // started. We wait until then; we never wait for the engine.
    const auto due_offset_ns =
        static_cast<std::uint64_t>(static_cast<double>(p.first_message) * ns_per_message);
    const std::uint64_t due_ns = start_ns + due_offset_ns;

    std::uint64_t t = lob::tsc::monotonic_ns();
    if (t < due_ns) {
      // Busy-wait rather than sleep: nanosleep's wakeup granularity is tens of
      // microseconds, which at these rates would dominate the schedule.
      while (lob::tsc::monotonic_ns() < due_ns &&
             !g_stop.load(std::memory_order_relaxed)) {
      }
    } else if (t > due_ns) {
      // Falling behind is reported, never hidden. If this count is large the
      // requested rate exceeded what this machine can transmit, and the run's
      // latency figures describe a different experiment than the one asked for.
      ++behind_schedule;
      worst_lateness_ns = std::max(worst_lateness_ns, t - due_ns);
    }

    if (opt.drop_rate > 0.0 && drop_pick(drop_rng) < opt.drop_rate) {
      // The sequence range is consumed regardless, which is exactly what a
      // real loss looks like to the receiver.
      ++packets_dropped;
    } else {
      const ssize_t sent = sender.send(flat.data() + p.offset, p.length);
      if (sent < 0) ++send_errors;
      else ++packets_sent;
    }
    messages_sent += p.count;
  }

  const std::uint64_t elapsed_ns = lob::tsc::monotonic_ns() - start_ns;
  const double elapsed_s = static_cast<double>(elapsed_ns) / 1e9;

  std::printf("\nfeedsim summary\n");
  std::printf("  elapsed            : %.3f s\n", elapsed_s);
  std::printf("  messages published : %" PRIu64 "\n", messages_sent);
  std::printf("  achieved rate      : %.0f msg/s (requested %.0f)\n",
              static_cast<double>(messages_sent) / elapsed_s, opt.rate);
  std::printf("  datagrams sent     : %" PRIu64 "\n", packets_sent);
  std::printf("  datagrams dropped  : %" PRIu64 " (deliberate)\n", packets_dropped);
  std::printf("  send errors        : %" PRIu64 "\n", send_errors);
  std::printf("  behind schedule    : %" PRIu64 " packets, worst %.1f us\n",
              behind_schedule, static_cast<double>(worst_lateness_ns) / 1000.0);

  if (packets_sent > 0 && behind_schedule > packets.size() / 20) {
    std::printf(
        "\n  WARNING: the sender missed its schedule on %.1f%% of datagrams.\n"
        "  Latency measured against this run describes a burstier feed than was\n"
        "  requested. Lower --rate before drawing conclusions.\n",
        100.0 * static_cast<double>(behind_schedule) / static_cast<double>(packets.size()));
  }

  if (!opt.dump_path.empty()) {
    std::FILE* f = std::fopen(opt.dump_path.c_str(), "w");
    if (!f) {
      std::fprintf(stderr, "feedsim: cannot write %s\n", opt.dump_path.c_str());
      return 1;
    }
    for (std::uint16_t i = 0; i < gen.symbol_count(); ++i) {
      lob::dump_book(f, gen.symbol_name(i), gen.book(i));
    }
    std::fclose(f);
    std::printf("  ground truth       : %s\n", opt.dump_path.c_str());
  }

  return 0;
}

//
// Runs a capture through one book with no network or threads involved, and
// reports time per message and memory, hour by hour.
//
//   replay_time <capture> <fast|naive|none>
//
// "none" only decodes. Subtract it to get the cost of the book itself.
//
// Memory is the process's anonymous memory, which leaves out the mapped capture.
// Run each book in its own process, or the second inherits the first one's heap.
//
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "lob/itch.h"
#include "lob/naive_book.h"
#include "lob/order_book.h"
#include "src/feedsim/replay.h"

namespace {

// Accepts every call and does nothing, to time the decoding on its own.
struct NoBook {
  void prepare() {}
  void add_order(std::uint64_t ref, lob::itch::Side, std::uint32_t, std::uint32_t) { sum += ref; }
  void execute(std::uint64_t ref, std::uint32_t) { sum += ref; }
  void cancel_shares(std::uint64_t ref, std::uint32_t) { sum += ref; }
  void delete_order(std::uint64_t ref) { sum += ref; }
  void replace(std::uint64_t ref, std::uint64_t, std::uint32_t, std::uint32_t) { sum += ref; }
  std::size_t order_count() const { return sum & 1; }
  std::uint64_t sum = 0;
};

template <typename Book>
struct Handler {
  std::vector<Book> books{std::vector<Book>(65536)};
  Book& at(const lob::itch::Header& h) { return books[h.stock_locate]; }

  void on_add_order(const lob::itch::AddOrder& m) {
    at(m.hdr).add_order(m.order_ref, m.side, m.price, m.shares);
  }
  void on_order_executed(const lob::itch::OrderExecuted& m) {
    at(m.hdr).execute(m.order_ref, m.executed_shares);
  }
  void on_order_executed_price(const lob::itch::OrderExecutedPrice& m) {
    at(m.hdr).execute(m.order_ref, m.executed_shares);
  }
  void on_order_cancel(const lob::itch::OrderCancel& m) {
    at(m.hdr).cancel_shares(m.order_ref, m.canceled_shares);
  }
  void on_order_delete(const lob::itch::OrderDelete& m) { at(m.hdr).delete_order(m.order_ref); }
  void on_order_replace(const lob::itch::OrderReplace& m) {
    at(m.hdr).replace(m.original_order_ref, m.new_order_ref, m.price, m.shares);
  }
  void on_trade(const lob::itch::TradeNonCross&) {}
  void on_system_event(const lob::itch::SystemEvent&) {}
  void on_stock_directory(const lob::itch::Header& h, const std::uint8_t*) { at(h).prepare(); }
  void on_unknown(char, std::size_t) {}
};

long anonymous_mb() {
  std::FILE* f = std::fopen("/proc/self/status", "r");
  if (f == nullptr) return -1;
  char line[256];
  long kb = -1;
  while (std::fgets(line, sizeof line, f) != nullptr)
    if (std::sscanf(line, "RssAnon: %ld", &kb) == 1) break;
  std::fclose(f);
  return kb < 0 ? -1 : kb / 1024;
}

template <typename Book>
int run(const lob::feedsim::ItchFileReader& reader, const char* name) {
  using Clock = std::chrono::steady_clock;
  Handler<Book> h;
  std::uint64_t messages = 0, in_hour = 0;
  int hour = -1;
  double total_ns = 0;
  auto start = Clock::now();

  const auto close_hour = [&] {
    const double ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
    total_ns += ns;
    if (in_hour == 0) return;
    std::uint64_t live = 0;
    for (const Book& b : h.books) live += b.order_count();
    std::printf("%-5s hour %02d  %11" PRIu64 " messages  %6.1f ns each  %9" PRIu64
                " live orders  %6ld MB\n",
                name, hour, in_hour, ns / static_cast<double>(in_hour), live, anonymous_mb());
  };

  reader.for_each([&](const std::uint8_t* p, std::uint16_t len) {
    if (len >= 11) {
      const int now = static_cast<int>(lob::itch::be48_at5(p) / 3'600'000'000'000ull);
      if (now != hour) {
        close_hour();
        hour = now;
        in_hour = 0;
        start = Clock::now();
      }
    }
    lob::itch::decode(p, len, h);
    ++messages;
    ++in_hour;
  });
  close_hour();
  std::printf("%-5s TOTAL    %11" PRIu64 " messages  %6.1f ns each  %6ld MB\n", name, messages,
              total_ns / static_cast<double>(messages), anonymous_mb());
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: replay_time <capture> <fast|naive|none>\n");
    return 2;
  }
  lob::feedsim::ItchFileReader reader;
  std::string error;
  if (!reader.map(argv[1], SIZE_MAX, error)) {
    std::fprintf(stderr, "replay_time: %s\n", error.c_str());
    return 1;
  }
  if (std::strcmp(argv[2], "fast") == 0) return run<lob::FastBook>(reader, "fast");
  if (std::strcmp(argv[2], "naive") == 0) return run<lob::baseline::NaiveBook>(reader, "naive");
  if (std::strcmp(argv[2], "none") == 0) return run<NoBook>(reader, "none");
  std::fprintf(stderr, "unknown book '%s'\n", argv[2]);
  return 2;
}

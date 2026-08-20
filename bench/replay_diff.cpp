//
// Replays a real ITCH capture through both books, in-process, and reports the
// first message at which they disagree.
//
// The end-to-end replay showed the optimized and naive books producing
// different final states on real market data, which the synthetic differential
// fuzzer never triggered. That comparison happens across two separate runs of
// two processes over a socket, so it cannot distinguish a book bug from a
// transport or shutdown artefact -- and the first attempt at diagnosing it
// chased exactly the wrong one.
//
// This removes every variable except the books: one process, one pass over the
// capture, both books fed the identical message in the identical order, state
// compared after each one. Whatever it reports is the books.
//
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "lob/itch.h"
#include "lob/naive_book.h"
#include "lob/order_book.h"
#include "src/feedsim/replay.h"

namespace {

using lob::FastBook;
using lob::baseline::NaiveBook;

// Applies each decoded message to both books.
struct DualHandler {
  std::vector<NaiveBook>* naive = nullptr;
  std::vector<FastBook>* fast = nullptr;
  std::uint16_t last_locate = 0;
  std::uint64_t applied = 0;
  std::uint64_t skipped_locate = 0;

  bool in_range(std::uint16_t locate) {
    if (locate >= naive->size()) {
      ++skipped_locate;
      return false;
    }
    last_locate = locate;
    return true;
  }

  void on_add_order(const lob::itch::AddOrder& m) {
    if (!in_range(m.hdr.stock_locate)) return;
    (*naive)[m.hdr.stock_locate].add_order(m.order_ref, m.side, m.price, m.shares);
    (*fast)[m.hdr.stock_locate].add_order(m.order_ref, m.side, m.price, m.shares);
    ++applied;
  }
  void on_order_executed(const lob::itch::OrderExecuted& m) {
    if (!in_range(m.hdr.stock_locate)) return;
    (*naive)[m.hdr.stock_locate].execute(m.order_ref, m.executed_shares);
    (*fast)[m.hdr.stock_locate].execute(m.order_ref, m.executed_shares);
    ++applied;
  }
  void on_order_executed_price(const lob::itch::OrderExecutedPrice& m) {
    if (!in_range(m.hdr.stock_locate)) return;
    (*naive)[m.hdr.stock_locate].execute(m.order_ref, m.executed_shares);
    (*fast)[m.hdr.stock_locate].execute(m.order_ref, m.executed_shares);
    ++applied;
  }
  void on_order_cancel(const lob::itch::OrderCancel& m) {
    if (!in_range(m.hdr.stock_locate)) return;
    (*naive)[m.hdr.stock_locate].cancel_shares(m.order_ref, m.canceled_shares);
    (*fast)[m.hdr.stock_locate].cancel_shares(m.order_ref, m.canceled_shares);
    ++applied;
  }
  void on_order_delete(const lob::itch::OrderDelete& m) {
    if (!in_range(m.hdr.stock_locate)) return;
    (*naive)[m.hdr.stock_locate].delete_order(m.order_ref);
    (*fast)[m.hdr.stock_locate].delete_order(m.order_ref);
    ++applied;
  }
  void on_order_replace(const lob::itch::OrderReplace& m) {
    if (!in_range(m.hdr.stock_locate)) return;
    (*naive)[m.hdr.stock_locate].replace(m.original_order_ref, m.new_order_ref,
                                         m.price, m.shares);
    (*fast)[m.hdr.stock_locate].replace(m.original_order_ref, m.new_order_ref,
                                        m.price, m.shares);
    ++applied;
  }
  void on_trade(const lob::itch::TradeNonCross&) {}
  void on_system_event(const lob::itch::SystemEvent&) {}
  void on_stock_directory(const lob::itch::Header&, const std::uint8_t*) {}
  void on_unknown(char, std::size_t) {}
};

template <typename LevelsT>
std::string render(const LevelsT& levels) {
  std::ostringstream os;
  for (const auto& [price, level] : levels) {
    if (level.quantity == 0 && level.order_count == 0) continue;
    os << price << ':' << level.quantity << 'x' << level.order_count << ' ';
  }
  return os.str();
}

bool agree(const NaiveBook& n, const FastBook& f, std::string& detail) {
  const std::string nb = render(n.bids()), fb = render(f.bids());
  if (nb != fb) {
    detail = "BID\n  naive: " + nb + "\n  fast : " + fb;
    return false;
  }
  const std::string na = render(n.asks()), fa = render(f.asks());
  if (na != fa) {
    detail = "ASK\n  naive: " + na + "\n  fast : " + fa;
    return false;
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  const char* path = argc > 1 ? argv[1] : "data/sample.itch";
  const std::size_t limit =
      argc > 2 ? std::strtoull(argv[2], nullptr, 0) : (64ull << 20);
  const std::size_t symbols = argc > 3 ? std::strtoull(argv[3], nullptr, 0) : 10000;

  lob::feedsim::ItchFileReader reader;
  std::string error;
  if (!reader.map(path, limit, error)) {
    std::fprintf(stderr, "replay_diff: %s\n", error.c_str());
    return 1;
  }
  std::printf("replaying %llu messages from %s through both books\n",
              static_cast<unsigned long long>(reader.messages()), path);

  std::vector<NaiveBook> naive(symbols);
  std::vector<FastBook> fast(symbols);
  DualHandler h;
  h.naive = &naive;
  h.fast = &fast;

  std::uint64_t index = 0;
  bool diverged = false;
  reader.for_each([&](const std::uint8_t* p, std::uint16_t len) {
    if (diverged) return;
    const char type = static_cast<char>(p[0]);
    lob::itch::decode(p, len, h);

    // Comparing every symbol after every message would be O(n * symbols) and
    // never finish. Only the symbol just touched can have changed.
    if (h.last_locate < symbols) {
      std::string detail;
      if (!agree(naive[h.last_locate], fast[h.last_locate], detail)) {
        std::printf(
            "\nDIVERGED at message %" PRIu64 " (type '%c', stock_locate %u)\n%s\n",
            index, type, h.last_locate, detail.c_str());

        // The message itself, so the exact field values are visible.
        std::printf("\nraw: ");
        for (std::uint16_t i = 0; i < len; ++i) std::printf("%02x ", p[i]);
        std::printf("\n");
        diverged = true;
        return;
      }
    }
    ++index;
  });
  if (diverged) return 1;

  std::printf("\nno divergence across %" PRIu64 " messages (%" PRIu64 " applied, "
              "%" PRIu64 " skipped for out-of-range stock_locate)\n",
              index, h.applied, h.skipped_locate);
  return 0;
}

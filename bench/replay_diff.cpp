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
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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

// Every level of one side, and nothing extra. Each of the reference book's
// levels is looked up in the fast book, and the number of levels must match, so
// neither side can hold a level the other lacks.
template <typename LevelsT>
bool same_side(const LevelsT& levels, const FastBook& f, lob::itch::Side side) {
  if (levels.size() != f.level_count(side)) return false;
  for (const auto& [price, level] : levels) {
    const FastBook::Level* other = f.level(side, price);
    if (other == nullptr || other->quantity != level.quantity ||
        other->order_count != level.order_count)
      return false;
  }
  return true;
}

// The same check the text comparison below makes, plus the best prices and the
// number of live orders. Text is only built to explain a difference.
bool same(const NaiveBook& n, const FastBook& f) {
  if (n.order_count() != f.order_count()) return false;
  if (!same_side(n.bids(), f, lob::itch::Side::kBuy)) return false;
  if (!same_side(n.asks(), f, lob::itch::Side::kSell)) return false;
  lob::itch::Price np = 0, fp = 0;
  std::uint64_t nq = 0, fq = 0;
  const bool nb = n.best_bid(np, nq), fb = f.best_bid(fp, fq);
  if (nb != fb || np != fp || nq != fq) return false;
  np = fp = 0;
  nq = fq = 0;
  const bool na = n.best_ask(np, nq), fa = f.best_ask(fp, fq);
  return na == fa && np == fp && nq == fq;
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
  if (!same(n, f)) {
    detail = "same levels, but the best price or number of orders differs";
    return false;
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  const char* path = argc > 1 ? argv[1] : "data/sample.itch";
  std::size_t limit = argc > 2 ? std::strtoull(argv[2], nullptr, 0) : (64ull << 20);
  if (limit == 0) limit = SIZE_MAX;  // the whole file
  const std::size_t symbols = argc > 3 ? std::strtoull(argv[3], nullptr, 0) : 10000;
  // Books never affect each other, so a long capture can be split by symbol
  // between processes. Each message belongs to exactly one shard.
  const std::size_t shard = argc > 4 ? std::strtoull(argv[4], nullptr, 0) : 0;
  const std::size_t shards = argc > 5 ? std::strtoull(argv[5], nullptr, 0) : 1;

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

  std::uint64_t index = 0, mine = 0;
  bool diverged = false;
  reader.for_each([&](const std::uint8_t* p, std::uint16_t len) {
    if (diverged) return;
    const std::uint64_t at = index++;
    if (len >= 3 && lob::itch::be16(p + 1) % shards != shard) return;
    ++mine;
    const char type = static_cast<char>(p[0]);
    const std::uint64_t before = h.applied;
    lob::itch::decode(p, len, h);
    if (h.applied == before) return;  // not a message that changes a book

    // Comparing every symbol after every message would be O(n * symbols) and
    // never finish. Only the symbol just touched can have changed.
    if (h.last_locate < symbols) {
      std::string detail;
      const NaiveBook& n = naive[h.last_locate];
      const FastBook& f = fast[h.last_locate];
      if (!same(n, f)) {
        agree(n, f, detail);
        std::printf(
            "\nDIVERGED at message %" PRIu64 " (type '%c', stock_locate %u)\n%s\n",
            at, type, h.last_locate, detail.c_str());

        // The message itself, so the exact field values are visible.
        std::printf("\nraw: ");
        for (std::uint16_t i = 0; i < len; ++i) std::printf("%02x ", p[i]);
        std::printf("\n");
        diverged = true;
        return;
      }
    }
  });
  if (diverged) return 1;

  std::printf("\nno divergence across %" PRIu64 " messages (%" PRIu64 " applied, "
              "%" PRIu64 " skipped for out-of-range stock_locate)\n",
              mine, h.applied, h.skipped_locate);
  std::uint64_t levels = 0, orders = 0, overflow = 0, traded = 0;
  for (std::size_t i = 0; i < symbols; ++i) {
    levels += naive[i].bids().size() + naive[i].asks().size();
    orders += naive[i].order_count();
    overflow += fast[i].overflow_hits();
    traded += naive[i].order_count() > 0 ? 1 : 0;
  }
  std::printf("left at the end: %" PRIu64 " orders, %" PRIu64 " price levels, %" PRIu64
              " symbols\noutside the price window: %" PRIu64 " lookups\n",
              orders, levels, traded, overflow);
  return 0;
}

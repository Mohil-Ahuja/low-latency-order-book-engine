#pragma once
//
// Synthetic market data generation.
//
// Two properties matter more than realism of the price path:
//
//   1. Every cancel, execution and replace must reference an order that
//      actually rests in the book. A generator that emits cancels for random
//      identifiers produces a stream the engine can process without ever
//      exercising the paths that matter, and makes the reconstructed book
//      impossible to validate.
//
//   2. The generator maintains its own book as it emits. That book is ground
//      truth: at the end of a run the engine's reconstruction is compared
//      against it field for field. Without this the whole exercise measures
//      only that the engine did something quickly, not that it did the right
//      thing quickly.
//
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "lob/itch.h"
#include "lob/naive_book.h"

namespace lob::feedsim {

using itch::OrderRef;
using itch::Price;
using itch::Shares;
using itch::Side;
using itch::Timestamp;

struct Config {
  unsigned symbol_count = 64;
  std::uint64_t seed = 0x5EED'1234'ABCD'0001ull;

  // Relative frequencies. Adds must dominate or the book drains and the
  // generator spends its time unable to emit anything else. These are roughly
  // the proportions a real equity feed shows: the large majority of messages
  // add or remove liquidity that never trades.
  double w_add = 0.50;
  double w_cancel = 0.12;   // partial reduction
  double w_delete = 0.28;   // full removal
  double w_execute = 0.07;
  double w_replace = 0.02;
  double w_trade = 0.01;    // hidden liquidity print; does not touch the book

  Price tick = 100;              // $0.01 in ITCH's 1/10000 units
  Price reference_price = 100'0000;  // $100.0000
  unsigned depth_ticks = 50;     // how far from the touch orders are placed
  Shares min_shares = 100;
  Shares max_shares = 1000;

  // Cap on simultaneously resting orders per symbol. Bounds generator memory
  // and keeps the book at a realistic depth rather than growing without limit.
  std::size_t max_live_per_symbol = 2000;
};

// A resting order as the generator remembers it.
struct LiveOrder {
  OrderRef ref;
  Price price;
  Shares shares;
  Side side;
  std::uint16_t symbol;
};

class Generator {
 public:
  explicit Generator(const Config& cfg);

  // Writes one ITCH message into `buf` (which must hold at least 64 bytes) and
  // applies it to the ground-truth book. Returns the message length, or 0 if
  // no message could be produced this call.
  std::size_t next(std::uint8_t* buf, Timestamp ts);

  // Ground truth, for end-of-run validation.
  const baseline::NaiveBook& book(std::uint16_t symbol) const { return books_[symbol]; }
  std::size_t symbol_count() const noexcept { return symbols_.size(); }
  const std::string& symbol_name(std::uint16_t i) const { return symbols_[i]; }

  std::uint64_t messages_emitted() const noexcept { return emitted_; }

 private:
  // Picks a message type consistent with what the book can currently support:
  // there is no point choosing "cancel" for a symbol with nothing resting.
  itch::MsgType choose_type(std::uint16_t symbol);

  std::uint16_t choose_symbol();
  Price choose_price(std::uint16_t symbol, Side side);
  Shares choose_shares();

  // Ornstein-Uhlenbeck style mean reversion. A pure random walk drifts away
  // over a long run until every order sits far from the reference price, which
  // makes the direct-mapped price window in the optimized book look far worse
  // than it does against real data.
  void advance_price(std::uint16_t symbol);

  void remove_live(std::uint16_t symbol, std::size_t index);

  Config cfg_;
  std::mt19937_64 rng_;
  std::vector<std::string> symbols_;
  std::vector<baseline::NaiveBook> books_;
  std::vector<std::vector<LiveOrder>> live_;  // per symbol
  std::vector<Price> mid_;                    // per symbol, current mid price

  OrderRef next_ref_ = 1;
  std::uint64_t next_match_ = 1;
  std::uint64_t emitted_ = 0;
};

}  // namespace lob::feedsim

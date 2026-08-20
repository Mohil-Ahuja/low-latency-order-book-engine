#include "src/feedsim/generator.h"

#include <algorithm>
#include <cmath>

#include "lob/itch_encode.h"

namespace lob::feedsim {
namespace {

// Four-letter tickers, base-26. Real symbols are 1-8 characters; four keeps
// them recognisable in logs while still exercising the space-padding path in
// the encoder.
std::string symbol_name_for(unsigned index) {
  std::string s(4, 'A');
  for (int i = 3; i >= 0; --i) {
    s[static_cast<std::size_t>(i)] = static_cast<char>('A' + (index % 26));
    index /= 26;
  }
  return s;
}

}  // namespace

Generator::Generator(const Config& cfg) : cfg_(cfg), rng_(cfg.seed) {
  symbols_.reserve(cfg_.symbol_count);
  for (unsigned i = 0; i < cfg_.symbol_count; ++i) symbols_.push_back(symbol_name_for(i));
  books_.resize(cfg_.symbol_count);
  live_.resize(cfg_.symbol_count);
  mid_.assign(cfg_.symbol_count, cfg_.reference_price);
}

std::uint16_t Generator::choose_symbol() {
  // Uniform across symbols. Real feeds are heavily skewed towards a handful of
  // names, which would leave most books empty and understate the cost of the
  // symbol lookup; uniform is the harder and more honest case for the engine.
  std::uniform_int_distribution<unsigned> d(0, cfg_.symbol_count - 1);
  return static_cast<std::uint16_t>(d(rng_));
}

void Generator::advance_price(std::uint16_t symbol) {
  // Mean reversion towards the reference. A pure random walk wanders far from
  // its starting point over tens of millions of messages, which would let the
  // optimized book's price window fall out of range for reasons that have
  // nothing to do with how real markets behave.
  constexpr double kTheta = 0.001;  // pull towards the reference
  constexpr double kSigma = 0.6;    // shock size, in ticks

  std::normal_distribution<double> noise(0.0, kSigma);
  const double current = static_cast<double>(mid_[symbol]);
  const double reference = static_cast<double>(cfg_.reference_price);
  const double tick = static_cast<double>(cfg_.tick);

  const double next =
      current + kTheta * (reference - current) + noise(rng_) * tick;

  // Clamp well above zero: an unsigned price underflowing would produce a
  // book with levels near 2^32, which is a bug that looks like data.
  const double floor_price = tick * 10.0;
  const auto raw = static_cast<Price>(std::max(next, floor_price));

  // Snap the mid to the tick grid. Real venues prohibit sub-penny quoting
  // above $1, so an unaligned price is not something a feed handler should be
  // asked to represent -- and leaving the mid unaligned here made every
  // generated price unaligned, which is how the direct-mapped book's
  // tick-alignment assumption first got tested.
  mid_[symbol] = (raw / cfg_.tick) * cfg_.tick;
}

Price Generator::choose_price(std::uint16_t symbol, Side side) {
  // Depth concentrated near the touch: an exponential-ish draw, because real
  // books are dense at the front and sparse further out. Uniform depth would
  // make the price-level array look uniformly useful, which it is not.
  std::exponential_distribution<double> depth(0.35);
  auto ticks_away = static_cast<unsigned>(depth(rng_));
  ticks_away = std::min(ticks_away, cfg_.depth_ticks);

  const Price offset = (ticks_away + 1) * cfg_.tick;
  const Price mid = mid_[symbol];

  if (side == Side::kBuy) {
    return offset >= mid ? cfg_.tick : mid - offset;
  }
  return mid + offset;
}

Shares Generator::choose_shares() {
  // Round lots, as most equity orders are.
  std::uniform_int_distribution<unsigned> lots(
      cfg_.min_shares / 100, std::max(cfg_.min_shares / 100, cfg_.max_shares / 100));
  return static_cast<Shares>(lots(rng_) * 100);
}

itch::MsgType Generator::choose_type(std::uint16_t symbol) {
  const bool has_live = !live_[symbol].empty();
  const bool at_capacity = live_[symbol].size() >= cfg_.max_live_per_symbol;

  // Nothing resting means nothing to cancel, execute or replace.
  if (!has_live) return itch::MsgType::kAddOrder;

  // At capacity, stop adding and let the book drain. Without this the
  // generator's memory and the book's depth both grow without bound over a
  // long run.
  std::uniform_real_distribution<double> u(0.0, 1.0);
  double r = u(rng_);

  double w_add = at_capacity ? 0.0 : cfg_.w_add;
  const double total = w_add + cfg_.w_cancel + cfg_.w_delete + cfg_.w_execute +
                       cfg_.w_replace + cfg_.w_trade;
  r *= total;

  if ((r -= w_add) < 0) return itch::MsgType::kAddOrder;
  if ((r -= cfg_.w_cancel) < 0) return itch::MsgType::kOrderCancel;
  if ((r -= cfg_.w_delete) < 0) return itch::MsgType::kOrderDelete;
  if ((r -= cfg_.w_execute) < 0) return itch::MsgType::kOrderExecuted;
  if ((r -= cfg_.w_replace) < 0) return itch::MsgType::kOrderReplace;
  return itch::MsgType::kTradeNonCross;
}

void Generator::remove_live(std::uint16_t symbol, std::size_t index) {
  // Swap-and-pop: order within this vector carries no meaning, since time
  // priority lives in the book itself, not here.
  auto& v = live_[symbol];
  v[index] = v.back();
  v.pop_back();
}

std::size_t Generator::next(std::uint8_t* buf, Timestamp ts) {
  const std::uint16_t symbol = choose_symbol();
  advance_price(symbol);

  const auto type = choose_type(symbol);
  auto& live = live_[symbol];
  auto& book = books_[symbol];
  const char* name = symbols_[symbol].c_str();
  const std::uint16_t locate = symbol;

  std::size_t n = 0;

  switch (type) {
    case itch::MsgType::kAddOrder: {
      const Side side = (rng_() & 1) ? Side::kBuy : Side::kSell;
      const Price price = choose_price(symbol, side);
      const Shares shares = choose_shares();
      const OrderRef ref = next_ref_++;

      n = itch::encode_add_order(buf, locate, ts, ref, side, shares, name, price);
      book.add_order(ref, side, price, shares);
      live.push_back(LiveOrder{ref, price, shares, side, symbol});
      break;
    }

    case itch::MsgType::kOrderCancel: {
      std::uniform_int_distribution<std::size_t> pick(0, live.size() - 1);
      const std::size_t i = pick(rng_);
      LiveOrder& o = live[i];

      // Partial: strictly less than the resting quantity, so this exercises
      // the reduce path rather than collapsing into a delete.
      std::uniform_int_distribution<Shares> amount(1, o.shares);
      Shares reduce = amount(rng_);
      if (reduce == o.shares && o.shares > 100) reduce = o.shares - 100;

      n = itch::encode_order_cancel(buf, locate, ts, o.ref, reduce);
      book.cancel_shares(o.ref, reduce);
      o.shares -= reduce;
      if (o.shares == 0) remove_live(symbol, i);
      break;
    }

    case itch::MsgType::kOrderDelete: {
      std::uniform_int_distribution<std::size_t> pick(0, live.size() - 1);
      const std::size_t i = pick(rng_);
      const OrderRef ref = live[i].ref;

      n = itch::encode_order_delete(buf, locate, ts, ref);
      book.delete_order(ref);
      remove_live(symbol, i);
      break;
    }

    case itch::MsgType::kOrderExecuted: {
      std::uniform_int_distribution<std::size_t> pick(0, live.size() - 1);
      const std::size_t i = pick(rng_);
      LiveOrder& o = live[i];

      std::uniform_int_distribution<Shares> amount(1, o.shares);
      const Shares executed = amount(rng_);

      n = itch::encode_order_executed(buf, locate, ts, o.ref, executed, next_match_++);
      book.execute(o.ref, executed);
      o.shares -= executed;
      if (o.shares == 0) remove_live(symbol, i);
      break;
    }

    case itch::MsgType::kOrderReplace: {
      std::uniform_int_distribution<std::size_t> pick(0, live.size() - 1);
      const std::size_t i = pick(rng_);
      LiveOrder& o = live[i];

      const OrderRef fresh = next_ref_++;
      const Price price = choose_price(symbol, o.side);
      const Shares shares = choose_shares();

      n = itch::encode_order_replace(buf, locate, ts, o.ref, fresh, shares, price);
      book.replace(o.ref, fresh, price, shares);
      o.ref = fresh;
      o.price = price;
      o.shares = shares;
      break;
    }

    case itch::MsgType::kTradeNonCross: {
      // Reports a print against hidden liquidity. Deliberately does not touch
      // the book: if the engine applies it, the end-of-run comparison against
      // this generator's book will disagree, which is exactly the bug the
      // comparison exists to catch.
      const Side side = (rng_() & 1) ? Side::kBuy : Side::kSell;
      n = itch::encode_trade(buf, locate, ts, next_ref_++, side, choose_shares(),
                             name, mid_[symbol], next_match_++);
      break;
    }

    default:
      return 0;
  }

  ++emitted_;
  return n;
}

}  // namespace lob::feedsim

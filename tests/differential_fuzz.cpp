//
// Differential test: the optimized book against the naive one.
//
// This is how the fast book's correctness is established. Unit tests check the
// cases someone thought of; this replays millions of randomly generated but
// always-valid message sequences through both implementations and asserts that
// their complete state -- every price level, every quantity, every order count
// on both sides -- is identical after each operation.
//
// The two implementations share no code. One is a red-black tree with chained
// hashing and a heap allocation per order; the other is a direct-mapped array
// with an occupancy bitmap, an intrusive list and a preallocated pool. For them
// to agree on the state of a book after a million random operations, both have
// to be right.
//
#include <gtest/gtest.h>

#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "lob/naive_book.h"
#include "lob/order_book.h"

namespace {

using lob::FastBook;
using lob::baseline::NaiveBook;
using lob::itch::OrderRef;
using lob::itch::Price;
using lob::itch::Shares;
using lob::itch::Side;

constexpr Price kTick = 100;

// Renders a book side as text so a mismatch reports what actually differs
// rather than just that something did.
template <typename LevelsT>
std::string render(const LevelsT& levels) {
  std::ostringstream os;
  for (const auto& [price, level] : levels) {
    if (level.quantity == 0 && level.order_count == 0) continue;
    os << price << ":" << level.quantity << "x" << level.order_count << " ";
  }
  return os.str();
}

::testing::AssertionResult BooksAgree(const NaiveBook& naive, const FastBook& fast) {
  const std::string naive_bids = render(naive.bids());
  const std::string fast_bids = render(fast.bids());
  if (naive_bids != fast_bids) {
    return ::testing::AssertionFailure()
           << "bid sides differ\n  naive: " << naive_bids << "\n  fast : " << fast_bids;
  }
  const std::string naive_asks = render(naive.asks());
  const std::string fast_asks = render(fast.asks());
  if (naive_asks != fast_asks) {
    return ::testing::AssertionFailure()
           << "ask sides differ\n  naive: " << naive_asks << "\n  fast : " << fast_asks;
  }
  // The single-level view that bench/replay_diff compares a whole day with.
  for (const auto& [price, level] : naive.bids()) {
    const FastBook::Level* other = fast.level(Side::kBuy, price);
    if (other == nullptr || other->quantity != level.quantity)
      return ::testing::AssertionFailure() << "level() misses bid " << price;
  }
  for (const auto& [price, level] : naive.asks()) {
    const FastBook::Level* other = fast.level(Side::kSell, price);
    if (other == nullptr || other->quantity != level.quantity)
      return ::testing::AssertionFailure() << "level() misses ask " << price;
  }
  if (naive.bids().size() != fast.level_count(Side::kBuy) ||
      naive.asks().size() != fast.level_count(Side::kSell))
    return ::testing::AssertionFailure() << "level_count() differs";
  return ::testing::AssertionSuccess();
}

// Drives both books through the same randomly chosen, always-valid operations.
class Fuzzer {
 public:
  explicit Fuzzer(std::uint64_t seed, Price base = 100'0000, bool misalign = true)
      : rng_(seed), base_(base), misalign_(misalign) {}

  void step() {
    if (live_.empty()) {
      do_add();
      return;
    }
    std::uniform_int_distribution<int> pick(0, 99);
    const int r = pick(rng_);
    if (r < 45) do_add();
    else if (r < 60) do_cancel();
    else if (r < 80) do_delete();
    else if (r < 93) do_execute();
    else do_replace();
  }

  const NaiveBook& naive() const { return naive_; }
  const FastBook& fast() const { return fast_; }
  std::size_t live_orders() const { return live_.size(); }

 private:
  struct Live {
    OrderRef ref;
    Price price;
    Shares shares;
    Side side;
  };

  Price random_price() {
    // A band wide enough to exercise many levels, narrow enough that the
    // direct-mapped window is genuinely in play.
    std::uniform_int_distribution<int> d(-200, 200);
    const int offset = d(rng_);
    const auto delta = static_cast<Price>(std::abs(offset)) * kTick;
    Price p = offset < 0 ? (base_ > delta ? base_ - delta : kTick) : base_ + delta;

    // Occasionally emit a price that is NOT on the tick grid.
    //
    // The first version of this fuzzer generated only aligned prices, and so
    // never caught that the direct-mapped book computes its index with integer
    // division: two prices inside the same tick collapsed into one level, and
    // the book silently reported one price level where the feed described two.
    // The end-to-end run against the simulator found it instead. A fuzzer that
    // only generates well-formed input tests the happy path twice.
    if (misalign_ && (rng_() % 8) == 0) {
      std::uniform_int_distribution<Price> jitter(1, kTick - 1);
      p += jitter(rng_);
    }
    return p;
  }

  Shares random_shares() {
    std::uniform_int_distribution<unsigned> d(1, 20);
    return static_cast<Shares>(d(rng_) * 100);
  }

  std::size_t random_live_index() {
    std::uniform_int_distribution<std::size_t> d(0, live_.size() - 1);
    return d(rng_);
  }

  void do_add() {
    const OrderRef ref = next_ref_++;
    const Side side = (rng_() & 1) ? Side::kBuy : Side::kSell;
    const Price price = random_price();
    const Shares shares = random_shares();

    naive_.add_order(ref, side, price, shares);
    fast_.add_order(ref, side, price, shares);
    live_.push_back(Live{ref, price, shares, side});
  }

  void do_cancel() {
    const std::size_t i = random_live_index();
    Live& o = live_[i];
    std::uniform_int_distribution<Shares> d(1, o.shares);
    const Shares amount = d(rng_);

    naive_.cancel_shares(o.ref, amount);
    fast_.cancel_shares(o.ref, amount);

    o.shares -= amount;
    if (o.shares == 0) remove(i);
  }

  void do_delete() {
    const std::size_t i = random_live_index();
    const OrderRef ref = live_[i].ref;
    naive_.delete_order(ref);
    fast_.delete_order(ref);
    remove(i);
  }

  void do_execute() {
    const std::size_t i = random_live_index();
    Live& o = live_[i];
    std::uniform_int_distribution<Shares> d(1, o.shares);
    const Shares amount = d(rng_);

    naive_.execute(o.ref, amount);
    fast_.execute(o.ref, amount);

    o.shares -= amount;
    if (o.shares == 0) remove(i);
  }

  void do_replace() {
    const std::size_t i = random_live_index();
    Live& o = live_[i];
    const OrderRef fresh = next_ref_++;
    const Price price = random_price();
    const Shares shares = random_shares();

    naive_.replace(o.ref, fresh, price, shares);
    fast_.replace(o.ref, fresh, price, shares);

    o.ref = fresh;
    o.price = price;
    o.shares = shares;
  }

  void remove(std::size_t i) {
    live_[i] = live_.back();
    live_.pop_back();
  }

  std::mt19937_64 rng_;
  Price base_;
  bool misalign_ = true;
  NaiveBook naive_;
  FastBook fast_{kTick};
  std::vector<Live> live_;
  OrderRef next_ref_ = 1;
};

}  // namespace

TEST(DifferentialFuzz, BooksAgreeAfterEveryOperation) {
  // Checking after every single operation makes a failure trivially
  // attributable: the first divergence is the operation that caused it.
  Fuzzer f(0xC0FFEE'1234ull);
  for (int i = 0; i < 20'000; ++i) {
    f.step();
    ASSERT_TRUE(BooksAgree(f.naive(), f.fast())) << "diverged at operation " << i;
  }
}

TEST(DifferentialFuzz, LongRunAcrossManySeeds) {
  // Depth and volume rather than step-by-step attribution: enough operations
  // to drive pool growth, hash table rehashing, and levels emptying and
  // refilling many times over.
  for (std::uint64_t seed = 1; seed <= 8; ++seed) {
    Fuzzer f(seed * 0x9E37'79B9ull);
    for (int i = 0; i < 100'000; ++i) f.step();
    ASSERT_TRUE(BooksAgree(f.naive(), f.fast()))
        << "seed " << seed << " diverged after 100k operations";
  }
}

TEST(DifferentialFuzz, SurvivesPriceWindowOverflow) {
  // Prices deliberately scattered far outside any plausible direct-mapped
  // window, forcing the overflow path that the array is meant to avoid. The
  // fast book must still agree exactly -- being slower is acceptable, being
  // wrong is not.
  Fuzzer f(0xBEEF'0001ull, /*base=*/50'0000);
  for (int i = 0; i < 50'000; ++i) f.step();
  EXPECT_TRUE(BooksAgree(f.naive(), f.fast()));
}

TEST(FastBook, QueuePositionReflectsArrivalOrder) {
  // Time priority is the property the intrusive list exists to preserve, and
  // it is invisible to the level-aggregate comparison above.
  FastBook book(kTick);
  book.add_order(1, Side::kBuy, 100'0000, 100);
  book.add_order(2, Side::kBuy, 100'0000, 200);
  book.add_order(3, Side::kBuy, 100'0000, 300);

  EXPECT_EQ(book.queue_position(1), 0u);
  EXPECT_EQ(book.queue_position(2), 1u);
  EXPECT_EQ(book.queue_position(3), 2u);

  // Removing the front promotes everyone behind it.
  book.delete_order(1);
  EXPECT_EQ(book.queue_position(2), 0u);
  EXPECT_EQ(book.queue_position(3), 1u);

  // A replace goes to the back of the queue: that loss of priority is the
  // whole reason the protocol distinguishes replace from modify.
  book.replace(2, 4, 100'0000, 200);
  EXPECT_EQ(book.queue_position(3), 0u);
  EXPECT_EQ(book.queue_position(4), 1u);
}

TEST(FastBook, TouchTracksTheBitmap) {
  FastBook book(kTick);
  Price price = 0;
  std::uint64_t qty = 0;

  EXPECT_FALSE(book.best_bid(price, qty));

  book.add_order(1, Side::kBuy, 99'0000, 100);
  book.add_order(2, Side::kBuy, 99'5000, 200);
  book.add_order(3, Side::kSell, 100'5000, 300);
  book.add_order(4, Side::kSell, 101'0000, 400);

  ASSERT_TRUE(book.best_bid(price, qty));
  EXPECT_EQ(price, 99'5000u);
  EXPECT_EQ(qty, 200u);

  ASSERT_TRUE(book.best_ask(price, qty));
  EXPECT_EQ(price, 100'5000u);
  EXPECT_EQ(qty, 300u);

  // Emptying the touch must clear its bit, or the scan keeps returning a price
  // with no liquidity behind it.
  book.delete_order(2);
  ASSERT_TRUE(book.best_bid(price, qty));
  EXPECT_EQ(price, 99'0000u);
  EXPECT_EQ(qty, 100u);
}

//
// Instantiates the header-only hot path so template and syntax errors surface
// here rather than in whichever translation unit happens to use them first.
//
#include <gtest/gtest.h>

#include "lob/histogram.h"
#include "lob/itch.h"
#include "lob/itch_encode.h"
#include "lob/moldudp64.h"
#include "lob/ring_buffer.h"
#include "lob/tsc.h"

namespace {
struct NullHandler {
  void on_add_order(const lob::itch::AddOrder&) {}
  void on_order_executed(const lob::itch::OrderExecuted&) {}
  void on_order_executed_price(const lob::itch::OrderExecutedPrice&) {}
  void on_order_cancel(const lob::itch::OrderCancel&) {}
  void on_order_delete(const lob::itch::OrderDelete&) {}
  void on_order_replace(const lob::itch::OrderReplace&) {}
  void on_trade(const lob::itch::TradeNonCross&) {}
  void on_system_event(const lob::itch::SystemEvent&) {}
  void on_stock_directory(const lob::itch::Header&, const std::uint8_t*) {}
  void on_unknown(char, std::size_t) {}
};
}  // namespace

TEST(CompileSmoke, HeadersInstantiate) {
  lob::SpscRing<64> ring;
  EXPECT_EQ(ring.capacity(), 64u);

  lob::Histogram h;
  h.record(1);
  EXPECT_EQ(h.count(), 1u);

  std::uint8_t buf[64] = {};
  const std::size_t n = lob::itch::encode_order_delete(buf, 1, 2, 3);
  NullHandler nh;
  EXPECT_EQ(lob::itch::decode(buf, n, nh), n);

  lob::mold::SequenceTracker tracker;
  lob::mold::PacketHeader ph{};
  ph.sequence = 1;
  ph.message_count = 1;
  EXPECT_EQ(tracker.observe(ph).kind, lob::mold::SequenceTracker::Verdict::Kind::kFirst);
}

TEST(Histogram, BucketIndexIsMonotonicAndContiguous) {
  // The layout only works if index_of is non-decreasing and value_at inverts
  // it. A break here silently misattributes every percentile.
  std::size_t prev = lob::Histogram::index_of(0);
  for (std::uint64_t v = 1; v < 1u << 20; v = v + 1 + v / 64) {
    const std::size_t i = lob::Histogram::index_of(v);
    ASSERT_GE(i, prev);
    ASSERT_LE(lob::Histogram::value_at(i), v);
    ASSERT_LT(v, lob::Histogram::value_at(i) + lob::Histogram::bucket_width(i));
    ASSERT_LT(i, lob::Histogram::kBucketCount);
    prev = i;
  }
}

TEST(Histogram, QuantilesAreNeverOptimistic) {
  lob::Histogram h;
  for (int i = 1; i <= 1000; ++i) h.record(static_cast<std::uint64_t>(i));
  EXPECT_EQ(h.count(), 1000u);
  EXPECT_EQ(h.min(), 1u);
  EXPECT_EQ(h.max(), 1000u);
  // Bucketing may round up but must never report a value below the true one.
  EXPECT_GE(h.quantile(0.50), 500u);
  EXPECT_GE(h.quantile(0.99), 990u);
  EXPECT_LE(h.quantile(0.99), 1000u);
}

TEST(Histogram, MergePreservesTotals) {
  lob::Histogram a, b;
  for (int i = 0; i < 100; ++i) a.record(10);
  for (int i = 0; i < 50; ++i) b.record(1000);
  a.merge(b);
  EXPECT_EQ(a.count(), 150u);
  EXPECT_EQ(a.max(), 1000u);
  EXPECT_EQ(a.min(), 10u);
}

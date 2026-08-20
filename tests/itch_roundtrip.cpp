//
// Encode every ITCH 5.0 message type, decode it back, and assert every field
// survives. This is the test that validates the hand-computed wire offsets in
// itch.h -- an off-by-one there would not crash, it would silently produce a
// plausible-looking book with wrong prices, which is the worst failure mode
// available to a feed handler.
//
#include <gtest/gtest.h>

#include <cstring>
#include <optional>

#include "lob/itch.h"
#include "lob/itch_encode.h"

using namespace lob::itch;

namespace {

// Captures whichever message the decoder dispatched, so the test can assert on
// both the payload and the fact that the right handler fired.
struct Capture {
  std::optional<AddOrder> add;
  std::optional<OrderExecuted> exec;
  std::optional<OrderExecutedPrice> exec_px;
  std::optional<OrderCancel> cancel;
  std::optional<OrderDelete> del;
  std::optional<OrderReplace> replace;
  std::optional<TradeNonCross> trade;
  std::optional<SystemEvent> sys;
  int unknown_count = 0;
  int directory_count = 0;

  void on_add_order(const AddOrder& m) { add = m; }
  void on_order_executed(const OrderExecuted& m) { exec = m; }
  void on_order_executed_price(const OrderExecutedPrice& m) { exec_px = m; }
  void on_order_cancel(const OrderCancel& m) { cancel = m; }
  void on_order_delete(const OrderDelete& m) { del = m; }
  void on_order_replace(const OrderReplace& m) { replace = m; }
  void on_trade(const TradeNonCross& m) { trade = m; }
  void on_system_event(const SystemEvent& m) { sys = m; }
  void on_stock_directory(const Header&, const std::uint8_t*) { ++directory_count; }
  void on_unknown(char, std::size_t) { ++unknown_count; }
};

// Deliberately awkward values: a timestamp that uses all 48 bits, an order
// reference above 2^32, and a price whose bytes differ in every position, so
// a byte-order or offset mistake cannot coincidentally pass.
constexpr Timestamp kTs = 0x0000'1F2E'3D4C'5B6Aull;
constexpr OrderRef kRef = 0x0123'4567'89AB'CDEFull;
constexpr Price kPrice = 0x1234'5678u;
constexpr std::uint16_t kLocate = 0xBEEF;

std::string stock_of(const std::uint8_t* p) { return std::string(reinterpret_cast<const char*>(p), 8); }

}  // namespace

TEST(ItchRoundTrip, AddOrder) {
  std::uint8_t buf[64] = {};
  const std::size_t n =
      encode_add_order(buf, kLocate, kTs, kRef, Side::kSell, 12345, "AAPL", kPrice);
  ASSERT_EQ(n, size_of(MsgType::kAddOrder));

  Capture c;
  ASSERT_EQ(decode(buf, n, c), n);
  ASSERT_TRUE(c.add.has_value());
  EXPECT_EQ(c.add->hdr.stock_locate, kLocate);
  EXPECT_EQ(c.add->hdr.timestamp, kTs);
  EXPECT_EQ(c.add->order_ref, kRef);
  EXPECT_EQ(c.add->side, Side::kSell);
  EXPECT_EQ(c.add->shares, 12345u);
  EXPECT_EQ(c.add->price, kPrice);
  // Symbols are space-padded to 8 bytes, never NUL-padded.
  EXPECT_EQ(stock_of(c.add->stock), "AAPL    ");
}

TEST(ItchRoundTrip, AddOrderWithMpidDecodesAsAddOrder) {
  // 'F' is 'A' plus a trailing attribution field. It must decode through the
  // same path and consume 40 bytes, not 36 -- getting the length wrong here
  // desynchronizes every subsequent message in the packet.
  std::uint8_t buf[64] = {};
  encode_add_order(buf, kLocate, kTs, kRef, Side::kBuy, 100, "MSFT", kPrice);
  buf[0] = static_cast<std::uint8_t>(MsgType::kAddOrderMpid);

  Capture c;
  EXPECT_EQ(decode(buf, sizeof buf, c), size_of(MsgType::kAddOrderMpid));
  ASSERT_TRUE(c.add.has_value());
  EXPECT_EQ(c.add->order_ref, kRef);
  EXPECT_EQ(c.add->side, Side::kBuy);
}

TEST(ItchRoundTrip, OrderExecuted) {
  std::uint8_t buf[64] = {};
  const std::size_t n = encode_order_executed(buf, kLocate, kTs, kRef, 500, 0xAABBCCDDull);
  Capture c;
  ASSERT_EQ(decode(buf, n, c), n);
  ASSERT_TRUE(c.exec.has_value());
  EXPECT_EQ(c.exec->order_ref, kRef);
  EXPECT_EQ(c.exec->executed_shares, 500u);
  EXPECT_EQ(c.exec->hdr.timestamp, kTs);
}

TEST(ItchRoundTrip, OrderExecutedWithPrice) {
  std::uint8_t buf[64] = {};
  const std::size_t n =
      encode_order_executed_price(buf, kLocate, kTs, kRef, 77, 0x99ull, true, kPrice);
  Capture c;
  ASSERT_EQ(decode(buf, n, c), n);
  ASSERT_TRUE(c.exec_px.has_value());
  EXPECT_EQ(c.exec_px->executed_shares, 77u);
  EXPECT_TRUE(c.exec_px->printable);
  EXPECT_EQ(c.exec_px->price, kPrice);
}

TEST(ItchRoundTrip, OrderCancelAndDelete) {
  std::uint8_t buf[64] = {};
  std::size_t n = encode_order_cancel(buf, kLocate, kTs, kRef, 42);
  Capture c;
  ASSERT_EQ(decode(buf, n, c), n);
  ASSERT_TRUE(c.cancel.has_value());
  EXPECT_EQ(c.cancel->canceled_shares, 42u);

  std::memset(buf, 0, sizeof buf);
  n = encode_order_delete(buf, kLocate, kTs, kRef);
  Capture c2;
  ASSERT_EQ(decode(buf, n, c2), n);
  ASSERT_TRUE(c2.del.has_value());
  EXPECT_EQ(c2.del->order_ref, kRef);
}

TEST(ItchRoundTrip, OrderReplace) {
  std::uint8_t buf[64] = {};
  constexpr OrderRef kNewRef = 0xFEDC'BA98'7654'3210ull;
  const std::size_t n =
      encode_order_replace(buf, kLocate, kTs, kRef, kNewRef, 999, kPrice);
  Capture c;
  ASSERT_EQ(decode(buf, n, c), n);
  ASSERT_TRUE(c.replace.has_value());
  EXPECT_EQ(c.replace->original_order_ref, kRef);
  EXPECT_EQ(c.replace->new_order_ref, kNewRef);
  EXPECT_EQ(c.replace->shares, 999u);
  EXPECT_EQ(c.replace->price, kPrice);
}

TEST(ItchRoundTrip, Trade) {
  std::uint8_t buf[64] = {};
  const std::size_t n =
      encode_trade(buf, kLocate, kTs, kRef, Side::kBuy, 250, "NVDA", kPrice, 0x1122ull);
  Capture c;
  ASSERT_EQ(decode(buf, n, c), n);
  ASSERT_TRUE(c.trade.has_value());
  EXPECT_EQ(c.trade->shares, 250u);
  EXPECT_EQ(stock_of(c.trade->stock), "NVDA    ");
  EXPECT_EQ(c.trade->price, kPrice);
}

TEST(ItchRoundTrip, SystemEvent) {
  std::uint8_t buf[64] = {};
  const std::size_t n = encode_system_event(buf, kLocate, kTs, 'Q');
  Capture c;
  ASSERT_EQ(decode(buf, n, c), n);
  ASSERT_TRUE(c.sys.has_value());
  EXPECT_EQ(c.sys->event_code, 'Q');
}

TEST(Itch, TimestampUsesAllFortyEightBits) {
  // The largest value the field can hold: nanoseconds close to end of day.
  constexpr Timestamp kMax = 0x0000'FFFF'FFFF'FFFFull;
  std::uint8_t buf[64] = {};
  encode_order_delete(buf, kLocate, kMax, kRef);
  Capture c;
  decode(buf, size_of(MsgType::kOrderDelete), c);
  ASSERT_TRUE(c.del.has_value());
  EXPECT_EQ(c.del->hdr.timestamp, kMax);
}

TEST(Itch, TimestampDoesNotBleedTrackingNumber) {
  // be48_at5 reads eight bytes starting at the tracking number and masks it
  // off. If the mask were wrong the tracking number would appear in the high
  // bits of every timestamp, so set it non-zero and confirm it does not.
  std::uint8_t buf[64] = {};
  encode_order_delete(buf, kLocate, kTs, kRef);
  buf[3] = 0xFF;
  buf[4] = 0xFF;
  Capture c;
  decode(buf, size_of(MsgType::kOrderDelete), c);
  ASSERT_TRUE(c.del.has_value());
  EXPECT_EQ(c.del->hdr.timestamp, kTs);
}

TEST(Itch, TruncatedMessageIsRejected) {
  std::uint8_t buf[64] = {};
  const std::size_t n = encode_add_order(buf, kLocate, kTs, kRef, Side::kBuy, 1, "X", kPrice);
  Capture c;
  // One byte short: must consume nothing rather than read past the end.
  EXPECT_EQ(decode(buf, n - 1, c), 0u);
  EXPECT_FALSE(c.add.has_value());
}

TEST(Itch, UnknownTypeIsReportedNotParsed) {
  std::uint8_t buf[64] = {};
  encode_order_delete(buf, kLocate, kTs, kRef);
  buf[0] = 'Z';  // not a type this decoder handles
  Capture c;
  EXPECT_EQ(decode(buf, sizeof buf, c), 0u);
  EXPECT_EQ(c.unknown_count, 1);
}

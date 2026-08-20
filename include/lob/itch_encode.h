#pragma once
//
// ITCH 5.0 / MoldUDP64 encoding, for the feed simulator.
//
// Deliberately the exact inverse of the decoder, field for field, so that
// tests/itch_roundtrip can assert encode(decode(x)) == x over every message
// type. That test is what makes the simulator trustworthy as a source of
// truth when validating the reconstructed book.
//
// This is simulator-side code, not hot-path code: clarity wins over cleverness.
//
#include <cstdint>
#include <cstring>

#include "lob/itch.h"
#include "lob/moldudp64.h"

namespace lob::itch {

[[gnu::always_inline]] inline void put16(std::uint8_t* p, std::uint16_t v) noexcept {
  const std::uint16_t be = std::byteswap(v);
  std::memcpy(p, &be, sizeof be);
}

[[gnu::always_inline]] inline void put32(std::uint8_t* p, std::uint32_t v) noexcept {
  const std::uint32_t be = std::byteswap(v);
  std::memcpy(p, &be, sizeof be);
}

[[gnu::always_inline]] inline void put64(std::uint8_t* p, std::uint64_t v) noexcept {
  const std::uint64_t be = std::byteswap(v);
  std::memcpy(p, &be, sizeof be);
}

// 48-bit big-endian: the top two bytes of the 64-bit form are dropped.
inline void put48(std::uint8_t* p, std::uint64_t v) noexcept {
  std::uint8_t tmp[8];
  const std::uint64_t be = std::byteswap(v);
  std::memcpy(tmp, &be, sizeof be);
  std::memcpy(p, tmp + 2, 6);
}

inline void put_header(std::uint8_t* p, MsgType type, std::uint16_t stock_locate,
                       Timestamp ts) noexcept {
  p[0] = static_cast<std::uint8_t>(type);
  put16(p + 1, stock_locate);
  put16(p + 3, 0);  // tracking number: exchange-internal, unused downstream
  put48(p + 5, ts);
}

// Stock symbols are 8 bytes of space-padded ASCII -- not NUL-terminated, and
// not NUL-padded. Getting this wrong produces symbols that compare unequal to
// themselves after a round trip.
inline void put_stock(std::uint8_t* p, const char* sym) noexcept {
  std::memset(p, ' ', 8);
  for (std::size_t i = 0; i < 8 && sym[i] != '\0'; ++i) p[i] = static_cast<std::uint8_t>(sym[i]);
}

inline std::size_t encode_add_order(std::uint8_t* p, std::uint16_t locate, Timestamp ts,
                                    OrderRef ref, Side side, Shares shares,
                                    const char* stock, Price price) noexcept {
  put_header(p, MsgType::kAddOrder, locate, ts);
  put64(p + 11, ref);
  p[19] = static_cast<std::uint8_t>(side);
  put32(p + 20, shares);
  put_stock(p + 24, stock);
  put32(p + 32, price);
  return size_of(MsgType::kAddOrder);
}

inline std::size_t encode_order_executed(std::uint8_t* p, std::uint16_t locate,
                                         Timestamp ts, OrderRef ref, Shares shares,
                                         std::uint64_t match_number) noexcept {
  put_header(p, MsgType::kOrderExecuted, locate, ts);
  put64(p + 11, ref);
  put32(p + 19, shares);
  put64(p + 23, match_number);
  return size_of(MsgType::kOrderExecuted);
}

inline std::size_t encode_order_executed_price(std::uint8_t* p, std::uint16_t locate,
                                               Timestamp ts, OrderRef ref, Shares shares,
                                               std::uint64_t match_number, bool printable,
                                               Price price) noexcept {
  put_header(p, MsgType::kOrderExecutedPx, locate, ts);
  put64(p + 11, ref);
  put32(p + 19, shares);
  put64(p + 23, match_number);
  p[31] = printable ? 'Y' : 'N';
  put32(p + 32, price);
  return size_of(MsgType::kOrderExecutedPx);
}

inline std::size_t encode_order_cancel(std::uint8_t* p, std::uint16_t locate, Timestamp ts,
                                       OrderRef ref, Shares canceled) noexcept {
  put_header(p, MsgType::kOrderCancel, locate, ts);
  put64(p + 11, ref);
  put32(p + 19, canceled);
  return size_of(MsgType::kOrderCancel);
}

inline std::size_t encode_order_delete(std::uint8_t* p, std::uint16_t locate, Timestamp ts,
                                       OrderRef ref) noexcept {
  put_header(p, MsgType::kOrderDelete, locate, ts);
  put64(p + 11, ref);
  return size_of(MsgType::kOrderDelete);
}

inline std::size_t encode_order_replace(std::uint8_t* p, std::uint16_t locate, Timestamp ts,
                                        OrderRef orig, OrderRef fresh, Shares shares,
                                        Price price) noexcept {
  put_header(p, MsgType::kOrderReplace, locate, ts);
  put64(p + 11, orig);
  put64(p + 19, fresh);
  put32(p + 27, shares);
  put32(p + 31, price);
  return size_of(MsgType::kOrderReplace);
}

inline std::size_t encode_trade(std::uint8_t* p, std::uint16_t locate, Timestamp ts,
                                OrderRef ref, Side side, Shares shares, const char* stock,
                                Price price, std::uint64_t match_number) noexcept {
  put_header(p, MsgType::kTradeNonCross, locate, ts);
  put64(p + 11, ref);
  p[19] = static_cast<std::uint8_t>(side);
  put32(p + 20, shares);
  put_stock(p + 24, stock);
  put32(p + 32, price);
  put64(p + 36, match_number);
  return size_of(MsgType::kTradeNonCross);
}

inline std::size_t encode_system_event(std::uint8_t* p, std::uint16_t locate, Timestamp ts,
                                       char event_code) noexcept {
  put_header(p, MsgType::kSystemEvent, locate, ts);
  p[11] = static_cast<std::uint8_t>(event_code);
  return size_of(MsgType::kSystemEvent);
}

}  // namespace lob::itch

namespace lob::mold {

// Builds one MoldUDP64 datagram: header, then length-prefixed messages.
// Bounded by the MTU so datagrams are never fragmented -- a fragmented UDP
// datagram is lost in its entirety if any fragment drops, which would turn a
// clean gap-recovery experiment into noise.
class PacketBuilder {
 public:
  static constexpr std::size_t kMaxPayload = 1400;

  PacketBuilder(const char* session, std::uint64_t first_sequence) noexcept {
    std::memset(buf_, ' ', kSessionLen);
    for (std::size_t i = 0; i < kSessionLen && session[i] != '\0'; ++i)
      buf_[i] = static_cast<std::uint8_t>(session[i]);
    itch::put64(buf_ + kSessionLen, first_sequence);
    itch::put16(buf_ + kSessionLen + 8, 0);
    len_ = kHeaderSize;
  }

  // Reserve space for a message of `n` bytes; returns nullptr when the packet
  // is full and must be flushed.
  std::uint8_t* reserve(std::size_t n) noexcept {
    if (len_ + 2 + n > kMaxPayload) return nullptr;
    itch::put16(buf_ + len_, static_cast<std::uint16_t>(n));
    std::uint8_t* slot = buf_ + len_ + 2;
    len_ += 2 + n;
    ++count_;
    return slot;
  }

  // Finalize the message count and return the datagram.
  const std::uint8_t* finish(std::size_t& out_len) noexcept {
    itch::put16(buf_ + kSessionLen + 8, count_);
    out_len = len_;
    return buf_;
  }

  std::uint16_t count() const noexcept { return count_; }
  bool empty() const noexcept { return count_ == 0; }

 private:
  std::uint8_t buf_[kMaxPayload];
  std::size_t len_ = 0;
  std::uint16_t count_ = 0;
};

}  // namespace lob::mold

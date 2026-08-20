#pragma once
//
// NASDAQ TotalView-ITCH 5.0 message decoding.
//
// The wire format is big-endian, unpadded, and unaligned: fields sit wherever
// the spec puts them, straddling word boundaries freely. That is not an
// accident of history we get to optimize away -- it is the actual cost of
// consuming a real exchange feed, and measuring it is part of the point.
//
// Decoding is a switch over the type byte dispatching to a caller-supplied
// handler. No std::variant, no virtual calls, no allocation: the handler is a
// template parameter so the whole dispatch inlines into the book thread.
//
#include <bit>

#include "lob/branch.h"
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace lob::itch {

// Prices are unsigned 32-bit with four implied decimal places, so $12.3456
// arrives as 123456. Keeping them as scaled integers all the way through the
// book is what allows price levels to be an array index instead of a float
// comparison -- there is no rounding to reason about.
using Price = std::uint32_t;
inline constexpr Price kPriceScale = 10'000;

using OrderRef = std::uint64_t;
using Shares = std::uint32_t;

// Nanoseconds since midnight, held in six bytes on the wire.
using Timestamp = std::uint64_t;

enum class Side : char { kBuy = 'B', kSell = 'S' };

enum class MsgType : char {
  kSystemEvent      = 'S',
  kStockDirectory   = 'R',
  kAddOrder         = 'A',  // no attribution
  kAddOrderMpid     = 'F',  // with attribution
  kOrderExecuted    = 'E',
  kOrderExecutedPx  = 'C',  // executed at a price other than the display price
  kOrderCancel      = 'X',  // partial cancel
  kOrderDelete      = 'D',  // full cancel
  kOrderReplace     = 'U',
  kTradeNonCross    = 'P',
};

// Wire sizes, including the leading type byte. Used to validate framing before
// touching any field, so a truncated or corrupt packet cannot walk off the end
// of the buffer.
inline constexpr std::size_t size_of(MsgType t) noexcept {
  switch (t) {
    case MsgType::kSystemEvent:     return 12;
    case MsgType::kStockDirectory:  return 39;
    case MsgType::kAddOrder:        return 36;
    case MsgType::kAddOrderMpid:    return 40;
    case MsgType::kOrderExecuted:   return 31;
    case MsgType::kOrderExecutedPx: return 36;
    case MsgType::kOrderCancel:     return 23;
    case MsgType::kOrderDelete:     return 19;
    case MsgType::kOrderReplace:    return 35;
    case MsgType::kTradeNonCross:   return 44;
  }
  return 0;  // unknown type: caller must skip using the framing length
}

// --- unaligned big-endian loads -------------------------------------------
//
// memcpy is the only way to read a possibly-unaligned integer without
// undefined behaviour. Every compiler we target folds these into a single
// load plus bswap (or movbe), so the safe spelling is also the fast one --
// worth stating because hand-rolled pointer casts here are a common and
// entirely unnecessary source of UB.

[[gnu::always_inline]] inline std::uint16_t be16(const std::uint8_t* p) noexcept {
  std::uint16_t v;
  std::memcpy(&v, p, sizeof v);
  return std::byteswap(v);
}

[[gnu::always_inline]] inline std::uint32_t be32(const std::uint8_t* p) noexcept {
  std::uint32_t v;
  std::memcpy(&v, p, sizeof v);
  return std::byteswap(v);
}

[[gnu::always_inline]] inline std::uint64_t be64(const std::uint8_t* p) noexcept {
  std::uint64_t v;
  std::memcpy(&v, p, sizeof v);
  return std::byteswap(v);
}

// 48-bit timestamp. Every ITCH message puts it at offset 5, preceded by the
// 2-byte tracking number, so reading eight bytes from offset 3 captures the
// tracking number in the high 16 bits and the timestamp in the low 48; one
// masked 64-bit load replaces the six-byte shift-and-or the naive version
// emits. Requires at least 11 readable bytes, which size_of() guarantees for
// every message type before this is called.
[[gnu::always_inline]] inline std::uint64_t be48_at5(const std::uint8_t* msg) noexcept {
  return be64(msg + 3) & 0x0000'FFFF'FFFF'FFFFull;
}

// --- decoded message views ------------------------------------------------
//
// Native-endian, naturally aligned, and built on the stack from the wire
// bytes. Fields the book does not use (tracking number, MPID attribution,
// match number) are decoded only where a consumer needs them.

struct Header {
  std::uint16_t stock_locate;  // dense per-symbol id assigned by the exchange
  Timestamp timestamp;
};

struct AddOrder {
  Header hdr;
  OrderRef order_ref;
  Side side;
  Shares shares;
  const std::uint8_t* stock;  // 8 bytes, space-padded ASCII, not NUL-terminated
  Price price;
};

struct OrderExecuted {
  Header hdr;
  OrderRef order_ref;
  Shares executed_shares;
};

struct OrderExecutedPrice {
  Header hdr;
  OrderRef order_ref;
  Shares executed_shares;
  bool printable;
  Price price;
};

struct OrderCancel {
  Header hdr;
  OrderRef order_ref;
  Shares canceled_shares;
};

struct OrderDelete {
  Header hdr;
  OrderRef order_ref;
};

struct OrderReplace {
  Header hdr;
  OrderRef original_order_ref;
  OrderRef new_order_ref;
  Shares shares;
  Price price;
};

struct TradeNonCross {
  Header hdr;
  OrderRef order_ref;
  Side side;
  Shares shares;
  const std::uint8_t* stock;
  Price price;
};

struct SystemEvent {
  Header hdr;
  char event_code;  // 'O' start of messages, 'S' start of system hours,
                    // 'Q' start of market hours, 'M' end, 'E'/'C' end of day
};

// --- decoding -------------------------------------------------------------
//
// Field offsets are identical across message types for the first 11 bytes:
//   [0]    message type
//   [1:3)  stock locate
//   [3:5)  tracking number  (ignored -- exchange internal)
//   [5:11) timestamp, nanoseconds since midnight
// Bodies start at offset 11.

inline constexpr std::size_t kHeaderSize = 11;

[[gnu::always_inline]] inline Header decode_header(const std::uint8_t* p) noexcept {
  return Header{be16(p + 1), be48_at5(p)};
}

// Decodes one message and dispatches it to `h`. Returns the number of bytes
// consumed, or 0 if `len` is too small for the message the type byte claims.
//
// `h` is a template parameter rather than an interface so the switch, the
// field loads, and the handler body all inline into a single basic block per
// message type. A virtual call here would cost more than the parse.
//
// Unknown message types are not an error: ITCH carries administrative traffic
// the book has no interest in, and the framing layer supplies the length, so
// they are reported and skipped rather than treated as corruption.
template <typename Handler>
inline std::size_t decode(const std::uint8_t* p, std::size_t len, Handler& h) noexcept {
  if (LOB_UNLIKELY(len < 12)) return 0;  // shortest message is 12 bytes

  const auto type = static_cast<MsgType>(static_cast<char>(p[0]));
  const std::size_t need = size_of(type);
  if (LOB_UNLIKELY(need == 0)) {
    h.on_unknown(static_cast<char>(p[0]), len);
    return 0;
  }
  if (LOB_UNLIKELY(len < need)) return 0;

  switch (type) {
    case MsgType::kAddOrder:
    case MsgType::kAddOrderMpid: {
      // 'F' is 'A' plus a 4-byte attribution field the book ignores, so the
      // two share a decode path entirely.
      h.on_add_order(AddOrder{decode_header(p), be64(p + 11),
                              static_cast<Side>(static_cast<char>(p[19])),
                              be32(p + 20), p + 24, be32(p + 32)});
      break;
    }
    case MsgType::kOrderExecuted:
      h.on_order_executed(
          OrderExecuted{decode_header(p), be64(p + 11), be32(p + 19)});
      break;

    case MsgType::kOrderExecutedPx:
      h.on_order_executed_price(
          OrderExecutedPrice{decode_header(p), be64(p + 11), be32(p + 19),
                             p[31] == 'Y', be32(p + 32)});
      break;

    case MsgType::kOrderCancel:
      h.on_order_cancel(
          OrderCancel{decode_header(p), be64(p + 11), be32(p + 19)});
      break;

    case MsgType::kOrderDelete:
      h.on_order_delete(OrderDelete{decode_header(p), be64(p + 11)});
      break;

    case MsgType::kOrderReplace:
      h.on_order_replace(OrderReplace{decode_header(p), be64(p + 11),
                                      be64(p + 19), be32(p + 27),
                                      be32(p + 31)});
      break;

    case MsgType::kTradeNonCross:
      // Non-cross trades do not alter the book: they report executions against
      // hidden liquidity. Passed through for the trade tape and volume stats,
      // never applied to price levels.
      h.on_trade(TradeNonCross{decode_header(p), be64(p + 11),
                               static_cast<Side>(static_cast<char>(p[19])),
                               be32(p + 20), p + 24, be32(p + 32)});
      break;

    case MsgType::kSystemEvent:
      h.on_system_event(
          SystemEvent{decode_header(p), static_cast<char>(p[11])});
      break;

    case MsgType::kStockDirectory:
      // Symbol definitions arrive at session start and populate the symbol
      // table; not hot-path traffic.
      h.on_stock_directory(decode_header(p), p + 11);
      break;
  }
  return need;
}

}  // namespace lob::itch

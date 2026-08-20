#pragma once
//
// MoldUDP64 framing and sequence tracking.
//
// MoldUDP64 is the transport NASDAQ wraps ITCH in: a 20-byte header carrying a
// session id and the sequence number of the first message in the datagram,
// followed by length-prefixed messages. UDP multicast gives no delivery or
// ordering guarantee, so the sequence number is the only thing standing
// between a feed handler and a silently wrong book.
//
// That is the part most reimplementations skip. A book that has missed an Add
// Order and does not know it will keep answering queries confidently and
// incorrectly for the rest of the session -- which is strictly worse than
// admitting it is stale.
//
#include <cstdint>
#include <cstring>

#include "lob/itch.h"

namespace lob::mold {

inline constexpr std::size_t kSessionLen = 10;
inline constexpr std::size_t kHeaderSize = 20;  // session(10) + seq(8) + count(2)

// A count of 0xFFFF marks end of session; 0 is a heartbeat carrying no
// messages but still advancing liveness.
inline constexpr std::uint16_t kEndOfSession = 0xFFFF;

struct PacketHeader {
  char session[kSessionLen + 1];  // NUL-terminated for logging
  std::uint64_t sequence;         // sequence of the FIRST message in this packet
  std::uint16_t message_count;

  bool is_heartbeat() const noexcept { return message_count == 0; }
  bool is_end_of_session() const noexcept { return message_count == kEndOfSession; }
};

inline bool parse_header(const std::uint8_t* p, std::size_t len,
                         PacketHeader& out) noexcept {
  if (len < kHeaderSize) return false;
  std::memcpy(out.session, p, kSessionLen);
  out.session[kSessionLen] = '\0';
  out.sequence = itch::be64(p + kSessionLen);
  out.message_count = itch::be16(p + kSessionLen + 8);
  return true;
}

// Walks the length-prefixed messages in a datagram body. Bounds are checked on
// every step: a truncated final message is reported rather than parsed, since
// a malformed length is exactly how a corrupt packet turns into an
// out-of-bounds read.
class MessageIterator {
 public:
  MessageIterator(const std::uint8_t* body, std::size_t len) noexcept
      : p_(body), end_(body + len) {}

  // Returns a pointer to the next message payload and sets `len`, or nullptr
  // when the datagram is exhausted. `truncated` distinguishes a clean end from
  // a packet that claimed more than it carried.
  const std::uint8_t* next(std::uint16_t& len, bool& truncated) noexcept {
    truncated = false;
    if (p_ + 2 > end_) {
      truncated = (p_ != end_);
      return nullptr;
    }
    const std::uint16_t msg_len = itch::be16(p_);
    p_ += 2;
    if (p_ + msg_len > end_) {
      truncated = true;
      return nullptr;
    }
    const std::uint8_t* msg = p_;
    p_ += msg_len;
    len = msg_len;
    return msg;
  }

 private:
  const std::uint8_t* p_;
  const std::uint8_t* end_;
};

// Tracks sequence continuity across datagrams.
//
// Three things can happen to a UDP datagram in flight, and they need different
// responses: it can be lost (gap -> the book is now untrustworthy), duplicated
// (ignore -- multicast feeds are commonly published on two lines precisely so
// a receiver can arbitrate), or reordered (hold briefly, since the missing
// packet is often microseconds behind rather than gone).
class SequenceTracker {
 public:
  struct Verdict {
    enum class Kind {
      kInOrder,    // exactly what was expected; process it
      kDuplicate,  // already seen; drop silently
      kGap,        // one or more datagrams are missing
      kFirst,      // first packet seen; adopt its sequence
    } kind;
    std::uint64_t missing_from = 0;  // valid when kind == kGap
    std::uint64_t missing_count = 0;
  };

  Verdict observe(const PacketHeader& h) noexcept {
    if (!started_) {
      started_ = true;
      expected_ = h.sequence + h.message_count;
      ++packets_;
      return {Verdict::Kind::kFirst};
    }
    if (h.sequence == expected_) {
      expected_ += h.message_count;
      ++packets_;
      return {Verdict::Kind::kInOrder};
    }
    if (h.sequence < expected_) {
      ++duplicates_;
      return {Verdict::Kind::kDuplicate};
    }
    // Ahead of expectation: the messages between expected_ and h.sequence
    // never arrived.
    //
    // Having recorded the loss we resynchronize to this packet immediately.
    // The first version did not, on the theory that a recovery path would
    // decide when to move on -- but with no retransmit channel implemented,
    // the tracker stayed permanently behind and reported every subsequent
    // packet as a fresh gap. Forty-three dropped datagrams became 24,022
    // reported gaps and eleven billion missing messages.
    //
    // Accepting the loss and moving on is also what a real handler does when
    // retransmission is unavailable or too slow to be useful: the book is now
    // known to be incomplete, and that is what `stale` records. Continuing to
    // count the same gap forever tells the operator nothing.
    const std::uint64_t missing = h.sequence - expected_;
    ++gaps_;
    missing_messages_ += missing;
    stale_ = true;
    expected_ = h.sequence + h.message_count;
    return {Verdict::Kind::kGap, h.sequence - missing, missing};
  }

  // --- reorder-aware interface -------------------------------------------
  //
  // observe() above decides for itself what to do about a gap, which is fine
  // when there is nowhere to put an early packet. A caller with a reorder
  // buffer needs to classify first and decide afterwards, because "ahead of
  // expected" might mean loss or might mean the packets are simply arriving
  // out of order -- and those need opposite responses.

  // Classifies a packet without changing any state.
  Verdict classify(const PacketHeader& h) const noexcept {
    if (!started_) return {Verdict::Kind::kFirst};
    if (h.sequence == expected_) return {Verdict::Kind::kInOrder};
    if (h.sequence < expected_) return {Verdict::Kind::kDuplicate};
    const std::uint64_t missing = h.sequence - expected_;
    return {Verdict::Kind::kGap, expected_, missing};
  }

  // Accepts a packet as processed, advancing the expectation past it.
  void accept(const PacketHeader& h) noexcept {
    started_ = true;
    expected_ = h.sequence + h.message_count;
    ++packets_;
  }

  // Gives up on messages that never arrived. Separate from accept() because
  // only the caller knows whether it has exhausted its patience.
  void declare_loss(std::uint64_t missing) noexcept {
    ++gaps_;
    missing_messages_ += missing;
    stale_ = true;
  }

  void skip_to(std::uint64_t sequence) noexcept {
    expected_ = sequence;
    started_ = true;
  }

  // Called once a retransmit has filled a gap, to clear the incomplete-book
  // state. Without a recovery channel this is never called, and the book stays
  // marked stale for the rest of the session -- which is the honest state to
  // be in after losing messages with no way to recover them.
  void mark_recovered() noexcept { stale_ = false; }

  // True once any gap has gone unrecovered. A book in this state may be
  // missing orders it will never learn about, and every quote derived from it
  // is suspect. Reporting this is the difference between a feed handler and a
  // program that parses packets: the failure mode of a silently-wrong book is
  // far worse than one that admits it does not know.
  bool stale() const noexcept { return stale_; }

  std::uint64_t expected() const noexcept { return expected_; }
  std::uint64_t packets() const noexcept { return packets_; }
  std::uint64_t gaps() const noexcept { return gaps_; }
  std::uint64_t duplicates() const noexcept { return duplicates_; }
  std::uint64_t missing_messages() const noexcept { return missing_messages_; }

 private:
  std::uint64_t expected_ = 0;
  std::uint64_t packets_ = 0;
  std::uint64_t gaps_ = 0;
  std::uint64_t duplicates_ = 0;
  std::uint64_t missing_messages_ = 0;
  bool started_ = false;
  bool stale_ = false;
};

}  // namespace lob::mold

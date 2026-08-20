#pragma once
//
// Bounded reorder buffer.
//
// UDP makes no ordering promise, and two separate things exploit that here.
//
// The obvious one is the network: a datagram that takes a different path can
// arrive after its successor. On a loopback multicast group that is rare, but
// a feed handler that treats every out-of-order packet as permanent loss will
// mark its book stale over nothing.
//
// The less obvious one is io_uring. Keeping 64 receives in flight means the
// kernel completes them in whatever order it finishes them, which need not be
// the order the datagrams arrived. Measured directly: 600,000 datagrams sent,
// 600,000 received, zero drops at every layer -- and 68 reported sequence
// gaps. Nothing was lost. The packets were simply handed back out of order,
// and a tracker that equates "ahead of expected" with "the ones between are
// gone" reported loss that had not happened.
//
// So packets that arrive early are held here briefly rather than acted on.
// If the ones they were waiting for turn up, everything is applied in
// sequence and no gap is reported. If the buffer fills or the wait exceeds a
// deadline, the missing messages are declared genuinely lost -- which is the
// point at which a book really is incomplete and should say so.
//
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "lob/ring_buffer.h"

namespace lob {

class ReorderBuffer {
 public:
  // 256 packets.
  //
  // 64 was the first guess and it was not enough. Against io_uring with SQPOLL
  // -- where a kernel thread drains the submission queue asynchronously and
  // completions bear no relation to arrival order -- the buffer sat pinned at
  // its 64-slot limit and still declared 5,099 false gaps, while rescuing
  // 326,376 packets that would otherwise have been reported as loss.
  //
  // Ordinary network reordering needs a fraction of this. The size is set by
  // the worst mechanism the engine has to tolerate, not the typical one.
  static constexpr std::size_t kCapacity = 256;

  struct Held {
    std::uint64_t sequence = 0;
    std::uint64_t rx_tsc = 0;
    std::uint64_t kernel_ns = 0;
    std::uint32_t len = 0;
    std::uint16_t count = 0;
    bool occupied = false;
    std::uint8_t data[2048];
  };

  ReorderBuffer() : slots_(kCapacity) {}

  bool full() const noexcept { return held_ == kCapacity; }
  std::size_t held() const noexcept { return held_; }
  std::uint64_t max_held() const noexcept { return max_held_; }
  std::uint64_t recovered() const noexcept { return recovered_; }

  // Stashes a packet that arrived ahead of its turn. Returns false when there
  // is no room, at which point the caller must give up on the missing packets.
  bool stash(std::uint64_t sequence, std::uint16_t count, const PacketSlot& slot) {
    if (held_ == kCapacity) return false;
    for (Held& h : slots_) {
      if (h.occupied) continue;
      h.sequence = sequence;
      h.count = count;
      h.rx_tsc = slot.rx_tsc;
      h.kernel_ns = slot.kernel_ns;
      h.len = std::min<std::uint32_t>(slot.len, sizeof h.data);
      std::memcpy(h.data, slot.data, h.len);
      h.occupied = true;
      ++held_;
      max_held_ = std::max(max_held_, static_cast<std::uint64_t>(held_));
      return true;
    }
    return false;
  }

  // Returns the held packet whose sequence is exactly `expected`, or nullptr.
  // The caller applies it and calls release() to free the slot.
  Held* take(std::uint64_t expected) noexcept {
    for (Held& h : slots_) {
      if (h.occupied && h.sequence == expected) return &h;
    }
    return nullptr;
  }

  void release(Held* h) noexcept {
    h->occupied = false;
    --held_;
    ++recovered_;
  }

  // The lowest sequence still waiting, used to decide how far to skip when
  // giving up on packets that are never going to arrive.
  bool lowest_sequence(std::uint64_t& out) const noexcept {
    bool found = false;
    for (const Held& h : slots_) {
      if (!h.occupied) continue;
      if (!found || h.sequence < out) {
        out = h.sequence;
        found = true;
      }
    }
    return found;
  }

  void clear() noexcept {
    for (Held& h : slots_) h.occupied = false;
    held_ = 0;
  }

 private:
  std::vector<Held> slots_;
  std::size_t held_ = 0;
  std::uint64_t max_held_ = 0;
  std::uint64_t recovered_ = 0;  // packets that arrived early and were rescued
};

}  // namespace lob

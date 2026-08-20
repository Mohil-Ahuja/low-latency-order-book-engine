#pragma once
//
// Single-producer / single-consumer bounded ring buffer.
//
// One network RX thread pushes; one book thread pops. That constraint is what
// makes the whole thing work without a single atomic read-modify-write on the
// hot path -- only plain loads and stores with acquire/release ordering.
//
// Two experiments are compiled in rather than reverted in git, so the "before"
// numbers can be reproduced at any commit:
//   LOB_RING_PADDED=0   put the two indices on one cache line (false sharing)
//   LOB_RING_SEQ_CST=1  upgrade every access to seq_cst
//
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

#include "lob/hugepage.h"

#ifndef LOB_RING_PADDED
#define LOB_RING_PADDED 1
#endif
#ifndef LOB_RING_SEQ_CST
#define LOB_RING_SEQ_CST 0
#endif

namespace lob {

inline constexpr std::size_t kCacheLine = 64;

#if LOB_RING_SEQ_CST
inline constexpr std::memory_order kAcq = std::memory_order_seq_cst;
inline constexpr std::memory_order kRel = std::memory_order_seq_cst;
inline constexpr std::memory_order kRlx = std::memory_order_seq_cst;
#else
inline constexpr std::memory_order kAcq = std::memory_order_acquire;
inline constexpr std::memory_order kRel = std::memory_order_release;
inline constexpr std::memory_order kRlx = std::memory_order_relaxed;
#endif

// One datagram plus the timestamps taken at the moment it was read. Carrying
// the timestamps through the queue is what lets the consumer attribute
// latency without ever calling back into the RX thread.
struct alignas(kCacheLine) PacketSlot {
  std::uint64_t rx_tsc;     // rdtscp immediately after recv returned
  std::uint64_t kernel_ns;  // SO_TIMESTAMPNS, when the NIC/kernel saw it
  std::uint64_t seq_hint;   // MoldUDP64 sequence, filled by the RX thread
  std::uint32_t len;
  std::uint8_t data[2048 - 32];
};
static_assert(sizeof(PacketSlot) % kCacheLine == 0);

// Capacity must be a power of two: the mask turns index wrapping into an AND
// instead of a division, and lets the indices free-run as monotonic counters
// so "empty" and "full" never alias.
template <std::size_t Capacity>
class SpscRing {
  static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                "Capacity must be a power of two");

 public:
  static constexpr std::size_t kMask = Capacity - 1;

  SpscRing() : slots_(std::make_unique<PacketSlot[]>(Capacity)) {
    // Ask for huge pages. At 2 KB per slot this array is megabytes, and every
    // slot touch is a TLB lookup; experiment 9 measures whether that matters.
    advise_huge(slots_.get(), Capacity * sizeof(PacketSlot));
  }

  // --- producer side (RX thread only) -------------------------------------

  // Returns false when full. The caller drops and counts rather than blocking:
  // a feed handler that stalls its reader to protect a slow consumer has
  // already lost, and a benchmark that hides the drop is lying.
  bool try_push(const void* payload, std::uint32_t len, std::uint64_t rx_tsc,
                std::uint64_t kernel_ns, std::uint64_t seq_hint) noexcept {
    const std::uint64_t head = head_.value.load(std::memory_order_relaxed);

    // Consult the cached tail first. It is only ever stale in the safe
    // direction (the consumer may have advanced further), so a hit here costs
    // nothing, and that is the common case: we touch the consumer's cache line
    // only when we believe we are full.
    if (head - cached_tail_ >= Capacity) [[unlikely]] {
      cached_tail_ = tail_.value.load(kAcq);
      if (head - cached_tail_ >= Capacity) return false;
    }

    PacketSlot& s = slots_[head & kMask];
    s.rx_tsc = rx_tsc;
    s.kernel_ns = kernel_ns;
    s.seq_hint = seq_hint;
    s.len = len;
    std::memcpy(s.data, payload, len);

    // Release: everything written above is visible before the consumer can
    // observe the new index.
    head_.value.store(head + 1, kRel);
    return true;
  }

  // --- consumer side (book thread only) -----------------------------------

  // Zero-copy view of the oldest unread slot, or nullptr when empty. The slot
  // stays valid until the matching pop().
  const PacketSlot* peek() noexcept {
    const std::uint64_t tail = tail_.value.load(std::memory_order_relaxed);
    if (tail == cached_head_) [[unlikely]] {
      cached_head_ = head_.value.load(kAcq);
      if (tail == cached_head_) return nullptr;
    }
    return &slots_[tail & kMask];
  }

  void pop() noexcept {
    tail_.value.store(tail_.value.load(std::memory_order_relaxed) + 1, kRel);
  }

  // Number of slots ready to read, as of the consumer's last observation.
  // Used by the book thread to amortize its own work across a burst.
  std::size_t readable() noexcept {
    const std::uint64_t tail = tail_.value.load(std::memory_order_relaxed);
    cached_head_ = head_.value.load(kAcq);
    return static_cast<std::size_t>(cached_head_ - tail);
  }

  // Observational depth, safe to call from any thread.
  //
  // Distinct from readable() above, which updates the consumer's private
  // cached_head_ and must therefore only ever be called by the consumer.
  // Calling that one from another thread to "just check the depth" would be a
  // genuine data race on a variable the whole design depends on being
  // single-owner.
  std::size_t size() const noexcept {
    const std::uint64_t head = head_.value.load(std::memory_order_acquire);
    const std::uint64_t tail = tail_.value.load(std::memory_order_acquire);
    return static_cast<std::size_t>(head - tail);
  }

  static constexpr std::size_t capacity() noexcept { return Capacity; }

 private:
  // The whole point: the producer writes head_ and the consumer writes tail_,
  // so if they share a cache line every push invalidates the consumer's copy
  // and vice versa. Padding turns a contended line into two private ones.
  // Setting LOB_RING_PADDED=0 removes the padding to measure the damage.
  template <typename T>
  struct Padded {
    std::atomic<T> value{0};
#if LOB_RING_PADDED
    char pad[kCacheLine - sizeof(std::atomic<T>)];
#endif
  };

  alignas(kCacheLine) Padded<std::uint64_t> head_;
  alignas(kCacheLine) Padded<std::uint64_t> tail_;

  // Each side's private cache of the other's index. Never shared.
  alignas(kCacheLine) std::uint64_t cached_tail_ = 0;  // producer's copy
  alignas(kCacheLine) std::uint64_t cached_head_ = 0;  // consumer's copy

  std::unique_ptr<PacketSlot[]> slots_;
};

}  // namespace lob

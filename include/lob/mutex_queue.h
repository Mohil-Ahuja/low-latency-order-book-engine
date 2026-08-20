#pragma once
//
// The naive handoff: a mutex, a condition variable, and a queue of heap-
// allocated buffers.
//
// This is the "before" for experiment 2, and it is written the way a competent
// engineer writes a producer/consumer queue when latency is not yet the
// concern -- because that is what makes the comparison worth anything. There
// is no deliberate pessimization here.
//
// Two costs are expected to show up, and neither is visible in the mean:
//
//   1. Every push allocates. The allocator's fast path is cheap; its slow path
//      is not, and it is taken unpredictably.
//   2. When the consumer sleeps on the condition variable, waking it requires
//      a futex syscall and a scheduler decision. That is tens of microseconds
//      when it goes badly, which lands squarely in the p99.9.
//
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <queue>
#include <vector>

#include "lob/ring_buffer.h"

namespace lob {

class MutexQueue {
 public:
  explicit MutexQueue(std::size_t capacity) : capacity_(capacity) {}

  // Mirrors SpscRing::try_push so the engine can be templated over either.
  bool try_push(const void* payload, std::uint32_t len, std::uint64_t rx_tsc,
                std::uint64_t kernel_ns, std::uint64_t seq_hint) {
    Entry e;
    // The allocation the lock-free version does not do.
    e.data.resize(len);
    std::memcpy(e.data.data(), payload, len);
    e.rx_tsc = rx_tsc;
    e.kernel_ns = kernel_ns;
    e.seq_hint = seq_hint;

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (queue_.size() >= capacity_) return false;
      queue_.push(std::move(e));
    }
    // Notifying outside the lock avoids handing the woken consumer a mutex it
    // immediately blocks on.
    cv_.notify_one();
    return true;
  }

  // Blocking pop. `stop` lets the consumer be woken for shutdown rather than
  // waiting forever on a producer that has already finished.
  bool pop(PacketSlot& out, const std::atomic<bool>& stop) {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [&] { return !queue_.empty() || stop.load(std::memory_order_relaxed); });
    if (queue_.empty()) return false;

    Entry e = std::move(queue_.front());
    queue_.pop();
    lock.unlock();

    out.rx_tsc = e.rx_tsc;
    out.kernel_ns = e.kernel_ns;
    out.seq_hint = e.seq_hint;
    out.len = static_cast<std::uint32_t>(e.data.size());
    std::memcpy(out.data, e.data.data(),
                std::min(e.data.size(), sizeof out.data));
    return true;
  }

  void wake_all() { cv_.notify_all(); }

  std::size_t size() {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
  }

 private:
  struct Entry {
    std::vector<std::uint8_t> data;
    std::uint64_t rx_tsc = 0;
    std::uint64_t kernel_ns = 0;
    std::uint64_t seq_hint = 0;
  };

  std::mutex mutex_;
  std::condition_variable cv_;
  std::queue<Entry> queue_;
  std::size_t capacity_;
};

}  // namespace lob

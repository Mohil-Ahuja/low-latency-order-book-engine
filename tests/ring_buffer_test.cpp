//
// Correctness of the SPSC ring, including under real concurrency.
//
// The threaded test is the one that matters: single-threaded exercise cannot
// observe a missing release barrier, and this file is expected to be run under
// ThreadSanitizer (cmake --preset tsan) where a wrong memory order is reported
// as a data race rather than silently working on x86's strong model.
//
#include <gtest/gtest.h>

#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

#include "lob/ring_buffer.h"

TEST(SpscRing, EmptyInitially) {
  lob::SpscRing<8> ring;
  EXPECT_EQ(ring.peek(), nullptr);
}

TEST(SpscRing, PushPopPreservesPayload) {
  lob::SpscRing<8> ring;
  const char payload[] = "hello world";
  ASSERT_TRUE(ring.try_push(payload, sizeof payload, 111, 222, 333));

  const auto* slot = ring.peek();
  ASSERT_NE(slot, nullptr);
  EXPECT_EQ(slot->rx_tsc, 111u);
  EXPECT_EQ(slot->kernel_ns, 222u);
  EXPECT_EQ(slot->seq_hint, 333u);
  EXPECT_EQ(slot->len, sizeof payload);
  EXPECT_STREQ(reinterpret_cast<const char*>(slot->data), payload);

  ring.pop();
  EXPECT_EQ(ring.peek(), nullptr);
}

TEST(SpscRing, RejectsPushWhenFull) {
  lob::SpscRing<4> ring;
  const char b[] = "x";
  for (int i = 0; i < 4; ++i) EXPECT_TRUE(ring.try_push(b, sizeof b, 0, 0, 0));
  // Full means full: the producer must be told, not silently overwrite an
  // unread slot. Dropping is a policy the consumer reports, not an accident.
  EXPECT_FALSE(ring.try_push(b, sizeof b, 0, 0, 0));

  ring.pop();
  EXPECT_TRUE(ring.try_push(b, sizeof b, 0, 0, 0));
}

TEST(SpscRing, IndicesWrapCorrectly) {
  lob::SpscRing<4> ring;
  const char b[] = "y";
  // Many more iterations than the capacity, to drive the free-running indices
  // well past a wrap of the mask.
  for (int i = 0; i < 1000; ++i) {
    ASSERT_TRUE(ring.try_push(b, sizeof b, static_cast<std::uint64_t>(i), 0, 0));
    const auto* s = ring.peek();
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->rx_tsc, static_cast<std::uint64_t>(i));
    ring.pop();
  }
}

TEST(SpscRing, ConcurrentProducerConsumerLosesNothingAndReordersNothing) {
  constexpr int kCount = 200'000;
  lob::SpscRing<1024> ring;
  std::atomic<bool> producer_done{false};

  std::thread producer([&] {
    for (int i = 0; i < kCount; ++i) {
      std::uint32_t payload = static_cast<std::uint32_t>(i);
      while (!ring.try_push(&payload, sizeof payload,
                            static_cast<std::uint64_t>(i), 0, 0)) {
        // Spin rather than sleep: this mirrors how the RX thread behaves and
        // keeps the test sensitive to ordering bugs.
      }
    }
    producer_done.store(true, std::memory_order_release);
  });

  int received = 0;
  while (received < kCount) {
    const auto* slot = ring.peek();
    if (!slot) {
      if (producer_done.load(std::memory_order_acquire) && !ring.peek()) {
        if (received < kCount) continue;
        break;
      }
      continue;
    }
    std::uint32_t value = 0;
    std::memcpy(&value, slot->data, sizeof value);
    // Strict FIFO: SPSC gives total order, so any gap or transposition is a bug.
    ASSERT_EQ(value, static_cast<std::uint32_t>(received));
    ASSERT_EQ(slot->rx_tsc, static_cast<std::uint64_t>(received));
    ring.pop();
    ++received;
  }

  producer.join();
  EXPECT_EQ(received, kCount);
}

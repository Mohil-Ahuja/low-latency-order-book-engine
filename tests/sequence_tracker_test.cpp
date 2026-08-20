//
// Sequence continuity across datagrams.
//
// These tests exist because the first implementation was wrong in a way that
// only showed up end to end: on detecting a gap it recorded the loss but never
// advanced its expectation past it, so every subsequent packet looked like a
// fresh gap. Forty-three genuinely dropped datagrams were reported as 24,022
// gaps and eleven billion missing messages.
//
// The arithmetic is simple enough that it looked obviously correct while being
// obviously wrong, which is exactly the kind of code that needs tests.
//
#include <gtest/gtest.h>

#include "lob/moldudp64.h"

namespace {

using lob::mold::PacketHeader;
using lob::mold::SequenceTracker;
using Kind = SequenceTracker::Verdict::Kind;

PacketHeader packet(std::uint64_t sequence, std::uint16_t count) {
  PacketHeader h{};
  h.sequence = sequence;
  h.message_count = count;
  return h;
}

}  // namespace

TEST(SequenceTracker, FirstPacketAdoptsItsSequence) {
  // A receiver that joins mid-session must not report everything before it as
  // lost. The first packet seen defines the starting point.
  SequenceTracker t;
  const auto v = t.observe(packet(5000, 10));
  EXPECT_EQ(v.kind, Kind::kFirst);
  EXPECT_EQ(t.expected(), 5010u);
  EXPECT_EQ(t.gaps(), 0u);
  EXPECT_FALSE(t.stale());
}

TEST(SequenceTracker, ContiguousStreamHasNoGaps) {
  SequenceTracker t;
  std::uint64_t seq = 1;
  for (int i = 0; i < 1000; ++i) {
    const auto v = t.observe(packet(seq, 40));
    EXPECT_EQ(v.kind, i == 0 ? Kind::kFirst : Kind::kInOrder);
    seq += 40;
  }
  EXPECT_EQ(t.gaps(), 0u);
  EXPECT_EQ(t.missing_messages(), 0u);
  EXPECT_EQ(t.packets(), 1000u);
  EXPECT_FALSE(t.stale());
}

TEST(SequenceTracker, SingleGapIsCountedOnceAndThenResynchronizes) {
  // The regression this file exists for. One dropped datagram must produce
  // exactly one gap, and the packets after it must be in-order again.
  SequenceTracker t;
  t.observe(packet(1, 40));    // 1..40
  t.observe(packet(41, 40));   // 41..80
  // 81..120 is lost.
  const auto v = t.observe(packet(121, 40));
  EXPECT_EQ(v.kind, Kind::kGap);
  EXPECT_EQ(v.missing_count, 40u);

  EXPECT_EQ(t.gaps(), 1u);
  EXPECT_EQ(t.missing_messages(), 40u);
  EXPECT_TRUE(t.stale());

  // Everything after the gap is normal traffic again.
  for (std::uint64_t seq = 161; seq < 161 + 40 * 100; seq += 40) {
    EXPECT_EQ(t.observe(packet(seq, 40)).kind, Kind::kInOrder);
  }
  EXPECT_EQ(t.gaps(), 1u) << "a single loss must not be re-reported forever";
  EXPECT_EQ(t.missing_messages(), 40u);
}

TEST(SequenceTracker, ManyScatteredLossesAreCountedIndividually) {
  SequenceTracker t;
  std::uint64_t seq = 1;
  t.observe(packet(seq, 40));
  seq += 40;

  constexpr int kPackets = 1000;
  constexpr int kDropEvery = 25;
  int dropped = 0;
  for (int i = 1; i < kPackets; ++i) {
    if (i % kDropEvery == 0) {
      seq += 40;  // this datagram never arrives
      ++dropped;
      continue;
    }
    t.observe(packet(seq, 40));
    seq += 40;
  }

  EXPECT_EQ(t.gaps(), static_cast<std::uint64_t>(dropped));
  EXPECT_EQ(t.missing_messages(), static_cast<std::uint64_t>(dropped) * 40);
}

TEST(SequenceTracker, DuplicatesAreDroppedNotCountedAsGaps) {
  // Exchanges commonly publish the same feed on two lines so a receiver can
  // arbitrate. Seeing every message twice is normal, not a fault.
  SequenceTracker t;
  t.observe(packet(1, 40));
  t.observe(packet(41, 40));

  const auto v = t.observe(packet(41, 40));  // the B-line copy
  EXPECT_EQ(v.kind, Kind::kDuplicate);
  EXPECT_EQ(t.duplicates(), 1u);
  EXPECT_EQ(t.gaps(), 0u);
  EXPECT_FALSE(t.stale());
  EXPECT_EQ(t.expected(), 81u) << "a duplicate must not advance the expectation";
}

TEST(SequenceTracker, StaleClearsOnlyOnExplicitRecovery) {
  SequenceTracker t;
  t.observe(packet(1, 40));
  t.observe(packet(201, 40));  // gap
  ASSERT_TRUE(t.stale());

  // Ordinary traffic does not clear it: the missing messages are still missing,
  // and the book still does not contain them.
  t.observe(packet(241, 40));
  EXPECT_TRUE(t.stale());

  t.mark_recovered();
  EXPECT_FALSE(t.stale());
}

TEST(SequenceTracker, HeartbeatsDoNotAdvanceOrBreakTheStream) {
  // A zero-count datagram carries no messages but still proves the line is
  // alive; it must neither advance the expectation nor look like a gap.
  SequenceTracker t;
  t.observe(packet(1, 40));
  const auto v = t.observe(packet(41, 0));
  EXPECT_EQ(v.kind, Kind::kInOrder);
  EXPECT_EQ(t.expected(), 41u);
  EXPECT_EQ(t.gaps(), 0u);
  EXPECT_EQ(t.observe(packet(41, 40)).kind, Kind::kInOrder);
}

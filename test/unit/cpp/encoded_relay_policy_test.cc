// Tests for relay_policy::ShouldWaitForKeyFrame(), the frame-forwarding
// decision of the encoded relay. The bitstream rationale that makes a stream
// switch need a key frame is documented in encoded_relay_policy.h.

#include "common/cpp/include/encoded_relay_policy.h"

#include <gtest/gtest.h>

namespace flutter_webrtc_plugin {
namespace relay_policy {
namespace {

constexpr int kWidth = 1920;
constexpr int kHeight = 1080;

TEST(ShouldWaitForKeyFrame, firstFrameDoesNotWait) {
  EXPECT_FALSE(ShouldWaitForKeyFrame(
      /*dropping=*/false, /*is_key_frame=*/false, /*width=*/0, /*height=*/0,
      kWidth, kHeight));
}

TEST(ShouldWaitForKeyFrame, sameResolutionDoesNotWait) {
  EXPECT_FALSE(ShouldWaitForKeyFrame(
      /*dropping=*/false, /*is_key_frame=*/false, /*width=*/kWidth,
      /*height=*/kHeight, kWidth, kHeight));
}

TEST(ShouldWaitForKeyFrame, resolutionChangeStartsDroppingWithThatFrame) {
  // The sender changed its output resolution: the frame that was just seen is
  // already from the new stream, so dropping starts with it.
  EXPECT_TRUE(ShouldWaitForKeyFrame(
      /*dropping=*/false, /*is_key_frame=*/false, /*width=*/1280,
      /*height=*/720, kWidth, kHeight));
}

TEST(ShouldWaitForKeyFrame, deltaFrameWithoutResolutionContinuesTheWait) {
  EXPECT_TRUE(ShouldWaitForKeyFrame(
      /*dropping=*/true, /*is_key_frame=*/false, /*width=*/0, /*height=*/0,
      kWidth, kHeight));
}

TEST(ShouldWaitForKeyFrame, deltaFrameWithoutResolutionIsRelayedOutsideAWait) {
  // No known mismatch: relayed with the last size; an H.264 delta has none.
  EXPECT_FALSE(ShouldWaitForKeyFrame(
      /*dropping=*/false, /*is_key_frame=*/false, /*width=*/0, /*height=*/0,
      kWidth, kHeight));
}

TEST(ShouldWaitForKeyFrame, keyFrameAlwaysEndsTheWait) {
  EXPECT_FALSE(ShouldWaitForKeyFrame(
      /*dropping=*/true, /*is_key_frame=*/true, /*width=*/0, /*height=*/0,
      kWidth, kHeight));
  EXPECT_FALSE(ShouldWaitForKeyFrame(
      /*dropping=*/true, /*is_key_frame=*/true, /*width=*/1280, /*height=*/720,
      kWidth, kHeight));
}

TEST(ShouldWaitForKeyFrame, firstFrameWithNoKnownResolutionIsRelayed) {
  // The very first frame may arrive without a readable resolution; it still has
  // to reach the peer, otherwise nothing is relayed at all.
  EXPECT_FALSE(ShouldWaitForKeyFrame(
      /*dropping=*/false, /*is_key_frame=*/true, /*width=*/0, /*height=*/0,
      /*known_width=*/0, /*known_height=*/0));
}

TEST(FrameIntervalTicks, zeroDeltaIsOneMillisecond) {
  EXPECT_EQ(FrameIntervalTicks(12345, 12345), 90u);
  EXPECT_EQ(RtpTicksToMicros(90), 1000);
}

TEST(FrameIntervalTicks, smallDeltasAreClampedToOneMillisecond) {
  EXPECT_EQ(FrameIntervalTicks(0, 1), 90u);
  EXPECT_EQ(FrameIntervalTicks(0, 44), 90u);
}

TEST(FrameIntervalTicks, keepsSixtyFpsDelta) {
  EXPECT_EQ(FrameIntervalTicks(0, 1500), 1500u);
  EXPECT_EQ(RtpTicksToMicros(1500), 16667);
}

TEST(FrameIntervalTicks, largeDeltasAreClampedToOneSecond) {
  EXPECT_EQ(FrameIntervalTicks(0, 900000), 90000u);
  EXPECT_EQ(RtpTicksToMicros(90000), 1000000);
}

TEST(FrameIntervalTicks, wrapsAroundAtThirtyTwoBits) {
  constexpr uint32_t kPrevious = 0xFFFFFF00u;
  constexpr uint32_t kNext = kPrevious + 3000u;
  EXPECT_EQ(FrameIntervalTicks(kPrevious, kNext), 3000u);
  EXPECT_EQ(RtpTicksToMicros(3000), 33333);
}

TEST(FrameIntervalTicks, backwardDeltaRebases) {
  EXPECT_EQ(FrameIntervalTicks(3000, 1500), 0u);
  EXPECT_EQ(FrameIntervalTicks(0, 0xFFFFFFFFu), 0u);
}

TEST(RtpPacing, sustainedSixtyFpsMatchesInputTimeline) {
  uint32_t rtp = 0;
  uint64_t total_ticks = 0;
  constexpr int kFrameIntervals = 600;
  for (int i = 0; i < kFrameIntervals; ++i) {
    const uint32_t next = rtp + 1500;
    total_ticks += FrameIntervalTicks(rtp, next);
    rtp = next;
  }
  // 600 intervals at 60 fps span exactly 10 seconds, with no per-frame
  // rounding drift.
  EXPECT_EQ(total_ticks, 900000u);
  EXPECT_EQ(RtpTicksToMicros(total_ticks), 10000000);
}

TEST(PacedFrameIntervalTicks, zeroIntervalReturnsZero) {
  EXPECT_EQ(PacedFrameIntervalTicks(0, 0), 0u);
  EXPECT_EQ(PacedFrameIntervalTicks(0, 2), 0u);
  EXPECT_EQ(PacedFrameIntervalTicks(0, 5), 0u);
  EXPECT_EQ(PacedFrameIntervalTicks(0, 20), 0u);
}

TEST(PacedFrameIntervalTicks, shallowQueueLeavesIntervalUnchanged) {
  EXPECT_EQ(PacedFrameIntervalTicks(1500, 0), 1500u);
  EXPECT_EQ(PacedFrameIntervalTicks(1500, 1), 1500u);
  EXPECT_EQ(PacedFrameIntervalTicks(1500, 2), 1500u);
  EXPECT_EQ(PacedFrameIntervalTicks(90, 2), 90u);
}

TEST(PacedFrameIntervalTicks, scalesDownByQueueDepthTier) {
  // Tier 3..6: 85%.
  EXPECT_EQ(PacedFrameIntervalTicks(1500, 3), 1275u);
  EXPECT_EQ(PacedFrameIntervalTicks(3000, 6), 2550u);

  // Tier 7..15: 70%.
  EXPECT_EQ(PacedFrameIntervalTicks(1500, 7), 1050u);
  EXPECT_EQ(PacedFrameIntervalTicks(3000, 15), 2100u);

  // Tier >15: 50%.
  EXPECT_EQ(PacedFrameIntervalTicks(1500, 16), 750u);
  EXPECT_EQ(PacedFrameIntervalTicks(3000, 30), 1500u);
}

TEST(PacedFrameIntervalTicks, clampsScaledIntervalToOneMillisecond) {
  EXPECT_EQ(PacedFrameIntervalTicks(90, 3), 90u);
  EXPECT_EQ(PacedFrameIntervalTicks(90, 10), 90u);
  EXPECT_EQ(PacedFrameIntervalTicks(90, 20), 90u);
  EXPECT_EQ(PacedFrameIntervalTicks(100, 3), 90u);
  EXPECT_EQ(PacedFrameIntervalTicks(120, 10), 90u);
  EXPECT_EQ(PacedFrameIntervalTicks(150, 20), 90u);
}

TEST(ShouldOverflowVideoQueue, emptyQueueNeverOverflows) {
  // A single huge key frame is still forwarded; the next frame drops it.
  EXPECT_FALSE(ShouldOverflowVideoQueue(0, 0, 2000, 120, 1000));
  EXPECT_FALSE(ShouldOverflowVideoQueue(0, 0, 0, 120, 1000));
}

TEST(ShouldOverflowVideoQueue, frameCountCapOverflows) {
  EXPECT_FALSE(ShouldOverflowVideoQueue(119, 100, 10, 120, 1000));
  EXPECT_TRUE(ShouldOverflowVideoQueue(120, 100, 10, 120, 1000));
}

TEST(ShouldOverflowVideoQueue, byteCapOverflows) {
  EXPECT_FALSE(ShouldOverflowVideoQueue(1, 900, 100, 120, 1000));
  EXPECT_TRUE(ShouldOverflowVideoQueue(1, 901, 100, 120, 1000));
  EXPECT_TRUE(ShouldOverflowVideoQueue(1, 1, 1001, 120, 1000));
}

}  // namespace
}  // namespace relay_policy
}  // namespace flutter_webrtc_plugin

#include <limits>

#include "source/common/common/utility.h"
#include "source/common/http/http2/protocol_constraints.h"

#include "test/common/memory/memory_test_utility.h"
#include "test/common/stats/stat_test_utility.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::Envoy::StatusHelpers::HasStatusMessage;
using ::Envoy::StatusHelpers::IsOk;
using testing::HasSubstr;
using ::testing::Not;

namespace Envoy {
namespace Http {
namespace Http2 {

class ProtocolConstraintsTest : public ::testing::Test {
protected:
  Http::Http2::CodecStats& http2CodecStats() {
    return Http::Http2::CodecStats::atomicGet(http2_codec_stats_, *stats_store_.rootScope());
  }

  Stats::TestUtil::TestStore stats_store_;
  Http::Http2::CodecStats::AtomicPtr http2_codec_stats_;
  envoy::config::core::v3::Http2ProtocolOptions options_;
};

TEST_F(ProtocolConstraintsTest, DefaultStatusOk) {
  ProtocolConstraints constraints(http2CodecStats(), options_, true);
  EXPECT_OK(constraints.status());
}

TEST_F(ProtocolConstraintsTest, OutboundControlFrameFlood) {
  options_.mutable_max_outbound_frames()->set_value(20);
  options_.mutable_max_outbound_control_frames()->set_value(2);
  ProtocolConstraints constraints(http2CodecStats(), options_, true);
  constraints.incrementOutboundFrameCount(true);
  constraints.incrementOutboundFrameCount(true);
  EXPECT_OK(constraints.checkOutboundFrameLimits());
  constraints.incrementOutboundFrameCount(true);
  EXPECT_THAT(constraints.checkOutboundFrameLimits(),
              HasStatusMessage("Too many control frames in the outbound queue."));
  EXPECT_TRUE(isBufferFloodError(constraints.status()));
  EXPECT_EQ(1, stats_store_.counter("http2.outbound_control_flood").value());
  EXPECT_EQ(3,
            stats_store_
                .gauge("http2.outbound_control_frames_active", Stats::Gauge::ImportMode::Accumulate)
                .value());
}

TEST_F(ProtocolConstraintsTest, OutboundFrameFlood) {
  options_.mutable_max_outbound_frames()->set_value(5);
  options_.mutable_max_outbound_control_frames()->set_value(2);
  ProtocolConstraints constraints(http2CodecStats(), options_, true);
  constraints.incrementOutboundFrameCount(false);
  constraints.incrementOutboundFrameCount(false);
  constraints.incrementOutboundFrameCount(false);
  EXPECT_OK(constraints.checkOutboundFrameLimits());
  constraints.incrementOutboundFrameCount(false);
  constraints.incrementOutboundFrameCount(false);
  constraints.incrementOutboundFrameCount(false);
  EXPECT_THAT(constraints.checkOutboundFrameLimits(),
              HasStatusMessage("Too many frames in the outbound queue."));
  EXPECT_TRUE(isBufferFloodError(constraints.status()));
  EXPECT_EQ(1, stats_store_.counter("http2.outbound_flood").value());
  EXPECT_EQ(6,
            stats_store_.gauge("http2.outbound_frames_active", Stats::Gauge::ImportMode::Accumulate)
                .value());
}

// Verify that the `status()` method reflects the first violation and is not modified by subsequent
// violations of outbound flood limits
TEST_F(ProtocolConstraintsTest, OutboundFrameFloodStatusIsIdempotent) {
  options_.mutable_max_outbound_frames()->set_value(5);
  options_.mutable_max_outbound_control_frames()->set_value(2);
  ProtocolConstraints constraints(http2CodecStats(), options_, true);
  // First trigger control frame flood
  constraints.incrementOutboundFrameCount(true);
  constraints.incrementOutboundFrameCount(true);
  constraints.incrementOutboundFrameCount(true);
  EXPECT_TRUE(isBufferFloodError(constraints.checkOutboundFrameLimits()));
  EXPECT_EQ("Too many control frames in the outbound queue.", constraints.status().message());
  // Then trigger flood check for all frame types
  constraints.incrementOutboundFrameCount(false);
  constraints.incrementOutboundFrameCount(false);
  constraints.incrementOutboundFrameCount(false);
  // The status should still reflect the first violation.
  EXPECT_THAT(constraints.checkOutboundFrameLimits(),
              HasStatusMessage("Too many control frames in the outbound queue."));
  EXPECT_TRUE(isBufferFloodError(constraints.status()));
  EXPECT_EQ(1, stats_store_.counter("http2.outbound_control_flood").value());
  EXPECT_EQ(0, stats_store_.counter("http2.outbound_flood").value());
}

TEST_F(ProtocolConstraintsTest, InboundZeroLenData) {
  options_.mutable_max_consecutive_inbound_frames_with_empty_payload()->set_value(2);
  ProtocolConstraints constraints(http2CodecStats(), options_, true);
  const uint8_t type = NGHTTP2_DATA;
  const bool end_stream = false;
  const bool is_empty = true;
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  EXPECT_TRUE(isInboundFramesWithEmptyPayloadError(
      constraints.trackInboundFrame(type, end_stream, is_empty)));
  EXPECT_TRUE(isInboundFramesWithEmptyPayloadError(constraints.status()));
  EXPECT_EQ(1, stats_store_.counter("http2.inbound_empty_frames_flood").value());
}

// Verify that the `status()` method reflects the first violation and is not modified by subsequent
// violations of outbound or inbound flood limits
TEST_F(ProtocolConstraintsTest, OutboundAndInboundFrameFloodStatusIsIdempotent) {
  options_.mutable_max_outbound_frames()->set_value(5);
  options_.mutable_max_outbound_control_frames()->set_value(2);
  options_.mutable_max_consecutive_inbound_frames_with_empty_payload()->set_value(2);
  ProtocolConstraints constraints(http2CodecStats(), options_, true);
  // First trigger inbound frame flood
  const uint8_t type = NGHTTP2_DATA;
  const bool end_stream = false;
  const bool is_empty = true;
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  EXPECT_TRUE(isInboundFramesWithEmptyPayloadError(
      constraints.trackInboundFrame(type, end_stream, is_empty)));

  // Then trigger outbound control flood
  constraints.incrementOutboundFrameCount(true);
  constraints.incrementOutboundFrameCount(true);
  constraints.incrementOutboundFrameCount(true);
  EXPECT_TRUE(isInboundFramesWithEmptyPayloadError(constraints.checkOutboundFrameLimits()));
  EXPECT_EQ(1, stats_store_.counter("http2.inbound_empty_frames_flood").value());
  EXPECT_EQ(0, stats_store_.counter("http2.outbound_control_flood").value());
}

TEST_F(ProtocolConstraintsTest, InboundZeroLenDataWithPadding) {
  options_.mutable_max_consecutive_inbound_frames_with_empty_payload()->set_value(2);
  ProtocolConstraints constraints(http2CodecStats(), options_, true);
  const uint8_t type = NGHTTP2_DATA;
  const bool end_stream = false;
  const bool is_empty = true;
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  EXPECT_TRUE(isInboundFramesWithEmptyPayloadError(
      constraints.trackInboundFrame(type, end_stream, is_empty)));
  EXPECT_TRUE(isInboundFramesWithEmptyPayloadError(constraints.status()));
  EXPECT_EQ(1, stats_store_.counter("http2.inbound_empty_frames_flood").value());
}

TEST_F(ProtocolConstraintsTest, InboundZeroLenDataEndStreamResetCounter) {
  options_.mutable_max_consecutive_inbound_frames_with_empty_payload()->set_value(2);
  ProtocolConstraints constraints(http2CodecStats(), options_, true);
  const uint8_t type = NGHTTP2_DATA;
  const bool is_empty = true;
  bool end_stream = false;
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  end_stream = true;
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  end_stream = false;
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  EXPECT_TRUE(isInboundFramesWithEmptyPayloadError(
      constraints.trackInboundFrame(type, end_stream, is_empty)));
  EXPECT_TRUE(isInboundFramesWithEmptyPayloadError(constraints.status()));
  EXPECT_EQ(1, stats_store_.counter("http2.inbound_empty_frames_flood").value());
}

TEST_F(ProtocolConstraintsTest, Priority) {
  options_.mutable_max_inbound_priority_frames_per_stream()->set_value(2);
  ProtocolConstraints constraints(http2CodecStats(), options_, true);
  // Create one stream
  constraints.incrementOpenedStreamCount();

  const uint8_t type = NGHTTP2_PRIORITY;
  const bool end_stream = false;
  const bool is_empty = false;
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  EXPECT_TRUE(isBufferFloodError(constraints.trackInboundFrame(type, end_stream, is_empty)));
  EXPECT_TRUE(isBufferFloodError(constraints.status()));
  EXPECT_EQ("Too many PRIORITY frames", constraints.status().message());
  EXPECT_EQ(1, stats_store_.counter("http2.inbound_priority_frames_flood").value());
}

TEST_F(ProtocolConstraintsTest, WindowUpdate) {
  options_.mutable_max_inbound_window_update_frames_per_data_frame_sent()->set_value(2);
  ProtocolConstraints constraints(http2CodecStats(), options_, true);
  // Create one stream
  constraints.incrementOpenedStreamCount();
  // Send 2 DATA frames
  constraints.incrementOutboundDataFrameCount();
  constraints.incrementOutboundDataFrameCount();

  // Per the `5 + 2 * (opened_streams_ +
  // max_inbound_window_update_frames_per_data_frame_sent_ * outbound_data_frames_`
  // formula 5 + 2 * (1 + 2 * 2) = 15 WINDOW_UPDATE frames should NOT fail constraint
  // check, but 16th should.
  const uint8_t type = NGHTTP2_WINDOW_UPDATE;
  const bool end_stream = false;
  const bool is_empty = false;
  for (uint32_t i = 0; i < 15; ++i) {
    EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  }
  EXPECT_TRUE(isBufferFloodError(constraints.trackInboundFrame(type, end_stream, is_empty)));
  EXPECT_TRUE(isBufferFloodError(constraints.status()));
  EXPECT_EQ("Too many WINDOW_UPDATE frames", constraints.status().message());
  EXPECT_EQ(1, stats_store_.counter("http2.inbound_window_update_frames_flood").value());
}

TEST_F(ProtocolConstraintsTest, WindowUpdateActiveStreamsDecrement) {
  options_.mutable_max_inbound_window_update_frames_per_data_frame_sent()->set_value(0);
  ProtocolConstraints constraints(http2CodecStats(), options_, true);
  // Create two streams
  constraints.incrementOpenedStreamCount();
  constraints.incrementOpenedStreamCount();

  // Formula: 5 + 2 * (active_streams + 0) = 5 + 2 * 2 = 9
  const uint8_t type = OGHTTP2_WINDOW_UPDATE_FRAME_TYPE;
  const bool end_stream = false;
  const bool is_empty = false;
  for (uint32_t i = 0; i < 9; ++i) {
    EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  }
  EXPECT_OK(constraints.status());

  // Close one stream. active_streams becomes 1.
  // inbound_window_update_frames should be decremented by 2: 9 - 2 = 7.
  // New limit: 5 + 2 * (1 + 0) = 7.
  constraints.decrementActiveStreamCount();
  EXPECT_OK(constraints.status());

  // One more WINDOW_UPDATE should fail. 7 + 1 = 8 > 7.
  EXPECT_TRUE(isBufferFloodError(constraints.trackInboundFrame(type, end_stream, is_empty)));
  EXPECT_TRUE(isBufferFloodError(constraints.status()));
}

TEST_F(ProtocolConstraintsTest, WindowUpdateOpenedStreamsNoDecrement) {
  options_.mutable_max_inbound_window_update_frames_per_data_frame_sent()->set_value(0);
  ProtocolConstraints constraints(http2CodecStats(), options_, false);
  // Create two streams
  constraints.incrementOpenedStreamCount();
  constraints.incrementOpenedStreamCount();

  // Formula: 5 + 2 * (opened_streams + 0) = 5 + 2 * 2 = 9
  const uint8_t type = OGHTTP2_WINDOW_UPDATE_FRAME_TYPE;
  const bool end_stream = false;
  const bool is_empty = false;
  for (uint32_t i = 0; i < 9; ++i) {
    EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  }
  EXPECT_OK(constraints.status());

  // Close one stream. active_streams becomes 1.
  // inbound_window_update_frames should NOT be decremented.
  // Limit still uses opened_streams (2): 5 + 2 * (2 + 0) = 9.
  constraints.decrementActiveStreamCount();
  EXPECT_OK(constraints.status());

  // One more WINDOW_UPDATE should fail. 9 + 1 = 10 > 9.
  EXPECT_TRUE(isBufferFloodError(constraints.trackInboundFrame(type, end_stream, is_empty)));
  EXPECT_TRUE(isBufferFloodError(constraints.status()));
}

TEST_F(ProtocolConstraintsTest, PriorityActiveStreamsDecrement) {
  options_.mutable_max_inbound_priority_frames_per_stream()->set_value(10);
  ProtocolConstraints constraints(http2CodecStats(), options_, true);
  // Create two streams
  constraints.incrementOpenedStreamCount();
  constraints.incrementOpenedStreamCount();

  // Formula: max * (1 + active_streams) = 10 * (1 + 2) = 30
  const uint8_t type = OGHTTP2_PRIORITY_FRAME_TYPE;
  const bool end_stream = false;
  const bool is_empty = false;
  for (uint32_t i = 0; i < 30; ++i) {
    EXPECT_OK(constraints.trackInboundFrame(type, end_stream, is_empty));
  }
  EXPECT_OK(constraints.status());

  // Close one stream. active_streams becomes 1.
  // inbound_priority_frames should be decremented by max (10): 30 - 10 = 20.
  // New limit: 10 * (1 + 1) = 20.
  constraints.decrementActiveStreamCount();
  EXPECT_OK(constraints.status());

  // One more PRIORITY frame should fail. 20 + 1 = 21 > 20.
  EXPECT_TRUE(isBufferFloodError(constraints.trackInboundFrame(type, end_stream, is_empty)));
  EXPECT_TRUE(isBufferFloodError(constraints.status()));
}

TEST_F(ProtocolConstraintsTest, DumpsStateWithoutAllocatingMemory) {
  std::array<char, 1024> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};
  ProtocolConstraints constraints(http2CodecStats(), options_, true);

  Memory::TestUtil::MemoryTest memory_test;
  constraints.dumpState(ostream, 0);
  EXPECT_MEMORY_EQ(memory_test.consumedBytes(), 0);
  EXPECT_THAT(ostream.contents(), HasSubstr("ProtocolConstraints "));
  EXPECT_THAT(
      ostream.contents(),
      HasSubstr(
          " outbound_frames_: 0, max_outbound_frames_: 0, outbound_control_frames_: 0, "
          "max_outbound_control_frames_: 0, consecutive_inbound_frames_with_empty_payload_: 0, "
          "max_consecutive_inbound_frames_with_empty_payload_: 0, opened_streams_: 0, "
          "active_streams_: 0, inbound_priority_frames_: 0, "
          "max_inbound_priority_frames_per_stream_: "
          "0, inbound_window_update_frames_: 0, outbound_data_frames_: 0, "
          "max_inbound_window_update_frames_per_data_frame_sent_: 0, glitch_score_: 0, "
          "glitch_threshold_: 0, glitch_drain_score_: 0, glitch_drain_sent_: 0, "
          "header_block_continuation_frames_: 0, header_block_length_: 0"));
}

TEST_F(ProtocolConstraintsTest, GlitchScoreDisabledByDefault) {
  ProtocolConstraints constraints(http2CodecStats(), options_, true);
  EXPECT_FALSE(constraints.glitchScoreEnabled());
  ProtocolConstraints with_threshold(http2CodecStats(), options_, true, 1);
  EXPECT_TRUE(with_threshold.glitchScoreEnabled());
}

// The connection drains once at (3 * threshold + 1) / 4 and closes once at the threshold.
TEST_F(ProtocolConstraintsTest, GlitchScoreDrainsThenCloses) {
  ProtocolConstraints constraints(http2CodecStats(), options_, true, 4);
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, constraints.trackGlitch(1));
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, constraints.trackGlitch(1));
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Drain, constraints.trackGlitch(1));
  EXPECT_EQ(0, stats_store_.counter("http2.glitch_flood").value());
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Close, constraints.trackGlitch(1));
  EXPECT_EQ(1, stats_store_.counter("http2.glitch_flood").value());
  // The connection is already closing, so later glitches do nothing.
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, constraints.trackGlitch(1));
  EXPECT_EQ(1, stats_store_.counter("http2.glitch_flood").value());
  // The glitch score does not touch the flood status.
  EXPECT_OK(constraints.status());
}

TEST_F(ProtocolConstraintsTest, GlitchScoreDrainsOnce) {
  ProtocolConstraints constraints(http2CodecStats(), options_, true, 10);
  // The drain score is (3 * 10 + 1) / 4 = 7.
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, constraints.trackGlitch(6));
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Drain, constraints.trackGlitch(1));
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, constraints.trackGlitch(1));
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, constraints.trackGlitch(1));
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Close, constraints.trackGlitch(1));
  EXPECT_EQ(1, stats_store_.counter("http2.glitch_flood").value());
}

// The drain score rounds three quarters of the threshold to the nearest integer, halves down.
TEST_F(ProtocolConstraintsTest, GlitchScoreDrainScoreRounding) {
  // (3 * 5 + 1) / 4 = 4, since 3.75 rounds up.
  ProtocolConstraints threshold_five(http2CodecStats(), options_, true, 5);
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, threshold_five.trackGlitch(3));
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Drain, threshold_five.trackGlitch(1));
  // (3 * 2 + 1) / 4 = 1, since 1.5 rounds down.
  ProtocolConstraints threshold_two(http2CodecStats(), options_, true, 2);
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Drain, threshold_two.trackGlitch(1));
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Close, threshold_two.trackGlitch(1));
}

// A threshold of 1 closes at the first glitch, and a glitch that crosses both scores closes.
TEST_F(ProtocolConstraintsTest, GlitchScoreCloseWinsOverDrain) {
  ProtocolConstraints threshold_one(http2CodecStats(), options_, true, 1);
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Close, threshold_one.trackGlitch(1));
  ProtocolConstraints threshold_four(http2CodecStats(), options_, true, 4);
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Close, threshold_four.trackGlitch(5));
  EXPECT_EQ(2, stats_store_.counter("http2.glitch_flood").value());
}

TEST_F(ProtocolConstraintsTest, GlitchScoreMaximumThreshold) {
  const uint32_t threshold = std::numeric_limits<uint32_t>::max();
  ProtocolConstraints constraints(http2CodecStats(), options_, true, threshold);
  // The drain score, (3 * threshold + 1) / 4, does not overflow.
  const uint32_t drain_score =
      static_cast<uint32_t>((3 * static_cast<uint64_t>(threshold) + 1) / 4);
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, constraints.trackGlitch(drain_score - 1));
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Drain, constraints.trackGlitch(1));
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None,
            constraints.trackGlitch(threshold - drain_score - 1));
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Close, constraints.trackGlitch(1));
}

class ProtocolConstraintsHeaderBlockTest : public ProtocolConstraintsTest {
protected:
  // Tracks a header block of a HEADERS frame and `continuations` CONTINUATION frames, each frame
  // with `fragment_length` bytes of payload.
  static ProtocolConstraints::GlitchAction trackHeaderBlock(ProtocolConstraints& constraints,
                                                            uint32_t continuations,
                                                            size_t fragment_length) {
    ProtocolConstraints::GlitchAction action = constraints.trackHeaderBlockFrame(
        OGHTTP2_HEADERS_FRAME_TYPE, fragment_length, continuations == 0);
    for (uint32_t i = 1; i <= continuations; ++i) {
      EXPECT_EQ(ProtocolConstraints::GlitchAction::None, action);
      action = constraints.trackHeaderBlockFrame(OGHTTP2_CONTINUATION_FRAME_TYPE, fragment_length,
                                                 i == continuations);
    }
    return action;
  }
};

// A header block weighs one glitch per 16 CONTINUATION frames, rounded up, when it has more than
// four of them and their average payload is under 1 KiB.
TEST_F(ProtocolConstraintsHeaderBlockTest, ContinuationWeight) {
  ProtocolConstraints constraints(http2CodecStats(), options_, true, 8);
  // The drain score is (3 * 8 + 1) / 4 = 6.
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, trackHeaderBlock(constraints, 0, 10));
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, trackHeaderBlock(constraints, 4, 10));
  // Six frames of 1 KiB each are not suspicious.
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, trackHeaderBlock(constraints, 5, 1024));
  // The score becomes 1.
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, trackHeaderBlock(constraints, 5, 10));
  // The score becomes 1 + 1.
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, trackHeaderBlock(constraints, 16, 10));
  // The score becomes 2 + 2.
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, trackHeaderBlock(constraints, 17, 10));
  // The score becomes 4 + 2 and reaches the drain score.
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Drain, trackHeaderBlock(constraints, 32, 10));
  // The score becomes 6 + 2 and reaches the threshold.
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Close, trackHeaderBlock(constraints, 17, 10));
}

// A header block of more than four CONTINUATION frames that average at least 1 KiB does not count.
TEST_F(ProtocolConstraintsHeaderBlockTest, LargeContinuationFramesDoNotCount) {
  ProtocolConstraints constraints(http2CodecStats(), options_, true, 1);
  for (uint32_t continuations = 5; continuations <= 64; ++continuations) {
    EXPECT_EQ(ProtocolConstraints::GlitchAction::None,
              trackHeaderBlock(constraints, continuations, 1024));
  }
  EXPECT_EQ(0, stats_store_.counter("http2.glitch_flood").value());
  // Frames of 1008 bytes bring the average under 1 KiB.
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Close, trackHeaderBlock(constraints, 64, 1008));
}

// A header block counts only when its CONTINUATION count exceeds its payload in KiB.
TEST_F(ProtocolConstraintsHeaderBlockTest, ContinuationCountAtPayloadKibDoesNotCount) {
  ProtocolConstraints constraints(http2CodecStats(), options_, true, 1);
  // Six frames of 900 bytes total 5400 bytes, and 5400 / 1024 = 5 equals the five CONTINUATION
  // frames.
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, trackHeaderBlock(constraints, 5, 900));
  EXPECT_EQ(0, constraints.glitchScore());
  // Six frames of 800 bytes total 4800 bytes, and 4800 / 1024 = 4 is under five.
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Close, trackHeaderBlock(constraints, 5, 800));
  EXPECT_EQ(1, constraints.glitchScore());
}

// The CONTINUATION count and length start over with each HEADERS frame.
TEST_F(ProtocolConstraintsHeaderBlockTest, HeaderBlockStartsOverAtHeaders) {
  ProtocolConstraints constraints(http2CodecStats(), options_, true, 1);
  for (int i = 0; i < 100; ++i) {
    EXPECT_EQ(ProtocolConstraints::GlitchAction::None, trackHeaderBlock(constraints, 4, 10));
  }
  // A large block followed by a block of five small frames: the earlier length does not dilute
  // the later block.
  EXPECT_EQ(ProtocolConstraints::GlitchAction::None, trackHeaderBlock(constraints, 0, 16384));
  EXPECT_EQ(ProtocolConstraints::GlitchAction::Close, trackHeaderBlock(constraints, 5, 10));
}

} // namespace Http2
} // namespace Http
} // namespace Envoy

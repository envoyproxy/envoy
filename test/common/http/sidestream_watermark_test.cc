#include "source/common/http/sidestream_watermark.h"

#include "test/mocks/http/mocks.h"
#include "test/test_common/test_runtime.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Http {
namespace {

using testing::Ref;
using testing::StrictMock;

TEST(StreamFilterSidestreamWatermarkCallbacksTest, MultipleConcurrentCallbacks) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_side_stream_flow_control_3", "true"}});

  StrictMock<MockStreamDecoderFilterCallbacks> decoder_callbacks;
  StrictMock<MockDownstreamWatermarkCallbacks> sidestream_cb1;
  StrictMock<MockDownstreamWatermarkCallbacks> sidestream_cb2;

  StreamFilterSidestreamWatermarkCallbacks watermark_callbacks;
  watermark_callbacks.setDecoderFilterCallbacks(&decoder_callbacks);

  // Add two concurrent side-streams before enabling push-back (e.g., multiple shadow streams).
  watermark_callbacks.addDownstreamWatermarkCallbacks(sidestream_cb1);
  watermark_callbacks.addDownstreamWatermarkCallbacks(sidestream_cb2);

  // Enabling push-back subscribes watermark_callbacks itself once and replays active high
  // watermarks to both side-streams.
  EXPECT_CALL(decoder_callbacks, addSidestreamWatermarkCallbacks(Ref(watermark_callbacks)))
      .WillOnce([](DownstreamWatermarkCallbacks& cb) {
        cb.onAboveWriteBufferHighWatermark();
        cb.onAboveWriteBufferHighWatermark();
      });
  EXPECT_CALL(sidestream_cb1, onAboveWriteBufferHighWatermark()).Times(2);
  EXPECT_CALL(sidestream_cb2, onAboveWriteBufferHighWatermark()).Times(2);
  watermark_callbacks.setDownstreamWatermarkPushbackEnabled(true);

  // Removing one side-stream (teardown) does NOT unwind it and keeps watermark_callbacks
  // subscribed for the remaining side-stream.
  EXPECT_CALL(sidestream_cb1, onBelowWriteBufferLowWatermark()).Times(0);
  watermark_callbacks.removeDownstreamWatermarkCallbacks(sidestream_cb1);

  // Disabling push-back (live toggle-off) unsubscribes from decoder_callbacks and unwinds active
  // high watermarks on the remaining live side-stream.
  EXPECT_CALL(decoder_callbacks, removeSidestreamWatermarkCallbacks(Ref(watermark_callbacks)));
  EXPECT_CALL(sidestream_cb2, onBelowWriteBufferLowWatermark()).Times(2);
  watermark_callbacks.setDownstreamWatermarkPushbackEnabled(false);

  // Removing the second callback after push-back is disabled is a no-op on decoder_callbacks.
  watermark_callbacks.removeDownstreamWatermarkCallbacks(sidestream_cb2);
}

TEST(StreamFilterSidestreamWatermarkCallbacksTest, TeardownWhilePushbackEnabledDoesNotUnwind) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_side_stream_flow_control_3", "true"}});

  StrictMock<MockStreamDecoderFilterCallbacks> decoder_callbacks;
  StrictMock<MockDownstreamWatermarkCallbacks> sidestream_cb;

  StreamFilterSidestreamWatermarkCallbacks watermark_callbacks;
  watermark_callbacks.setDecoderFilterCallbacks(&decoder_callbacks);
  watermark_callbacks.setDownstreamWatermarkPushbackEnabled(true);

  // Adding a side-stream while push back is already enabled subscribes and replays high watermarks.
  EXPECT_CALL(decoder_callbacks, addSidestreamWatermarkCallbacks(Ref(watermark_callbacks)))
      .WillOnce([](DownstreamWatermarkCallbacks& cb) {
        cb.onAboveWriteBufferHighWatermark();
        cb.onAboveWriteBufferHighWatermark();
      });
  EXPECT_CALL(sidestream_cb, onAboveWriteBufferHighWatermark()).Times(2);
  watermark_callbacks.addDownstreamWatermarkCallbacks(sidestream_cb);

  // Downstream low watermark forwards to the live side-stream (active count: 2 -> 1).
  EXPECT_CALL(sidestream_cb, onBelowWriteBufferLowWatermark());
  watermark_callbacks.onBelowWriteBufferLowWatermark();

  // Side-stream teardown unsubscribes from decoder_callbacks without unwinding the remaining count.
  EXPECT_CALL(decoder_callbacks, removeSidestreamWatermarkCallbacks(Ref(watermark_callbacks)));
  EXPECT_CALL(sidestream_cb, onBelowWriteBufferLowWatermark()).Times(0);
  watermark_callbacks.removeDownstreamWatermarkCallbacks(sidestream_cb);

  // Disabling push back afterward is a no-op (no double-unsubscribe or unwind).
  watermark_callbacks.setDownstreamWatermarkPushbackEnabled(false);
}

TEST(StreamFilterSidestreamWatermarkCallbacksTest, ReEntrantRemovalDuringUnwind) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_side_stream_flow_control_3", "true"}});

  StrictMock<MockStreamDecoderFilterCallbacks> decoder_callbacks;
  StrictMock<MockDownstreamWatermarkCallbacks> sidestream_cb;

  StreamFilterSidestreamWatermarkCallbacks watermark_callbacks;
  watermark_callbacks.setDecoderFilterCallbacks(&decoder_callbacks);
  watermark_callbacks.addDownstreamWatermarkCallbacks(sidestream_cb);

  EXPECT_CALL(decoder_callbacks, addSidestreamWatermarkCallbacks(Ref(watermark_callbacks)))
      .WillOnce([](DownstreamWatermarkCallbacks& cb) {
        cb.onAboveWriteBufferHighWatermark();
        cb.onAboveWriteBufferHighWatermark();
      });
  EXPECT_CALL(sidestream_cb, onAboveWriteBufferHighWatermark()).Times(2);
  watermark_callbacks.setDownstreamWatermarkPushbackEnabled(true);

  // First unwound low-watermark triggers re-entrant teardown; second must not be delivered and
  // decoder_callbacks must only be unsubscribed once.
  EXPECT_CALL(decoder_callbacks, removeSidestreamWatermarkCallbacks(Ref(watermark_callbacks)));
  EXPECT_CALL(sidestream_cb, onBelowWriteBufferLowWatermark()).WillOnce([&]() {
    watermark_callbacks.removeDownstreamWatermarkCallbacks(sidestream_cb);
  });
  watermark_callbacks.setDownstreamWatermarkPushbackEnabled(false);
}

TEST(StreamFilterSidestreamWatermarkCallbacksTest, RemoveUnregisteredCallbackIsNoOp) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_side_stream_flow_control_3", "true"}});

  StrictMock<MockStreamDecoderFilterCallbacks> decoder_callbacks;
  StrictMock<MockDownstreamWatermarkCallbacks> sidestream_cb;

  StreamFilterSidestreamWatermarkCallbacks watermark_callbacks;
  watermark_callbacks.setDecoderFilterCallbacks(&decoder_callbacks);
  watermark_callbacks.setDownstreamWatermarkPushbackEnabled(true);

  watermark_callbacks.removeDownstreamWatermarkCallbacks(sidestream_cb);
}

TEST(StreamFilterSidestreamWatermarkCallbacksTest, RuntimeFlagDisabledIsNoOp) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_side_stream_flow_control_3", "false"}});

  StrictMock<MockStreamDecoderFilterCallbacks> decoder_callbacks;
  StrictMock<MockDownstreamWatermarkCallbacks> sidestream_cb;

  StreamFilterSidestreamWatermarkCallbacks watermark_callbacks;
  watermark_callbacks.setDecoderFilterCallbacks(&decoder_callbacks);

  watermark_callbacks.addDownstreamWatermarkCallbacks(sidestream_cb);
  watermark_callbacks.setDownstreamWatermarkPushbackEnabled(true);
  EXPECT_FALSE(watermark_callbacks.downstreamWatermarkPushbackEnabled());
  watermark_callbacks.removeDownstreamWatermarkCallbacks(sidestream_cb);
}

TEST(StreamFilterSidestreamWatermarkCallbacksTest, DirectionalSidestreamPushbackReplayAndUnwind) {
  StrictMock<MockStreamDecoderFilterCallbacks> decoder_callbacks;
  StrictMock<MockStreamEncoderFilterCallbacks> encoder_callbacks;

  StreamFilterSidestreamWatermarkCallbacks watermark_callbacks;
  // Toggling before callbacks are set is safe and preserves the configured state.
  EXPECT_TRUE(watermark_callbacks.sidestreamToDownstreamPushbackEnabled());
  EXPECT_TRUE(watermark_callbacks.sidestreamToUpstreamPushbackEnabled());
  watermark_callbacks.setSidestreamToUpstreamPushbackEnabled(false);
  watermark_callbacks.setSidestreamToUpstreamPushbackEnabled(false); // No-op on same value.
  EXPECT_FALSE(watermark_callbacks.sidestreamToUpstreamPushbackEnabled());

  watermark_callbacks.setDecoderFilterCallbacks(&decoder_callbacks);
  watermark_callbacks.setEncoderFilterCallbacks(&encoder_callbacks);

  // Side-stream hits high watermark twice while FC1 is enabled and FC2 is disabled:
  // only downstream is pushed back.
  EXPECT_CALL(decoder_callbacks, onDecoderFilterAboveWriteBufferHighWatermark()).Times(2);
  EXPECT_CALL(encoder_callbacks, onEncoderFilterAboveWriteBufferHighWatermark()).Times(0);
  watermark_callbacks.onSidestreamAboveHighWatermark();
  watermark_callbacks.onSidestreamAboveHighWatermark();

  // Enabling FC2 replays both active side-stream high watermarks to upstream.
  EXPECT_CALL(encoder_callbacks, onEncoderFilterAboveWriteBufferHighWatermark()).Times(2);
  watermark_callbacks.setSidestreamToUpstreamPushbackEnabled(true);
  EXPECT_TRUE(watermark_callbacks.sidestreamToUpstreamPushbackEnabled());

  // Disabling FC1 unwinds both active side-stream high watermarks on downstream.
  EXPECT_CALL(decoder_callbacks, onDecoderFilterBelowWriteBufferLowWatermark()).Times(2);
  watermark_callbacks.setSidestreamToDownstreamPushbackEnabled(false);
  EXPECT_FALSE(watermark_callbacks.sidestreamToDownstreamPushbackEnabled());

  // Side-stream drops below low watermark once: only upstream receives it (no double-unwind on
  // downstream).
  EXPECT_CALL(decoder_callbacks, onDecoderFilterBelowWriteBufferLowWatermark()).Times(0);
  EXPECT_CALL(encoder_callbacks, onEncoderFilterBelowWriteBufferLowWatermark()).Times(1);
  watermark_callbacks.onSidestreamBelowLowWatermark();

  // Disabling FC2 unwinds the single remaining active high watermark on upstream.
  EXPECT_CALL(encoder_callbacks, onEncoderFilterBelowWriteBufferLowWatermark()).Times(1);
  watermark_callbacks.setSidestreamToUpstreamPushbackEnabled(false);

  // Final low watermark decrements internal counter to 0 without notifying either disabled side.
  watermark_callbacks.onSidestreamBelowLowWatermark();

  // Re-enabling either side when count is 0 does not replay any high watermark.
  watermark_callbacks.setSidestreamToDownstreamPushbackEnabled(true);
  watermark_callbacks.setSidestreamToUpstreamPushbackEnabled(true);
}

} // namespace
} // namespace Http
} // namespace Envoy

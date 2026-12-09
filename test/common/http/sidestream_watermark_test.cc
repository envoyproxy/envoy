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

TEST(StreamFilterSidestreamWatermarkCallbacksTest, BlockedStateSkipsPushbackAndReplaysOnEnable) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_side_stream_flow_control_3", "true"}});

  StrictMock<MockStreamDecoderFilterCallbacks> decoder_callbacks;
  StrictMock<MockDownstreamWatermarkCallbacks> sidestream_cb;

  int skipped_count = 0;
  StreamFilterSidestreamWatermarkCallbacks watermark_callbacks;
  watermark_callbacks.setDecoderFilterCallbacks(&decoder_callbacks);
  watermark_callbacks.setDownstreamPushbackSkippedCallback([&]() { ++skipped_count; });

  watermark_callbacks.addDownstreamWatermarkCallbacks(sidestream_cb);

  // Transition Disabled -> Blocked subscribes and replays active high watermarks into the skipped
  // callback without pushing back the side-stream.
  EXPECT_CALL(decoder_callbacks, addSidestreamWatermarkCallbacks(Ref(watermark_callbacks)))
      .WillOnce([](DownstreamWatermarkCallbacks& cb) { cb.onAboveWriteBufferHighWatermark(); });
  EXPECT_CALL(sidestream_cb, onAboveWriteBufferHighWatermark()).Times(0);
  watermark_callbacks.setDownstreamWatermarkPushbackState(
      StreamFilterSidestreamWatermarkCallbacks::DownstreamPushbackState::Blocked);
  EXPECT_EQ(1, skipped_count);

  // Another high watermark while Blocked increments skipped_count; a low watermark decrements the
  // internal count (2 -> 1) without calling the side-stream.
  watermark_callbacks.onAboveWriteBufferHighWatermark();
  EXPECT_EQ(2, skipped_count);
  watermark_callbacks.onBelowWriteBufferLowWatermark();

  // Transition Blocked -> Enabled replays the remaining 1 active high watermark to the side-stream
  // without re-subscribing to decoder_callbacks.
  EXPECT_CALL(sidestream_cb, onAboveWriteBufferHighWatermark()).Times(1);
  watermark_callbacks.setDownstreamWatermarkPushbackState(
      StreamFilterSidestreamWatermarkCallbacks::DownstreamPushbackState::Enabled);
  EXPECT_EQ(2, skipped_count);

  // Further high watermarks while Enabled forward to the side-stream and do not increment skipped.
  EXPECT_CALL(sidestream_cb, onAboveWriteBufferHighWatermark()).Times(1);
  watermark_callbacks.onAboveWriteBufferHighWatermark();
  EXPECT_EQ(2, skipped_count);

  // Transition Enabled -> Blocked unwinds the 2 active high watermarks on the side-stream while
  // staying subscribed to decoder_callbacks.
  EXPECT_CALL(sidestream_cb, onBelowWriteBufferLowWatermark()).Times(2);
  watermark_callbacks.setDownstreamWatermarkPushbackState(
      StreamFilterSidestreamWatermarkCallbacks::DownstreamPushbackState::Blocked);

  // Transition Blocked -> Disabled unsubscribes from decoder_callbacks without unwinding again.
  EXPECT_CALL(decoder_callbacks, removeSidestreamWatermarkCallbacks(Ref(watermark_callbacks)));
  watermark_callbacks.setDownstreamWatermarkPushbackState(
      StreamFilterSidestreamWatermarkCallbacks::DownstreamPushbackState::Disabled);

  watermark_callbacks.removeDownstreamWatermarkCallbacks(sidestream_cb);
}

TEST(StreamFilterSidestreamWatermarkCallbacksTest, BlockedStateBeforeAddDownstreamCallbacks) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_side_stream_flow_control_3", "true"}});

  StrictMock<MockStreamDecoderFilterCallbacks> decoder_callbacks;
  StrictMock<MockDownstreamWatermarkCallbacks> sidestream_cb;

  int skipped_count = 0;
  StreamFilterSidestreamWatermarkCallbacks watermark_callbacks;
  watermark_callbacks.setDecoderFilterCallbacks(&decoder_callbacks);
  watermark_callbacks.setDownstreamPushbackSkippedCallback([&]() { ++skipped_count; });
  watermark_callbacks.setDownstreamWatermarkPushbackState(
      StreamFilterSidestreamWatermarkCallbacks::DownstreamPushbackState::Blocked);

  EXPECT_CALL(decoder_callbacks, addSidestreamWatermarkCallbacks(Ref(watermark_callbacks)))
      .WillOnce([](DownstreamWatermarkCallbacks& cb) { cb.onAboveWriteBufferHighWatermark(); });
  EXPECT_CALL(sidestream_cb, onAboveWriteBufferHighWatermark()).Times(0);
  watermark_callbacks.addDownstreamWatermarkCallbacks(sidestream_cb);
  EXPECT_EQ(1, skipped_count);

  EXPECT_CALL(decoder_callbacks, removeSidestreamWatermarkCallbacks(Ref(watermark_callbacks)));
  watermark_callbacks.removeDownstreamWatermarkCallbacks(sidestream_cb);
}

} // namespace
} // namespace Http
} // namespace Envoy

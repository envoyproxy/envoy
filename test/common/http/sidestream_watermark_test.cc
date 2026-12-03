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

  // Enabling push-back subscribes both callbacks.
  EXPECT_CALL(decoder_callbacks, addSidestreamWatermarkCallbacks(Ref(sidestream_cb1)));
  EXPECT_CALL(decoder_callbacks, addSidestreamWatermarkCallbacks(Ref(sidestream_cb2)));
  watermark_callbacks.setDownstreamWatermarkPushbackEnabled(true);

  // Removing one unsubscribes only that callback; the other remains active.
  EXPECT_CALL(decoder_callbacks, removeSidestreamWatermarkCallbacks(Ref(sidestream_cb1)));
  watermark_callbacks.removeDownstreamWatermarkCallbacks(sidestream_cb1);

  // Disabling push-back unsubscribes the remaining callback.
  EXPECT_CALL(decoder_callbacks, removeSidestreamWatermarkCallbacks(Ref(sidestream_cb2)));
  watermark_callbacks.setDownstreamWatermarkPushbackEnabled(false);

  // Removing the second callback after push-back is disabled is a no-op on decoder_callbacks.
  watermark_callbacks.removeDownstreamWatermarkCallbacks(sidestream_cb2);
}

TEST(StreamFilterSidestreamWatermarkCallbacksTest, ReEntrantRemovalDuringPushbackDisable) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_side_stream_flow_control_3", "true"}});

  StrictMock<MockStreamDecoderFilterCallbacks> decoder_callbacks;
  StrictMock<MockDownstreamWatermarkCallbacks> sidestream_cb1;
  StrictMock<MockDownstreamWatermarkCallbacks> sidestream_cb2;

  StreamFilterSidestreamWatermarkCallbacks watermark_callbacks;
  watermark_callbacks.setDecoderFilterCallbacks(&decoder_callbacks);
  watermark_callbacks.setDownstreamWatermarkPushbackEnabled(true);

  EXPECT_CALL(decoder_callbacks, addSidestreamWatermarkCallbacks(Ref(sidestream_cb1)));
  watermark_callbacks.addDownstreamWatermarkCallbacks(sidestream_cb1);
  EXPECT_CALL(decoder_callbacks, addSidestreamWatermarkCallbacks(Ref(sidestream_cb2)));
  watermark_callbacks.addDownstreamWatermarkCallbacks(sidestream_cb2);

  // Removing cb1 during disable triggers re-entrant removal of cb2; both still unregister cleanly.
  EXPECT_CALL(decoder_callbacks, removeSidestreamWatermarkCallbacks(Ref(sidestream_cb1)))
      .WillOnce([&](DownstreamWatermarkCallbacks&) {
        watermark_callbacks.removeDownstreamWatermarkCallbacks(sidestream_cb2);
      });
  EXPECT_CALL(decoder_callbacks, removeSidestreamWatermarkCallbacks(Ref(sidestream_cb2)));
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

} // namespace
} // namespace Http
} // namespace Envoy

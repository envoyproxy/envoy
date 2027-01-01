#pragma once

#include <algorithm>

#include "envoy/http/async_client.h"

#include "source/common/common/assert.h"
#include "source/common/runtime/runtime_features.h"

#include "absl/container/inlined_vector.h"

namespace Envoy {
namespace Http {

/**
 * Sidestream watermark callback implementation for stream filter that either handles decoding only
 * or handles both encoding and decoding.
 */
class StreamFilterSidestreamWatermarkCallbacks : public Http::SidestreamWatermarkCallbacks,
                                                 public Http::DownstreamWatermarkCallbacks {
public:
  void onSidestreamAboveHighWatermark() final {
    ++sidestream_high_watermark_count_;
    // Sidestream push back downstream, if callback is configured and enabled.
    if (decode_callback_ != nullptr && sidestream_to_downstream_pushback_enabled_) {
      decode_callback_->onDecoderFilterAboveWriteBufferHighWatermark();
    }

    // Sidestream push back upstream, if callback is configured and enabled.
    if (encode_callback_ != nullptr && sidestream_to_upstream_pushback_enabled_) {
      encode_callback_->onEncoderFilterAboveWriteBufferHighWatermark();
    }
  }

  void onSidestreamBelowLowWatermark() final {
    ASSERT(sidestream_high_watermark_count_ > 0);
    --sidestream_high_watermark_count_;
    if (decode_callback_ != nullptr && sidestream_to_downstream_pushback_enabled_) {
      decode_callback_->onDecoderFilterBelowWriteBufferLowWatermark();
    }

    if (encode_callback_ != nullptr && sidestream_to_upstream_pushback_enabled_) {
      encode_callback_->onEncoderFilterBelowWriteBufferLowWatermark();
    }
  }

  /**
   * Enable or disable side-stream watermark backpressure to downstream (FC1). Replays or unwinds
   * any active side-stream high watermarks on `decode_callback_` when the state changes.
   */
  void setSidestreamToDownstreamPushbackEnabled(bool enabled) {
    if (sidestream_to_downstream_pushback_enabled_ == enabled) {
      return;
    }
    sidestream_to_downstream_pushback_enabled_ = enabled;
    if (decode_callback_ == nullptr) {
      return;
    }
    const uint32_t count = sidestream_high_watermark_count_;
    for (uint32_t i = 0; i < count; ++i) {
      if (enabled) {
        decode_callback_->onDecoderFilterAboveWriteBufferHighWatermark();
      } else {
        decode_callback_->onDecoderFilterBelowWriteBufferLowWatermark();
      }
    }
  }

  /**
   * Enable or disable side-stream watermark backpressure to upstream (FC2). Replays or unwinds
   * any active side-stream high watermarks on `encode_callback_` when the state changes.
   */
  void setSidestreamToUpstreamPushbackEnabled(bool enabled) {
    if (sidestream_to_upstream_pushback_enabled_ == enabled) {
      return;
    }
    sidestream_to_upstream_pushback_enabled_ = enabled;
    if (encode_callback_ == nullptr) {
      return;
    }
    const uint32_t count = sidestream_high_watermark_count_;
    for (uint32_t i = 0; i < count; ++i) {
      if (enabled) {
        encode_callback_->onEncoderFilterAboveWriteBufferHighWatermark();
      } else {
        encode_callback_->onEncoderFilterBelowWriteBufferLowWatermark();
      }
    }
  }

  bool sidestreamToDownstreamPushbackEnabled() const {
    return sidestream_to_downstream_pushback_enabled_;
  }
  bool sidestreamToUpstreamPushbackEnabled() const {
    return sidestream_to_upstream_pushback_enabled_;
  }

  // Http::DownstreamWatermarkCallbacks
  void onAboveWriteBufferHighWatermark() final {
    ++downstream_high_watermark_count_;
    for (auto* callbacks : downstream_watermark_callbacks_) {
      callbacks->onAboveWriteBufferHighWatermark();
    }
  }

  void onBelowWriteBufferLowWatermark() final {
    ASSERT(downstream_high_watermark_count_ > 0);
    --downstream_high_watermark_count_;
    auto callbacks_copy = downstream_watermark_callbacks_;
    for (auto* callbacks : callbacks_copy) {
      if (std::find(downstream_watermark_callbacks_.begin(), downstream_watermark_callbacks_.end(),
                    callbacks) != downstream_watermark_callbacks_.end()) {
        callbacks->onBelowWriteBufferLowWatermark();
      }
    }
  }

  void addDownstreamWatermarkCallbacks(Http::DownstreamWatermarkCallbacks& callbacks) final {
    if (Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.grpc_side_stream_flow_control_3")) {
      ASSERT(std::find(downstream_watermark_callbacks_.begin(),
                       downstream_watermark_callbacks_.end(),
                       &callbacks) == downstream_watermark_callbacks_.end());
      downstream_watermark_callbacks_.push_back(&callbacks);
      if (downstream_pushback_enabled_ && decode_callback_ != nullptr) {
        // Currently only ext_proc enables downstream push back, which uses a single side-stream.
        ASSERT(downstream_watermark_callbacks_.size() == 1);
        decode_callback_->addSidestreamWatermarkCallbacks(*this);
      }
    }
  }

  void removeDownstreamWatermarkCallbacks(Http::DownstreamWatermarkCallbacks& callbacks) final {
    auto it = std::find(downstream_watermark_callbacks_.begin(),
                        downstream_watermark_callbacks_.end(), &callbacks);
    if (it != downstream_watermark_callbacks_.end()) {
      downstream_watermark_callbacks_.erase(it);
      if (downstream_watermark_callbacks_.empty() && downstream_pushback_enabled_ &&
          decode_callback_ != nullptr) {
        downstream_high_watermark_count_ = 0;
        decode_callback_->removeSidestreamWatermarkCallbacks(*this);
      }
    }
  }

  /**
   * Enable or disable downstream watermark backpressure to the side-stream. When enabled and a
   * side-stream callback is present, subscribes to downstream connection/stream watermark events
   * via addSidestreamWatermarkCallbacks (which immediately replays any active downstream high
   * watermarks). When disabled, unsubscribes from downstream watermark events and unwinds any
   * outstanding downstream high watermarks on live side-stream subscribers.
   */
  void setDownstreamWatermarkPushbackEnabled(bool enabled) {
    if (decode_callback_ == nullptr || downstream_pushback_enabled_ == enabled) {
      return;
    }
    if (enabled && !Runtime::runtimeFeatureEnabled(
                       "envoy.reloadable_features.grpc_side_stream_flow_control_3")) {
      return;
    }
    downstream_pushback_enabled_ = enabled;
    if (downstream_watermark_callbacks_.empty()) {
      return;
    }
    if (downstream_pushback_enabled_) {
      decode_callback_->addSidestreamWatermarkCallbacks(*this);
    } else {
      decode_callback_->removeSidestreamWatermarkCallbacks(*this);
      const uint32_t count = downstream_high_watermark_count_;
      downstream_high_watermark_count_ = 0;
      for (uint32_t i = 0; i < count && !downstream_watermark_callbacks_.empty(); ++i) {
        auto callbacks_copy = downstream_watermark_callbacks_;
        for (auto* callbacks : callbacks_copy) {
          if (std::find(downstream_watermark_callbacks_.begin(),
                        downstream_watermark_callbacks_.end(),
                        callbacks) != downstream_watermark_callbacks_.end()) {
            callbacks->onBelowWriteBufferLowWatermark();
          }
        }
      }
    }
  }

  bool downstreamWatermarkPushbackEnabled() const { return downstream_pushback_enabled_; }
  bool hasDownstreamWatermarkCallbacks() const { return !downstream_watermark_callbacks_.empty(); }

  /**
   * The set function needs to be called by stream decoder filter before side stream connection is
   * established, to apply the backpressure to downstream when it is above watermark,
   */
  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks* decode_callback) {
    decode_callback_ = decode_callback;
  }

  /**
   * The set function needs to be called by stream encoder filter before side stream connection is
   * established, to apply the backpressure to upstream when it is above watermark,
   */
  void setEncoderFilterCallbacks(Http::StreamEncoderFilterCallbacks* encode_callback) {
    encode_callback_ = encode_callback;
  }

private:
  // Non owning pointers; `removeWatermarkCallbacks()` needs to be called to unregister watermark
  // callbacks (if any) before filter callbacks are destroyed. Typically when stream is being closed
  // or filter is being destroyed.
  Http::StreamDecoderFilterCallbacks* decode_callback_ = nullptr;
  Http::StreamEncoderFilterCallbacks* encode_callback_ = nullptr;
  absl::InlinedVector<Http::DownstreamWatermarkCallbacks*, 1> downstream_watermark_callbacks_;
  uint32_t sidestream_high_watermark_count_{0};
  uint32_t downstream_high_watermark_count_{0};
  bool sidestream_to_downstream_pushback_enabled_ = true;
  bool sidestream_to_upstream_pushback_enabled_ = true;
  bool downstream_pushback_enabled_ = false;
};

} // namespace Http
} // namespace Envoy

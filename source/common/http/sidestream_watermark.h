#pragma once

#include <algorithm>
#include <functional>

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
  enum class DownstreamPushbackState {
    // Push-back is not applicable (e.g., non-FULL_DUPLEX_STREAMED mode, or tearing down).
    // Does not subscribe to downstream sidestream watermark callbacks.
    Disabled,
    // Push-back is applicable, but cannot be enabled yet because pausing the side-stream could
    // deadlock (e.g., client request end_stream has not been received yet). Subscribes to
    // downstream sidestream watermark callbacks to observe high-watermark events and invoke the
    // skipped callback without forwarding backpressure to the side-stream.
    Blocked,
    // Push-back is enabled: subscribes to downstream sidestream watermark callbacks and forwards
    // backpressure to the side-stream.
    Enabled,
  };

  void onSidestreamAboveHighWatermark() final {
    // Sidestream push back downstream, if callback is configured.
    if (decode_callback_ != nullptr) {
      decode_callback_->onDecoderFilterAboveWriteBufferHighWatermark();
    }

    // Sidestream push back upstream, if callback is configured.
    if (encode_callback_ != nullptr) {
      encode_callback_->onEncoderFilterAboveWriteBufferHighWatermark();
    }
  }

  void onSidestreamBelowLowWatermark() final {
    if (decode_callback_ != nullptr) {
      decode_callback_->onDecoderFilterBelowWriteBufferLowWatermark();
    }

    if (encode_callback_ != nullptr) {
      encode_callback_->onEncoderFilterBelowWriteBufferLowWatermark();
    }
  }

  // Http::DownstreamWatermarkCallbacks
  void onAboveWriteBufferHighWatermark() final {
    ++downstream_high_watermark_count_;
    if (downstream_pushback_state_ == DownstreamPushbackState::Enabled) {
      auto callbacks_copy = downstream_watermark_callbacks_;
      for (auto* callbacks : callbacks_copy) {
        if (std::find(downstream_watermark_callbacks_.begin(),
                      downstream_watermark_callbacks_.end(),
                      callbacks) != downstream_watermark_callbacks_.end()) {
          callbacks->onAboveWriteBufferHighWatermark();
        }
      }
    } else if (downstream_pushback_state_ == DownstreamPushbackState::Blocked &&
               on_pushback_skipped_cb_ != nullptr) {
      on_pushback_skipped_cb_();
    }
  }

  void onBelowWriteBufferLowWatermark() final {
    ASSERT(downstream_high_watermark_count_ > 0);
    --downstream_high_watermark_count_;
    if (downstream_pushback_state_ == DownstreamPushbackState::Enabled) {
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

  void addDownstreamWatermarkCallbacks(Http::DownstreamWatermarkCallbacks& callbacks) final {
    if (Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.grpc_side_stream_flow_control_3")) {
      ASSERT(std::find(downstream_watermark_callbacks_.begin(),
                       downstream_watermark_callbacks_.end(),
                       &callbacks) == downstream_watermark_callbacks_.end());
      downstream_watermark_callbacks_.push_back(&callbacks);
      if (downstream_pushback_state_ != DownstreamPushbackState::Disabled &&
          decode_callback_ != nullptr) {
        // Currently only ext_proc enables or blocks downstream push back, which uses a single
        // side-stream.
        ASSERT(downstream_watermark_callbacks_.size() == 1);
        ASSERT(!subscribed_to_sidestream_watermarks_);
        subscribed_to_sidestream_watermarks_ = true;
        decode_callback_->addSidestreamWatermarkCallbacks(*this);
      }
    }
  }

  void removeDownstreamWatermarkCallbacks(Http::DownstreamWatermarkCallbacks& callbacks) final {
    auto it = std::find(downstream_watermark_callbacks_.begin(),
                        downstream_watermark_callbacks_.end(), &callbacks);
    if (it != downstream_watermark_callbacks_.end()) {
      downstream_watermark_callbacks_.erase(it);
      if (downstream_watermark_callbacks_.empty() && subscribed_to_sidestream_watermarks_ &&
          decode_callback_ != nullptr) {
        subscribed_to_sidestream_watermarks_ = false;
        downstream_high_watermark_count_ = 0;
        decode_callback_->removeSidestreamWatermarkCallbacks(*this);
      }
    }
  }

  /**
   * Transition downstream watermark push-back between Disabled, Blocked, and Enabled states.
   * When transitioning into Blocked or Enabled with an active side-stream, subscribes to
   * downstream connection/stream watermark events via addSidestreamWatermarkCallbacks (which
   * immediately replays any active downstream high watermarks). When transitioning from Blocked
   * to Enabled, replays any active downstream high watermarks to the side-stream. When
   * transitioning out of Enabled, unwinds any outstanding downstream high watermarks on live
   * side-stream subscribers, and unsubscribes when transitioning to Disabled.
   */
  void setDownstreamWatermarkPushbackState(DownstreamPushbackState state) {
    if (decode_callback_ == nullptr || downstream_pushback_state_ == state) {
      return;
    }
    if (state != DownstreamPushbackState::Disabled &&
        !Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.grpc_side_stream_flow_control_3")) {
      return;
    }
    const DownstreamPushbackState old_state = downstream_pushback_state_;
    downstream_pushback_state_ = state;
    if (downstream_watermark_callbacks_.empty()) {
      return;
    }

    if (state == DownstreamPushbackState::Disabled) {
      if (subscribed_to_sidestream_watermarks_) {
        subscribed_to_sidestream_watermarks_ = false;
        const uint32_t count = downstream_high_watermark_count_;
        downstream_high_watermark_count_ = 0;
        decode_callback_->removeSidestreamWatermarkCallbacks(*this);
        if (old_state == DownstreamPushbackState::Enabled) {
          unwindDownstreamWatermarkCallbacks(count);
        }
      }
      return;
    }

    if (!subscribed_to_sidestream_watermarks_) {
      subscribed_to_sidestream_watermarks_ = true;
      decode_callback_->addSidestreamWatermarkCallbacks(*this);
      return;
    }

    if (old_state == DownstreamPushbackState::Blocked &&
        state == DownstreamPushbackState::Enabled) {
      const uint32_t count = downstream_high_watermark_count_;
      for (uint32_t i = 0; i < count && !downstream_watermark_callbacks_.empty(); ++i) {
        auto callbacks_copy = downstream_watermark_callbacks_;
        for (auto* callbacks : callbacks_copy) {
          if (std::find(downstream_watermark_callbacks_.begin(),
                        downstream_watermark_callbacks_.end(),
                        callbacks) != downstream_watermark_callbacks_.end()) {
            callbacks->onAboveWriteBufferHighWatermark();
          }
        }
      }
    } else if (old_state == DownstreamPushbackState::Enabled &&
               state == DownstreamPushbackState::Blocked) {
      unwindDownstreamWatermarkCallbacks(downstream_high_watermark_count_);
    }
  }

  void setDownstreamWatermarkPushbackEnabled(bool enabled) {
    setDownstreamWatermarkPushbackState(enabled ? DownstreamPushbackState::Enabled
                                                : DownstreamPushbackState::Disabled);
  }

  bool downstreamWatermarkPushbackEnabled() const {
    return downstream_pushback_state_ == DownstreamPushbackState::Enabled;
  }

  DownstreamPushbackState downstreamWatermarkPushbackState() const {
    return downstream_pushback_state_;
  }

  /**
   * Registers a callback invoked each time a downstream high-watermark event occurs while
   * push-back is in the Blocked state.
   */
  void setDownstreamPushbackSkippedCallback(std::function<void()> cb) {
    on_pushback_skipped_cb_ = std::move(cb);
  }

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
  void unwindDownstreamWatermarkCallbacks(uint32_t count) {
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

  // Non owning pointers; `removeWatermarkCallbacks()` needs to be called to unregister watermark
  // callbacks (if any) before filter callbacks are destroyed. Typically when stream is being closed
  // or filter is being destroyed.
  Http::StreamDecoderFilterCallbacks* decode_callback_ = nullptr;
  Http::StreamEncoderFilterCallbacks* encode_callback_ = nullptr;
  absl::InlinedVector<Http::DownstreamWatermarkCallbacks*, 1> downstream_watermark_callbacks_;
  std::function<void()> on_pushback_skipped_cb_;
  uint32_t downstream_high_watermark_count_{0};
  DownstreamPushbackState downstream_pushback_state_{DownstreamPushbackState::Disabled};
  bool subscribed_to_sidestream_watermarks_{false};
};

} // namespace Http
} // namespace Envoy

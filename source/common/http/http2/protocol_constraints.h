#pragma once

#include <cstdint>
#include <functional>

#include "envoy/config/core/v3/protocol.pb.h"
#include "envoy/network/connection.h"

#include "source/common/http/http2/codec_stats.h"
#include "source/common/http/status.h"

#ifdef ENVOY_NGHTTP2
#include "nghttp2/nghttp2.h"
#endif

namespace Envoy {
namespace Http {
namespace Http2 {

// Frame types as inherited from nghttp2 and preserved for oghttp2
// NOLINTBEGIN(readability-identifier-naming)
enum FrameType {
  OGHTTP2_DATA_FRAME_TYPE,
  OGHTTP2_HEADERS_FRAME_TYPE,
  OGHTTP2_PRIORITY_FRAME_TYPE,
  OGHTTP2_RST_STREAM_FRAME_TYPE,
  OGHTTP2_SETTINGS_FRAME_TYPE,
  OGHTTP2_PUSH_PROMISE_FRAME_TYPE,
  OGHTTP2_PING_FRAME_TYPE,
  OGHTTP2_GOAWAY_FRAME_TYPE,
  OGHTTP2_WINDOW_UPDATE_FRAME_TYPE,
  OGHTTP2_CONTINUATION_FRAME_TYPE,
};
// NOLINTEND(readability-identifier-naming)

//  Class for detecting abusive peers and validating additional constraints imposed by Envoy.
//  This class does not check protocol compliance with the H/2 standard, as this is checked by
//  protocol framer/codec. Currently implemented constraints:
//  1. detection of control frame (i.e. PING) initiated floods.
//  2. detection of outbound DATA or HEADER frame floods.
//  4. zero length, PRIORITY and WINDOW_UPDATE floods.
//  5. a glitch score, which sums anomalies that reset a stream but leave the connection open.

class ProtocolConstraints : public ScopeTrackedObject {
public:
  using ReleasorProc = std::function<void()>;

  // What the connection does after a glitch.
  enum class GlitchAction {
    None,
    // The score reached the drain score, about three quarters of the threshold, for the first
    // time, so the connection should drain.
    Drain,
    // The score reached the threshold, so the connection must close. The codec counts the close
    // in the `glitch_flood` stat when it closes for it.
    Close,
  };

  // A `glitch_threshold` of 0 keeps no glitch score.
  explicit ProtocolConstraints(CodecStats& stats,
                               const envoy::config::core::v3::Http2ProtocolOptions& http2_options,
                               bool use_active_streams_for_limits, uint32_t glitch_threshold = 0);

  // Return ok status if no protocol constraints were violated.
  // Return error status of the first detected violation. Subsequent violations of constraints
  // do not reset the error status or increment stat counters.
  const Status& status() const { return status_; }

  // Increment counters of pending (buffered for sending to the peer) outbound frames.
  // If the `is_outbound_flood_monitored_control_frame` is false only the counter for all frame
  // types is incremented. If the `is_outbound_flood_monitored_control_frame` is true, both the
  // control frame and all frame types counters are incremented.
  // Returns callable for decrementing frame counters when frames was successfully written to
  // the underlying transport socket object.
  // To check if outbound frame constraints were violated call the `status()` method.
  // TODO(yanavlasov): return StatusOr<ReleasorProc> when flood checks are implemented for both
  // directions.
  ReleasorProc incrementOutboundFrameCount(bool is_outbound_flood_monitored_control_frame);

  // Track received frames of various types.
  // Return an error status if inbound frame constraints were violated.
  Status trackInboundFrame(uint8_t type, bool end_stream, bool is_empty);
  // Increment the number of DATA frames sent to the peer.
  void incrementOutboundDataFrameCount() { ++outbound_data_frames_; }
  void incrementOpenedStreamCount() {
    ++opened_streams_;
    ++active_streams_;
  }
  void decrementActiveStreamCount() {
    ASSERT(active_streams_ > 0);
    if (active_streams_ > 0) {
      --active_streams_;
      if (use_active_streams_for_limits_) {
        if (inbound_priority_frames_ > max_inbound_priority_frames_per_stream_) {
          inbound_priority_frames_ -= max_inbound_priority_frames_per_stream_;
        } else {
          inbound_priority_frames_ = 0;
        }
        if (inbound_window_update_frames_ > 2) {
          inbound_window_update_frames_ -= 2;
        } else {
          inbound_window_update_frames_ = 0;
        }
      }
    }
  }

  Status checkOutboundFrameLimits();

  bool glitchScoreEnabled() const { return glitch_threshold_ != 0; }
  uint64_t glitchScore() const { return glitch_score_; }
  uint32_t glitchThreshold() const { return glitch_threshold_; }
  // Add `weight` to the glitch score, and return each action once. Only call this when
  // `glitchScoreEnabled()` is true.
  GlitchAction trackGlitch(uint32_t weight);
  // Track a HEADERS or CONTINUATION frame, and add to the glitch score when a header block ends
  // after more than four CONTINUATION frames and less than 1 KiB of block payload, the HEADERS
  // frame included, per CONTINUATION frame. Only call this when `glitchScoreEnabled()` is true.
  GlitchAction trackHeaderBlockFrame(uint8_t type, size_t length, bool end_headers);

  // ScopeTrackedObject
  void dumpState(std::ostream& os, int indent_level) const override;

private:
  void releaseOutboundFrame();
  void releaseOutboundControlFrame();
  Status checkInboundFrameLimits();

  Status status_;
  CodecStats& stats_;
  // This counter keeps track of the number of outbound frames of all types (these that were
  // buffered in the underlying connection but not yet written into the socket). If this counter
  // exceeds the `max_outbound_frames_' value the connection is terminated.
  uint32_t outbound_frames_ = 0;
  // Maximum number of outbound frames. Initialized from corresponding http2_protocol_options.
  // Default value is 10000.
  const uint32_t max_outbound_frames_;
  ReleasorProc frame_buffer_releasor_;

  // This counter keeps track of the number of outbound frames of types PING, SETTINGS and
  // RST_STREAM (these that were buffered in the underlying connection but not yet written into the
  // socket). If this counter exceeds the `max_outbound_control_frames_' value the connection is
  // terminated.
  uint32_t outbound_control_frames_ = 0;
  // Maximum number of outbound frames of types PING, SETTINGS and RST_STREAM. Initialized from
  // corresponding http2_protocol_options. Default value is 1000.
  const uint32_t max_outbound_control_frames_;
  ReleasorProc control_frame_buffer_releasor_;

  // This counter keeps track of the number of consecutive inbound frames of types HEADERS,
  // CONTINUATION and DATA with an empty payload and no end stream flag. If this counter exceeds
  // the `max_consecutive_inbound_frames_with_empty_payload_` value the connection is terminated.
  uint32_t consecutive_inbound_frames_with_empty_payload_ = 0;
  // Maximum number of consecutive inbound frames of types HEADERS, CONTINUATION and DATA without
  // a payload. Initialized from corresponding http2_protocol_options. Default value is 1.
  const uint32_t max_consecutive_inbound_frames_with_empty_payload_;

  // This counter keeps track of the number of opened streams.
  // For downstream connection this is incremented when the first HEADERS frame with the new
  // stream ID is received from the client.
  // For upstream connections this is incremented when the first HEADERS frame with the new
  // stream ID is sent to the upstream server.
  uint32_t opened_streams_ = 0;
  // This counter keeps track of the number of currently active streams.
  uint32_t active_streams_ = 0;
  // This counter keeps track of the number of inbound PRIORITY frames. If this counter exceeds
  // the value calculated using this formula:
  //
  //     max_inbound_priority_frames_per_stream_ * (1 + inbound_streams_)
  //
  // the connection is terminated.
  uint64_t inbound_priority_frames_ = 0;
  // Maximum number of inbound PRIORITY frames per stream. Initialized from corresponding
  // http2_protocol_options. Default value is 100.
  const uint32_t max_inbound_priority_frames_per_stream_;

  // This counter keeps track of the number of inbound WINDOW_UPDATE frames. If this counter exceeds
  // the value calculated using this formula:
  //
  //     1 + 2 * (inbound_streams_ +
  //              max_inbound_window_update_frames_per_data_frame_sent_ * outbound_data_frames_)
  //
  // the connection is terminated.
  uint64_t inbound_window_update_frames_ = 0;
  // This counter keeps track of the number of outbound DATA frames.
  uint64_t outbound_data_frames_ = 0;
  // Maximum number of inbound WINDOW_UPDATE frames per outbound DATA frame sent. Initialized
  // from corresponding http2_protocol_options. Default value is 10.
  const uint32_t max_inbound_window_update_frames_per_data_frame_sent_;

  const bool use_active_streams_for_limits_;

  // The glitch fields are ordered to pack. A threshold of 0 keeps no score.
  bool glitch_drain_sent_ = false;
  // The scores at which the connection closes and drains.
  const uint32_t glitch_threshold_;
  const uint32_t glitch_drain_score_;
  // The CONTINUATION frames of the header block being received.
  uint32_t header_block_continuation_frames_ = 0;
  uint64_t glitch_score_ = 0;
  // The payload bytes of the HEADERS and CONTINUATION frames of the header block being received.
  uint64_t header_block_length_ = 0;
};

} // namespace Http2
} // namespace Http
} // namespace Envoy

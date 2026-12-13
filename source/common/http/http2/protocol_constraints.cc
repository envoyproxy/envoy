#include "source/common/http/http2/protocol_constraints.h"

#include "source/common/common/assert.h"
#include "source/common/common/dump_state_utils.h"

namespace Envoy {
namespace Http {
namespace Http2 {

ProtocolConstraints::ProtocolConstraints(
    CodecStats& stats, const envoy::config::core::v3::Http2ProtocolOptions& http2_options,
    bool use_active_streams_for_limits, uint32_t glitch_threshold)
    : stats_(stats), max_outbound_frames_(http2_options.max_outbound_frames().value()),
      frame_buffer_releasor_([this]() { releaseOutboundFrame(); }),
      max_outbound_control_frames_(http2_options.max_outbound_control_frames().value()),
      control_frame_buffer_releasor_([this]() { releaseOutboundControlFrame(); }),
      max_consecutive_inbound_frames_with_empty_payload_(
          http2_options.max_consecutive_inbound_frames_with_empty_payload().value()),
      max_inbound_priority_frames_per_stream_(
          http2_options.max_inbound_priority_frames_per_stream().value()),
      max_inbound_window_update_frames_per_data_frame_sent_(
          http2_options.max_inbound_window_update_frames_per_data_frame_sent().value()),
      use_active_streams_for_limits_(use_active_streams_for_limits),
      glitch_threshold_(glitch_threshold),
      // At most `glitch_threshold`, so it fits.
      glitch_drain_score_(
          static_cast<uint32_t>((3 * static_cast<uint64_t>(glitch_threshold) + 1) / 4)) {}

ProtocolConstraints::ReleasorProc
ProtocolConstraints::incrementOutboundFrameCount(bool is_outbound_flood_monitored_control_frame) {
  ++outbound_frames_;
  stats_.outbound_frames_active_.set(outbound_frames_);
  if (is_outbound_flood_monitored_control_frame) {
    ++outbound_control_frames_;
    stats_.outbound_control_frames_active_.set(outbound_control_frames_);
  }
  return is_outbound_flood_monitored_control_frame ? control_frame_buffer_releasor_
                                                   : frame_buffer_releasor_;
}

void ProtocolConstraints::releaseOutboundFrame() {
  ASSERT(outbound_frames_ >= 1);
  --outbound_frames_;
  stats_.outbound_frames_active_.set(outbound_frames_);
}

void ProtocolConstraints::releaseOutboundControlFrame() {
  ASSERT(outbound_control_frames_ >= 1);
  --outbound_control_frames_;
  stats_.outbound_control_frames_active_.set(outbound_control_frames_);
  releaseOutboundFrame();
}

Status ProtocolConstraints::checkOutboundFrameLimits() {
  // Stop checking for further violations after the first failure.
  if (!status_.ok()) {
    return status_;
  }

  if (outbound_frames_ > max_outbound_frames_) {
    stats_.outbound_flood_.inc();
    return status_ = bufferFloodError("Too many frames in the outbound queue.");
  }
  if (outbound_control_frames_ > max_outbound_control_frames_) {
    stats_.outbound_control_flood_.inc();
    return status_ = bufferFloodError("Too many control frames in the outbound queue.");
  }
  return okStatus();
}

Status ProtocolConstraints::trackInboundFrame(uint8_t type, bool end_stream, bool is_empty) {
  switch (type) {
  case OGHTTP2_HEADERS_FRAME_TYPE:
  case OGHTTP2_CONTINUATION_FRAME_TYPE:
  case OGHTTP2_DATA_FRAME_TYPE:
    // Track frames with an empty payload and no end stream flag.
    if (is_empty && !end_stream) {
      consecutive_inbound_frames_with_empty_payload_++;
    } else {
      consecutive_inbound_frames_with_empty_payload_ = 0;
    }
    break;
  case OGHTTP2_PRIORITY_FRAME_TYPE:
    inbound_priority_frames_++;
    break;
  case OGHTTP2_WINDOW_UPDATE_FRAME_TYPE:
    inbound_window_update_frames_++;
    break;
  default:
    break;
  }

  status_.Update(checkInboundFrameLimits());
  return status_;
}

Status ProtocolConstraints::checkInboundFrameLimits() {
  // Stop checking for further violations after the first failure.
  if (!status_.ok()) {
    return status_;
  }

  if (consecutive_inbound_frames_with_empty_payload_ >
      max_consecutive_inbound_frames_with_empty_payload_) {
    stats_.inbound_empty_frames_flood_.inc();
    return inboundFramesWithEmptyPayloadError();
  }

  if (inbound_priority_frames_ >
      static_cast<uint64_t>(max_inbound_priority_frames_per_stream_) *
          (1 + (use_active_streams_for_limits_ ? active_streams_ : opened_streams_))) {
    stats_.inbound_priority_frames_flood_.inc();
    return bufferFloodError("Too many PRIORITY frames");
  }

  if (inbound_window_update_frames_ >
      5 + 2 * ((use_active_streams_for_limits_ ? active_streams_ : opened_streams_) +
               max_inbound_window_update_frames_per_data_frame_sent_ * outbound_data_frames_)) {
    stats_.inbound_window_update_frames_flood_.inc();
    return bufferFloodError("Too many WINDOW_UPDATE frames");
  }

  return okStatus();
}

ProtocolConstraints::GlitchAction ProtocolConstraints::trackGlitch(uint32_t weight) {
  ASSERT(glitchScoreEnabled());
  // The connection is already closing.
  if (glitch_score_ >= glitch_threshold_) {
    return GlitchAction::None;
  }
  glitch_score_ += weight;
  if (glitch_score_ >= glitch_threshold_) {
    stats_.glitch_flood_.inc();
    return GlitchAction::Close;
  }
  if (!glitch_drain_sent_ && glitch_score_ >= glitch_drain_score_) {
    glitch_drain_sent_ = true;
    return GlitchAction::Drain;
  }
  return GlitchAction::None;
}

ProtocolConstraints::GlitchAction
ProtocolConstraints::trackHeaderBlockFrame(uint8_t type, size_t length, bool end_headers) {
  ASSERT(type == OGHTTP2_HEADERS_FRAME_TYPE || type == OGHTTP2_CONTINUATION_FRAME_TYPE);
  if (type == OGHTTP2_HEADERS_FRAME_TYPE) {
    header_block_continuation_frames_ = 0;
    header_block_length_ = 0;
  } else {
    ++header_block_continuation_frames_;
  }
  header_block_length_ += length;
  if (!end_headers) {
    return GlitchAction::None;
  }
  // A client splits a large header block into frames of nearly the maximum frame size, so many
  // small frames point to a peer that spends the codec's per-frame work on purpose. Weigh one
  // glitch per 16 CONTINUATION frames, as HAProxy does.
  const uint64_t fragments = header_block_continuation_frames_;
  if (fragments <= 4 || fragments <= header_block_length_ / 1024) {
    return GlitchAction::None;
  }
  return trackGlitch(static_cast<uint32_t>((fragments + 15) / 16));
}

void ProtocolConstraints::dumpState(std::ostream& os, int indent_level) const {
  const char* spaces = spacesForLevel(indent_level);

  os << spaces << "ProtocolConstraints " << this << DUMP_MEMBER(outbound_frames_)
     << DUMP_MEMBER(max_outbound_frames_) << DUMP_MEMBER(outbound_control_frames_)
     << DUMP_MEMBER(max_outbound_control_frames_)
     << DUMP_MEMBER(consecutive_inbound_frames_with_empty_payload_)
     << DUMP_MEMBER(max_consecutive_inbound_frames_with_empty_payload_)
     << DUMP_MEMBER(opened_streams_) << DUMP_MEMBER(active_streams_)
     << DUMP_MEMBER(inbound_priority_frames_)
     << DUMP_MEMBER(max_inbound_priority_frames_per_stream_)
     << DUMP_MEMBER(inbound_window_update_frames_) << DUMP_MEMBER(outbound_data_frames_)
     << DUMP_MEMBER(max_inbound_window_update_frames_per_data_frame_sent_)
     << DUMP_MEMBER(glitch_score_) << DUMP_MEMBER(glitch_threshold_)
     << DUMP_MEMBER(glitch_drain_score_) << DUMP_MEMBER(glitch_drain_sent_)
     << DUMP_MEMBER(header_block_continuation_frames_) << DUMP_MEMBER(header_block_length_) << '\n';
}

} // namespace Http2
} // namespace Http
} // namespace Envoy

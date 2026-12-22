#include "source/common/router/upstream_codec_filter.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "envoy/event/dispatcher.h"
#include "envoy/event/timer.h"
#include "envoy/grpc/status.h"
#include "envoy/http/header_map.h"

#include "source/common/common/assert.h"
#include "source/common/common/dump_state_utils.h"
#include "source/common/common/empty_string.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/notification.h"
#include "source/common/common/scope_tracker.h"
#include "source/common/common/utility.h"
#include "source/common/grpc/common.h"
#include "source/common/http/codes.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/headers.h"
#include "source/common/http/message_impl.h"
#include "source/common/http/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/upstream/host_utility.h"

namespace Envoy {
namespace Router {

UpstreamCodecFilter::ScopedEncodingTracker::ScopedEncodingTracker(UpstreamCodecFilter* filter)
    : filter_(filter) {
  filter_->calling_encode_ = true;
}

UpstreamCodecFilter::ScopedEncodingTracker::~ScopedEncodingTracker() {
  filter_->calling_encode_ = false;
}

// Upstream HTTP filter local replies reset the upstream stream before the local reply is encoded
// back through the upstream filter chain, so the watermark callbacks below may fire after the
// upstream has been cleared.
void UpstreamCodecFilter::onBelowWriteBufferLowWatermark() {
  // Absorb lows matching highs that arrived while no upstream stream existed (pre-onPoolReady or
  // post-clearRequestEncoder) first, so they do not decrement upstream_read_disable_count_ and
  // prematurely resume upstream reads that are still paused by another active high watermark.
  if (unapplied_high_watermarks_ > 0) {
    --unapplied_high_watermarks_;
    return;
  }
  // Skip if the upstream stream has already been cleared (e.g. during reset/teardown) or no
  // readDisable(true) is currently applied, avoiding null dereferences and unmatched resumes.
  auto upstream = callbacks_->upstreamCallbacks()->upstream();
  if (!upstream.has_value() || upstream_read_disable_count_ == 0) {
    return;
  }
  --upstream_read_disable_count_;
  if (const auto cluster_info = callbacks_->upstreamCallbacks()->upstreamClusterInfo()) {
    cluster_info->trafficStats()->upstream_flow_control_resumed_reading_total_.inc();
  }
  // Balance a prior readDisable(true); the codec (H2/H3) or underlying Network::Connection (H1)
  // resumes upstream reads once all active readDisable(true) calls have been balanced.
  upstream->readDisable(false);
}

void UpstreamCodecFilter::onAboveWriteBufferHighWatermark() {
  // Upstream encoder filters can raise a high watermark before onPoolReady() attaches the upstream
  // stream (or after clearRequestEncoder() clears it). Record it as unapplied so its matching low
  // is absorbed later instead of unwinding an active readDisable(true).
  auto upstream = callbacks_->upstreamCallbacks()->upstream();
  if (!upstream.has_value()) {
    ++unapplied_high_watermarks_;
    return;
  }
  // UpstreamCodecFilter is the sole owner of upstream->readDisable() and these stats so downstream
  // backpressure and upstream encoder backpressure compose without double-pausing or
  // double-counting.
  if (const auto cluster_info = callbacks_->upstreamCallbacks()->upstreamClusterInfo()) {
    cluster_info->trafficStats()->upstream_flow_control_paused_reading_total_.inc();
  }
  ++upstream_read_disable_count_;
  // Pause reads from upstream. If called multiple times, either the codec (H2/H3) or the
  // underlying Network::Connection (H1) handles reference counting.
  upstream->readDisable(true);
}

void UpstreamCodecFilter::onDestroy() {
  reportOutcomeWithoutResponseToLbPolicyData();
  callbacks_->removeDownstreamWatermarkCallbacks(*this);
  // An upstream filter ended the response before the codec saw end of stream. Reset the codec
  // stream so it drops its callbacks into the soon-to-be-freed GenericUpstream.
  if (!codec_stream_complete_ && callbacks_->upstreamCallbacks().has_value()) {
    if (auto upstream = callbacks_->upstreamCallbacks()->upstream(); upstream.has_value()) {
      ENVOY_STREAM_LOG(debug, "resetting unfinished upstream codec stream on filter destroy",
                       *callbacks_);
      codec_stream_complete_ = true;
      upstream->resetStream();
    }
  }
}

void UpstreamCodecFilter::onUpstreamConnectionEstablished() {
  if (latched_end_stream_.has_value()) {
    const bool end_stream = *latched_end_stream_;
    latched_end_stream_.reset();
    Http::FilterHeadersStatus status = decodeHeaders(*latched_headers_, end_stream);
    if (status == Http::FilterHeadersStatus::Continue) {
      callbacks_->continueDecoding();
    }
  }
}

// This is the last stop in the filter chain: take the headers and ship them to the codec.
Http::FilterHeadersStatus UpstreamCodecFilter::decodeHeaders(Http::RequestHeaderMap& headers,
                                                             bool end_stream) {
  ASSERT(callbacks_->upstreamCallbacks());
  if (!callbacks_->upstreamCallbacks()->upstream()) {
    latched_headers_ = headers;
    latched_end_stream_ = end_stream;
    return Http::FilterHeadersStatus::StopAllIterationAndWatermark;
  }

  ENVOY_STREAM_LOG(trace, "proxying headers", *callbacks_);
  Http::Status status;
  {
    ScopedEncodingTracker tracker(this);
    status = callbacks_->upstreamCallbacks()->upstream()->encodeHeaders(headers, end_stream);
  }
  if (!status.ok() || deferred_reset_.has_value()) {
    // It is possible that encodeHeaders() fails. This can happen if filters or other extensions
    // erroneously remove required headers.
    callbacks_->upstreamCallbacks()->localReplyStreamInfo().setResponseFlag(
        StreamInfo::CoreResponseFlag::DownstreamProtocolError);
    const std::string details =
        !deferred_reset_.has_value()
            ? absl::StrCat(
                  StreamInfo::ResponseCodeDetails::get().FilterRemovedRequiredRequestHeaders, "{",
                  StringUtil::replaceAllEmptySpace(status.message()), "}")
            : absl::StrCat(StreamInfo::ResponseCodeDetails::get().EarlyUpstreamReset, "{",
                           StringUtil::replaceAllEmptySpace(deferredResetDetails()), "}");
    deferred_reset_.reset();
    callbacks_->sendLocalReply(Http::Code::ServiceUnavailable, status.message(), nullptr,
                               std::nullopt, details);
    return Http::FilterHeadersStatus::StopIteration;
  }
  upstreamTiming().onFirstUpstreamTxByteSent(callbacks_->dispatcher().timeSource());

  if (end_stream) {
    upstreamTiming().onLastUpstreamTxByteSent(callbacks_->dispatcher().timeSource());
  }
  if (callbacks_->upstreamCallbacks()->pausedForConnect()) {
    return Http::FilterHeadersStatus::StopAllIterationAndWatermark;
  } else if (callbacks_->upstreamCallbacks()->pausedForWebsocketUpgrade()) {
    return Http::FilterHeadersStatus::StopAllIterationAndWatermark;
  } else if (callbacks_->upstreamCallbacks()->pausedForGenericUpgrade()) {
    return Http::FilterHeadersStatus::StopAllIterationAndWatermark;
  }
  return Http::FilterHeadersStatus::Continue;
}

// This is the last stop in the filter chain: take the data and ship it to the codec.
Http::FilterDataStatus UpstreamCodecFilter::decodeData(Buffer::Instance& data, bool end_stream) {
  ASSERT(!callbacks_->upstreamCallbacks()->pausedForConnect());
  ENVOY_STREAM_LOG(trace, "proxying {} bytes", *callbacks_, data.length());
  callbacks_->upstreamCallbacks()->upstreamStreamInfo().addBytesSent(data.length());
  // TODO(alyssawilk) test intermediate filters calling continue.
  {
    ScopedEncodingTracker tracker(this);
    callbacks_->upstreamCallbacks()->upstream()->encodeData(data, end_stream);
  }

  if (maybeHandleDeferredReset()) {
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }

  if (end_stream) {
    upstreamTiming().onLastUpstreamTxByteSent(callbacks_->dispatcher().timeSource());
  }
  return Http::FilterDataStatus::Continue;
}

// This is the last stop in the filter chain: take the trailers and ship them to the codec.
Http::FilterTrailersStatus UpstreamCodecFilter::decodeTrailers(Http::RequestTrailerMap& trailers) {
  ASSERT(!callbacks_->upstreamCallbacks()->pausedForConnect());
  ENVOY_STREAM_LOG(trace, "proxying trailers", *callbacks_);
  {
    ScopedEncodingTracker tracker(this);
    callbacks_->upstreamCallbacks()->upstream()->encodeTrailers(trailers);
  }

  if (maybeHandleDeferredReset()) {
    return Http::FilterTrailersStatus::StopIteration;
  }

  upstreamTiming().onLastUpstreamTxByteSent(callbacks_->dispatcher().timeSource());
  return Http::FilterTrailersStatus::Continue;
}

// This is the last stop in the filter chain: take the metadata and ship them to the codec.
Http::FilterMetadataStatus UpstreamCodecFilter::decodeMetadata(Http::MetadataMap& metadata_map) {
  ASSERT(!callbacks_->upstreamCallbacks()->pausedForConnect());
  ENVOY_STREAM_LOG(trace, "proxying metadata", *callbacks_);
  Http::MetadataMapVector metadata_map_vector;
  metadata_map_vector.emplace_back(std::make_unique<Http::MetadataMap>(metadata_map));
  {
    ScopedEncodingTracker tracker(this);
    callbacks_->upstreamCallbacks()->upstream()->encodeMetadata(metadata_map_vector);
  }

  if (maybeHandleDeferredReset()) {
    return Http::FilterMetadataStatus::StopIterationForLocalReply;
  }

  return Http::FilterMetadataStatus::Continue;
}

void UpstreamCodecFilter::onHostSelected(const Upstream::HostDescriptionConstSharedPtr& host) {
  host_receives_upstream_request_outcome_ =
      Upstream::HostUtility::receivesUpstreamRequestOutcome(*host);
}

Upstream::HostDescriptionConstSharedPtr UpstreamCodecFilter::upstreamRequestOutcomeHost() {
  if (!host_receives_upstream_request_outcome_) {
    return nullptr;
  }
  return callbacks_->upstreamCallbacks()->upstreamStreamInfo().upstreamInfo()->upstreamHost();
}

void UpstreamCodecFilter::reportResponseToLbPolicyData(const Http::ResponseHeaderMap& headers) {
  const Upstream::HostDescriptionConstSharedPtr host = upstreamRequestOutcomeHost();
  if (host == nullptr) {
    return;
  }
  const uint64_t response_code = Http::Utility::getResponseStatus(headers);
  if (Http::CodeUtility::is1xx(response_code) &&
      response_code != enumToInt(Http::Code::SwitchingProtocols)) {
    return;
  }
  final_response_headers_received_ = true;
  const StreamInfo::UpstreamTiming& timing = upstreamTiming();
  // The TCP and UDP upstreams synthesize their response before the codec sends the request headers,
  // so that response is not the host's.
  if (!timing.first_upstream_tx_byte_sent_.has_value()) {
    return;
  }
  // Timing from the last request byte keeps a slow upload from counting against the host. A
  // response that arrives before the whole request was sent is timed from the request headers.
  const MonotonicTime request_sent_time =
      timing.last_upstream_tx_byte_sent_.value_or(timing.first_upstream_tx_byte_sent_.value());
  Upstream::HostUtility::reportUpstreamRequestOutcome(
      *host,
      {response_code, std::chrono::duration_cast<std::chrono::nanoseconds>(
                          timing.first_upstream_rx_byte_received_.value() - request_sent_time)});
}

void UpstreamCodecFilter::reportOutcomeWithoutResponseToLbPolicyData() {
  // The codecs pass an informational status they do not handle, such as 105, as response headers,
  // which stamps the response timing. So only this flag says whether final response headers
  // arrived.
  if (!host_receives_upstream_request_outcome_ || final_response_headers_received_) {
    return;
  }
  const OptRef<Http::UpstreamStreamFilterCallbacks> upstream_callbacks =
      callbacks_->upstreamCallbacks();
  const StreamInfo::UpstreamTiming& timing = upstreamTiming();
  // A CONNECT or upgrade request holds its body until the host answers, so its headers are the
  // whole request the host can get before then.
  const std::optional<MonotonicTime>& request_sent_time =
      upstream_callbacks->pausedForConnect() || upstream_callbacks->pausedForWebsocketUpgrade() ||
              upstream_callbacks->pausedForGenericUpgrade()
          ? timing.first_upstream_tx_byte_sent_
          : timing.last_upstream_tx_byte_sent_;
  // An attempt that ended before the whole request was sent, such as on an upstream filter local
  // reply, a client disconnect or a host reset during the upload, is not reported, since its time
  // would include the rest of the upload.
  if (!request_sent_time.has_value()) {
    return;
  }
  Upstream::HostUtility::reportUpstreamRequestOutcome(
      *upstreamRequestOutcomeHost(), {std::nullopt, std::chrono::duration_cast<std::chrono::nanoseconds>(
                                callbacks_->dispatcher().timeSource().monotonicTime() -
                                request_sent_time.value())});
}

bool UpstreamCodecFilter::maybeHandleDeferredReset() {
  if (!deferred_reset_.has_value()) {
    return false;
  }
  Http::StreamResetReason reason = deferred_reset_->reason;
  std::string failure_reason = deferred_reset_->transport_failure_reason;
  if (reason == Http::StreamResetReason::LocalReset) {
    absl::StrAppend(&failure_reason, "|codec_error");
  }
  deferred_reset_.reset();
  callbacks_->resetStream(reason, failure_reason);
  return true;
}

std::string UpstreamCodecFilter::deferredResetDetails() const {
  if (!deferred_reset_.has_value()) {
    return "";
  }
  if (deferred_reset_->transport_failure_reason.empty()) {
    return Http::Utility::resetReasonToString(deferred_reset_->reason);
  }
  return absl::StrCat(Http::Utility::resetReasonToString(deferred_reset_->reason), "|",
                      deferred_reset_->transport_failure_reason);
}

// Store the callbacks from the UpstreamFilterManager, for sending the response to.
void UpstreamCodecFilter::setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) {
  callbacks_ = &callbacks;
  callbacks_->addDownstreamWatermarkCallbacks(*this);
  callbacks_->upstreamCallbacks()->addUpstreamCallbacks(*this);
  callbacks_->upstreamCallbacks()->setUpstreamToDownstream(bridge_);
}

// This is the response 1xx headers arriving from the codec. Send them through the filter manager.
void UpstreamCodecFilter::CodecBridge::decode1xxHeaders(Http::ResponseHeaderMapPtr&& headers) {
  // The filter manager can not handle more than 1 1xx header, so only forward
  // the first one.
  if (!seen_1xx_headers_) {
    seen_1xx_headers_ = true;
    filter_.callbacks_->encode1xxHeaders(std::move(headers));
  }
}

// This is the response headers arriving from the codec. Send them through the filter manager.
void UpstreamCodecFilter::CodecBridge::decodeHeaders(Http::ResponseHeaderMapPtr&& headers,
                                                     bool end_stream) {
  filter_.codec_stream_complete_ |= end_stream;
  // TODO(rodaine): This is actually measuring after the headers are parsed and not the first
  // byte.
  filter_.upstreamTiming().onFirstUpstreamRxByteReceived(
      filter_.callbacks_->dispatcher().timeSource());
  filter_.reportResponseToLbPolicyData(*headers);

  if (filter_.callbacks_->upstreamCallbacks()->pausedForConnect() &&
      ((Http::CodeUtility::is2xx(Http::Utility::getResponseStatus(*headers))))) {
    filter_.callbacks_->upstreamCallbacks()->setPausedForConnect(false);
    filter_.callbacks_->continueDecoding();
  }

  if (filter_.callbacks_->upstreamCallbacks()->pausedForGenericUpgrade()) {
    const uint64_t status = Http::Utility::getResponseStatus(*headers);
    const auto protocol = filter_.callbacks_->upstreamCallbacks()->upstreamStreamInfo().protocol();
    if (status == static_cast<uint64_t>(Http::Code::SwitchingProtocols) ||
        (protocol.has_value() && protocol.value() != Envoy::Http::Protocol::Http11 &&
         Http::CodeUtility::is2xx(status))) {
      filter_.callbacks_->upstreamCallbacks()->setPausedForGenericUpgrade(false);
      filter_.callbacks_->continueDecoding();
    }
  }

  if (filter_.callbacks_->upstreamCallbacks()->pausedForWebsocketUpgrade()) {
    const uint64_t status = Http::Utility::getResponseStatus(*headers);
    const auto protocol = filter_.callbacks_->upstreamCallbacks()->upstreamStreamInfo().protocol();
    if (status == static_cast<uint64_t>(Http::Code::SwitchingProtocols) ||
        (protocol.has_value() && protocol.value() != Envoy::Http::Protocol::Http11)) {
      // handshake is finished and continue the data processing.
      filter_.callbacks_->upstreamCallbacks()->setPausedForWebsocketUpgrade(false);
      // Disable the route timeout since the websocket upgrade completed successfully
      filter_.callbacks_->upstreamCallbacks()->disableRouteTimeoutForWebsocketUpgrade();
      // Disable per-try timeouts since the websocket upgrade completed successfully
      filter_.callbacks_->upstreamCallbacks()->disablePerTryTimeoutForWebsocketUpgrade();
      filter_.callbacks_->continueDecoding();
    } else if (status >= 400) {
      maybeEndDecode(end_stream);
      const bool has_upgrade_header = (headers->Upgrade() != nullptr);
      const bool has_connection_upgrade =
          (headers->Connection() != nullptr &&
           Envoy::StringUtil::caseFindToken(headers->getConnectionValue(), ",",
                                            Http::Headers::get().ConnectionValues.Upgrade));
      const bool strip_upgrade_header = Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.strip_upgrade_header_on_failed_websocket_upgrades");
      if (has_upgrade_header) {
        ENVOY_NOTIFICATION("failed_websocket_upgrades_has_upgrade_header",
                           "Websocket upgrade failed handshake but has upgrade header present");
        if (strip_upgrade_header) {
          headers->removeUpgrade();
        }
      }
      if (has_connection_upgrade) {
        ENVOY_NOTIFICATION("failed_websocket_upgrades_has_connection_upgrade_present",
                           "WebSocket upgrade failed handshake but has connection header present");
        if (strip_upgrade_header) {
          Http::Utility::removeConnectionUpgrade(
              *headers,
              Envoy::StringUtil::CaseUnorderedSet{Http::Headers::get().ConnectionValues.Upgrade});
        }
      }
      filter_.callbacks_->encodeHeaders(std::move(headers), end_stream,
                                        StreamInfo::ResponseCodeDetails::get().ViaUpstream);
      return;
    } else {
      // Other status, e.g., 200, indicate a failed handshake, Envoy as a proxy will proxy
      // back the response header to downstream and then close the request, since WebSocket
      // just needs headers for handshake per RFC-6455. Note: HTTP/2 200 will be normalized to
      // 101 before this point in codec and this patch will skip this scenario from the above
      // proto check.
      filter_.callbacks_->sendLocalReply(
          static_cast<Envoy::Http::Code>(status), "",
          [&headers](Http::ResponseHeaderMap& local_headers) {
            headers->iterate([&local_headers](const Envoy::Http::HeaderEntry& header) {
              local_headers.addCopy(Http::LowerCaseString(header.key().getStringView()),
                                    header.value().getStringView());
              return Envoy::Http::HeaderMap::Iterate::Continue;
            });
          },
          std::nullopt, StreamInfo::ResponseCodeDetails::get().WebsocketHandshakeUnsuccessful);
      return;
    }
  }

  maybeEndDecode(end_stream);
  filter_.callbacks_->encodeHeaders(std::move(headers), end_stream,
                                    StreamInfo::ResponseCodeDetails::get().ViaUpstream);
}

// This is response data arriving from the codec. Send it through the filter manager.
void UpstreamCodecFilter::CodecBridge::decodeData(Buffer::Instance& data, bool end_stream) {
  filter_.codec_stream_complete_ |= end_stream;
  // Record the time when the first byte of response body is received.
  if (!first_body_rx_recorded_) {
    first_body_rx_recorded_ = true;
    filter_.upstreamTiming().onFirstUpstreamRxBodyByteReceived(
        filter_.callbacks_->dispatcher().timeSource());
  }

  maybeEndDecode(end_stream);
  filter_.callbacks_->encodeData(data, end_stream);
}

// This is response trailers arriving from the codec. Send them through the filter manager.
void UpstreamCodecFilter::CodecBridge::decodeTrailers(Http::ResponseTrailerMapPtr&& trailers) {
  filter_.codec_stream_complete_ = true;
  maybeEndDecode(true);
  filter_.callbacks_->encodeTrailers(std::move(trailers));
}

// This is response metadata arriving from the codec. Send it through the filter manager.
void UpstreamCodecFilter::CodecBridge::decodeMetadata(Http::MetadataMapPtr&& metadata_map) {
  filter_.callbacks_->encodeMetadata(std::move(metadata_map));
}

void UpstreamCodecFilter::CodecBridge::dumpState(std::ostream& os, int indent_level) const {
  filter_.callbacks_->upstreamCallbacks()->dumpState(os, indent_level);
}

void UpstreamCodecFilter::CodecBridge::maybeEndDecode(bool end_stream) {
  if (end_stream) {
    filter_.upstreamTiming().onLastUpstreamRxByteReceived(
        filter_.callbacks_->dispatcher().timeSource());
  }
}

void UpstreamCodecFilter::CodecBridge::onResetStream(Http::StreamResetReason reason,
                                                     absl::string_view transport_failure_reason) {
  filter_.codec_stream_complete_ = true;
  if (filter_.calling_encode_) {
    filter_.deferred_reset_ = {reason, std::string(transport_failure_reason)};
    return;
  }

  std::string failure_reason(transport_failure_reason);
  if (reason == Http::StreamResetReason::LocalReset) {
    failure_reason = absl::StrCat(transport_failure_reason, "|codec_error");
  }
  filter_.callbacks_->resetStream(reason, failure_reason);
}

REGISTER_FACTORY(UpstreamCodecFilterFactory,
                 Server::Configuration::UpstreamHttpFilterConfigFactory);

class DefaultUpstreamHttpFilterChainFactory : public Http::FilterChainFactory {
public:
  DefaultUpstreamHttpFilterChainFactory()
      : factory_([](Http::FilterChainFactoryCallbacks& callbacks) -> void {
          callbacks.addStreamDecoderFilter(std::make_shared<UpstreamCodecFilter>());
        }) {}

  bool createFilterChain(Http::FilterChainFactoryCallbacks& callbacks) const override {
    callbacks.setFilterConfigName("envoy.filters.http.upstream_codec");
    factory_(callbacks);
    return true;
  }
  bool createUpgradeFilterChain(absl::string_view, const UpgradeMap*,
                                Http::FilterChainFactoryCallbacks&) const override {
    // Upgrade filter chains not yet supported for upstream HTTP filters.
    return false;
  }

private:
  mutable Http::FilterFactoryCb factory_;
};

const Http::FilterChainFactory& defaultUpstreamHttpFilterChainFactory() {
  CONSTRUCT_ON_FIRST_USE(DefaultUpstreamHttpFilterChainFactory);
}

} // namespace Router
} // namespace Envoy

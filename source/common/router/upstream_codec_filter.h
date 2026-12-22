#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.h"
#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.validate.h"
#include "envoy/http/conn_pool.h"
#include "envoy/http/filter.h"

#include "source/common/common/logger.h"
#include "source/common/config/well_known_names.h"
#include "source/common/router/upstream_to_downstream_impl_base.h"
#include "source/common/runtime/runtime_features.h"
#include "source/extensions/filters/http/common/factory_base.h"

#include "absl/status/status.h"

namespace Envoy {
namespace Router {

// This is the last filter in the upstream HTTP filter chain.
// It takes request headers/body/data from the filter manager and encodes them to the upstream
// codec. It also registers the CodecBridge with the upstream stream, and takes response
// headers/body/data from the upstream stream and sends them to the filter manager. It reports each
// attempt's outcome to the host's LB policy data here, since upstream HTTP filters can hold or
// replace the host's response headers before the router sees them.
class UpstreamCodecFilter : public Http::StreamDecoderFilter,
                            public Logger::Loggable<Logger::Id::router>,
                            public Http::DownstreamWatermarkCallbacks,
                            public Http::UpstreamCallbacks {
public:
  UpstreamCodecFilter() : bridge_(*this) {}

  // Http::DownstreamWatermarkCallbacks
  void onBelowWriteBufferLowWatermark() override;
  void onAboveWriteBufferHighWatermark() override;

  // UpstreamCallbacks
  void onHostSelected(const Upstream::HostDescriptionConstSharedPtr& host) override;
  void onUpstreamConnectionEstablished() override;

  // Http::StreamFilterBase
  void onDestroy() override;

  // Http::StreamDecoderFilter
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap& headers,
                                          bool end_stream) override;
  Http::FilterDataStatus decodeData(Buffer::Instance& data, bool end_stream) override;
  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap& trailers) override;
  Http::FilterMetadataStatus decodeMetadata(Http::MetadataMap& metadata_map) override;
  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) override;

  // This bridge connects the upstream stream to the filter manager.
  class CodecBridge : public UpstreamToDownstreamImplBase {
  public:
    CodecBridge(UpstreamCodecFilter& filter) : filter_(filter) {}
    void decode1xxHeaders(Http::ResponseHeaderMapPtr&& headers) override;
    void decodeHeaders(Http::ResponseHeaderMapPtr&& headers, bool end_stream) override;
    void decodeData(Buffer::Instance& data, bool end_stream) override;
    void decodeTrailers(Http::ResponseTrailerMapPtr&& trailers) override;
    void decodeMetadata(Http::MetadataMapPtr&&) override;
    void dumpState(std::ostream& os, int indent_level) const override;
    void onResetStream(Http::StreamResetReason reason,
                       absl::string_view transport_failure_reason) override;

    void onAboveWriteBufferHighWatermark() override {
      filter_.callbacks_->onDecoderFilterAboveWriteBufferHighWatermark();
    }
    void onBelowWriteBufferLowWatermark() override {
      filter_.callbacks_->onDecoderFilterBelowWriteBufferLowWatermark();
    }
    // UpstreamToDownstream
    const Route& route() const override { return *filter_.callbacks_->route(); }
    OptRef<const Network::Connection> connection() const override {
      return filter_.callbacks_->connection();
    }
    const Http::ConnectionPool::Instance::StreamOptions& upstreamStreamOptions() const override {
      return filter_.callbacks_->upstreamCallbacks()->upstreamStreamOptions();
    }
    // Reaches the downstream stream's WebTransport session (via the upstream filter callbacks,
    // which delegate to the router's downstream StreamDecoderFilterCallbacks) so the upstream codec
    // can bridge it to the upstream session.
    OptRef<Http::WebTransportSession> downstreamWebTransportSession() override {
      return filter_.callbacks_->upstreamCallbacks()->downstreamWebTransportSession();
    }

  private:
    void maybeEndDecode(bool end_stream);
    bool seen_1xx_headers_{};
    bool first_body_rx_recorded_{};
    UpstreamCodecFilter& filter_;
  };
  Http::StreamDecoderFilterCallbacks* callbacks_;
  CodecBridge bridge_;
  OptRef<Http::RequestHeaderMap> latched_headers_;
  struct DeferredReset {
    Http::StreamResetReason reason;
    std::string transport_failure_reason;
  };
  std::optional<DeferredReset> deferred_reset_;
  std::optional<bool> latched_end_stream_;
  // Keep small members (bools and enums) at the end of class, to reduce alignment overhead.
  bool calling_encode_ = false;
  // True once the codec delivered end of stream or reset; the stream must not be touched after.
  bool codec_stream_complete_ = false;
  // Whether LB policy data of the attempt's host receives upstream request outcomes. When it does
  // not, the attempt skips the host lookup that a report needs.
  bool host_receives_upstream_request_outcome_ = false;
  // True once final response headers reached the codec bridge for an attempt whose host receives
  // upstream request outcomes, reported or not.
  bool final_response_headers_received_ = false;

private:
  struct ScopedEncodingTracker {
    ScopedEncodingTracker(UpstreamCodecFilter* filter);
    ~ScopedEncodingTracker();
    UpstreamCodecFilter* filter_;
  };

  StreamInfo::UpstreamTiming& upstreamTiming() {
    return callbacks_->upstreamCallbacks()->upstreamStreamInfo().upstreamInfo()->upstreamTiming();
  }
  // Returns the attempt's host when its LB policy data receives upstream request outcomes, and null
  // otherwise.
  Upstream::HostDescriptionConstSharedPtr upstreamRequestOutcomeHost();
  // Reports the host's final response headers to the host's LB policy data before upstream HTTP
  // filters can hold or replace them.
  void reportResponseToLbPolicyData(const Http::ResponseHeaderMap& headers);
  // Reports an attempt that sent its whole request and ended without final response headers to
  // the host's LB policy data.
  void reportOutcomeWithoutResponseToLbPolicyData();
  bool maybeHandleDeferredReset();
  std::string deferredResetDetails() const;
  // Number of readDisable(true) calls applied to the upstream stream by this filter.
  uint32_t upstream_read_disable_count_{0};
  // High watermarks observed while no upstream stream existed (pre-onPoolReady or post-clear), so
  // their matching low watermarks do not prematurely undo active readDisable(true) calls.
  uint32_t unapplied_high_watermarks_{0};
};

class UpstreamCodecFilterFactory
    : public Extensions::HttpFilters::Common::UnifiedFactoryBase<
          envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec> {
public:
  UpstreamCodecFilterFactory() : UnifiedFactoryBase("envoy.filters.http.upstream_codec") {}

  std::string category() const override { return "envoy.filters.http.upstream"; }
  absl::StatusOr<Http::FilterFactoryCb> createHttpFilterFactoryFromProtoTyped(
      const envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec&,
      Server::Configuration::ServerFactoryContext&,
      Server::Configuration::ExtraFactoryContext&) override {
    return [](Http::FilterChainFactoryCallbacks& callbacks) -> void {
      callbacks.addStreamDecoderFilter(std::make_shared<UpstreamCodecFilter>());
    };
  }
  bool isTerminalFilterByProtoTyped(
      const envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec&,
      Server::Configuration::ServerFactoryContext&) override {
    return true;
  }
};

DECLARE_FACTORY(UpstreamCodecFilterFactory);

const Http::FilterChainFactory& defaultUpstreamHttpFilterChainFactory();

} // namespace Router
} // namespace Envoy

#pragma once

#include "envoy/event/dispatcher.h"
#include "envoy/http/filter.h"
#include "envoy/http/header_map.h"
#include "envoy/server/filter_config.h"

#include "source/common/json/json_loader.h"
#include "source/extensions/filters/http/common/pass_through_filter.h"
#include "source/extensions/filters/http/composite/action.h"
#include "source/extensions/filters/http/composite/factory_wrapper.h"

#include "absl/container/flat_hash_map.h"
#include "absl/types/variant.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Composite {

constexpr absl::string_view MatchedActionsFilterStateKey =
    "envoy.extensions.filters.http.composite.matched_actions";

class CompositePerRouteConfig : public Router::RouteSpecificFilterConfig {
public:
  CompositePerRouteConfig(Matcher::MatchTreeSharedPtr<Envoy::Http::HttpMatchingData> match_tree,
                          Event::Dispatcher& main_dispatcher)
      : main_dispatcher_(main_dispatcher), match_tree_(std::move(match_tree)) {}
  ~CompositePerRouteConfig() override;

  const Matcher::MatchTreeSharedPtr<Envoy::Http::HttpMatchingData>& matchTree() const {
    return match_tree_;
  }

private:
  Event::Dispatcher& main_dispatcher_;
  Matcher::MatchTreeSharedPtr<Envoy::Http::HttpMatchingData> match_tree_;
};

struct FactoryCallbacksWrapper;

#define ALL_COMPOSITE_FILTER_STATS(COUNTER)                                                        \
  COUNTER(filter_delegation_error)                                                                 \
  COUNTER(filter_delegation_success)

struct FilterStats {
  ALL_COMPOSITE_FILTER_STATS(GENERATE_COUNTER_STRUCT)
};
using FilterStatsSharedPtr = std::shared_ptr<FilterStats>;

class MatchedActionInfo : public StreamInfo::FilterState::Object {
public:
  MatchedActionInfo(const std::string& filter, const std::string& action) {
    actions_[filter] = action;
  }

  ProtobufTypes::MessagePtr serializeAsProto() const override { return buildProtoStruct(); }

  std::optional<std::string> serializeAsString() const override {
    return Json::Factory::loadFromProtobufStruct(*buildProtoStruct())->asJsonString();
  }

  void setFilterAction(const std::string& filter, const std::string& action) {
    actions_[filter] = action;
  }

private:
  std::unique_ptr<Protobuf::Struct> buildProtoStruct() const;

  absl::flat_hash_map<std::string, std::string> actions_;
};

// A wrapper that chains multiple filters together and delegates calls to each in sequence.
// For decoding, filters are called in order from first to last.
// For encoding, filters are called in reverse order from last to first.
//
// Each filter in the chain gets its own callbacks. When a filter that stopped iteration resumes
// it, iteration continues with the next filter in the chain, and the filter manager only continues
// past the composite filter once every filter in the chain has let the stream through.
class DelegatedFilterChain : public Http::StreamFilter {
public:
  explicit DelegatedFilterChain(std::vector<Http::StreamFilterSharedPtr> filters);
  ~DelegatedFilterChain() override;

  // Http::StreamDecoderFilter
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap& headers,
                                          bool end_stream) override;
  Http::FilterDataStatus decodeData(Buffer::Instance& data, bool end_stream) override;
  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap& trailers) override;
  Http::FilterMetadataStatus decodeMetadata(Http::MetadataMap& metadata_map) override;
  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) override;
  void decodeComplete() override;

  // Http::StreamEncoderFilter
  Http::Filter1xxHeadersStatus encode1xxHeaders(Http::ResponseHeaderMap& headers) override;
  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap& headers,
                                          bool end_stream) override;
  Http::FilterDataStatus encodeData(Buffer::Instance& data, bool end_stream) override;
  Http::FilterTrailersStatus encodeTrailers(Http::ResponseTrailerMap& trailers) override;
  Http::FilterMetadataStatus encodeMetadata(Http::MetadataMap& metadata_map) override;
  void setEncoderFilterCallbacks(Http::StreamEncoderFilterCallbacks& callbacks) override;
  void encodeComplete() override;

  // Http::StreamFilterBase
  void onDestroy() override;
  void onStreamComplete() override;

private:
  struct DecodeDirection;
  struct EncodeDirection;
  template <class Direction> class Iteration;
  template <class CallbacksType> class ForwardingCallbacks;
  class DecoderCallbacks;
  class EncoderCallbacks;

  std::vector<Http::StreamFilterSharedPtr> filters_;
  const bool resume_iteration_;
  std::unique_ptr<Iteration<DecodeDirection>> decode_iteration_;
  std::unique_ptr<Iteration<EncodeDirection>> encode_iteration_;
  std::vector<std::unique_ptr<DecoderCallbacks>> decoder_callbacks_;
  std::vector<std::unique_ptr<EncoderCallbacks>> encoder_callbacks_;
};

class Filter : public Http::StreamFilter,
               public AccessLog::Instance,
               Logger::Loggable<Logger::Id::filter> {
public:
  Filter(FilterStatsSharedPtr stats, Event::Dispatcher& dispatcher, bool is_upstream,
         Matcher::MatchTreeSharedPtr<Envoy::Http::HttpMatchingData> match_tree = nullptr,
         NamedFilterChainFactoryMapSharedPtr named_filter_chains = nullptr)
      : dispatcher_(dispatcher), stats_(std::move(stats)), is_upstream_(is_upstream),
        match_tree_(std::move(match_tree)), named_filter_chains_(std::move(named_filter_chains)) {}

  // Http::StreamDecoderFilter
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap& headers,
                                          bool end_stream) override;
  Http::FilterDataStatus decodeData(Buffer::Instance& data, bool end_stream) override;
  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap& trailers) override;
  Http::FilterMetadataStatus decodeMetadata(Http::MetadataMap& metadata_map) override;
  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) override {
    decoder_callbacks_ = &callbacks;
  }
  void decodeComplete() override;

  // Http::StreamEncoderFilter
  Http::Filter1xxHeadersStatus encode1xxHeaders(Http::ResponseHeaderMap& headers) override;
  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap& headers,
                                          bool end_stream) override;
  Http::FilterDataStatus encodeData(Buffer::Instance& data, bool end_stream) override;
  Http::FilterTrailersStatus encodeTrailers(Http::ResponseTrailerMap& trailers) override;
  Http::FilterMetadataStatus encodeMetadata(Http::MetadataMap& metadata_map) override;
  void setEncoderFilterCallbacks(Http::StreamEncoderFilterCallbacks& callbacks) override {
    encoder_callbacks_ = &callbacks;
  }
  void encodeComplete() override;

  // Http::StreamFilterBase
  void onDestroy() override {
    if (delegated_filter_) {
      // We need to explicitly specify which base class to the conversion via due
      // to the diamond inheritance between StreamFilter and StreamFilterBase.
      static_cast<Http::StreamDecoderFilter&>(*delegated_filter_).onDestroy();
    }
  }

  void onStreamComplete() override {
    if (delegated_filter_) {
      // We need to explicitly specify which base class to the conversion via due
      // to the diamond inheritance between StreamFilter and StreamFilterBase.
      static_cast<Http::StreamDecoderFilter&>(*delegated_filter_).onStreamComplete();
    }
  }

  void onMatchCallback(const Matcher::Action& action) override;
  void handleAction(const Matcher::Action& action);

  // AccessLog::Instance
  void log(const Formatter::Context& log_context, const StreamInfo::StreamInfo& info) override {
    for (const auto& log : access_loggers_) {
      log->log(log_context, info);
    }
  }

  bool isUpstream() const { return is_upstream_; }

private:
  friend FactoryCallbacksWrapper;

  void updateFilterState(Http::StreamFilterCallbacks* callback, const std::string& filter_name,
                         const std::string& action_name);

  void resolvePerRouteConfig();
  void matchAndHandleActions();

  Event::Dispatcher& dispatcher_;

  // Wraps a stream encoder OR a stream decoder filter into a stream filter, making it easier to
  // delegate calls.
  struct StreamFilterWrapper : public Http::StreamFilter {
  public:
    explicit StreamFilterWrapper(Http::StreamEncoderFilterSharedPtr encoder_filter)
        : encoder_filter_(encoder_filter) {}
    explicit StreamFilterWrapper(Http::StreamDecoderFilterSharedPtr decoder_filter)
        : decoder_filter_(decoder_filter) {}

    // Http::StreamDecoderFilter
    Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap& headers,
                                            bool end_stream) override;
    Http::FilterDataStatus decodeData(Buffer::Instance& data, bool end_stream) override;
    Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap& trailers) override;
    Http::FilterMetadataStatus decodeMetadata(Http::MetadataMap& metadata_map) override;
    void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) override;
    void decodeComplete() override;

    // Http::StreamEncoderFilter
    Http::Filter1xxHeadersStatus encode1xxHeaders(Http::ResponseHeaderMap& headers) override;
    Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap& headers,
                                            bool end_stream) override;
    Http::FilterDataStatus encodeData(Buffer::Instance& data, bool end_stream) override;
    Http::FilterTrailersStatus encodeTrailers(Http::ResponseTrailerMap& trailers) override;
    Http::FilterMetadataStatus encodeMetadata(Http::MetadataMap& metadata_map) override;
    void setEncoderFilterCallbacks(Http::StreamEncoderFilterCallbacks& callbacks) override;
    void encodeComplete() override;

    // Http::StreamFilterBase
    void onDestroy() override;
    void onStreamComplete() override;

  private:
    Http::StreamEncoderFilterSharedPtr encoder_filter_;
    Http::StreamDecoderFilterSharedPtr decoder_filter_;
  };
  AccessLog::InstanceSharedPtrVector access_loggers_;

  Http::StreamFilterSharedPtr delegated_filter_;
  Http::StreamEncoderFilterCallbacks* encoder_callbacks_{};
  Http::StreamDecoderFilterCallbacks* decoder_callbacks_{};
  // Shared with the filter factory callback, which an ECDS update may destroy before this filter.
  const FilterStatsSharedPtr stats_;
  // Filter in the upstream filter chain.
  bool is_upstream_{false};
  Matcher::MatchTreeSharedPtr<Envoy::Http::HttpMatchingData> match_tree_;
  bool per_route_config_resolved_{false};
  bool match_tree_evaluated_{false};
  // Named filter chains compiled at config time.
  NamedFilterChainFactoryMapSharedPtr named_filter_chains_;
};

} // namespace Composite
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy

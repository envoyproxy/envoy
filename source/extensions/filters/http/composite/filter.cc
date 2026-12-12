#include "source/extensions/filters/http/composite/filter.h"

#include <algorithm>
#include <ranges>

#include "envoy/http/filter.h"

#include "source/common/common/stl_helpers.h"
#include "source/common/http/utility.h"
#include "source/common/runtime/runtime_features.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Composite {

CompositePerRouteConfig::~CompositePerRouteConfig() {
  if (match_tree_ == nullptr || main_dispatcher_.isThreadSafe()) {
    return;
  }
  // A route configuration may be released on a worker thread when an RDS update replaces it, but
  // the match tree must be destroyed on the main thread.
  main_dispatcher_.post([match_tree = std::move(match_tree_)]() mutable { match_tree.reset(); });
}

namespace {
// Helper that returns `filter->func(args...)` if the filter is not null, returning `rval`
// otherwise.
template <class FilterPtrT, class FuncT, class RValT, class... Args>
RValT delegateFilterActionOr(FilterPtrT& filter, FuncT func, RValT rval, Args&&... args) {
  if (filter) {
    return ((*filter).*func)(std::forward<Args>(args)...);
  }

  return rval;
}

// Own version of lambda overloading since std::overloaded is not available to use yet.
template <class... Ts> struct Overloaded : Ts... {
  using Ts::operator()...;
};

template <class... Ts> Overloaded(Ts...) -> Overloaded<Ts...>;

} // namespace

std::unique_ptr<Protobuf::Struct> MatchedActionInfo::buildProtoStruct() const {
  auto message = std::make_unique<Protobuf::Struct>();
  auto& fields = *message->mutable_fields();
  for (const auto& p : actions_) {
    fields[p.first] = ValueUtil::stringValue(p.second);
  }
  return message;
}

Http::FilterHeadersStatus Filter::decodeHeaders(Http::RequestHeaderMap& headers, bool end_stream) {
  resolvePerRouteConfig();
  matchAndHandleActions();

  return delegateFilterActionOr(delegated_filter_, &StreamDecoderFilter::decodeHeaders,
                                Http::FilterHeadersStatus::Continue, headers, end_stream);
}

Http::FilterDataStatus Filter::decodeData(Buffer::Instance& data, bool end_stream) {
  return delegateFilterActionOr(delegated_filter_, &StreamDecoderFilter::decodeData,
                                Http::FilterDataStatus::Continue, data, end_stream);
}

Http::FilterTrailersStatus Filter::decodeTrailers(Http::RequestTrailerMap& trailers) {
  matchAndHandleActions();
  return delegateFilterActionOr(delegated_filter_, &StreamDecoderFilter::decodeTrailers,
                                Http::FilterTrailersStatus::Continue, trailers);
}

Http::FilterMetadataStatus Filter::decodeMetadata(Http::MetadataMap& metadata_map) {
  return delegateFilterActionOr(delegated_filter_, &StreamDecoderFilter::decodeMetadata,
                                Http::FilterMetadataStatus::Continue, metadata_map);
}

void Filter::decodeComplete() {
  if (delegated_filter_) {
    delegated_filter_->decodeComplete();
  }
}

Http::Filter1xxHeadersStatus Filter::encode1xxHeaders(Http::ResponseHeaderMap& headers) {
  return delegateFilterActionOr(delegated_filter_, &StreamEncoderFilter::encode1xxHeaders,
                                Http::Filter1xxHeadersStatus::Continue, headers);
}

Http::FilterHeadersStatus Filter::encodeHeaders(Http::ResponseHeaderMap& headers, bool end_stream) {
  matchAndHandleActions();
  return delegateFilterActionOr(delegated_filter_, &StreamEncoderFilter::encodeHeaders,
                                Http::FilterHeadersStatus::Continue, headers, end_stream);
}
Http::FilterDataStatus Filter::encodeData(Buffer::Instance& data, bool end_stream) {
  return delegateFilterActionOr(delegated_filter_, &StreamEncoderFilter::encodeData,
                                Http::FilterDataStatus::Continue, data, end_stream);
}
Http::FilterTrailersStatus Filter::encodeTrailers(Http::ResponseTrailerMap& trailers) {
  return delegateFilterActionOr(delegated_filter_, &StreamEncoderFilter::encodeTrailers,
                                Http::FilterTrailersStatus::Continue, trailers);
}
Http::FilterMetadataStatus Filter::encodeMetadata(Http::MetadataMap& metadata_map) {
  return delegateFilterActionOr(delegated_filter_, &StreamEncoderFilter::encodeMetadata,
                                Http::FilterMetadataStatus::Continue, metadata_map);
}
void Filter::encodeComplete() {
  if (delegated_filter_) {
    delegated_filter_->encodeComplete();
  }
}

void Filter::onMatchCallback(const Matcher::Action& action) {
  resolvePerRouteConfig();
  if (match_tree_ != nullptr) {
    ENVOY_LOG(error, "Inline match tree is provided and the onMatchCallback should never be called "
                     "from the ExtensionWithMatcher");

    return;
  }

  // This is unnecessary actually because the match tree should be nullptr if we reached here, we
  // just want to be defensive here to make sure the match tree won't be evaluated after this
  // callback is called.
  match_tree_evaluated_ = true;

  handleAction(action);
}

void Filter::handleAction(const Matcher::Action& action) {
  if (action.typeUrl() != ExecuteFilterAction::staticTypeUrl()) {
    ENVOY_LOG(error, "Received unsupported action type: {}", action.typeUrl());
    return;
  }

  const auto& composite_action = action.getTyped<ExecuteFilterAction>();

  // Handle named filter chain lookup.
  if (composite_action.isNamedFilterChainLookup()) {
    // Check sampling first.
    if (composite_action.actionSkip()) {
      return;
    }

    const std::string& chain_name = composite_action.filterChainName();

    // Soft fail: if no named filter chains are configured, do nothing.
    if (!named_filter_chains_) {
      ENVOY_LOG(debug, "filter_chain_name '{}' specified but no named filter chains configured",
                chain_name);
      return;
    }

    // Look up the filter chain by name.
    auto it = named_filter_chains_->find(chain_name);
    if (it == named_filter_chains_->end()) {
      // Soft fail: if the named filter chain is not found, do nothing.
      ENVOY_LOG(debug, "filter_chain_name '{}' not found in named filter chains", chain_name);
      return;
    }

    // Create filters from the pre-compiled factories.
    FactoryCallbacksWrapper wrapper(*this, dispatcher_, true /* is_filter_chain */);
    for (const auto& factory_cb : it->second) {
      factory_cb(wrapper);
    }

    if (!wrapper.filters_to_inject_.empty()) {
      stats_->filter_delegation_success_.inc();
      delegated_filter_ =
          std::make_shared<DelegatedFilterChain>(std::move(wrapper.filters_to_inject_));
      updateFilterState(decoder_callbacks_, std::string(decoder_callbacks_->filterConfigName()),
                        chain_name);
      delegated_filter_->setDecoderFilterCallbacks(*decoder_callbacks_);
      delegated_filter_->setEncoderFilterCallbacks(*encoder_callbacks_);
      access_loggers_.insert(access_loggers_.end(), wrapper.access_loggers_.begin(),
                             wrapper.access_loggers_.end());
    }
    return;
  }

  // Use filter chain mode if the action is a filter chain.
  const bool is_filter_chain = composite_action.isFilterChain();
  FactoryCallbacksWrapper wrapper(*this, dispatcher_, is_filter_chain);
  composite_action.createFilters(wrapper);

  if (!wrapper.errors_.empty()) {
    stats_->filter_delegation_error_.inc();
    ENVOY_LOG(debug, "failed to create delegated filter {}",
              accumulateToString<absl::Status>(
                  wrapper.errors_, [](const auto& status) { return status.ToString(); }));
    return;
  }

  const std::string& action_name = composite_action.actionName();

  // Handle filter chain mode.
  if (is_filter_chain) {
    if (!wrapper.filters_to_inject_.empty()) {
      stats_->filter_delegation_success_.inc();
      delegated_filter_ =
          std::make_shared<DelegatedFilterChain>(std::move(wrapper.filters_to_inject_));
      updateFilterState(decoder_callbacks_, std::string(decoder_callbacks_->filterConfigName()),
                        action_name);
      delegated_filter_->setDecoderFilterCallbacks(*decoder_callbacks_);
      delegated_filter_->setEncoderFilterCallbacks(*encoder_callbacks_);
      access_loggers_.insert(access_loggers_.end(), wrapper.access_loggers_.begin(),
                             wrapper.access_loggers_.end());
    }
    return;
  }

  // Handle single filter mode.
  if (wrapper.filter_to_inject_.has_value()) {
    stats_->filter_delegation_success_.inc();

    auto createDelegatedFilterFn = Overloaded{
        [this, action_name](Http::StreamDecoderFilterSharedPtr filter) {
          delegated_filter_ = std::make_shared<StreamFilterWrapper>(std::move(filter));
          updateFilterState(decoder_callbacks_, std::string(decoder_callbacks_->filterConfigName()),
                            action_name);
        },
        [this, action_name](Http::StreamEncoderFilterSharedPtr filter) {
          delegated_filter_ = std::make_shared<StreamFilterWrapper>(std::move(filter));
          updateFilterState(encoder_callbacks_, std::string(encoder_callbacks_->filterConfigName()),
                            action_name);
        },
        [this, action_name](Http::StreamFilterSharedPtr filter) {
          delegated_filter_ = std::move(filter);
          updateFilterState(decoder_callbacks_, std::string(decoder_callbacks_->filterConfigName()),
                            action_name);
        }};
    absl::visit(createDelegatedFilterFn, std::move(wrapper.filter_to_inject_.value()));

    delegated_filter_->setDecoderFilterCallbacks(*decoder_callbacks_);
    delegated_filter_->setEncoderFilterCallbacks(*encoder_callbacks_);

    // Size should be small, so a copy should be fine.
    access_loggers_.insert(access_loggers_.end(), wrapper.access_loggers_.begin(),
                           wrapper.access_loggers_.end());
  }
  // TODO(snowp): Make it possible for onMatchCallback to fail the stream by issuing a local reply,
  // either directly or via some return status.
}

void Filter::matchAndHandleActions() {
  if (match_tree_evaluated_ || match_tree_ == nullptr || delegated_filter_ != nullptr) {
    return;
  }

  Envoy::Http::Matching::HttpMatchingDataImpl matching_data(decoder_callbacks_->streamInfo());
  auto request_headers = decoder_callbacks_->requestHeaders();
  if (request_headers.has_value()) {
    matching_data.onRequestHeaders(request_headers.value());
  }
  auto response_headers = encoder_callbacks_->responseHeaders();
  if (response_headers.has_value()) {
    matching_data.onResponseHeaders(response_headers.value());
  }
  auto request_trailers = decoder_callbacks_->requestTrailers();
  if (request_trailers.has_value()) {
    matching_data.onRequestTrailers(request_trailers.value());
  }

  auto result = Matcher::evaluateMatch<Envoy::Http::HttpMatchingData>(*match_tree_, matching_data);
  match_tree_evaluated_ = result.isComplete();
  if (result.isMatch()) {
    const auto& action = result.action();
    if (action != nullptr) {
      handleAction(*action);
    }
  }
}

void Filter::resolvePerRouteConfig() {
  if (per_route_config_resolved_) {
    return;
  }

  const auto* per_route_config =
      Envoy::Http::Utility::resolveMostSpecificPerFilterConfig<CompositePerRouteConfig>(
          decoder_callbacks_);
  if (per_route_config != nullptr) {
    match_tree_ = per_route_config->matchTree();
  }
  per_route_config_resolved_ = true;
}

void Filter::updateFilterState(Http::StreamFilterCallbacks* callback,
                               const std::string& filter_name, const std::string& action_name) {
  if (isUpstream()) {
    return;
  }
  auto* info = callback->streamInfo().filterState()->getDataMutable<MatchedActionInfo>(
      MatchedActionsFilterStateKey);
  if (info != nullptr) {
    info->setFilterAction(filter_name, action_name);
  } else {
    callback->streamInfo().filterState()->setData(
        MatchedActionsFilterStateKey, std::make_shared<MatchedActionInfo>(filter_name, action_name),
        StreamInfo::FilterState::LifeSpan::FilterChain);
  }
}

Http::FilterHeadersStatus
Filter::StreamFilterWrapper::decodeHeaders(Http::RequestHeaderMap& headers, bool end_stream) {
  return delegateFilterActionOr(decoder_filter_, &StreamDecoderFilter::decodeHeaders,
                                Http::FilterHeadersStatus::Continue, headers, end_stream);
}
Http::FilterDataStatus Filter::StreamFilterWrapper::decodeData(Buffer::Instance& data,
                                                               bool end_stream) {
  return delegateFilterActionOr(decoder_filter_, &StreamDecoderFilter::decodeData,
                                Http::FilterDataStatus::Continue, data, end_stream);
}
Http::FilterTrailersStatus
Filter::StreamFilterWrapper::decodeTrailers(Http::RequestTrailerMap& trailers) {
  return delegateFilterActionOr(decoder_filter_, &StreamDecoderFilter::decodeTrailers,
                                Http::FilterTrailersStatus::Continue, trailers);
}
Http::FilterMetadataStatus
Filter::StreamFilterWrapper::decodeMetadata(Http::MetadataMap& metadata_map) {
  return delegateFilterActionOr(decoder_filter_, &StreamDecoderFilter::decodeMetadata,
                                Http::FilterMetadataStatus::Continue, metadata_map);
}
void Filter::StreamFilterWrapper::setDecoderFilterCallbacks(
    Http::StreamDecoderFilterCallbacks& callbacks) {
  if (decoder_filter_) {
    decoder_filter_->setDecoderFilterCallbacks(callbacks);
  }
}
void Filter::StreamFilterWrapper::decodeComplete() {
  if (decoder_filter_) {
    decoder_filter_->decodeComplete();
  }
}

Http::Filter1xxHeadersStatus
Filter::StreamFilterWrapper::encode1xxHeaders(Http::ResponseHeaderMap& headers) {
  return delegateFilterActionOr(encoder_filter_, &StreamEncoderFilter::encode1xxHeaders,
                                Http::Filter1xxHeadersStatus::Continue, headers);
}
Http::FilterHeadersStatus
Filter::StreamFilterWrapper::encodeHeaders(Http::ResponseHeaderMap& headers, bool end_stream) {
  return delegateFilterActionOr(encoder_filter_, &StreamEncoderFilter::encodeHeaders,
                                Http::FilterHeadersStatus::Continue, headers, end_stream);
}
Http::FilterDataStatus Filter::StreamFilterWrapper::encodeData(Buffer::Instance& data,
                                                               bool end_stream) {
  return delegateFilterActionOr(encoder_filter_, &StreamEncoderFilter::encodeData,
                                Http::FilterDataStatus::Continue, data, end_stream);
}
Http::FilterTrailersStatus
Filter::StreamFilterWrapper::encodeTrailers(Http::ResponseTrailerMap& trailers) {
  return delegateFilterActionOr(encoder_filter_, &StreamEncoderFilter::encodeTrailers,
                                Http::FilterTrailersStatus::Continue, trailers);
}
Http::FilterMetadataStatus
Filter::StreamFilterWrapper::encodeMetadata(Http::MetadataMap& metadata_map) {
  return delegateFilterActionOr(encoder_filter_, &StreamEncoderFilter::encodeMetadata,
                                Http::FilterMetadataStatus::Continue, metadata_map);
}
void Filter::StreamFilterWrapper::setEncoderFilterCallbacks(
    Http::StreamEncoderFilterCallbacks& callbacks) {
  if (encoder_filter_) {
    encoder_filter_->setEncoderFilterCallbacks(callbacks);
  }
}
void Filter::StreamFilterWrapper::encodeComplete() {
  if (encoder_filter_) {
    encoder_filter_->encodeComplete();
  }
}

// Http::StreamFilterBase
void Filter::StreamFilterWrapper::onDestroy() {
  if (decoder_filter_) {
    decoder_filter_->onDestroy();
  }
  if (encoder_filter_) {
    encoder_filter_->onDestroy();
  }
}

void Filter::StreamFilterWrapper::onStreamComplete() {
  if (decoder_filter_) {
    decoder_filter_->onStreamComplete();
  }

  if (encoder_filter_) {
    encoder_filter_->onStreamComplete();
  }
}

// The parts of the filter interface that differ between decoding and encoding.
struct DelegatedFilterChain::DecodeDirection {
  using HeaderMap = Http::RequestHeaderMap;
  using TrailerMap = Http::RequestTrailerMap;
  using Callbacks = Http::StreamDecoderFilterCallbacks;

  // Decoding calls the filters in order from first to last.
  static size_t filterIndex(size_t step, size_t) { return step; }

  static Http::FilterHeadersStatus headers(Http::StreamFilter& filter, HeaderMap& headers,
                                           bool end_stream) {
    return filter.decodeHeaders(headers, end_stream);
  }
  static Http::FilterDataStatus data(Http::StreamFilter& filter, Buffer::Instance& data,
                                     bool end_stream) {
    return filter.decodeData(data, end_stream);
  }
  static Http::FilterTrailersStatus trailers(Http::StreamFilter& filter, TrailerMap& trailers) {
    return filter.decodeTrailers(trailers);
  }
  static const Buffer::Instance* bufferedData(Callbacks& callbacks) {
    return callbacks.decodingBuffer();
  }
  static void modifyBufferedData(Callbacks& callbacks,
                                 std::function<void(Buffer::Instance&)> callback) {
    callbacks.modifyDecodingBuffer(std::move(callback));
  }
  static void continueIteration(Callbacks& callbacks) { callbacks.continueDecoding(); }
};

struct DelegatedFilterChain::EncodeDirection {
  using HeaderMap = Http::ResponseHeaderMap;
  using TrailerMap = Http::ResponseTrailerMap;
  using Callbacks = Http::StreamEncoderFilterCallbacks;

  // Encoding calls the filters in reverse order from last to first.
  static size_t filterIndex(size_t step, size_t size) { return size - 1 - step; }

  static Http::FilterHeadersStatus headers(Http::StreamFilter& filter, HeaderMap& headers,
                                           bool end_stream) {
    return filter.encodeHeaders(headers, end_stream);
  }
  static Http::FilterDataStatus data(Http::StreamFilter& filter, Buffer::Instance& data,
                                     bool end_stream) {
    return filter.encodeData(data, end_stream);
  }
  static Http::FilterTrailersStatus trailers(Http::StreamFilter& filter, TrailerMap& trailers) {
    return filter.encodeTrailers(trailers);
  }
  static const Buffer::Instance* bufferedData(Callbacks& callbacks) {
    return callbacks.encodingBuffer();
  }
  static void modifyBufferedData(Callbacks& callbacks,
                                 std::function<void(Buffer::Instance&)> callback) {
    callbacks.modifyEncodingBuffer(std::move(callback));
  }
  static void continueIteration(Callbacks& callbacks) { callbacks.continueEncoding(); }
};

// Tracks how far the request or the response has got through the chain, so that a filter that
// stopped iteration resumes it at the next filter in the chain. As in the filter manager, a filter
// resumes iteration by calling continueDecoding()/continueEncoding(), or by returning Continue
// from a later data or trailers callback, and the filters after it then get the headers, the
// buffered body and the trailers it held back, in that order. A "step" is a position in the order
// the filters are called in, which is reversed for encoding.
//
// The composite filter only ever returns StopIteration for the headers, even when a filter in the
// chain stopped all iteration, so that the filter manager keeps handing the body and trailers to
// the chain. The chain holds them back from that filter, and has the filter manager buffer the
// body, until it resumes. Otherwise a later filter in the chain that waits for the body after the
// first one resumes would never get it.
template <class Direction> class DelegatedFilterChain::Iteration {
public:
  using HeaderMap = typename Direction::HeaderMap;
  using TrailerMap = typename Direction::TrailerMap;
  using Callbacks = typename Direction::Callbacks;

  explicit Iteration(const std::vector<Http::StreamFilterSharedPtr>& filters)
      : filters_(filters), stops_(filters.size(), Stop::None) {}

  void setCallbacks(Callbacks& callbacks) { callbacks_ = &callbacks; }

  Http::FilterHeadersStatus onHeaders(HeaderMap& headers, bool end_stream) {
    headers_ = &headers;
    headers_end_stream_ = end_stream;
    if (!iterateHeaders(0)) {
      return Http::FilterHeadersStatus::StopIteration;
    }
    return dont_end_stream_ ? Http::FilterHeadersStatus::ContinueAndDontEndStream
                            : Http::FilterHeadersStatus::Continue;
  }

  Http::FilterDataStatus onData(Buffer::Instance& data, bool end_stream) {
    if (&data == Direction::bufferedData(*callbacks_)) {
      // The filter manager is handing the buffered body to the chain again from its start.
      buffered_data_step_.reset();
    }
    const Http::FilterDataStatus status = iterateData(0, data, end_stream);
    data_end_stream_ = end_stream;
    return status;
  }

  Http::FilterTrailersStatus onTrailers(TrailerMap& trailers) {
    trailers_ = &trailers;
    return iterateTrailers(0) ? Http::FilterTrailersStatus::Continue
                              : Http::FilterTrailersStatus::StopIteration;
  }

  // Called when the filter at `step` calls continueDecoding()/continueEncoding().
  void onContinue(size_t step) {
    if (stops_[step] != Stop::None) {
      resume(step);
    }
    // The filter manager continues past the composite filter once no filter in the chain holds the
    // stream. This also passes on the continuation of a frame that the chain does not hold back
    // itself, such as 1xx headers.
    if (std::ranges::none_of(stops_, [](Stop stop) { return stop != Stop::None; })) {
      Direction::continueIteration(*callbacks_);
    }
  }

private:
  enum class Stop : uint8_t {
    None,
    // The filter stopped iteration for the frame it was handed.
    Single,
    // The filter stopped all iteration on the headers, and is not handed the body or trailers until
    // it resumes.
    AllAndBuffer,
    AllAndWatermark,
  };

  Http::StreamFilter& filterAt(size_t step) {
    return *filters_[Direction::filterIndex(step, filters_.size())];
  }

  bool stoppedAll(size_t step) const {
    return stops_[step] == Stop::AllAndBuffer || stops_[step] == Stop::AllAndWatermark;
  }

  // Hands the headers to the filters from `step` on. Returns false if a filter stopped iteration.
  bool iterateHeaders(size_t step) {
    for (; step < filters_.size(); ++step) {
      switch (Direction::headers(filterAt(step), *headers_, headers_end_stream_)) {
      case Http::FilterHeadersStatus::Continue:
        break;
      case Http::FilterHeadersStatus::ContinueAndDontEndStream:
        headers_end_stream_ = false;
        dont_end_stream_ = true;
        break;
      case Http::FilterHeadersStatus::StopIteration:
        stops_[step] = Stop::Single;
        headers_step_ = step;
        return false;
      case Http::FilterHeadersStatus::StopAllIterationAndBuffer:
        stops_[step] = Stop::AllAndBuffer;
        headers_step_ = step;
        return false;
      case Http::FilterHeadersStatus::StopAllIterationAndWatermark:
        stops_[step] = Stop::AllAndWatermark;
        headers_step_ = step;
        return false;
      }
      headers_step_ = step + 1;
    }
    return true;
  }

  // Hands `data` to the filters from `step` on.
  Http::FilterDataStatus iterateData(size_t step, Buffer::Instance& data, bool end_stream) {
    for (; step < filters_.size(); ++step) {
      if (stoppedAll(step)) {
        buffered_data_step_ = step;
        return stops_[step] == Stop::AllAndBuffer
                   ? Http::FilterDataStatus::StopIterationAndBuffer
                   : Http::FilterDataStatus::StopIterationAndWatermark;
      }
      const Http::FilterDataStatus status = Direction::data(filterAt(step), data, end_stream);
      if (status != Http::FilterDataStatus::Continue) {
        stops_[step] = Stop::Single;
        if (status != Http::FilterDataStatus::StopIterationNoBuffer) {
          buffered_data_step_ = step + 1;
        }
        return status;
      }
      if (stops_[step] != Stop::None) {
        resume(step);
      }
    }
    return Http::FilterDataStatus::Continue;
  }

  // Hands the body buffered by the filter manager to the filters from `step` on.
  void iterateBufferedData(size_t step) {
    if (Direction::bufferedData(*callbacks_) == nullptr) {
      return;
    }
    Direction::modifyBufferedData(*callbacks_, [this, step](Buffer::Instance& data) {
      iterateData(step, data, data_end_stream_);
    });
  }

  // Hands the trailers to the filters from `step` on. Returns false if a filter stopped iteration.
  bool iterateTrailers(size_t step) {
    for (; step < filters_.size(); ++step) {
      if (stoppedAll(step)) {
        trailers_step_ = step;
        return false;
      }
      if (Direction::trailers(filterAt(step), *trailers_) != Http::FilterTrailersStatus::Continue) {
        stops_[step] = Stop::Single;
        trailers_step_ = step + 1;
        return false;
      }
      if (stops_[step] != Stop::None) {
        resume(step);
      }
    }
    return true;
  }

  // Resumes iteration at the filter after the one at `step`, handing on what it held back.
  void resume(size_t step) {
    // A filter that stopped all iteration has not seen the body or the trailers yet.
    const size_t next_step = stoppedAll(step) ? step : step + 1;
    stops_[step] = Stop::None;
    if (headers_ != nullptr && headers_step_ == step) {
      headers_step_ = step + 1;
      iterateHeaders(step + 1);
    }
    if (buffered_data_step_ == next_step) {
      buffered_data_step_.reset();
      iterateBufferedData(next_step);
    }
    if (trailers_step_ == next_step) {
      trailers_step_.reset();
      iterateTrailers(next_step);
    }
  }

  const std::vector<Http::StreamFilterSharedPtr>& filters_;
  // Whether the filter at each step currently holds the stream.
  std::vector<Stop> stops_;
  Callbacks* callbacks_{};
  HeaderMap* headers_{};
  bool headers_end_stream_{};
  bool dont_end_stream_{};
  // The first step that has not let the headers through.
  size_t headers_step_{};
  // Whether the last data frame handed to the chain ended the stream.
  bool data_end_stream_{};
  // The first step that has not seen the body buffered by the filter manager for the chain, if the
  // chain holds it back.
  std::optional<size_t> buffered_data_step_;
  TrailerMap* trailers_{};
  // The first step that has not seen the trailers, if the chain holds them back.
  std::optional<size_t> trailers_step_;
};

// Forwards every callback to the composite filter's own callbacks.
template <class CallbacksType>
class DelegatedFilterChain::ForwardingCallbacks : public CallbacksType {
public:
  explicit ForwardingCallbacks(CallbacksType& parent) : parent_(parent) {}

  // Http::StreamFilterCallbacks
  OptRef<const Network::Connection> connection() override { return parent_.connection(); }
  Event::Dispatcher& dispatcher() override { return parent_.dispatcher(); }
  void resetStream(Http::StreamResetReason reset_reason,
                   absl::string_view transport_failure_reason) override {
    parent_.resetStream(reset_reason, transport_failure_reason);
  }
  OptRef<const Router::Route> route() override { return parent_.route(); }
  Router::RouteConstSharedPtr routeSharedPtr() override { return parent_.routeSharedPtr(); }
  OptRef<const Upstream::ClusterInfo> clusterInfo() override { return parent_.clusterInfo(); }
  Upstream::ClusterInfoConstSharedPtr clusterInfoSharedPtr() override {
    return parent_.clusterInfoSharedPtr();
  }
  uint64_t streamId() const override { return parent_.streamId(); }
  StreamInfo::StreamInfo& streamInfo() override { return parent_.streamInfo(); }
  Tracing::Span& activeSpan() override { return parent_.activeSpan(); }
  OptRef<const Tracing::Config> tracingConfig() const override { return parent_.tracingConfig(); }
  const ScopeTrackedObject& scope() override { return parent_.scope(); }
  void restoreContextOnContinue(ScopeTrackedObjectStack& tracked_object_stack) override {
    parent_.restoreContextOnContinue(tracked_object_stack);
  }
  void resetIdleTimer() override { parent_.resetIdleTimer(); }
  const Router::RouteSpecificFilterConfig* mostSpecificPerFilterConfig() const override {
    return parent_.mostSpecificPerFilterConfig();
  }
  Router::RouteSpecificFilterConfigs perFilterConfigs() const override {
    return parent_.perFilterConfigs();
  }
  Http::Http1StreamEncoderOptionsOptRef http1StreamEncoderOptions() override {
    return parent_.http1StreamEncoderOptions();
  }
  OptRef<Http::UpstreamStreamFilterCallbacks> upstreamCallbacks() override {
    return parent_.upstreamCallbacks();
  }
  OptRef<Http::DownstreamStreamFilterCallbacks> downstreamCallbacks() override {
    return parent_.downstreamCallbacks();
  }
  absl::string_view filterConfigName() const override { return parent_.filterConfigName(); }
  Http::RequestHeaderMapOptRef requestHeaders() override { return parent_.requestHeaders(); }
  Http::RequestTrailerMapOptRef requestTrailers() override { return parent_.requestTrailers(); }
  Http::ResponseHeaderMapOptRef informationalHeaders() override {
    return parent_.informationalHeaders();
  }
  Http::ResponseHeaderMapOptRef responseHeaders() override { return parent_.responseHeaders(); }
  Http::ResponseTrailerMapOptRef responseTrailers() override { return parent_.responseTrailers(); }
  void setBufferLimit(uint64_t limit) override { parent_.setBufferLimit(limit); }
  uint64_t bufferLimit() override { return parent_.bufferLimit(); }

  // Http::StreamDecoderFilterCallbacks and Http::StreamEncoderFilterCallbacks
  void sendLocalReply(Http::Code response_code, absl::string_view body_text,
                      std::function<void(Http::ResponseHeaderMap& headers)> modify_headers,
                      const std::optional<Grpc::Status::GrpcStatus> grpc_status,
                      absl::string_view details) override {
    parent_.sendLocalReply(response_code, body_text, std::move(modify_headers), grpc_status,
                           details);
  }

protected:
  CallbacksType& parent_;
};

class DelegatedFilterChain::DecoderCallbacks
    : public ForwardingCallbacks<Http::StreamDecoderFilterCallbacks> {
public:
  DecoderCallbacks(Http::StreamDecoderFilterCallbacks& parent,
                   Iteration<DecodeDirection>& iteration, size_t step)
      : ForwardingCallbacks<Http::StreamDecoderFilterCallbacks>(parent), iteration_(iteration),
        step_(step) {}

  // Http::StreamDecoderFilterCallbacks
  void continueDecoding() override { iteration_.onContinue(step_); }
  OptRef<Http::WebTransportSession> webTransportSession() override {
    return parent_.webTransportSession();
  }
  const Buffer::Instance* decodingBuffer() override { return parent_.decodingBuffer(); }
  void modifyDecodingBuffer(std::function<void(Buffer::Instance&)> callback) override {
    parent_.modifyDecodingBuffer(std::move(callback));
  }
  void addDecodedData(Buffer::Instance& data, bool streaming_filter) override {
    parent_.addDecodedData(data, streaming_filter);
  }
  void injectDecodedDataToFilterChain(Buffer::Instance& data, bool end_stream) override {
    parent_.injectDecodedDataToFilterChain(data, end_stream);
  }
  void injectDecodedHeadersToFilterChain(bool end_stream) override {
    parent_.injectDecodedHeadersToFilterChain(end_stream);
  }
  Http::RequestTrailerMap& addDecodedTrailers() override { return parent_.addDecodedTrailers(); }
  void sendGoAwayAndClose(bool graceful) override { parent_.sendGoAwayAndClose(graceful); }
  Http::MetadataMapVector& addDecodedMetadata() override { return parent_.addDecodedMetadata(); }
  void encode1xxHeaders(Http::ResponseHeaderMapPtr&& headers) override {
    parent_.encode1xxHeaders(std::move(headers));
  }
  void encodeHeaders(Http::ResponseHeaderMapPtr&& headers, bool end_stream,
                     absl::string_view details) override {
    parent_.encodeHeaders(std::move(headers), end_stream, details);
  }
  void encodeData(Buffer::Instance& data, bool end_stream) override {
    parent_.encodeData(data, end_stream);
  }
  void encodeTrailers(Http::ResponseTrailerMapPtr&& trailers) override {
    parent_.encodeTrailers(std::move(trailers));
  }
  void encodeMetadata(Http::MetadataMapPtr&& metadata_map) override {
    parent_.encodeMetadata(std::move(metadata_map));
  }
  void onDecoderFilterAboveWriteBufferHighWatermark() override {
    parent_.onDecoderFilterAboveWriteBufferHighWatermark();
  }
  void onDecoderFilterBelowWriteBufferLowWatermark() override {
    parent_.onDecoderFilterBelowWriteBufferLowWatermark();
  }
  void addDownstreamWatermarkCallbacks(Http::DownstreamWatermarkCallbacks& callbacks) override {
    parent_.addDownstreamWatermarkCallbacks(callbacks);
  }
  void removeDownstreamWatermarkCallbacks(Http::DownstreamWatermarkCallbacks& callbacks) override {
    parent_.removeDownstreamWatermarkCallbacks(callbacks);
  }
  void addUpstreamWatermarkCallbacks(Http::UpstreamWatermarkCallbacks& callbacks) override {
    parent_.addUpstreamWatermarkCallbacks(callbacks);
  }
  void removeUpstreamWatermarkCallbacks(Http::UpstreamWatermarkCallbacks& callbacks) override {
    parent_.removeUpstreamWatermarkCallbacks(callbacks);
  }
  Buffer::BufferMemoryAccountSharedPtr account() const override { return parent_.account(); }
  bool recreateStream(const Http::ResponseHeaderMap* original_response_headers) override {
    return parent_.recreateStream(original_response_headers);
  }
  void addUpstreamSocketOptions(const Network::Socket::OptionsSharedPtr& options) override {
    parent_.addUpstreamSocketOptions(options);
  }
  Network::Socket::OptionsSharedPtr getUpstreamSocketOptions() const override {
    return parent_.getUpstreamSocketOptions();
  }
  void setUpstreamOverrideHost(Upstream::LoadBalancerContext::OverrideHost host) override {
    parent_.setUpstreamOverrideHost(std::move(host));
  }
  OptRef<const Upstream::LoadBalancerContext::OverrideHost> upstreamOverrideHost() const override {
    return parent_.upstreamOverrideHost();
  }
  bool shouldLoadShed() const override { return parent_.shouldLoadShed(); }

private:
  Iteration<DecodeDirection>& iteration_;
  const size_t step_;
};

class DelegatedFilterChain::EncoderCallbacks
    : public ForwardingCallbacks<Http::StreamEncoderFilterCallbacks> {
public:
  EncoderCallbacks(Http::StreamEncoderFilterCallbacks& parent,
                   Iteration<EncodeDirection>& iteration, size_t step)
      : ForwardingCallbacks<Http::StreamEncoderFilterCallbacks>(parent), iteration_(iteration),
        step_(step) {}

  // Http::StreamEncoderFilterCallbacks
  void continueEncoding() override { iteration_.onContinue(step_); }
  const Buffer::Instance* encodingBuffer() override { return parent_.encodingBuffer(); }
  void modifyEncodingBuffer(std::function<void(Buffer::Instance&)> callback) override {
    parent_.modifyEncodingBuffer(std::move(callback));
  }
  void addEncodedData(Buffer::Instance& data, bool streaming_filter) override {
    parent_.addEncodedData(data, streaming_filter);
  }
  void injectEncodedDataToFilterChain(Buffer::Instance& data, bool end_stream) override {
    parent_.injectEncodedDataToFilterChain(data, end_stream);
  }
  void injectEncodedHeadersToFilterChain(bool end_stream) override {
    parent_.injectEncodedHeadersToFilterChain(end_stream);
  }
  Http::ResponseTrailerMap& addEncodedTrailers() override { return parent_.addEncodedTrailers(); }
  void addEncodedMetadata(Http::MetadataMapPtr&& metadata_map) override {
    parent_.addEncodedMetadata(std::move(metadata_map));
  }
  void onEncoderFilterAboveWriteBufferHighWatermark() override {
    parent_.onEncoderFilterAboveWriteBufferHighWatermark();
  }
  void onEncoderFilterBelowWriteBufferLowWatermark() override {
    parent_.onEncoderFilterBelowWriteBufferLowWatermark();
  }

private:
  Iteration<EncodeDirection>& iteration_;
  const size_t step_;
};

DelegatedFilterChain::DelegatedFilterChain(std::vector<Http::StreamFilterSharedPtr> filters)
    : filters_(std::move(filters)),
      resume_iteration_(Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.composite_filter_chain_resume_iteration")) {
  if (resume_iteration_) {
    decode_iteration_ = std::make_unique<Iteration<DecodeDirection>>(filters_);
    encode_iteration_ = std::make_unique<Iteration<EncodeDirection>>(filters_);
  }
}

DelegatedFilterChain::~DelegatedFilterChain() = default;

// When resume_iteration_ is false, decode operations iterate filters in order from first to last,
// encode operations iterate filters in reverse order from last to first, and every filter is
// handed the composite filter's own callbacks.
Http::FilterHeadersStatus DelegatedFilterChain::decodeHeaders(Http::RequestHeaderMap& headers,
                                                              bool end_stream) {
  if (resume_iteration_) {
    return decode_iteration_->onHeaders(headers, end_stream);
  }
  for (auto& filter : filters_) {
    auto status = filter->decodeHeaders(headers, end_stream);
    if (status != Http::FilterHeadersStatus::Continue) {
      return status;
    }
  }
  return Http::FilterHeadersStatus::Continue;
}

Http::FilterDataStatus DelegatedFilterChain::decodeData(Buffer::Instance& data, bool end_stream) {
  if (resume_iteration_) {
    return decode_iteration_->onData(data, end_stream);
  }
  for (auto& filter : filters_) {
    auto status = filter->decodeData(data, end_stream);
    if (status != Http::FilterDataStatus::Continue) {
      return status;
    }
  }
  return Http::FilterDataStatus::Continue;
}

Http::FilterTrailersStatus DelegatedFilterChain::decodeTrailers(Http::RequestTrailerMap& trailers) {
  if (resume_iteration_) {
    return decode_iteration_->onTrailers(trailers);
  }
  for (auto& filter : filters_) {
    auto status = filter->decodeTrailers(trailers);
    if (status != Http::FilterTrailersStatus::Continue) {
      return status;
    }
  }
  return Http::FilterTrailersStatus::Continue;
}

Http::FilterMetadataStatus DelegatedFilterChain::decodeMetadata(Http::MetadataMap& metadata_map) {
  for (auto& filter : filters_) {
    auto status = filter->decodeMetadata(metadata_map);
    if (status != Http::FilterMetadataStatus::Continue) {
      return status;
    }
  }
  return Http::FilterMetadataStatus::Continue;
}

void DelegatedFilterChain::setDecoderFilterCallbacks(
    Http::StreamDecoderFilterCallbacks& callbacks) {
  if (!resume_iteration_) {
    for (auto& filter : filters_) {
      filter->setDecoderFilterCallbacks(callbacks);
    }
    return;
  }
  decode_iteration_->setCallbacks(callbacks);
  decoder_callbacks_.reserve(filters_.size());
  for (size_t i = 0; i < filters_.size(); ++i) {
    decoder_callbacks_.push_back(
        std::make_unique<DecoderCallbacks>(callbacks, *decode_iteration_, i));
    filters_[i]->setDecoderFilterCallbacks(*decoder_callbacks_.back());
  }
}

void DelegatedFilterChain::decodeComplete() {
  for (auto& filter : filters_) {
    filter->decodeComplete();
  }
}

Http::Filter1xxHeadersStatus
DelegatedFilterChain::encode1xxHeaders(Http::ResponseHeaderMap& headers) {
  // Encode operations iterate in reverse order.
  for (auto& filter : std::ranges::reverse_view(filters_)) {
    auto status = filter->encode1xxHeaders(headers);
    if (status != Http::Filter1xxHeadersStatus::Continue) {
      return status;
    }
  }
  return Http::Filter1xxHeadersStatus::Continue;
}

Http::FilterHeadersStatus DelegatedFilterChain::encodeHeaders(Http::ResponseHeaderMap& headers,
                                                              bool end_stream) {
  if (resume_iteration_) {
    return encode_iteration_->onHeaders(headers, end_stream);
  }
  for (auto& filter : std::ranges::reverse_view(filters_)) {
    auto status = filter->encodeHeaders(headers, end_stream);
    if (status != Http::FilterHeadersStatus::Continue) {
      return status;
    }
  }
  return Http::FilterHeadersStatus::Continue;
}

Http::FilterDataStatus DelegatedFilterChain::encodeData(Buffer::Instance& data, bool end_stream) {
  if (resume_iteration_) {
    return encode_iteration_->onData(data, end_stream);
  }
  for (auto& filter : std::ranges::reverse_view(filters_)) {
    auto status = filter->encodeData(data, end_stream);
    if (status != Http::FilterDataStatus::Continue) {
      return status;
    }
  }
  return Http::FilterDataStatus::Continue;
}

Http::FilterTrailersStatus
DelegatedFilterChain::encodeTrailers(Http::ResponseTrailerMap& trailers) {
  if (resume_iteration_) {
    return encode_iteration_->onTrailers(trailers);
  }
  for (auto& filter : std::ranges::reverse_view(filters_)) {
    auto status = filter->encodeTrailers(trailers);
    if (status != Http::FilterTrailersStatus::Continue) {
      return status;
    }
  }
  return Http::FilterTrailersStatus::Continue;
}

Http::FilterMetadataStatus DelegatedFilterChain::encodeMetadata(Http::MetadataMap& metadata_map) {
  // Encode operations iterate in reverse order.
  for (auto& filter : std::ranges::reverse_view(filters_)) {
    auto status = filter->encodeMetadata(metadata_map);
    if (status != Http::FilterMetadataStatus::Continue) {
      return status;
    }
  }
  return Http::FilterMetadataStatus::Continue;
}

void DelegatedFilterChain::setEncoderFilterCallbacks(
    Http::StreamEncoderFilterCallbacks& callbacks) {
  if (!resume_iteration_) {
    for (auto& filter : filters_) {
      filter->setEncoderFilterCallbacks(callbacks);
    }
    return;
  }
  encode_iteration_->setCallbacks(callbacks);
  encoder_callbacks_.reserve(filters_.size());
  for (size_t i = 0; i < filters_.size(); ++i) {
    // Encoding reaches the filter at index i at step size - 1 - i.
    encoder_callbacks_.push_back(
        std::make_unique<EncoderCallbacks>(callbacks, *encode_iteration_, filters_.size() - 1 - i));
    filters_[i]->setEncoderFilterCallbacks(*encoder_callbacks_.back());
  }
}

void DelegatedFilterChain::encodeComplete() {
  // Encode operations iterate in reverse order.
  for (auto& filter : std::ranges::reverse_view(filters_)) {
    filter->encodeComplete();
  }
}

void DelegatedFilterChain::onDestroy() {
  for (auto& filter : filters_) {
    static_cast<Http::StreamDecoderFilter&>(*filter).onDestroy();
  }
}

void DelegatedFilterChain::onStreamComplete() {
  for (auto& filter : filters_) {
    static_cast<Http::StreamDecoderFilter&>(*filter).onStreamComplete();
  }
}

} // namespace Composite
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy

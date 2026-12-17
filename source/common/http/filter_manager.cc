#include "source/common/http/filter_manager.h"

#include <functional>
#include <limits>
#include <ranges>
#include <utility>

#include "envoy/http/header_map.h"
#include "envoy/matcher/matcher.h"

#include "source/common/common/enum_to_int.h"
#include "source/common/common/scope_tracked_object_stack.h"
#include "source/common/common/scope_tracker.h"
#include "source/common/http/codes.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/header_utility.h"
#include "source/common/http/utility.h"
#include "source/common/runtime/runtime_features.h"

#include "matching/data_impl.h"

namespace Envoy {
namespace Http {

namespace {

// Shared helper for recording the latest filter used.
template <class Filters>
void recordLatestDataFilter(typename Filters::Iterator current_filter,
                            typename Filters::Element*& latest_filter, Filters& filters) {
  // If this is the first time we're calling onData, just record the current filter.
  if (latest_filter == nullptr) {
    latest_filter = current_filter->get();
    return;
  }

  // We want to keep this pointing at the latest filter in the filter list that has received the
  // onData callback. To do so, we compare the current latest with the *previous* filter. If they
  // match, then we must be processing a new filter for the first time. We omit this check if we're
  // the first filter, since the above check handles that case.
  //
  // We compare against the previous filter to avoid multiple filter iterations from resetting the
  // pointer: If we just set latest to current, then the first onData filter iteration would
  // correctly iterate over the filters and set latest, but on subsequent onData iterations
  // we'd start from the beginning again, potentially allowing filter N to modify the buffer even
  // though filter M > N was the filter that inserted data into the buffer.
  if (current_filter != filters.begin() && latest_filter == std::prev(current_filter)->get()) {
    latest_filter = current_filter->get();
  }
}

void finalizeHeaders(FilterManagerCallbacks& callbacks, StreamInfo::StreamInfo& stream_info,
                     ResponseHeaderMap& headers) {
  const auto route = stream_info.route();
  if (route && route->routeEntry() != nullptr) {
    const Formatter::Context formatter_context{
        callbacks.requestHeaders().ptr(), &headers, {}, {}, {}, &callbacks.activeSpan()};
    route->routeEntry()->finalizeResponseHeaders(headers, formatter_context, stream_info);
  }
}

// With per-filter buffer, a body added while the headers pass through the chain is moved into the
// buffer of the filter that sends it on, so the whole body is sent once from there, as with the
// shared buffer. That is the first filter that added a body to a header-only stream, or the filter
// whose continuation resumed the headers.
template <class Iterator>
void coalesceBodyAddedInHeaders(Iterator sender, Iterator current, Iterator end) {
  if (sender == end || sender == current || (*current)->buffered_data_ == nullptr) {
    return;
  }
  if ((*sender)->buffered_data_ == nullptr) {
    (*sender)->buffered_data_ = (*sender)->createBuffer();
  }
  (*sender)->buffered_data_->move(*(*current)->buffered_data_);
  (*current)->buffered_data_.reset();
}

} // namespace

// Own buffer of a filter with per-filter buffer enabled. It reports its length changes to the
// PerFilterBufferTracker of its direction instead of applying watermarks to itself. Every mutation
// of a WatermarkBuffer, including being drained as the source of a move, runs one of the overridden
// check hooks.
class PerFilterBuffer : public Buffer::WatermarkBuffer {
public:
  explicit PerFilterBuffer(PerFilterBufferTracker& tracker)
      : Buffer::WatermarkBuffer([] {}, [] {}, [] {}), tracker_(tracker) {}
  ~PerFilterBuffer() override { tracker_.release(reported_length_); }

  using Buffer::WatermarkBuffer::prepend;
  void prepend(Instance& data) override {
    tracker_.deferChecks();
    Buffer::WatermarkBuffer::prepend(data);
    tracker_.resumeChecks();
  }
  void move(Instance& rhs) override {
    tracker_.deferChecks();
    Buffer::WatermarkBuffer::move(rhs);
    tracker_.resumeChecks();
  }
  void move(Instance& rhs, uint64_t length) override {
    tracker_.deferChecks();
    Buffer::WatermarkBuffer::move(rhs, length);
    tracker_.resumeChecks();
  }
  void move(Instance& rhs, uint64_t length, bool reset_drain_trackers_and_accounting) override {
    tracker_.deferChecks();
    Buffer::WatermarkBuffer::move(rhs, length, reset_drain_trackers_and_accounting);
    tracker_.resumeChecks();
  }

protected:
  void checkHighAndOverflowWatermarks() override { tracker_.update(*this); }
  void checkLowWatermark() override { tracker_.update(*this); }

private:
  friend class PerFilterBufferTracker;

  PerFilterBufferTracker& tracker_;
  // Length last reported to the tracker.
  uint64_t reported_length_{};
};

// Records the filter as active for the scope, restoring the previously active filter on exit
// so that nested iterations do not clear the record of the outer one.
class PerFilterBufferTracker::ActiveFilterScope {
public:
  ActiveFilterScope(PerFilterBufferTracker& tracker, ActiveStreamFilterBase& filter)
      : tracker_(tracker), previous_(std::exchange(tracker.active_filter_, &filter)) {}
  ~ActiveFilterScope() { tracker_.active_filter_ = previous_; }

private:
  PerFilterBufferTracker& tracker_;
  ActiveStreamFilterBase* const previous_;
};

void PerFilterBufferTracker::update(PerFilterBuffer& buffer) {
  const uint64_t length = buffer.length();
  // The total always includes the last reported length of every live buffer.
  ASSERT(total_ >= buffer.reported_length_);
  total_ -= buffer.reported_length_;
  ASSERT(total_ <= std::numeric_limits<uint64_t>::max() - length);
  total_ += length;
  buffer.reported_length_ = length;
  check();
}

void PerFilterBufferTracker::check() {
  if (defer_depth_ > 0) {
    return;
  }
  if (high_watermark_ != 0 && total_ > high_watermark_) {
    if (!above_high_watermark_called_) {
      above_high_watermark_called_ = true;
      above_high_watermark_();
    }
    return;
  }
  if (above_high_watermark_called_ && (high_watermark_ == 0 || total_ <= low_watermark_)) {
    above_high_watermark_called_ = false;
    below_low_watermark_();
  }
}

bool ActiveStreamFilterBase::observedEndStream() const {
  return parent_.per_filter_buffer_ ? observed_end_stream_ : streamObservedEndStream();
}

bool ActiveStreamFilterBase::endStreamHeldByEarlierFilter() const {
  // Once the end of the stream has been delivered to this filter, no earlier filter holds it.
  return !end_stream_ && !parent_.per_filter_buffer_ && earlierFilterHoldsEndStream() &&
         Runtime::runtimeFeatureEnabled(
             "envoy.reloadable_features.filter_manager_continue_without_held_end_stream");
}

void ActiveStreamFilterBase::commonContinue() {
  if (!canContinue()) {
    ENVOY_STREAM_LOG(trace, "cannot continue filter chain: filter={}", *this,
                     static_cast<const void*>(this));
    return;
  }

  // A filter that resumes iteration sends on what it stopped, including the end of the stream if
  // it was holding it.
  holds_end_stream_ = false;

  // Set ScopeTrackerScopeState if there's no existing crash context.
  ScopeTrackedObjectStack encapsulated_object;
  std::optional<ScopeTrackerScopeState> state;
  if (parent_.dispatcher_.trackedObjectStackIsEmpty()) {
    restoreContextOnContinue(encapsulated_object);
    state.emplace(&encapsulated_object, parent_.dispatcher_);
  }

  ENVOY_STREAM_LOG(trace, "continuing filter chain: filter={}", *this,
                   static_cast<const void*>(this));
  ASSERT(!canIterate(),
         "Attempting to continue iteration while the IterationState is already Continue");
  // If iteration has stopped for all frame types, set iterate_from_current_filter_ to true so the
  // filter iteration starts with the current filter instead of the next one.
  if (stoppedAll()) {
    iterate_from_current_filter_ = true;
  }
  allowIteration();

  // Only resume with do1xxHeaders() if we've actually seen 1xx headers.
  if (has1xxHeaders()) {
    continued_1xx_headers_ = true;
    do1xxHeaders();
    // If the response headers have not yet come in, don't continue on with
    // headers and body. doHeaders expects request headers to exist.
    if (!parent_.filter_manager_callbacks_.responseHeaders()) {
      return;
    }
  }

  if (!canContinue()) {
    ENVOY_STREAM_LOG(trace, "cannot continue filter chain: filter={}", *this,
                     static_cast<const void*>(this));
    return;
  }

  // Make sure that we handle the zero byte data frame case. We make no effort to optimize this
  // case in terms of merging it into a header only request/response. This could be done in the
  // future.
  if (!headers_continued_) {
    headers_continued_ = true;
    doHeaders(observedEndStream() && !bufferedData() && !hasTrailers());
  }

  if (!canContinue()) {
    ENVOY_STREAM_LOG(trace, "cannot continue filter chain: filter={}", *this,
                     static_cast<const void*>(this));
    return;
  }

  doMetadata();

  if (!canContinue()) {
    ENVOY_STREAM_LOG(trace, "cannot continue filter chain: filter={}", *this,
                     static_cast<const void*>(this));
    return;
  }

  // It is possible for trailers to be added during doData(). doData() itself handles continuation
  // of trailers for the non-continuation case. Thus, we must keep track of whether we had
  // trailers prior to calling doData(). If we do, then we continue them here, otherwise we rely
  // on doData() to do so.
  const bool had_trailers_before_data = hasTrailers();
  const bool end_stream = observedEndStream() && !had_trailers_before_data;
  // Without per-filter buffer, observedEndStream() is the stream-level flag: it is set as soon as
  // the filter manager has seen the end of the stream, even if the frame that carried it was taken
  // by an earlier filter (StopIterationNoBuffer) that will inject the body later, e.g. ext_proc in
  // STREAMED body mode, and has already sent the headers on to this filter. The end of the stream
  // is then that filter's to send on: ending the stream from here would drop the body it injects
  // afterwards. So this filter sends on the data that is buffered, but not as the end of the
  // stream, and does not send on an empty buffer at all: that is only the placeholder created in
  // commonHandleAfterDataCallback() for the holding filter to resume with.
  const bool end_stream_held = end_stream && endStreamHeldByEarlierFilter();
  if (bufferedData() && !(end_stream_held && bufferedData()->length() == 0)) {
    doData(end_stream && !end_stream_held);
  }

  if (!canContinue()) {
    ENVOY_STREAM_LOG(trace, "cannot continue filter chain: filter={}", *this,
                     static_cast<const void*>(this));
    return;
  }

  if (had_trailers_before_data) {
    doTrailers();
  }

  iterate_from_current_filter_ = false;
}

bool ActiveStreamFilterBase::commonHandleAfter1xxHeadersCallback(Filter1xxHeadersStatus status) {
  ASSERT(parent_.state_.has_1xx_headers_);
  ASSERT(!continued_1xx_headers_);
  ASSERT(canIterate());

  switch (status) {
  case Filter1xxHeadersStatus::Continue:
    continued_1xx_headers_ = true;
    return true;
  case Filter1xxHeadersStatus::StopIteration:
    iteration_state_ = IterationState::StopSingleIteration;
    return false;
  }

  PANIC_DUE_TO_CORRUPT_ENUM;
}

bool ActiveStreamFilterBase::commonHandleAfterHeadersCallback(FilterHeadersStatus status,
                                                              bool& end_stream) {
  ASSERT(!headers_continued_);
  ASSERT(canIterate());

  switch (status) {
  case FilterHeadersStatus::StopIteration:
    iteration_state_ = IterationState::StopSingleIteration;
    break;
  case FilterHeadersStatus::StopAllIterationAndBuffer:
    iteration_state_ = IterationState::StopAllBuffer;
    break;
  case FilterHeadersStatus::StopAllIterationAndWatermark:
    iteration_state_ = IterationState::StopAllWatermark;
    break;
  case FilterHeadersStatus::ContinueAndDontEndStream:
    end_stream = false;
    headers_continued_ = true;
    ENVOY_STREAM_LOG(debug, "converting to headers and body (body not available yet)", parent_);
    break;
  case FilterHeadersStatus::Continue:
    headers_continued_ = true;
    break;
  }

  handleMetadataAfterHeadersCallback();

  if (stoppedAll() || status == FilterHeadersStatus::StopIteration) {
    return false;
  } else {
    return true;
  }
}

void ActiveStreamFilterBase::commonHandleBufferData(Buffer::Instance& provided_data) {

  // The way we do buffering is a little complicated which is why we have this common function
  // which is used for both encoding and decoding. When data first comes into our filter pipeline,
  // we send it through. Any filter can choose to stop iteration and buffer or not. If we then
  // continue iteration in the future, we use the buffered data. A future filter can stop and
  // buffer again. In this case, since we are already operating on buffered data, we don't
  // rebuffer, because we assume the filter has modified the buffer as it wishes in place.
  if (bufferedData().get() != &provided_data) {
    if (!bufferedData()) {
      bufferedData() = createBuffer();
    }
    bufferedData()->move(provided_data);
  }
}

bool ActiveStreamFilterBase::commonHandleAfterDataCallback(
    FilterDataStatus status, Buffer::Instance& provided_data, bool& buffer_was_streaming,
    bool provided_data_nonempty_before_callback) {

  if (status == FilterDataStatus::Continue) {
    if (iteration_state_ == IterationState::StopSingleIteration) {
      commonHandleBufferData(provided_data);
      commonContinue();
      return false;
    } else {
      ASSERT(headers_continued_);
      // A filter that is already iterating may drain the current frame into the filter-manager
      // buffer via addDecoded/EncodedData() and then return Continue (e.g. a wasm filter resuming
      // after buffering a body chunk while paused on headers). The signature of that drain is: the
      // filter called addData during this callback (`filter_added_data_in_data_callback_`) and the
      // frame went from non-empty to empty because its content was moved into bufferedData(). In
      // that case forward the buffered frame down the chain so it is not silently lost. The
      // non-empty-before + empty-after + flag checks keep this narrow: filters that add a
      // *separate* buffer (e.g. the StopAll test filter, including on a zero-length end_stream
      // frame) or that empty the frame without calling addData (e.g. a compressor buffering
      // internally) do not match and are handled by the existing path. See
      // https://github.com/envoyproxy/envoy/issues/46841.
      if (parent_.state_.filter_added_data_in_data_callback_ &&
          provided_data_nonempty_before_callback && provided_data.length() == 0 && bufferedData() &&
          bufferedData().get() != &provided_data && bufferedData()->length() > 0 &&
          // With per-filter buffer, data replayed from an earlier filter's buffer is always moved
          // into this filter's own buffer by addDecodedData()/addEncodedData(), so it must
          // always be forwarded.
          (parent_.per_filter_buffer_ ||
           Runtime::runtimeFeatureEnabled(
               "envoy.reloadable_features.filter_manager_forward_added_data_on_continue"))) {
        provided_data.move(*bufferedData());
      }
    }
  } else {
    iteration_state_ = IterationState::StopSingleIteration;
    if (status == FilterDataStatus::StopIterationAndBuffer ||
        status == FilterDataStatus::StopIterationAndWatermark) {
      buffer_was_streaming = status == FilterDataStatus::StopIterationAndWatermark;
      commonHandleBufferData(provided_data);
    } else {
      // StopIterationNoBuffer: the filter has consumed the data. With per-filter buffer, drop
      // whatever it left, as the codecs do for the data they dispatch. Otherwise data replayed
      // from an earlier filter's buffer would stay there and be replayed again. A filter replayed
      // its own buffer (after StopAll) keeps it: e.g. the router keeps the body there for retries.
      if (parent_.per_filter_buffer_ && &provided_data != bufferedData().get()) {
        provided_data.drain(provided_data.length());
      }
      // The filter took the frame that ended the stream, without leaving it to the filter
      // manager: from now on the end of the stream is this filter's to send on, by resuming
      // iteration or by injecting it. See holds_end_stream_. This is not the case if the filter
      // added trailers, which carry the end of the stream instead and are forwarded by the filter
      // manager, if it moved the frame into the filter manager's buffer with
      // addDecodedData()/addEncodedData(), where a later filter that resumes sends it on as it
      // does for StopIterationAndBuffer, or if it has already injected the end of the stream.
      if (end_stream_ && !hasTrailers() && !parent_.state_.filter_added_data_in_data_callback_ &&
          !end_stream_injected_) {
        holds_end_stream_ = true;
      }
      if (observedEndStream() && !hasTrailers() && !bufferedData() &&
          // If the stream is destroyed, no need to handle the data buffer or trailers.
          // This can occur if the filter calls sendLocalReply.
          !parent_.state_.destroyed_) {
        // If this filter is doing StopIterationNoBuffer and this stream is terminated with a zero
        // byte data frame, we need to create an empty buffer to make sure that when
        // commonContinue is called, the pipeline resumes with an empty data frame with
        // end_stream = true
        ASSERT(end_stream_);
        bufferedData() = createBuffer();
      }
    }

    return false;
  }

  return true;
}

bool ActiveStreamFilterBase::commonHandleAfterTrailersCallback(FilterTrailersStatus status) {

  if (status == FilterTrailersStatus::Continue) {
    if (iteration_state_ == IterationState::StopSingleIteration) {
      // Trailers are this filter's last frame. If it was resuming from StopAllIteration and
      // re-buffered the body before returning Continue from its trailers callback, this nested
      // commonContinue() runs while the outer resume still has iterate_from_current_filter_ set;
      // clear it so the nested pass starts at the next filter rather than re-entering this one
      // (which already has end_stream_ set).
      if (parent_.forward_held_trailers_) {
        iterate_from_current_filter_ = false;
      }
      commonContinue();
      return false;
    } else {
      ASSERT(headers_continued_);
    }
  } else if (status == FilterTrailersStatus::StopIteration) {
    if (canIterate()) {
      iteration_state_ = IterationState::StopSingleIteration;
    }
    return false;
  }

  return true;
}

OptRef<const Network::Connection> ActiveStreamFilterBase::connection() {
  return parent_.connection();
}

Event::Dispatcher& ActiveStreamFilterBase::dispatcher() { return parent_.dispatcher_; }

StreamInfo::StreamInfo& ActiveStreamFilterBase::streamInfo() { return parent_.streamInfo(); }

Tracing::Span& ActiveStreamFilterBase::activeSpan() {
  return parent_.filter_manager_callbacks_.activeSpan();
}

const ScopeTrackedObject& ActiveStreamFilterBase::scope() {
  return parent_.filter_manager_callbacks_.scope();
}

void ActiveStreamFilterBase::restoreContextOnContinue(
    ScopeTrackedObjectStack& tracked_object_stack) {
  parent_.contextOnContinue(tracked_object_stack);
}

OptRef<const Tracing::Config> ActiveStreamFilterBase::tracingConfig() const {
  return parent_.filter_manager_callbacks_.tracingConfig();
}

OptRef<const Upstream::ClusterInfo> ActiveStreamFilterBase::clusterInfo() {
  return parent_.filter_manager_callbacks_.clusterInfo();
}

Upstream::ClusterInfoConstSharedPtr ActiveStreamFilterBase::clusterInfoSharedPtr() {
  return parent_.filter_manager_callbacks_.clusterInfoSharedPtr();
}

OptRef<const Router::Route> ActiveStreamFilterBase::route() { return getRoute(); }

OptRef<const Router::Route> ActiveStreamFilterBase::getRoute() const {
  if (parent_.filter_manager_callbacks_.downstreamCallbacks()) {
    return parent_.filter_manager_callbacks_.downstreamCallbacks()->route(nullptr);
  }
  return parent_.streamInfo().route();
}

Router::RouteConstSharedPtr ActiveStreamFilterBase::routeSharedPtr() { return getRouteSharedPtr(); }

Router::RouteConstSharedPtr ActiveStreamFilterBase::getRouteSharedPtr() const {
  if (parent_.filter_manager_callbacks_.downstreamCallbacks()) {
    return parent_.filter_manager_callbacks_.downstreamCallbacks()->routeSharedPtr(nullptr);
  }
  return parent_.streamInfo().routeSharedPtr();
}

void ActiveStreamFilterBase::resetIdleTimer() {
  parent_.filter_manager_callbacks_.resetIdleTimer();
}

const Router::RouteSpecificFilterConfig*
ActiveStreamFilterBase::mostSpecificPerFilterConfig() const {
  const auto current_route = getRoute();
  if (!current_route) {
    return nullptr;
  }
  return current_route->mostSpecificPerFilterConfig(filter_context_.config_name);
}

Router::RouteSpecificFilterConfigs ActiveStreamFilterBase::perFilterConfigs() const {
  const auto current_route = getRoute();
  if (!current_route) {
    return {};
  }

  return current_route->perFilterConfigs(filter_context_.config_name);
}

Http1StreamEncoderOptionsOptRef ActiveStreamFilterBase::http1StreamEncoderOptions() {
  // TODO(mattklein123): At some point we might want to actually wrap this interface but for now
  // we give the filter direct access to the encoder options.
  return parent_.filter_manager_callbacks_.http1StreamEncoderOptions();
}

OptRef<DownstreamStreamFilterCallbacks> ActiveStreamFilterBase::downstreamCallbacks() {
  return parent_.filter_manager_callbacks_.downstreamCallbacks();
}

OptRef<UpstreamStreamFilterCallbacks> ActiveStreamFilterBase::upstreamCallbacks() {
  return parent_.filter_manager_callbacks_.upstreamCallbacks();
}

RequestHeaderMapOptRef ActiveStreamFilterBase::requestHeaders() {
  return parent_.filter_manager_callbacks_.requestHeaders();
}
RequestTrailerMapOptRef ActiveStreamFilterBase::requestTrailers() {
  return parent_.filter_manager_callbacks_.requestTrailers();
}
ResponseHeaderMapOptRef ActiveStreamFilterBase::informationalHeaders() {
  return parent_.filter_manager_callbacks_.informationalHeaders();
}
ResponseHeaderMapOptRef ActiveStreamFilterBase::responseHeaders() {
  return parent_.filter_manager_callbacks_.responseHeaders();
}
ResponseTrailerMapOptRef ActiveStreamFilterBase::responseTrailers() {
  return parent_.filter_manager_callbacks_.responseTrailers();
}

void ActiveStreamFilterBase::setBufferLimit(uint64_t limit) { parent_.setBufferLimit(limit); }

uint64_t ActiveStreamFilterBase::bufferLimit() { return parent_.buffer_limit_; }

void ActiveStreamFilterBase::sendLocalReply(
    Code code, absl::string_view body,
    std::function<void(ResponseHeaderMap& headers)> modify_headers,
    const std::optional<Grpc::Status::GrpcStatus> grpc_status, absl::string_view details) {
  if (!parent_.streamDestroyedOrReset() && parent_.prepared_local_reply_ == nullptr &&
      !parent_.localReplyStreamInfo().filterState()->hasIndexedData(
          StreamInfo::FilterStateIndex::LocalReplyOwner)) {
    parent_.localReplyStreamInfo()
        .filterState()
        ->setIndexedData<StreamInfo::FilterStateIndex::LocalReplyOwner>(
            std::make_shared<LocalReplyOwnerObject>(filter_context_.config_name),
            StreamInfo::FilterState::LifeSpan::FilterChain);
  }

  parent_.sendLocalReply(code, body, modify_headers, grpc_status, details);
}

bool ActiveStreamDecoderFilter::canContinue() {
  // It is possible for the connection manager to respond directly to a request even while
  // a filter is trying to continue. If a response has already happened, we should not
  // continue to further filters. A concrete example of this is a filter buffering data, the
  // last data frame comes in and the filter continues, but the final buffering takes the stream
  // over the high watermark such that a 413 is returned.
  return !parent_.stopDecoderFilterChain();
}

bool ActiveStreamEncoderFilter::canContinue() {
  // As with ActiveStreamDecoderFilter::canContinue() make sure we do not
  // continue if a local reply has been sent or ActiveStreamDecoderFilter::recreateStream() is
  // called, etc.
  return !parent_.streamDestroyedOrReset() && !parent_.state_.encoder_filter_chain_complete_ &&
         !parent_.stopEncoderFilterChain();
}

Buffer::InstancePtr ActiveStreamDecoderFilter::createBuffer() {
  if (parent_.per_filter_buffer_) {
    return std::make_unique<PerFilterBuffer>(parent_.request_buffer_tracker_);
  }
  auto buffer = dispatcher().getWatermarkFactory().createBuffer(
      [this]() -> void { parent_.requestDataDrained(); },
      [this]() -> void { parent_.requestDataTooLarge(this); },
      []() -> void { /* TODO(adisuissa): Handle overflow watermark */ });
  buffer->setWatermarks(parent_.buffer_limit_);
  return buffer;
}

Buffer::InstancePtr& ActiveStreamDecoderFilter::bufferedData() {
  return parent_.per_filter_buffer_ ? buffered_data_ : parent_.buffered_request_data_;
}

bool ActiveStreamDecoderFilter::streamObservedEndStream() const {
  return parent_.decoderObservedEndStream();
}

bool ActiveStreamDecoderFilter::earlierFilterHoldsEndStream() const {
  for (auto entry = parent_.decoder_filters_.begin(); entry != entry_; entry++) {
    if ((*entry)->holds_end_stream_) {
      return true;
    }
  }
  return false;
}

void ActiveStreamDecoderFilter::doHeaders(bool end_stream) {
  parent_.decodeHeaders(this, *parent_.filter_manager_callbacks_.requestHeaders(), end_stream);
}

void ActiveStreamDecoderFilter::doData(bool end_stream) {
  parent_.decodeData(this, *bufferedData(), end_stream,
                     FilterManager::FilterIterationStartState::CanStartFromCurrent);
}

void ActiveStreamDecoderFilter::doTrailers() {
  if (parent_.forward_held_trailers_) {
    parent_.forwardRequestTrailers();
    return;
  }
  parent_.decodeTrailers(this, *parent_.filter_manager_callbacks_.requestTrailers());
}
bool ActiveStreamDecoderFilter::hasTrailers() {
  return parent_.filter_manager_callbacks_.requestTrailers().has_value();
}

void ActiveStreamDecoderFilter::drainSavedRequestMetadata() {
  ASSERT(saved_request_metadata_ != nullptr);
  for (auto& metadata_map : *getSavedRequestMetadata()) {
    parent_.decodeMetadata(this, *metadata_map);
  }
  getSavedRequestMetadata()->clear();
}

void ActiveStreamDecoderFilter::handleMetadataAfterHeadersCallback() {
  if (parent_.state_.decoder_filter_chain_aborted_) {
    // The decoder filter chain has been aborted, possibly due to a local reply. In this case,
    // there's no reason to decode saved metadata.
    getSavedRequestMetadata()->clear();
    return;
  }
  // If we drain accumulated metadata, the iteration must start with the current filter.
  const bool saved_state = iterate_from_current_filter_;
  iterate_from_current_filter_ = true;
  // If decodeHeaders() returns StopAllIteration, we should skip draining metadata, and wait
  // for doMetadata() to drain the metadata after iteration continues.
  if (!stoppedAll() && saved_request_metadata_ != nullptr && !getSavedRequestMetadata()->empty()) {
    drainSavedRequestMetadata();
  }
  // Restores the original value of iterate_from_current_filter_.
  iterate_from_current_filter_ = saved_state;
}

RequestTrailerMap& ActiveStreamDecoderFilter::addDecodedTrailers() {
  // The added trailers are held at this filter's position.
  parent_.request_trailers_state_ = {this, true};
  return parent_.addDecodedTrailers();
}

void ActiveStreamDecoderFilter::addDecodedData(Buffer::Instance& data, bool streaming) {
  parent_.addDecodedData(*this, data, streaming);
}

MetadataMapVector& ActiveStreamDecoderFilter::addDecodedMetadata() {
  return parent_.addDecodedMetadata();
}

void ActiveStreamDecoderFilter::injectDecodedDataToFilterChain(Buffer::Instance& data,
                                                               bool end_stream) {
  injectDecodedHeadersToFilterChain(false);
  // The end-of-stream marker originates (or is retracted) at this filter's position.
  observed_end_stream_ = end_stream;
  // A filter that injects the end of the stream no longer holds it. A non-terminal injection
  // leaves it holding the rest.
  holds_end_stream_ = holds_end_stream_ && !end_stream;
  end_stream_injected_ = end_stream_injected_ || end_stream;
  // With per-filter buffer, the stream-level flag is left untouched: it records what the
  // downstream client actually sent. Pending injection is tracked separately, so the lifecycle
  // checks can still tell that the request body is not fully through.
  if (parent_.per_filter_buffer_) {
    parent_.state().decoder_injection_pending_ = !end_stream;
  } else if (parent_.inject_data_with_state_update_) {
    parent_.state().observed_decode_end_stream_ = end_stream;
  }
  ENVOY_STREAM_LOG(trace, "injectDecodedDataToFilterChain with end_stream: {}", parent_,
                   end_stream);
  parent_.decodeData(this, data, end_stream,
                     FilterManager::FilterIterationStartState::CanStartFromCurrent);
}

void ActiveStreamDecoderFilter::injectDecodedHeadersToFilterChain(bool end_stream) {
  if (!headers_continued_) {
    headers_continued_ = true;
    // Headers injected with end of stream carry the marker from this filter's position.
    observed_end_stream_ |= end_stream;
    // As do they when this filter was holding the end of the stream: it has now sent it on.
    holds_end_stream_ = holds_end_stream_ && !end_stream;
    end_stream_injected_ = end_stream_injected_ || end_stream;
    doHeaders(end_stream);
  }
}

OptRef<WebTransportSession> ActiveStreamDecoderFilter::webTransportSession() {
  return parent_.webTransportSession();
}

void ActiveStreamDecoderFilter::continueDecoding() { commonContinue(); }
const Buffer::Instance* ActiveStreamDecoderFilter::decodingBuffer() { return bufferedData().get(); }

bool ActiveStreamDecoderFilter::shouldLoadShed() const { return parent_.shouldLoadShed(); }

void ActiveStreamDecoderFilter::modifyDecodingBuffer(
    std::function<void(Buffer::Instance&)> callback) {
  PerFilterBufferTracker::ActiveFilterScope buffer_scope(parent_.request_buffer_tracker_, *this);
  // With per-filter buffer, the filter only modifies the data it holds itself.
  ASSERT(parent_.per_filter_buffer_ || parent_.state_.latest_data_decoding_filter_ == this);
  if (parent_.per_filter_buffer_ && bufferedData() == nullptr) {
    IS_ENVOY_BUG("modifyDecodingBuffer() called by a filter that holds no buffered data");
    return;
  }
  callback(*bufferedData());
}

void ActiveStreamDecoderFilter::sendLocalReply(
    Code code, absl::string_view body,
    std::function<void(ResponseHeaderMap& headers)> modify_headers,
    const std::optional<Grpc::Status::GrpcStatus> grpc_status, absl::string_view details) {
  ActiveStreamFilterBase::sendLocalReply(code, body, modify_headers, grpc_status, details);
}

void ActiveStreamDecoderFilter::sendGoAwayAndClose(bool graceful) {
  parent_.sendGoAwayAndClose(graceful);
}

void ActiveStreamDecoderFilter::encode1xxHeaders(ResponseHeaderMapPtr&& headers) {
  // If Envoy is not configured to proxy 100-Continue responses, swallow the 100 Continue
  // here. This avoids the potential situation where Envoy strips Expect: 100-Continue and sends a
  // 100-Continue, then proxies a duplicate 100 Continue from upstream.
  if (parent_.proxy_100_continue_) {
    parent_.filter_manager_callbacks_.setInformationalHeaders(std::move(headers));
    parent_.encode1xxHeaders(nullptr, *parent_.filter_manager_callbacks_.informationalHeaders());
  }
}

void ActiveStreamDecoderFilter::stopDecodingIfNonTerminalFilterEncodedEndStream(
    bool encoded_end_stream) {
  // Encoding end_stream by a non-terminal filters (i.e. cache filter) always causes the decoding to
  // be stopped even if independent half-close is enabled. For simplicity, independent half-close is
  // allowed only when the terminal (router) filter is encoding the response.
  if (encoded_end_stream && !parent_.isTerminalDecoderFilter(*this) &&
      !parent_.state_.decoder_filter_chain_complete_) {
    parent_.state_.decoder_filter_chain_aborted_ = true;
  }
}

void ActiveStreamDecoderFilter::encodeHeaders(ResponseHeaderMapPtr&& headers, bool end_stream,
                                              absl::string_view details) {
  stopDecodingIfNonTerminalFilterEncodedEndStream(end_stream);
  parent_.streamInfo().setResponseCodeDetails(details);
  parent_.filter_manager_callbacks_.setResponseHeaders(std::move(headers));
  parent_.encodeHeaders(nullptr, *parent_.filter_manager_callbacks_.responseHeaders(), end_stream);
}

void ActiveStreamDecoderFilter::encodeData(Buffer::Instance& data, bool end_stream) {
  stopDecodingIfNonTerminalFilterEncodedEndStream(end_stream);
  parent_.encodeData(nullptr, data, end_stream,
                     FilterManager::FilterIterationStartState::CanStartFromCurrent);
}

void ActiveStreamDecoderFilter::encodeTrailers(ResponseTrailerMapPtr&& trailers) {
  stopDecodingIfNonTerminalFilterEncodedEndStream(true);
  parent_.filter_manager_callbacks_.setResponseTrailers(std::move(trailers));
  parent_.encodeTrailers(nullptr, *parent_.filter_manager_callbacks_.responseTrailers());
}

void ActiveStreamDecoderFilter::encodeMetadata(MetadataMapPtr&& metadata_map_ptr) {
  parent_.encodeMetadata(nullptr, std::move(metadata_map_ptr));
}

void ActiveStreamDecoderFilter::onDecoderFilterAboveWriteBufferHighWatermark() {
  parent_.filter_manager_callbacks_.onDecoderFilterAboveWriteBufferHighWatermark();
}

void FilterManager::requestDataTooLarge(ActiveStreamFilterBase* owner) {
  ENVOY_STREAM_LOG(debug, "request data too large watermark exceeded", *this);
  if (state_.decoder_filters_streaming_) {
    state_.request_buffer_backpressure_applied_ = true;
    filter_manager_callbacks_.onDecoderFilterAboveWriteBufferHighWatermark();
  } else {
    filter_manager_callbacks_.onRequestDataTooLarge();
    if (owner != nullptr) {
      owner->sendLocalReply(Code::PayloadTooLarge, CodeUtility::toString(Code::PayloadTooLarge),
                            nullptr, std::nullopt,
                            StreamInfo::ResponseCodeDetails::get().RequestPayloadTooLarge);
    } else {
      sendLocalReply(Code::PayloadTooLarge, CodeUtility::toString(Code::PayloadTooLarge), nullptr,
                     std::nullopt, StreamInfo::ResponseCodeDetails::get().RequestPayloadTooLarge);
    }
  }
}

void FilterManager::maybeContinueDecoding(StreamDecoderFilters::Iterator continue_data_entry) {
  if (continue_data_entry != decoder_filters_.end()) {
    // We use the continueDecoding() code since it will correctly handle not calling
    // decodeHeaders() again. Fake setting StopSingleIteration since the continueDecoding() code
    // expects it.
    ASSERT((*continue_data_entry)->bufferedData() != nullptr);
    (*continue_data_entry)->iteration_state_ =
        ActiveStreamFilterBase::IterationState::StopSingleIteration;
    (*continue_data_entry)->continueDecoding();
  }
}

void FilterManager::decodeHeaders(ActiveStreamDecoderFilter* filter, RequestHeaderMap& headers,
                                  bool end_stream) {
  // If the stream has been reset, do not process any more frames.
  if (stopDecoderFilterChain()) {
    return;
  }

  // Headers filter iteration should always start with the next filter if available.
  StreamDecoderFilters::Iterator entry =
      commonDecodePrefix(filter, FilterIterationStartState::AlwaysStartFromNext);
  StreamDecoderFilters::Iterator continue_data_entry = decoder_filters_.end();
  // When a continuation resumes the headers without the end of stream, the resuming filter sends
  // its body on after the headers, so it also sends a body added by later filters.
  const StreamDecoderFilters::Iterator resumed_entry =
      (filter != nullptr && !end_stream) ? filter->entry() : decoder_filters_.end();
  bool terminal_filter_decoded_end_stream = false;
  ASSERT(!state_.decoder_filter_chain_complete_ || entry == decoder_filters_.end() ||
         (*entry)->end_stream_);

  for (; entry != decoder_filters_.end(); entry++) {
    ENVOY_EXECUTION_SCOPE(trackedStream(), &(*entry)->filter_context_);
    ASSERT(!(state_.filter_call_state_ & FilterCallState::DecodeHeaders));
    state_.filter_call_state_ |= FilterCallState::DecodeHeaders;
    (*entry)->end_stream_ = (end_stream && continue_data_entry == decoder_filters_.end());
    // |= as the marker latches: a later non-terminal delivery must not retract it.
    (*entry)->observed_end_stream_ |= (*entry)->end_stream_;
    if ((*entry)->end_stream_) {
      state_.filter_call_state_ |= FilterCallState::EndOfStream;
    }
    FilterHeadersStatus status = (*entry)->decodeHeaders(headers, (*entry)->end_stream_);
    state_.filter_call_state_ &= ~FilterCallState::DecodeHeaders;
    if ((*entry)->end_stream_) {
      state_.filter_call_state_ &= ~FilterCallState::EndOfStream;
    }
    if (state_.decoder_filter_chain_aborted_) {
      ENVOY_STREAM_LOG(trace,
                       "decodeHeaders filter iteration aborted due to local reply: filter={}",
                       *this, (*entry)->filter_context_.config_name);
      // Finish this filter's bookkeeping, including decodeComplete(), before running the prepared
      // local reply. Running the local reply encodes the response and may complete or reset the
      // stream synchronously, destroying the filters.
      status = FilterHeadersStatus::StopIteration;
      (*entry)->processed_headers_ = true;
      (*entry)->commonHandleAfterHeadersCallback(status, end_stream);
      if ((*entry)->end_stream_ && !state_.destroyed_) {
        ASSERT(!(state_.filter_call_state_ & FilterCallState::DecodeComplete));
        state_.filter_call_state_ |= FilterCallState::DecodeComplete;
        (*entry)->handle_->decodeComplete();
        state_.filter_call_state_ &= ~FilterCallState::DecodeComplete;
      }
      finishAbortedDecode(end_stream);
      return;
    }

    ASSERT(!(status == FilterHeadersStatus::ContinueAndDontEndStream && !(*entry)->end_stream_),
           "Filters should not return FilterHeadersStatus::ContinueAndDontEndStream from "
           "decodeHeaders when end_stream is already false");

    ENVOY_STREAM_LOG(trace, "decode headers called: filter={} status={}", *this,
                     (*entry)->filter_context_.config_name, static_cast<uint64_t>(status));

    (*entry)->processed_headers_ = true;

    const auto continue_iteration = (*entry)->commonHandleAfterHeadersCallback(status, end_stream);
    if (per_filter_buffer_) {
      coalesceBodyAddedInHeaders(continue_data_entry != decoder_filters_.end() ? continue_data_entry
                                                                               : resumed_entry,
                                 entry, decoder_filters_.end());
    }
    ENVOY_BUG(!continue_iteration || !stopDecoderFilterChain(),
              fmt::format(
                  "filter={} did not return StopAll or StopIteration after sending a local reply.",
                  (*entry)->filter_context_.config_name));

    // If this filter ended the stream, decodeComplete() should be called for it.
    if ((*entry)->end_stream_ && !state_.destroyed_) {
      ASSERT(!(state_.filter_call_state_ & FilterCallState::DecodeComplete));
      state_.filter_call_state_ |= FilterCallState::DecodeComplete;
      (*entry)->handle_->decodeComplete();
      state_.filter_call_state_ &= ~FilterCallState::DecodeComplete;
      if (state_.decoder_filter_chain_aborted_) {
        ENVOY_STREAM_LOG(trace,
                         "decodeComplete filter iteration aborted due to local reply: filter={}",
                         *this, (*entry)->filter_context_.config_name);
        finishAbortedDecode(end_stream);
        return;
      }
    }

    // Skip processing metadata after sending local reply
    if (stopDecoderFilterChain() && std::next(entry) != decoder_filters_.end()) {
      return;
    }

    const bool new_metadata_added = processNewlyAddedMetadata();
    // If end_stream is set in headers, and a filter adds new metadata, we need to delay end_stream
    // in headers by inserting an empty data frame with end_stream set. The empty data frame is sent
    // after the new metadata.
    if ((*entry)->end_stream_ && new_metadata_added && !(*entry)->bufferedData()) {
      Buffer::OwnedImpl empty_data("");
      ENVOY_STREAM_LOG(
          trace, "inserting an empty data frame for end_stream due metadata being added.", *this);
      // Metadata frame doesn't carry end of stream bit. We need an empty data frame to end the
      // stream.
      addDecodedData(*(*entry), empty_data, true);
    }

    if (!continue_iteration && std::next(entry) != decoder_filters_.end()) {
      // Stop iteration IFF this is not the last filter. If it is the last filter, continue with
      // processing since we need to handle the case where a terminal filter wants to buffer, but
      // a previous filter has added body.
      maybeContinueDecoding(continue_data_entry);
      return;
    }

    // Here we handle the case where we have a header only request, but a filter adds a body
    // to it. We need to not raise end_stream = true to further filters during inline iteration.
    if (end_stream && (*entry)->bufferedData() && continue_data_entry == decoder_filters_.end()) {
      continue_data_entry = entry;
    }
    // The decoder filter chain is finished here if the following is true:
    // 1. the last filter has observed the end_stream AND
    // 2. no filter, including the last filter, has injected body during header iteration.
    // If body was injected the end_stream will be processed in the `decodeData()` method below.
    const bool no_body_was_injected = continue_data_entry == decoder_filters_.end();
    terminal_filter_decoded_end_stream =
        (std::next(entry) == decoder_filters_.end() && (*entry)->end_stream_) &&
        no_body_was_injected;
  }

  maybeContinueDecoding(continue_data_entry);
  if (state_.destroyed_) {
    return;
  }

  if (end_stream) {
    disarmRequestTimeout();
  }
  maybeEndDecode(terminal_filter_decoded_end_stream);
}

void FilterManager::decodeData(ActiveStreamDecoderFilter* filter, Buffer::Instance& data,
                               bool end_stream,
                               FilterIterationStartState filter_iteration_start_state) {
  ScopeTrackerScopeState scope(this, dispatcher_);
  filter_manager_callbacks_.resetIdleTimer();

  // If a response is complete or a reset has been sent, filters do not care about further body
  // data. Just drop it.
  if (stopDecoderFilterChain()) {
    return;
  }

  auto trailers_added_entry = decoder_filters_.end();
  const bool trailers_exists_at_start = filter_manager_callbacks_.requestTrailers().has_value();
  // Filter iteration may start at the current filter.
  StreamDecoderFilters::Iterator entry = commonDecodePrefix(filter, filter_iteration_start_state);
  bool terminal_filter_decoded_end_stream = false;
  ASSERT(!state_.decoder_filter_chain_complete_ || entry == decoder_filters_.end() ||
         (*entry)->end_stream_);

  for (; entry != decoder_filters_.end(); entry++) {
    ENVOY_EXECUTION_SCOPE(trackedStream(), &(*entry)->filter_context_);
    PerFilterBufferTracker::ActiveFilterScope buffer_scope(request_buffer_tracker_, **entry);
    // Recorded before the stop-all check: data parked at a stop-all filter has passed every
    // earlier filter, so the filter holding it is the one allowed to modify it.
    recordLatestDataFilter(entry, state_.latest_data_decoding_filter_, decoder_filters_);
    // If the filter pointed by entry has stopped for all frame types, return now.
    if (handleDataIfStopAll(**entry, data, state_.decoder_filters_streaming_, end_stream)) {
      return;
    }
    // If end_stream_ is marked for a filter, the data is not for this filter and filters after.
    //
    // In following case, ActiveStreamFilterBase::commonContinue() could be called recursively and
    // its doData() is called with wrong data.
    //
    //  There are 3 decode filters and "wrapper" refers to ActiveStreamFilter object.
    //
    //  filter0->decodeHeaders(_, true)
    //    return STOP
    //  filter0->continueDecoding()
    //    wrapper0->commonContinue()
    //      wrapper0->decodeHeaders(_, _, true)
    //        filter1->decodeHeaders(_, true)
    //          filter1->addDecodeData()
    //          return CONTINUE
    //        filter2->decodeHeaders(_, false)
    //          return CONTINUE
    //        wrapper1->commonContinue() // Detects data is added.
    //          wrapper1->doData()
    //            wrapper1->decodeData()
    //              filter2->decodeData(_, true)
    //                 return CONTINUE
    //      wrapper0->doData() // This should not be called
    //        wrapper0->decodeData()
    //          filter1->decodeData(_, true)  // It will cause assertions.
    //
    // One way to solve this problem is to mark end_stream_ for each filter.
    // If a filter is already marked as end_stream_ when decodeData() is called, bails out the
    // whole function. If just skip the filter, the codes after the loop will be called with
    // wrong data. For encodeData, the response_encoder->encode() will be called.
    if ((*entry)->end_stream_) {
      return;
    }
    ASSERT(!(state_.filter_call_state_ & FilterCallState::DecodeData));

    // We check the request_trailers_ pointer here in case addDecodedTrailers
    // is called in decodeData during a previous filter invocation, at which point we communicate to
    // the current and future filters that the stream has not yet ended.
    if (end_stream) {
      state_.filter_call_state_ |= FilterCallState::EndOfStream;
    }

    state_.filter_call_state_ |= FilterCallState::DecodeData;
    state_.filter_added_data_in_data_callback_ = false;
    const bool data_nonempty_before_callback = data.length() > 0;
    (*entry)->end_stream_ = end_stream && !filter_manager_callbacks_.requestTrailers();
    // |= as the marker latches: when trailers are parked at this filter, its own buffered data
    // is replayed to it with end_stream false, and that delivery must not retract the marker.
    (*entry)->observed_end_stream_ |= (*entry)->end_stream_;
    FilterDataStatus status = (*entry)->handle_->decodeData(data, (*entry)->end_stream_);
    state_.filter_call_state_ &= ~FilterCallState::DecodeData;
    if (end_stream) {
      state_.filter_call_state_ &= ~FilterCallState::EndOfStream;
    }
    if ((*entry)->end_stream_ && !state_.destroyed_) {
      ASSERT(!(state_.filter_call_state_ & FilterCallState::DecodeComplete));
      state_.filter_call_state_ |= FilterCallState::DecodeComplete;
      (*entry)->handle_->decodeComplete();
      state_.filter_call_state_ &= ~FilterCallState::DecodeComplete;
    }
    ENVOY_STREAM_LOG(trace, "decode data called: filter={} status={}", *this,
                     (*entry)->filter_context_.config_name, static_cast<uint64_t>(status));
    if (state_.decoder_filter_chain_aborted_) {
      ENVOY_STREAM_LOG(trace, "decodeData filter iteration aborted due to local reply: filter={}",
                       *this, (*entry)->filter_context_.config_name);
      finishAbortedDecode(end_stream);
      return;
    }

    processNewlyAddedMetadata();

    if (!trailers_exists_at_start && filter_manager_callbacks_.requestTrailers() &&
        trailers_added_entry == decoder_filters_.end()) {
      end_stream = false;
      trailers_added_entry = entry;
    }

    // The decoder filter chain is finished here if the following is true:
    // 1. the last filter has observed the end_stream AND
    // 2. no filter, including the last filter, has injected trailers during header iteration.
    //    NOTE: end_stream is set to false above if a filter injected trailers.
    // If trailers were injected the end_stream will be processed in the `decodeTrailers()` method
    // below.
    terminal_filter_decoded_end_stream = end_stream && std::next(entry) == decoder_filters_.end();

    if (!(*entry)->commonHandleAfterDataCallback(status, data, state_.decoder_filters_streaming_,
                                                 data_nonempty_before_callback) &&
        std::next(entry) != decoder_filters_.end()) {
      // Stop iteration IFF this is not the last filter. If it is the last filter, continue with
      // processing since we need to handle the case where a terminal filter wants to buffer, but
      // a previous filter has added trailers.
      break;
    }
  }

  if (state_.destroyed_) {
    return;
  }

  if (forward_held_trailers_) {
    // Trailers added in this pass follow the data from the filter holding them, if it iterates.
    forwardRequestTrailers();
  } else if (trailers_added_entry != decoder_filters_.end()) {
    // If trailers were adding during decodeData we need to trigger decodeTrailers in order
    // to allow filters to process the trailers.
    decodeTrailers(trailers_added_entry->get(), *filter_manager_callbacks_.requestTrailers());
  }

  if (end_stream) {
    disarmRequestTimeout();
  }
  maybeEndDecode(terminal_filter_decoded_end_stream);
}

RequestTrailerMap& FilterManager::addDecodedTrailers() {
  // Trailers can only be added during the last data frame (i.e. end_stream = true).
  ASSERT(state_.filter_call_state_ & FilterCallState::EndOfStream);

  filter_manager_callbacks_.setRequestTrailers(RequestTrailerMapImpl::create());
  return *filter_manager_callbacks_.requestTrailers();
}

void FilterManager::addDecodedData(ActiveStreamDecoderFilter& filter, Buffer::Instance& data,
                                   bool streaming) {
  PerFilterBufferTracker::ActiveFilterScope buffer_scope(request_buffer_tracker_, filter);
  if (state_.filter_call_state_ == 0 ||
      (state_.filter_call_state_ & FilterCallState::DecodeHeaders) ||
      (state_.filter_call_state_ & FilterCallState::DecodeData) ||
      ((state_.filter_call_state_ & FilterCallState::DecodeTrailers) && !filter.canIterate())) {
    // Make sure if this triggers watermarks, the correct action is taken.
    state_.decoder_filters_streaming_ = streaming;
    // Record that a filter drained data into the buffer during its own decodeData() callback so
    // commonHandleAfterDataCallback() can forward it if the current frame was emptied. See #46841.
    if (state_.filter_call_state_ & FilterCallState::DecodeData) {
      state_.filter_added_data_in_data_callback_ = true;
    }
    // If no call is happening or we are in the decode headers/data callback, buffer the data.
    // Inline processing happens in the decodeHeaders() callback if necessary.
    filter.commonHandleBufferData(data);
  } else if (state_.filter_call_state_ & FilterCallState::DecodeTrailers) {
    // In this case we need to inline dispatch the data to further filters. If those filters
    // choose to buffer/stop iteration that's fine.
    decodeData(&filter, data, false, FilterIterationStartState::AlwaysStartFromNext);
  } else {
    IS_ENVOY_BUG("Invalid request data");
    sendLocalReply(Http::Code::BadGateway, "Filter error", nullptr, std::nullopt,
                   StreamInfo::ResponseCodeDetails::get().FilterAddedInvalidRequestData);
  }
}

MetadataMapVector& FilterManager::addDecodedMetadata() { return *getRequestMetadataMapVector(); }

void FilterManager::decodeTrailers(ActiveStreamDecoderFilter* filter, RequestTrailerMap& trailers,
                                   FilterIterationStartState filter_iteration_start_state) {
  // If a response is complete or a reset has been sent, filters do not care about further body
  // data. Just drop it.
  if (stopDecoderFilterChain()) {
    return;
  }

  // Filter iteration may start at the current filter.
  StreamDecoderFilters::Iterator entry = commonDecodePrefix(filter, filter_iteration_start_state);
  bool terminal_filter_reached = false;
  ASSERT(!state_.decoder_filter_chain_complete_ || entry == decoder_filters_.end());

  for (; entry != decoder_filters_.end(); entry++) {
    ENVOY_EXECUTION_SCOPE(trackedStream(), &(*entry)->filter_context_);
    // Trailers carry the end-of-stream marker: it reaches this filter's position whether the
    // trailers are delivered to it below or parked here because it has stopped. Every current
    // read of the marker also requires no trailers, so this is not read today; it is kept so a
    // future reader that does not (e.g. a stream recreation check) sees the marker.
    (*entry)->observed_end_stream_ = true;
    request_trailers_state_ = {entry->get(), false};
    // If the filter pointed by entry has stopped for all frame type, return now.
    if ((*entry)->stoppedAll()) {
      return;
    }
    ASSERT(!(state_.filter_call_state_ & FilterCallState::DecodeTrailers));
    state_.filter_call_state_ |= FilterCallState::DecodeTrailers;
    FilterTrailersStatus status = (*entry)->handle_->decodeTrailers(trailers);
    state_.filter_call_state_ &= ~FilterCallState::DecodeTrailers;
    request_trailers_state_.processed_ = true;
    (*entry)->end_stream_ = true;
    if (!state_.destroyed_) {
      ASSERT(!(state_.filter_call_state_ & FilterCallState::DecodeComplete));
      state_.filter_call_state_ |= FilterCallState::DecodeComplete;
      (*entry)->handle_->decodeComplete();
      state_.filter_call_state_ &= ~FilterCallState::DecodeComplete;
    }
    ENVOY_STREAM_LOG(trace, "decode trailers called: filter={} status={}", *this,
                     (*entry)->filter_context_.config_name, static_cast<uint64_t>(status));
    if (state_.decoder_filter_chain_aborted_) {
      status = FilterTrailersStatus::StopIteration;
      ENVOY_STREAM_LOG(trace,
                       "decodeTrailers filter iteration aborted due to local reply: filter={}",
                       *this, (*entry)->filter_context_.config_name);
      (*entry)->commonHandleAfterTrailersCallback(status);
      finishAbortedDecode(/*end_stream=*/true);
      return;
    }

    processNewlyAddedMetadata();
    // Check if the last filter has processed trailers
    terminal_filter_reached = std::next(entry) == decoder_filters_.end();

    if (!(*entry)->commonHandleAfterTrailersCallback(status) && !terminal_filter_reached) {
      return;
    }
  }
  // The trailers have left the chain.
  request_trailers_state_ = {};
  disarmRequestTimeout();
  maybeEndDecode(terminal_filter_reached);
}

void FilterManager::forwardRequestTrailers() {
  ASSERT(forward_held_trailers_);
  ActiveStreamDecoderFilter* holder = request_trailers_state_.filter_;
  // Trailers being delivered to a filter are forwarded by that delivery, not by data the filter
  // adds from its trailers callback. Nothing is forwarded once the terminal filter has seen the end
  // of stream, a local reply aborted the chain or the filters were destroyed, e.g. by a 413 that
  // ended the stream.
  if (holder == nullptr ||
      (state_.filter_call_state_ &
       (FilterCallState::DecodeTrailers | FilterCallState::DecodeComplete)) ||
      !filter_manager_callbacks_.requestTrailers().has_value() || stopDecoderFilterChain() ||
      state_.decoder_filter_chain_complete_ || state_.destroyed_) {
    return;
  }
  if (!request_trailers_state_.processed_) {
    // Parked at a filter that stopped all iteration and has not seen them yet. If it is still
    // stopped, this parks them there again.
    decodeTrailers(holder, *filter_manager_callbacks_.requestTrailers(),
                   FilterIterationStartState::AlwaysStartFromCurrent);
  } else if (holder->canIterate()) {
    decodeTrailers(holder, *filter_manager_callbacks_.requestTrailers(),
                   FilterIterationStartState::AlwaysStartFromNext);
  }
}

void FilterManager::decodeMetadata(ActiveStreamDecoderFilter* filter, MetadataMap& metadata_map) {
  ScopeTrackerScopeState scope(&*this, dispatcher_);
  filter_manager_callbacks_.resetIdleTimer();

  // If the stream has been reset, do not process any more frames.
  if (stopDecoderFilterChain()) {
    return;
  }

  // Filter iteration may start at the current filter.
  StreamDecoderFilters::Iterator entry =
      commonDecodePrefix(filter, FilterIterationStartState::CanStartFromCurrent);

  ASSERT(!(state_.filter_call_state_ & FilterCallState::DecodeMetadata));

  for (; entry != decoder_filters_.end(); entry++) {
    ENVOY_EXECUTION_SCOPE(trackedStream(), &(*entry)->filter_context_);
    // If the filter pointed by entry has stopped for all frame type, stores metadata and returns.
    // If the filter pointed by entry hasn't returned from decodeHeaders, stores newly added
    // metadata in case decodeHeaders returns StopAllIteration. The latter can happen when headers
    // callbacks generate new metadata.
    if (!(*entry)->processed_headers_ || (*entry)->stoppedAll()) {
      Http::MetadataMapPtr metadata_map_ptr = std::make_unique<Http::MetadataMap>(metadata_map);
      (*entry)->getSavedRequestMetadata()->emplace_back(std::move(metadata_map_ptr));
      return;
    }
    state_.filter_call_state_ |= FilterCallState::DecodeMetadata;
    FilterMetadataStatus status = (*entry)->handle_->decodeMetadata(metadata_map);
    state_.filter_call_state_ &= ~FilterCallState::DecodeMetadata;

    ENVOY_STREAM_LOG(trace, "decode metadata called: filter={} status={}, metadata: {}", *this,
                     (*entry)->filter_context_.config_name, static_cast<uint64_t>(status),
                     metadata_map);
    if (state_.decoder_filter_chain_aborted_) {
      // If the decoder filter chain has been aborted, then either:
      // 1. This filter has sent a local reply or GoAway from decode metadata.
      // 2. This filter is the terminal http filter, and an upstream HTTP filter has sent a local
      // reply.
      ASSERT((status == FilterMetadataStatus::StopIterationForLocalReply) ||
             (std::next(entry) == decoder_filters_.end()));
      executeLocalReplyIfPrepared();
      ENVOY_STREAM_LOG(trace,
                       "decodeMetadata filter iteration aborted due to local reply: filter={}",
                       *this, (*entry)->filter_context_.config_name);
      return;
    }

    // Add the processed metadata to the next entry.
    if (status == FilterMetadataStatus::ContinueAll && !(*entry)->canIterate()) {
      if (std::next(entry) != decoder_filters_.end()) {
        (*std::next(entry))
            ->getSavedRequestMetadata()
            ->emplace_back(std::make_unique<MetadataMap>(metadata_map));
      }
      (*entry)->commonContinue();
      return;
    }
  }
}

void FilterManager::disarmRequestTimeout() { filter_manager_callbacks_.disarmRequestTimeout(); }

StreamEncoderFilters::Iterator
FilterManager::commonEncodePrefix(ActiveStreamEncoderFilter* filter, bool end_stream,
                                  FilterIterationStartState filter_iteration_start_state) {
  // Only do base state setting on the initial call. Subsequent calls for filtering do not touch
  // the base state.
  ENVOY_STREAM_LOG(trace, "commonEncodePrefix end_stream: {}, isHalfCloseEnabled: {}", *this,
                   end_stream, filter_manager_callbacks_.isHalfCloseEnabled());
  if (filter == nullptr) {
    if (end_stream) {
      ASSERT(!state_.observed_encode_end_stream_);
      state_.observed_encode_end_stream_ = true;

      // When half close semantics are disabled, receiving end stream from the upstream causes
      // decoder filter to stop, as neither filters nor upstream is interested in downstream data.
      // half close is enabled in case tcp proxying is done with http1 encoder. In this case, we
      // should not stop decoder filter chain when end_stream is true, as it will cause any data
      // sent in the upstream direction to be
      // dropped.
      if (!filter_manager_callbacks_.isHalfCloseEnabled()) {
        state_.decoder_filter_chain_aborted_ = true;
      }
    }
    return encoder_filters_.begin();
  }

  if (filter_iteration_start_state == FilterIterationStartState::AlwaysStartFromCurrent ||
      (filter_iteration_start_state == FilterIterationStartState::CanStartFromCurrent &&
       (*(filter->entry()))->iterate_from_current_filter_)) {
    // The filter iteration has been stopped for all frame types, and now the iteration continues.
    // The current filter's encoding callback has not be called. Call it now.
    return filter->entry();
  }
  return std::next(filter->entry());
}

StreamDecoderFilters::Iterator
FilterManager::commonDecodePrefix(ActiveStreamDecoderFilter* filter,
                                  FilterIterationStartState filter_iteration_start_state) {
  if (!filter) {
    return decoder_filters_.begin();
  }
  if (filter_iteration_start_state == FilterIterationStartState::AlwaysStartFromCurrent ||
      (filter_iteration_start_state == FilterIterationStartState::CanStartFromCurrent &&
       (*(filter->entry()))->iterate_from_current_filter_)) {
    // The filter iteration has been stopped for all frame types, and now the iteration continues.
    // The current filter's callback function has not been called. Call it now.
    return filter->entry();
  }
  return std::next(filter->entry());
}

void FilterManager::rewriteLocalReply(ResponseHeaderMap& response_headers, Code& code,
                                      std::string& /*body*/, absl::string_view& /*content_type*/) {
  response_headers.setStatus(enumToInt(code));
}

void FilterManager::onLocalReply(StreamFilterBase::LocalReplyData& data) {
  state_.under_on_local_reply_ = true;
  filter_manager_callbacks_.onLocalReply(data.code_);

  for (auto entry : filters_) {
    if (entry->onLocalReply(data) == LocalErrorStatus::ContinueAndResetStream) {
      data.reset_imminent_ = true;
    }
  }
  state_.under_on_local_reply_ = false;
}

void FilterManager::sendLocalReply(
    Code code, absl::string_view body,
    const std::function<void(ResponseHeaderMap& headers)>& modify_headers,
    const std::optional<Grpc::Status::GrpcStatus> grpc_status, absl::string_view details) {
  ASSERT(!state_.under_on_local_reply_);
  const bool is_head_request = state_.is_head_request_;
  const bool is_grpc_request = state_.is_grpc_request_;

  // Stop filter chain iteration if local reply was sent while filter decoding or encoding callbacks
  // are running.
  if ((state_.filter_call_state_ & FilterCallState::IsDecodingMask) ||
      state_.defer_local_reply_depth_ > 0) {
    state_.decoder_filter_chain_aborted_ = true;
  }
  if (state_.filter_call_state_ & FilterCallState::IsEncodingMask) {
    state_.encoder_filter_chain_aborted_ = true;
  }
  // When independent half-close is enabled local reply always stops decoder filter chain.
  if (filter_manager_callbacks_.isHalfCloseEnabled()) {
    state_.decoder_filter_chain_aborted_ = true;
  }

  // We ignore this call if the stream was destroyed or reset. We also ignore duplicate calls when
  // a local reply is already prepared.
  if (streamDestroyedOrReset() || prepared_local_reply_ != nullptr) {
    return;
  }

  // The details may alias the stored response code details, which are replaced below.
  const std::string details_copy(details);

  onBeforeLocalReply();

  localReplyStreamInfo().setResponseCodeDetails(details_copy);
  StreamFilterBase::LocalReplyData data{code, grpc_status, details_copy, false, body};
  onLocalReply(data);
  if (data.reset_imminent_) {
    ENVOY_STREAM_LOG(debug, "Resetting stream due to {}. onLocalReply requested reset.", *this,
                     details_copy);
    resetStream(Http::StreamResetReason::LocalReset, "");
    return;
  }

  if (!state_.non_100_response_headers_encoded_ && !state_.encoder_filter_chain_aborted_ &&
      !filter_manager_callbacks_.responseHeaders().has_value() &&
      (!filter_manager_callbacks_.informationalHeaders().has_value() ||
       !(state_.filter_call_state_ & FilterCallState::IsEncodingMask))) {
    // If the response has not started at all, or if the only response so far is an informational
    // 1xx that has already been fully processed, send the response through the filter chain.

    if (auto cb = filter_manager_callbacks_.downstreamCallbacks(); cb.has_value()) {
      // The initial route maybe never be set or the cached route maybe cleared by the filters.
      // This will force route refreshment if there is not a cached route to avoid potential
      // route refreshment in the response filter chain.
      cb->route(nullptr);
    }
    // We only prepare a local reply to execute later if we're actively invoking filters to avoid
    // re-entrant in filters.
    //
    // For reverse connections (where upstream initiates the connection to downstream), we need to
    // send local replies immediately rather than queuing them. This ensures proper handling of the
    // reversed connection flow and prevents potential issues with connection state and filter chain
    // processing.
    if (state_.defer_local_reply_depth_ > 0 ||
        (!Runtime::runtimeFeatureEnabled(
             "envoy.reloadable_features.reverse_conn_force_local_reply") &&
         (state_.filter_call_state_ & FilterCallState::IsDecodingMask))) {
      prepareLocalReplyViaFilterChain(is_grpc_request, code, body, modify_headers, is_head_request,
                                      grpc_status, details_copy);
    } else {
      sendLocalReplyViaFilterChain(is_grpc_request, code, body, modify_headers, is_head_request,
                                   grpc_status, details_copy);
    }
  } else if (!state_.non_100_response_headers_encoded_) {
    ENVOY_STREAM_LOG(debug, "Sending local reply with details {} directly to the encoder", *this,
                     details_copy);
    // In this case, at least the header and possibly the body has started
    // processing through the filter chain, but no non-informational headers
    // have been sent downstream. To ensure that filters don't get their
    // state machine screwed up, bypass the filter chain and send the local
    // reply directly to the codec.
    //
    sendDirectLocalReply(code, body, modify_headers, is_head_request, grpc_status);
  } else {
    // If we land in this branch, response headers have already been sent to the client.
    // All we can do at this point is reset the stream.
    ENVOY_STREAM_LOG(debug, "Resetting stream due to {}. Prior headers have already been sent",
                     *this, details_copy);
    // TODO(snowp): This means we increment the tx_reset stat which we weren't doing previously.
    // Intended?
    resetStream(Http::StreamResetReason::LocalReset, "");
  }
}

void FilterManager::prepareLocalReplyViaFilterChain(
    bool is_grpc_request, Code code, absl::string_view body,
    const std::function<void(ResponseHeaderMap& headers)>& modify_headers, bool is_head_request,
    const std::optional<Grpc::Status::GrpcStatus> grpc_status, absl::string_view details) {
  ENVOY_STREAM_LOG(debug, "Preparing local reply with details {}", *this, details);
  ASSERT(!filter_manager_callbacks_.responseHeaders().has_value());
  ASSERT(prepared_local_reply_ == nullptr);

  prepared_local_reply_ = Utility::prepareLocalReply(
      Utility::EncodeFunctions{
          [this, modify_headers](ResponseHeaderMap& headers) -> void {
            finalizeLocalReplyHeaders(headers);
            if (modify_headers) {
              modify_headers(headers);
            }
          },
          [this](ResponseHeaderMap& response_headers, Code& code, std::string& body,
                 absl::string_view& content_type) -> void {
            rewriteLocalReply(response_headers, code, body, content_type);
          },
          [this](ResponseHeaderMapPtr&& headers, bool end_stream) -> void {
            filter_manager_callbacks_.setResponseHeaders(std::move(headers));
            encodeHeaders(nullptr, filter_manager_callbacks_.responseHeaders().ref(), end_stream);
          },
          [this](Buffer::Instance& data, bool end_stream) -> void {
            encodeData(nullptr, data, end_stream,
                       FilterManager::FilterIterationStartState::CanStartFromCurrent);
          }},
      Utility::LocalReplyData{is_grpc_request, code, body, grpc_status, is_head_request});
}

void FilterManager::executeLocalReplyIfPrepared() {
  if (!prepared_local_reply_ || streamDestroyedOrReset()) {
    prepared_local_reply_.reset();
    return;
  }
  if (state_.defer_local_reply_depth_ > 0) {
    return;
  }

  ENVOY_STREAM_LOG(debug, "Executing sending local reply.", *this);
  Utility::encodeLocalReply(
      [this]() -> bool {
        return streamDestroyedOrReset() || state_.encoder_filter_chain_aborted_ ||
               state_.encoder_filter_chain_complete_;
      },
      std::move(prepared_local_reply_));
}

FilterManager::CreateChainResult DownstreamFilterManager::createDownstreamFilterChain() {
  return createFilterChain(filter_chain_factory_);
}

void DownstreamFilterManager::finalizeLocalReplyHeaders(ResponseHeaderMap& headers) {
  finalizeHeaders(filter_manager_callbacks_, streamInfo(), headers);
}

void DownstreamFilterManager::rewriteLocalReply(ResponseHeaderMap& response_headers, Code& code,
                                                std::string& body,
                                                absl::string_view& content_type) {
  local_reply_.rewrite(filter_manager_callbacks_.requestHeaders().ptr(), response_headers,
                       streamInfo(), code, body, content_type);
}

void FilterManager::sendLocalReplyViaFilterChain(
    bool is_grpc_request, Code code, absl::string_view body,
    const std::function<void(ResponseHeaderMap& headers)>& modify_headers, bool is_head_request,
    const std::optional<Grpc::Status::GrpcStatus> grpc_status, absl::string_view details) {
  ENVOY_STREAM_LOG(debug, "Sending local reply with details {}", *this, details);
  ASSERT(!filter_manager_callbacks_.responseHeaders().has_value());

  Utility::sendLocalReply(
      [this]() -> bool {
        return streamDestroyedOrReset() || state_.encoder_filter_chain_aborted_ ||
               state_.encoder_filter_chain_complete_;
      },
      Utility::EncodeFunctions{
          [this, modify_headers](ResponseHeaderMap& headers) -> void {
            finalizeLocalReplyHeaders(headers);
            if (modify_headers) {
              modify_headers(headers);
            }
          },
          [this](ResponseHeaderMap& response_headers, Code& code, std::string& body,
                 absl::string_view& content_type) -> void {
            rewriteLocalReply(response_headers, code, body, content_type);
          },
          [this](ResponseHeaderMapPtr&& headers, bool end_stream) -> void {
            filter_manager_callbacks_.setResponseHeaders(std::move(headers));
            encodeHeaders(nullptr, filter_manager_callbacks_.responseHeaders().ref(), end_stream);
          },
          [this](Buffer::Instance& data, bool end_stream) -> void {
            encodeData(nullptr, data, end_stream,
                       FilterManager::FilterIterationStartState::CanStartFromCurrent);
          }},
      Utility::LocalReplyData{is_grpc_request, code, body, grpc_status, is_head_request});
}

void FilterManager::sendDirectLocalReply(
    Code code, absl::string_view body,
    const std::function<void(ResponseHeaderMap&)>& modify_headers, bool is_head_request,
    const std::optional<Grpc::Status::GrpcStatus> grpc_status) {
  // Make sure we won't end up with nested watermark calls from the body buffer.
  state_.encoder_filters_streaming_ = true;
  state_.encoder_filter_chain_aborted_ = true;
  const bool flush_saved_response_metadata = Runtime::runtimeFeatureEnabled(
      "envoy.reloadable_features.direct_local_reply_flush_saved_response_metadata");
  const auto encode_saved_metadata_and_end_stream = [this]() -> void {
    encodeSavedResponseMetadataToCodec();
    if (streamDestroyedOrReset()) {
      return;
    }
    Buffer::OwnedImpl empty_data;
    filter_manager_callbacks_.encodeData(empty_data, true);
    if (streamDestroyedOrReset()) {
      return;
    }
    maybeEndEncode(true);
  };
  Http::Utility::sendLocalReply(
      [this]() -> bool { return streamDestroyedOrReset(); },
      Utility::EncodeFunctions{
          [this, modify_headers](ResponseHeaderMap& headers) -> void {
            finalizeLocalReplyHeaders(headers);
            if (modify_headers) {
              modify_headers(headers);
            }
          },
          [&](ResponseHeaderMap& response_headers, Code& code, std::string& body,
              absl::string_view& content_type) -> void {
            rewriteLocalReply(response_headers, code, body, content_type);
          },
          [&](ResponseHeaderMapPtr&& response_headers, bool end_stream) -> void {
            // Move the response headers into the FilterManager to make sure they're visible to
            // access logs.
            filter_manager_callbacks_.setResponseHeaders(std::move(response_headers));

            const bool end_stream_after_metadata =
                flush_saved_response_metadata && end_stream && hasSavedResponseMetadata();
            state_.non_100_response_headers_encoded_ = true;
            filter_manager_callbacks_.encodeHeaders(*filter_manager_callbacks_.responseHeaders(),
                                                    end_stream && !end_stream_after_metadata);
            if (streamDestroyedOrReset()) {
              return;
            }
            if (end_stream_after_metadata) {
              encode_saved_metadata_and_end_stream();
            } else {
              maybeEndEncode(end_stream);
            }
          },
          [&](Buffer::Instance& data, bool end_stream) -> void {
            const bool end_stream_after_metadata =
                flush_saved_response_metadata && end_stream && hasSavedResponseMetadata();
            filter_manager_callbacks_.encodeData(data, end_stream && !end_stream_after_metadata);
            if (streamDestroyedOrReset()) {
              return;
            }
            if (end_stream_after_metadata) {
              encode_saved_metadata_and_end_stream();
            } else {
              maybeEndEncode(end_stream);
            }
          }},
      Utility::LocalReplyData{state_.is_grpc_request_, code, body, grpc_status, is_head_request});
}

void FilterManager::encode1xxHeaders(ActiveStreamEncoderFilter* filter,
                                     ResponseHeaderMap& headers) {
  filter_manager_callbacks_.resetIdleTimer();
  ASSERT(proxy_100_continue_);
  // The caller must guarantee that encode1xxHeaders() is invoked at most once.
  ASSERT(!state_.has_1xx_headers_ || filter != nullptr);
  // Make sure commonContinue continues encode1xxHeaders.
  state_.has_1xx_headers_ = true;

  // Similar to the block in encodeHeaders, run encode1xxHeaders on each
  // filter. This is simpler than that case because 100 continue implies no
  // end-stream, and because there are normal headers coming there's no need for
  // complex continuation logic.
  // 100-continue filter iteration should always start with the next filter if available.
  StreamEncoderFilters::Iterator entry =
      commonEncodePrefix(filter, false, FilterIterationStartState::AlwaysStartFromNext);
  for (; entry != encoder_filters_.end(); entry++) {
    ENVOY_EXECUTION_SCOPE(trackedStream(), &(*entry)->filter_context_);
    ASSERT(!(state_.filter_call_state_ & FilterCallState::Encode1xxHeaders));
    state_.filter_call_state_ |= FilterCallState::Encode1xxHeaders;
    const Filter1xxHeadersStatus status = (*entry)->handle_->encode1xxHeaders(headers);
    state_.filter_call_state_ &= ~FilterCallState::Encode1xxHeaders;

    ENVOY_STREAM_LOG(trace, "encode 1xx continue headers called: filter={} status={}", *this,
                     (*entry)->filter_context_.config_name, static_cast<uint64_t>(status));
    if (state_.encoder_filter_chain_aborted_) {
      ENVOY_STREAM_LOG(trace,
                       "encode1xxHeaders filter iteration aborted due to local reply: filter={}",
                       *this, (*entry)->filter_context_.config_name);
      return;
    }

    if (!(*entry)->commonHandleAfter1xxHeadersCallback(status)) {
      return;
    }
  }

  if (!streamDestroyedOrReset()) {
    filter_manager_callbacks_.encode1xxHeaders(headers);
  }
}

void FilterManager::maybeContinueEncoding(StreamEncoderFilters::Iterator continue_data_entry) {
  if (continue_data_entry != encoder_filters_.end()) {
    // We use the continueEncoding() code since it will correctly handle not calling
    // encodeHeaders() again. Fake setting StopSingleIteration since the continueEncoding() code
    // expects it.
    ASSERT((*continue_data_entry)->bufferedData() != nullptr);
    (*continue_data_entry)->iteration_state_ =
        ActiveStreamFilterBase::IterationState::StopSingleIteration;
    (*continue_data_entry)->continueEncoding();
  }
}

void FilterManager::encodeHeaders(ActiveStreamEncoderFilter* filter, ResponseHeaderMap& headers,
                                  bool end_stream) {
  // See encodeHeaders() comments in envoy/http/filter.h for why the 1xx precondition holds.
  ASSERT(!CodeUtility::is1xx(Utility::getResponseStatus(headers)) ||
         Utility::getResponseStatus(headers) == enumToInt(Http::Code::SwitchingProtocols));
  filter_manager_callbacks_.resetIdleTimer();
  disarmRequestTimeout();

  // Headers filter iteration should always start with the next filter if available.
  StreamEncoderFilters::Iterator entry =
      commonEncodePrefix(filter, end_stream, FilterIterationStartState::AlwaysStartFromNext);
  StreamEncoderFilters::Iterator continue_data_entry = encoder_filters_.end();
  // See decodeHeaders().
  const StreamEncoderFilters::Iterator resumed_entry =
      (filter != nullptr && !end_stream) ? filter->entry() : encoder_filters_.end();

  for (; entry != encoder_filters_.end(); entry++) {
    ENVOY_EXECUTION_SCOPE(trackedStream(), &(*entry)->filter_context_);
    ASSERT(!(state_.filter_call_state_ & FilterCallState::EncodeHeaders));
    state_.filter_call_state_ |= FilterCallState::EncodeHeaders;
    (*entry)->end_stream_ = (end_stream && continue_data_entry == encoder_filters_.end());
    // |= as the marker latches: a later non-terminal delivery must not retract it.
    (*entry)->observed_end_stream_ |= (*entry)->end_stream_;
    if ((*entry)->end_stream_) {
      state_.filter_call_state_ |= FilterCallState::EndOfStream;
    }
    FilterHeadersStatus status = (*entry)->handle_->encodeHeaders(headers, (*entry)->end_stream_);
    if (state_.encoder_filter_chain_aborted_) {
      ENVOY_STREAM_LOG(trace,
                       "encodeHeaders filter iteration aborted due to local reply: filter={}",
                       *this, (*entry)->filter_context_.config_name);
      status = FilterHeadersStatus::StopIteration;
    }

    ASSERT(!(status == FilterHeadersStatus::ContinueAndDontEndStream && !(*entry)->end_stream_),
           "Filters should not return FilterHeadersStatus::ContinueAndDontEndStream from "
           "encodeHeaders when end_stream is already false");

    state_.filter_call_state_ &= ~FilterCallState::EncodeHeaders;
    if ((*entry)->end_stream_) {
      state_.filter_call_state_ &= ~FilterCallState::EndOfStream;
    }
    ENVOY_STREAM_LOG(trace, "encode headers called: filter={} status={}", *this,
                     (*entry)->filter_context_.config_name, static_cast<uint64_t>(status));

    (*entry)->processed_headers_ = true;

    const auto continue_iteration = (*entry)->commonHandleAfterHeadersCallback(status, end_stream);
    if (per_filter_buffer_) {
      coalesceBodyAddedInHeaders(continue_data_entry != encoder_filters_.end() ? continue_data_entry
                                                                               : resumed_entry,
                                 entry, encoder_filters_.end());
    }

    // If this filter ended the stream, encodeComplete() should be called for it.
    if ((*entry)->end_stream_ && !state_.destroyed_) {
      ASSERT(!(state_.filter_call_state_ & FilterCallState::EncodeComplete));
      state_.filter_call_state_ |= FilterCallState::EncodeComplete;
      (*entry)->handle_->encodeComplete();
      state_.filter_call_state_ &= ~FilterCallState::EncodeComplete;
      if (state_.encoder_filter_chain_aborted_) {
        ENVOY_STREAM_LOG(trace,
                         "encodeComplete filter iteration aborted due to local reply: filter={}",
                         *this, (*entry)->filter_context_.config_name);
        return;
      }
    }

    if (!continue_iteration) {
      if (!(*entry)->end_stream_ && !state_.destroyed_) {
        maybeContinueEncoding(continue_data_entry);
      }
      return;
    }

    // Here we handle the case where we have a header only response, but a filter adds a body
    // to it. We need to not raise end_stream = true to further filters during inline iteration.
    if (end_stream && (*entry)->bufferedData() && continue_data_entry == encoder_filters_.end()) {
      continue_data_entry = entry;
    }
  }

  // Check if the filter chain above did not remove critical headers or set malformed header values.
  // We could do this at the codec in order to prevent other places than the filter chain from
  // removing critical headers, but it will come with the implementation complexity.
  // See the previous attempt (#15658) for detail, and for now we choose to protect only against
  // filter chains.
  const auto status = HeaderUtility::checkRequiredResponseHeaders(headers);
  if (!status.ok()) {
    // If the check failed, then we reply with BadGateway, and stop the further processing.
    sendLocalReply(
        Http::Code::BadGateway, status.message(), nullptr, std::nullopt,
        absl::StrCat(StreamInfo::ResponseCodeDetails::get().FilterRemovedRequiredResponseHeaders,
                     "{", StringUtil::replaceAllEmptySpace(status.message()), "}"));
    return;
  }

  const bool modified_end_stream = (end_stream && continue_data_entry == encoder_filters_.end());
  state_.non_100_response_headers_encoded_ = true;
  filter_manager_callbacks_.encodeHeaders(headers, modified_end_stream);
  if (streamDestroyedOrReset()) {
    return;
  }
  maybeEndEncode(modified_end_stream);

  if (!modified_end_stream && !state_.destroyed_) {
    maybeContinueEncoding(continue_data_entry);
  }
}

void FilterManager::encodeMetadata(ActiveStreamEncoderFilter* filter,
                                   MetadataMapPtr&& metadata_map_ptr) {
  filter_manager_callbacks_.resetIdleTimer();

  StreamEncoderFilters::Iterator entry =
      commonEncodePrefix(filter, false, FilterIterationStartState::CanStartFromCurrent);

  for (; entry != encoder_filters_.end(); entry++) {
    ENVOY_EXECUTION_SCOPE(trackedStream(), &(*entry)->filter_context_);
    // If the filter pointed by entry has stopped for all frame type, stores metadata and returns.
    // If the filter pointed by entry hasn't returned from encodeHeaders, stores newly added
    // metadata in case encodeHeaders returns StopAllIteration. The latter can happen when headers
    // callbacks generate new metadata.
    if (!(*entry)->processed_headers_ || (*entry)->stoppedAll()) {
      (*entry)->getSavedResponseMetadata()->emplace_back(std::move(metadata_map_ptr));
      return;
    }

    state_.filter_call_state_ |= FilterCallState::EncodeMetadata;

    FilterMetadataStatus status = (*entry)->handle_->encodeMetadata(*metadata_map_ptr);

    state_.filter_call_state_ &= ~FilterCallState::EncodeMetadata;

    ENVOY_STREAM_LOG(trace, "encode metadata called: filter={} status={} metadata={}", *this,
                     (*entry)->filter_context_.config_name, static_cast<uint64_t>(status),
                     *metadata_map_ptr);

    if (status == FilterMetadataStatus::StopIterationForLocalReply) {
      // In case of a local reply, we do not continue encoding metadata. Metadata is not sent on to
      // the client.
      return;
    }

    if (status == FilterMetadataStatus::ContinueAll && !(*entry)->canIterate()) {
      if (std::next(entry) != encoder_filters_.end()) {
        (*std::next(entry))->getSavedResponseMetadata()->emplace_back(std::move(metadata_map_ptr));
      } else {
        filter_manager_callbacks_.encodeMetadata(std::move(metadata_map_ptr));
      }
      (*entry)->commonContinue();
      return;
    }
  }
  // TODO(soya3129): update stats with metadata.

  // Now encode metadata via the codec.
  if (!metadata_map_ptr->empty()) {
    filter_manager_callbacks_.encodeMetadata(std::move(metadata_map_ptr));
  }
}

bool FilterManager::hasSavedResponseMetadata() const {
  for (const auto& entry : encoder_filters_.entries_) {
    if (entry->saved_response_metadata_ == nullptr) {
      continue;
    }
    for (const auto& metadata_map : *entry->saved_response_metadata_) {
      if (metadata_map != nullptr && !metadata_map->empty()) {
        return true;
      }
    }
  }
  return false;
}

void FilterManager::encodeSavedResponseMetadataToCodec() {
  // A direct local reply skips the remaining encoder filters, so saved metadata must also bypass
  // filter iteration and be flushed straight to the codec before the stream is ended.
  for (auto& entry : encoder_filters_.entries_) {
    if (entry->saved_response_metadata_ == nullptr) {
      continue;
    }
    for (auto& metadata_map : *entry->saved_response_metadata_) {
      if (metadata_map != nullptr && !metadata_map->empty()) {
        filter_manager_callbacks_.encodeMetadata(std::move(metadata_map));
        if (streamDestroyedOrReset()) {
          return;
        }
      }
    }
    entry->saved_response_metadata_->clear();
  }
}

ResponseTrailerMap& FilterManager::addEncodedTrailers() {
  // Trailers can only be added during the last data frame (i.e. end_stream = true).
  ASSERT(state_.filter_call_state_ & FilterCallState::EndOfStream);

  // Trailers can only be added once.
  ASSERT(!filter_manager_callbacks_.responseTrailers());

  filter_manager_callbacks_.setResponseTrailers(ResponseTrailerMapImpl::create());
  return *filter_manager_callbacks_.responseTrailers();
}

void FilterManager::addEncodedData(ActiveStreamEncoderFilter& filter, Buffer::Instance& data,
                                   bool streaming) {
  PerFilterBufferTracker::ActiveFilterScope buffer_scope(response_buffer_tracker_, filter);
  if (state_.filter_call_state_ == 0 ||
      (state_.filter_call_state_ & FilterCallState::EncodeHeaders) ||
      (state_.filter_call_state_ & FilterCallState::EncodeData) ||
      ((state_.filter_call_state_ & FilterCallState::EncodeTrailers) && !filter.canIterate())) {
    // Make sure if this triggers watermarks, the correct action is taken.
    state_.encoder_filters_streaming_ = streaming;
    // Record that a filter drained data into the buffer during its own encodeData() callback so
    // commonHandleAfterDataCallback() can forward it if the current frame was emptied. See #46841.
    if (state_.filter_call_state_ & FilterCallState::EncodeData) {
      state_.filter_added_data_in_data_callback_ = true;
    }
    // If no call is happening or we are in the decode headers/data callback, buffer the data.
    // Inline processing happens in the decodeHeaders() callback if necessary.
    filter.commonHandleBufferData(data);
  } else if (state_.filter_call_state_ & FilterCallState::EncodeTrailers) {
    // In this case we need to inline dispatch the data to further filters. If those filters
    // choose to buffer/stop iteration that's fine.
    encodeData(&filter, data, false, FilterIterationStartState::AlwaysStartFromNext);
  } else {
    IS_ENVOY_BUG("Invalid response data");
    sendLocalReply(Http::Code::BadGateway, "Filter error", nullptr, std::nullopt,
                   StreamInfo::ResponseCodeDetails::get().FilterAddedInvalidResponseData);
  }
}

void FilterManager::encodeData(ActiveStreamEncoderFilter* filter, Buffer::Instance& data,
                               bool end_stream,
                               FilterIterationStartState filter_iteration_start_state) {
  filter_manager_callbacks_.resetIdleTimer();

  // Filter iteration may start at the current filter.
  StreamEncoderFilters::Iterator entry =
      commonEncodePrefix(filter, end_stream, filter_iteration_start_state);
  StreamEncoderFilters::Iterator trailers_added_entry = encoder_filters_.end();

  const bool trailers_exists_at_start = filter_manager_callbacks_.responseTrailers().has_value();
  for (; entry != encoder_filters_.end(); entry++) {
    ENVOY_EXECUTION_SCOPE(trackedStream(), &(*entry)->filter_context_);
    PerFilterBufferTracker::ActiveFilterScope buffer_scope(response_buffer_tracker_, **entry);
    // See the comment in decodeData().
    recordLatestDataFilter(entry, state_.latest_data_encoding_filter_, encoder_filters_);
    // If the filter pointed by entry has stopped for all frame type, return now.
    if (handleDataIfStopAll(**entry, data, state_.encoder_filters_streaming_, end_stream)) {
      return;
    }
    // If end_stream_ is marked for a filter, the data is not for this filter and filters after.
    // For details, please see the comment in the ActiveStream::decodeData() function.
    if ((*entry)->end_stream_) {
      return;
    }
    ASSERT(!(state_.filter_call_state_ & FilterCallState::EncodeData));

    // We check the response_trailers_ pointer here in case addEncodedTrailers
    // is called in encodeData during a previous filter invocation, at which point we communicate to
    // the current and future filters that the stream has not yet ended.
    state_.filter_call_state_ |= FilterCallState::EncodeData;
    if (end_stream) {
      state_.filter_call_state_ |= FilterCallState::EndOfStream;
    }

    state_.filter_added_data_in_data_callback_ = false;
    const bool data_nonempty_before_callback = data.length() > 0;
    (*entry)->end_stream_ = end_stream && !filter_manager_callbacks_.responseTrailers();
    // |= as the marker latches: when trailers are parked at this filter, its own buffered data
    // is replayed to it with end_stream false, and that delivery must not retract the marker.
    (*entry)->observed_end_stream_ |= (*entry)->end_stream_;
    FilterDataStatus status = (*entry)->handle_->encodeData(data, (*entry)->end_stream_);
    state_.filter_call_state_ &= ~FilterCallState::EncodeData;
    if (end_stream) {
      state_.filter_call_state_ &= ~FilterCallState::EndOfStream;
    }
    if ((*entry)->end_stream_ && !state_.destroyed_) {
      ASSERT(!(state_.filter_call_state_ & FilterCallState::EncodeComplete));
      state_.filter_call_state_ |= FilterCallState::EncodeComplete;
      (*entry)->handle_->encodeComplete();
      state_.filter_call_state_ &= ~FilterCallState::EncodeComplete;
    }
    if (state_.encoder_filter_chain_aborted_) {
      ENVOY_STREAM_LOG(trace, "encodeData filter iteration aborted due to local reply: filter={}",
                       *this, (*entry)->filter_context_.config_name);
      status = FilterDataStatus::StopIterationNoBuffer;
    }
    ENVOY_STREAM_LOG(trace, "encode data called: filter={} status={}", *this,
                     (*entry)->filter_context_.config_name, static_cast<uint64_t>(status));

    if (!trailers_exists_at_start && filter_manager_callbacks_.responseTrailers() &&
        trailers_added_entry == encoder_filters_.end()) {
      trailers_added_entry = entry;
    }

    if (!(*entry)->commonHandleAfterDataCallback(status, data, state_.encoder_filters_streaming_,
                                                 data_nonempty_before_callback)) {
      if (forward_held_trailers_) {
        // Trailers added by an earlier filter in this pass follow the data up to here.
        forwardResponseTrailers();
      }
      return;
    }
  }

  const bool modified_end_stream = end_stream && trailers_added_entry == encoder_filters_.end();
  filter_manager_callbacks_.encodeData(data, modified_end_stream);
  if (streamDestroyedOrReset()) {
    return;
  }
  maybeEndEncode(modified_end_stream);

  if (forward_held_trailers_) {
    // Trailers added in this pass follow the data from the filter holding them, if it iterates.
    forwardResponseTrailers();
  } else if (trailers_added_entry != encoder_filters_.end() && !state_.destroyed_) {
    // If trailers were adding during encodeData we need to trigger decodeTrailers in order
    // to allow filters to process the trailers.
    encodeTrailers(trailers_added_entry->get(), *filter_manager_callbacks_.responseTrailers());
  }
}

void FilterManager::encodeTrailers(ActiveStreamEncoderFilter* filter, ResponseTrailerMap& trailers,
                                   FilterIterationStartState filter_iteration_start_state) {
  filter_manager_callbacks_.resetIdleTimer();

  // Filter iteration may start at the current filter.
  StreamEncoderFilters::Iterator entry =
      commonEncodePrefix(filter, true, filter_iteration_start_state);
  for (; entry != encoder_filters_.end(); entry++) {
    ENVOY_EXECUTION_SCOPE(trackedStream(), &(*entry)->filter_context_);
    // Trailers carry the end-of-stream marker: it reaches this filter's position whether the
    // trailers are delivered to it below or parked here because it has stopped. Every current
    // read of the marker also requires no trailers, so this is not read today; it is kept so a
    // future reader that does not (e.g. a stream recreation check) sees the marker.
    (*entry)->observed_end_stream_ = true;
    response_trailers_state_ = {entry->get(), false};
    // If the filter pointed by entry has stopped for all frame type, return now.
    if ((*entry)->stoppedAll()) {
      return;
    }
    ASSERT(!(state_.filter_call_state_ & FilterCallState::EncodeTrailers));
    state_.filter_call_state_ |= FilterCallState::EncodeTrailers;
    FilterTrailersStatus status = (*entry)->handle_->encodeTrailers(trailers);
    state_.filter_call_state_ &= ~FilterCallState::EncodeTrailers;
    response_trailers_state_.processed_ = true;
    (*entry)->end_stream_ = true;
    if (!state_.destroyed_) {
      ASSERT(!(state_.filter_call_state_ & FilterCallState::EncodeComplete));
      state_.filter_call_state_ |= FilterCallState::EncodeComplete;
      (*entry)->handle_->encodeComplete();
      state_.filter_call_state_ &= ~FilterCallState::EncodeComplete;
    }
    ENVOY_STREAM_LOG(trace, "encode trailers called: filter={} status={}", *this,
                     (*entry)->filter_context_.config_name, static_cast<uint64_t>(status));
    if (state_.encoder_filter_chain_aborted_) {
      ENVOY_STREAM_LOG(trace,
                       "encodeTrailers filter iteration aborted due to local reply: filter={}",
                       *this, (*entry)->filter_context_.config_name);
      status = FilterTrailersStatus::StopIteration;
    }
    if (!(*entry)->commonHandleAfterTrailersCallback(status)) {
      return;
    }
  }

  // The trailers have left the chain.
  response_trailers_state_ = {};
  filter_manager_callbacks_.encodeTrailers(trailers);
  if (streamDestroyedOrReset()) {
    return;
  }
  maybeEndEncode(true);
}

void FilterManager::forwardResponseTrailers() {
  ASSERT(forward_held_trailers_);
  ActiveStreamEncoderFilter* holder = response_trailers_state_.filter_;
  // See forwardRequestTrailers(). encodeTrailers() does not check for an aborted chain or a
  // downstream reset itself, so check them here. A local reply raised outside a filter callback
  // (e.g. the 500 for a response over the buffer limit) does not abort the chain but completes
  // it, and may already have destroyed the filters.
  if (holder == nullptr ||
      (state_.filter_call_state_ &
       (FilterCallState::EncodeTrailers | FilterCallState::EncodeComplete)) ||
      !filter_manager_callbacks_.responseTrailers().has_value() || stopEncoderFilterChain() ||
      state_.encoder_filter_chain_complete_ || streamDestroyedOrReset()) {
    return;
  }
  if (!response_trailers_state_.processed_) {
    encodeTrailers(holder, *filter_manager_callbacks_.responseTrailers(),
                   FilterIterationStartState::AlwaysStartFromCurrent);
  } else if (holder->canIterate()) {
    encodeTrailers(holder, *filter_manager_callbacks_.responseTrailers(),
                   FilterIterationStartState::AlwaysStartFromNext);
  }
}

void FilterManager::maybeEndEncode(bool end_stream) {
  if (end_stream) {
    ASSERT(!state_.encoder_filter_chain_complete_);
    state_.encoder_filter_chain_complete_ = true;
    if (filter_manager_callbacks_.isHalfCloseEnabled()) {
      // If independent half close is enabled the stream is closed when both decoder and encoder
      // filter chains has completed or were aborted.
      checkAndCloseStreamIfFullyClosed();
    } else {
      // Otherwise encoding end_stream always closes the stream (and resets it if request was not
      // complete yet).
      filter_manager_callbacks_.endStream();
    }
  }
}

void FilterManager::maybeEndDecode(bool terminal_filter_decoded_end_stream) {
  if (terminal_filter_decoded_end_stream) {
    ASSERT(!state_.decoder_filter_chain_complete_);
    state_.decoder_filter_chain_complete_ = true;
    // If the decoder filter chain was aborted (i.e. due to local reply)
    // we rely on the encoding of end_stream to close the stream.
    if (filter_manager_callbacks_.isHalfCloseEnabled() && !stopDecoderFilterChain()) {
      checkAndCloseStreamIfFullyClosed();
    }
  }
}

void FilterManager::checkAndCloseStreamIfFullyClosed() {
  ASSERT(filter_manager_callbacks_.isHalfCloseEnabled());
  // When the independent half close is enabled the stream is always closed on error responses
  // from the server.
  if (filter_manager_callbacks_.responseHeaders().has_value()) {
    const uint64_t response_status =
        Http::Utility::getResponseStatus(filter_manager_callbacks_.responseHeaders().ref());
    const bool error_response =
        !(Http::CodeUtility::is2xx(response_status) || Http::CodeUtility::is1xx(response_status));
    // Abort the decoder filter if it has not yet been completed.
    if (error_response && !state_.decoder_filter_chain_complete_) {
      state_.decoder_filter_chain_aborted_ = true;
    }
  }

  // Handle the case where the end_stream was received from both downstream client and upstream
  // server but a decoder filter added either request body or trailers AND paused decoder filter
  // chain iteration. This case is currently handled the same way as if independent half-close is
  // disabled, i.e. proxying is stopped as soon as encoding has finished.
  // TODO(yanavlasov): to support this case the codec needs to notify HCM that it has closed its low
  // level stream
  //                   to avoid use-after-free when HCM cleans-up its ActiveStream
  // A decoder filter still injecting the request body means the request is not finished yet.
  const bool downstream_client_sent_end_stream =
      decoderObservedEndStream() && !decoderInjectionPending();
  const bool decoder_filter_chain_paused =
      !state_.decoder_filter_chain_complete_ && !state_.decoder_filter_chain_aborted_;
  if (state_.encoder_filter_chain_complete_ && downstream_client_sent_end_stream &&
      decoder_filter_chain_paused) {
    state_.decoder_filter_chain_aborted_ = true;
  }

  // If independent half close is enabled then close the stream when
  // 1. Both encoder and decoder filter chains has completed.
  // 2. Encoder filter chain has completed and decoder filter chain was aborted (i.e. local reply).
  // There is no need to check for aborted encoder filter chain as the filter will either be
  // completed or stream is reset.
  if (state_.encoder_filter_chain_complete_ &&
      (state_.decoder_filter_chain_complete_ || state_.decoder_filter_chain_aborted_)) {
    ENVOY_STREAM_LOG(trace, "closing stream", *this);
    filter_manager_callbacks_.endStream();
  }
}

bool FilterManager::processNewlyAddedMetadata() {
  if (request_metadata_map_vector_ == nullptr) {
    return false;
  }
  for (const auto& metadata_map : *getRequestMetadataMapVector()) {
    decodeMetadata(nullptr, *metadata_map);
  }
  getRequestMetadataMapVector()->clear();
  return true;
}

bool FilterManager::handleDataIfStopAll(ActiveStreamFilterBase& filter, Buffer::Instance& data,
                                        bool& filter_streaming, bool end_stream) {
  if (filter.stoppedAll()) {
    ASSERT(!filter.canIterate());
    filter_streaming =
        filter.iteration_state_ == ActiveStreamFilterBase::IterationState::StopAllWatermark;
    // The data (and the end-of-stream marker, if it carries one) parks at this filter's position
    // until iteration resumes here.
    filter.observed_end_stream_ |= end_stream;
    filter.commonHandleBufferData(data);
    return true;
  }
  return false;
}

void FilterManager::callHighWatermarkCallbacks() {
  ++downstream_high_watermark_count_;
  for (auto watermark_callbacks : watermark_callbacks_) {
    watermark_callbacks->onAboveWriteBufferHighWatermark();
  }
  for (auto watermark_callbacks : sidestream_watermark_callbacks_) {
    watermark_callbacks->onAboveWriteBufferHighWatermark();
  }
}

void FilterManager::callLowWatermarkCallbacks() {
  if (downstream_high_watermark_count_ == 0) {
    IS_ENVOY_BUG("HTTP filter manager low watermark callback without a preceding high watermark "
                 "callback");
    return;
  }
  --downstream_high_watermark_count_;
  for (auto watermark_callbacks : watermark_callbacks_) {
    watermark_callbacks->onBelowWriteBufferLowWatermark();
  }
  for (auto watermark_callbacks : sidestream_watermark_callbacks_) {
    watermark_callbacks->onBelowWriteBufferLowWatermark();
  }
}

void FilterManager::callEncoderFilterHighWatermarkCallbacks() {
  ++encoder_filter_high_watermark_count_;
  for (auto watermark_callbacks : watermark_callbacks_) {
    watermark_callbacks->onAboveWriteBufferHighWatermark();
  }
}

void FilterManager::callEncoderFilterLowWatermarkCallbacks() {
  if (encoder_filter_high_watermark_count_ == 0) {
    IS_ENVOY_BUG("HTTP filter manager encoder filter low watermark callback without a preceding "
                 "high watermark callback");
    return;
  }
  --encoder_filter_high_watermark_count_;
  for (auto watermark_callbacks : watermark_callbacks_) {
    watermark_callbacks->onBelowWriteBufferLowWatermark();
  }
}

void FilterManager::callUpstreamHighWatermarkCallbacks() {
  ++upstream_high_watermark_count_;
  for (auto watermark_callbacks : upstream_watermark_callbacks_) {
    watermark_callbacks->onAboveWriteBufferHighWatermark();
  }
}

void FilterManager::callUpstreamLowWatermarkCallbacks() {
  ASSERT(upstream_high_watermark_count_ > 0);
  --upstream_high_watermark_count_;
  for (auto watermark_callbacks : upstream_watermark_callbacks_) {
    watermark_callbacks->onBelowWriteBufferLowWatermark();
  }
}

void FilterManager::setBufferLimit(uint64_t new_limit) {
  ENVOY_STREAM_LOG(debug, "setting buffer limit to {}", *this, new_limit);
  buffer_limit_ = new_limit;
  if (buffered_request_data_) {
    buffered_request_data_->setWatermarks(buffer_limit_);
  }
  if (buffered_response_data_) {
    buffered_response_data_->setWatermarks(buffer_limit_);
  }
  if (!per_filter_buffer_) {
    return;
  }
  request_buffer_tracker_.setLimit(buffer_limit_);
  response_buffer_tracker_.setLimit(buffer_limit_);
}

Buffer::InstancePtr FilterManager::takeBufferedRequestData() {
  Buffer::InstancePtr data;
  if (buffered_request_data_ != nullptr && buffered_request_data_->length() > 0) {
    data = std::make_unique<Buffer::OwnedImpl>();
    data->move(*buffered_request_data_);
  }
  if (!per_filter_buffer_) {
    return data;
  }
  // Data buffered at a later chain position entered the stream earlier, so walk the chain in
  // reverse to restore the byte order.
  for (auto& entry : std::views::reverse(decoder_filters_.entries_)) {
    Buffer::InstancePtr& buffered = entry->buffered_data_;
    if (buffered != nullptr && buffered->length() > 0) {
      if (data == nullptr) {
        data = std::make_unique<Buffer::OwnedImpl>();
      }
      data->move(*buffered);
    }
  }
  return data;
}

void FilterManager::contextOnContinue(ScopeTrackedObjectStack& tracked_object_stack) {
  if (connection_.has_value()) {
    tracked_object_stack.add(*connection_);
  }
  tracked_object_stack.add(filter_manager_callbacks_.scope());
}

FilterManager::UpgradeResult
FilterManager::createUpgradeFilterChain(const FilterChainFactory& filter_chain_factory,
                                        FilterChainFactoryCallbacksImpl& callbacks) {
  const HeaderEntry* upgrade = nullptr;
  if (filter_manager_callbacks_.requestHeaders()) {
    upgrade = filter_manager_callbacks_.requestHeaders()->Upgrade();

    // Treat CONNECT requests as a special upgrade case.
    if (!upgrade && HeaderUtility::isConnect(*filter_manager_callbacks_.requestHeaders())) {
      upgrade = filter_manager_callbacks_.requestHeaders()->Method();
    }
  }

  if (upgrade == nullptr) {
    // No upgrade header, no upgrade filter chain.
    return UpgradeResult::UpgradeUnneeded;
  }

  const Router::RouteEntry::UpgradeMap* upgrade_map = filter_manager_callbacks_.upgradeMap();
  return filter_chain_factory.createUpgradeFilterChain(upgrade->value().getStringView(),
                                                       upgrade_map, callbacks)
             ? UpgradeResult::UpgradeAccepted
             : UpgradeResult::UpgradeRejected;
}

FilterManager::CreateChainResult
FilterManager::createFilterChain(const FilterChainFactory& filter_chain_factory) {
  if (state_.create_chain_result_.created()) {
    return state_.create_chain_result_;
  }

  // After the filter chain creation is completed, the filter chain containers will not be
  // modified. So, we can safely complete the initialization of the filter chain now.
  Cleanup initialize_filter_chain([this]() {
    for (auto iter = decoder_filters_.begin(); iter != decoder_filters_.end(); ++iter) {
      (*iter)->entry_ = iter;
    }
    for (auto iter = encoder_filters_.begin(); iter != encoder_filters_.end(); ++iter) {
      (*iter)->entry_ = iter;
    }
  });

  OptRef<DownstreamStreamFilterCallbacks> downstream_callbacks =
      filter_manager_callbacks_.downstreamCallbacks();

  FilterChainFactoryCallbacksImpl callbacks(*this);

  UpgradeResult upgrade = UpgradeResult::UpgradeUnneeded;

  // Only try the upgrade filter chain for downstream filter chains.
  if (downstream_callbacks.has_value()) {
    upgrade = createUpgradeFilterChain(filter_chain_factory, callbacks);
    if (upgrade == UpgradeResult::UpgradeAccepted) {
      // Upgrade filter chain is created. Return the result directly.
      state_.create_chain_result_ = CreateChainResult(true, upgrade);
      return state_.create_chain_result_;
    }
    // If the upgrade is unnecessary or the upgrade filter chain is rejected, fall through to
    // create the default filter chain.
  }

  state_.create_chain_result_ =
      CreateChainResult(filter_chain_factory.createFilterChain(callbacks), upgrade);
  return state_.create_chain_result_;
}

void FilterManager::requestDataDrained() {
  // If this is called it means the call to requestDataTooLarge() was a
  // streaming call, or a 413 would have been sent. Only release the backpressure if it applied it.
  if (state_.request_buffer_backpressure_applied_) {
    state_.request_buffer_backpressure_applied_ = false;
    filter_manager_callbacks_.onDecoderFilterBelowWriteBufferLowWatermark();
  }
}

void ActiveStreamDecoderFilter::onDecoderFilterBelowWriteBufferLowWatermark() {
  parent_.filter_manager_callbacks_.onDecoderFilterBelowWriteBufferLowWatermark();
}

void ActiveStreamDecoderFilter::addDownstreamWatermarkCallbacks(
    DownstreamWatermarkCallbacks& watermark_callbacks) {
  // This is called exactly once per upstream-stream, by the router filter. Therefore, we
  // expect the same callbacks to not be registered twice.
  ASSERT(std::find(parent_.watermark_callbacks_.begin(), parent_.watermark_callbacks_.end(),
                   &watermark_callbacks) == parent_.watermark_callbacks_.end());
  parent_.watermark_callbacks_.emplace(parent_.watermark_callbacks_.end(), &watermark_callbacks);
  const uint32_t total_high_watermarks =
      parent_.downstream_high_watermark_count_ + parent_.encoder_filter_high_watermark_count_;
  for (uint32_t i = 0; i < total_high_watermarks; ++i) {
    watermark_callbacks.onAboveWriteBufferHighWatermark();
  }
}

void ActiveStreamDecoderFilter::removeDownstreamWatermarkCallbacks(
    DownstreamWatermarkCallbacks& watermark_callbacks) {
  if (std::find(parent_.watermark_callbacks_.begin(), parent_.watermark_callbacks_.end(),
                &watermark_callbacks) != parent_.watermark_callbacks_.end()) {
    parent_.watermark_callbacks_.remove(&watermark_callbacks);
  } else {
    // The watermark callbacks list should be empty at this point.
    ASSERT(parent_.watermark_callbacks_.empty());
  }
}

void ActiveStreamDecoderFilter::addSidestreamWatermarkCallbacks(
    DownstreamWatermarkCallbacks& watermark_callbacks) {
  ASSERT(std::find(parent_.sidestream_watermark_callbacks_.begin(),
                   parent_.sidestream_watermark_callbacks_.end(),
                   &watermark_callbacks) == parent_.sidestream_watermark_callbacks_.end());
  parent_.sidestream_watermark_callbacks_.emplace(parent_.sidestream_watermark_callbacks_.end(),
                                                  &watermark_callbacks);
  for (uint32_t i = 0; i < parent_.downstream_high_watermark_count_; ++i) {
    watermark_callbacks.onAboveWriteBufferHighWatermark();
  }
}

void ActiveStreamDecoderFilter::removeSidestreamWatermarkCallbacks(
    DownstreamWatermarkCallbacks& watermark_callbacks) {
  ASSERT(std::find(parent_.sidestream_watermark_callbacks_.begin(),
                   parent_.sidestream_watermark_callbacks_.end(),
                   &watermark_callbacks) != parent_.sidestream_watermark_callbacks_.end());
  parent_.sidestream_watermark_callbacks_.remove(&watermark_callbacks);
}

bool ActiveStreamDecoderFilter::downstreamAboveHighWatermark() const {
  return parent_.downstreamAboveHighWatermark();
}

void ActiveStreamDecoderFilter::addUpstreamWatermarkCallbacks(
    UpstreamWatermarkCallbacks& watermark_callbacks) {
  ASSERT(std::find(parent_.upstream_watermark_callbacks_.begin(),
                   parent_.upstream_watermark_callbacks_.end(),
                   &watermark_callbacks) == parent_.upstream_watermark_callbacks_.end());
  parent_.upstream_watermark_callbacks_.emplace(parent_.upstream_watermark_callbacks_.end(),
                                                &watermark_callbacks);
  // Bring a mid-stream subscriber up to the current back-pressure state.
  for (uint32_t i = 0; i < parent_.upstream_high_watermark_count_; ++i) {
    watermark_callbacks.onAboveWriteBufferHighWatermark();
  }
}

void ActiveStreamDecoderFilter::removeUpstreamWatermarkCallbacks(
    UpstreamWatermarkCallbacks& watermark_callbacks) {
  ASSERT(std::find(parent_.upstream_watermark_callbacks_.begin(),
                   parent_.upstream_watermark_callbacks_.end(),
                   &watermark_callbacks) != parent_.upstream_watermark_callbacks_.end());
  parent_.upstream_watermark_callbacks_.remove(&watermark_callbacks);
}

bool ActiveStreamDecoderFilter::recreateStream(const ResponseHeaderMap* headers) {
  // Because the filter's and the HCM view of if the stream has a body and if
  // the stream is complete may differ, re-check bytesReceived() to make sure
  // there was no body from the HCM's point of view. This deliberately checks the stream-level
  // flag rather than this filter's positional marker: recreation requires the whole request to
  // have been received, wherever it is currently buffered. A filter still injecting the request
  // body holds bytes the recreated stream would not replay.
  if (!parent_.decoderObservedEndStream() || parent_.decoderInjectionPending()) {
    return false;
  }

  parent_.state_.decoder_filter_chain_aborted_ = true;
  parent_.state_.encoder_filter_chain_aborted_ = true;
  parent_.state_.recreated_stream_ = true;

  parent_.streamInfo().setResponseCodeDetails(
      StreamInfo::ResponseCodeDetails::get().InternalRedirect);

  if (headers != nullptr) {
    // The call to setResponseHeaders is needed to ensure that the headers are properly logged in
    // access logs before the stream is destroyed. Since the function expects a
    // ResponseHeaderPtr&&, ownership of the headers must be passed. This cannot happen earlier in
    // the flow (such as in the call to setupRedirect) because at that point it is still possible
    // for the headers to be used in a different logical branch. We work around this by creating a
    // copy and passing ownership of the copy instead.
    ResponseHeaderMapPtr headers_copy = createHeaderMap<ResponseHeaderMapImpl>(*headers);
    parent_.filter_manager_callbacks_.setResponseHeaders(std::move(headers_copy));
    parent_.filter_manager_callbacks_.chargeStats(*headers);
  }

  parent_.filter_manager_callbacks_.recreateStream(parent_.streamInfo().filterState());

  return true;
}

void ActiveStreamDecoderFilter::addUpstreamSocketOptions(
    const Network::Socket::OptionsSharedPtr& options) {
  if (options == nullptr) {
    return;
  }
  if (parent_.upstream_options_ == nullptr) {
    parent_.upstream_options_ = std::make_shared<Network::Socket::Options>();
  }
  Network::Socket::appendOptions(parent_.upstream_options_, options);
}

Network::Socket::OptionsSharedPtr ActiveStreamDecoderFilter::getUpstreamSocketOptions() const {
  return parent_.upstream_options_;
}

Buffer::InstancePtr ActiveStreamEncoderFilter::createBuffer() {
  if (parent_.per_filter_buffer_) {
    return std::make_unique<PerFilterBuffer>(parent_.response_buffer_tracker_);
  }
  auto buffer = dispatcher().getWatermarkFactory().createBuffer(
      [this]() -> void { parent_.responseDataDrained(); },
      [this]() -> void { parent_.responseDataTooLarge(nullptr); },
      []() -> void { /* TODO(adisuissa): Handle overflow watermark */ });
  buffer->setWatermarks(parent_.buffer_limit_);
  return buffer;
}
Buffer::InstancePtr& ActiveStreamEncoderFilter::bufferedData() {
  return parent_.per_filter_buffer_ ? buffered_data_ : parent_.buffered_response_data_;
}
bool ActiveStreamEncoderFilter::streamObservedEndStream() const {
  return parent_.state_.observed_encode_end_stream_;
}
bool ActiveStreamEncoderFilter::earlierFilterHoldsEndStream() const {
  // Encoder filters iterate in reverse order, as entry_ does.
  for (auto entry = parent_.encoder_filters_.begin(); entry != entry_; entry++) {
    if ((*entry)->holds_end_stream_) {
      return true;
    }
  }
  return false;
}
bool ActiveStreamEncoderFilter::has1xxHeaders() {
  return parent_.state_.has_1xx_headers_ && !continued_1xx_headers_;
}
void ActiveStreamEncoderFilter::do1xxHeaders() {
  parent_.encode1xxHeaders(this, *parent_.filter_manager_callbacks_.informationalHeaders());
}
void ActiveStreamEncoderFilter::doHeaders(bool end_stream) {
  parent_.encodeHeaders(this, *parent_.filter_manager_callbacks_.responseHeaders(), end_stream);
}
void ActiveStreamEncoderFilter::doData(bool end_stream) {
  parent_.encodeData(this, *bufferedData(), end_stream,
                     FilterManager::FilterIterationStartState::CanStartFromCurrent);
}
void ActiveStreamEncoderFilter::drainSavedResponseMetadata() {
  ASSERT(saved_response_metadata_ != nullptr);
  for (auto& metadata_map : *getSavedResponseMetadata()) {
    parent_.encodeMetadata(this, std::move(metadata_map));
  }
  getSavedResponseMetadata()->clear();
}

void ActiveStreamEncoderFilter::handleMetadataAfterHeadersCallback() {
  if (parent_.state_.recreated_stream_) {
    // The stream has been recreated. In this case, there's no reason to encode saved metadata.
    getSavedResponseMetadata()->clear();
    return;
  }
  if (parent_.state_.encoder_filter_chain_aborted_) {
    // A local reply has stopped encoder iteration. Saved response metadata is either flushed
    // directly to the codec by the local reply path or discarded when that path is disabled.
    if (saved_response_metadata_ != nullptr) {
      getSavedResponseMetadata()->clear();
    }
    return;
  }

  // If we drain accumulated metadata, the iteration must start with the current filter.
  const bool saved_state = iterate_from_current_filter_;
  iterate_from_current_filter_ = true;
  // If encodeHeaders() returns StopAllIteration, we should skip draining metadata, and wait
  // for doMetadata() to drain the metadata after iteration continues.
  if (!stoppedAll() && saved_response_metadata_ != nullptr &&
      !getSavedResponseMetadata()->empty()) {
    drainSavedResponseMetadata();
  }
  // Restores the original value of iterate_from_current_filter_.
  iterate_from_current_filter_ = saved_state;
}
void ActiveStreamEncoderFilter::doTrailers() {
  if (parent_.forward_held_trailers_) {
    parent_.forwardResponseTrailers();
    return;
  }
  parent_.encodeTrailers(this, *parent_.filter_manager_callbacks_.responseTrailers());
}
bool ActiveStreamEncoderFilter::hasTrailers() {
  return parent_.filter_manager_callbacks_.responseTrailers().has_value();
}
void ActiveStreamEncoderFilter::addEncodedData(Buffer::Instance& data, bool streaming) {
  return parent_.addEncodedData(*this, data, streaming);
}

void ActiveStreamEncoderFilter::injectEncodedDataToFilterChain(Buffer::Instance& data,
                                                               bool end_stream) {
  injectEncodedHeadersToFilterChain(false);
  // The end-of-stream marker originates (or is retracted) at this filter's position.
  observed_end_stream_ = end_stream;
  // See injectDecodedDataToFilterChain().
  holds_end_stream_ = holds_end_stream_ && !end_stream;
  end_stream_injected_ = end_stream_injected_ || end_stream;
  // With per-filter buffer, the stream-level flag is left untouched: it records what the
  // upstream actually sent.
  if (!parent_.per_filter_buffer_ && parent_.inject_data_with_state_update_) {
    parent_.state_.observed_encode_end_stream_ = end_stream;
  }
  ENVOY_STREAM_LOG(trace, "injectEncodedDataToFilterChain with end_stream: {}", parent_,
                   end_stream);
  parent_.encodeData(this, data, end_stream,
                     FilterManager::FilterIterationStartState::CanStartFromCurrent);
}

void ActiveStreamEncoderFilter::injectEncodedHeadersToFilterChain(bool end_stream) {
  if (!headers_continued_) {
    headers_continued_ = true;
    // Headers injected with end of stream carry the marker from this filter's position.
    observed_end_stream_ |= end_stream;
    // As do they when this filter was holding the end of the stream: it has now sent it on.
    holds_end_stream_ = holds_end_stream_ && !end_stream;
    end_stream_injected_ = end_stream_injected_ || end_stream;
    doHeaders(end_stream);
  }
}

ResponseTrailerMap& ActiveStreamEncoderFilter::addEncodedTrailers() {
  // The added trailers are held at this filter's position.
  parent_.response_trailers_state_ = {this, true};
  return parent_.addEncodedTrailers();
}

void ActiveStreamEncoderFilter::addEncodedMetadata(MetadataMapPtr&& metadata_map_ptr) {
  return parent_.encodeMetadata(this, std::move(metadata_map_ptr));
}

void ActiveStreamEncoderFilter::onEncoderFilterAboveWriteBufferHighWatermark() {
  ENVOY_STREAM_LOG(debug, "Disabling upstream stream due to filter callbacks.", parent_);
  parent_.callEncoderFilterHighWatermarkCallbacks();
}

void ActiveStreamEncoderFilter::onEncoderFilterBelowWriteBufferLowWatermark() {
  ENVOY_STREAM_LOG(debug, "Enabling upstream stream due to filter callbacks.", parent_);
  parent_.callEncoderFilterLowWatermarkCallbacks();
}

void ActiveStreamEncoderFilter::continueEncoding() { commonContinue(); }

const Buffer::Instance* ActiveStreamEncoderFilter::encodingBuffer() { return bufferedData().get(); }

void ActiveStreamEncoderFilter::modifyEncodingBuffer(
    std::function<void(Buffer::Instance&)> callback) {
  PerFilterBufferTracker::ActiveFilterScope buffer_scope(parent_.response_buffer_tracker_, *this);
  // With per-filter buffer, the filter only modifies the data it holds itself.
  ASSERT(parent_.per_filter_buffer_ || parent_.state_.latest_data_encoding_filter_ == this);
  if (parent_.per_filter_buffer_ && bufferedData() == nullptr) {
    IS_ENVOY_BUG("modifyEncodingBuffer() called by a filter that holds no buffered data");
    return;
  }
  callback(*bufferedData());
}

void ActiveStreamEncoderFilter::sendLocalReply(
    Code code, absl::string_view body,
    std::function<void(ResponseHeaderMap& headers)> modify_headers,
    const std::optional<Grpc::Status::GrpcStatus> grpc_status, absl::string_view details) {

  ActiveStreamFilterBase::sendLocalReply(code, body, modify_headers, grpc_status, details);
}

void FilterManager::responseDataTooLarge(ActiveStreamFilterBase* owner) {
  ENVOY_STREAM_LOG(debug, "response data too large watermark exceeded", *this);
  if (state_.encoder_filters_streaming_) {
    state_.response_buffer_backpressure_applied_ = true;
    ENVOY_STREAM_LOG(debug, "Disabling upstream stream due to filter callbacks.", *this);
    callEncoderFilterHighWatermarkCallbacks();
  } else {
    filter_manager_callbacks_.onResponseDataTooLarge();

    // In this case, sendLocalReply will either send a response directly to the encoder, or
    // reset the stream.
    if (owner != nullptr) {
      owner->sendLocalReply(
          Http::Code::InternalServerError, CodeUtility::toString(Http::Code::InternalServerError),
          nullptr, std::nullopt, StreamInfo::ResponseCodeDetails::get().ResponsePayloadTooLarge);
    } else {
      sendLocalReply(Http::Code::InternalServerError,
                     CodeUtility::toString(Http::Code::InternalServerError), nullptr, std::nullopt,
                     StreamInfo::ResponseCodeDetails::get().ResponsePayloadTooLarge);
    }
  }
}

void FilterManager::responseDataDrained() {
  // Only release the backpressure if responseDataTooLarge() applied it.
  if (state_.response_buffer_backpressure_applied_) {
    state_.response_buffer_backpressure_applied_ = false;
    ENVOY_STREAM_LOG(debug, "Enabling upstream stream due to filter callbacks.", *this);
    callEncoderFilterLowWatermarkCallbacks();
  }
}

void FilterManager::resetStream(StreamResetReason reason,
                                absl::string_view transport_failure_reason) {
  state_.decoder_filter_chain_aborted_ = true;
  state_.encoder_filter_chain_aborted_ = true;
  state_.saw_local_reset_ = true;
  prepared_local_reply_.reset();

  filter_manager_callbacks_.resetStream(reason, transport_failure_reason);
}

bool FilterManager::isTerminalDecoderFilter(const ActiveStreamDecoderFilter& filter) const {
  return !decoder_filters_.entries_.empty() && decoder_filters_.entries_.back().get() == &filter;
}

void FilterManager::finishAbortedDecode(bool end_stream) {
  executeLocalReplyIfPrepared();
  if (end_stream && !state_.destroyed_ &&
      !filter_manager_callbacks_.responseHeaders().has_value()) {
    disarmRequestTimeout();
  }
}

void ActiveStreamFilterBase::resetStream(Http::StreamResetReason reset_reason,
                                         absl::string_view transport_failure_reason) {
  parent_.resetStream(reset_reason, transport_failure_reason);
}

uint64_t ActiveStreamFilterBase::streamId() const { return parent_.streamId(); }

Buffer::BufferMemoryAccountSharedPtr ActiveStreamDecoderFilter::account() const {
  return parent_.account();
}

void ActiveStreamDecoderFilter::setUpstreamOverrideHost(
    Upstream::LoadBalancerContext::OverrideHost upstream_override_host) {
  parent_.upstream_override_host_ = std::move(upstream_override_host);
}

OptRef<const Upstream::LoadBalancerContext::OverrideHost>
ActiveStreamDecoderFilter::upstreamOverrideHost() const {
  if (parent_.upstream_override_host_.host.empty()) {
    return {};
  }
  return parent_.upstream_override_host_;
}

} // namespace Http
} // namespace Envoy

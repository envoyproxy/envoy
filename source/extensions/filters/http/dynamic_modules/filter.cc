#include "source/extensions/filters/http/dynamic_modules/filter.h"

#include <cstdint>
#include <memory>

#include "envoy/event/dispatcher.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/event/deferred_task.h"

#include "absl/container/inlined_vector.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace HttpFilters {

DynamicModuleHttpFilter::~DynamicModuleHttpFilter() {
  // In a well-formed filter chain onDestroy() has already run and these are no-ops. Setting
  // destroyed_ keeps a scheduler created by the destroy hook inactive.
  destroyed_ = true;
  if (scheduler_target_ != nullptr) {
    scheduler_target_->clear();
  }
  destroy();
}

const DynamicModuleSchedulerTargetSharedPtr<DynamicModuleHttpFilter>&
DynamicModuleHttpFilter::ensureSchedulerTarget() {
  if (scheduler_target_ == nullptr) {
    scheduler_target_ = std::make_shared<DynamicModuleSchedulerTarget<DynamicModuleHttpFilter>>();
    // Otherwise setDecoderFilterCallbacks() initializes it, or it stays inactive after onDestroy().
    if (Event::Dispatcher* worker_dispatcher = dispatcher();
        worker_dispatcher != nullptr && !destroyed_) {
      scheduler_target_->initialize(*worker_dispatcher, weak_from_this());
    }
  }
  return scheduler_target_;
}

void DynamicModuleHttpFilter::initializeInModuleFilter() {
  ASSERT(in_module_filter_ == nullptr);
  in_module_filter_ = config_->on_http_filter_new_(config_->in_module_config_, thisAsVoidPtr());
  maybeRegisterDownstreamWatermarkCallbacks();
}

void DynamicModuleHttpFilter::maybeRegisterDownstreamWatermarkCallbacks() {
  if (downstream_watermark_callbacks_registered_ || decoder_callbacks_ == nullptr ||
      in_module_filter_ == nullptr) {
    return;
  }
  // Each add replays an outstanding high watermark into the module, which can end the stream from
  // the hook and so destroy this filter inside the add. Each flag is set before its add, so the
  // destroy removes what the add registered, and the destroy clears decoder_callbacks_.
  downstream_watermark_callbacks_registered_ = true;
  decoder_callbacks_->addDownstreamWatermarkCallbacks(*this);
  if (decoder_callbacks_ == nullptr || destroyed_) {
    return;
  }
  // Both upstream hooks are set together, and only for a configuration that enabled them.
  if (config_->on_http_filter_upstream_above_write_buffer_high_watermark_ != nullptr) {
    upstream_watermark_callbacks_registered_ = true;
    decoder_callbacks_->addUpstreamWatermarkCallbacks(upstream_watermark_callbacks_);
  }
}

bool DynamicModuleHttpFilter::streamControlBlocked(absl::string_view operation) {
  if (!in_local_reply_hook_ && !stream_completed_) {
    return false;
  }
  ENVOY_LOG(debug, "dynamic module: dropping {}, since {}", operation,
            in_local_reply_hook_ ? "a local reply is in progress" : "the stream has completed");
  return true;
}

void DynamicModuleHttpFilter::onStreamComplete() {
  // The stream is already complete, so nothing the module sends or resets from here on reaches it,
  // whether or not the configuration disables the hook.
  stream_completed_ = true;
  // The hook is null when the configuration disables it.
  const auto on_stream_complete = config_->on_http_filter_stream_complete_;
  if (in_module_filter_ == nullptr || on_stream_complete == nullptr) {
    return;
  }
  HookScope hook_scope(*this);
  on_stream_complete(thisAsVoidPtr(), in_module_filter_);
}

void DynamicModuleHttpFilter::onDestroy() {
  // Stop the schedulers before the module hooks below, which may join a module thread that is
  // committing an event.
  if (scheduler_target_ != nullptr) {
    scheduler_target_->clear();
  }
  destroyed_ = true;
  // Read before the cache is cleared below, because destroy() defers the module hook onto it.
  OptRef<Event::Dispatcher> worker_dispatcher = makeOptRefFromPtr(dispatcher());
  cached_dispatcher_.store(nullptr, std::memory_order_release);
  // Pair with the register in maybeRegisterDownstreamWatermarkCallbacks(); the underlying
  // removeDownstreamWatermarkCallbacks() asserts the callback was previously added.
  if (decoder_callbacks_ != nullptr && downstream_watermark_callbacks_registered_) {
    decoder_callbacks_->removeDownstreamWatermarkCallbacks(*this);
    downstream_watermark_callbacks_registered_ = false;
  }
  if (decoder_callbacks_ != nullptr && upstream_watermark_callbacks_registered_) {
    decoder_callbacks_->removeUpstreamWatermarkCallbacks(upstream_watermark_callbacks_);
    upstream_watermark_callbacks_registered_ = false;
  }
  destroy(worker_dispatcher);
};

void DynamicModuleHttpFilter::destroy(OptRef<Event::Dispatcher> dispatcher) {
  // Detach from the module first so that nothing below can re-enter an event hook. The callouts
  // and streams are released even when there is no in-module filter, since the module can start
  // them from its filter constructor and still fail to create the filter.
  const envoy_dynamic_module_type_http_filter_module_ptr in_module_filter = in_module_filter_;
  in_module_filter_ = nullptr;

  // Cancel all pending one-shot callouts.
  while (!http_callouts_.empty()) {
    auto it = http_callouts_.begin();
    auto callout = std::move(it->second);
    http_callouts_.erase(it);
    if (callout->request_ != nullptr) {
      auto request = callout->request_;
      callout->request_ = nullptr;
      request->cancel();
    }
  }

  // Reset all pending streams.
  while (!http_stream_callouts_.empty()) {
    auto it = http_stream_callouts_.begin();
    auto callout = std::move(it->second);
    http_stream_callouts_.erase(it);
    if (callout->stream_ != nullptr) {
      auto stream = callout->stream_;
      callout->stream_ = nullptr;
      stream->reset();
    }
  }

  decoder_callbacks_ = nullptr;
  encoder_callbacks_ = nullptr;
  downstream_watermark_callbacks_registered_ = false;
  upstream_watermark_callbacks_registered_ = false;

  if (in_module_filter == nullptr) {
    return;
  }

  // A module event hook can end the stream, which tears the filter chain down on the module's own
  // stack, so the in-module filter has to outlive that hook. Deferring the destroy hook also keeps
  // this filter alive, since the module can still call back into it from the hook.
  if (dispatcher.has_value()) {
    if (DynamicModuleHttpFilterSharedPtr self = weak_from_this().lock()) {
      Event::DeferredTaskUtil::deferredRun(
          *dispatcher, [self = std::move(self), in_module_filter]() {
            self->config_->on_http_filter_destroy_(in_module_filter);
          });
      return;
    }
  }
  config_->on_http_filter_destroy_(in_module_filter);
}

FilterHeadersStatus DynamicModuleHttpFilter::decodeHeaders(RequestHeaderMap&, bool end_of_stream) {
  request_headers_received_ = true;
  request_end_passed_ |= end_of_stream;
  FilterChainCallbackScope filter_chain_scope(*this);
  HookScope hook_scope(*this);
  if (in_module_filter_ == nullptr) {
    // The module failed to create the filter, so fail the request closed instead of calling a null
    // filter. Network and listener filters guard the same way.
    sendLocalReply(Code::InternalServerError, "", nullptr, std::nullopt,
                   "dynamic_module_filter_init_failed");
    return FilterHeadersStatus::StopIteration;
  }
  const envoy_dynamic_module_type_on_http_filter_request_headers_status status =
      config_->on_http_filter_request_headers_(thisAsVoidPtr(), in_module_filter_, end_of_stream);
  if (end_of_stream &&
      status ==
          envoy_dynamic_module_type_on_http_filter_request_headers_status_ContinueAndDontEndStream) {
    // The module ends the request itself, by injecting data.
    request_end_passed_ = false;
    request_end_held_ = true;
  }
  decode_in_continue_ =
      status == envoy_dynamic_module_type_on_http_filter_request_headers_status_Continue ||
      status ==
          envoy_dynamic_module_type_on_http_filter_request_headers_status_ContinueAndDontEndStream;
  return static_cast<FilterHeadersStatus>(status);
};

FilterDataStatus DynamicModuleHttpFilter::decodeData(Buffer::Instance& chunk, bool end_of_stream) {
  // Only the body hook that the end reaches first may hold it for the module, since an end chunk
  // after the module's own injection ended the request is past the end already.
  const bool end_already_passed = request_end_passed_;
  request_end_passed_ |= end_of_stream;
  FilterChainCallbackScope filter_chain_scope(*this);
  if (in_module_filter_ == nullptr) {
    return FilterDataStatus::StopIterationNoBuffer;
  }
  const auto on_request_body = config_->on_http_filter_request_body_;
  if (on_request_body == nullptr) {
    // The configuration disables this hook, so go on as if it returned Continue.
    decode_in_continue_ = true;
    return FilterDataStatus::Continue;
  }
  HookScope hook_scope(*this);
  current_request_body_ = &chunk;
  const envoy_dynamic_module_type_on_http_filter_request_body_status status =
      on_request_body(thisAsVoidPtr(), in_module_filter_, end_of_stream);
  current_request_body_ = nullptr;
  if (end_of_stream && !end_already_passed &&
      status ==
          envoy_dynamic_module_type_on_http_filter_request_body_status_StopIterationNoBuffer) {
    // The module holds the end of the request, and ends it by injecting data.
    request_end_passed_ = false;
    request_end_held_ = true;
  }
  decode_in_continue_ =
      status == envoy_dynamic_module_type_on_http_filter_request_body_status_Continue;
  return static_cast<FilterDataStatus>(status);
};

FilterTrailersStatus DynamicModuleHttpFilter::decodeTrailers(RequestTrailerMap&) {
  // As for a held end chunk, only trailers that the end reaches first may be held for the module.
  const bool end_already_passed = request_end_passed_;
  request_end_passed_ = true;
  FilterChainCallbackScope filter_chain_scope(*this);
  if (in_module_filter_ == nullptr) {
    return FilterTrailersStatus::StopIteration;
  }
  const auto on_request_trailers = config_->on_http_filter_request_trailers_;
  if (on_request_trailers == nullptr) {
    // The configuration disables this hook, so go on as if it returned Continue.
    decode_in_continue_ = true;
    return FilterTrailersStatus::Continue;
  }
  HookScope hook_scope(*this);
  const envoy_dynamic_module_type_on_http_filter_request_trailers_status status =
      on_request_trailers(thisAsVoidPtr(), in_module_filter_);
  if (!end_already_passed &&
      status == envoy_dynamic_module_type_on_http_filter_request_trailers_status_StopIteration) {
    // The trailers wait here, so the end of the request has not passed this filter yet, and the
    // module may still inject data ahead of them.
    request_end_passed_ = false;
    request_trailers_held_ = true;
  }
  decode_in_continue_ =
      status == envoy_dynamic_module_type_on_http_filter_request_trailers_status_Continue;
  return static_cast<FilterTrailersStatus>(status);
}

FilterMetadataStatus DynamicModuleHttpFilter::decodeMetadata(MetadataMap&) {
  return FilterMetadataStatus::Continue;
}

void DynamicModuleHttpFilter::decodeComplete() {}

Filter1xxHeadersStatus DynamicModuleHttpFilter::encode1xxHeaders(ResponseHeaderMap&) {
  return Filter1xxHeadersStatus::Continue;
}

FilterHeadersStatus DynamicModuleHttpFilter::encodeHeaders(ResponseHeaderMap&, bool end_of_stream) {
  response_headers_received_ = true;
  response_end_passed_ |= end_of_stream;
  FilterChainCallbackScope filter_chain_scope(*this);
  if (sent_local_reply_ || in_module_filter_ == nullptr) { // See the comment on the flag.
    return FilterHeadersStatus::Continue;
  }
  const auto on_response_headers = config_->on_http_filter_response_headers_;
  if (on_response_headers == nullptr) {
    // The configuration disables this hook, so go on as if it returned Continue.
    encode_in_continue_ = true;
    return FilterHeadersStatus::Continue;
  }
  HookScope hook_scope(*this);
  const envoy_dynamic_module_type_on_http_filter_response_headers_status status =
      on_response_headers(thisAsVoidPtr(), in_module_filter_, end_of_stream);
  if (end_of_stream &&
      status ==
          envoy_dynamic_module_type_on_http_filter_response_headers_status_ContinueAndDontEndStream) {
    response_end_passed_ = false;
    response_end_held_ = true;
  }
  encode_in_continue_ =
      status == envoy_dynamic_module_type_on_http_filter_response_headers_status_Continue ||
      status ==
          envoy_dynamic_module_type_on_http_filter_response_headers_status_ContinueAndDontEndStream;
  return static_cast<FilterHeadersStatus>(status);
};

FilterDataStatus DynamicModuleHttpFilter::encodeData(Buffer::Instance& chunk, bool end_of_stream) {
  // As in decodeData().
  const bool end_already_passed = response_end_passed_;
  response_end_passed_ |= end_of_stream;
  FilterChainCallbackScope filter_chain_scope(*this);
  if (sent_local_reply_ || in_module_filter_ == nullptr) { // See the comment on the flag.
    // A data Continue resumes a filter that stopped on headers, so the direction is continued.
    encode_in_continue_ = true;
    return FilterDataStatus::Continue;
  }
  const auto on_response_body = config_->on_http_filter_response_body_;
  if (on_response_body == nullptr) {
    // The configuration disables this hook, so go on as if it returned Continue.
    encode_in_continue_ = true;
    return FilterDataStatus::Continue;
  }
  HookScope hook_scope(*this);
  current_response_body_ = &chunk;
  const envoy_dynamic_module_type_on_http_filter_response_body_status status =
      on_response_body(thisAsVoidPtr(), in_module_filter_, end_of_stream);
  current_response_body_ = nullptr;
  if (end_of_stream && !end_already_passed &&
      status ==
          envoy_dynamic_module_type_on_http_filter_response_body_status_StopIterationNoBuffer) {
    response_end_passed_ = false;
    response_end_held_ = true;
  }
  encode_in_continue_ =
      status == envoy_dynamic_module_type_on_http_filter_response_body_status_Continue;
  return static_cast<FilterDataStatus>(status);
};

FilterTrailersStatus DynamicModuleHttpFilter::encodeTrailers(ResponseTrailerMap&) {
  // As for a held end chunk, only trailers that the end reaches first may be held for the module.
  const bool end_already_passed = response_end_passed_;
  response_end_passed_ = true;
  FilterChainCallbackScope filter_chain_scope(*this);
  if (sent_local_reply_ || in_module_filter_ == nullptr) { // See the comment on the flag.
    // As in encodeData(), a trailers Continue resumes the filter.
    encode_in_continue_ = true;
    return FilterTrailersStatus::Continue;
  }
  const auto on_response_trailers = config_->on_http_filter_response_trailers_;
  if (on_response_trailers == nullptr) {
    // The configuration disables this hook, so go on as if it returned Continue.
    encode_in_continue_ = true;
    return FilterTrailersStatus::Continue;
  }
  HookScope hook_scope(*this);
  const envoy_dynamic_module_type_on_http_filter_response_trailers_status status =
      on_response_trailers(thisAsVoidPtr(), in_module_filter_);
  if (!end_already_passed &&
      status == envoy_dynamic_module_type_on_http_filter_response_trailers_status_StopIteration) {
    // The trailers wait here, so the end of the response has not passed this filter yet, and the
    // module may still inject data ahead of them.
    response_end_passed_ = false;
    response_trailers_held_ = true;
  }
  encode_in_continue_ =
      status == envoy_dynamic_module_type_on_http_filter_response_trailers_status_Continue;
  return static_cast<FilterTrailersStatus>(status);
};

FilterMetadataStatus DynamicModuleHttpFilter::encodeMetadata(MetadataMap&) {
  return FilterMetadataStatus::Continue;
}

void DynamicModuleHttpFilter::sendLocalReply(
    Code code, absl::string_view body,
    std::function<void(ResponseHeaderMap& headers)> modify_headers,
    const std::optional<Grpc::Status::GrpcStatus> grpc_status, absl::string_view details) {
  if (streamControlBlocked("send_response")) {
    return;
  }
  sent_local_reply_ = true;
  decoder_callbacks_->sendLocalReply(code, body, modify_headers, grpc_status, details);
}

void DynamicModuleHttpFilter::sendResponseHeaders(ResponseHeaderMapPtr&& headers, bool end_stream) {
  if (streamControlBlocked("send_response_headers")) {
    return;
  }
  sent_local_reply_ = true;
  decoder_callbacks_->encodeHeaders(std::move(headers), end_stream, "");
}

void DynamicModuleHttpFilter::sendResponseData(Buffer::Instance& data, bool end_stream) {
  if (streamControlBlocked("send_response_data")) {
    return;
  }
  sent_local_reply_ = true;
  decoder_callbacks_->encodeData(data, end_stream);
}

void DynamicModuleHttpFilter::sendResponseTrailers(ResponseTrailerMapPtr&& trailers) {
  if (streamControlBlocked("send_response_trailers")) {
    return;
  }
  sent_local_reply_ = true;
  decoder_callbacks_->encodeTrailers(std::move(trailers));
}

void DynamicModuleHttpFilter::encodeComplete() {};

envoy_dynamic_module_type_http_callout_init_result
DynamicModuleHttpFilter::sendHttpCallout(uint64_t* callout_id_out, absl::string_view cluster_name,
                                         Http::RequestMessagePtr&& message,
                                         uint64_t timeout_milliseconds) {
  // A callout registered after destroy() has drained the pending ones would never be cancelled.
  if (destroyed_) {
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }
  Upstream::ThreadLocalCluster* cluster =
      config_->cluster_manager_.getThreadLocalCluster(cluster_name);
  if (!cluster) {
    return envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound;
  }
  Http::AsyncClient::RequestOptions options;
  options.setTimeout(std::chrono::milliseconds(timeout_milliseconds));

  // Prepare the callback and the ID.
  const uint64_t callout_id = getNextCalloutId();
  auto http_callout_callback =
      std::make_unique<DynamicModuleHttpFilter::HttpCalloutCallback>(*this, callout_id);
  DynamicModuleHttpFilter::HttpCalloutCallback& callback = *http_callout_callback;

  auto request = cluster->httpAsyncClient().send(std::move(message), callback, options);
  if (!request) {
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }

  // Register the callout.
  callback.request_ = request;
  http_callouts_.emplace(callout_id, std::move(http_callout_callback));
  *callout_id_out = callout_id;

  return envoy_dynamic_module_type_http_callout_init_result_Success;
}

void DynamicModuleHttpFilter::HttpCalloutCallback::onSuccess(const AsyncClient::Request&,
                                                             ResponseMessagePtr&& response) {
  DynamicModuleHttpFilter& filter = filter_;
  const uint64_t callout_id = callout_id_;

  // Get the async client callback out of the map first to ensure it's cleaned up when this function
  // returns.
  auto it = filter.http_callouts_.find(callout_id_);
  if (it == filter.http_callouts_.end()) {
    return;
  }
  auto callback = std::move(it->second);
  filter.http_callouts_.erase(it);

  // Check if the filter is destroyed before the callout completed.
  if (!filter.in_module_filter_) {
    return;
  }

  DynamicModuleHttpFilter::HookScope hook_scope(filter);
  absl::InlinedVector<envoy_dynamic_module_type_envoy_http_header, 16> headers_vector;
  headers_vector.reserve(response->headers().size());
  response->headers().iterate([&headers_vector](
                                  const Http::HeaderEntry& header) -> Http::HeaderMap::Iterate {
    headers_vector.emplace_back(envoy_dynamic_module_type_envoy_http_header{
        const_cast<char*>(header.key().getStringView().data()), header.key().getStringView().size(),
        const_cast<char*>(header.value().getStringView().data()),
        header.value().getStringView().size()});
    return Http::HeaderMap::Iterate::Continue;
  });
  Envoy::Buffer::RawSliceVector body = response->body().getRawSlices(std::nullopt);

  filter.config_->on_http_filter_http_callout_done_(
      filter.thisAsVoidPtr(), filter.in_module_filter_, callout_id,
      envoy_dynamic_module_type_http_callout_result_Success, headers_vector.data(),
      headers_vector.size(), reinterpret_cast<envoy_dynamic_module_type_envoy_buffer*>(body.data()),
      body.size());
}

void DynamicModuleHttpFilter::HttpCalloutCallback::onFailure(
    const AsyncClient::Request&, Http::AsyncClient::FailureReason reason) {
  DynamicModuleHttpFilter& filter = filter_;
  const uint64_t callout_id = callout_id_;

  // Get the async client callback out of the map first to ensure it's cleaned up when this function
  // returns.
  auto it = filter.http_callouts_.find(callout_id_);
  if (it == filter.http_callouts_.end()) {
    return;
  }
  auto callback = std::move(it->second);
  filter.http_callouts_.erase(it);

  // Check if the filter is destroyed before the callout completed.
  if (!filter.in_module_filter_ || filter.decoder_callbacks_ == nullptr) {
    return;
  }

  // request_ is not null if the callout is actually sent to the upstream cluster.
  // This allows us to avoid inlined calls to onFailure() method (which results in a reentrant to
  // the modules) when the async client immediately fails the callout.
  if (request_) {
    envoy_dynamic_module_type_http_callout_result result;
    switch (reason) {
    case Http::AsyncClient::FailureReason::Reset:
      result = envoy_dynamic_module_type_http_callout_result_Reset;
      break;
    case Http::AsyncClient::FailureReason::ExceedResponseBufferLimit:
      result = envoy_dynamic_module_type_http_callout_result_ExceedResponseBufferLimit;
      break;
    }
    // This can run inside a cluster manager update, so report it from a posted callback.
    filter.decoder_callbacks_->dispatcher().post(
        [weak_filter = filter.weak_from_this(), callout_id, result]() {
          DynamicModuleHttpFilterSharedPtr filter = weak_filter.lock();
          if (filter == nullptr || filter->in_module_filter_ == nullptr) {
            return;
          }
          DynamicModuleHttpFilter::HookScope hook_scope(*filter);
          filter->config_->on_http_filter_http_callout_done_(filter->thisAsVoidPtr(),
                                                             filter->in_module_filter_, callout_id,
                                                             result, nullptr, 0, nullptr, 0);
        });
  }
}

void DynamicModuleHttpFilter::onScheduled(uint64_t event_id) {
  HookScope hook_scope(*this);
  // By the time this event is invoked, the filter might be destroyed.
  if (in_module_filter_) {
    config_->on_http_filter_scheduled_(thisAsVoidPtr(), in_module_filter_, event_id);
  }
}

void DynamicModuleHttpFilter::continueDecoding() {
  if (decoder_callbacks_ == nullptr || streamControlBlocked("continue_decoding")) {
    return;
  }
  if (decode_in_continue_) {
    // A module that continues from inside its request headers hook and then stops lands here,
    // and its stream stalls, so say why.
    ENVOY_STREAM_LOG(debug,
                     "dynamic module continue_decoding ignored, the request is iterating, "
                     "filter_name={}",
                     *decoder_callbacks_, getFilterConfig().filterName());
    return;
  }
  // Set before the call, since the filter manager can replay the buffered body and trailers into
  // this filter before it returns, and a hook that stops again has to keep its stop.
  decode_in_continue_ = true;
  if (request_trailers_held_) {
    // The continue sends the held trailers on, and with them the end of the request.
    request_trailers_held_ = false;
    request_end_passed_ = true;
  }
  decoder_callbacks_->continueDecoding();
}

void DynamicModuleHttpFilter::continueEncoding() {
  if (encoder_callbacks_ == nullptr || streamControlBlocked("continue_encoding")) {
    return;
  }
  if (encode_in_continue_) {
    ENVOY_STREAM_LOG(debug,
                     "dynamic module continue_encoding ignored, the response is iterating, "
                     "filter_name={}",
                     *encoder_callbacks_, getFilterConfig().filterName());
    return;
  }
  // Set before the call for the same reason as in continueDecoding().
  encode_in_continue_ = true;
  if (response_trailers_held_) {
    response_trailers_held_ = false;
    response_end_passed_ = true;
  }
  encoder_callbacks_->continueEncoding();
}

bool DynamicModuleHttpFilter::injectBlocked(absl::string_view operation,
                                            Http::StreamFilterCallbacks& callbacks,
                                            bool headers_received, bool end_passed,
                                            bool ends_without_the_end) {
  if (streamControlBlocked(operation)) {
    return true;
  }
  absl::string_view reason;
  if (sent_local_reply_) {
    reason = "the filter sent its own response";
  } else if (!headers_received) {
    reason = "the headers have not reached the filter";
  } else if (filter_chain_callback_depth_ > 0) {
    reason = "the filter chain is iterating";
  } else if (end_passed) {
    reason = "the end of the stream already passed the filter";
  } else if (ends_without_the_end) {
    reason = "the end of the stream has not reached the filter";
  } else {
    return false;
  }
  ENVOY_STREAM_LOG(debug, "dynamic module {} dropped, since {}, filter_name={}", callbacks,
                   operation, reason, getFilterConfig().filterName());
  return true;
}

bool DynamicModuleHttpFilter::injectRequestData(absl::string_view data, bool end_stream) {
  if (decoder_callbacks_ == nullptr ||
      injectBlocked("inject_request_data", *decoder_callbacks_, request_headers_received_,
                    request_end_passed_, end_stream && !request_end_held_)) {
    return false;
  }
  request_end_passed_ = end_stream;
  // Copied only once the injection is allowed, so a dropped call costs no copy of the body.
  Buffer::OwnedImpl buffer(data);
  decoder_callbacks_->injectDecodedDataToFilterChain(buffer, end_stream);
  return true;
}

bool DynamicModuleHttpFilter::injectResponseData(absl::string_view data, bool end_stream) {
  if (encoder_callbacks_ == nullptr ||
      injectBlocked("inject_response_data", *encoder_callbacks_, response_headers_received_,
                    response_end_passed_, end_stream && !response_end_held_)) {
    return false;
  }
  response_end_passed_ = end_stream;
  Buffer::OwnedImpl buffer(data);
  encoder_callbacks_->injectEncodedDataToFilterChain(buffer, end_stream);
  return true;
}

void DynamicModuleHttpFilter::onAboveWriteBufferHighWatermark() {
  ASSERT(in_module_filter_ != nullptr);
  FilterChainCallbackScope filter_chain_scope(*this);
  HookScope hook_scope(*this);
  config_->on_http_filter_downstream_above_write_buffer_high_watermark_(thisAsVoidPtr(),
                                                                        in_module_filter_);
}

void DynamicModuleHttpFilter::onBelowWriteBufferLowWatermark() {
  ASSERT(in_module_filter_ != nullptr);
  FilterChainCallbackScope filter_chain_scope(*this);
  HookScope hook_scope(*this);
  config_->on_http_filter_downstream_below_write_buffer_low_watermark_(thisAsVoidPtr(),
                                                                       in_module_filter_);
}

void DynamicModuleHttpFilter::onUpstreamAboveWriteBufferHighWatermark() {
  // The filter unsubscribes when it is destroyed, even inside its own add, so this guard is
  // defensive. The downstream handlers above assert instead, as they did before this hook existed.
  if (in_module_filter_ == nullptr) {
    return;
  }
  FilterChainCallbackScope filter_chain_scope(*this);
  HookScope hook_scope(*this);
  config_->on_http_filter_upstream_above_write_buffer_high_watermark_(thisAsVoidPtr(),
                                                                      in_module_filter_);
}

void DynamicModuleHttpFilter::onUpstreamBelowWriteBufferLowWatermark() {
  if (in_module_filter_ == nullptr) {
    return;
  }
  FilterChainCallbackScope filter_chain_scope(*this);
  HookScope hook_scope(*this);
  config_->on_http_filter_upstream_below_write_buffer_low_watermark_(thisAsVoidPtr(),
                                                                     in_module_filter_);
}

envoy_dynamic_module_type_http_callout_init_result
DynamicModuleHttpFilter::startHttpStream(uint64_t* stream_id_out, absl::string_view cluster_name,
                                         Http::RequestMessagePtr&& message, bool end_stream,
                                         uint64_t timeout_milliseconds) {
  // A stream started after destroy() has drained the pending ones would never be reset.
  if (destroyed_) {
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }
  // Get the cluster.
  Upstream::ThreadLocalCluster* cluster =
      config_->cluster_manager_.getThreadLocalCluster(cluster_name);
  if (cluster == nullptr) {
    return envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound;
  }
  // Check required headers are present.
  if (!message->headers().Path() || !message->headers().Method() || !message->headers().Host()) {
    return envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders;
  }

  // Create the callback.
  const uint64_t callout_id = getNextCalloutId();
  auto callback =
      std::make_unique<DynamicModuleHttpFilter::HttpStreamCalloutCallback>(*this, callout_id);

  Http::AsyncClient::StreamOptions options;
  options.setTimeout(std::chrono::milliseconds(timeout_milliseconds));

  Http::AsyncClient::Stream* async_stream = cluster->httpAsyncClient().start(*callback, options);
  if (!async_stream) {
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }

  bool has_initial_body = message->body().length() > 0;
  if (has_initial_body) {
    async_stream->sendHeaders(message->headers(), false /* end_stream */);
    if (callback->cleaned_up_) {
      return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
    }
    async_stream->sendData(message->body(), end_stream);
    if (callback->cleaned_up_) {
      return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
    }
  } else {
    async_stream->sendHeaders(message->headers(), end_stream);
    if (callback->cleaned_up_) {
      return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
    }
  }

  // If no any initial failure happened, we can add the callback to the map and return success.
  // The callback will be responsible for cleaning up the stream when it's done.
  callback->stream_ = async_stream;
  callback->request_message_ = std::move(message);
  http_stream_callouts_.emplace(callout_id, std::move(callback));
  *stream_id_out = callout_id;

  return envoy_dynamic_module_type_http_callout_init_result_Success;
}

void DynamicModuleHttpFilter::resetHttpStream(uint64_t stream_id) {
  auto it = http_stream_callouts_.find(stream_id);
  if (it == http_stream_callouts_.end()) {
    return;
  }
  // Envoy reset the stream and has not reported it yet.
  if (it->second->stream_ == nullptr) {
    reportHttpStreamReset(stream_id);
    return;
  }
  it->second->reset_by_module_ = true;
  it->second->stream_->reset();
}

void DynamicModuleHttpFilter::reportHttpStreamReset(uint64_t stream_id) {
  auto it = http_stream_callouts_.find(stream_id);
  if (it == http_stream_callouts_.end()) {
    return;
  }
  // Get the async client callback out of the map first to ensure it's cleaned up when this function
  // returns.
  auto callback = std::move(it->second);
  http_stream_callouts_.erase(it);

  // Check if the filter is destroyed before we can invoke the callback.
  if (in_module_filter_ == nullptr || decoder_callbacks_ == nullptr) {
    return;
  }

  HookScope hook_scope(*this);
  config_->on_http_filter_http_stream_reset_(
      thisAsVoidPtr(), in_module_filter_, stream_id,
      envoy_dynamic_module_type_http_stream_reset_reason_LocalReset);
}

bool DynamicModuleHttpFilter::sendStreamData(uint64_t stream_id, Buffer::Instance& data,
                                             bool end_stream) {
  auto it = http_stream_callouts_.find(stream_id);
  if (it == http_stream_callouts_.end()) {
    return false;
  }
  // Envoy reset the stream and reports it later, so the data is dropped.
  if (it->second->stream_ == nullptr) {
    return true;
  }
  it->second->stream_->sendData(data, end_stream);
  return true;
}

bool DynamicModuleHttpFilter::sendStreamTrailers(uint64_t stream_id,
                                                 Http::RequestTrailerMapPtr trailers) {
  auto it = http_stream_callouts_.find(stream_id);
  if (it == http_stream_callouts_.end()) {
    return false;
  }
  // Envoy reset the stream and reports it later, so the trailers are dropped.
  if (it->second->stream_ == nullptr) {
    return true;
  }

  // Store the trailers in the callback to keep them alive, since AsyncStream stores a pointer.
  it->second->request_trailers_ = std::move(trailers);
  it->second->stream_->sendTrailers(*it->second->request_trailers_);
  return true;
}

void DynamicModuleHttpFilter::HttpStreamCalloutCallback::onHeaders(ResponseHeaderMapPtr&& headers,
                                                                   bool end_stream) {
  DynamicModuleHttpFilter& filter = filter_;
  const uint64_t callout_id = callout_id_;

  // Check if the filter is destroyed before the stream completes.
  // Also check if the stream is already cleaned up by onComplete or onReset or it haven't been
  // initialized successfully in startHttpStream.
  if (filter.in_module_filter_ == nullptr || stream_ == nullptr) {
    return;
  }

  absl::InlinedVector<envoy_dynamic_module_type_envoy_http_header, 16> headers_vector;
  headers_vector.reserve(headers->size());
  headers->iterate([&headers_vector](const Http::HeaderEntry& header) -> Http::HeaderMap::Iterate {
    headers_vector.emplace_back(envoy_dynamic_module_type_envoy_http_header{
        const_cast<char*>(header.key().getStringView().data()), header.key().getStringView().size(),
        const_cast<char*>(header.value().getStringView().data()),
        header.value().getStringView().size()});
    return Http::HeaderMap::Iterate::Continue;
  });

  DynamicModuleHttpFilter::HookScope hook_scope(filter);
  filter.config_->on_http_filter_http_stream_headers_(
      filter.thisAsVoidPtr(), filter.in_module_filter_, callout_id, headers_vector.data(),
      headers_vector.size(), end_stream);
}

void DynamicModuleHttpFilter::HttpStreamCalloutCallback::onData(Buffer::Instance& data,
                                                                bool end_stream) {
  DynamicModuleHttpFilter& filter = filter_;
  const uint64_t callout_id = callout_id_;

  // Check if the filter is destroyed before the stream completes.
  // Also check if the stream is already cleaned up by onComplete or onReset or it haven't been
  // initialized successfully in startHttpStream.
  if (filter.in_module_filter_ == nullptr || stream_ == nullptr) {
    return;
  }

  const uint64_t length = data.length();
  if (length > 0 || end_stream) {
    std::vector<envoy_dynamic_module_type_envoy_buffer> buffers;
    const auto& slices = data.getRawSlices();
    buffers.reserve(slices.size());
    for (const auto& slice : slices) {
      buffers.push_back({static_cast<char*>(slice.mem_), slice.len_});
    }
    DynamicModuleHttpFilter::HookScope hook_scope(filter);
    filter.config_->on_http_filter_http_stream_data_(filter.thisAsVoidPtr(),
                                                     filter.in_module_filter_, callout_id,
                                                     buffers.data(), buffers.size(), end_stream);
  }
}

void DynamicModuleHttpFilter::HttpStreamCalloutCallback::onTrailers(
    ResponseTrailerMapPtr&& trailers) {
  DynamicModuleHttpFilter& filter = filter_;
  const uint64_t callout_id = callout_id_;

  // Check if the filter is destroyed before the stream completes.
  // Also check if the stream is already cleaned up by onComplete or onReset or it haven't been
  // initialized successfully in startHttpStream.
  if (filter.in_module_filter_ == nullptr || stream_ == nullptr) {
    return;
  }

  absl::InlinedVector<envoy_dynamic_module_type_envoy_http_header, 16> trailers_vector;
  trailers_vector.reserve(trailers->size());
  trailers->iterate([&trailers_vector](
                        const Http::HeaderEntry& header) -> Http::HeaderMap::Iterate {
    trailers_vector.emplace_back(envoy_dynamic_module_type_envoy_http_header{
        const_cast<char*>(header.key().getStringView().data()), header.key().getStringView().size(),
        const_cast<char*>(header.value().getStringView().data()),
        header.value().getStringView().size()});
    return Http::HeaderMap::Iterate::Continue;
  });

  DynamicModuleHttpFilter::HookScope hook_scope(filter);
  filter_.config_->on_http_filter_http_stream_trailers_(
      filter.thisAsVoidPtr(), filter.in_module_filter_, callout_id, trailers_vector.data(),
      trailers_vector.size());
}

void DynamicModuleHttpFilter::HttpStreamCalloutCallback::onComplete() {
  // Avoid double cleanup if this callback was already handled.
  if (cleaned_up_) {
    return;
  }
  cleaned_up_ = true;

  DynamicModuleHttpFilter& filter = filter_;
  const uint64_t callout_id = callout_id_;

  // Get the async client callback out of the map first to ensure it's cleaned up when this function
  // returns.
  auto it = filter.http_stream_callouts_.find(callout_id);
  if (it == filter.http_stream_callouts_.end()) {
    return;
  }
  auto callback = std::move(it->second);
  filter.http_stream_callouts_.erase(it);

  // Any in map callback must have a non-null stream_, reset it.
  ASSERT(stream_ != nullptr);
  stream_ = nullptr;

  // Check if the filter is destroyed before we can invoke the callback.
  if (filter.in_module_filter_ == nullptr || filter.decoder_callbacks_ == nullptr) {
    return;
  }

  DynamicModuleHttpFilter::HookScope hook_scope(filter);
  filter.config_->on_http_filter_http_stream_complete_(filter.thisAsVoidPtr(),
                                                       filter.in_module_filter_, callout_id_);
}

void DynamicModuleHttpFilter::HttpStreamCalloutCallback::onReset() {
  // Avoid double cleanup if this callback was already handled.
  if (cleaned_up_) {
    return;
  }
  cleaned_up_ = true;

  DynamicModuleHttpFilter& filter = filter_;
  const uint64_t callout_id = callout_id_;

  if (!filter.http_stream_callouts_.contains(callout_id)) {
    return;
  }

  // Any in map callback must have a non-null stream_, reset it.
  ASSERT(stream_ != nullptr);
  stream_ = nullptr;

  // The module hears about a reset that it requested before its call returns.
  if (reset_by_module_) {
    filter.reportHttpStreamReset(callout_id);
    return;
  }

  // Check if the filter is destroyed before we can invoke the callback.
  if (filter.in_module_filter_ == nullptr || filter.decoder_callbacks_ == nullptr) {
    filter.http_stream_callouts_.erase(callout_id);
    return;
  }

  // This can run inside a cluster manager update, so report it from a posted callback. Until then
  // the stream stays in the map, so that a reset by the module still reaches it inline.
  filter.decoder_callbacks_->dispatcher().post(
      [weak_filter = filter.weak_from_this(), callout_id]() {
        DynamicModuleHttpFilterSharedPtr filter = weak_filter.lock();
        if (filter != nullptr) {
          filter->reportHttpStreamReset(callout_id);
        }
      });
}

Http::LocalErrorStatus
DynamicModuleHttpFilter::onLocalReply(const Http::StreamFilterBase::LocalReplyData& data) {
  if (!in_module_filter_ || config_->on_http_filter_local_reply_ == nullptr) {
    return Http::LocalErrorStatus::Continue;
  }
  HookScope hook_scope(*this);
  // The filter manager runs this hook with a local reply in progress, and asserts that no other
  // local reply starts under it, so the hook never nests.
  in_local_reply_hook_ = true;
  envoy_dynamic_module_type_envoy_buffer details_buffer{data.details_.data(), data.details_.size()};
  const envoy_dynamic_module_type_on_http_filter_local_reply_status status =
      config_->on_http_filter_local_reply_(thisAsVoidPtr(), in_module_filter_,
                                           static_cast<uint32_t>(data.code_), details_buffer,
                                           data.reset_imminent_);
  in_local_reply_hook_ = false;
  return static_cast<Http::LocalErrorStatus>(status);
}

void DynamicModuleHttpFilter::storeSocketOptionInt(
    int64_t level, int64_t name, envoy_dynamic_module_type_socket_option_state state,
    envoy_dynamic_module_type_socket_direction direction, int64_t value) {
  socket_options_.push_back(
      {level, name, state, direction, /*is_int=*/true, value, /*byte_value=*/std::string()});
}

void DynamicModuleHttpFilter::storeSocketOptionBytes(
    int64_t level, int64_t name, envoy_dynamic_module_type_socket_option_state state,
    envoy_dynamic_module_type_socket_direction direction, absl::string_view value) {
  socket_options_.push_back(
      {level, name, state, direction, /*is_int=*/false, /*int_value=*/0, std::string(value)});
}

bool DynamicModuleHttpFilter::tryGetSocketOptionInt(
    int64_t level, int64_t name, envoy_dynamic_module_type_socket_option_state state,
    envoy_dynamic_module_type_socket_direction direction, int64_t& value_out) const {
  // Iterate newest first so a re-set option returns its latest value.
  for (auto it = socket_options_.rbegin(); it != socket_options_.rend(); ++it) {
    const auto& opt = *it;
    if (opt.level == level && opt.name == name && opt.state == state &&
        opt.direction == direction && opt.is_int) {
      value_out = opt.int_value;
      return true;
    }
  }
  return false;
}

bool DynamicModuleHttpFilter::tryGetSocketOptionBytes(
    int64_t level, int64_t name, envoy_dynamic_module_type_socket_option_state state,
    envoy_dynamic_module_type_socket_direction direction, absl::string_view& value_out) const {
  // Iterate newest first so a re-set option returns its latest value.
  for (auto it = socket_options_.rbegin(); it != socket_options_.rend(); ++it) {
    const auto& opt = *it;
    if (opt.level == level && opt.name == name && opt.state == state &&
        opt.direction == direction && !opt.is_int) {
      value_out = opt.byte_value;
      return true;
    }
  }
  return false;
}

} // namespace HttpFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy

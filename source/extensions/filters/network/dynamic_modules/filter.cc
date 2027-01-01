#include "source/extensions/filters/network/dynamic_modules/filter.h"

#include "source/common/runtime/runtime_features.h"
#include "source/common/stream_info/stream_id_provider_impl.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace NetworkFilters {

namespace {

Network::FilterStatus
toEnvoyFilterStatus(envoy_dynamic_module_type_on_network_filter_data_status status) {
  switch (status) {
  case envoy_dynamic_module_type_on_network_filter_data_status_Continue:
    return Network::FilterStatus::Continue;
  case envoy_dynamic_module_type_on_network_filter_data_status_StopIteration:
    return Network::FilterStatus::StopIteration;
  }
  return Network::FilterStatus::Continue;
}

envoy_dynamic_module_type_network_connection_event
toAbiConnectionEvent(Network::ConnectionEvent event) {
  switch (event) {
  case Network::ConnectionEvent::RemoteClose:
    return envoy_dynamic_module_type_network_connection_event_RemoteClose;
  case Network::ConnectionEvent::LocalClose:
    return envoy_dynamic_module_type_network_connection_event_LocalClose;
  case Network::ConnectionEvent::Connected:
    return envoy_dynamic_module_type_network_connection_event_Connected;
  case Network::ConnectionEvent::ConnectedZeroRtt:
    return envoy_dynamic_module_type_network_connection_event_ConnectedZeroRtt;
  }
  return envoy_dynamic_module_type_network_connection_event_LocalClose;
}

} // namespace

DynamicModuleNetworkFilter::DynamicModuleNetworkFilter(
    DynamicModuleNetworkFilterConfigSharedPtr config)
    : config_(config), use_connection_event_drain_(Runtime::runtimeFeatureEnabled(
                           "envoy.reloadable_features.use_connection_event_drain")) {}

DynamicModuleNetworkFilter::~DynamicModuleNetworkFilter() { destroy(); }

void DynamicModuleNetworkFilter::initializeInModuleFilter() {
  in_module_filter_ = config_->on_network_filter_new_(config_->in_module_config_, thisAsVoidPtr());
}

void DynamicModuleNetworkFilter::destroy() {
  // Stop the schedulers before the destroy hook, which may join a module thread that is committing
  // an event. Setting destroyed_ first keeps a scheduler created by the hook inactive.
  destroyed_ = true;
  if (scheduler_target_ != nullptr) {
    scheduler_target_->clear();
  }
  // Cancel all pending HTTP callouts before destroying the filter.
  for (auto& callout : http_callouts_) {
    if (callout.second->request_ != nullptr) {
      callout.second->request_->cancel();
    }
  }
  http_callouts_.clear();

  if (in_module_filter_ != nullptr) {
    config_->on_network_filter_destroy_(in_module_filter_);
    in_module_filter_ = nullptr;
  }
  // The module may delete a timer after this point, so no timer may reach the filter any more.
  for (auto* timer : timers_) {
    timer->detach();
  }
  timers_.clear();
  // Clear the cached dispatcher so any concurrent foreign-thread `commit()` short-circuits.
  cached_dispatcher_.store(nullptr, std::memory_order_release);
}

const DynamicModuleSchedulerTargetSharedPtr<DynamicModuleNetworkFilter>&
DynamicModuleNetworkFilter::ensureSchedulerTarget() {
  if (scheduler_target_ == nullptr) {
    scheduler_target_ =
        std::make_shared<DynamicModuleSchedulerTarget<DynamicModuleNetworkFilter>>();
    // Otherwise initializeReadFilterCallbacks() initializes it, or it stays inactive after the
    // teardown.
    if (read_callbacks_ != nullptr && !destroyed_) {
      scheduler_target_->initialize(read_callbacks_->connection().dispatcher(), weak_from_this());
    }
  }
  return scheduler_target_;
}

void DynamicModuleNetworkFilter::initializeReadFilterCallbacks(
    Network::ReadFilterCallbacks& callbacks) {
  read_callbacks_ = &callbacks;
  cached_dispatcher_.store(&callbacks.connection().dispatcher(), std::memory_order_release);
  if (scheduler_target_ != nullptr && !destroyed_) {
    scheduler_target_->initialize(callbacks.connection().dispatcher(), weak_from_this());
  }

  worker_index_ = callbacks.connection().dispatcher().workerId().value_or(0);
  drain_type_ = Network::listenerDrainType(callbacks.connection());

  // Delay the in-module filter initialization until read callbacks are set
  // to allow accessing worker index during filter creation.
  initializeInModuleFilter();

  // Register for connection events.
  read_callbacks_->connection().addConnectionCallbacks(*this);
}

void DynamicModuleNetworkFilter::initializeWriteFilterCallbacks(
    Network::WriteFilterCallbacks& callbacks) {
  write_callbacks_ = &callbacks;
}

Network::FilterStatus DynamicModuleNetworkFilter::onNewConnection() {
  // A connection closed before this call raises no later close event to stop the flush timer.
  if (!config_->access_logs_.empty() && connection().state() == Network::Connection::State::Open) {
    startAccessLogs();
    // An access logger can close the connection while it writes the start record.
    if (connection().state() != Network::Connection::State::Open) {
      return Network::FilterStatus::StopIteration;
    }
  }
  HookScope hook_scope(*this);
  if (in_module_filter_ == nullptr) {
    if (read_callbacks_ != nullptr) {
      read_callbacks_->connection().close(Network::ConnectionCloseType::NoFlush);
    }
    return Network::FilterStatus::StopIteration;
  }
  new_connection_passed_to_module_ = true;
  // A read filter ahead of this one can stop iteration on the new connection, so the drain may
  // have been recorded before the module sees the connection. The posted event runs after this
  // hook returns.
  if (drain_event_.has_value()) {
    postDrainStarted();
  }
  auto status = config_->on_network_filter_new_connection_(thisAsVoidPtr(), in_module_filter_);
  return toEnvoyFilterStatus(status);
}

Network::FilterStatus DynamicModuleNetworkFilter::onData(Buffer::Instance& data, bool end_stream) {
  read_end_stream_seen_ |= end_stream;
  HookScope hook_scope(*this);
  if (in_module_filter_ == nullptr) {
    return Network::FilterStatus::Continue;
  }
  // Expose the read buffer only while the hook runs. The argument may be a transient injected
  // buffer, so it is cleared on return. Deferred access outside on_read resolves the connection
  // read buffer in currentReadBuffer().
  current_read_buffer_ = &data;
  auto status = config_->on_network_filter_read_(thisAsVoidPtr(), in_module_filter_, data.length(),
                                                 end_stream);
  current_read_buffer_ = nullptr;
  return toEnvoyFilterStatus(status);
}

Network::FilterStatus DynamicModuleNetworkFilter::onWrite(Buffer::Instance& data, bool end_stream) {
  write_end_stream_seen_ |= end_stream;
  HookScope hook_scope(*this);
  if (in_module_filter_ == nullptr) {
    return Network::FilterStatus::Continue;
  }
  // The write buffer is only valid for the duration of this call. The connection reuses or moves it
  // after on_write returns, so the pointer is restored when the call returns rather than cached for
  // asynchronous access.
  Buffer::Instance* previous_write_buffer = current_write_buffer_;
  current_write_buffer_ = &data;
  auto status = config_->on_network_filter_write_(thisAsVoidPtr(), in_module_filter_, data.length(),
                                                  end_stream);
  current_write_buffer_ = previous_write_buffer;
  return toEnvoyFilterStatus(status);
}

void DynamicModuleNetworkFilter::onEvent(Network::ConnectionEvent event) {
  if (!config_->access_logs_.empty() && (event == Network::ConnectionEvent::RemoteClose ||
                                         event == Network::ConnectionEvent::LocalClose)) {
    connection().streamInfo().downstreamTiming().onDownstreamConnectionEnd(
        connection().dispatcher().timeSource());
    // The filter can outlive the connection, so the timer is destroyed here on the worker.
    access_log_flush_timer_.reset();
  }
  if (event == Network::ConnectionEvent::RemoteClose ||
      event == Network::ConnectionEvent::LocalClose) {
    // Nothing more can be written once the connection has closed, and the filter can outlive it,
    // so a pending delivery is cancelled here on the worker. The module can close the connection
    // from inside that delivery, so this can destroy the callback that is running. That is safe
    // because deliverWriteBufferDrained() touches nothing of the callback after the module returns.
    write_buffer_drained_callback_.reset();
  }
  HookScope hook_scope(*this);
  if (in_module_filter_ == nullptr) {
    return;
  }
  config_->on_network_filter_event_(thisAsVoidPtr(), in_module_filter_,
                                    toAbiConnectionEvent(event));
}

void DynamicModuleNetworkFilter::log(const Formatter::Context& log_context,
                                     const StreamInfo::StreamInfo& stream_info) {
  for (const AccessLog::InstanceSharedPtr& access_log : config_->access_logs_) {
    access_log->log(log_context, stream_info);
  }
}

void DynamicModuleNetworkFilter::flushAccessLog(AccessLog::AccessLogType access_log_type) {
  if (config_->access_logs_.empty()) {
    return;
  }
  const StreamInfo::StreamInfo& stream_info = connection().streamInfo();
  const Formatter::Context log_context{nullptr, nullptr, nullptr, {}, access_log_type};
  log(log_context, stream_info);
  if (access_log_type != AccessLog::AccessLogType::TcpPeriodic) {
    return;
  }
  const SystemTime now = connection().dispatcher().timeSource().systemTime();
  if (const StreamInfo::BytesMeterSharedPtr& meter = stream_info.getDownstreamBytesMeter();
      meter != nullptr) {
    meter->takeDownstreamPeriodicLoggingSnapshot(now);
  }
  if (const StreamInfo::BytesMeterSharedPtr& meter = stream_info.getUpstreamBytesMeter();
      meter != nullptr) {
    meter->takeDownstreamPeriodicLoggingSnapshot(now);
  }
}

void DynamicModuleNetworkFilter::startAccessLogs() {
  StreamInfo::StreamInfo& stream_info = connection().streamInfo();
  if (!stream_info.getStreamIdProvider().has_value()) {
    stream_info.setStreamIdProvider(
        std::make_shared<StreamInfo::StreamIdProviderImpl>(config_->random_generator_->uuid()));
  }
  if (config_->access_log_flush_interval_.has_value()) {
    access_log_flush_timer_ =
        connection().dispatcher().createTimer([this]() -> void { onAccessLogFlushInterval(); });
    access_log_flush_timer_->enableTimer(*config_->access_log_flush_interval_);
  }
  if (config_->flush_access_log_on_start_) {
    flushAccessLog(AccessLog::AccessLogType::TcpConnectionStart);
  }
}

void DynamicModuleNetworkFilter::onAccessLogFlushInterval() {
  flushAccessLog(AccessLog::AccessLogType::TcpPeriodic);
  // An access logger can close the connection, which destroys the timer.
  if (access_log_flush_timer_ != nullptr) {
    access_log_flush_timer_->enableTimer(*config_->access_log_flush_interval_);
  }
}

void DynamicModuleNetworkFilter::onScheduled(uint64_t event_id) {
  HookScope hook_scope(*this);
  if (in_module_filter_ != nullptr && config_->on_network_filter_scheduled_ != nullptr) {
    config_->on_network_filter_scheduled_(thisAsVoidPtr(), in_module_filter_, event_id);
  }
}

void DynamicModuleNetworkFilter::onAboveWriteBufferHighWatermark() {
  HookScope hook_scope(*this);
  if (in_module_filter_ == nullptr ||
      config_->on_network_filter_above_write_buffer_high_watermark_ == nullptr) {
    return;
  }
  config_->on_network_filter_above_write_buffer_high_watermark_(thisAsVoidPtr(), in_module_filter_);
}

void DynamicModuleNetworkFilter::onBelowWriteBufferLowWatermark() {
  HookScope hook_scope(*this);
  if (in_module_filter_ == nullptr ||
      config_->on_network_filter_below_write_buffer_low_watermark_ == nullptr) {
    return;
  }
  config_->on_network_filter_below_write_buffer_low_watermark_(thisAsVoidPtr(), in_module_filter_);
}

void DynamicModuleNetworkFilter::onDrain(Network::ConnectionDrainEvent drain_event) {
  // With the runtime feature off, shouldDrainClose() polls the drain decision, which can still be
  // false when the event arrives, since a listener drain notifies the workers before it starts the
  // drain sequence, and a listener drain never reaches an FCDS filter chain's decision. So the
  // event is dropped, as the HTTP connection manager drops it.
  if (!use_connection_event_drain_ || drain_event_.has_value()) {
    ENVOY_CONN_LOG(debug, "dynamic module network filter ignored a drain notification",
                   connection());
    return;
  }
  ENVOY_CONN_LOG(debug, "dynamic module network filter recorded a drain notification",
                 connection());
  drain_event_ = drain_event;
  // Until the module has seen the new connection, onNewConnection() posts the event instead.
  if (new_connection_passed_to_module_) {
    postDrainStarted();
  }
}

void DynamicModuleNetworkFilter::postDrainStarted() {
  if (config_->on_network_filter_drain_started_ == nullptr) {
    return;
  }
  connection().dispatcher().post([weak_filter = weak_from_this()]() {
    DynamicModuleNetworkFilterSharedPtr filter = weak_filter.lock();
    if (filter == nullptr || filter->in_module_filter_ == nullptr) {
      return;
    }
    if (filter->connection().state() != Network::Connection::State::Open) {
      ENVOY_CONN_LOG(debug, "dropped the drain started event of a connection that is not open",
                     filter->connection());
      return;
    }
    ENVOY_CONN_LOG(debug, "delivering the drain started event to the dynamic module",
                   filter->connection());
    HookScope hook_scope(*filter);
    filter->config_->on_network_filter_drain_started_(filter->thisAsVoidPtr(),
                                                      filter->in_module_filter_);
  });
}

bool DynamicModuleNetworkFilter::shouldDrainClose() {
  if (!use_connection_event_drain_) {
    return config_->drain_decision_->drainClose(config_->drain_close_scope_);
  }
  return Network::shouldDrainClose(*config_->server_context_, drain_type_, drain_event_,
                                   Network::ExchangeDrainCloseRampFactor);
}

std::chrono::milliseconds
DynamicModuleNetworkFilter::proactiveDrainDelay(std::chrono::milliseconds grace_period) {
  if (!drain_event_.has_value()) {
    return std::chrono::milliseconds(0);
  }
  return Network::proactiveDrainDelay(*config_->server_context_, *drain_event_, grace_period,
                                      Network::ProactiveDrainWindowStartFactor);
}

bool DynamicModuleNetworkFilter::enableWriteBufferDrainedEvents() {
  if (read_callbacks_ == nullptr) {
    return false;
  }
  // A connection that reports its write buffer is one whose writes go through it, so it also
  // raises bytes-sent callbacks. QUIC reports none, and its addBytesSentCallback is unsupported.
  if (!connection().writeBufferLength().has_value()) {
    return false;
  }
  if (write_buffer_drained_events_enabled_) {
    return true;
  }
  write_buffer_drained_events_enabled_ = true;
  // The filter owns the callback and resets it on close, so it never runs after the filter is gone.
  write_buffer_drained_callback_ = connection().dispatcher().createSchedulableCallback(
      [this]() { deliverWriteBufferDrained(); });
  // The connection keeps its bytes-sent callbacks for its whole life, so the callback holds the
  // filter weakly and unregisters itself once the filter is gone.
  connection().addBytesSentCallback([weak_filter = weak_from_this()](uint64_t) {
    auto filter = weak_filter.lock();
    if (filter == nullptr || filter->isDestroyed()) {
      return false;
    }
    filter->scheduleWriteBufferDrained();
    return true;
  });
  return true;
}

void DynamicModuleNetworkFilter::scheduleWriteBufferDrained() {
  if (write_buffer_drained_callback_ == nullptr) {
    return;
  }
  const std::optional<uint64_t> buffered = connection().writeBufferLength();
  if (!buffered.has_value() || *buffered != 0) {
    return;
  }
  // Bytes-sent callbacks run on Envoy's write path, which can be nested inside one of this
  // filter's hooks: for example, start_downstream_secure_transport called from on_read flushes the
  // clear-text bytes first. Calling the module there would enter it again while that hook is still
  // running, so the event is delivered from the dispatcher once the current call stack returns.
  write_buffer_drained_callback_->scheduleCallbackCurrentIteration();
}

void DynamicModuleNetworkFilter::deliverWriteBufferDrained() {
  // The connection can have started closing, ended in both directions, or taken more bytes since
  // the delivery was scheduled. A FlushWrite or FlushWriteAndDelay close leaves it Closing; a
  // NoFlush close, a peer reset and a transport socket close reset the callback when the connection
  // raises its close event. A connection whose two directions have both ended can still be Open
  // until it closes, so the end of stream this filter saw each way is checked too. Those flags see
  // only what reaches this filter: if a read filter ahead of it stops iteration on the read that
  // ends the stream, the delivery can still run once just before the close.
  if (isDestroyed() || read_callbacks_ == nullptr ||
      connection().state() != Network::Connection::State::Open ||
      (read_end_stream_seen_ && write_end_stream_seen_)) {
    return;
  }
  const std::optional<uint64_t> buffered = connection().writeBufferLength();
  if (!buffered.has_value() || *buffered != 0) {
    // A later write that empties the buffer schedules the delivery again.
    return;
  }
  onWriteBufferDrained();
}

void DynamicModuleNetworkFilter::onWriteBufferDrained() {
  HookScope hook_scope(*this);
  if (in_module_filter_ == nullptr || config_->on_network_filter_write_buffer_drained_ == nullptr) {
    return;
  }
  config_->on_network_filter_write_buffer_drained_(thisAsVoidPtr(), in_module_filter_);
}

DynamicModuleNetworkFilterTimer* DynamicModuleNetworkFilter::createTimer() {
  if (destroyed_ || read_callbacks_ == nullptr) {
    return nullptr;
  }
  auto* timer_wrapper = new DynamicModuleNetworkFilterTimer(this);
  // The wrapper is allocated first so the callback can capture its stable heap address.
  timer_wrapper->setTimer(read_callbacks_->connection().dispatcher().createTimer([timer_wrapper]() {
    // A detached timer is disarmed, so the filter is live whenever this runs.
    if (auto* filter = timer_wrapper->filter(); filter != nullptr) {
      filter->onTimerFired(*timer_wrapper);
    }
  }));
  timers_.insert(timer_wrapper);
  return timer_wrapper;
}

void DynamicModuleNetworkFilter::onTimerFired(DynamicModuleNetworkFilterTimer& timer) {
  HookScope hook_scope(*this);
  if (in_module_filter_ == nullptr || config_->on_network_filter_timer_fired_ == nullptr) {
    return;
  }
  timer.beginFiring();
  config_->on_network_filter_timer_fired_(thisAsVoidPtr(), in_module_filter_,
                                          static_cast<void*>(&timer));
  if (timer.endFiring()) {
    delete &timer;
  }
}

void DynamicModuleNetworkFilter::continueReading() {
  if (read_callbacks_ != nullptr) {
    read_callbacks_->continueReading();
  }
}

void DynamicModuleNetworkFilter::close(Network::ConnectionCloseType close_type) {
  if (read_callbacks_ != nullptr) {
    read_callbacks_->connection().close(close_type);
  }
}

void DynamicModuleNetworkFilter::write(Buffer::Instance& data, bool end_stream) {
  if (read_callbacks_ != nullptr) {
    read_callbacks_->connection().write(data, end_stream);
  }
}

void DynamicModuleNetworkFilter::storeSocketOptionInt(
    int64_t level, int64_t name, envoy_dynamic_module_type_socket_option_state state,
    int64_t value) {
  socket_options_.push_back(
      StoredSocketOption{level, name, state, /*is_int=*/true, value, std::string()});
}

void DynamicModuleNetworkFilter::storeSocketOptionBytes(
    int64_t level, int64_t name, envoy_dynamic_module_type_socket_option_state state,
    absl::string_view value) {
  socket_options_.push_back(StoredSocketOption{level, name, state, /*is_int=*/false,
                                               /*int_value=*/0,
                                               std::string(value.data(), value.size())});
}

bool DynamicModuleNetworkFilter::tryGetSocketOptionInt(
    int64_t level, int64_t name, envoy_dynamic_module_type_socket_option_state state,
    int64_t& value_out) const {
  // Iterate newest first so a re-set option returns its latest value.
  for (auto it = socket_options_.rbegin(); it != socket_options_.rend(); ++it) {
    const auto& opt = *it;
    if (opt.is_int && opt.level == level && opt.name == name && opt.state == state) {
      value_out = opt.int_value;
      return true;
    }
  }
  return false;
}

bool DynamicModuleNetworkFilter::tryGetSocketOptionBytes(
    int64_t level, int64_t name, envoy_dynamic_module_type_socket_option_state state,
    absl::string_view& value_out) const {
  // Iterate newest first so a re-set option returns its latest value.
  for (auto it = socket_options_.rbegin(); it != socket_options_.rend(); ++it) {
    const auto& opt = *it;
    if (!opt.is_int && opt.level == level && opt.name == name && opt.state == state) {
      value_out = opt.byte_value;
      return true;
    }
  }
  return false;
}

void DynamicModuleNetworkFilter::copySocketOptions(
    envoy_dynamic_module_type_socket_option* options_out, size_t options_size,
    size_t& options_written) const {
  options_written = 0;
  for (const auto& opt : socket_options_) {
    if (options_written >= options_size) {
      break;
    }
    auto& out = options_out[options_written];
    out.level = opt.level;
    out.name = opt.name;
    out.state = opt.state;
    if (opt.is_int) {
      out.value_type = envoy_dynamic_module_type_socket_option_value_type_Int;
      out.int_value = opt.int_value;
      out.byte_value.ptr = nullptr;
      out.byte_value.length = 0;
    } else {
      out.value_type = envoy_dynamic_module_type_socket_option_value_type_Bytes;
      out.int_value = 0;
      out.byte_value.ptr = opt.byte_value.data();
      out.byte_value.length = opt.byte_value.size();
    }
    ++options_written;
  }
}

envoy_dynamic_module_type_http_callout_init_result DynamicModuleNetworkFilter::sendHttpCallout(
    uint64_t* callout_id_out, absl::string_view cluster_name, Http::RequestMessagePtr&& message,
    uint64_t timeout_milliseconds) {
  Upstream::ThreadLocalCluster* cluster =
      config_->cluster_manager_.getThreadLocalCluster(cluster_name);
  if (!cluster) {
    return envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound;
  }
  Http::AsyncClient::RequestOptions options;
  options.setTimeout(std::chrono::milliseconds(timeout_milliseconds));

  // Prepare the callback and the ID.
  const uint64_t callout_id = getNextCalloutId();
  auto http_callout_callback = std::make_unique<DynamicModuleNetworkFilter::HttpCalloutCallback>(
      shared_from_this(), callout_id);
  DynamicModuleNetworkFilter::HttpCalloutCallback& callback = *http_callout_callback;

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

void DynamicModuleNetworkFilter::HttpCalloutCallback::onSuccess(
    const Http::AsyncClient::Request&, Http::ResponseMessagePtr&& response) {
  // Copy the filter shared_ptr and callout id to the local scope since
  // on_network_filter_http_callout_done_ might cause destruction of the filter. That eventually
  // ends up deallocating this callback itself.
  DynamicModuleNetworkFilterSharedPtr filter = filter_.lock();
  uint64_t callout_id = callout_id_;
  // request_ is set only after the async client accepts the callout. Gating on it avoids a
  // reentrant module call when send completes the callout inline, which is already reported by the
  // return code.
  if (!filter || !filter->in_module_filter_ ||
      !filter->config_->on_network_filter_http_callout_done_ || request_ == nullptr) {
    return;
  }

  absl::InlinedVector<envoy_dynamic_module_type_envoy_http_header, 16> headers_vector;
  headers_vector.reserve(response->headers().size());
  response->headers().iterate(
      [&headers_vector](const Http::HeaderEntry& header) -> Http::HeaderMap::Iterate {
        headers_vector.emplace_back(envoy_dynamic_module_type_envoy_http_header{
            .key_ptr = const_cast<char*>(header.key().getStringView().data()),
            .key_length = header.key().getStringView().size(),
            .value_ptr = const_cast<char*>(header.value().getStringView().data()),
            .value_length = header.value().getStringView().size()});
        return Http::HeaderMap::Iterate::Continue;
      });

  absl::InlinedVector<envoy_dynamic_module_type_envoy_buffer, 16> body_chunks_vector;
  const Buffer::Instance& body = response->body();
  for (const Buffer::RawSlice& slice : body.getRawSlices()) {
    body_chunks_vector.emplace_back(
        envoy_dynamic_module_type_envoy_buffer{static_cast<const char*>(slice.mem_), slice.len_});
  }

  DynamicModuleNetworkFilter::HookScope hook_scope(*filter);
  filter->config_->on_network_filter_http_callout_done_(
      filter->thisAsVoidPtr(), filter->in_module_filter_, callout_id,
      envoy_dynamic_module_type_http_callout_result_Success, headers_vector.data(),
      headers_vector.size(), body_chunks_vector.data(), body_chunks_vector.size());

  // Remove the callout from the map.
  filter->http_callouts_.erase(callout_id);
}

void DynamicModuleNetworkFilter::HttpCalloutCallback::onFailure(
    const Http::AsyncClient::Request&, Http::AsyncClient::FailureReason reason) {
  // Copy the filter shared_ptr and callout id to the local scope since removing the callout below
  // frees this callback.
  DynamicModuleNetworkFilterSharedPtr filter = filter_.lock();
  uint64_t callout_id = callout_id_;
  // request_ is set only after the async client accepts the callout. Gating on it avoids a
  // reentrant module call when send fails the callout inline, which is already reported by the
  // return code.
  if (!filter || !filter->in_module_filter_ ||
      !filter->config_->on_network_filter_http_callout_done_ || request_ == nullptr) {
    return;
  }

  envoy_dynamic_module_type_http_callout_result result =
      envoy_dynamic_module_type_http_callout_result_Reset;
  switch (reason) {
  case Http::AsyncClient::FailureReason::Reset:
    result = envoy_dynamic_module_type_http_callout_result_Reset;
    break;
  case Http::AsyncClient::FailureReason::ExceedResponseBufferLimit:
    result = envoy_dynamic_module_type_http_callout_result_ExceedResponseBufferLimit;
    break;
  }

  // This can run inside a cluster manager update, so report it from a posted callback.
  filter->dispatcher()->post([weak_filter = filter_, callout_id, result]() {
    DynamicModuleNetworkFilterSharedPtr filter = weak_filter.lock();
    if (filter == nullptr || filter->in_module_filter_ == nullptr) {
      return;
    }
    DynamicModuleNetworkFilter::HookScope hook_scope(*filter);
    filter->config_->on_network_filter_http_callout_done_(filter->thisAsVoidPtr(),
                                                          filter->in_module_filter_, callout_id,
                                                          result, nullptr, 0, nullptr, 0);
  });

  // Remove the callout from the map.
  filter->http_callouts_.erase(callout_id);
}

} // namespace NetworkFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy

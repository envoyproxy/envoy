#include "source/extensions/filters/network/ext_proc/ext_proc.h"

#include "source/common/runtime/runtime_features.h"
#include "source/extensions/filters/network/well_known_names.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace ExtProc {

MessageTimeoutManager::MessageTimeoutManager(NetworkExtProcFilter& filter,
                                             Event::Dispatcher& dispatcher)
    : filter_(filter), read_timer_(dispatcher.createTimer([this]() -> void { onTimeout(true); })),
      write_timer_(dispatcher.createTimer([this]() -> void { onTimeout(false); })) {}

void MessageTimeoutManager::startTimer(bool is_read) {
  const auto timeout = filter_.getMessageTimeout();
  if (timeout.count() == 0) {
    // Zero timeout means no timeout
    return;
  }

  if (is_read) {
    ENVOY_LOG(debug, "Starting read message timer with timeout {} ms", timeout.count());
    read_timer_->enableTimer(timeout);
    read_timer_active_ = true;
  } else {
    ENVOY_LOG(debug, "Starting write message timer with timeout {} ms", timeout.count());
    write_timer_->enableTimer(timeout);
    write_timer_active_ = true;
  }
}

void MessageTimeoutManager::stopTimer(bool is_read) {
  if (is_read && read_timer_active_) {
    ENVOY_LOG(debug, "Stopping read message timer");
    read_timer_->disableTimer();
    read_timer_active_ = false;
  } else if (!is_read && write_timer_active_) {
    ENVOY_LOG(debug, "Stopping write message timer");
    write_timer_->disableTimer();
    write_timer_active_ = false;
  }
}

void MessageTimeoutManager::stopAllTimers() {
  stopTimer(true);  // Stop read timer
  stopTimer(false); // Stop write timer
}

void MessageTimeoutManager::onTimeout(bool is_read) {
  ENVOY_LOG(warn, "{} message timeout occurred", is_read ? "Read" : "Write");
  filter_.handleMessageTimeout(is_read);
}

void NetworkExtProcLoggingInfo::recordGrpcCall(std::chrono::microseconds latency,
                                               Grpc::Status::GrpcStatus call_status,
                                               bool is_read_direction) {
  DirectionalStats& stats = is_read_direction ? read_stats_ : write_stats_;

  // Update counters.
  stats.grpc_calls_++;
  if (call_status != Grpc::Status::WellKnownGrpcStatus::Ok) {
    stats.grpc_errors_++;
  }

  stats.total_latency_ += latency;
  stats.max_latency_ = std::max(stats.max_latency_, latency);
  stats.min_latency_ = std::min(stats.min_latency_, latency);
  last_call_status_ = call_status;
}

void NetworkExtProcLoggingInfo::addBytesProcessed(uint64_t bytes, bool is_read_direction) {
  DirectionalStats& stats = is_read_direction ? read_stats_ : write_stats_;
  stats.bytes_processed_ += bytes;
  stats.message_count_++;
}

void NetworkExtProcLoggingInfo::setConnectionInfo(const Network::Connection* connection) {
  if (connection == nullptr) {
    return;
  }

  const auto& remote_address = connection->connectionInfoProvider().remoteAddress();
  if (remote_address != nullptr) {
    peer_address_ = remote_address->asString();
  }

  const auto& local_address = connection->connectionInfoProvider().localAddress();
  if (local_address != nullptr) {
    local_address_ = local_address->asString();
  }
}

Config::Config(
    const envoy::extensions::filters::network::ext_proc::v3::NetworkExternalProcessor& config,
    Stats::Scope& scope, Extensions::Filters::Common::Expr::BuilderInstanceSharedConstPtr builder,
    const LocalInfo::LocalInfo* local_info, absl::Status& creation_status)
    : failure_mode_allow_(config.failure_mode_allow()), processing_mode_(config.processing_mode()),
      grpc_service_(config.grpc_service()),
      untyped_forwarding_namespaces_(
          config.metadata_options().forwarding_namespaces().untyped().begin(),
          config.metadata_options().forwarding_namespaces().untyped().end()),
      typed_forwarding_namespaces_(
          config.metadata_options().forwarding_namespaces().typed().begin(),
          config.metadata_options().forwarding_namespaces().typed().end()),
      untyped_receiving_namespaces_(
          config.metadata_options().receiving_namespaces().untyped().begin(),
          config.metadata_options().receiving_namespaces().untyped().end()),
      send_once_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(config.metadata_options(), send_once, false)),
      stats_(generateStats(config.stat_prefix(), scope)),
      message_timeout_(std::chrono::milliseconds(
          PROTOBUF_GET_MS_OR_DEFAULT(config, message_timeout, DefaultMessageTimeoutMs))),
      expression_manager_(builder, local_info, config.connection_attributes(), creation_status),
      lock_step_(config.lock_step()) {}

Config::Config(
    const envoy::extensions::filters::network::ext_proc::v3::NetworkExternalProcessor& config,
    Stats::Scope& scope)
    : Config(config, scope, nullptr, nullptr, []() -> absl::Status& {
        static absl::Status* status = new absl::Status(absl::OkStatus());
        return *status;
      }()) {}

NetworkExtProcFilter::NetworkExtProcFilter(ConfigConstSharedPtr config,
                                           ExternalProcessorClientPtr&& client)
    : config_(config), stats_(config->stats()), client_(std::move(client)),
      config_with_hash_key_(config_->grpcService()), downstream_callbacks_(*this) {}

NetworkExtProcFilter::~NetworkExtProcFilter() { closeStream(); }

void NetworkExtProcFilter::initializeLoggingInfo() {
  if (read_callbacks_ == nullptr) {
    return;
  }

  const Envoy::StreamInfo::FilterStateSharedPtr& filter_state =
      read_callbacks_->connection().streamInfo().filterState();

  if (!filter_state->hasData<NetworkExtProcLoggingInfo>(
          NetworkFilterNames::get().NetworkExternalProcessor)) {
    filter_state->setData(NetworkFilterNames::get().NetworkExternalProcessor,
                          std::make_shared<NetworkExtProcLoggingInfo>(),
                          Envoy::StreamInfo::FilterState::LifeSpan::Connection);
  }

  logging_info_ = filter_state->getDataMutable<NetworkExtProcLoggingInfo>(
      NetworkFilterNames::get().NetworkExternalProcessor);
  if (logging_info_ != nullptr) {
    logging_info_->setConnectionInfo(&read_callbacks_->connection());
  }
}

void NetworkExtProcFilter::initializeReadFilterCallbacks(Network::ReadFilterCallbacks& callbacks) {
  read_callbacks_ = &callbacks;
  read_callbacks_->connection().addConnectionCallbacks(downstream_callbacks_);

  if (!timeout_manager_) {
    timeout_manager_ =
        std::make_unique<MessageTimeoutManager>(*this, read_callbacks_->connection().dispatcher());
  }

  initializeLoggingInfo();
}

void NetworkExtProcFilter::initializeWriteFilterCallbacks(
    Network::WriteFilterCallbacks& callbacks) {
  write_callbacks_ = &callbacks;
}

Network::FilterStatus NetworkExtProcFilter::onNewConnection() {
  ENVOY_CONN_LOG(debug, "ext_proc: new connection", read_callbacks_->connection());
  return Network::FilterStatus::Continue;
}

Network::FilterStatus NetworkExtProcFilter::onData(Buffer::Instance& data, bool end_stream) {
  ENVOY_CONN_LOG(debug, "ext_proc: received {} bytes of data, end stream={}",
                 read_callbacks_->connection(), data.length(), end_stream);

  if (config_->processingMode().process_read() == ProcessingMode::SKIP) {
    return Network::FilterStatus::Continue;
  }

  if (maybeBufferData(data, end_stream, /*is_read=*/true)) {
    return Network::FilterStatus::StopIteration;
  }

  StreamOpenState state = openStream();
  if (state != StreamOpenState::Ok) {
    return (state == StreamOpenState::Error) ? handleStreamError()
                                             : Network::FilterStatus::Continue;
  }
  sendRequest(data, end_stream, /*is_read=*/true);
  return Network::FilterStatus::StopIteration;
}

Network::FilterStatus NetworkExtProcFilter::onWrite(Buffer::Instance& data, bool end_stream) {
  ENVOY_CONN_LOG(debug, "ext_proc: writing {} bytes of data, end stream={}",
                 write_callbacks_->connection(), data.length(), end_stream);

  if (config_->processingMode().process_write() == ProcessingMode::SKIP) {
    return Network::FilterStatus::Continue;
  }

  if (maybeBufferData(data, end_stream, /*is_read=*/false)) {
    return Network::FilterStatus::StopIteration;
  }

  StreamOpenState state = openStream();
  if (state != StreamOpenState::Ok) {
    return (state == StreamOpenState::Error) ? handleStreamError()
                                             : Network::FilterStatus::Continue;
  }

  sendRequest(data, end_stream, /*is_read=*/false);
  return Network::FilterStatus::StopIteration;
}

void NetworkExtProcFilter::onDownstreamEvent(Network::ConnectionEvent event) {
  if (event == Network::ConnectionEvent::LocalClose ||
      event == Network::ConnectionEvent::RemoteClose) {
    closeStream();
  }
}

Network::FilterStatus NetworkExtProcFilter::handleStreamError() {
  ENVOY_CONN_LOG(debug, "Stream error encountered with failure_mode_allow: {}",
                 read_callbacks_->connection(), config_->failureModeAllow());

  processing_complete_ = true;
  closeStream();

  if (config_->failureModeAllow()) {
    // In failure allow mode, continue processing despite stream errors
    stats_.failure_mode_allowed_.inc();
    return Network::FilterStatus::Continue;
  } else {
    // In strict mode, close the connection and stop processing
    closeConnection("ext_proc_stream_error", Network::ConnectionCloseType::FlushWrite);
    return Network::FilterStatus::StopIteration;
  }
}

void NetworkExtProcFilter::updateCloseCallbackStatus(bool enable, bool is_read) {
  if (is_read) {
    if (enable) {
      disable_count_read_++;
      read_callbacks_->disableClose(true);
    } else if (disable_count_read_ > 0) {
      disable_count_read_--;
      if (disable_count_read_ == 0) {
        read_callbacks_->disableClose(false);
      }
    }
  } else {
    if (enable) {
      disable_count_write_++;
      write_callbacks_->disableClose(true);
    } else if (disable_count_write_ > 0) {
      disable_count_write_--;
      if (disable_count_write_ == 0) {
        write_callbacks_->disableClose(false);
      }
    }
  }
}

NetworkExtProcFilter::StreamOpenState NetworkExtProcFilter::openStream() {
  if (processing_complete_) {
    ENVOY_CONN_LOG(debug, "Processing already completed, skipping stream creation",
                   read_callbacks_->connection());
    return StreamOpenState::IgnoreError;
  }

  if (stream_ != nullptr) {
    return StreamOpenState::Ok;
  }

  ENVOY_CONN_LOG(debug, "Creating new gRPC stream to external processor",
                 read_callbacks_->connection());

  Http::AsyncClient::ParentContext grpc_context;
  grpc_context.stream_info = &read_callbacks_->connection().streamInfo();

  auto options = Http::AsyncClient::StreamOptions()
                     .setParentContext(grpc_context)
                     .setBufferBodyForRetry(config_->grpcService().has_retry_policy());

  ExternalProcessorStreamPtr stream_object =
      client_->start(*this, config_with_hash_key_, options, watermark_callbacks_);

  if (stream_object == nullptr) {
    ENVOY_CONN_LOG(debug, "Failed to create gRPC stream to external processor",
                   read_callbacks_->connection());
    stats_.stream_open_failures_.inc();
    return StreamOpenState::Error;
  }

  stream_ = std::move(stream_object);
  stats_.streams_started_.inc();
  return StreamOpenState::Ok;
}

void NetworkExtProcFilter::handleMessageTimeout(bool is_read) {
  ENVOY_CONN_LOG(warn, "{} message timeout occurred", read_callbacks_->connection(),
                 is_read ? "Read" : "Write");

  stats_.message_timeouts_.inc();
  processing_complete_ = true;

  // Handle timeout based on failure mode
  if (config_->failureModeAllow()) {
    ENVOY_CONN_LOG(debug, "Message timeout with failure_mode_allow=true, continuing",
                   read_callbacks_->connection());
    stats_.failure_mode_allowed_.inc();
    flushRetainedData();
    closeStream();
  } else {
    ENVOY_CONN_LOG(info, "Message timeout with failure_mode_allow=false, closing connection",
                   read_callbacks_->connection());
    closeConnection("ext_proc_message_timeout", Network::ConnectionCloseType::FlushWrite);
  }
}

const std::chrono::milliseconds& NetworkExtProcFilter::getMessageTimeout() {
  return config_->messageTimeout();
}

void NetworkExtProcFilter::sendRequest(Buffer::Instance& data, bool end_stream, bool is_read) {
  if (stream_ == nullptr) {
    ENVOY_CONN_LOG(debug, "Cannot send request: stream is null", read_callbacks_->connection());
    return;
  }

  ENVOY_CONN_LOG(debug, "Sending {} bytes of {} data, end_stream={}", read_callbacks_->connection(),
                 data.length(), is_read ? "read" : "write", end_stream);

  // Prevent connection close while waiting for processor response
  updateCloseCallbackStatus(true, is_read);

  if (logging_info_ != nullptr) {
    logging_info_->addBytesProcessed(data.length(), is_read);
  }

  // Prepare the request message
  ProcessingRequest request;
  addDynamicMetadata(request);
  addAttributes(request);

  if (is_read) {
    auto* read_data = request.mutable_read_data();
    read_data->set_data(data.toString());
    read_data->set_end_of_stream(end_stream);
    stats_.read_data_sent_.inc();
    read_pending_ = true;
    read_call_start_time_ = read_callbacks_->connection().dispatcher().timeSource().monotonicTime();
  } else {
    auto* write_data = request.mutable_write_data();
    write_data->set_data(data.toString());
    write_data->set_end_of_stream(end_stream);
    stats_.write_data_sent_.inc();
    write_pending_ = true;
    write_call_start_time_ =
        read_callbacks_->connection().dispatcher().timeSource().monotonicTime();
  }

  // Start timeout for this specific direction
  if (timeout_manager_) {
    timeout_manager_->startTimer(is_read);
  }

  // Take the data out of the filter chain before sending, since sending may synchronously end the
  // stream. In lock-step mode the bytes are retained until the response arrives, so that they can
  // be passed on unmodified if the stream ends first.
  if (config_->lockStep()) {
    LockStepState& state = is_read ? read_lock_step_ : write_lock_step_;
    state.in_flight_data_.move(data);
    state.in_flight_end_stream_ = end_stream;
  } else {
    data.drain(data.length());
  }

  // Send to external processor
  stream_->send(std::move(request), false);
  stats_.stream_msgs_sent_.inc();
}

bool NetworkExtProcFilter::maybeBufferData(Buffer::Instance& data, bool end_stream, bool is_read) {
  // A pending request implies an open stream, as closeStream() clears the pending flags. A pending
  // request may also be seen while retained data is being flushed, in which case the data is
  // appended so that it is flushed in order.
  if (!config_->lockStep() || !(is_read ? read_pending_ : write_pending_)) {
    return false;
  }

  ENVOY_CONN_LOG(debug, "Buffering {} bytes of {} data while a request is pending, end_stream={}",
                 read_callbacks_->connection(), data.length(), is_read ? "read" : "write",
                 end_stream);
  LockStepState& state = is_read ? read_lock_step_ : write_lock_step_;
  state.buffered_data_.move(data);
  if (end_stream) {
    state.buffered_end_stream_ = true;
  }

  if (!is_read) {
    stats_.write_data_buffered_.inc();
    return true;
  }

  stats_.read_data_buffered_.inc();
  // Apply backpressure to the downstream client rather than buffering without bound.
  const uint32_t buffer_limit = read_callbacks_->connection().bufferLimit();
  if (!read_disabled_ && buffer_limit > 0 && state.buffered_data_.length() > buffer_limit) {
    ENVOY_CONN_LOG(debug, "Buffered read data exceeds {} bytes, disabling read",
                   read_callbacks_->connection(), buffer_limit);
    read_disabled_ = true;
    read_callbacks_->connection().readDisable(true);
  }
  return true;
}

void NetworkExtProcFilter::sendBufferedData(bool is_read) {
  LockStepState& state = is_read ? read_lock_step_ : write_lock_step_;
  if (stream_ == nullptr || (state.buffered_data_.length() == 0 && !state.buffered_end_stream_)) {
    return;
  }

  const bool end_stream = state.buffered_end_stream_;
  state.buffered_end_stream_ = false;
  sendRequest(state.buffered_data_, end_stream, is_read);
  if (is_read) {
    enableReadIfDisabled();
  }
}

void NetworkExtProcFilter::flushRetainedData() {
  if (!config_->lockStep()) {
    return;
  }
  flushRetainedData(/*is_read=*/true);
  flushRetainedData(/*is_read=*/false);
}

void NetworkExtProcFilter::flushRetainedData(bool is_read) {
  // The retained data is passed on as is, so no request is pending in this direction anymore. Data
  // received from here on bypasses the filter.
  if (is_read) {
    read_pending_ = false;
  } else {
    write_pending_ = false;
  }
  if (timeout_manager_) {
    timeout_manager_->stopTimer(is_read);
  }

  LockStepState& state = is_read ? read_lock_step_ : write_lock_step_;
  Buffer::OwnedImpl data;
  data.move(state.in_flight_data_);
  data.move(state.buffered_data_);
  const bool end_stream = state.in_flight_end_stream_ || state.buffered_end_stream_;
  state.in_flight_end_stream_ = false;
  state.buffered_end_stream_ = false;

  if (is_read) {
    enableReadIfDisabled();
  }

  if (data.length() == 0 && !end_stream) {
    return;
  }

  ENVOY_CONN_LOG(debug, "Passing on {} unprocessed bytes of {} data, end_stream={}",
                 read_callbacks_->connection(), data.length(), is_read ? "read" : "write",
                 end_stream);
  if (is_read) {
    stats_.read_data_flushed_.inc();
    read_callbacks_->injectReadDataToFilterChain(data, end_stream);
  } else {
    stats_.write_data_flushed_.inc();
    write_callbacks_->injectWriteDataToFilterChain(data, end_stream);
  }
}

void NetworkExtProcFilter::enableReadIfDisabled() {
  if (!read_disabled_) {
    return;
  }
  read_disabled_ = false;
  if (read_callbacks_->connection().state() == Network::Connection::State::Open) {
    read_callbacks_->connection().readDisable(false);
  }
}

void NetworkExtProcFilter::onReceiveMessage(Grpc::ResponsePtr<ProcessingResponse>&& res) {
  if (processing_complete_) {
    ENVOY_CONN_LOG(debug, "Ignoring response message: processing already completed",
                   read_callbacks_->connection());
    stats_.spurious_msgs_received_.inc();
    return;
  }

  auto response = std::move(res);
  if (isSpuriousResponse(*response)) {
    stats_.spurious_msgs_received_.inc();
    return;
  }

  ENVOY_CONN_LOG(debug, "Received response from external processor", read_callbacks_->connection());
  stats_.stream_msgs_received_.inc();
  bool is_read = response->has_read_data();
  recordCallCompletion(Grpc::Status::WellKnownGrpcStatus::Ok, is_read);

  // Handle connection status before processing data
  handleConnectionStatus(*response);
  if (processing_complete_) {
    return;
  }

  if (response->has_dynamic_metadata()) {
    const auto& response_metadata = response->dynamic_metadata();
    for (const auto& [key, value] : response_metadata.fields()) {
      if (config_->untypedReceivingMetadataNamespaces().contains(key)) {
        if (value.has_struct_value()) {
          read_callbacks_->connection().streamInfo().setDynamicMetadata(key, value.struct_value());
        }
      }
    }
  }

  // The direction of the request this response completes, if any.
  std::optional<bool> completed_is_read;
  if (response->has_read_data()) {
    const auto& data = response->read_data();
    if (timeout_manager_ && read_pending_) {
      timeout_manager_->stopTimer(true);
    }
    read_pending_ = false;
    read_lock_step_.clearInFlight();

    ENVOY_CONN_LOG(trace, "Processing READ data response: {} bytes, end_stream={}",
                   read_callbacks_->connection(), data.data().size(), data.end_of_stream());

    Buffer::OwnedImpl buffer(data.data());
    read_callbacks_->injectReadDataToFilterChain(buffer, data.end_of_stream());
    stats_.read_data_injected_.inc();
    completed_is_read = true;
  } else if (response->has_write_data()) {
    if (timeout_manager_ && write_pending_) {
      timeout_manager_->stopTimer(false);
    }
    write_pending_ = false;
    write_lock_step_.clearInFlight();

    const auto& data = response->write_data();
    ENVOY_CONN_LOG(trace, "Processing WRITE data response: {} bytes, end_stream={}",
                   read_callbacks_->connection(), data.data().size(), data.end_of_stream());
    Buffer::OwnedImpl buffer(data.data());
    write_callbacks_->injectWriteDataToFilterChain(buffer, data.end_of_stream());
    stats_.write_data_injected_.inc();
    completed_is_read = false;
  } else {
    ENVOY_CONN_LOG(debug, "Response contained no data, continuing", read_callbacks_->connection());
    stats_.empty_response_received_.inc();
  }

  // Check if we should close the sidestream and bypass further processing.
  if (response->close_stream_to_ext_proc_server()) {
    ENVOY_CONN_LOG(
        debug,
        "External processor requested to close sidestream. Future data will bypass ext_proc.",
        read_callbacks_->connection());
    processing_complete_ = true;
    // Pass on the data the external processor has not seen or answered before closing the stream,
    // which also re-enables connection close.
    flushRetainedData();
    closeStream();
    return;
  }

  if (completed_is_read.has_value()) {
    // Send the data held during the round trip before re-enabling connection close, so that a
    // pending close cannot take effect in between.
    sendBufferedData(*completed_is_read);
    updateCloseCallbackStatus(false, *completed_is_read);
  }
}

void NetworkExtProcFilter::onGrpcError(Grpc::Status::GrpcStatus status,
                                       const std::string& message) {
  ENVOY_CONN_LOG(warn, "ext_proc: gRPC error: {}, message: {}", read_callbacks_->connection(),
                 status, message);
  // Mark processing as complete to avoid further gRPC calls
  processing_complete_ = true;
  if (read_pending_) {
    recordCallCompletion(status, true);
  } else if (write_pending_) {
    recordCallCompletion(status, false);
  }
  stats_.streams_grpc_error_.inc();

  // If failure mode is not to allow, close the connection
  if (!config_->failureModeAllow()) {
    ENVOY_CONN_LOG(debug, "Closing connection since failure model allow is not enabled",
                   read_callbacks_->connection());
    closeConnection("ext_proc_grpc_error", Network::ConnectionCloseType::FlushWrite);
    return;
  }

  stats_.failure_mode_allowed_.inc();
  flushRetainedData();
  closeStream();
}

void NetworkExtProcFilter::onGrpcClose() {
  ENVOY_CONN_LOG(debug, "gRPC stream closed by peer", read_callbacks_->connection());
  processing_complete_ = true;
  stats_.streams_grpc_close_.inc();
  flushRetainedData();
  closeStream();
}

void NetworkExtProcFilter::recordCallCompletion(Grpc::Status::GrpcStatus status,
                                                bool is_read_direction) {
  if (logging_info_ == nullptr) {
    return;
  }

  auto& call_start_time = is_read_direction ? read_call_start_time_ : write_call_start_time_;

  if (call_start_time.has_value()) {
    const auto duration = std::chrono::duration_cast<std::chrono::microseconds>(
        read_callbacks_->connection().dispatcher().timeSource().monotonicTime() -
        call_start_time.value());

    logging_info_->recordGrpcCall(duration, status, is_read_direction);
    call_start_time = std::nullopt;
  }
}

// Update closeStream to stop all timers
void NetworkExtProcFilter::closeStream() {
  if (timeout_manager_) {
    timeout_manager_->stopAllTimers();
    timeout_manager_.reset();
  }

  // Clear pending flags
  read_pending_ = false;
  write_pending_ = false;
  write_call_start_time_ = std::nullopt;
  read_call_start_time_ = std::nullopt;

  // Ensure that any pending close-disabling is balanced and re-enabled.
  // If the sidestream is closed early (e.g. with close_stream_to_ext_proc_server, timeout,
  // or gRPC error), the close callbacks would remain disabled indefinitely, leading to
  // connection leaks. Regardless of how many outstanding requests were sent, calling
  // disableClose(false) once completely re-enables closure.
  if (disable_count_read_ > 0) {
    read_callbacks_->disableClose(false);
    disable_count_read_ = 0;
  }
  if (disable_count_write_ > 0) {
    write_callbacks_->disableClose(false);
    disable_count_write_ = 0;
  }

  if (stream_ == nullptr) {
    return;
  }

  bool closed = stream_->close();
  if (closed) {
    stats_.streams_closed_.inc();
  }
  ENVOY_CONN_LOG(debug, "Stream closed: {}", read_callbacks_->connection(), closed);
  stream_ = nullptr;
}

void NetworkExtProcFilter::closeConnection(const std::string& reason,
                                           Network::ConnectionCloseType close_type) {
  ENVOY_CONN_LOG(
      info, "Closing connection: {}, close_type: {}", read_callbacks_->connection(), reason,
      close_type == Network::ConnectionCloseType::FlushWrite ? "FlushWrite" : "AbortReset");

  closeStream();
  read_callbacks_->connection().close(close_type, reason);

  // Track different types of closures in stats
  if (close_type == Network::ConnectionCloseType::AbortReset) {
    stats_.connections_reset_.inc();
  }
  stats_.connections_closed_.inc();
}

void NetworkExtProcFilter::handleConnectionStatus(const ProcessingResponse& response) {
  switch (response.connection_status()) {
  case envoy::service::network_ext_proc::v3::ProcessingResponse::CONTINUE:
    ENVOY_CONN_LOG(debug, "External processor requested to continue connection",
                   read_callbacks_->connection());
    break;

  case envoy::service::network_ext_proc::v3::ProcessingResponse::CLOSE:
    // Close the connection with normal FIN
    ENVOY_CONN_LOG(info, "External processor requested to close connection with FIN",
                   read_callbacks_->connection());
    closeConnection("ext_proc_close_requested", Network::ConnectionCloseType::FlushWrite);
    processing_complete_ = true;
    break;

  case envoy::service::network_ext_proc::v3::ProcessingResponse::CLOSE_RST:
    // Immediately reset the connection
    ENVOY_CONN_LOG(info, "External processor requested to reset connection",
                   read_callbacks_->connection());
    closeConnection("ext_proc_reset_requested", Network::ConnectionCloseType::AbortReset);
    processing_complete_ = true;
    break;

  default:
    // Unknown status, log a warning and continue
    ENVOY_CONN_LOG(warn, "Unknown connection status from external processor.",
                   read_callbacks_->connection());
    break;
  }
}

bool NetworkExtProcFilter::isSpuriousResponse(const ProcessingResponse& response) const {
  const bool both_directions_set = response.has_read_data() && response.has_write_data();
  const bool read_skipped =
      response.has_read_data() && config_->processingMode().process_read() == ProcessingMode::SKIP;
  const bool write_skipped = response.has_write_data() &&
                             config_->processingMode().process_write() == ProcessingMode::SKIP;
  if (!both_directions_set && !read_skipped && !write_skipped) {
    return false;
  }
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.network_ext_proc_enforce_processing_mode")) {
    return false;
  }
  if (both_directions_set) {
    ENVOY_CONN_LOG(warn, "Ignoring response message: both read_data and write_data are set",
                   read_callbacks_->connection());
  } else {
    ENVOY_CONN_LOG(warn, "Ignoring {} response message: direction is configured as SKIP",
                   read_callbacks_->connection(), read_skipped ? "read_data" : "write_data");
  }
  return true;
}

void NetworkExtProcFilter::addDynamicMetadata(ProcessingRequest& req) {
  if ((metadata_sent_ && config_->sendOnce()) ||
      (config_->untypedForwardingMetadataNamespaces().empty() &&
       config_->typedForwardingMetadataNamespaces().empty())) {
    return;
  }

  envoy::config::core::v3::Metadata forwarding_metadata;

  const auto& dynamic_metadata = read_callbacks_->connection().streamInfo().dynamicMetadata();
  const auto& connection_metadata = dynamic_metadata.filter_metadata();
  const auto& connection_typed_metadata = dynamic_metadata.typed_filter_metadata();

  for (const auto& context_key : config_->untypedForwardingMetadataNamespaces()) {
    if (const auto metadata_it = connection_metadata.find(context_key);
        metadata_it != connection_metadata.end()) {
      (*forwarding_metadata.mutable_filter_metadata())[metadata_it->first] = metadata_it->second;
    }
  }

  for (const auto& context_key : config_->typedForwardingMetadataNamespaces()) {
    if (const auto metadata_it = connection_typed_metadata.find(context_key);
        metadata_it != connection_typed_metadata.end()) {
      (*forwarding_metadata.mutable_typed_filter_metadata())[metadata_it->first] =
          metadata_it->second;
    }
  }

  if (!forwarding_metadata.filter_metadata().empty() ||
      !forwarding_metadata.typed_filter_metadata().empty()) {
    *req.mutable_metadata() = std::move(forwarding_metadata);
  }
  metadata_sent_ = true;
}

void NetworkExtProcFilter::addAttributes(ProcessingRequest& req) {
  if (attributes_sent_ || !config_->expressionManager().hasConnectionExpr()) {
    return;
  }

  auto activation_ptr = Filters::Common::Expr::createActivation(
      config_->expressionManager().localInfo(), read_callbacks_->connection().streamInfo(), nullptr,
      nullptr, nullptr);
  auto attributes = config_->expressionManager().evaluateConnectionAttributes(*activation_ptr);

  attributes_sent_ = true;
  (*req.mutable_attributes())[NetworkFilterNames::get().NetworkExternalProcessor] =
      std::move(attributes);
}

} // namespace ExtProc
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy

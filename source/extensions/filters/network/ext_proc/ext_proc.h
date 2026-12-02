#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "envoy/config/core/v3/grpc_service.pb.h"
#include "envoy/extensions/filters/network/ext_proc/v3/ext_proc.pb.h"
#include "envoy/extensions/filters/network/ext_proc/v3/ext_proc.pb.validate.h"
#include "envoy/network/connection.h"
#include "envoy/network/filter.h"
#include "envoy/service/network_ext_proc/v3/network_external_processor.pb.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/grpc/typed_async_client.h"
#include "source/extensions/filters/network/ext_proc/client_impl.h"
#include "source/extensions/filters/network/ext_proc/matching_utils.h"

#include "absl/container/flat_hash_set.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace ExtProc {

#define ALL_NETWORK_EXT_PROC_FILTER_STATS(COUNTER)                                                 \
  COUNTER(streams_started)                                                                         \
  COUNTER(stream_msgs_sent)                                                                        \
  COUNTER(stream_msgs_received)                                                                    \
  COUNTER(read_data_sent)                                                                          \
  COUNTER(write_data_sent)                                                                         \
  COUNTER(read_data_injected)                                                                      \
  COUNTER(write_data_injected)                                                                     \
  COUNTER(empty_response_received)                                                                 \
  COUNTER(spurious_msgs_received)                                                                  \
  COUNTER(streams_closed)                                                                          \
  COUNTER(streams_grpc_error)                                                                      \
  COUNTER(streams_grpc_close)                                                                      \
  COUNTER(connections_closed)                                                                      \
  COUNTER(failure_mode_allowed)                                                                    \
  COUNTER(stream_open_failures)                                                                    \
  COUNTER(connections_reset)                                                                       \
  COUNTER(message_timeouts)                                                                        \
  COUNTER(read_data_buffered)                                                                      \
  COUNTER(write_data_buffered)                                                                     \
  COUNTER(read_data_flushed)                                                                       \
  COUNTER(write_data_flushed)

struct NetworkExtProcStats {
  ALL_NETWORK_EXT_PROC_FILTER_STATS(GENERATE_COUNTER_STRUCT)
};

/**
 * Logging information for network ext_proc filter.
 * This class stores aggregated statistics for logging and observability.
 */
class NetworkExtProcLoggingInfo : public Envoy::StreamInfo::FilterState::Object {
public:
  explicit NetworkExtProcLoggingInfo() = default;

  // Direction-specific aggregated statistics.
  struct DirectionalStats {
    uint64_t bytes_processed_{0};
    uint32_t message_count_{0};
    uint32_t grpc_calls_{0};
    uint32_t grpc_errors_{0};
    std::chrono::microseconds total_latency_{0};
    std::chrono::microseconds max_latency_{0};
    std::chrono::microseconds min_latency_{std::chrono::microseconds::max()};
  };

  // Record a gRPC call for network data processing.
  void recordGrpcCall(std::chrono::microseconds latency, Grpc::Status::GrpcStatus call_status,
                      bool is_read_direction);

  // Add bytes processed for a direction.
  void addBytesProcessed(uint64_t bytes, bool is_read_direction);

  // Set connection info from the downstream connection.
  void setConnectionInfo(const Network::Connection* connection);

  // Accessors.
  const DirectionalStats& readStats() const { return read_stats_; }
  const DirectionalStats& writeStats() const { return write_stats_; }
  uint64_t totalBytesProcessed() const {
    return read_stats_.bytes_processed_ + write_stats_.bytes_processed_;
  }
  Grpc::Status::GrpcStatus lastCallStatus() const { return last_call_status_; }
  const std::string& peerAddress() const { return peer_address_; }
  const std::string& localAddress() const { return local_address_; }

private:
  DirectionalStats read_stats_;
  DirectionalStats write_stats_;
  std::string peer_address_;
  std::string local_address_;
  Grpc::Status::GrpcStatus last_call_status_{Grpc::Status::WellKnownGrpcStatus::Ok};
};

/**
 * Global configuration for Network ExtProc filter.
 */
class Config {
public:
  Config(const envoy::extensions::filters::network::ext_proc::v3::NetworkExternalProcessor& config,
         Stats::Scope& scope,
         Extensions::Filters::Common::Expr::BuilderInstanceSharedConstPtr builder,
         const LocalInfo::LocalInfo* local_info, absl::Status& creation_status);

  Config(const envoy::extensions::filters::network::ext_proc::v3::NetworkExternalProcessor& config,
         Stats::Scope& scope);

  bool failureModeAllow() const { return failure_mode_allow_; }

  const envoy::extensions::filters::network::ext_proc::v3::ProcessingMode& processingMode() const {
    return processing_mode_;
  }

  const envoy::config::core::v3::GrpcService& grpcService() const { return grpc_service_; }

  const std::vector<std::string>& untypedForwardingMetadataNamespaces() const {
    return untyped_forwarding_namespaces_;
  }

  const std::vector<std::string>& typedForwardingMetadataNamespaces() const {
    return typed_forwarding_namespaces_;
  }

  const absl::flat_hash_set<std::string>& untypedReceivingMetadataNamespaces() const {
    return untyped_receiving_namespaces_;
  }

  bool sendOnce() const { return send_once_; }

  const NetworkExtProcStats& stats() const { return stats_; }

  const std::chrono::milliseconds& messageTimeout() const { return message_timeout_; }

  const ExpressionManager& expressionManager() const { return expression_manager_; }

  bool lockStep() const { return lock_step_; }

private:
  static constexpr uint64_t DefaultMessageTimeoutMs = 200;

  NetworkExtProcStats generateStats(const std::string& prefix, Stats::Scope& scope) {
    const std::string final_prefix = absl::StrCat("network_ext_proc.", prefix);
    return {ALL_NETWORK_EXT_PROC_FILTER_STATS(POOL_COUNTER_PREFIX(scope, final_prefix))};
  }

  const bool failure_mode_allow_;
  const envoy::extensions::filters::network::ext_proc::v3::ProcessingMode processing_mode_;
  const envoy::config::core::v3::GrpcService grpc_service_;
  const std::vector<std::string> untyped_forwarding_namespaces_;
  const std::vector<std::string> typed_forwarding_namespaces_;
  const absl::flat_hash_set<std::string> untyped_receiving_namespaces_;
  const bool send_once_;
  NetworkExtProcStats stats_;
  const std::chrono::milliseconds message_timeout_;
  const ExpressionManager expression_manager_;
  const bool lock_step_;
};

using ConfigConstSharedPtr = std::shared_ptr<const Config>;
using ProcessingMode = envoy::extensions::filters::network::ext_proc::v3::ProcessingMode;
using ProcessingRequest = envoy::service::network_ext_proc::v3::ProcessingRequest;
using ProcessingResponse = envoy::service::network_ext_proc::v3::ProcessingResponse;

class NetworkExtProcFilter;

/**
 * Manages timeouts for read and write operations independently.
 * Each direction (read/write) can have its own active timer.
 */
class MessageTimeoutManager : public Logger::Loggable<Logger::Id::ext_proc> {
public:
  MessageTimeoutManager(NetworkExtProcFilter& filter, Event::Dispatcher& dispatcher);
  ~MessageTimeoutManager() = default;

  // Start timeout for a specific direction
  void startTimer(bool is_read);

  // Stop timeout for a specific direction
  void stopTimer(bool is_read);

  // Stop all active timers
  void stopAllTimers();

private:
  void onTimeout(bool is_read);

  NetworkExtProcFilter& filter_;
  Event::TimerPtr read_timer_;
  Event::TimerPtr write_timer_;
  bool read_timer_active_{false};
  bool write_timer_active_{false};
};

class NetworkExtProcFilter : public Envoy::Network::Filter,
                             ExternalProcessorCallbacks,
                             Envoy::Logger::Loggable<Envoy::Logger::Id::ext_proc> {
public:
  // The result of an attempt to open the stream
  enum class StreamOpenState {
    // The stream was opened successfully
    Ok,
    // The stream was not opened successfully and an error was delivered
    // downstream -- processing should stop
    Error,
    // The stream was not opened successfully but processing should
    // continue as if the stream was already closed.
    IgnoreError,
  };

  NetworkExtProcFilter(ConfigConstSharedPtr config, ExternalProcessorClientPtr&& client);
  ~NetworkExtProcFilter() override;

  // Network::ReadFilter
  void initializeReadFilterCallbacks(Network::ReadFilterCallbacks& callbacks) override;
  Envoy::Network::FilterStatus onNewConnection() override;
  Envoy::Network::FilterStatus onData(Envoy::Buffer::Instance& data, bool end_stream) override;

  // Network::WriteFilter
  void initializeWriteFilterCallbacks(Envoy::Network::WriteFilterCallbacks& callbacks) override;
  Envoy::Network::FilterStatus onWrite(Envoy::Buffer::Instance& data, bool end_stream) override;

  void onDownstreamEvent(Envoy::Network::ConnectionEvent event);

  // Delay close management
  void updateCloseCallbackStatus(bool enable, bool is_read);

  // ExternalProcessorCallbacks
  void onReceiveMessage(Grpc::ResponsePtr<ProcessingResponse>&& res) override;
  void onGrpcClose() override;
  void onGrpcError(Grpc::Status::GrpcStatus error, const std::string& message) override;
  void logStreamInfo() override {};
  void onComplete(ProcessingResponse&) override {};
  void onError() override {};

  // Called by MessageTimeoutManager
  void handleMessageTimeout(bool is_read);
  const std::chrono::milliseconds& getMessageTimeout();

private:
  struct DownstreamCallbacks : public Envoy::Network::ConnectionCallbacks {
    DownstreamCallbacks(NetworkExtProcFilter& parent) : parent_(parent) {}

    // Network::ConnectionCallbacks
    void onEvent(Envoy::Network::ConnectionEvent event) override {
      parent_.onDownstreamEvent(event);
    }
    void onAboveWriteBufferHighWatermark() override {}
    void onBelowWriteBufferLowWatermark() override {}

    NetworkExtProcFilter& parent_;
  };

  // Data retained by Envoy for one direction when lock-step mode is enabled. Nothing is retained
  // when lock-step mode is disabled.
  struct LockStepState {
    // The bytes of the request awaiting a response from the external processor.
    Buffer::OwnedImpl in_flight_data_;
    bool in_flight_end_stream_{false};
    // The bytes received while a request was awaiting a response.
    Buffer::OwnedImpl buffered_data_;
    bool buffered_end_stream_{false};

    void clearInFlight() {
      in_flight_data_.drain(in_flight_data_.length());
      in_flight_end_stream_ = false;
    }
  };

  // Stream management
  StreamOpenState openStream();
  void closeStream();

  void sendRequest(Envoy::Buffer::Instance& data, bool end_stream, bool is_read);
  void addDynamicMetadata(ProcessingRequest& req);
  void addAttributes(ProcessingRequest& req);

  // Lock-step mode. Holds data that arrived while a request is pending in the given direction.
  // Returns true if the data was held, in which case the caller must stop iteration.
  bool maybeBufferData(Envoy::Buffer::Instance& data, bool end_stream, bool is_read);
  // Lock-step mode. Sends the data held while the previous request was pending.
  void sendBufferedData(bool is_read);
  // Lock-step mode. Passes all retained data, which the external processor has not processed, to
  // the next filter in both directions. Must be called before closing the stream whenever the
  // connection outlives the stream.
  void flushRetainedData();
  void flushRetainedData(bool is_read);
  void enableReadIfDisabled();

  Envoy::Network::FilterStatus handleStreamError();
  void closeConnection(const std::string& reason, Network::ConnectionCloseType close_type);
  void handleConnectionStatus(const ProcessingResponse& response);
  bool isSpuriousResponse(const ProcessingResponse& response) const;

  void recordCallCompletion(Grpc::Status::GrpcStatus status, bool is_read_direction);

  void initializeLoggingInfo();

  Envoy::Network::ReadFilterCallbacks* read_callbacks_{nullptr};
  Envoy::Network::WriteFilterCallbacks* write_callbacks_{nullptr};

  const ConfigConstSharedPtr config_;
  const NetworkExtProcStats& stats_;
  ExternalProcessorClientPtr client_;
  ExternalProcessorStreamPtr stream_;
  std::unique_ptr<MessageTimeoutManager> timeout_manager_;
  const Envoy::Grpc::GrpcServiceConfigWithHashKey config_with_hash_key_;
  Http::StreamFilterSidestreamWatermarkCallbacks watermark_callbacks_{};
  DownstreamCallbacks downstream_callbacks_;

  std::optional<MonotonicTime> read_call_start_time_;
  std::optional<MonotonicTime> write_call_start_time_;
  NetworkExtProcLoggingInfo* logging_info_{nullptr};

  bool processing_complete_{false};
  bool attributes_sent_{false};
  bool metadata_sent_{false};

  bool read_pending_{false};
  bool write_pending_{false};

  LockStepState read_lock_step_;
  LockStepState write_lock_step_;
  // Whether this filter disabled reading on the connection due to too much buffered read data.
  bool read_disabled_{false};

  // Delay close counters
  uint32_t disable_count_write_{0};
  uint32_t disable_count_read_{0};
};

} // namespace ExtProc
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy

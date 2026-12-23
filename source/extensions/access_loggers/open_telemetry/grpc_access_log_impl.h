#pragma once

#include <chrono>
#include <memory>
#include <optional>

#include "envoy/common/time.h"
#include "envoy/event/dispatcher.h"
#include "envoy/extensions/access_loggers/grpc/v3/als.pb.h"
#include "envoy/extensions/access_loggers/open_telemetry/v3/logs_service.pb.h"
#include "envoy/grpc/async_client_manager.h"
#include "envoy/local_info/local_info.h"
#include "envoy/server/factory_context.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/common/logger.h"
#include "source/common/protobuf/protobuf.h"
#include "source/extensions/access_loggers/common/grpc_access_logger.h"
#include "source/extensions/tracers/opentelemetry/resource_detectors/resource_provider.h"

#include "opentelemetry/proto/collector/logs/v1/logs_service.pb.h"
#include "opentelemetry/proto/common/v1/common.pb.h"
#include "opentelemetry/proto/logs/v1/logs.pb.h"
#include "opentelemetry/proto/resource/v1/resource.pb.h"

namespace Envoy {
namespace Extensions {
namespace AccessLoggers {
namespace OpenTelemetry {

// Note: OpenTelemetry protos are extra flexible and used also in the OT collector for batching and
// so forth. As a result, some fields are repeated, but for our use case we assume the following
// structure:
// ExportLogsServiceRequest -> (single) ResourceLogs -> (single) ScopeLogs ->
// (repeated) LogRecord.
class GrpcAccessLoggerImpl
    : public Common::GrpcAccessLogger<
          opentelemetry::proto::logs::v1::LogRecord,
          // OpenTelemetry logging uses LogRecord for both HTTP and TCP, so protobuf::Empty is used
          // as an empty placeholder for the non-used addEntry method.
          // TODO(itamarkam): Don't cache OpenTelemetry loggers by type (HTTP/TCP).
          Protobuf::Empty, opentelemetry::proto::collector::logs::v1::ExportLogsServiceRequest,
          opentelemetry::proto::collector::logs::v1::ExportLogsServiceResponse> {
public:
  // Production constructor that delegates to the overload below with ResourceProviderImpl.
  GrpcAccessLoggerImpl(
      const Grpc::RawAsyncClientSharedPtr& client,
      const envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig&
          config,
      Event::Dispatcher& dispatcher, Stats::Scope& scope,
      Server::Configuration::ServerFactoryContext& context);

  // Constructor allowing injection of a custom ResourceProvider (e.g. for testing).
  GrpcAccessLoggerImpl(
      const Grpc::RawAsyncClientSharedPtr& client,
      const envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig&
          config,
      Event::Dispatcher& dispatcher, Stats::Scope& scope,
      Server::Configuration::ServerFactoryContext& context,
      const ::Envoy::Extensions::Tracers::OpenTelemetry::ResourceProvider& resource_provider);

private:
  // Per-logger periodic throttle backed by the worker dispatcher's TimeSource.
  class WarningLogThrottle {
  public:
    WarningLogThrottle(TimeSource& time_source, std::chrono::milliseconds interval)
        : time_source_(time_source), interval_(interval) {}

    bool shouldLog() {
      const MonotonicTime now = time_source_.monotonicTime();
      if (!last_log_time_.has_value() || (now - *last_log_time_) >= interval_) {
        last_log_time_ = now;
        return true;
      }
      return false;
    }

  private:
    TimeSource& time_source_;
    const std::chrono::milliseconds interval_;
    std::optional<MonotonicTime> last_log_time_;
  };

  class OTelLogRequestCallbacks
      : public Grpc::AsyncRequestCallbacks<
            opentelemetry::proto::collector::logs::v1::ExportLogsServiceResponse>,
        public Logger::Loggable<Logger::Id::misc> {
  public:
    OTelLogRequestCallbacks(Common::GrpcAccessLoggerStats& stats,
                            WarningLogThrottle& failure_log_throttle,
                            WarningLogThrottle& partial_success_log_throttle,
                            uint32_t sending_log_entries,
                            std::function<void(OTelLogRequestCallbacks*)> deletion)
        : stats_(stats), failure_log_throttle_(failure_log_throttle),
          partial_success_log_throttle_(partial_success_log_throttle),
          sending_log_entries_(sending_log_entries), deletion_(deletion) {}

    void onCreateInitialMetadata(Http::RequestHeaderMap&) override {}

    void onSuccess(Grpc::ResponsePtr<
                       opentelemetry::proto::collector::logs::v1::ExportLogsServiceResponse>&& resp,
                   Tracing::Span&) override;

    void onFailure(Grpc::Status::GrpcStatus status, const std::string& message,
                   Tracing::Span&) override;

    Common::GrpcAccessLoggerStats& stats_;
    WarningLogThrottle& failure_log_throttle_;
    WarningLogThrottle& partial_success_log_throttle_;
    const uint32_t sending_log_entries_;
    std::function<void(OTelLogRequestCallbacks*)> deletion_;
  };

  // Extensions::AccessLoggers::GrpcCommon::GrpcAccessLogger
  void addEntry(opentelemetry::proto::logs::v1::LogRecord&& entry) override;
  // Non used addEntry method (the above is used for both TCP and HTTP).
  void addEntry(Protobuf::Empty&& entry) override { (void)entry; };
  bool isEmpty() override;
  void initMessage() override;
  void clearMessage() override;
  uint32_t countLogEntries() const override;

  std::function<OTelLogRequestCallbacks&()> genOTelCallbacksFactory();

  opentelemetry::proto::logs::v1::ScopeLogs* root_;
  Common::GrpcAccessLoggerStats stats_;
  WarningLogThrottle failure_log_throttle_;
  WarningLogThrottle partial_success_log_throttle_;

  // Hold the ownership of `OTelLogRequestCallbacks` and `OTelLogRequestCallbacks.deletion_` called
  // in the callback time will be responsible to remove itself from map for deletion. If
  // `GrpcAccessLoggerImpl` get deleted, it will cancel all the requests on the flight. Therefore,
  // we guarantee the GrpcAccessLoggerImpl is always alive when `OTelLogRequestCallbacks`'s
  // callbacks get called.
  absl::flat_hash_map<OTelLogRequestCallbacks*, std::unique_ptr<OTelLogRequestCallbacks>>
      callbacks_;
  uint32_t batched_log_entries_ = 0;
};

class GrpcAccessLoggerCacheImpl
    : public Common::GrpcAccessLoggerCache<
          GrpcAccessLoggerImpl,
          envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig> {
public:
  GrpcAccessLoggerCacheImpl(Grpc::AsyncClientManager& async_client_manager, Stats::Scope& scope,
                            ThreadLocal::SlotAllocator& tls,
                            Server::Configuration::ServerFactoryContext& context);

private:
  // Common::GrpcAccessLoggerCache
  GrpcAccessLoggerImpl::SharedPtr createLogger(
      const envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig&
          config,
      Event::Dispatcher& dispatcher) override;

  Server::Configuration::ServerFactoryContext& context_;
};

/**
 * Aliases for class interfaces for mock definitions.
 */
using GrpcAccessLogger = GrpcAccessLoggerImpl::Interface;
using GrpcAccessLoggerSharedPtr = GrpcAccessLogger::SharedPtr;

using GrpcAccessLoggerCache = GrpcAccessLoggerCacheImpl::Interface;
using GrpcAccessLoggerCacheSharedPtr = GrpcAccessLoggerCache::SharedPtr;

} // namespace OpenTelemetry
} // namespace AccessLoggers
} // namespace Extensions
} // namespace Envoy

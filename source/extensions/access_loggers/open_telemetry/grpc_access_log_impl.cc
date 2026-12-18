#include "source/extensions/access_loggers/open_telemetry/grpc_access_log_impl.h"

#include "envoy/extensions/access_loggers/grpc/v3/als.pb.h"
#include "envoy/extensions/access_loggers/open_telemetry/v3/logs_service.pb.h"
#include "envoy/grpc/async_client_manager.h"
#include "envoy/local_info/local_info.h"

#include "source/common/config/utility.h"
#include "source/common/grpc/status.h"
#include "source/common/grpc/typed_async_client.h"
#include "source/extensions/access_loggers/common/grpc_access_logger_clients.h"
#include "source/extensions/access_loggers/open_telemetry/otlp_log_utils.h"

#include "opentelemetry/proto/collector/logs/v1/logs_service.pb.h"
#include "opentelemetry/proto/common/v1/common.pb.h"
#include "opentelemetry/proto/logs/v1/logs.pb.h"
#include "opentelemetry/proto/resource/v1/resource.pb.h"

namespace Envoy {
namespace Extensions {
namespace AccessLoggers {
namespace OpenTelemetry {

namespace {
using opentelemetry::proto::collector::logs::v1::ExportLogsServiceRequest;
using opentelemetry::proto::collector::logs::v1::ExportLogsServiceResponse;

constexpr std::chrono::seconds ExportWarningLogInterval{10};
} // namespace

GrpcAccessLoggerImpl::GrpcAccessLoggerImpl(
    const Grpc::RawAsyncClientSharedPtr& client,
    const envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig&
        config,
    Event::Dispatcher& dispatcher, Stats::Scope& scope,
    Server::Configuration::ServerFactoryContext& context)
    : GrpcAccessLoggerImpl(client, config, dispatcher, scope, context,
                           ::Envoy::Extensions::Tracers::OpenTelemetry::ResourceProviderImpl{}) {}

GrpcAccessLoggerImpl::GrpcAccessLoggerImpl(
    const Grpc::RawAsyncClientSharedPtr& client,
    const envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig&
        config,
    Event::Dispatcher& dispatcher, Stats::Scope& scope,
    Server::Configuration::ServerFactoryContext& context,
    const ::Envoy::Extensions::Tracers::OpenTelemetry::ResourceProvider& resource_provider)
    : GrpcAccessLogger(
          getBufferFlushInterval(config), getBufferSizeBytes(config), dispatcher, scope,
          std::nullopt,
          std::make_unique<Common::UnaryGrpcAccessLogClient<ExportLogsServiceRequest,
                                                            ExportLogsServiceResponse>>(
              client,
              *Protobuf::DescriptorPool::generated_pool()->FindMethodByName(
                  "opentelemetry.proto.collector.logs.v1.LogsService.Export"),
              GrpcCommon::optionalRetryPolicy(config.common_config()), genOTelCallbacksFactory(),
              getGrpcRequestTimeout(config))),
      stats_({ALL_GRPC_ACCESS_LOGGER_STATS(POOL_COUNTER_PREFIX(
          scope, absl::StrCat(OtlpAccessLogStatsPrefix, config.stat_prefix())))}),
      failure_log_throttle_(dispatcher.timeSource(), ExportWarningLogInterval),
      partial_success_log_throttle_(dispatcher.timeSource(), ExportWarningLogInterval) {
  root_ = initOtlpMessageRoot(message_, config, context, resource_provider);
}

void GrpcAccessLoggerImpl::OTelLogRequestCallbacks::onSuccess(
    Grpc::ResponsePtr<ExportLogsServiceResponse>&& resp, Tracing::Span&) {
  const int64_t rejected_log_records =
      (resp && resp->has_partial_success()) ? resp->partial_success().rejected_log_records() : 0;
  if (resp && resp->has_partial_success()) {
    const std::string& error_message = resp->partial_success().error_message();
    if ((rejected_log_records != 0 || !error_message.empty()) &&
        partial_success_log_throttle_.shouldLog()) {
      ENVOY_LOG(warn,
                "OTLP gRPC access log export partial success: {} of {} log records rejected: {}",
                rejected_log_records, sending_log_entries_,
                error_message.empty() ? "empty message" : error_message);
    }
  }
  if (rejected_log_records <= 0) {
    stats_.logs_written_.add(sending_log_entries_);
  } else if (static_cast<uint64_t>(rejected_log_records) > sending_log_entries_) {
    // For the unexpected case where partial rejected log entries are more than
    // sending log entries, we just regard all of them are dropped.
    stats_.logs_dropped_.add(sending_log_entries_);
  } else {
    const uint64_t rejected = static_cast<uint64_t>(rejected_log_records);
    stats_.logs_dropped_.add(rejected);
    stats_.logs_written_.add(sending_log_entries_ - rejected);
  }

  deletion_(this);
}

void GrpcAccessLoggerImpl::OTelLogRequestCallbacks::onFailure(Grpc::Status::GrpcStatus status,
                                                              const std::string& message,
                                                              Tracing::Span&) {
  if (failure_log_throttle_.shouldLog()) {
    ENVOY_LOG(warn, "OTLP gRPC access log export failed (status={}, dropped={}): {}",
              Grpc::Utility::grpcStatusToString(status), sending_log_entries_, message);
  }
  stats_.logs_dropped_.add(sending_log_entries_);
  deletion_(this);
}

std::function<GrpcAccessLoggerImpl::OTelLogRequestCallbacks&()>
GrpcAccessLoggerImpl::genOTelCallbacksFactory() {
  return [this]() -> OTelLogRequestCallbacks& {
    auto callback = std::make_unique<OTelLogRequestCallbacks>(
        this->stats_, this->failure_log_throttle_, this->partial_success_log_throttle_,
        this->batched_log_entries_, [this](OTelLogRequestCallbacks* p) {
          if (this->callbacks_.contains(p)) {
            this->callbacks_.erase(p);
          }
        });
    OTelLogRequestCallbacks* ptr = callback.get();
    this->batched_log_entries_ = 0;
    this->callbacks_.emplace(ptr, std::move(callback));
    return *ptr;
  };
}
void GrpcAccessLoggerImpl::addEntry(opentelemetry::proto::logs::v1::LogRecord&& entry) {
  batched_log_entries_++;
  root_->mutable_log_records()->Add(std::move(entry));
}

bool GrpcAccessLoggerImpl::isEmpty() { return root_->log_records().empty(); }

// The message is already initialized in the c'tor, and only the logs are cleared.
void GrpcAccessLoggerImpl::initMessage() {}

void GrpcAccessLoggerImpl::clearMessage() { root_->clear_log_records(); }

uint32_t GrpcAccessLoggerImpl::countLogEntries() const { return batched_log_entries_; }

GrpcAccessLoggerCacheImpl::GrpcAccessLoggerCacheImpl(
    Grpc::AsyncClientManager& async_client_manager, Stats::Scope& scope,
    ThreadLocal::SlotAllocator& tls, Server::Configuration::ServerFactoryContext& context)
    : GrpcAccessLoggerCache(async_client_manager, scope, tls), context_(context) {}

GrpcAccessLoggerImpl::SharedPtr GrpcAccessLoggerCacheImpl::createLogger(
    const envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig&
        config,
    Event::Dispatcher& dispatcher) {
  // We pass skip_cluster_check=true to factoryForGrpcService in order to avoid throwing
  // exceptions in worker threads. Call sites of this getOrCreateLogger must check the cluster
  // availability via ClusterManager::checkActiveStaticCluster beforehand, and throw exceptions in
  // the main thread if necessary to ensure it does not throw here.
  auto factory_or_error =
      async_client_manager_.factoryForGrpcService(getGrpcService(config), scope_, true);
  THROW_IF_NOT_OK_REF(factory_or_error.status());
  auto client = THROW_OR_RETURN_VALUE(factory_or_error.value()->createUncachedRawAsyncClient(),
                                      Grpc::RawAsyncClientPtr);
  return std::make_shared<GrpcAccessLoggerImpl>(std::move(client), config, dispatcher, scope_,
                                                context_);
}

} // namespace OpenTelemetry
} // namespace AccessLoggers
} // namespace Extensions
} // namespace Envoy

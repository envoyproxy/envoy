#include <chrono>
#include <memory>
#include <optional>

#include "envoy/config/core/v3/grpc_service.pb.h"
#include "envoy/extensions/access_loggers/grpc/v3/als.pb.h"
#include "envoy/extensions/tracers/opentelemetry/resource_detectors/v3/environment_resource_detector.pb.h"

#include "source/common/buffer/zero_copy_input_stream_impl.h"
#include "source/common/grpc/common.h"
#include "source/common/protobuf/protobuf.h"
#include "source/extensions/access_loggers/open_telemetry/grpc_access_log_impl.h"
#include "source/extensions/access_loggers/open_telemetry/otlp_log_utils.h"

#include "test/mocks/grpc/mocks.h"
#include "test/mocks/local_info/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/simulated_time_system.h"

#include "opentelemetry/proto/collector/logs/v1/logs_service.pb.h"
#include "opentelemetry/proto/common/v1/common.pb.h"
#include "opentelemetry/proto/logs/v1/logs.pb.h"
#include "opentelemetry/proto/resource/v1/resource.pb.h"

using testing::_;
using testing::NiceMock;
using testing::ReturnRef;

namespace Envoy {
namespace Extensions {
namespace AccessLoggers {
namespace OpenTelemetry {
namespace {

constexpr std::chrono::milliseconds FlushInterval(10);
constexpr int BUFFER_SIZE_BYTES = 0;
const std::string ZONE_NAME = "zone_name";
const std::string CLUSTER_NAME = "cluster_name";
const std::string NODE_NAME = "node_name";

// A helper test class to mock and intercept GrpcAccessLoggerImpl requests.
class GrpcAccessLoggerImplTestHelper {
public:
  GrpcAccessLoggerImplTestHelper(LocalInfo::MockLocalInfo& local_info,
                                 Grpc::MockAsyncClient* async_client, bool expect_call = true)
      : async_client_(async_client) {
    if (expect_call) {
      EXPECT_CALL(local_info, zoneName()).WillOnce(ReturnRef(ZONE_NAME));
      EXPECT_CALL(local_info, clusterName()).WillOnce(ReturnRef(CLUSTER_NAME));
      EXPECT_CALL(local_info, nodeName()).WillOnce(ReturnRef(NODE_NAME));
    }
  }

  void expectSentMessage(
      const std::string& expected_message_yaml,
      Grpc::Status::GrpcStatus response_status = Grpc::Status::WellKnownGrpcStatus::Ok,
      int64_t rejected_log_records = 0, const std::string& error_message = "",
      std::optional<std::chrono::milliseconds> expected_timeout = std::nullopt,
      bool force_partial_success_field = false) {
    opentelemetry::proto::collector::logs::v1::ExportLogsServiceRequest expected_message;
    TestUtility::loadFromYaml(expected_message_yaml, expected_message);
    EXPECT_CALL(*async_client_, sendRaw(_, _, _, _, _, _))
        .WillOnce([expected_message, response_status, rejected_log_records, error_message,
                   expected_timeout, force_partial_success_field](
                      absl::string_view, absl::string_view, Buffer::InstancePtr&& request,
                      Grpc::RawAsyncRequestCallbacks& callback, Tracing::Span& span,
                      const Http::AsyncClient::RequestOptions& options) {
          EXPECT_EQ(options.timeout, expected_timeout);
          opentelemetry::proto::collector::logs::v1::ExportLogsServiceRequest message;

          Buffer::ZeroCopyInputStreamImpl request_stream(std::move(request));
          EXPECT_TRUE(message.ParseFromZeroCopyStream(&request_stream));
          EXPECT_EQ(message.DebugString(), expected_message.DebugString());
          if (response_status != Grpc::Status::WellKnownGrpcStatus::Ok) {
            callback.onFailure(response_status, error_message.empty() ? "err" : error_message,
                               span);
          } else {
            opentelemetry::proto::collector::logs::v1::ExportLogsServiceResponse resp;
            if (rejected_log_records != 0 || !error_message.empty() ||
                force_partial_success_field) {
              resp.mutable_partial_success()->set_rejected_log_records(rejected_log_records);
              if (!error_message.empty()) {
                resp.mutable_partial_success()->set_error_message(error_message);
              }
            }
            callback.onSuccessRaw(Grpc::Common::serializeMessage(resp), span);
          }
          return nullptr; // We don't care about the returned request.
        });
  }

private:
  Grpc::MockAsyncClient* async_client_;
};

class GrpcAccessLoggerImplTest : public testing::Test {
public:
  GrpcAccessLoggerImplTest()
      : async_client_(new Grpc::MockAsyncClient), timer_(new Event::MockTimer(&dispatcher_)),
        grpc_access_logger_impl_test_helper_(server_context_.local_info_, async_client_, true) {
    *config_.mutable_common_config()->mutable_log_name() = "test_log_name";
    config_.mutable_common_config()->mutable_buffer_size_bytes()->set_value(BUFFER_SIZE_BYTES);
    config_.mutable_common_config()->mutable_buffer_flush_interval()->set_nanos(
        std::chrono::duration_cast<std::chrono::nanoseconds>(FlushInterval).count());
  }

  Event::SimulatedTimeSystem time_system_;
  Grpc::MockAsyncClient* async_client_;
  NiceMock<Stats::MockIsolatedStatsStore> stats_store_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  Event::MockDispatcher dispatcher_;
  Event::MockTimer* timer_;
  std::unique_ptr<GrpcAccessLoggerImpl> logger_;
  GrpcAccessLoggerImplTestHelper grpc_access_logger_impl_test_helper_;
  envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig config_;

  void setUpLogger(std::chrono::milliseconds expected_flush_interval = FlushInterval) {
    EXPECT_CALL(*timer_, enableTimer(expected_flush_interval, _));
    logger_ = std::make_unique<GrpcAccessLoggerImpl>(Grpc::RawAsyncClientPtr{async_client_},
                                                     config_, dispatcher_,
                                                     *stats_store_.rootScope(), server_context_);
  }
};

TEST_F(GrpcAccessLoggerImplTest, Log) {
  setUpLogger();
  grpc_access_logger_impl_test_helper_.expectSentMessage(R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test_log_name"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF");
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            1);
  // TCP logging shouldn't do anything.
  logger_->log(Protobuf::Empty());
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            1);
}

TEST_F(GrpcAccessLoggerImplTest, LogWithStats) {
  setUpLogger();
  std::string expected_message_yaml = R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test_log_name"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF";
  grpc_access_logger_impl_test_helper_.expectSentMessage(expected_message_yaml);
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            1);
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_dropped")
                .value()
                .get()
                .value(),
            0);

  grpc_access_logger_impl_test_helper_.expectSentMessage(
      expected_message_yaml, Grpc::Status::WellKnownGrpcStatus::Internal, 1);
  logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            1);
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_dropped")
                .value()
                .get()
                .value(),
            1);
}

TEST_F(GrpcAccessLoggerImplTest, StatsWithCustomPrefix) {
  *config_.mutable_stat_prefix() = "custom.";
  setUpLogger();
  grpc_access_logger_impl_test_helper_.expectSentMessage(R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test_log_name"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF");
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));
  EXPECT_EQ(
      stats_store_.findCounterByString("access_logs.open_telemetry_access_log.custom.logs_written")
          .value()
          .get()
          .value(),
      1);
}

TEST_F(GrpcAccessLoggerImplTest, TopLevelBufferFlushIntervalAndSizeBytesPreferred) {
  constexpr std::chrono::milliseconds TopLevelFlushInterval(250);
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  const uint32_t single_entry_size = static_cast<uint32_t>(entry.ByteSizeLong());

  config_.mutable_buffer_flush_interval()->set_nanos(
      std::chrono::duration_cast<std::chrono::nanoseconds>(TopLevelFlushInterval).count());
  config_.mutable_buffer_size_bytes()->set_value(single_entry_size + 1);
  setUpLogger(TopLevelFlushInterval);

  // First entry fits under top-level buffer_size_bytes (unlike common_config.buffer_size_bytes=0),
  // so it is buffered without flushing.
  logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));

  // Second entry crosses top-level buffer_size_bytes and flushes both entries together.
  grpc_access_logger_impl_test_helper_.expectSentMessage(R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test_log_name"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
          - severity_text: "test-severity-text"
  )EOF");
  logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            2);

  // Timer callback flushes a buffered entry and re-arms with the top-level flush interval.
  logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));
  grpc_access_logger_impl_test_helper_.expectSentMessage(R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test_log_name"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF");
  EXPECT_CALL(*timer_, enableTimer(TopLevelFlushInterval, _));
  timer_->invokeCallback();
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            3);
}

TEST_F(GrpcAccessLoggerImplTest, GrpcServiceTimeoutPassedInRequestOptions) {
  config_.mutable_grpc_service()->mutable_timeout()->set_seconds(5);
  config_.mutable_common_config()->mutable_grpc_service()->mutable_timeout()->set_seconds(2);
  setUpLogger();

  grpc_access_logger_impl_test_helper_.expectSentMessage(
      R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test_log_name"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF",
      Grpc::Status::WellKnownGrpcStatus::Ok, 0, "", std::chrono::milliseconds(5000));
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));
}

TEST_F(GrpcAccessLoggerImplTest, CommonConfigGrpcServiceTimeoutFallback) {
  config_.mutable_common_config()->mutable_grpc_service()->mutable_timeout()->set_seconds(3);
  setUpLogger();

  grpc_access_logger_impl_test_helper_.expectSentMessage(
      R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test_log_name"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF",
      Grpc::Status::WellKnownGrpcStatus::Ok, 0, "", std::chrono::milliseconds(3000));
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));
}

TEST_F(GrpcAccessLoggerImplTest, GrpcServiceZeroTimeoutLeavesRequestTimeoutUnset) {
  config_.mutable_grpc_service()->mutable_timeout()->set_seconds(0);
  setUpLogger();

  grpc_access_logger_impl_test_helper_.expectSentMessage(
      R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test_log_name"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF",
      Grpc::Status::WellKnownGrpcStatus::Ok, 0, "", std::nullopt);
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));
}

TEST_F(GrpcAccessLoggerImplTest, LogFailureLogsThrottledWarning) {
  setUpLogger();
  const std::string expected_message_yaml = R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test_log_name"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF";
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  const std::string expected_warning =
      "OTLP gRPC access log export failed (status=Unavailable, dropped=1): upstream unavailable";

  // Verify warnings emit at Envoy's default info log level and are throttled per logger instance.
  {
    Envoy::LogLevelSetter save_levels(spdlog::level::info);
    Envoy::StartStopRecording recording(Envoy::GetLogSink());

    // First failure logs immediately.
    grpc_access_logger_impl_test_helper_.expectSentMessage(
        expected_message_yaml, Grpc::Status::WellKnownGrpcStatus::Unavailable, 0,
        "upstream unavailable");
    logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));

    // Immediate retry within the 10s throttle window is suppressed.
    grpc_access_logger_impl_test_helper_.expectSentMessage(
        expected_message_yaml, Grpc::Status::WellKnownGrpcStatus::Unavailable, 0,
        "upstream unavailable");
    logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));

    // Still suppressed at +9s.
    time_system_.advanceTimeWait(std::chrono::seconds(9));
    grpc_access_logger_impl_test_helper_.expectSentMessage(
        expected_message_yaml, Grpc::Status::WellKnownGrpcStatus::Unavailable, 0,
        "upstream unavailable");
    logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));

    // Once the 10s window elapses, the next failure logs again.
    time_system_.advanceTimeWait(std::chrono::seconds(1));
    grpc_access_logger_impl_test_helper_.expectSentMessage(
        expected_message_yaml, Grpc::Status::WellKnownGrpcStatus::Unavailable, 0,
        "upstream unavailable");
    logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry));

    int matching_warnings = 0;
    for (const std::string& msg : recording.messages()) {
      if (msg.find("warning") != std::string::npos &&
          msg.find(expected_warning) != std::string::npos) {
        ++matching_warnings;
      }
    }
    EXPECT_EQ(2, matching_warnings);
  }
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_dropped")
                .value()
                .get()
                .value(),
            4);
}

TEST_F(GrpcAccessLoggerImplTest, PartialSuccessLogsThrottledWarning) {
  setUpLogger();
  const std::string expected_message_yaml = R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test_log_name"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF";
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");

  // Clean success without partial_success field emits no warning.
  grpc_access_logger_impl_test_helper_.expectSentMessage(expected_message_yaml);
  EXPECT_LOG_NOT_CONTAINS("warning", "OTLP gRPC access log export partial success",
                          logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry)));

  // Present-but-empty partial_success (0 rejected, empty error_message) emits no warning.
  grpc_access_logger_impl_test_helper_.expectSentMessage(
      expected_message_yaml, Grpc::Status::WellKnownGrpcStatus::Ok, 0, "", std::nullopt,
      /*force_partial_success_field=*/true);
  EXPECT_LOG_NOT_CONTAINS("warning", "OTLP gRPC access log export partial success",
                          logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry)));

  // First partial_success logs immediately.
  grpc_access_logger_impl_test_helper_.expectSentMessage(
      expected_message_yaml, Grpc::Status::WellKnownGrpcStatus::Ok, 1, "quota exceeded");
  EXPECT_LOG_CONTAINS(
      "warning",
      "OTLP gRPC access log export partial success: 1 of 1 log records rejected: quota exceeded",
      logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry)));

  // Immediate follow-up within the 10s window is suppressed.
  grpc_access_logger_impl_test_helper_.expectSentMessage(
      expected_message_yaml, Grpc::Status::WellKnownGrpcStatus::Ok, 1, "throttled");
  EXPECT_LOG_NOT_CONTAINS("warning", "OTLP gRPC access log export partial success",
                          logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry)));

  // After advancing 10s, empty error_message logs "empty message".
  time_system_.advanceTimeWait(std::chrono::seconds(10));
  grpc_access_logger_impl_test_helper_.expectSentMessage(
      expected_message_yaml, Grpc::Status::WellKnownGrpcStatus::Ok, 1, "");
  EXPECT_LOG_CONTAINS(
      "warning",
      "OTLP gRPC access log export partial success: 1 of 1 log records rejected: empty message",
      logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry)));

  // After advancing 10s, warning-only partial_success (0 rejected, non-empty message) logs and
  // still counts the record as written.
  time_system_.advanceTimeWait(std::chrono::seconds(10));
  grpc_access_logger_impl_test_helper_.expectSentMessage(
      expected_message_yaml, Grpc::Status::WellKnownGrpcStatus::Ok, 0, "warning only");
  EXPECT_LOG_CONTAINS(
      "warning",
      "OTLP gRPC access log export partial success: 0 of 1 log records rejected: warning only",
      logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry)));

  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            3);
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_dropped")
                .value()
                .get()
                .value(),
            3);
}

TEST_F(GrpcAccessLoggerImplTest, PartialSuccessExtremeRejectedCounts) {
  setUpLogger();
  const std::string expected_message_yaml = R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test_log_name"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF";
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");

  // Negative rejected_log_records logs a warning without wrapping to unsigned drop count.
  grpc_access_logger_impl_test_helper_.expectSentMessage(
      expected_message_yaml, Grpc::Status::WellKnownGrpcStatus::Ok, -1, "invalid negative count");
  EXPECT_LOG_CONTAINS("warning",
                      "OTLP gRPC access log export partial success: -1 of 1 log records rejected: "
                      "invalid negative count",
                      logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry)));
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            1);
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_dropped")
                .value()
                .get()
                .value(),
            0);

  // Values >= 2^32 must not truncate modulo 2^32 to 0; all sent records are counted as dropped.
  time_system_.advanceTimeWait(std::chrono::seconds(10));
  grpc_access_logger_impl_test_helper_.expectSentMessage(
      expected_message_yaml, Grpc::Status::WellKnownGrpcStatus::Ok, int64_t{1} << 32, "");
  EXPECT_LOG_CONTAINS("warning",
                      "OTLP gRPC access log export partial success: 4294967296 of 1 log records "
                      "rejected: empty message",
                      logger_->log(opentelemetry::proto::logs::v1::LogRecord(entry)));
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            1);
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_dropped")
                .value()
                .get()
                .value(),
            1);
}

class GrpcAccessLoggerCacheImplTest : public testing::Test {
public:
  GrpcAccessLoggerCacheImplTest()
      : async_client_(new Grpc::MockAsyncClient), factory_(new Grpc::MockAsyncClientFactory),
        logger_cache_(async_client_manager_, scope_, tls_, server_context_),
        grpc_access_logger_impl_test_helper_(server_context_.local_info_, async_client_, true) {
    EXPECT_CALL(async_client_manager_, factoryForGrpcService(_, _, true))
        .WillOnce([this](const envoy::config::core::v3::GrpcService&, Stats::Scope&, bool) {
          EXPECT_CALL(*factory_, createUncachedRawAsyncClient()).WillOnce([this] {
            return Grpc::RawAsyncClientPtr{async_client_};
          });
          return Grpc::AsyncClientFactoryPtr{factory_};
        });
  }

  Grpc::MockAsyncClient* async_client_;
  Grpc::MockAsyncClientFactory* factory_;
  Grpc::MockAsyncClientManager async_client_manager_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  NiceMock<Stats::MockIsolatedStatsStore> stats_store_;
  Stats::Scope& scope_{*stats_store_.rootScope()};
  NiceMock<ThreadLocal::MockInstance> tls_;
  GrpcAccessLoggerCacheImpl logger_cache_;
  GrpcAccessLoggerImplTestHelper grpc_access_logger_impl_test_helper_;
};

// Test that the logger is created according to the config (by inspecting the generated log).
TEST_F(GrpcAccessLoggerCacheImplTest, LoggerCreation) {
  envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig config;
  config.mutable_common_config()->set_log_name("test-log");
  config.mutable_common_config()->set_transport_api_version(
      envoy::config::core::v3::ApiVersion::V3);
  // Force a flush for every log entry.
  config.mutable_common_config()->mutable_buffer_size_bytes()->set_value(BUFFER_SIZE_BYTES);

  GrpcAccessLoggerSharedPtr logger =
      logger_cache_.getOrCreateLogger(config, Common::GrpcAccessLoggerType::HTTP);
  grpc_access_logger_impl_test_helper_.expectSentMessage(R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test-log"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF");
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  logger->log(opentelemetry::proto::logs::v1::LogRecord(entry));

  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            1);
}

TEST_F(GrpcAccessLoggerCacheImplTest, LoggerCreationResourceAttributes) {
  envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig config;
  config.mutable_common_config()->set_log_name("test_log");
  config.mutable_common_config()->set_transport_api_version(
      envoy::config::core::v3::ApiVersion::V3);
  // Force a flush for every log entry.
  config.mutable_common_config()->mutable_buffer_size_bytes()->set_value(BUFFER_SIZE_BYTES);

  opentelemetry::proto::common::v1::KeyValueList keyValueList;
  const auto kv_yaml = R"EOF(
values:
- key: host_name
  value:
    string_value: test_host_name
- key: k8s.pod.uid
  value:
    string_value: xxxx-xxxx-xxxx-xxxx
- key: k8s.pod.createtimestamp
  value:
     int_value: 1655429509
  )EOF";
  TestUtility::loadFromYaml(kv_yaml, keyValueList);
  *config.mutable_resource_attributes() = keyValueList;

  GrpcAccessLoggerSharedPtr logger =
      logger_cache_.getOrCreateLogger(config, Common::GrpcAccessLoggerType::HTTP);
  grpc_access_logger_impl_test_helper_.expectSentMessage(R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test_log"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
        - key: "host_name"
          value:
            string_value: "test_host_name"
        - key: k8s.pod.uid
          value:
            string_value: xxxx-xxxx-xxxx-xxxx
        - key: k8s.pod.createtimestamp
          value:
            int_value: 1655429509
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF");
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  logger->log(opentelemetry::proto::logs::v1::LogRecord(entry));
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            1);
}

class GrpcAccessLoggerDisableBuiltinImplTest : public testing::Test {
public:
  GrpcAccessLoggerDisableBuiltinImplTest()
      : async_client_(new Grpc::MockAsyncClient), factory_(new Grpc::MockAsyncClientFactory),
        logger_cache_(async_client_manager_, scope_, tls_, server_context_),
        grpc_access_logger_impl_test_helper_(server_context_.local_info_, async_client_, false) {
    EXPECT_CALL(async_client_manager_, factoryForGrpcService(_, _, true))
        .WillOnce([this](const envoy::config::core::v3::GrpcService&, Stats::Scope&, bool) {
          EXPECT_CALL(*factory_, createUncachedRawAsyncClient()).WillOnce([this] {
            return Grpc::RawAsyncClientPtr{async_client_};
          });
          return Grpc::AsyncClientFactoryPtr{factory_};
        });
  }

  Grpc::MockAsyncClient* async_client_;
  Grpc::MockAsyncClientFactory* factory_;
  Grpc::MockAsyncClientManager async_client_manager_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  NiceMock<Stats::MockIsolatedStatsStore> stats_store_;
  Stats::Scope& scope_{*stats_store_.rootScope()};
  NiceMock<ThreadLocal::MockInstance> tls_;
  GrpcAccessLoggerCacheImpl logger_cache_;
  GrpcAccessLoggerImplTestHelper grpc_access_logger_impl_test_helper_;
};

TEST_F(GrpcAccessLoggerDisableBuiltinImplTest, WithoutResourceAttributes) {
  envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig config;
  config.mutable_common_config()->set_log_name("test_log");
  config.mutable_common_config()->set_transport_api_version(
      envoy::config::core::v3::ApiVersion::V3);
  // Force a flush for every log entry.
  config.mutable_common_config()->mutable_buffer_size_bytes()->set_value(BUFFER_SIZE_BYTES);
  config.set_disable_builtin_labels(true);

  GrpcAccessLoggerSharedPtr logger =
      logger_cache_.getOrCreateLogger(config, Common::GrpcAccessLoggerType::HTTP);
  grpc_access_logger_impl_test_helper_.expectSentMessage(R"EOF(
  resource_logs:
    resource:
      attributes:
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF");
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  logger->log(opentelemetry::proto::logs::v1::LogRecord(entry));
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            1);
}

TEST_F(GrpcAccessLoggerDisableBuiltinImplTest, WithResourceAttributes) {
  envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig config;
  config.mutable_common_config()->set_log_name("test_log");
  config.mutable_common_config()->set_transport_api_version(
      envoy::config::core::v3::ApiVersion::V3);
  // Force a flush for every log entry.
  config.mutable_common_config()->mutable_buffer_size_bytes()->set_value(BUFFER_SIZE_BYTES);
  config.set_disable_builtin_labels(true);

  opentelemetry::proto::common::v1::KeyValueList keyValueList;
  const auto kv_yaml = R"EOF(
values:
- key: host_name
  value:
    string_value: test_host_name
- key: k8s.pod.uid
  value:
    string_value: xxxx-xxxx-xxxx-xxxx
- key: k8s.pod.createtimestamp
  value:
     int_value: 1655429509
  )EOF";
  TestUtility::loadFromYaml(kv_yaml, keyValueList);
  *config.mutable_resource_attributes() = keyValueList;

  GrpcAccessLoggerSharedPtr logger =
      logger_cache_.getOrCreateLogger(config, Common::GrpcAccessLoggerType::HTTP);
  grpc_access_logger_impl_test_helper_.expectSentMessage(R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "host_name"
          value:
            string_value: "test_host_name"
        - key: k8s.pod.uid
          value:
            string_value: xxxx-xxxx-xxxx-xxxx
        - key: k8s.pod.createtimestamp
          value:
            int_value: 1655429509
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF");
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  logger->log(opentelemetry::proto::logs::v1::LogRecord(entry));
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            1);
}

// Test that top-level log_name is preferred over common_config.log_name.
class GrpcAccessLoggerTopLevelLogNameTest : public testing::Test {
public:
  GrpcAccessLoggerTopLevelLogNameTest()
      : async_client_(new Grpc::MockAsyncClient), factory_(new Grpc::MockAsyncClientFactory),
        logger_cache_(async_client_manager_, scope_, tls_, server_context_),
        grpc_access_logger_impl_test_helper_(server_context_.local_info_, async_client_, true) {
    EXPECT_CALL(async_client_manager_, factoryForGrpcService(_, _, true))
        .WillOnce([this](const envoy::config::core::v3::GrpcService&, Stats::Scope&, bool) {
          EXPECT_CALL(*factory_, createUncachedRawAsyncClient()).WillOnce([this] {
            return Grpc::RawAsyncClientPtr{async_client_};
          });
          return Grpc::AsyncClientFactoryPtr{factory_};
        });
  }

  Grpc::MockAsyncClient* async_client_;
  Grpc::MockAsyncClientFactory* factory_;
  Grpc::MockAsyncClientManager async_client_manager_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  NiceMock<Stats::MockIsolatedStatsStore> stats_store_;
  Stats::Scope& scope_{*stats_store_.rootScope()};
  NiceMock<ThreadLocal::MockInstance> tls_;
  GrpcAccessLoggerCacheImpl logger_cache_;
  GrpcAccessLoggerImplTestHelper grpc_access_logger_impl_test_helper_;
};

// Verifies that top-level log_name takes precedence over common_config.log_name.
TEST_F(GrpcAccessLoggerTopLevelLogNameTest, TopLevelLogNamePreferred) {
  envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig config;
  // Set both top-level and common_config log_name.
  config.set_log_name("top_level_log_name");
  config.mutable_common_config()->set_log_name("common_config_log_name");
  config.mutable_common_config()->set_transport_api_version(
      envoy::config::core::v3::ApiVersion::V3);
  // Force a flush for every log entry.
  config.mutable_common_config()->mutable_buffer_size_bytes()->set_value(BUFFER_SIZE_BYTES);

  GrpcAccessLoggerSharedPtr logger =
      logger_cache_.getOrCreateLogger(config, Common::GrpcAccessLoggerType::HTTP);
  // Verify that top_level_log_name is used, not common_config_log_name.
  grpc_access_logger_impl_test_helper_.expectSentMessage(R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "top_level_log_name"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF");
  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  logger->log(opentelemetry::proto::logs::v1::LogRecord(entry));
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            1);
}

// Verifies that resource detectors are properly instantiated and populate resource attributes in
// GrpcAccessLoggerCacheImpl.
class GrpcAccessLoggerResourceDetectorsTest : public testing::Test {
public:
  GrpcAccessLoggerResourceDetectorsTest()
      : async_client_(new Grpc::MockAsyncClient), factory_(new Grpc::MockAsyncClientFactory),
        logger_cache_(async_client_manager_, scope_, tls_, server_context_),
        grpc_access_logger_impl_test_helper_(server_context_.local_info_, async_client_, true) {
    EXPECT_CALL(async_client_manager_, factoryForGrpcService(_, _, true))
        .WillOnce([this](const envoy::config::core::v3::GrpcService&, Stats::Scope&, bool) {
          EXPECT_CALL(*factory_, createUncachedRawAsyncClient()).WillOnce([this] {
            return Grpc::RawAsyncClientPtr{async_client_};
          });
          return Grpc::AsyncClientFactoryPtr{factory_};
        });
  }

  Grpc::MockAsyncClient* async_client_;
  Grpc::MockAsyncClientFactory* factory_;
  Grpc::MockAsyncClientManager async_client_manager_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  NiceMock<Stats::MockIsolatedStatsStore> stats_store_;
  Stats::Scope& scope_{*stats_store_.rootScope()};
  NiceMock<ThreadLocal::MockInstance> tls_;
  GrpcAccessLoggerCacheImpl logger_cache_;
  GrpcAccessLoggerImplTestHelper grpc_access_logger_impl_test_helper_;
};

TEST_F(GrpcAccessLoggerResourceDetectorsTest, ResourceDetectorsPopulated) {
  envoy::extensions::access_loggers::open_telemetry::v3::OpenTelemetryAccessLogConfig config;
  config.set_log_name("test_log");
  config.mutable_common_config()->set_transport_api_version(
      envoy::config::core::v3::ApiVersion::V3);
  config.mutable_common_config()->mutable_buffer_size_bytes()->set_value(BUFFER_SIZE_BYTES);

  auto* detector = config.add_resource_detectors();
  detector->set_name("envoy.tracers.opentelemetry.resource_detectors.environment");
  envoy::extensions::tracers::opentelemetry::resource_detectors::v3::
      EnvironmentResourceDetectorConfig env_config;
  std::ignore = detector->mutable_typed_config()->PackFrom(env_config);

  TestEnvironment::setEnvVar("OTEL_RESOURCE_ATTRIBUTES", "service.name=my-service", 1);

  GrpcAccessLoggerSharedPtr logger =
      logger_cache_.getOrCreateLogger(config, Common::GrpcAccessLoggerType::HTTP);

  grpc_access_logger_impl_test_helper_.expectSentMessage(R"EOF(
  resource_logs:
    resource:
      attributes:
        - key: "log_name"
          value:
            string_value: "test_log"
        - key: "zone_name"
          value:
            string_value: "zone_name"
        - key: "cluster_name"
          value:
            string_value: "cluster_name"
        - key: "node_name"
          value:
            string_value: "node_name"
        - key: "service.name"
          value:
            string_value: "my-service"
    scope_logs:
      - log_records:
          - severity_text: "test-severity-text"
  )EOF");

  opentelemetry::proto::logs::v1::LogRecord entry;
  entry.set_severity_text("test-severity-text");
  logger->log(opentelemetry::proto::logs::v1::LogRecord(entry));
  EXPECT_EQ(stats_store_.findCounterByString("access_logs.open_telemetry_access_log.logs_written")
                .value()
                .get()
                .value(),
            1);

  TestEnvironment::unsetEnvVar("OTEL_RESOURCE_ATTRIBUTES");
}

} // namespace
} // namespace OpenTelemetry
} // namespace AccessLoggers
} // namespace Extensions
} // namespace Envoy

#include <sys/types.h>

#include <chrono>
#include <format>
#include <map>
#include <optional>

#include "envoy/common/exception.h"
#include "envoy/registry/registry.h"

#include "source/common/tracing/http_tracer_impl.h"
#include "source/common/version/version.h"
#include "source/extensions/tracers/opentelemetry/opentelemetry_tracer_impl.h"
#include "source/extensions/tracers/opentelemetry/span_context_extractor.h"
#include "source/extensions/tracers/opentelemetry/trace_exporter.h"

#include "test/mocks/common.h"
#include "test/mocks/server/tracer_factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/tracing/mocks.h"
#include "test/test_common/registry.h"
#include "test/test_common/utility.h"

#include "absl/status/statusor.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Tracers {
namespace OpenTelemetry {

using testing::_;
using testing::InSequence;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;
using testing::StrictMock;

class MockResourceProvider : public ResourceProvider {
public:
  MOCK_METHOD(Resource, getResource,
              (const Protobuf::RepeatedPtrField<envoy::config::core::v3::TypedExtensionConfig>&
                   resource_detectors,
               Server::Configuration::ServerFactoryContext& context, absl::string_view service_name,
               const ResourceProviderOptions& options),
              (const));
};

namespace {

class DummyTraceExporter : public OpenTelemetryTraceExporter {
public:
  bool log(const ExportTraceServiceRequest& /*request*/) override {
    logged_count_++;
    return true;
  }

  inline static std::atomic<uint32_t> logged_count_{0};
};

class DummyTraceExporterFactory : public OpenTelemetryTraceExporterFactory {
public:
  absl::StatusOr<OpenTelemetryTraceExporterPtr>
  createExporter(const Protobuf::Message& config,
                 Server::Configuration::TracerFactoryContext& /*context*/) const override {
    EXPECT_NE(Envoy::Protobuf::DynamicCastMessage<Protobuf::Empty>(&config), nullptr);
    return std::make_unique<DummyTraceExporter>();
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Empty>();
  }

  std::string name() const override {
    return "envoy.tracers.opentelemetry.exporters.dummy_tracer_impl_test";
  }
};

REGISTER_FACTORY(DummyTraceExporterFactory, OpenTelemetryTraceExporterFactory);

class NullTraceExporterFactory : public OpenTelemetryTraceExporterFactory {
public:
  absl::StatusOr<OpenTelemetryTraceExporterPtr>
  createExporter(const Protobuf::Message& /*config*/,
                 Server::Configuration::TracerFactoryContext& /*context*/) const override {
    return OpenTelemetryTraceExporterPtr(nullptr);
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Duration>();
  }

  std::string name() const override {
    return "envoy.tracers.opentelemetry.exporters.null_tracer_test";
  }
};

REGISTER_FACTORY(NullTraceExporterFactory, OpenTelemetryTraceExporterFactory);

class MockSampler : public Sampler {
public:
  MOCK_METHOD(SamplingResult, shouldSample,
              (const StreamInfo::StreamInfo& stream_info,
               const std::optional<SpanContext> parent_context, const std::string& trace_id,
               const std::string& name, OTelSpanKind spankind,
               OptRef<const Tracing::TraceContext> trace_context,
               const std::vector<SpanContext>& links),
              (override));
  MOCK_METHOD(std::string, getDescription, (), (const, override));
};

class MockSamplerFactory : public SamplerFactory {
public:
  MOCK_METHOD(SamplerSharedPtr, createSampler,
              (const Protobuf::Message& config,
               Server::Configuration::TracerFactoryContext& context),
              (override));

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }

  std::string name() const override { return "envoy.tracers.opentelemetry.samplers.mock"; }
};

} // namespace

class OpenTelemetryDriverTest : public testing::Test {
public:
  OpenTelemetryDriverTest() = default;

  void setup(envoy::config::trace::v3::OpenTelemetryConfig& opentelemetry_config) {
    auto mock_client_factory = std::make_unique<NiceMock<Grpc::MockAsyncClientFactory>>();
    auto mock_client = std::make_unique<NiceMock<Grpc::MockAsyncClient>>();
    mock_client_ = mock_client.get();
    ON_CALL(*mock_client_factory, createUncachedRawAsyncClient())
        .WillByDefault(Return(ByMove(std::move(mock_client))));
    auto& factory_context = context_.server_factory_context_;
    ON_CALL(factory_context, runtime()).WillByDefault(ReturnRef(runtime_));
    ON_CALL(factory_context.cluster_manager_.async_client_manager_, factoryForGrpcService(_, _, _))
        .WillByDefault(Return(ByMove(std::move(mock_client_factory))));
    ON_CALL(factory_context, scope()).WillByDefault(ReturnRef(scope_));

    Resource resource;
    resource.attributes_.insert(std::pair<std::string, std::string>("key1", "val1"));

    auto mock_resource_provider = NiceMock<MockResourceProvider>();
    EXPECT_CALL(mock_resource_provider, getResource(_, _, _, _)).WillRepeatedly(Return(resource));

    driver_ = std::make_unique<Driver>(opentelemetry_config, context_, mock_resource_provider);
  }

  void setupValidDriver() {
    const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    )EOF";
    envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
    TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

    setup(opentelemetry_config);
  }

  void setupValidDriverWithHttpExporter() {
    const std::string yaml_string = R"EOF(
    http_service:
      http_uri:
        cluster: "my_o11y_backend"
        uri: "https://some-o11y.com/otlp/v1/traces"
        timeout: 0.250s
      request_headers_to_add:
      - header:
          key: "Authorization"
          value: "auth-token"
    )EOF";
    envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
    TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

    setup(opentelemetry_config);
  }

  void setupValidDriverWithAlwaysOnSampler() {
    const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    sampler:
      name: envoy.tracers.opentelemetry.samplers.always_on
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.tracers.opentelemetry.samplers.v3.AlwaysOnSamplerConfig
    )EOF";
    envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
    TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

    setup(opentelemetry_config);
  }

  void setupValidDriverHonoringParentSamplingDecision(
      absl::string_view incoming_trace_context = "TRACE_CONTEXT") {
    const std::string yaml_string = fmt::format(R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    incoming_trace_context: [{}]
    honor_parent_sampling_decision: true
    )EOF",
                                                incoming_trace_context);
    envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
    TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

    setup(opentelemetry_config);
  }

  void setupValidDriverWithAlwaysOnSamplerHonoringParentSamplingDecision() {
    const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    sampler:
      name: envoy.tracers.opentelemetry.samplers.always_on
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.tracers.opentelemetry.samplers.v3.AlwaysOnSamplerConfig
    honor_parent_sampling_decision: true
    )EOF";
    envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
    TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

    setup(opentelemetry_config);
  }

  // Starts a span for a request with the given traceparent (or none if empty) and returns
  // whether the span is sampled.
  bool startSpanAndGetSampled(const std::string& traceparent, Tracing::Decision decision) {
    Tracing::TestTraceContextImpl request_headers{
        {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
    if (!traceparent.empty()) {
      request_headers.set("traceparent", traceparent);
    }
    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, decision);
    return dynamic_cast<Span*>(span.get())->sampled();
  }

  void setupValidDriverWithCustomExporter() {
    const std::string yaml_string = R"EOF(
    exporter:
      name: envoy.tracers.opentelemetry.exporters.dummy_tracer_impl_test
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Empty
    )EOF";
    envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
    TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

    setup(opentelemetry_config);
  }

  void setupValidDriverWithTraceContext(absl::string_view incoming, absl::string_view outgoing) {
    const std::string yaml_string = fmt::format(R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    incoming_trace_context: [{}]
    outgoing_trace_context: [{}]
    )EOF",
                                                incoming, outgoing);
    envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
    TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

    setup(opentelemetry_config);
  }

protected:
  const std::string operation_name_{"test"};
  NiceMock<Envoy::Server::Configuration::MockTracerFactoryContext> context_;
  NiceMock<Envoy::Tracing::MockConfig> mock_tracing_config_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
  Event::SimulatedTimeSystem time_system_;
  NiceMock<Grpc::MockAsyncClient>* mock_client_{nullptr};
  envoy::config::trace::v3::OpenTelemetryConfig config_;
  Tracing::DriverPtr driver_;
  NiceMock<Runtime::MockLoader> runtime_;
  NiceMock<Event::MockTimer>* timer_;
  NiceMock<Stats::MockIsolatedStatsStore> stats_;
  Stats::Scope& scope_{*stats_.rootScope()};
};

// Tests the tracer initialization with the gRPC exporter
TEST_F(OpenTelemetryDriverTest, InitializeDriverValidConfig) {
  setupValidDriver();
  EXPECT_NE(driver_, nullptr);
}

// Tests the tracer initialization with the custom exporter
TEST_F(OpenTelemetryDriverTest, InitializeDriverValidConfigCustomExporter) {
  setupValidDriverWithCustomExporter();
  EXPECT_NE(driver_, nullptr);
}

// Tests exporting a span with custom exporter
TEST_F(OpenTelemetryDriverTest, ExportOTLPSpanCustomExporter) {
  DummyTraceExporter::logged_count_ = 0;
  setupValidDriverWithCustomExporter();

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .WillRepeatedly(Return(1));

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span, nullptr);

  span->finishSpan();

  EXPECT_EQ(1U, DummyTraceExporter::logged_count_);
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Tests the tracer initialization with the HTTP exporter
TEST_F(OpenTelemetryDriverTest, InitializeDriverValidConfigHttpExporter) {
  setupValidDriverWithHttpExporter();
  EXPECT_NE(driver_, nullptr);
}

// Verifies that set_telemetry_sdk_resource_attributes=false is passed to ResourceProvider
TEST_F(OpenTelemetryDriverTest, PassSetTelemetrySdkResourceAttributesFalse) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    set_telemetry_sdk_resource_attributes: false
    )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

  auto mock_client_factory = std::make_unique<NiceMock<Grpc::MockAsyncClientFactory>>();
  auto mock_client = std::make_unique<NiceMock<Grpc::MockAsyncClient>>();
  mock_client_ = mock_client.get();
  ON_CALL(*mock_client_factory, createUncachedRawAsyncClient())
      .WillByDefault(Return(ByMove(std::move(mock_client))));
  auto& factory_context = context_.server_factory_context_;
  ON_CALL(factory_context, runtime()).WillByDefault(ReturnRef(runtime_));
  ON_CALL(factory_context.cluster_manager_.async_client_manager_, factoryForGrpcService(_, _, _))
      .WillByDefault(Return(ByMove(std::move(mock_client_factory))));
  ON_CALL(factory_context, scope()).WillByDefault(ReturnRef(scope_));

  Resource resource;
  auto mock_resource_provider = NiceMock<MockResourceProvider>();

  ResourceProviderOptions expected_options;
  expected_options.set_telemetry_sdk_resource_attributes = false;
  EXPECT_CALL(mock_resource_provider, getResource(_, _, _, expected_options))
      .WillOnce(Return(resource));

  driver_ = std::make_unique<Driver>(opentelemetry_config, context_, mock_resource_provider);
}

// Verifies that set_telemetry_sdk_resource_attributes defaults to true
TEST_F(OpenTelemetryDriverTest, PassSetTelemetrySdkResourceAttributesDefaultTrue) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

  auto mock_client_factory = std::make_unique<NiceMock<Grpc::MockAsyncClientFactory>>();
  auto mock_client = std::make_unique<NiceMock<Grpc::MockAsyncClient>>();
  mock_client_ = mock_client.get();
  ON_CALL(*mock_client_factory, createUncachedRawAsyncClient())
      .WillByDefault(Return(ByMove(std::move(mock_client))));
  auto& factory_context = context_.server_factory_context_;
  ON_CALL(factory_context, runtime()).WillByDefault(ReturnRef(runtime_));
  ON_CALL(factory_context.cluster_manager_.async_client_manager_, factoryForGrpcService(_, _, _))
      .WillByDefault(Return(ByMove(std::move(mock_client_factory))));
  ON_CALL(factory_context, scope()).WillByDefault(ReturnRef(scope_));

  Resource resource;
  auto mock_resource_provider = NiceMock<MockResourceProvider>();

  ResourceProviderOptions expected_options;
  EXPECT_CALL(mock_resource_provider, getResource(_, _, _, expected_options))
      .WillOnce(Return(resource));

  driver_ = std::make_unique<Driver>(opentelemetry_config, context_, mock_resource_provider);
}

// Verifies that set_service_name_resource_attribute=false is passed to ResourceProvider
TEST_F(OpenTelemetryDriverTest, PassSetServiceNameResourceAttributeFalse) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    set_service_name_resource_attribute: false
    )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

  auto mock_client_factory = std::make_unique<NiceMock<Grpc::MockAsyncClientFactory>>();
  auto mock_client = std::make_unique<NiceMock<Grpc::MockAsyncClient>>();
  mock_client_ = mock_client.get();
  ON_CALL(*mock_client_factory, createUncachedRawAsyncClient())
      .WillByDefault(Return(ByMove(std::move(mock_client))));
  auto& factory_context = context_.server_factory_context_;
  ON_CALL(factory_context, runtime()).WillByDefault(ReturnRef(runtime_));
  ON_CALL(factory_context.cluster_manager_.async_client_manager_, factoryForGrpcService(_, _, _))
      .WillByDefault(Return(ByMove(std::move(mock_client_factory))));
  ON_CALL(factory_context, scope()).WillByDefault(ReturnRef(scope_));

  Resource resource;
  auto mock_resource_provider = NiceMock<MockResourceProvider>();

  ResourceProviderOptions expected_options;
  expected_options.set_service_name_resource_attribute = false;
  EXPECT_CALL(mock_resource_provider, getResource(_, _, _, expected_options))
      .WillOnce(Return(resource));

  driver_ = std::make_unique<Driver>(opentelemetry_config, context_, mock_resource_provider);
}

// Verifies that set_service_name_resource_attribute defaults to true
TEST_F(OpenTelemetryDriverTest, PassSetServiceNameResourceAttributeDefaultTrue) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

  auto mock_client_factory = std::make_unique<NiceMock<Grpc::MockAsyncClientFactory>>();
  auto mock_client = std::make_unique<NiceMock<Grpc::MockAsyncClient>>();
  mock_client_ = mock_client.get();
  ON_CALL(*mock_client_factory, createUncachedRawAsyncClient())
      .WillByDefault(Return(ByMove(std::move(mock_client))));
  auto& factory_context = context_.server_factory_context_;
  ON_CALL(factory_context, runtime()).WillByDefault(ReturnRef(runtime_));
  ON_CALL(factory_context.cluster_manager_.async_client_manager_, factoryForGrpcService(_, _, _))
      .WillByDefault(Return(ByMove(std::move(mock_client_factory))));
  ON_CALL(factory_context, scope()).WillByDefault(ReturnRef(scope_));

  Resource resource;
  auto mock_resource_provider = NiceMock<MockResourceProvider>();

  ResourceProviderOptions expected_options;
  EXPECT_CALL(mock_resource_provider, getResource(_, _, _, expected_options))
      .WillOnce(Return(resource));

  driver_ = std::make_unique<Driver>(opentelemetry_config, context_, mock_resource_provider);
}

// Verifies that set_instrumentation_scope=false omits scope name and version
TEST_F(OpenTelemetryDriverTest, SetInstrumentationScopeFalse) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    set_instrumentation_scope: false
    )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

  setup(opentelemetry_config);

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             "test", {Tracing::Reason::Sampling, true});
  EXPECT_NE(span, nullptr);

  constexpr absl::string_view request_yaml = R"(
resource_spans:
  resource:
    attributes:
      key: "service.name"
      value:
        string_value: "unknown_service:envoy"
      key: "key1"
      value:
        string_value: "val1"
  scope_spans:
    scope: {{}}
    spans:
      name: "test"
      kind: SPAN_KIND_SERVER
      start_time_unix_nano: {}
      end_time_unix_nano: {}
      flags: 257
  )";
  opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest request_proto;
  SystemTime timestamp = time_system_.systemTime();
  ON_CALL(stream_info_, startTime()).WillByDefault(Return(timestamp));

  int64_t timestamp_ns = std::chrono::nanoseconds(timestamp.time_since_epoch()).count();

  TestUtility::loadFromYaml(fmt::format(request_yaml, timestamp_ns, timestamp_ns), request_proto);
  auto* expected_span =
      request_proto.mutable_resource_spans(0)->mutable_scope_spans(0)->mutable_spans(0);
  expected_span->set_trace_id(absl::HexStringToBytes(span->getTraceId()));
  expected_span->set_span_id(absl::HexStringToBytes(span->getSpanId()));

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .WillRepeatedly(Return(1));
  EXPECT_CALL(
      *mock_client_,
      sendRaw(_, _, Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(request_proto), _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies that when a gRPC async client fails to initialize, spans are dropped
// gracefully and spans_dropped metric is incremented.
TEST_F(OpenTelemetryDriverTest, UnconfiguredExporterIncrementsSpansDropped) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

  auto mock_client_factory = std::make_unique<NiceMock<Grpc::MockAsyncClientFactory>>();
  EXPECT_CALL(*mock_client_factory, createUncachedRawAsyncClient())
      .WillOnce(Return(absl::InternalError("gRPC client creation failed")));

  auto& factory_context = context_.server_factory_context_;
  ON_CALL(factory_context, runtime()).WillByDefault(ReturnRef(runtime_));
  ON_CALL(factory_context.cluster_manager_.async_client_manager_, factoryForGrpcService(_, _, _))
      .WillByDefault(Return(ByMove(std::move(mock_client_factory))));
  ON_CALL(factory_context, scope()).WillByDefault(ReturnRef(scope_));

  Resource resource;
  auto mock_resource_provider = NiceMock<MockResourceProvider>();
  EXPECT_CALL(mock_resource_provider, getResource(_, _, _, _)).WillRepeatedly(Return(resource));

  driver_ = std::make_unique<Driver>(opentelemetry_config, context_, mock_resource_provider);

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  SystemTime timestamp = time_system_.systemTime();
  ON_CALL(stream_info_, startTime()).WillByDefault(Return(timestamp));

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .WillRepeatedly(Return(1));

  span->finishSpan();

  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_dropped").value());
  EXPECT_EQ(0U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies that when custom exporter factory returns nullptr, spans are dropped
// gracefully and spans_dropped metric is incremented.
TEST_F(OpenTelemetryDriverTest, NullCustomExporterIncrementsSpansDropped) {
  const std::string yaml_string = R"EOF(
    exporter:
      name: envoy.tracers.opentelemetry.exporters.null_tracer_test
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Duration
    )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

  setup(opentelemetry_config);

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  SystemTime timestamp = time_system_.systemTime();
  ON_CALL(stream_info_, startTime()).WillByDefault(Return(timestamp));

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .WillRepeatedly(Return(1));

  span->finishSpan();

  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_dropped").value());
  EXPECT_EQ(0U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies that the tracer cannot be configured with multiple exporters at the same time
TEST_F(OpenTelemetryDriverTest, MultipleExportersConfigured) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    http_service:
      http_uri:
        cluster: "my_o11y_backend"
        uri: "https://some-o11y.com/otlp/v1/traces"
        timeout: 0.250s
    exporter:
      name: envoy.tracers.opentelemetry.exporters.dummy_tracer_impl_test
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Empty
    )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);
  EXPECT_THROW_WITH_MESSAGE(
      setup(opentelemetry_config), EnvoyException,
      "OpenTelemetry Tracer must have exactly one of gRPC, HTTP, or custom exporter configured.");
  EXPECT_EQ(driver_, nullptr);
}

// Verifies that an exception is thrown when an unknown custom exporter factory
// is configured
TEST_F(OpenTelemetryDriverTest, CustomExporterFactoryNotFound) {
  const std::string yaml_string = R"EOF(
    exporter:
      name: envoy.tracers.opentelemetry.exporters.unknown
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Timestamp
    )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);

  EXPECT_THROW_WITH_MESSAGE(setup(opentelemetry_config), EnvoyException,
                            "OpenTelemetry trace exporter factory not found: "
                            "'envoy.tracers.opentelemetry.exporters.unknown'");
  EXPECT_EQ(driver_, nullptr);
}

// Verifies that an exception is thrown when an invalid opaque configuration is
// provided to a custom exporter factory.
TEST_F(OpenTelemetryDriverTest, CustomExporterInvalidOpaqueConfig) {
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  auto* exporter = opentelemetry_config.mutable_exporter();
  exporter->set_name("envoy.tracers.opentelemetry.exporters.dummy_tracer_impl_test");
  exporter->mutable_typed_config()->set_type_url("type.googleapis.com/google.protobuf.Empty");
  exporter->mutable_typed_config()->set_value("invalid_protobuf_data_\xff\xff");

  EXPECT_THROW_WITH_REGEX(setup(opentelemetry_config), EnvoyException,
                          ".*Failed to translate opaque config for "
                          "OpenTelemetry trace exporter factory "
                          "'envoy.tracers.opentelemetry.exporters.dummy_tracer_impl_test'.*");
  EXPECT_EQ(driver_, nullptr);
}

// Verifies traceparent/tracestate headers are properly parsed and propagated
TEST_F(OpenTelemetryDriverTest, ParseSpanContextFromHeadersTest) {
  // Set up driver
  setupValidDriver();

  // Add the OTLP headers to the request headers
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  // traceparent header is "version-trace_id-parent_id-trace_flags"
  // See https://w3c.github.io/trace-context/#traceparent-header
  const std::string version = "00";
  const uint64_t trace_id_high = 0;
  const uint64_t trace_id_low = 1;
  const std::string trace_id_hex =
      absl::StrCat(Hex::uint64ToHex(trace_id_high), Hex::uint64ToHex(trace_id_low));
  const uint64_t parent_span_id = 2;
  const std::string trace_flags = "01";
  const std::vector<std::string> v = {version, trace_id_hex, Hex::uint64ToHex(parent_span_id),
                                      trace_flags};
  const std::string parent_trace_header = absl::StrJoin(v, "-");
  request_headers.set(OpenTelemetryConstants::get().TRACE_PARENT.key(), parent_trace_header);
  // Also add tracestate.
  request_headers.set(OpenTelemetryConstants::get().TRACE_STATE.key(), "test=foo");

  // Mock the random call for generating span ID so we can check it later.
  const uint64_t new_span_id = 3;
  NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
      context_.server_factory_context_.api_.random_;
  ON_CALL(mock_random_generator_, random()).WillByDefault(Return(new_span_id));

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});

  EXPECT_EQ(span->getTraceId(), trace_id_hex);

  // Remove headers, then inject context into header from the span.
  request_headers.remove(OpenTelemetryConstants::get().TRACE_PARENT.key());
  request_headers.remove(OpenTelemetryConstants::get().TRACE_STATE.key());
  span->injectContext(request_headers, Tracing::UpstreamContext());

  auto sampled_entry = request_headers.get(OpenTelemetryConstants::get().TRACE_PARENT.key());
  EXPECT_EQ(sampled_entry.has_value(), true);
  EXPECT_EQ(
      sampled_entry.value(),
      absl::StrJoin({version, trace_id_hex, Hex::uint64ToHex(new_span_id), trace_flags}, "-"));

  auto sampled_tracestate_entry =
      request_headers.get(OpenTelemetryConstants::get().TRACE_STATE.key());
  EXPECT_EQ(sampled_tracestate_entry.has_value(), true);
  EXPECT_EQ(sampled_tracestate_entry.value(), "test=foo");
  constexpr absl::string_view request_yaml = R"(
resource_spans:
  resource:
    attributes:
      key: "service.name"
      value:
        string_value: "unknown_service:envoy"
      key: "key1"
      value:
        string_value: "val1"
  scope_spans:
    scope:
      name: "envoy"
      version: {}
    spans:
      trace_id: "AAA"
      span_id: "AAA"
      name: "test"
      kind: SPAN_KIND_SERVER
      start_time_unix_nano: {}
      end_time_unix_nano: {}
      trace_state: "test=foo"
      flags: 769
  )";
  opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest request_proto;
  SystemTime timestamp = time_system_.systemTime();
  ON_CALL(stream_info_, startTime()).WillByDefault(Return(timestamp));

  int64_t timestamp_ns = std::chrono::nanoseconds(timestamp.time_since_epoch()).count();
  absl::string_view envoy_version = Envoy::VersionInfo::version();

  TestUtility::loadFromYaml(fmt::format(request_yaml, envoy_version, timestamp_ns, timestamp_ns),
                            request_proto);
  auto* expected_span =
      request_proto.mutable_resource_spans(0)->mutable_scope_spans(0)->mutable_spans(0);
  expected_span->set_trace_id(absl::HexStringToBytes(trace_id_hex));
  expected_span->set_span_id(absl::HexStringToBytes(absl::StrCat(Hex::uint64ToHex(new_span_id))));
  expected_span->set_parent_span_id(
      absl::HexStringToBytes(absl::StrCat(Hex::uint64ToHex(parent_span_id))));

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  EXPECT_CALL(
      *mock_client_,
      sendRaw(_, _, Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(request_proto), _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies span is properly created when the incoming request has no traceparent/tracestate headers
TEST_F(OpenTelemetryDriverTest, GenerateSpanContextWithoutHeadersTest) {
  // Set up driver
  setupValidDriver();

  // Add the OTLP headers to the request headers
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  // Mock the random call for generating trace and span IDs so we can check it later.
  const uint64_t trace_id_high = 1;
  const uint64_t trace_id_low = 2;
  const uint64_t new_span_id = 3;
  NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
      context_.server_factory_context_.api_.random_;
  // The tracer should generate three random numbers for the trace high, trace low, and span id.
  {
    InSequence s;

    EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(trace_id_high));
    EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(trace_id_low));
    EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(new_span_id));
  }

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});

  // Remove headers, then inject context into header from the span.
  request_headers.remove(OpenTelemetryConstants::get().TRACE_PARENT.key());
  span->injectContext(request_headers, Tracing::UpstreamContext());

  auto sampled_entry = request_headers.get(OpenTelemetryConstants::get().TRACE_PARENT.key());

  // Ends in 01 because span should be sampled. See
  // https://w3c.github.io/trace-context/#trace-flags.
  EXPECT_EQ(sampled_entry.has_value(), true);
  EXPECT_EQ(sampled_entry.value(), "00-00000000000000010000000000000002-0000000000000003-01");
}

// Tests that `Span::updateParent()` updates a span's trace ID and tracestate when the span was
// originally created without a trace context.
TEST_F(OpenTelemetryDriverTest, UpdateParentOnFreshSpan) {
  setupValidDriver();

  NiceMock<Random::MockRandomGenerator>& mock_random =
      context_.server_factory_context_.api_.random_;
  ON_CALL(mock_random, random()).WillByDefault(Return(4));

  for (const bool request_level_tracing_enabled : {false, true}) {
    for (const bool preserve_headers : {false, true}) {
      SCOPED_TRACE(testing::Message()
                   << "request_level_tracing_enabled: " << request_level_tracing_enabled
                   << ", preserve_headers: " << preserve_headers);

      EXPECT_CALL(stream_info_, traceReason)
          .WillOnce(Return(request_level_tracing_enabled ? Tracing::Reason::Sampling
                                                         : Tracing::Reason::NotTraceable));
      Tracing::TestTraceContextImpl request_headers{
          {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
      Tracing::SpanPtr span =
          driver_->startSpan(mock_tracing_config_, request_headers, stream_info_, operation_name_,
                             {Tracing::Reason::Sampling, true});
      EXPECT_EQ(span->getTraceId(), "00000000000000040000000000000004");
      EXPECT_EQ(span->getSpanId(), "0000000000000004");

      request_headers.set(OpenTelemetryConstants::get().TRACE_PARENT.key(),
                          "00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-bbbbbbbbbbbbbbbb-01");
      request_headers.set(OpenTelemetryConstants::get().TRACE_STATE.key(), "baz=456");
      span->updateParent(request_headers, preserve_headers);
      EXPECT_EQ(span->getTraceId(), "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
      EXPECT_EQ(span->getTracestate(), "baz=456");

      Tracing::TestTraceContextImpl headers;
      span->injectContext(headers, Tracing::UpstreamContext());
      if (preserve_headers) {
        EXPECT_EQ(headers.get(OpenTelemetryConstants::get().TRACE_PARENT.key()), std::nullopt);
        EXPECT_EQ(headers.get(OpenTelemetryConstants::get().TRACE_STATE.key()), std::nullopt);
      } else {
        EXPECT_EQ(headers.get(OpenTelemetryConstants::get().TRACE_PARENT.key()),
                  std::format("00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-{}-{}", span->getSpanId(),
                              request_level_tracing_enabled ? "01" : "00"));
        EXPECT_EQ(headers.get(OpenTelemetryConstants::get().TRACE_STATE.key()), "baz=456");
      }
    }
  }
}

// Tests the behavior of `Span::updateParent()` on a span created with a different trace context
// than the one provided to `updateParent()`.
TEST_F(OpenTelemetryDriverTest, UpdateParentOnSpanCreatedWithTraceContext) {
  setupValidDriver();

  for (const bool request_level_tracing_enabled : {false, true}) {
    for (const bool preserve_headers : {false, true}) {
      SCOPED_TRACE(testing::Message()
                   << "request_level_tracing_enabled: " << request_level_tracing_enabled
                   << ", preserve_headers: " << preserve_headers);

      EXPECT_CALL(stream_info_, traceReason)
          .WillOnce(Return(request_level_tracing_enabled ? Tracing::Reason::Sampling
                                                         : Tracing::Reason::NotTraceable));
      Tracing::TestTraceContextImpl request_headers{
          {":authority", "test.com"},
          {":path", "/"},
          {":method", "GET"},
          {OpenTelemetryConstants::get().TRACE_PARENT.key().get(),
           "00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-bbbbbbbbbbbbbbbb-01"},
          {OpenTelemetryConstants::get().TRACE_STATE.key().get(), "foobar=123"},
      };
      Tracing::SpanPtr span =
          driver_->startSpan(mock_tracing_config_, request_headers, stream_info_, operation_name_,
                             {Tracing::Reason::Sampling, true});
      EXPECT_EQ(span->getTraceId(), "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
      EXPECT_EQ(span->getTracestate(), "foobar=123");

      request_headers.set(OpenTelemetryConstants::get().TRACE_STATE.key(), "baz=456");
      request_headers.set(OpenTelemetryConstants::get().TRACE_PARENT.key(),
                          "00-cccccccccccccccccccccccccccccccc-dddddddddddddddd-01");
      span->updateParent(request_headers, preserve_headers);
      EXPECT_EQ(span->getTraceId(), "cccccccccccccccccccccccccccccccc");
      EXPECT_EQ(span->getTracestate(), "baz=456");

      Tracing::TestTraceContextImpl headers;
      span->injectContext(headers, Tracing::UpstreamContext());
      if (preserve_headers) {
        EXPECT_EQ(headers.get(OpenTelemetryConstants::get().TRACE_PARENT.key()), std::nullopt);
        EXPECT_EQ(headers.get(OpenTelemetryConstants::get().TRACE_STATE.key()), std::nullopt);
      } else {
        EXPECT_EQ(headers.get(OpenTelemetryConstants::get().TRACE_PARENT.key()),
                  std::format("00-cccccccccccccccccccccccccccccccc-{}-{}", span->getSpanId(),
                              request_level_tracing_enabled ? "01" : "00"));
        EXPECT_EQ(headers.get(OpenTelemetryConstants::get().TRACE_STATE.key()), "baz=456");
      }
    }
  }
}

TEST_F(OpenTelemetryDriverTest, UpdateParentPreserveHeadersPropagatesToChildSpan) {
  setupValidDriver();

  for (const bool preserve_headers : {false, true}) {
    SCOPED_TRACE(testing::Message() << "preserve_headers: " << preserve_headers);

    EXPECT_CALL(stream_info_, traceReason).WillOnce(Return(Tracing::Reason::Sampling));

    NiceMock<Random::MockRandomGenerator>& mock_random =
        context_.server_factory_context_.api_.random_;
    ON_CALL(mock_random, random()).WillByDefault(Return(4));

    // Use HttpTraceContext because TestTraceContextImpl::set() ignores existing keys.
    Http::TestRequestHeaderMapImpl request_header_map{
        {":authority", "test.com"}, {":path", "/"}, {":method", "POST"}};
    Tracing::HttpTraceContext request_headers(request_header_map);
    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, {Tracing::Reason::Sampling, true});

    constexpr absl::string_view kPreservedTraceparent =
        "00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-bbbbbbbbbbbbbbbb-01";
    request_headers.set(OpenTelemetryConstants::get().TRACE_PARENT.key(), kPreservedTraceparent);
    request_headers.set(OpenTelemetryConstants::get().TRACE_STATE.key(), "foobar=123");
    span->updateParent(request_headers, preserve_headers);

    Tracing::SpanPtr child_span =
        span->spawnChild(mock_tracing_config_, "router cluster egress", time_system_.systemTime());

    // Router upstream span (async_client_span = false) preserves the downstream headers when
    // `preserve_headers` is true.
    child_span->injectContext(request_headers, Tracing::UpstreamContext());
    if (preserve_headers) {
      EXPECT_EQ(request_headers.get(OpenTelemetryConstants::get().TRACE_PARENT.key()),
                kPreservedTraceparent);
      EXPECT_EQ(request_headers.get(OpenTelemetryConstants::get().TRACE_STATE.key()), "foobar=123");
    } else {
      EXPECT_EQ(request_headers.get(OpenTelemetryConstants::get().TRACE_PARENT.key()),
                "00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-0000000000000004-01");
      EXPECT_EQ(request_headers.get(OpenTelemetryConstants::get().TRACE_STATE.key()), "foobar=123");
    }

    // Async client span (async_client_span = true) injects trace context into its own request
    // headers regardless of the value `preserve_headers` passed to `child_span->updateParent()`.
    const Tracing::UpstreamContext async_upstream_context(/*host=*/nullptr, /*cluster=*/nullptr,
                                                          Tracing::ServiceType::Http,
                                                          /*async_client_span=*/true);
    Tracing::TestTraceContextImpl headers;
    child_span->injectContext(headers, async_upstream_context);
    EXPECT_EQ(headers.get(OpenTelemetryConstants::get().TRACE_PARENT.key()),
              "00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-0000000000000004-01");
    EXPECT_EQ(headers.get(OpenTelemetryConstants::get().TRACE_STATE.key()), "foobar=123");
  }
}

TEST_F(OpenTelemetryDriverTest, UpdateParentCallsSampler) {
  auto mock_sampler = std::make_shared<StrictMock<MockSampler>>();
  StrictMock<MockSamplerFactory> mock_sampler_factory;
  Registry::InjectFactory<SamplerFactory> sampler_factory_registration(mock_sampler_factory);
  EXPECT_CALL(mock_sampler_factory, createSampler(_, _)).WillOnce(Return(mock_sampler));

  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    sampler:
      name: envoy.tracers.opentelemetry.samplers.mock
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
  )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);
  setup(opentelemetry_config);

  struct TestCase {
    Decision initial_decision;
    Tracing::Reason trace_reason;
    Decision resample_decision;
    bool expected_sampled;
  };
  const std::vector<TestCase> test_cases = {
      {Decision::RecordAndSample, Tracing::Reason::Sampling, Decision::Drop, false},
      {Decision::Drop, Tracing::Reason::Sampling, Decision::RecordAndSample, true},
      {Decision::RecordAndSample, Tracing::Reason::NotTraceable, Decision::RecordAndSample, false},
  };

  for (const auto& tc : test_cases) {
    SCOPED_TRACE(testing::Message()
                 << "initial_decision: " << static_cast<int>(tc.initial_decision)
                 << ", trace_reason: " << static_cast<int>(tc.trace_reason)
                 << ", resample_decision: " << static_cast<int>(tc.resample_decision));

    Tracing::TestTraceContextImpl request_headers{
        {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
    request_headers.set(OpenTelemetryConstants::get().TRACE_PARENT.key(),
                        "00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-bbbbbbbbbbbbbbbb-01");
    request_headers.set(OpenTelemetryConstants::get().TRACE_STATE.key(), "foobar=123");

    EXPECT_CALL(*mock_sampler,
                shouldSample(_, _, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", operation_name_, _, _, _))
        .WillOnce(Invoke(
            [&tc](const StreamInfo::StreamInfo&, const std::optional<SpanContext> parent_context,
                  const std::string&, const std::string&, OTelSpanKind,
                  OptRef<const Tracing::TraceContext>, const std::vector<SpanContext>&) {
              EXPECT_TRUE(parent_context.has_value());
              EXPECT_EQ(parent_context->spanId(), "bbbbbbbbbbbbbbbb");
              EXPECT_EQ(parent_context->tracestate(), "foobar=123");
              return SamplingResult{tc.initial_decision, nullptr,
                                    std::string(parent_context->tracestate())};
            }));
    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, {Tracing::Reason::Sampling, true});
    ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(mock_sampler.get()));

    EXPECT_EQ(dynamic_cast<Span*>(span.get())->sampled(),
              tc.initial_decision == Decision::RecordAndSample);
    EXPECT_FALSE(span->useLocalDecision());
    EXPECT_EQ(span->getTracestate(), "foobar=123");

    request_headers.set(OpenTelemetryConstants::get().TRACE_STATE.key(), "baz=456");
    request_headers.set(OpenTelemetryConstants::get().TRACE_PARENT.key(),
                        "00-cccccccccccccccccccccccccccccccc-dddddddddddddddd-01");

    EXPECT_CALL(stream_info_, traceReason).WillOnce(Return(tc.trace_reason));
    EXPECT_CALL(*mock_sampler,
                shouldSample(_, _, "cccccccccccccccccccccccccccccccc", operation_name_, _, _, _))
        .WillOnce(Invoke(
            [&tc](const StreamInfo::StreamInfo&, const std::optional<SpanContext> parent_context,
                  const std::string&, const std::string&, OTelSpanKind,
                  OptRef<const Tracing::TraceContext>, const std::vector<SpanContext>&) {
              EXPECT_TRUE(parent_context.has_value());
              EXPECT_EQ(parent_context->spanId(), "dddddddddddddddd");
              EXPECT_EQ(parent_context->tracestate(), "baz=456");
              return SamplingResult{tc.resample_decision, nullptr,
                                    std::string(parent_context->tracestate())};
            }));
    span->updateParent(request_headers, /*preserve_headers=*/false);
    ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(mock_sampler.get()));

    EXPECT_EQ(dynamic_cast<Span*>(span.get())->sampled(), tc.expected_sampled);
    EXPECT_FALSE(span->useLocalDecision());
    EXPECT_EQ(span->getTracestate(), "baz=456");
  }
}

TEST_F(OpenTelemetryDriverTest, UpdateParentClearsSamplerAttributes) {
  auto mock_sampler = std::make_shared<StrictMock<MockSampler>>();
  StrictMock<MockSamplerFactory> mock_sampler_factory;
  Registry::InjectFactory<SamplerFactory> sampler_factory_registration(mock_sampler_factory);
  EXPECT_CALL(mock_sampler_factory, createSampler(_, _)).WillOnce(Return(mock_sampler));

  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    sampler:
      name: envoy.tracers.opentelemetry.samplers.mock
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
  )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);
  setup(opentelemetry_config);

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  request_headers.set(OpenTelemetryConstants::get().TRACE_PARENT.key(),
                      "00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-bbbbbbbbbbbbbbbb-01");

  EXPECT_CALL(*mock_sampler,
              shouldSample(_, _, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", operation_name_, _, _, _))
      .WillOnce(Invoke([](const StreamInfo::StreamInfo&, const std::optional<SpanContext>,
                          const std::string&, const std::string&, OTelSpanKind,
                          OptRef<const Tracing::TraceContext>, const std::vector<SpanContext>&) {
        auto attrs = std::make_unique<OtelAttributes>();
        (*attrs)["sampler.initial_only"] = absl::string_view("old");
        (*attrs)["sampler.shared"] = absl::string_view("old_val");
        return SamplingResult{Decision::RecordAndSample, std::move(attrs), ""};
      }));
  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(mock_sampler.get()));

  // Non-sampler tags should survive updateParent().
  span->setTag("user.tag", "keep_me");

  auto getStringAttributes = [](const Tracing::Span& s) {
    std::map<std::string, std::string> result;
    for (const auto& attr : dynamic_cast<const Span&>(s).spanForTest().attributes()) {
      result[attr.key()] = attr.value().string_value();
    }
    return result;
  };
  EXPECT_THAT(getStringAttributes(*span),
              testing::UnorderedElementsAre(testing::Pair("sampler.initial_only", "old"),
                                            testing::Pair("sampler.shared", "old_val"),
                                            testing::Pair("user.tag", "keep_me")));

  request_headers.set(OpenTelemetryConstants::get().TRACE_PARENT.key(),
                      "00-cccccccccccccccccccccccccccccccc-dddddddddddddddd-01");

  EXPECT_CALL(stream_info_, traceReason).WillOnce(Return(Tracing::Reason::Sampling));
  EXPECT_CALL(*mock_sampler,
              shouldSample(_, _, "cccccccccccccccccccccccccccccccc", operation_name_, _, _, _))
      .WillOnce(Invoke([](const StreamInfo::StreamInfo&, const std::optional<SpanContext>,
                          const std::string&, const std::string&, OTelSpanKind,
                          OptRef<const Tracing::TraceContext>, const std::vector<SpanContext>&) {
        auto attrs = std::make_unique<OtelAttributes>();
        (*attrs)["sampler.shared"] = absl::string_view("new_val");
        (*attrs)["sampler.new_only"] = absl::string_view("new");
        return SamplingResult{Decision::RecordAndSample, std::move(attrs), ""};
      }));
  span->updateParent(request_headers, /*preserve_headers=*/false);
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(mock_sampler.get()));

  EXPECT_THAT(getStringAttributes(*span),
              testing::UnorderedElementsAre(testing::Pair("sampler.shared", "new_val"),
                                            testing::Pair("sampler.new_only", "new"),
                                            testing::Pair("user.tag", "keep_me")));
}

TEST_F(OpenTelemetryDriverTest, UpdateParentWithoutSampler) {
  setupValidDriver();

  ON_CALL(stream_info_, traceReason).WillByDefault(Return(Tracing::Reason::Sampling));

  // Sampled local root span adopts unsampled decision from new parent and disables local decision.
  {
    Tracing::TestTraceContextImpl request_headers{
        {":authority", "test.com"}, {":path", "/"}, {":method", "POST"}};
    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, {Tracing::Reason::Sampling, true});
    EXPECT_TRUE(dynamic_cast<Span*>(span.get())->sampled());
    EXPECT_TRUE(span->useLocalDecision());

    // Malformed traceparent is a no-op and preserves the local decision.
    request_headers.set(OpenTelemetryConstants::get().TRACE_PARENT.key(), "invalid-traceparent");
    span->updateParent(request_headers, /*preserve_headers=*/false);
    EXPECT_TRUE(dynamic_cast<Span*>(span.get())->sampled());
    EXPECT_TRUE(span->useLocalDecision());

    request_headers.set(OpenTelemetryConstants::get().TRACE_PARENT.key(),
                        "00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-bbbbbbbbbbbbbbbb-00");
    request_headers.set(OpenTelemetryConstants::get().TRACE_STATE.key(), "baz=456");
    span->updateParent(request_headers, /*preserve_headers=*/false);

    EXPECT_FALSE(dynamic_cast<Span*>(span.get())->sampled());
    EXPECT_FALSE(span->useLocalDecision());
    EXPECT_EQ(span->getTraceId(), "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    EXPECT_EQ(span->getTracestate(), "baz=456");
  }

  // Unsampled local root span adopts sampled decision from new parent and disables local decision.
  {
    Tracing::TestTraceContextImpl request_headers{
        {":authority", "test.com"}, {":path", "/"}, {":method", "POST"}};
    Tracing::SpanPtr span =
        driver_->startSpan(mock_tracing_config_, request_headers, stream_info_, operation_name_,
                           {Tracing::Reason::NotTraceable, false});
    EXPECT_FALSE(dynamic_cast<Span*>(span.get())->sampled());
    EXPECT_TRUE(span->useLocalDecision());

    request_headers.set(OpenTelemetryConstants::get().TRACE_PARENT.key(),
                        "00-cccccccccccccccccccccccccccccccc-dddddddddddddddd-01");
    span->updateParent(request_headers, /*preserve_headers=*/false);

    EXPECT_TRUE(dynamic_cast<Span*>(span.get())->sampled());
    EXPECT_FALSE(span->useLocalDecision());
    EXPECT_EQ(span->getTraceId(), "cccccccccccccccccccccccccccccccc");
  }
}

// Verifies a span it not created when an invalid traceparent header is received
TEST_F(OpenTelemetryDriverTest, NullSpanWithPropagationHeaderError) {
  setupValidDriver();
  // Add an invalid OTLP header to the request headers.
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  request_headers.set(OpenTelemetryConstants::get().TRACE_PARENT.key(),
                      "invalid00-0000000000000003-01");

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});

  auto& null_span = *span;
  EXPECT_EQ(typeid(null_span).name(), typeid(Tracing::NullSpan).name());
}

constexpr char b3_trace_id[] = "463ac35c9f6413ad48485a3953bb6124";
constexpr char b3_span_id[] = "a2fb4a1d1a96d312";
constexpr char w3c_trace_id[] = "00000000000000010000000000000002";
constexpr char w3c_traceparent[] = "00-00000000000000010000000000000002-0000000000000003-01";

// Verifies B3 headers are ignored by default and only traceparent/tracestate are injected.
TEST_F(OpenTelemetryDriverTest, DefaultTraceContextIgnoresB3) {
  setupValidDriver();
  ON_CALL(context_.server_factory_context_.api_.random_, random()).WillByDefault(Return(5));
  Tracing::TestTraceContextImpl request_headers{
      {"b3", absl::StrCat(b3_trace_id, "-", b3_span_id, "-1")}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_EQ(span->getTraceId(), "00000000000000050000000000000005");

  Tracing::TestTraceContextImpl upstream_headers{};
  span->injectContext(upstream_headers, Tracing::UpstreamContext());
  EXPECT_TRUE(upstream_headers.get("traceparent").has_value());
  EXPECT_TRUE(upstream_headers.get("tracestate").has_value());
  EXPECT_FALSE(upstream_headers.get("b3").has_value());
  EXPECT_FALSE(upstream_headers.get("x-b3-traceid").has_value());
}

// Verifies a span joins a trace from the B3 single header when configured.
TEST_F(OpenTelemetryDriverTest, ExtractB3SingleHeader) {
  setupValidDriverWithTraceContext("B3", "");
  Tracing::TestTraceContextImpl request_headers{
      {"b3", absl::StrCat(b3_trace_id, "-", b3_span_id, "-0")}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_EQ(span->getTraceId(), b3_trace_id);
  EXPECT_FALSE(span->useLocalDecision());
  EXPECT_FALSE(dynamic_cast<Span*>(span.get())->sampled());
  EXPECT_EQ(absl::BytesToHexString(dynamic_cast<Span*>(span.get())->spanForTest().parent_span_id()),
            b3_span_id);
}

// Verifies the first format in incoming_trace_context wins when several are present.
TEST_F(OpenTelemetryDriverTest, IncomingTraceContextPrecedence) {
  Tracing::TestTraceContextImpl request_headers{{"traceparent", w3c_traceparent},
                                                {"x-b3-traceid", b3_trace_id},
                                                {"x-b3-spanid", b3_span_id},
                                                {"x-b3-sampled", "1"}};
  {
    setupValidDriverWithTraceContext("TRACE_CONTEXT, B3_MULTI", "");
    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, {Tracing::Reason::Sampling, true});
    EXPECT_EQ(span->getTraceId(), w3c_trace_id);
  }
  {
    setupValidDriverWithTraceContext("B3_MULTI, TRACE_CONTEXT", "");
    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, {Tracing::Reason::Sampling, true});
    EXPECT_EQ(span->getTraceId(), b3_trace_id);
  }
}

// Verifies a malformed format is skipped in favor of the next valid format.
TEST_F(OpenTelemetryDriverTest, MalformedTraceContextFallsThrough) {
  setupValidDriverWithTraceContext("TRACE_CONTEXT, B3", "");
  Tracing::TestTraceContextImpl request_headers{
      {"traceparent", "invalid"}, {"b3", absl::StrCat(b3_trace_id, "-", b3_span_id, "-1")}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_EQ(span->getTraceId(), b3_trace_id);
  EXPECT_TRUE(dynamic_cast<Span*>(span.get())->sampled());
}

// Verifies the request is not traced when every present format is malformed.
TEST_F(OpenTelemetryDriverTest, NullSpanWhenAllTraceContextMalformed) {
  setupValidDriverWithTraceContext("TRACE_CONTEXT, B3", "");
  Tracing::TestTraceContextImpl request_headers{{"traceparent", "invalid"}, {"b3", "invalid"}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  auto& null_span = *span;
  EXPECT_EQ(typeid(null_span).name(), typeid(Tracing::NullSpan).name());
}

// Verifies B3 headers that only deny sampling start a new trace that is not sampled.
TEST_F(OpenTelemetryDriverTest, B3SamplingDenyStartsUnsampledTrace) {
  for (const auto& [name, value] :
       std::vector<std::pair<std::string, std::string>>{{"b3", "0"}, {"x-b3-sampled", "0"}}) {
    SCOPED_TRACE(name);
    setupValidDriverWithTraceContext("B3", "");
    ON_CALL(context_.server_factory_context_.api_.random_, random()).WillByDefault(Return(5));
    Tracing::TestTraceContextImpl request_headers{{name, value}};

    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, {Tracing::Reason::Sampling, true});
    EXPECT_EQ(span->getTraceId(), "00000000000000050000000000000005");
    EXPECT_FALSE(dynamic_cast<Span*>(span.get())->sampled());
    EXPECT_FALSE(span->useLocalDecision());
  }
}

// Verifies a B3 decision not to sample overrides a configured sampler.
TEST_F(OpenTelemetryDriverTest, B3SamplingDenyWithSampler) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    incoming_trace_context: [B3_MULTI]
    sampler:
      name: envoy.tracers.opentelemetry.samplers.always_on
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.tracers.opentelemetry.samplers.v3.AlwaysOnSamplerConfig
    )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);
  setup(opentelemetry_config);
  Tracing::TestTraceContextImpl request_headers{{"b3", "0"}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_FALSE(dynamic_cast<Span*>(span.get())->sampled());
  EXPECT_FALSE(span->useLocalDecision());
}

// Verifies a B3 decision to sample without trace context leaves the decision to Envoy.
TEST_F(OpenTelemetryDriverTest, B3SamplingAcceptIgnored) {
  setupValidDriverWithTraceContext("B3", "");
  Tracing::TestTraceContextImpl request_headers{{"b3", "1"}};

  Tracing::SpanPtr span =
      driver_->startSpan(mock_tracing_config_, request_headers, stream_info_, operation_name_,
                         {Tracing::Reason::NotTraceable, false});
  EXPECT_FALSE(dynamic_cast<Span*>(span.get())->sampled());
  EXPECT_TRUE(span->useLocalDecision());
}

// Verifies a B3 sampling decision is ignored when B3 is not an incoming format.
TEST_F(OpenTelemetryDriverTest, B3SamplingDenyIgnoredByDefault) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{{"b3", "0"}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_TRUE(dynamic_cast<Span*>(span.get())->sampled());
  EXPECT_TRUE(span->useLocalDecision());
}

// Verifies valid trace context takes precedence over a B3 decision not to sample.
TEST_F(OpenTelemetryDriverTest, TraceContextTakesPrecedenceOverB3SamplingDeny) {
  setupValidDriverWithTraceContext("TRACE_CONTEXT, B3", "");
  Tracing::TestTraceContextImpl request_headers{{"traceparent", w3c_traceparent}, {"b3", "0"}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_EQ(span->getTraceId(), w3c_trace_id);
  EXPECT_TRUE(dynamic_cast<Span*>(span.get())->sampled());
}

// Verifies only one of x-b3-traceid and x-b3-spanid is not trace context and starts a new trace.
TEST_F(OpenTelemetryDriverTest, B3PartialMultipleHeadersStartsNewTrace) {
  setupValidDriverWithTraceContext("B3_MULTI", "");
  ON_CALL(context_.server_factory_context_.api_.random_, random()).WillByDefault(Return(5));
  Tracing::TestTraceContextImpl request_headers{{"x-b3-spanid", b3_span_id}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_EQ(span->getTraceId(), "00000000000000050000000000000005");
  EXPECT_TRUE(span->useLocalDecision());
}

// Verifies B3 context without a sampling decision uses the Envoy tracing decision.
TEST_F(OpenTelemetryDriverTest, B3DeferredSamplingUsesTracingDecision) {
  setupValidDriverWithTraceContext("B3_MULTI", "");
  Tracing::TestTraceContextImpl request_headers{{"x-b3-traceid", b3_trace_id},
                                                {"x-b3-spanid", b3_span_id}};

  Tracing::SpanPtr traced_span =
      driver_->startSpan(mock_tracing_config_, request_headers, stream_info_, operation_name_,
                         {Tracing::Reason::Sampling, true});
  EXPECT_EQ(traced_span->getTraceId(), b3_trace_id);
  EXPECT_TRUE(dynamic_cast<Span*>(traced_span.get())->sampled());

  Tracing::SpanPtr not_traced_span =
      driver_->startSpan(mock_tracing_config_, request_headers, stream_info_, operation_name_,
                         {Tracing::Reason::NotTraceable, false});
  EXPECT_EQ(not_traced_span->getTraceId(), b3_trace_id);
  EXPECT_FALSE(dynamic_cast<Span*>(not_traced_span.get())->sampled());
}

// Verifies B3 context without a sampling decision is passed to a configured sampler.
TEST_F(OpenTelemetryDriverTest, B3DeferredSamplingWithSampler) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    incoming_trace_context: [B3]
    sampler:
      name: envoy.tracers.opentelemetry.samplers.always_on
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.tracers.opentelemetry.samplers.v3.AlwaysOnSamplerConfig
    )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);
  setup(opentelemetry_config);
  Tracing::TestTraceContextImpl request_headers{{"b3", absl::StrCat(b3_trace_id, "-", b3_span_id)}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_EQ(span->getTraceId(), b3_trace_id);
  EXPECT_FALSE(span->useLocalDecision());
  EXPECT_TRUE(dynamic_cast<Span*>(span.get())->sampled());
}

// Verifies every format in outgoing_trace_context is injected.
TEST_F(OpenTelemetryDriverTest, InjectAllOutgoingTraceContext) {
  setupValidDriverWithTraceContext("", "TRACE_CONTEXT, B3, B3_MULTI");
  ON_CALL(context_.server_factory_context_.api_.random_, random()).WillByDefault(Return(5));
  Tracing::TestTraceContextImpl request_headers{{"traceparent", w3c_traceparent}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  Tracing::TestTraceContextImpl upstream_headers{};
  span->injectContext(upstream_headers, Tracing::UpstreamContext());
  EXPECT_EQ(upstream_headers.get("traceparent"),
            "00-00000000000000010000000000000002-0000000000000005-01");
  EXPECT_EQ(upstream_headers.get("b3"), "00000000000000010000000000000002-0000000000000005-1");
  EXPECT_EQ(upstream_headers.get("x-b3-traceid"), w3c_trace_id);
  EXPECT_EQ(upstream_headers.get("x-b3-spanid"), "0000000000000005");
  EXPECT_EQ(upstream_headers.get("x-b3-sampled"), "1");
}

// Verifies formats not in outgoing_trace_context are not injected.
TEST_F(OpenTelemetryDriverTest, InjectOnlyB3) {
  setupValidDriverWithTraceContext("B3", "B3");
  ON_CALL(context_.server_factory_context_.api_.random_, random()).WillByDefault(Return(5));
  Tracing::TestTraceContextImpl request_headers{
      {"b3", absl::StrCat(b3_trace_id, "-", b3_span_id, "-1")}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  Tracing::TestTraceContextImpl upstream_headers{};
  span->injectContext(upstream_headers, Tracing::UpstreamContext());
  EXPECT_EQ(upstream_headers.get("b3"), absl::StrCat(b3_trace_id, "-0000000000000005-1"));
  EXPECT_FALSE(upstream_headers.get("traceparent").has_value());
  EXPECT_FALSE(upstream_headers.get("tracestate").has_value());
}

// Verifies a downstream b3 header is rewritten when only the B3 multiple headers are injected, so
// the next hop doesn't parent to the downstream span.
TEST_F(OpenTelemetryDriverTest, InjectB3MultiRewritesDownstreamSingleHeader) {
  setupValidDriverWithTraceContext("B3", "B3_MULTI");
  ON_CALL(context_.server_factory_context_.api_.random_, random()).WillByDefault(Return(5));
  Http::TestRequestHeaderMapImpl request_headers{
      {"b3", absl::StrCat(b3_trace_id, "-", b3_span_id, "-1")}};
  Tracing::HttpTraceContext trace_context(request_headers);

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, trace_context, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  span->injectContext(trace_context, Tracing::UpstreamContext());
  EXPECT_EQ(trace_context.get("x-b3-traceid"), b3_trace_id);
  EXPECT_EQ(trace_context.get("x-b3-spanid"), "0000000000000005");
  EXPECT_EQ(trace_context.get("b3"), absl::StrCat(b3_trace_id, "-0000000000000005-1"));
}

// Verifies downstream B3 multiple headers are rewritten when only the b3 header is injected.
TEST_F(OpenTelemetryDriverTest, InjectB3RewritesDownstreamMultipleHeaders) {
  setupValidDriverWithTraceContext("B3_MULTI", "B3");
  ON_CALL(context_.server_factory_context_.api_.random_, random()).WillByDefault(Return(5));
  Http::TestRequestHeaderMapImpl request_headers{
      {"x-b3-traceid", b3_trace_id}, {"x-b3-spanid", b3_span_id}, {"x-b3-sampled", "1"}};
  Tracing::HttpTraceContext trace_context(request_headers);

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, trace_context, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  span->injectContext(trace_context, Tracing::UpstreamContext());
  EXPECT_EQ(trace_context.get("b3"), absl::StrCat(b3_trace_id, "-0000000000000005-1"));
  EXPECT_EQ(trace_context.get("x-b3-traceid"), b3_trace_id);
  EXPECT_EQ(trace_context.get("x-b3-spanid"), "0000000000000005");
  EXPECT_EQ(trace_context.get("x-b3-sampled"), "1");
}

// Verifies the export happens after one span is created
TEST_F(OpenTelemetryDriverTest, ExportOTLPSpan) {
  // Set up driver
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  // Test baggage noop and other noop calls.
  span->setBaggage("baggage_key", "baggage_value");
  EXPECT_TRUE(span->getBaggage("baggage_key").empty());
  span->setOperation("operation");
  span->setTag("tag_name", "tag_value");
  span->log(time_system_.systemTime(), "event");

  // Flush after a single span.
  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  // We should see a call to sendMessage to export that single span.
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies the export happens only when a second span is created
TEST_F(OpenTelemetryDriverTest, ExportOTLPSpanWithBuffer) {
  // Set up driver
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  // Flush after two spans.
  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(2)
      .WillRepeatedly(Return(2));
  // We should not yet see a call to sendMessage to export that single span.
  span->finishSpan();
  // Once we create a
  Tracing::SpanPtr second_span =
      driver_->startSpan(mock_tracing_config_, request_headers, stream_info_, operation_name_,
                         {Tracing::Reason::Sampling, true});
  EXPECT_NE(second_span.get(), nullptr);
  // Only now should we see the span exported.
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _));
  second_span->finishSpan();
  EXPECT_EQ(2U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies that spans beyond max_cache_size are discarded
TEST_F(OpenTelemetryDriverTest, ExportOTLPSpanWithMaxCacheSize) {
  // Set up driver with custom max_cache_size = 2
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    max_cache_size: 2
    )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);
  setup(opentelemetry_config);

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  // set min_flush_spans to 10 avoid automatic flushing.
  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(2)
      .WillRepeatedly(Return(10));

  // Create first span - should be cached (1/2)
  Tracing::SpanPtr span1 = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                              operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span1.get(), nullptr);
  span1->finishSpan();

  // Create second span - should be cached (2/2, at max capacity)
  Tracing::SpanPtr span2 = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                              operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span2.get(), nullptr);
  span2->finishSpan();

  // Create another span to trigger flush
  Tracing::SpanPtr trigger_span =
      driver_->startSpan(mock_tracing_config_, request_headers, stream_info_, operation_name_,
                         {Tracing::Reason::Sampling, true});
  EXPECT_NE(trigger_span.get(), nullptr);

  // Should only see 2 spans exported (third span was discarded)
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _));
  trigger_span->finishSpan();

  // Verify only 2 spans were sent (not 3), confirming the third was discarded
  EXPECT_EQ(2U, stats_.counter("tracing.opentelemetry.spans_sent").value());
  // Verify the third span was discarded
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_dropped").value());
}

// Verifies the export happens after a timeout
TEST_F(OpenTelemetryDriverTest, ExportOTLPSpanWithFlushTimeout) {
  timer_ =
      new NiceMock<Event::MockTimer>(&context_.server_factory_context_.thread_local_.dispatcher_);
  ON_CALL(context_.server_factory_context_.thread_local_.dispatcher_, createTimer_(_))
      .WillByDefault([this](Event::TimerCb) { return timer_; });
  EXPECT_CALL(*timer_, enableTimer(std::chrono::milliseconds(5000), _));
  // Set up driver
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  // Set it to flush after 2 spans so that the span will only be flushed by timeout.
  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(2));
  // We should not yet see a call to sendMessage to export that single span.
  span->finishSpan();
  // Only now should we see the span exported.
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _));
  // Timer should be enabled again.
  EXPECT_CALL(*timer_, enableTimer(std::chrono::milliseconds(5000), _));
  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.flush_interval_ms", 5000U))
      .WillOnce(Return(5000U));
  timer_->invokeCallback();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.timer_flushed").value());
}

// Verifies child span is related to parent span
TEST_F(OpenTelemetryDriverTest, SpawnChildSpan) {
  // Set up driver
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  // Mock the random call for generating the parent span's IDs so we can check it later.
  const uint64_t parent_trace_id_high = 0;
  const uint64_t parent_trace_id_low = 2;
  const uint64_t parent_span_id = 3;
  NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
      context_.server_factory_context_.api_.random_;
  {
    InSequence s;

    EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(parent_trace_id_high));
    EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(parent_trace_id_low));
    EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(parent_span_id));
  }

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  // The child should only generate a span ID for itself; the trace id should come from the parent..
  const uint64_t child_span_id = 3;
  EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(child_span_id));
  Tracing::SpanPtr child_span =
      span->spawnChild(mock_tracing_config_, operation_name_, time_system_.systemTime());

  // Flush after a single span.
  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  // We should see a call to sendMessage to export that single span.
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _));
  child_span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies the OTLP span flags field is populated per the OTLP spec: bits 0-7 carry the W3C
// trace flags (bit 0: sampled), bit 8 records that the parent-remoteness is known, and bit 9
// records whether the parent span context was remote.
TEST_F(OpenTelemetryDriverTest, ExportOTLPSpanFlags) {
  setupValidDriver();

  constexpr uint32_t sampled_flag = 0x1;
  constexpr uint32_t has_is_remote_flag = static_cast<uint32_t>(
      ::opentelemetry::proto::trace::v1::SPAN_FLAGS_CONTEXT_HAS_IS_REMOTE_MASK);
  constexpr uint32_t is_remote_flag =
      static_cast<uint32_t>(::opentelemetry::proto::trace::v1::SPAN_FLAGS_CONTEXT_IS_REMOTE_MASK);

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  {
    // A sampled root span has no remote parent.
    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, {Tracing::Reason::Sampling, true});
    span->finishSpan();
    EXPECT_EQ(dynamic_cast<Span*>(span.get())->spanForTest().flags(),
              has_is_remote_flag | sampled_flag);
  }
  {
    // An unsampled span still records that the parent-remoteness is known.
    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, {Tracing::Reason::Sampling, true});
    span->setSampled(false);
    span->finishSpan();
    EXPECT_EQ(dynamic_cast<Span*>(span.get())->spanForTest().flags(), has_is_remote_flag);
  }
  {
    // A span spawned from another local span has a local parent.
    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, {Tracing::Reason::Sampling, true});
    Tracing::SpanPtr child_span =
        span->spawnChild(mock_tracing_config_, operation_name_, time_system_.systemTime());
    child_span->finishSpan();
    EXPECT_EQ(dynamic_cast<Span*>(child_span.get())->spanForTest().flags(),
              has_is_remote_flag | sampled_flag);
  }
  {
    // A span continuing a trace from an extracted traceparent header has a remote parent.
    Tracing::TestTraceContextImpl request_headers_with_parent{
        {":authority", "test.com"},
        {":path", "/"},
        {":method", "GET"},
        {"traceparent", "00-0000000000000000000000000000000a-"
                        "000000000000000a-01"}};
    Tracing::SpanPtr span =
        driver_->startSpan(mock_tracing_config_, request_headers_with_parent, stream_info_,
                           operation_name_, {Tracing::Reason::Sampling, true});
    span->finishSpan();
    EXPECT_EQ(dynamic_cast<Span*>(span.get())->spanForTest().flags(),
              has_is_remote_flag | is_remote_flag | sampled_flag);
  }
}

// Verifies the span types
TEST_F(OpenTelemetryDriverTest, SpanType) {
  // Set up driver
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  // Mock the random call for generating the parent span's IDs so we can check it later.
  const uint64_t parent_trace_id_high = 0;
  const uint64_t parent_trace_id_low = 2;
  const uint64_t parent_span_id = 3;

  {
    mock_tracing_config_.spawn_upstream_span_ = false;
    mock_tracing_config_.operation_name_ = Tracing::OperationName::Ingress;

    NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
        context_.server_factory_context_.api_.random_;
    {
      InSequence s;

      EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(parent_trace_id_high));
      EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(parent_trace_id_low));
      EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(parent_span_id));
    }

    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, {Tracing::Reason::Sampling, true});
    EXPECT_NE(span.get(), nullptr);

    // The span type should be SERVER because spawn_upstream_span_ is false and operation_name_ is
    // Ingress.
    EXPECT_EQ(dynamic_cast<Span*>(span.get())->spanForTest().kind(),
              ::opentelemetry::proto::trace::v1::Span::SPAN_KIND_SERVER);

    // The child should only generate a span ID for itself; the trace id should come from the
    // parent.
    const uint64_t child_span_id = 3;
    EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(child_span_id));
    Tracing::SpanPtr child_span =
        span->spawnChild(mock_tracing_config_, operation_name_, time_system_.systemTime());

    // The child span should also be a CLIENT span.
    EXPECT_EQ(dynamic_cast<Span*>(child_span.get())->spanForTest().kind(),
              ::opentelemetry::proto::trace::v1::Span::SPAN_KIND_CLIENT);
  }

  {
    mock_tracing_config_.spawn_upstream_span_ = false;
    mock_tracing_config_.operation_name_ = Tracing::OperationName::Egress;

    NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
        context_.server_factory_context_.api_.random_;
    {
      InSequence s;

      EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(parent_trace_id_high));
      EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(parent_trace_id_low));
      EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(parent_span_id));
    }

    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, {Tracing::Reason::Sampling, true});
    EXPECT_NE(span.get(), nullptr);

    // The span type should be CLIENT because spawn_upstream_span_ is false and operation_name_ is
    // Egress.
    EXPECT_EQ(dynamic_cast<Span*>(span.get())->spanForTest().kind(),
              ::opentelemetry::proto::trace::v1::Span::SPAN_KIND_CLIENT);

    // The child should only generate a span ID for itself; the trace id should come from the
    // parent.
    const uint64_t child_span_id = 3;
    EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(child_span_id));
    Tracing::SpanPtr child_span =
        span->spawnChild(mock_tracing_config_, operation_name_, time_system_.systemTime());

    // The child span should also be a CLIENT span.
    EXPECT_EQ(dynamic_cast<Span*>(child_span.get())->spanForTest().kind(),
              ::opentelemetry::proto::trace::v1::Span::SPAN_KIND_CLIENT);
  }

  {
    mock_tracing_config_.spawn_upstream_span_ = true;
    mock_tracing_config_.operation_name_ = Tracing::OperationName::Egress;

    NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
        context_.server_factory_context_.api_.random_;
    {
      InSequence s;

      EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(parent_trace_id_high));
      EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(parent_trace_id_low));
      EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(parent_span_id));
    }

    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, {Tracing::Reason::Sampling, true});
    EXPECT_NE(span.get(), nullptr);

    // The span type should be SERVER because spawn_upstream_span_ is true and this is
    // downstream span.
    EXPECT_EQ(dynamic_cast<Span*>(span.get())->spanForTest().kind(),
              ::opentelemetry::proto::trace::v1::Span::SPAN_KIND_SERVER);

    // The child should only generate a span ID for itself; the trace id should come from the
    // parent.
    const uint64_t child_span_id = 3;
    EXPECT_CALL(mock_random_generator_, random()).WillOnce(Return(child_span_id));
    Tracing::SpanPtr child_span =
        span->spawnChild(mock_tracing_config_, operation_name_, time_system_.systemTime());

    child_span->setTag("http.status_code", "400");

    // The child span should also be a CLIENT span.
    EXPECT_EQ(dynamic_cast<Span*>(child_span.get())->spanForTest().kind(),
              ::opentelemetry::proto::trace::v1::Span::SPAN_KIND_CLIENT);
    // The child span should have an error status.
    EXPECT_EQ(dynamic_cast<Span*>(child_span.get())->spanForTest().status().code(),
              ::opentelemetry::proto::trace::v1::Status::STATUS_CODE_ERROR);
  }
}

// Verifies spans are exported with their attributes
TEST_F(OpenTelemetryDriverTest, ExportOTLPSpanWithAttributes) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
      context_.server_factory_context_.api_.random_;
  int64_t generated_int = 1;
  EXPECT_CALL(mock_random_generator_, random()).Times(3).WillRepeatedly(Return(generated_int));
  SystemTime timestamp = time_system_.systemTime();
  ON_CALL(stream_info_, startTime()).WillByDefault(Return(timestamp));

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  span->setTag("first_tag_name", "first_tag_value");
  span->setTag("second_tag_name", "second_tag_value");
  // Try an empty tag.
  span->setTag("", "empty_tag_value");
  // Overwrite a tag.
  span->setTag("first_tag_name", "first_tag_new_value");

  // Note the placeholders for the bytes - cleaner to manually set after.
  constexpr absl::string_view request_yaml = R"(
resource_spans:
  resource:
    attributes:
      key: "service.name"
      value:
        string_value: "unknown_service:envoy"
      key: "key1"
      value:
        string_value: "val1"
  scope_spans:
    scope:
      name: "envoy"
      version: {}
    spans:
      trace_id: "AAA"
      span_id: "AAA"
      name: "test"
      kind: SPAN_KIND_SERVER
      start_time_unix_nano: {}
      end_time_unix_nano: {}
      flags: 257
      attributes:
        - key: "first_tag_name"
          value:
            string_value: "first_tag_new_value"
        - key: "second_tag_name"
          value:
            string_value: "second_tag_value"
  )";
  opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest request_proto;
  int64_t timestamp_ns = std::chrono::nanoseconds(timestamp.time_since_epoch()).count();
  absl::string_view envoy_version = Envoy::VersionInfo::version();

  TestUtility::loadFromYaml(fmt::format(request_yaml, envoy_version, timestamp_ns, timestamp_ns),
                            request_proto);
  std::string generated_int_hex = Hex::uint64ToHex(generated_int);
  auto* expected_span =
      request_proto.mutable_resource_spans(0)->mutable_scope_spans(0)->mutable_spans(0);
  expected_span->set_trace_id(
      absl::HexStringToBytes(absl::StrCat(generated_int_hex, generated_int_hex)));
  expected_span->set_span_id(absl::HexStringToBytes(absl::StrCat(generated_int_hex)));

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  EXPECT_CALL(
      *mock_client_,
      sendRaw(_, _, Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(request_proto), _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies typed span attributes are exported as native OTLP values
TEST_F(OpenTelemetryDriverTest, ExportOTLPSpanWithTypedAttributes) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
      context_.server_factory_context_.api_.random_;
  int64_t generated_int = 1;
  EXPECT_CALL(mock_random_generator_, random()).Times(3).WillRepeatedly(Return(generated_int));
  SystemTime timestamp = time_system_.systemTime();
  ON_CALL(stream_info_, startTime()).WillByDefault(Return(timestamp));

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  span->setTypedTag("int_tag", "42", Tracing::TagValueType::Int);
  span->setTypedTag("double_tag", "3.5", Tracing::TagValueType::Double);
  span->setTypedTag("bool_tag", "true", Tracing::TagValueType::Bool);
  span->setTypedTag("string_tag", "hello", Tracing::TagValueType::String);
  // A value that does not parse to the requested type falls back to a string attribute.
  span->setTypedTag("fallback_tag", "not-a-number", Tracing::TagValueType::Int);

  constexpr absl::string_view request_yaml = R"(
resource_spans:
  resource:
    attributes:
      key: "service.name"
      value:
        string_value: "unknown_service:envoy"
      key: "key1"
      value:
        string_value: "val1"
  scope_spans:
    scope:
      name: "envoy"
      version: {}
    spans:
      trace_id: "AAA"
      span_id: "AAA"
      name: "test"
      kind: SPAN_KIND_SERVER
      start_time_unix_nano: {}
      end_time_unix_nano: {}
      flags: 257
      attributes:
        - key: "int_tag"
          value:
            int_value: 42
        - key: "double_tag"
          value:
            double_value: 3.5
        - key: "bool_tag"
          value:
            bool_value: true
        - key: "string_tag"
          value:
            string_value: "hello"
        - key: "fallback_tag"
          value:
            string_value: "not-a-number"
  )";
  opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest request_proto;
  int64_t timestamp_ns = std::chrono::nanoseconds(timestamp.time_since_epoch()).count();
  absl::string_view envoy_version = Envoy::VersionInfo::version();

  TestUtility::loadFromYaml(fmt::format(request_yaml, envoy_version, timestamp_ns, timestamp_ns),
                            request_proto);
  std::string generated_int_hex = Hex::uint64ToHex(generated_int);
  auto* expected_span =
      request_proto.mutable_resource_spans(0)->mutable_scope_spans(0)->mutable_spans(0);
  expected_span->set_trace_id(
      absl::HexStringToBytes(absl::StrCat(generated_int_hex, generated_int_hex)));
  expected_span->set_span_id(absl::HexStringToBytes(absl::StrCat(generated_int_hex)));

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  EXPECT_CALL(
      *mock_client_,
      sendRaw(_, _, Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(request_proto), _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

TEST_F(OpenTelemetryDriverTest, ExportOTLPSpanWithBatchAttributes) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
      context_.server_factory_context_.api_.random_;
  int64_t generated_int = 1;
  EXPECT_CALL(mock_random_generator_, random()).Times(3).WillRepeatedly(Return(generated_int));
  SystemTime timestamp = time_system_.systemTime();
  ON_CALL(stream_info_, startTime()).WillByDefault(Return(timestamp));

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  span->reserveTags(2);
  span->setTag("first_tag_name", "first_tag_value");
  span->setTag("second_tag_name", "second_tag_value");

  constexpr absl::string_view request_yaml = R"(
resource_spans:
  resource:
    attributes:
      key: "service.name"
      value:
        string_value: "unknown_service:envoy"
      key: "key1"
      value:
        string_value: "val1"
  scope_spans:
    scope:
      name: "envoy"
      version: {}
    spans:
      trace_id: "AAA"
      span_id: "AAA"
      name: "test"
      kind: SPAN_KIND_SERVER
      start_time_unix_nano: {}
      end_time_unix_nano: {}
      flags: 257
      attributes:
        - key: "first_tag_name"
          value:
            string_value: "first_tag_value"
        - key: "second_tag_name"
          value:
            string_value: "second_tag_value"
  )";
  opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest request_proto;
  int64_t timestamp_ns = std::chrono::nanoseconds(timestamp.time_since_epoch()).count();
  absl::string_view envoy_version = Envoy::VersionInfo::version();

  TestUtility::loadFromYaml(fmt::format(request_yaml, envoy_version, timestamp_ns, timestamp_ns),
                            request_proto);
  std::string generated_int_hex = Hex::uint64ToHex(generated_int);
  auto* expected_span =
      request_proto.mutable_resource_spans(0)->mutable_scope_spans(0)->mutable_spans(0);
  expected_span->set_trace_id(
      absl::HexStringToBytes(absl::StrCat(generated_int_hex, generated_int_hex)));
  expected_span->set_span_id(absl::HexStringToBytes(absl::StrCat(generated_int_hex)));

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  EXPECT_CALL(
      *mock_client_,
      sendRaw(_, _, Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(request_proto), _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies spans are exported with known HTTP method
TEST_F(OpenTelemetryDriverTest, ExportOTLPSpanWithKnownMethod) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
      context_.server_factory_context_.api_.random_;
  int64_t generated_int = 1;
  EXPECT_CALL(mock_random_generator_, random()).Times(3).WillRepeatedly(Return(generated_int));
  SystemTime timestamp = time_system_.systemTime();
  ON_CALL(stream_info_, startTime()).WillByDefault(Return(timestamp));

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  span->setTag("http.method", "GET");

  constexpr absl::string_view request_yaml = R"(
resource_spans:
  resource:
    attributes:
      key: "service.name"
      value:
        string_value: "unknown_service:envoy"
      key: "key1"
      value:
        string_value: "val1"
  scope_spans:
    scope:
      name: "envoy"
      version: {}
    spans:
      trace_id: "AAA"
      span_id: "AAA"
      name: "test"
      kind: SPAN_KIND_SERVER
      start_time_unix_nano: {}
      end_time_unix_nano: {}
      flags: 257
      attributes:
        - key: "http.method"
          value:
            string_value: "GET"
  )";
  opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest request_proto;
  int64_t timestamp_ns = std::chrono::nanoseconds(timestamp.time_since_epoch()).count();
  absl::string_view envoy_version = Envoy::VersionInfo::version();

  TestUtility::loadFromYaml(fmt::format(request_yaml, envoy_version, timestamp_ns, timestamp_ns),
                            request_proto);
  std::string generated_int_hex = Hex::uint64ToHex(generated_int);
  auto* expected_span =
      request_proto.mutable_resource_spans(0)->mutable_scope_spans(0)->mutable_spans(0);
  expected_span->set_trace_id(
      absl::HexStringToBytes(absl::StrCat(generated_int_hex, generated_int_hex)));
  expected_span->set_span_id(absl::HexStringToBytes(absl::StrCat(generated_int_hex)));

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  EXPECT_CALL(
      *mock_client_,
      sendRaw(_, _, Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(request_proto), _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies spans are exported with unknown HTTP method mapped to _OTHER
TEST_F(OpenTelemetryDriverTest, ExportOTLPSpanWithUnknownMethod) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
      context_.server_factory_context_.api_.random_;
  int64_t generated_int = 1;
  EXPECT_CALL(mock_random_generator_, random()).Times(3).WillRepeatedly(Return(generated_int));
  SystemTime timestamp = time_system_.systemTime();
  ON_CALL(stream_info_, startTime()).WillByDefault(Return(timestamp));

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  span->setTag("http.method", "PURGE");

  constexpr absl::string_view request_yaml = R"(
resource_spans:
  resource:
    attributes:
      key: "service.name"
      value:
        string_value: "unknown_service:envoy"
      key: "key1"
      value:
        string_value: "val1"
  scope_spans:
    scope:
      name: "envoy"
      version: {}
    spans:
      trace_id: "AAA"
      span_id: "AAA"
      name: "test"
      kind: SPAN_KIND_SERVER
      start_time_unix_nano: {}
      end_time_unix_nano: {}
      flags: 257
      attributes:
        - key: "http.method"
          value:
            string_value: "_OTHER"
  )";
  opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest request_proto;
  int64_t timestamp_ns = std::chrono::nanoseconds(timestamp.time_since_epoch()).count();
  absl::string_view envoy_version = Envoy::VersionInfo::version();

  TestUtility::loadFromYaml(fmt::format(request_yaml, envoy_version, timestamp_ns, timestamp_ns),
                            request_proto);
  std::string generated_int_hex = Hex::uint64ToHex(generated_int);
  auto* expected_span =
      request_proto.mutable_resource_spans(0)->mutable_scope_spans(0)->mutable_spans(0);
  expected_span->set_trace_id(
      absl::HexStringToBytes(absl::StrCat(generated_int_hex, generated_int_hex)));
  expected_span->set_span_id(absl::HexStringToBytes(absl::StrCat(generated_int_hex)));

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  EXPECT_CALL(
      *mock_client_,
      sendRaw(_, _, Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(request_proto), _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies spans are exported with their events
TEST_F(OpenTelemetryDriverTest, ExportOTLPSpanWithEvents) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
      context_.server_factory_context_.api_.random_;
  int64_t generated_int = 1;
  EXPECT_CALL(mock_random_generator_, random()).Times(3).WillRepeatedly(Return(generated_int));
  SystemTime timestamp = time_system_.systemTime();
  ON_CALL(stream_info_, startTime()).WillByDefault(Return(timestamp));

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  span->log(SystemTime(), "");
  span->log(SystemTime(SystemTime::duration(Event::TimeSystem::Milliseconds(1))), "event1");
  span->log(SystemTime(SystemTime::duration(Event::TimeSystem::Milliseconds(2))), "event2");

  // Note the placeholders for the bytes - cleaner to manually set after.
  constexpr absl::string_view request_yaml = R"(
resource_spans:
  resource:
    attributes:
      key: "service.name"
      value:
        string_value: "unknown_service:envoy"
      key: "key1"
      value:
        string_value: "val1"
  scope_spans:
    scope:
      name: "envoy"
      version: {}
    spans:
      trace_id: "AAA"
      span_id: "AAA"
      name: "test"
      kind: SPAN_KIND_SERVER
      start_time_unix_nano: {}
      end_time_unix_nano: {}
      flags: 257
      events:
        - name: event1
          time_unix_nano: 1000000
        - name: event2
          time_unix_nano: 2000000
  )";
  opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest request_proto;
  int64_t timestamp_ns = std::chrono::nanoseconds(timestamp.time_since_epoch()).count();
  absl::string_view envoy_version = Envoy::VersionInfo::version();

  TestUtility::loadFromYaml(fmt::format(request_yaml, envoy_version, timestamp_ns, timestamp_ns),
                            request_proto);
  std::string generated_int_hex = Hex::uint64ToHex(generated_int);
  auto* expected_span =
      request_proto.mutable_resource_spans(0)->mutable_scope_spans(0)->mutable_spans(0);
  expected_span->set_trace_id(
      absl::HexStringToBytes(absl::StrCat(generated_int_hex, generated_int_hex)));
  expected_span->set_span_id(absl::HexStringToBytes(absl::StrCat(generated_int_hex)));

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  EXPECT_CALL(
      *mock_client_,
      sendRaw(_, _, Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(request_proto), _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies spans are exported with their attributes and status
TEST_F(OpenTelemetryDriverTest, ExportOTLPSpanWithAttributesAndStatus) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
      context_.server_factory_context_.api_.random_;
  int64_t generated_int = 1;
  EXPECT_CALL(mock_random_generator_, random()).Times(3).WillRepeatedly(Return(generated_int));
  SystemTime timestamp = time_system_.systemTime();
  ON_CALL(stream_info_, startTime()).WillByDefault(Return(timestamp));

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  span->setTag("first_tag_name", "first_tag_value");
  span->setTag("second_tag_name", "second_tag_value");
  // Try an empty tag.
  span->setTag("", "empty_tag_value");
  // Overwrite a tag.
  span->setTag("first_tag_name", "first_tag_new_value");
  span->setTag("http.status_code", "500");

  // Note the placeholders for the bytes - cleaner to manually set after.
  constexpr absl::string_view request_yaml = R"(
resource_spans:
  resource:
    attributes:
      key: "service.name"
      value:
        string_value: "unknown_service:envoy"
      key: "key1"
      value:
        string_value: "val1"
  scope_spans:
    scope:
      name: "envoy"
      version: {}
    spans:
      trace_id: "AAA"
      span_id: "AAA"
      name: "test"
      kind: SPAN_KIND_SERVER
      start_time_unix_nano: {}
      end_time_unix_nano: {}
      flags: 257
      status:
        code: STATUS_CODE_ERROR
      attributes:
        - key: "first_tag_name"
          value:
            string_value: "first_tag_new_value"
        - key: "second_tag_name"
          value:
            string_value: "second_tag_value"
        - key: "http.status_code"
          value:
            string_value: "500"
  )";
  opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest request_proto;
  int64_t timestamp_ns = std::chrono::nanoseconds(timestamp.time_since_epoch()).count();
  absl::string_view envoy_version = Envoy::VersionInfo::version();

  TestUtility::loadFromYaml(fmt::format(request_yaml, envoy_version, timestamp_ns, timestamp_ns),
                            request_proto);
  std::string generated_int_hex = Hex::uint64ToHex(generated_int);
  auto* expected_span =
      request_proto.mutable_resource_spans(0)->mutable_scope_spans(0)->mutable_spans(0);
  expected_span->set_trace_id(
      absl::HexStringToBytes(absl::StrCat(generated_int_hex, generated_int_hex)));
  expected_span->set_span_id(absl::HexStringToBytes(absl::StrCat(generated_int_hex)));

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  EXPECT_CALL(
      *mock_client_,
      sendRaw(_, _, Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(request_proto), _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies Grpc spans are exported with their attributes and status
TEST_F(OpenTelemetryDriverTest, ExportOTLPGRPCSpanWithAttributesAndStatus) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
      context_.server_factory_context_.api_.random_;
  int64_t generated_int = 1;
  EXPECT_CALL(mock_random_generator_, random()).Times(3).WillRepeatedly(Return(generated_int));
  SystemTime timestamp = time_system_.systemTime();
  ON_CALL(stream_info_, startTime()).WillByDefault(Return(timestamp));

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  span->setTag("first_tag_name", "first_tag_value");
  span->setTag("second_tag_name", "second_tag_value");
  // Try an empty tag.
  span->setTag("", "empty_tag_value");
  // Overwrite a tag.
  span->setTag("first_tag_name", "first_tag_new_value");
  span->setTag("http.status_code", "200");
  span->setTag("grpc.status_code", "13");
  span->setTag("grpc.message", "connect Canceled randomly");

  // Note the placeholders for the bytes - cleaner to manually set after.
  constexpr absl::string_view request_yaml = R"(
resource_spans:
  resource:
    attributes:
      key: "service.name"
      value:
        string_value: "unknown_service:envoy"
      key: "key1"
      value:
        string_value: "val1"
  scope_spans:
    scope:
      name: "envoy"
      version: {}
    spans:
      trace_id: "AAA"
      span_id: "AAA"
      name: "test"
      kind: SPAN_KIND_SERVER
      start_time_unix_nano: {}
      end_time_unix_nano: {}
      flags: 257
      status:
        code: STATUS_CODE_ERROR
      attributes:
        - key: "first_tag_name"
          value:
            string_value: "first_tag_new_value"
        - key: "second_tag_name"
          value:
            string_value: "second_tag_value"
        - key: "http.status_code"
          value:
            string_value: "200"
        - key: "grpc.status_code"
          value:
            string_value: "13"
        - key: "grpc.message"
          value:
            string_value: "connect Canceled randomly"
  )";
  opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest request_proto;
  int64_t timestamp_ns = std::chrono::nanoseconds(timestamp.time_since_epoch()).count();
  absl::string_view envoy_version = Envoy::VersionInfo::version();

  TestUtility::loadFromYaml(fmt::format(request_yaml, envoy_version, timestamp_ns, timestamp_ns),
                            request_proto);
  std::string generated_int_hex = Hex::uint64ToHex(generated_int);
  auto* expected_span =
      request_proto.mutable_resource_spans(0)->mutable_scope_spans(0)->mutable_spans(0);
  expected_span->set_trace_id(
      absl::HexStringToBytes(absl::StrCat(generated_int_hex, generated_int_hex)));
  expected_span->set_span_id(absl::HexStringToBytes(absl::StrCat(generated_int_hex)));

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  EXPECT_CALL(
      *mock_client_,
      sendRaw(_, _, Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(request_proto), _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Not sampled spans are ignored
TEST_F(OpenTelemetryDriverTest, IgnoreNotSampledSpan) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  span->setSampled(false);

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U)).Times(0);
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _)).Times(0);
  span->finishSpan();
  EXPECT_EQ(0U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

TEST_F(OpenTelemetryDriverTest, UseLocalDecisionTrue) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  // The `useLocalDecision` should be true because there is no traceparent header in the request.
  EXPECT_TRUE(span->useLocalDecision());

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

TEST_F(OpenTelemetryDriverTest, UseLocalDecisionFalse) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"},
      {":path", "/"},
      {":method", "GET"},
      {"traceparent", "00-00000000000000010000000000000002-0000000000000003-01"}};

  // A propagated parent disables local-decision mode, but the request-entry tracing decision
  // still acts as a final veto.
  Tracing::SpanPtr span =
      driver_->startSpan(mock_tracing_config_, request_headers, stream_info_, operation_name_,
                         {Tracing::Reason::NotTraceable, false});
  // The `useLocalDecision` should be false because there is a traceparent header in the request.
  EXPECT_FALSE(span->useLocalDecision());
  EXPECT_FALSE(dynamic_cast<Span*>(span.get())->sampled());

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U)).Times(0);
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _)).Times(0);
  span->finishSpan();
  EXPECT_EQ(0U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

constexpr absl::string_view SampledParentTraceparent =
    "00-00000000000000010000000000000002-0000000000000003-01";
constexpr absl::string_view NotSampledParentTraceparent =
    "00-00000000000000010000000000000002-0000000000000003-00";
// The decision for a request that random sampling did not select and that passed overall sampling.
const Tracing::Decision NotSelectedByRandomSampling{Tracing::Reason::NotTraceable, false, true};

// By default the Envoy tracing decision is final, even when parent sampling is allowed.
TEST_F(OpenTelemetryDriverTest, HonorParentSamplingDecisionDisabledByDefault) {
  setupValidDriver();
  EXPECT_FALSE(
      startSpanAndGetSampled(std::string(SampledParentTraceparent), NotSelectedByRandomSampling));
}

// A sampled parent is honored when the request was only not selected by random sampling.
TEST_F(OpenTelemetryDriverTest, HonorParentSamplingDecisionSampledParent) {
  setupValidDriverHonoringParentSamplingDecision();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"},
      {":path", "/"},
      {":method", "GET"},
      {"traceparent", std::string(SampledParentTraceparent)}};
  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, NotSelectedByRandomSampling);
  EXPECT_FALSE(span->useLocalDecision());
  EXPECT_TRUE(dynamic_cast<Span*>(span.get())->sampled());

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .WillOnce(Return(1));
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

TEST_F(OpenTelemetryDriverTest, HonorParentSamplingDecisionRejectsInvalidTraceparentVersion) {
  setupValidDriverHonoringParentSamplingDecision();
  EXPECT_FALSE(startSpanAndGetSampled("ff-00000000000000010000000000000002-0000000000000003-01",
                                      NotSelectedByRandomSampling));
}

// A parent decision not to sample is honored.
TEST_F(OpenTelemetryDriverTest, HonorParentSamplingDecisionNotSampledParent) {
  setupValidDriverHonoringParentSamplingDecision();
  EXPECT_FALSE(startSpanAndGetSampled(std::string(NotSampledParentTraceparent),
                                      NotSelectedByRandomSampling));
  EXPECT_FALSE(startSpanAndGetSampled(std::string(NotSampledParentTraceparent),
                                      {Tracing::Reason::Sampling, true}));
}

// Explicit rejections (overall sampling, client sampling) and requests without a usable request ID
// do not allow parent sampling, so a sampled parent is still rejected.
TEST_F(OpenTelemetryDriverTest, HonorParentSamplingDecisionNotAllowed) {
  setupValidDriverHonoringParentSamplingDecision();
  EXPECT_FALSE(startSpanAndGetSampled(std::string(SampledParentTraceparent),
                                      {Tracing::Reason::NotTraceable, false, false}));
}

// The driver only honors the parent for Reason::NotTraceable, even if the flag is set. The HCM does
// not set the flag for other reasons; this guards the driver against such a decision.
TEST_F(OpenTelemetryDriverTest, HonorParentSamplingDecisionRequiresNotTraceableReason) {
  setupValidDriverHonoringParentSamplingDecision();
  EXPECT_FALSE(startSpanAndGetSampled(std::string(SampledParentTraceparent),
                                      {Tracing::Reason::HealthCheck, false, true}));
}

// Requests without a parent keep using the Envoy tracing decision.
TEST_F(OpenTelemetryDriverTest, HonorParentSamplingDecisionWithoutParent) {
  setupValidDriverHonoringParentSamplingDecision();
  EXPECT_FALSE(startSpanAndGetSampled("", NotSelectedByRandomSampling));
  EXPECT_TRUE(startSpanAndGetSampled("", {Tracing::Reason::Sampling, true}));
}

// A sampler cannot sample a span whose parent is not sampled, even when the parent is honored.
TEST_F(OpenTelemetryDriverTest, HonorParentSamplingDecisionWithSamplerNotSampledParent) {
  setupValidDriverWithAlwaysOnSamplerHonoringParentSamplingDecision();
  EXPECT_FALSE(startSpanAndGetSampled(std::string(NotSampledParentTraceparent),
                                      NotSelectedByRandomSampling));
}

// A sampled parent is honored when the configured sampler also samples the span.
TEST_F(OpenTelemetryDriverTest, HonorParentSamplingDecisionWithSamplerSampledParent) {
  setupValidDriverWithAlwaysOnSamplerHonoringParentSamplingDecision();
  EXPECT_TRUE(
      startSpanAndGetSampled(std::string(SampledParentTraceparent), NotSelectedByRandomSampling));
}

// Without parent sampling allowed, the sampler's decision is still vetoed by Envoy.
TEST_F(OpenTelemetryDriverTest, HonorParentSamplingDecisionWithSamplerNotAllowed) {
  setupValidDriverWithAlwaysOnSamplerHonoringParentSamplingDecision();
  EXPECT_FALSE(startSpanAndGetSampled(std::string(SampledParentTraceparent),
                                      {Tracing::Reason::NotTraceable, false, false}));
}

// A B3 parent is honored like a W3C parent. Without a B3 sampling flag the parent is not sampled,
// so Envoy's decision not to trace is kept.
TEST_F(OpenTelemetryDriverTest, HonorParentSamplingDecisionB3Parent) {
  setupValidDriverHonoringParentSamplingDecision("B3");
  const auto start_span_with_b3 = [this](absl::string_view b3) {
    Tracing::TestTraceContextImpl request_headers{
        {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}, {"b3", std::string(b3)}};
    Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                               operation_name_, NotSelectedByRandomSampling);
    EXPECT_EQ(b3_trace_id, span->getTraceId());
    return dynamic_cast<Span*>(span.get())->sampled();
  };
  EXPECT_TRUE(start_span_with_b3(absl::StrCat(b3_trace_id, "-", b3_span_id, "-1")));
  EXPECT_FALSE(start_span_with_b3(absl::StrCat(b3_trace_id, "-", b3_span_id, "-0")));
  EXPECT_FALSE(start_span_with_b3(absl::StrCat(b3_trace_id, "-", b3_span_id)));
}

TEST_F(OpenTelemetryDriverTest, RootSpanWithAlwaysOnSamplerStillHonorsEnvoyDecision) {
  setupValidDriverWithAlwaysOnSampler();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  Tracing::SpanPtr span =
      driver_->startSpan(mock_tracing_config_, request_headers, stream_info_, operation_name_,
                         {Tracing::Reason::NotTraceable, false});

  EXPECT_FALSE(span->useLocalDecision());
  EXPECT_FALSE(dynamic_cast<Span*>(span.get())->sampled());

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U)).Times(0);
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _)).Times(0);
  span->finishSpan();
  EXPECT_EQ(0U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

TEST_F(OpenTelemetryDriverTest, PropagatedSpanWithAlwaysOnSamplerStillHonorsEnvoyDecision) {
  setupValidDriverWithAlwaysOnSampler();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"},
      {":path", "/"},
      {":method", "GET"},
      {"traceparent", "00-00000000000000010000000000000002-0000000000000003-01"}};

  Tracing::SpanPtr span =
      driver_->startSpan(mock_tracing_config_, request_headers, stream_info_, operation_name_,
                         {Tracing::Reason::NotTraceable, false});

  EXPECT_FALSE(span->useLocalDecision());
  EXPECT_FALSE(dynamic_cast<Span*>(span.get())->sampled());

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U)).Times(0);
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _)).Times(0);
  span->finishSpan();
  EXPECT_EQ(0U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

TEST_F(OpenTelemetryDriverTest, AlwaysOnSamplerExportsWhenEnvoyDecisionAllowsTracing) {
  setupValidDriverWithAlwaysOnSampler();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"},
      {":path", "/"},
      {":method", "GET"},
      {"traceparent", "00-00000000000000010000000000000002-0000000000000003-01"}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});

  EXPECT_FALSE(span->useLocalDecision());
  EXPECT_TRUE(dynamic_cast<Span*>(span.get())->sampled());

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Disabling the local decision keeps a setSampled(false) decision and drops the span.
TEST_F(OpenTelemetryDriverTest, DisableLocalDecisionWithSampledFalse) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  // The span starts on the local decision and is sampled because there is no traceparent header.
  EXPECT_TRUE(span->useLocalDecision());
  EXPECT_TRUE(dynamic_cast<Span*>(span.get())->sampled());

  span->setSampled(false);
  span->disableLocalDecision();
  // Disabling the local decision stops the connection manager from re-deriving the decision.
  EXPECT_FALSE(span->useLocalDecision());
  EXPECT_FALSE(dynamic_cast<Span*>(span.get())->sampled());

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U)).Times(0);
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _)).Times(0);
  span->finishSpan();
  EXPECT_EQ(0U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Disabling the local decision keeps a setSampled(true) decision and keeps the span.
TEST_F(OpenTelemetryDriverTest, DisableLocalDecisionWithSampledTrue) {
  setupValidDriver();
  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};

  Tracing::SpanPtr span =
      driver_->startSpan(mock_tracing_config_, request_headers, stream_info_, operation_name_,
                         {Tracing::Reason::NotTraceable, false});
  // The span starts on the local decision and is unsampled because there is no traceparent header.
  EXPECT_TRUE(span->useLocalDecision());
  EXPECT_FALSE(dynamic_cast<Span*>(span.get())->sampled());

  span->setSampled(true);
  span->disableLocalDecision();
  EXPECT_FALSE(span->useLocalDecision());
  EXPECT_TRUE(dynamic_cast<Span*>(span.get())->sampled());

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies tracer throws exception when no exporter is configured
TEST_F(OpenTelemetryDriverTest, NoExporterConfigured) {
  const std::string yaml_string = "{}";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);
  EXPECT_THROW_WITH_MESSAGE(setup(opentelemetry_config), EnvoyException,
                            "OpenTelemetry Tracer must have exactly one of gRPC, HTTP, or custom "
                            "exporter configured.");
  EXPECT_EQ(driver_, nullptr);
}

// Verifies a custom service name is properly set on exported spans
TEST_F(OpenTelemetryDriverTest, ExportSpanWithCustomServiceName) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
    service_name: test-service-name
    )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);
  setup(opentelemetry_config);

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  NiceMock<Random::MockRandomGenerator>& mock_random_generator_ =
      context_.server_factory_context_.api_.random_;
  int64_t generated_int = 1;
  EXPECT_CALL(mock_random_generator_, random()).Times(3).WillRepeatedly(Return(generated_int));
  SystemTime timestamp = time_system_.systemTime();
  ON_CALL(stream_info_, startTime()).WillByDefault(Return(timestamp));

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  constexpr absl::string_view request_yaml = R"(
resource_spans:
  resource:
    attributes:
      key: "service.name"
      value:
        string_value: "test-service-name"
      key: "key1"
      value:
        string_value: "val1"
  scope_spans:
    scope:
      name: "envoy"
      version: {}
    spans:
      trace_id: "AAA"
      span_id: "AAA"
      name: "test"
      kind: SPAN_KIND_SERVER
      start_time_unix_nano: {}
      end_time_unix_nano: {}
      flags: 257
  )";
  opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest request_proto;
  int64_t timestamp_ns = std::chrono::nanoseconds(timestamp.time_since_epoch()).count();
  absl::string_view envoy_version = Envoy::VersionInfo::version();

  TestUtility::loadFromYaml(fmt::format(request_yaml, envoy_version, timestamp_ns, timestamp_ns),
                            request_proto);
  std::string generated_int_hex = Hex::uint64ToHex(generated_int);
  auto* expected_span =
      request_proto.mutable_resource_spans(0)->mutable_scope_spans(0)->mutable_spans(0);
  expected_span->set_trace_id(
      absl::HexStringToBytes(absl::StrCat(generated_int_hex, generated_int_hex)));
  expected_span->set_span_id(absl::HexStringToBytes(absl::StrCat(generated_int_hex)));

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  EXPECT_CALL(
      *mock_client_,
      sendRaw(_, _, Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(request_proto), _, _, _));
  span->finishSpan();
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies the export using the HTTP exporter
TEST_F(OpenTelemetryDriverTest, ExportOTLPSpanHTTP) {
  context_.server_factory_context_.cluster_manager_.thread_local_cluster_.cluster_.info_->name_ =
      "my_o11y_backend";
  context_.server_factory_context_.cluster_manager_.initializeThreadLocalClusters(
      {"my_o11y_backend"});
  ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_,
          httpAsyncClient())
      .WillByDefault(ReturnRef(
          context_.server_factory_context_.cluster_manager_.thread_local_cluster_.async_client_));
  context_.server_factory_context_.cluster_manager_.initializeClusters({"my_o11y_backend"}, {});
  setupValidDriverWithHttpExporter();

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  // Check that spans are buffered and flushed properly with max cache size.
  // Flush after a single span.
  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .Times(1)
      .WillRepeatedly(Return(1));
  // We should see a call to the async client to export that single span.
  EXPECT_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_.async_client_,
              send_(_, _, _));

  span->finishSpan();

  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
}

// Verifies that spans_export_failed is incremented when the exporter fails to send the request.
TEST_F(OpenTelemetryDriverTest, FailedExportIncrementsSpansExportFailed) {
  context_.server_factory_context_.cluster_manager_.thread_local_cluster_.cluster_.info_->name_ =
      "my_o11y_backend";
  context_.server_factory_context_.cluster_manager_.initializeThreadLocalClusters(
      {"my_o11y_backend"});
  ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_,
          httpAsyncClient())
      .WillByDefault(ReturnRef(
          context_.server_factory_context_.cluster_manager_.thread_local_cluster_.async_client_));
  context_.server_factory_context_.cluster_manager_.initializeClusters({"my_o11y_backend"}, {});
  setupValidDriverWithHttpExporter();

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  EXPECT_NE(span.get(), nullptr);

  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .WillRepeatedly(Return(1));
  // A null in-flight request makes the HTTP exporter report failure.
  EXPECT_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_.async_client_,
              send_(_, _, _))
      .WillOnce(Return(nullptr));

  span->finishSpan();

  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_sent").value());
  EXPECT_EQ(1U, stats_.counter("tracing.opentelemetry.spans_export_failed").value());
}

// Verifies that grpc_service.timeout is propagated to the gRPC trace export RequestOptions.
TEST_F(OpenTelemetryDriverTest, GrpcExporterPropagatesTimeout) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.250s
  )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);
  setup(opentelemetry_config);

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .WillRepeatedly(Return(1));
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _))
      .WillOnce([](absl::string_view, absl::string_view, Buffer::InstancePtr&&,
                   Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                   const Http::AsyncClient::RequestOptions& options) -> Grpc::AsyncRequest* {
        EXPECT_EQ(options.timeout, std::chrono::milliseconds(250));
        return nullptr;
      });

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  ASSERT_NE(span, nullptr);
  span->finishSpan();
}

TEST_F(OpenTelemetryDriverTest, GrpcExporterUnsetTimeout) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
  )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);
  setup(opentelemetry_config);

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .WillRepeatedly(Return(1));
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _))
      .WillOnce([](absl::string_view, absl::string_view, Buffer::InstancePtr&&,
                   Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                   const Http::AsyncClient::RequestOptions& options) -> Grpc::AsyncRequest* {
        EXPECT_EQ(options.timeout, std::nullopt);
        return nullptr;
      });

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  ASSERT_NE(span, nullptr);
  span->finishSpan();
}

TEST_F(OpenTelemetryDriverTest, GrpcExporterZeroTimeout) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0s
  )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);
  setup(opentelemetry_config);

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .WillRepeatedly(Return(1));
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _))
      .WillOnce([](absl::string_view, absl::string_view, Buffer::InstancePtr&&,
                   Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                   const Http::AsyncClient::RequestOptions& options) -> Grpc::AsyncRequest* {
        EXPECT_EQ(options.timeout, std::nullopt);
        return nullptr;
      });

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  ASSERT_NE(span, nullptr);
  span->finishSpan();
}

TEST_F(OpenTelemetryDriverTest, GrpcExporterSubMillisecondTimeoutRoundsUpToOneMs) {
  const std::string yaml_string = R"EOF(
    grpc_service:
      envoy_grpc:
        cluster_name: fake-cluster
      timeout: 0.0005s
  )EOF";
  envoy::config::trace::v3::OpenTelemetryConfig opentelemetry_config;
  TestUtility::loadFromYaml(yaml_string, opentelemetry_config);
  setup(opentelemetry_config);

  Tracing::TestTraceContextImpl request_headers{
      {":authority", "test.com"}, {":path", "/"}, {":method", "GET"}};
  EXPECT_CALL(runtime_.snapshot_, getInteger("tracing.opentelemetry.min_flush_spans", 5U))
      .WillRepeatedly(Return(1));
  EXPECT_CALL(*mock_client_, sendRaw(_, _, _, _, _, _))
      .WillOnce([](absl::string_view, absl::string_view, Buffer::InstancePtr&&,
                   Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                   const Http::AsyncClient::RequestOptions& options) -> Grpc::AsyncRequest* {
        EXPECT_EQ(options.timeout, std::chrono::milliseconds(1));
        return nullptr;
      });

  Tracing::SpanPtr span = driver_->startSpan(mock_tracing_config_, request_headers, stream_info_,
                                             operation_name_, {Tracing::Reason::Sampling, true});
  ASSERT_NE(span, nullptr);
  span->finishSpan();
}

} // namespace OpenTelemetry
} // namespace Tracers
} // namespace Extensions
} // namespace Envoy

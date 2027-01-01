#include "envoy/config/trace/v3/opentelemetry.pb.h"
#include "envoy/extensions/filters/http/mcp/v3/mcp.pb.h"
#include "envoy/http/header_map.h"

#include "source/common/protobuf/utility.h"

#include "test/integration/fake_access_log.h"
#include "test/integration/fake_upstream.h"
#include "test/integration/http_integration.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "absl/strings/escaping.h"
#include "absl/strings/substitute.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "opentelemetry/proto/collector/trace/v1/trace_service.pb.h"
#include "opentelemetry/proto/trace/v1/trace.pb.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Mcp {
namespace {

using ::testing::AllOf;
using ::testing::IsEmpty;
using ::testing::Ne;
using ::testing::Not;

class McpFilterIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                                 public HttpIntegrationTest {
public:
  McpFilterIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP2, GetParam()) {}

  // The stat names asserted below must be the same whether or not the HTTP filters are created
  // with the connection manager's prefixed scope. Exercise both modes of the runtime guard without
  // doubling the test matrix: the two IP versions run the server with the guard on and off.
  bool prefixedScope() const { return version_ != Network::Address::IpVersion::v6; }

  void initialize() override {
    config_helper_.addRuntimeOverride(
        "envoy.reloadable_features.use_stats_prefix_scope_for_http_filter",
        prefixedScope() ? "true" : "false");
    HttpIntegrationTest::initialize();
  }

  void initializeFilter(const std::string& config = "") {
    const std::string filter_config = config.empty() ? R"EOF(
      name: envoy.filters.http.mcp
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
        traffic_mode: PASS_THROUGH
        request_storage_mode: DYNAMIC_METADATA
    )EOF"
                                                     : config;

    config_helper_.prependFilter(filter_config);
    initialize();
  }

  void initializeOpenTelemetry() {
    using envoy::config::trace::v3::OpenTelemetryConfig;
    using envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager;

    fake_upstreams_count_++;

    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* trace_cluster = bootstrap.mutable_static_resources()->add_clusters();
      trace_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      trace_cluster->set_name("trace-receiver");

      auto* layer = bootstrap.mutable_layered_runtime()->add_layers();
      layer->set_name("test_otel_static_layer");
      Protobuf::Struct runtime_config;
      // Set the flush interval to a value longer than we expect this test to run.
      // This prevents spans from being exported when a timer fires.
      (*runtime_config.mutable_fields())["tracing.opentelemetry.flush_interval_ms"]
          .set_number_value(60 * 60 * 1000);
      // Flush each span immediately.
      (*runtime_config.mutable_fields())["tracing.opentelemetry.min_flush_spans"].set_number_value(
          1);
      *layer->mutable_static_layer() = runtime_config;
    });

    config_helper_.addConfigModifier([&](HttpConnectionManager& hcm) -> void {
      auto* trace_receiver_upstream_ = fake_upstreams_.back().get();

      HttpConnectionManager::Tracing tracing;
      tracing.mutable_random_sampling()->set_value(100);
      tracing.mutable_spawn_upstream_span()->set_value(false);

      OpenTelemetryConfig otel_config;
      otel_config.set_service_name("my-service");

      auto* http_service = otel_config.mutable_http_service();
      auto* http_uri = http_service->mutable_http_uri();
      http_uri->set_uri(fmt::format("http://{}:{}/v1/traces",
                                    Network::Test::getLoopbackAddressUrlString(GetParam()),
                                    trace_receiver_upstream_->localAddress()->ip()->port()));
      http_uri->set_cluster("trace-receiver");
      http_uri->mutable_timeout()->set_seconds(1);

      auto* header = http_service->add_request_headers_to_add();
      header->mutable_header()->set_key("x-custom-formatter");
      header->mutable_header()->set_value("%HOSTNAME%");

      tracing.mutable_provider()->set_name("envoy.tracers.opentelemetry");
      std::ignore = tracing.mutable_provider()->mutable_typed_config()->PackFrom(otel_config);

      *hcm.mutable_tracing() = tracing;
    });
  }

  absl::StatusOr<opentelemetry::proto::trace::v1::Span> waitForNextSpan() {
    FakeHttpConnectionPtr trace_connection;
    if (!fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, trace_connection)) {
      return absl::AbortedError("Timed out waiting for HTTP connection");
    }
    FakeStreamPtr trace_stream;
    if (!trace_connection->waitForNewStream(*dispatcher_, trace_stream)) {
      return absl::AbortedError("Timed out waiting for new stream");
    }
    if (!trace_stream->waitForEndStream(*dispatcher_)) {
      return absl::AbortedError("Timed out waiting for end of stream");
    }
    trace_stream->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

    opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest export_request;
    if (!export_request.ParseFromString(trace_stream->body().toString())) {
      return absl::InvalidArgumentError("Failed to parse export request");
    }
    if (export_request.resource_spans_size() != 1) {
      return absl::InvalidArgumentError("Expected exactly one resource span");
    }
    if (export_request.resource_spans(0).scope_spans_size() != 1) {
      return absl::InvalidArgumentError("Expected exactly one scope");
    }
    if (export_request.resource_spans(0).scope_spans(0).spans_size() != 1) {
      return absl::InvalidArgumentError("Expected exactly one span");
    }
    const opentelemetry::proto::trace::v1::Span span =
        export_request.resource_spans(0).scope_spans(0).spans(0);
    if (!trace_connection->close()) {
      return absl::InternalError("Failed to close trace connection");
    }
    if (!trace_connection->waitForDisconnect()) {
      return absl::AbortedError("Timed out waiting for trace connection to end");
    }
    return span;
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, McpFilterIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()));

// Test that a non-POST request is ignored and passes through.
TEST_P(McpFilterIntegrationTest, NonPostRequestIgnored) {
  initializeFilter();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{
          {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}},
      0);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test that a valid JSON-RPC POST request passes through successfully.
TEST_P(McpFilterIntegrationTest, ValidJsonRpcPostRequest) {
  FakeAccessLogFactory factory;
  Registry::InjectFactory<AccessLog::AccessLogInstanceFactory> factory_register(factory);

  bool metadata_verified = false;
  factory.setLogCallback(
      [&metadata_verified](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& dynamic_metadata = stream_info.dynamicMetadata().filter_metadata();
        auto it = dynamic_metadata.find("envoy.filters.http.mcp");
        if (it != dynamic_metadata.end()) {
          Protobuf::Struct expected_metadata;
          MessageUtil::loadFromJson(R"json({
            "status": "mcp_ok",
            "is_mcp_request": true,
            "jsonrpc": "2.0",
            "method": "tools/call",
            "params": {
              "name": "test_tool"
            }
          })json",
                                    expected_metadata);
          EXPECT_TRUE(TestUtility::protoEqual(expected_metadata, it->second))
              << "got:\n"
              << it->second.DebugString() << "\nexpected:\n"
              << expected_metadata.DebugString();
          metadata_verified = true;
        }
      });

  config_helper_.addConfigModifier([](ConfigHelper::HttpConnectionManager& hcm) {
    auto* access_log = hcm.add_access_log();
    access_log->set_name("envoy.access_loggers.test");
    test::integration::accesslog::FakeAccessLog access_log_config;
    std::ignore = access_log->mutable_typed_config()->PackFrom(access_log_config);
  });

  initializeFilter();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  const std::string request_body =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "test_tool"}})";
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"}},
      request_body);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(request_body, upstream_request_->body().toString());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_TRUE(metadata_verified);
}

TEST_P(McpFilterIntegrationTest, HeadersAttributeSourceUsesHeaderMetadata) {
  FakeAccessLogFactory factory;
  Registry::InjectFactory<AccessLog::AccessLogInstanceFactory> factory_register(factory);

  bool metadata_verified = false;
  factory.setLogCallback(
      [&metadata_verified](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& dynamic_metadata = stream_info.dynamicMetadata().filter_metadata();

        auto it = dynamic_metadata.find("envoy.filters.http.mcp");
        ASSERT_NE(it, dynamic_metadata.end());

        const auto& metadata = it->second;

        EXPECT_EQ("tasks/get", metadata.fields().at("method").string_value());

        const auto& params = metadata.fields().at("params").struct_value();

        EXPECT_EQ("header-task", params.fields().at("taskId").string_value());

        metadata_verified = true;
      });

  config_helper_.addConfigModifier([](ConfigHelper::HttpConnectionManager& hcm) {
    auto* access_log = hcm.add_access_log();
    access_log->set_name("envoy.access_loggers.test");

    test::integration::accesslog::FakeAccessLog access_log_config;
    std::ignore = access_log->mutable_typed_config()->PackFrom(access_log_config);
  });

  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: PASS_THROUGH
  request_storage_mode: DYNAMIC_METADATA
  attribute_source: HEADERS
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"body-task"}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"},
                                     {"mcp-method", "tasks/get"},
                                     {"mcp-name", "header-task"}},
      request_body);

  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  EXPECT_TRUE(metadata_verified);
}

TEST_P(McpFilterIntegrationTest, VerifyRejectsHeaderBodyMismatch) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: REJECT_NO_MCP
  attribute_source: VERIFY
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"body-task"}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"},
                                     {"mcp-method", "tasks/get"},
                                     {"mcp-name", "header-task"}},
      request_body);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_EQ("400", response->headers().getStatusValue());

  // The upstream should NOT receive a request because the filter sends a local reply.
  EXPECT_EQ(nullptr, upstream_request_);
}

TEST_P(McpFilterIntegrationTest, RejectsProtocolVersionHeaderBodyMismatch) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: REJECT_NO_MCP
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123","_meta":{"io.modelcontextprotocol/protocolVersion":"2025-11-25"}}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"},
                                     {"mcp-method", "tasks/get"},
                                     {"mcp-name", "task-123"}},
      request_body);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("400", response->headers().getStatusValue());

  // The upstream should not receive the request because the filter rejects it locally.
  EXPECT_EQ(nullptr, upstream_request_);
}

TEST_P(McpFilterIntegrationTest, RejectsProtocolVersionHeaderBodyMismatchReply) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: REJECT_NO_MCP
  max_supported_protocol_version: "2026-07-28"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123","_meta":{"io.modelcontextprotocol/protocolVersion":"2025-11-25"}}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"},
                                     {"mcp-method", "tasks/get"},
                                     {"mcp-name", "task-123"}},
      request_body);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_EQ("400", response->headers().getStatusValue());
  EXPECT_EQ("application/json", response->headers().getContentTypeValue());

  EXPECT_THAT(response->body(), testing::HasSubstr("\"jsonrpc\":\"2.0\""));
  EXPECT_THAT(response->body(), testing::HasSubstr("\"code\":-32020"));
  EXPECT_THAT(response->body(),
              testing::HasSubstr("MCP-Protocol-Version header does not match request body"));

  EXPECT_EQ(nullptr, upstream_request_);
}

TEST_P(McpFilterIntegrationTest, RejectsMissingProtocolVersionMeta) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: REJECT_NO_MCP
  max_supported_protocol_version: "2026-07-28"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123"}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"},
                                     {"mcp-method", "tasks/get"},
                                     {"mcp-name", "task-123"}},
      request_body);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_EQ("400", response->headers().getStatusValue());
  EXPECT_THAT(response->body(), testing::HasSubstr("\"code\":-32602"));
  EXPECT_THAT(response->body(), testing::HasSubstr("Missing or invalid params._meta field: "
                                                   "io.modelcontextprotocol/protocolVersion"));

  EXPECT_EQ(nullptr, upstream_request_);
}

TEST_P(McpFilterIntegrationTest, NewSpecRejectsMissingMethodHeader) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: REJECT_NO_MCP
  max_supported_protocol_version: "2026-07-28"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123"}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"},
                                     {"mcp-name", "task-123"}},
      request_body);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_EQ("400", response->headers().getStatusValue());
  EXPECT_THAT(response->body(), testing::HasSubstr("Missing required Mcp-Method header"));

  EXPECT_EQ(nullptr, upstream_request_);
}

TEST_P(McpFilterIntegrationTest, NewSpecPassThroughAllowsMissingMethodHeader) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: PASS_THROUGH
  max_supported_protocol_version: "2026-07-28"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123"}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"},
                                     {"mcp-name", "task-123"}},
      request_body);

  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

TEST_P(McpFilterIntegrationTest, NewSpecRejectsMissingNameHeader) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: REJECT_NO_MCP
  max_supported_protocol_version: "2026-07-28"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123"}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"},
                                     {"mcp-method", "tasks/get"}},
      request_body);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_EQ("400", response->headers().getStatusValue());
  EXPECT_THAT(response->body(), testing::HasSubstr("Missing required Mcp-Name header"));

  EXPECT_EQ(nullptr, upstream_request_);
}

TEST_P(McpFilterIntegrationTest, NewSpecRejectsRepeatedNameHeader) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: REJECT_NO_MCP
  max_supported_protocol_version: "2026-07-28"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123"}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"},
                                     {"mcp-method", "tasks/get"},
                                     {"mcp-name", "task-123"},
                                     {"mcp-name", "task-456"}},
      request_body);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_EQ("400", response->headers().getStatusValue());
  EXPECT_THAT(response->body(), testing::HasSubstr("Repeated Mcp-Name header"));

  EXPECT_EQ(nullptr, upstream_request_);
}

TEST_P(McpFilterIntegrationTest, NewSpecRejectsNonUtf8NameHeader) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: REJECT_NO_MCP
  max_supported_protocol_version: "2026-07-28"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123"}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"},
                                     {"mcp-method", "tasks/get"},
                                     {"mcp-name", "task-123\xff"}},
      request_body);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_EQ("400", response->headers().getStatusValue());
  EXPECT_THAT(response->body(), testing::HasSubstr("Mcp-Name header is not valid UTF-8"));

  EXPECT_EQ(nullptr, upstream_request_);
}

// A repeated Mcp-Name header is not used, so the attribute comes from the body even though
// attribute_source is HEADERS.
TEST_P(McpFilterIntegrationTest, HeadersAttributeSourceIgnoresRepeatedNameHeader) {
  FakeAccessLogFactory factory;
  Registry::InjectFactory<AccessLog::AccessLogInstanceFactory> factory_register(factory);

  bool metadata_verified = false;
  factory.setLogCallback(
      [&metadata_verified](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& dynamic_metadata = stream_info.dynamicMetadata().filter_metadata();

        auto it = dynamic_metadata.find("envoy.filters.http.mcp");
        ASSERT_NE(it, dynamic_metadata.end());

        const auto& metadata = it->second;

        EXPECT_EQ("tasks/get", metadata.fields().at("method").string_value());

        const auto& params = metadata.fields().at("params").struct_value();

        EXPECT_EQ("body-task", params.fields().at("taskId").string_value());

        metadata_verified = true;
      });

  config_helper_.addConfigModifier([](ConfigHelper::HttpConnectionManager& hcm) {
    auto* access_log = hcm.add_access_log();
    access_log->set_name("envoy.access_loggers.test");

    test::integration::accesslog::FakeAccessLog access_log_config;
    std::ignore = access_log->mutable_typed_config()->PackFrom(access_log_config);
  });

  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: PASS_THROUGH
  request_storage_mode: DYNAMIC_METADATA
  attribute_source: HEADERS
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"body-task"}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"},
                                     {"mcp-method", "tasks/get"},
                                     {"mcp-name", "header-task"},
                                     {"mcp-name", "other-task"}},
      request_body);

  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  EXPECT_TRUE(metadata_verified);
}

TEST_P(McpFilterIntegrationTest, NewSpecAllowsMethodWithoutNameHeader) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: PASS_THROUGH
  max_supported_protocol_version: "2026-07-28"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"logging/setLevel","params":{"level":"info"}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"},
                                     {"mcp-method", "logging/setLevel"}},
      request_body);

  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

TEST_P(McpFilterIntegrationTest, MaxSupportedVersionAllowsMissingProtocolVersionHeader) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: PASS_THROUGH
  max_supported_protocol_version: "2026-07-28"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123"}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-method", "tasks/get"},
                                     {"mcp-name", "task-123"}},
      request_body);

  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

TEST_P(McpFilterIntegrationTest, RejectsUnsupportedProtocolVersion) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: REJECT_NO_MCP
  max_supported_protocol_version: "2025-11-25"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123"}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"}},
      request_body);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("400", response->headers().getStatusValue());

  EXPECT_EQ(nullptr, upstream_request_);
}

TEST_P(McpFilterIntegrationTest, RejectsUnsupportedProtocolVersionReply) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: REJECT_NO_MCP
  max_supported_protocol_version: "2025-11-25"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string request_body =
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123"}})";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"},
                                     {"mcp-protocol-version", "2026-07-28"}},
      request_body);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_EQ("400", response->headers().getStatusValue());
  EXPECT_EQ("application/json", response->headers().getContentTypeValue());

  EXPECT_THAT(response->body(), testing::HasSubstr("\"jsonrpc\":\"2.0\""));
  EXPECT_THAT(response->body(), testing::HasSubstr("\"code\":-32022"));
  EXPECT_THAT(response->body(), testing::HasSubstr("\"requested\":\"2026-07-28\""));
  EXPECT_THAT(response->body(), testing::HasSubstr("\"2026-07-28\""));

  EXPECT_EQ(nullptr, upstream_request_);
}

TEST_P(McpFilterIntegrationTest, NewSpecRejectsDeleteWithMethodNotAllowed) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: REJECT_NO_MCP
  max_supported_protocol_version: "2026-07-28"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "DELETE"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"mcp-session-id", "session-123"},
                                     {"mcp-protocol-version", "2026-07-28"}});

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("405", response->headers().getStatusValue());

  // The legacy DELETE transport is rejected locally for the new protocol.
  EXPECT_EQ(nullptr, upstream_request_);
}

TEST_P(McpFilterIntegrationTest, NewSpecRejectsSseGetWithMethodNotAllowed) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: REJECT_NO_MCP
  max_supported_protocol_version: "2026-07-28"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "text/event-stream"},
                                     {"mcp-protocol-version", "2026-07-28"}});

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("405", response->headers().getStatusValue());

  // The legacy GET + SSE transport is rejected locally for the new protocol.
  EXPECT_EQ(nullptr, upstream_request_);
}

TEST_P(McpFilterIntegrationTest, LegacyProtocolAllowsDelete) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: PASS_THROUGH
  max_supported_protocol_version: "2025-11-25"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "DELETE"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"mcp-session-id", "session-123"},
                                     {"mcp-protocol-version", "2025-11-25"}});

  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

TEST_P(McpFilterIntegrationTest, LegacyProtocolAllowsSseGet) {
  initializeFilter(R"EOF(
name: envoy.filters.http.mcp
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  traffic_mode: PASS_THROUGH
  max_supported_protocol_version: "2025-11-25"
)EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "text/event-stream"},
                                     {"mcp-protocol-version", "2025-11-25"}});

  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test that an MCP request with malformed JSON is passed through in PASS_THROUGH mode.
TEST_P(McpFilterIntegrationTest, InvalidJsonBodyPassedThrough) {
  FakeAccessLogFactory factory;
  Registry::InjectFactory<AccessLog::AccessLogInstanceFactory> factory_register(factory);

  bool metadata_verified = false;
  factory.setLogCallback(
      [&metadata_verified](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& dynamic_metadata = stream_info.dynamicMetadata().filter_metadata();
        auto it = dynamic_metadata.find("envoy.filters.http.mcp");
        if (it != dynamic_metadata.end()) {
          Protobuf::Struct expected_metadata;
          MessageUtil::loadFromJson(R"json({
            "status": "mcp_ok",
            "passthrough_reason": "mcp_parse_error",
            "is_mcp_request": false
          })json",
                                    expected_metadata);
          EXPECT_TRUE(TestUtility::protoEqual(expected_metadata, it->second))
              << "got:\n"
              << it->second.DebugString() << "\nexpected:\n"
              << expected_metadata.DebugString();
          metadata_verified = true;
        }
      });

  config_helper_.addConfigModifier([](ConfigHelper::HttpConnectionManager& hcm) {
    auto* access_log = hcm.add_access_log();
    access_log->set_name("envoy.access_loggers.test");
    test::integration::accesslog::FakeAccessLog access_log_config;
    std::ignore = access_log->mutable_typed_config()->PackFrom(access_log_config);
  });

  initializeFilter();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"}},
      R"({"jsonrpc": "2.0",)"); // Malformed JSON

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_TRUE(metadata_verified);
}

// Test that a body that is not JSON at all is rejected as soon as it fails to parse. Unlike the
// incomplete body above, which is only rejected once the stream ends, this increments the
// 'invalid_json' counter. The rejection itself requires REJECT_NO_MCP mode; in PASS_THROUGH mode
// the counter is incremented but the request continues upstream.
TEST_P(McpFilterIntegrationTest, ImmediateInvalidJsonRejected) {
  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: REJECT_NO_MCP
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"}},
      "invalid_json_content");

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_FALSE(upstream_request_ != nullptr);
  EXPECT_EQ("400", response->headers().getStatusValue());
  EXPECT_THAT(response->body(), testing::HasSubstr("not a valid JSON"));
  // The filter creates its stats in the connection manager's scope, so they carry its stat prefix.
  test_server_->waitForCounter("http.config_test.mcp.invalid_json", testing::Eq(1));
}

// Test no-MCP traffic is passed through without the JSON_RPC 2.0
TEST_P(McpFilterIntegrationTest, MissingJsonRpcFieldPass) {
  initializeFilter();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"}},
      R"({"method": "test"})");

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test no-MCP traffic is passed through without both accept headers
TEST_P(McpFilterIntegrationTest, NoAcceptHeaderPassThrough) {
  initializeFilter();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"}},
      R"({"method": "test"})");

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test that a POST request with the wrong content type is ignored and passes through.
TEST_P(McpFilterIntegrationTest, WrongContentTypePostRequestIgnored) {
  initializeFilter();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  const std::string request_body = R"({"jsonrpc": "2.0", "method": "test"})";
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "text/plain"}}, // Incorrect content type
      request_body);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test that invalid JSON is allowed in PASS_THROUGH mode and forwarded to upstream.
TEST_P(McpFilterIntegrationTest, PassThroughModeAllowsInvalidJson) {
  initializeFilter();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  // Invalid JSON (unclosed brace)
  const std::string request_body = R"({"jsonrpc": "2.0", "method": "test")";
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"}},
      request_body);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test no-MCP traffic is passed through without both accept headers
TEST_P(McpFilterIntegrationTest, NoAcceptHeaderReject) {
  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: REJECT_NO_MCP
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"}},
      R"({"method": "test"})");

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_FALSE(upstream_request_);
  EXPECT_EQ("400", response->headers().getStatusValue());
  EXPECT_THAT(response->body(), testing::HasSubstr("Only MCP"));
  test_server_->waitForCounter("http.config_test.mcp.requests_rejected", testing::Eq(1));
}

// Test valid MCP JSON-RPC POST with case-insensitive Content-Type is inspected and accepted.
TEST_P(McpFilterIntegrationTest, PostWithCaseInsensitiveContentType) {
  FakeAccessLogFactory factory;
  Registry::InjectFactory<AccessLog::AccessLogInstanceFactory> factory_register(factory);

  bool metadata_verified = false;
  factory.setLogCallback(
      [&metadata_verified](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& dynamic_metadata = stream_info.dynamicMetadata().filter_metadata();
        auto it = dynamic_metadata.find("envoy.filters.http.mcp");
        if (it != dynamic_metadata.end()) {
          EXPECT_TRUE(it->second.fields().at("is_mcp_request").bool_value());
          EXPECT_EQ("tools/call", it->second.fields().at("method").string_value());
          metadata_verified = true;
        }
      });

  config_helper_.addConfigModifier([](ConfigHelper::HttpConnectionManager& hcm) {
    auto* access_log = hcm.add_access_log();
    access_log->set_name("envoy.access_loggers.test");
    test::integration::accesslog::FakeAccessLog access_log_config;
    std::ignore = access_log->mutable_typed_config()->PackFrom(access_log_config);
  });

  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: REJECT_NO_MCP
      request_storage_mode: DYNAMIC_METADATA
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));
  const std::string request_body =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "test_tool"}})";
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json, text/event-stream"},
                                     {"content-type", "Application/JSON\t; charset=utf-8"}},
      request_body);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_TRUE(metadata_verified);
}

// Test REJECT_NO_MCP mode - non-MCP traffic rejected
TEST_P(McpFilterIntegrationTest, RejectNoMcpModeRejectsNonMcp) {
  FakeAccessLogFactory factory;
  Registry::InjectFactory<AccessLog::AccessLogInstanceFactory> factory_register(factory);

  bool metadata_verified = false;
  factory.setLogCallback(
      [&metadata_verified](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& dynamic_metadata = stream_info.dynamicMetadata().filter_metadata();
        auto it = dynamic_metadata.find("envoy.filters.http.mcp");
        if (it != dynamic_metadata.end()) {
          Protobuf::Struct expected_metadata;
          MessageUtil::loadFromJson(R"json({
            "status": "mcp_reject_no_mcp",
            "is_mcp_request": false
          })json",
                                    expected_metadata);
          EXPECT_TRUE(TestUtility::protoEqual(expected_metadata, it->second))
              << "got:\n"
              << it->second.DebugString() << "\nexpected:\n"
              << expected_metadata.DebugString();
          metadata_verified = true;
        }
      });

  config_helper_.addConfigModifier([](ConfigHelper::HttpConnectionManager& hcm) {
    auto* access_log = hcm.add_access_log();
    access_log->set_name("envoy.access_loggers.test");
    test::integration::accesslog::FakeAccessLog access_log_config;
    std::ignore = access_log->mutable_typed_config()->PackFrom(access_log_config);
  });

  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: REJECT_NO_MCP
      request_storage_mode: DYNAMIC_METADATA
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Regular GET request should be rejected
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{
          {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}},
      "");

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_FALSE(upstream_request_);
  EXPECT_EQ("400", response->headers().getStatusValue());
  EXPECT_THAT(response->body(), testing::HasSubstr("Only MCP"));
  EXPECT_TRUE(metadata_verified);
}

// Test REJECT_NO_MCP mode - SSE request passes
TEST_P(McpFilterIntegrationTest, RejectNoMcpModeAllowsSseRequest) {
  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: REJECT_NO_MCP
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // GET request with SSE Accept header
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                     {":path", "/mcp"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "text/event-stream"}},
      "");

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{
          {":status", "200"}, {"content-type", "text/event-stream"}, {"cache-control", "no-cache"}},
      false);

  upstream_request_->encodeData("data: {\"type\": \"message\"}\n\n", true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test REJECT_NO_MCP mode - invalid JSON-RPC rejected
TEST_P(McpFilterIntegrationTest, RejectNoMcpModeRejectsInvalidJsonRpc) {
  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: REJECT_NO_MCP
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Invalid JSON-RPC (wrong version)
  const std::string request_body = R"({
    "jsonrpc": "1.0",
    "method": "test",
    "id": 1
  })";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"}},
      request_body);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_FALSE(upstream_request_);
  EXPECT_EQ("400", response->headers().getStatusValue());
  EXPECT_THAT(response->body(), testing::HasSubstr("JSON-RPC 2.0"));
}

// Test Accept header with multiple values including SSE
TEST_P(McpFilterIntegrationTest, AcceptHeaderWithMultipleValues) {
  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: REJECT_NO_MCP
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // GET request with multiple Accept values including SSE
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                     {":path", "/mcp"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json, text/event-stream, */*"}},
      "");

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test per-route override to REJECT_NO_MCP
TEST_P(McpFilterIntegrationTest, PerRouteOverrideToReject) {
  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: PASS_THROUGH
  )EOF");

  // Configure specific route to reject non-MCP
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
        route->mutable_match()->set_path("/api/mcp");

        envoy::extensions::filters::http::mcp::v3::McpOverride mcp_override;
        mcp_override.set_traffic_mode(
            envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
        std::ignore =
            (*route->mutable_typed_per_filter_config())["envoy.filters.http.mcp"].PackFrom(
                mcp_override);
      });

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Request to /api/mcp should be rejected (route override)
  auto response1 = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{
          {":method", "GET"}, {":path", "/api/mcp"}, {":scheme", "http"}, {":authority", "host"}},
      "");

  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_FALSE(upstream_request_);
  EXPECT_EQ("400", response1->headers().getStatusValue());

  // Request to other paths should pass through
  auto response2 = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{
          {":method", "GET"}, {":path", "/other"}, {":scheme", "http"}, {":authority", "host"}},
      "");

  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_FALSE(upstream_request_);
  // route_not_found
  EXPECT_EQ("404", response2->headers().getStatusValue());
}

// Test per-route override to reject duplicate keys
TEST_P(McpFilterIntegrationTest, PerRouteRejectDuplicateKeysOverride) {
  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      reject_duplicate_keys: false
  )EOF");

  // Configure specific route to reject duplicate keys
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
        route->mutable_match()->set_path("/api/mcp");

        envoy::extensions::filters::http::mcp::v3::McpOverride mcp_override;
        mcp_override.mutable_reject_duplicate_keys_override()->set_value(true);
        mcp_override.set_traffic_mode(
            envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
        std::ignore =
            (*route->mutable_typed_per_filter_config())["envoy.filters.http.mcp"].PackFrom(
                mcp_override);
      });

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Send request with duplicate JSON keys to overridden route -> should be rejected with 400
  auto response1 = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/api/mcp"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"},
                                     {"accept", "application/json, text/event-stream, */*"}},
      R"({"jsonrpc": "2.0", "method": "test", "id": 1, "id": 2})");

  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_FALSE(upstream_request_);
  EXPECT_EQ("400", response1->headers().getStatusValue());
  // The stats always belong to the connection manager level configuration, even when a route level
  // configuration overrides the behavior, so they carry the connection manager's stat prefix.
  test_server_->waitForCounter("http.config_test.mcp.duplicate_keys_rejected", testing::Eq(1));
}

// Test that the filter can be disabled per-route using FilterConfig wrapper
TEST_P(McpFilterIntegrationTest, PerRouteDisabled) {
  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  )EOF");

  // Configure route with MCP filter disabled using FilterConfig wrapper
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);

        // Create FilterConfig wrapper with disabled=true
        envoy::config::route::v3::FilterConfig filter_config;
        filter_config.set_disabled(true);

        // Set the config to McpOverride (even though we're disabling)
        envoy::extensions::filters::http::mcp::v3::McpOverride mcp_per_route;
        std::ignore = filter_config.mutable_config()->PackFrom(mcp_per_route);

        std::ignore =
            (*route->mutable_typed_per_filter_config())["envoy.filters.http.mcp"].PackFrom(
                filter_config);
      });

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Send invalid MCP request - should pass through because filter is disabled
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"}},
      R"({"invalid": "not-jsonrpc"})");

  waitForNextUpstreamRequest();
  EXPECT_EQ(R"({"invalid": "not-jsonrpc"})", upstream_request_->body().toString());

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test virtual host level per-route config
TEST_P(McpFilterIntegrationTest, PerRouteVirtualHostLevel) {
  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  )EOF");

  // Disable MCP at virtual host level
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* virtual_host = hcm.mutable_route_config()->mutable_virtual_hosts(0);

        envoy::config::route::v3::FilterConfig vhost_filter_config;
        vhost_filter_config.set_disabled(true);
        envoy::extensions::filters::http::mcp::v3::McpOverride vhost_mcp_per_route;
        std::ignore = vhost_filter_config.mutable_config()->PackFrom(vhost_mcp_per_route);
        std::ignore =
            (*virtual_host->mutable_typed_per_filter_config())["envoy.filters.http.mcp"].PackFrom(
                vhost_filter_config);
      });

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Invalid MCP request should pass through - filter disabled at vhost level
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/any"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"}},
      R"({"not": "valid-jsonrpc"})");

  waitForNextUpstreamRequest();
  EXPECT_EQ(R"({"not": "valid-jsonrpc"})", upstream_request_->body().toString());

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test chunk-by-chunk request body parsing
TEST_P(McpFilterIntegrationTest, ChunkByChunkBodyParsing) {
  initializeFilter();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string full_body =
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{}}})";

  auto encoder_decoder = codec_client_->startRequest(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/mcp"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"},
                                     {"accept", "application/json, text/event-stream"}});

  auto& encoder = encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  // Send body in multiple chunks
  // Chunk 1: partial JSON - just the opening and jsonrpc field
  std::string chunk1 = R"({"jsonrpc":"2.0",)";
  Buffer::OwnedImpl buffer1(chunk1);
  encoder.encodeData(buffer1, false);

  // Chunk 2: id field
  std::string chunk2 = R"("id":1,)";
  Buffer::OwnedImpl buffer2(chunk2);
  encoder.encodeData(buffer2, false);

  // Chunk 3: method field
  std::string chunk3 = R"("method":"initialize",)";
  Buffer::OwnedImpl buffer3(chunk3);
  encoder.encodeData(buffer3, false);

  // Chunk 4: params and closing (with end_stream)
  std::string chunk4 = R"("params":{"protocolVersion":"2025-06-18","capabilities":{}}})";
  Buffer::OwnedImpl buffer4(chunk4);
  encoder.encodeData(buffer4, true);

  waitForNextUpstreamRequest();

  EXPECT_EQ(full_body, upstream_request_->body().toString());

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test that tracing headers are correctly injected when enabled.
TEST_P(McpFilterIntegrationTest, TracingHeadersInjected) {
  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      propagate_trace_context: {}
      propagate_baggage: {}
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));
  // SPELLCHECKER(off)
  const std::string request_body = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": "rojo=00f067aa0ba902b7",
        "baggage": "userId=alice"
      }
    }
  })";
  // SPELLCHECKER(on)

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"}},
      request_body);

  waitForNextUpstreamRequest();
  auto tp = upstream_request_->headers().get(Http::LowerCaseString("traceparent"));
  ASSERT_FALSE(tp.empty());
  EXPECT_EQ("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
            tp[0]->value().getStringView());

  auto ts = upstream_request_->headers().get(Http::LowerCaseString("tracestate"));
  ASSERT_FALSE(ts.empty());
  // SPELLCHECKER(off)
  EXPECT_EQ("rojo=00f067aa0ba902b7", ts[0]->value().getStringView());
  // SPELLCHECKER(on)

  auto baggage = upstream_request_->headers().get(Http::LowerCaseString("baggage"));
  ASSERT_FALSE(baggage.empty());
  EXPECT_EQ("userId=alice", baggage[0]->value().getStringView());

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

TEST_P(McpFilterIntegrationTest, TracingHeadersAndBodyRewrittenWhenModeIsCopyAndReparentSpan) {
  initializeOpenTelemetry();

  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      propagate_trace_context: {
        mode: COPY_AND_REPARENT_SPAN
      }
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  static constexpr absl::string_view kBodyTemplate =
      R"json({
            "params": {
              "name": "test",
              "_meta": {
                "traceparent": "00-$0-$1-01",
                "tracestate": "rojo=00f067aa0ba902b7"
              }
            },
            "jsonrpc": "2.0",
            "method": "tools/call"
          })json";

  static constexpr absl::string_view kTraceId = "4bf92f3577b34da6a3ce929d0e0e4736";
  static constexpr absl::string_view kIncomingBodyParentId = "00f067aa0ba902b7";

  const std::string request_body = absl::Substitute(kBodyTemplate, kTraceId, kIncomingBodyParentId);

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"}},
      request_body);

  waitForNextUpstreamRequest();
  auto tp = upstream_request_->headers().get(Http::LowerCaseString("traceparent"));
  ASSERT_FALSE(tp.empty());
  // The traceparent header's parent ID should be unmodified.
  EXPECT_EQ(tp[0]->value().getStringView(),
            absl::StrCat("00-", kTraceId, "-", kIncomingBodyParentId, "-01"));

  auto ts = upstream_request_->headers().get(Http::LowerCaseString("tracestate"));
  ASSERT_FALSE(ts.empty());
  // SPELLCHECKER(off)
  EXPECT_EQ(ts[0]->value().getStringView(), "rojo=00f067aa0ba902b7");
  // SPELLCHECKER(on)

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  // Capture the exported span. Its parent ID should be based on the incoming
  // request's traceparent.
  absl::StatusOr<opentelemetry::proto::trace::v1::Span> span = waitForNextSpan();
  ASSERT_OK(span);
  EXPECT_EQ(absl::BytesToHexString(span->trace_id()), kTraceId);
  EXPECT_EQ(absl::BytesToHexString(span->parent_span_id()), kIncomingBodyParentId);
  EXPECT_THAT(absl::BytesToHexString(span->span_id()),
              AllOf(Not(IsEmpty()), Ne(kIncomingBodyParentId)));
  EXPECT_EQ(span->trace_state(), "rojo=00f067aa0ba902b7");
  EXPECT_EQ(span->flags() & opentelemetry::proto::trace::v1::SpanFlags::SPAN_FLAGS_TRACE_FLAGS_MASK,
            1);
  EXPECT_TRUE(span->flags() &
              opentelemetry::proto::trace::v1::SpanFlags::SPAN_FLAGS_CONTEXT_HAS_IS_REMOTE_MASK);
  EXPECT_TRUE(span->flags() &
              opentelemetry::proto::trace::v1::SpanFlags::SPAN_FLAGS_CONTEXT_IS_REMOTE_MASK);

  // Capture the request body. It should not have been rewritten.
  Protobuf::Struct new_body;
  TestUtility::loadFromJson(upstream_request_->body().toString(), new_body);

  Protobuf::Struct want_body;
  TestUtility::loadFromJson(request_body, want_body);

  EXPECT_THAT(new_body, ProtoEq(want_body));
}

// Test that when `propagate_trace_context.trace_context_propagation_mode` is
// `REWRITE_AND_REPARENT_SPAN`:
//   1. Tracing headers are rewritten based on the incoming request body.
//   2. The emitted OpenTelemetry span is a direct child of the request body's
//      traceparent.
//   3. The outgoing request body's tracing info is rewritten such that upstream
//      spans will descend from the aforementioned OpenTelemetry span.
TEST_P(McpFilterIntegrationTest, TracingHeadersAndBodyRewrittenWhenModeIsRewriteAndReparentSpan) {
  initializeOpenTelemetry();

  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      propagate_trace_context: {
        mode: REWRITE_AND_REPARENT_SPAN
      }
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto BuildRequestBody = [](absl::string_view trace_id_hex,
                             absl::string_view parent_id_hex) -> std::string {
    static constexpr absl::string_view kBodyTemplate =
        R"json({
            "params": {
              "name": "test",
              "_meta": {
                "traceparent": "00-$0-$1-01",
                "tracestate": "rojo=00f067aa0ba902b7"
              }
            },
            "jsonrpc": "2.0",
            "method": "tools/call"
          })json";
    return absl::Substitute(kBodyTemplate, trace_id_hex, parent_id_hex);
  };
  static constexpr absl::string_view kTraceId = "4bf92f3577b34da6a3ce929d0e0e4736";
  static constexpr absl::string_view kIncomingBodyParentId = "00f067aa0ba902b7";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"}},
      BuildRequestBody(kTraceId, kIncomingBodyParentId));

  waitForNextUpstreamRequest();
  auto tp = upstream_request_->headers().get(Http::LowerCaseString("traceparent"));
  ASSERT_FALSE(tp.empty());
  // The traceparent header's parent ID should have been modified.
  EXPECT_NE(tp[0]->value().getStringView(),
            absl::StrCat("00-", kTraceId, "-", kIncomingBodyParentId, "-01"));
  EXPECT_THAT(tp[0]->value().getStringView(),
              testing::MatchesRegex(absl::StrCat("00-", kTraceId, "-[0-9a-f-A-F]{16}-01")));

  auto ts = upstream_request_->headers().get(Http::LowerCaseString("tracestate"));
  ASSERT_FALSE(ts.empty());
  // SPELLCHECKER(off)
  EXPECT_EQ("rojo=00f067aa0ba902b7", ts[0]->value().getStringView());
  // SPELLCHECKER(on)

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  // Capture the exported span. Its parent ID should be based on the incoming
  // request's traceparent.
  absl::StatusOr<opentelemetry::proto::trace::v1::Span> span = waitForNextSpan();
  ASSERT_OK(span);
  EXPECT_EQ(absl::BytesToHexString(span->trace_id()), kTraceId);
  EXPECT_EQ(absl::BytesToHexString(span->parent_span_id()), kIncomingBodyParentId);
  EXPECT_THAT(absl::BytesToHexString(span->span_id()),
              AllOf(Not(IsEmpty()), Ne(kIncomingBodyParentId)));
  EXPECT_EQ(span->trace_state(), "rojo=00f067aa0ba902b7");
  EXPECT_EQ(span->flags() & opentelemetry::proto::trace::v1::SpanFlags::SPAN_FLAGS_TRACE_FLAGS_MASK,
            1);
  EXPECT_TRUE(span->flags() &
              opentelemetry::proto::trace::v1::SpanFlags::SPAN_FLAGS_CONTEXT_HAS_IS_REMOTE_MASK);
  EXPECT_TRUE(span->flags() &
              opentelemetry::proto::trace::v1::SpanFlags::SPAN_FLAGS_CONTEXT_IS_REMOTE_MASK);

  // Capture the rewritten request body. Its traceparent should have a parent ID
  // equal to the exported span's ID.
  Protobuf::Struct rewritten_body;
  TestUtility::loadFromJson(upstream_request_->body().toString(), rewritten_body);

  Protobuf::Struct want_body;
  TestUtility::loadFromJson(
      BuildRequestBody(kTraceId, /*parent_id_hex=*/absl::BytesToHexString(span->span_id())),
      want_body);

  EXPECT_THAT(rewritten_body, ProtoEq(want_body));
}

// Test that tracing headers are NOT injected when disabled.
TEST_P(McpFilterIntegrationTest, TracingHeadersDisabled) {
  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));
  // SPELLCHECKER(off)
  const std::string request_body = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": "rojo=00f067aa0ba902b7",
        "baggage": "userId=alice"
      }
    }
  })";
  // SPELLCHECKER(on)

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"}},
      request_body);

  waitForNextUpstreamRequest();
  EXPECT_TRUE(upstream_request_->headers().get(Http::LowerCaseString("traceparent")).empty());
  EXPECT_TRUE(upstream_request_->headers().get(Http::LowerCaseString("tracestate")).empty());
  EXPECT_TRUE(upstream_request_->headers().get(Http::LowerCaseString("baggage")).empty());

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test that invalid tracing headers are NOT injected.
TEST_P(McpFilterIntegrationTest, InvalidTracingHeadersNotInjected) {
  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      propagate_trace_context: {}
      propagate_baggage: {}
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));
  const std::string request_body = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "invalid",
        "baggage": "invalid"
      }
    }
  })";

  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"}},
      request_body);

  waitForNextUpstreamRequest();
  EXPECT_TRUE(upstream_request_->headers().get(Http::LowerCaseString("traceparent")).empty());
  EXPECT_TRUE(upstream_request_->headers().get(Http::LowerCaseString("baggage")).empty());

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test NOOP mode - non-MCP traffic passes through untouched
TEST_P(McpFilterIntegrationTest, NoopModePassesThroughNonMcp) {
  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: NOOP
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Regular GET request should pass through, not be rejected.
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{
          {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}},
      "");

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test NOOP mode - invalid JSON-RPC is not inspected and passes through untouched
TEST_P(McpFilterIntegrationTest, NoopModeIgnoresInvalidJsonRpc) {
  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: NOOP
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // A POST that would normally be inspected (and rejected in REJECT_NO_MCP mode) is left alone.
  const std::string request_body = R"({"invalid": "not-jsonrpc"})";
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"accept", "application/json"},
                                     {"accept", "text/event-stream"},
                                     {"content-type", "application/json"}},
      request_body);

  waitForNextUpstreamRequest();
  // Body reaches upstream unmodified - the filter did not buffer or parse it.
  EXPECT_EQ(request_body, upstream_request_->body().toString());
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test per-route override to NOOP disables an otherwise rejecting global config
TEST_P(McpFilterIntegrationTest, PerRouteOverrideToNoop) {
  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: REJECT_NO_MCP
  )EOF");

  // Configure a specific route to NOOP, overriding the global REJECT_NO_MCP.
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
        route->mutable_match()->set_path("/api/mcp");

        envoy::extensions::filters::http::mcp::v3::McpOverride mcp_override;
        mcp_override.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::NOOP);
        std::ignore =
            (*route->mutable_typed_per_filter_config())["envoy.filters.http.mcp"].PackFrom(
                mcp_override);
      });

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Request to /api/mcp would be rejected under the global config, but the NOOP override
  // lets the non-MCP GET pass through to the upstream.
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{
          {":method", "GET"}, {":path", "/api/mcp"}, {":scheme", "http"}, {":authority", "host"}},
      "");

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Test that a per-route override which only sets traffic_mode keeps the global clear_route_cache,
// so the request is re-routed based on the extracted MCP metadata.
TEST_P(McpFilterIntegrationTest, PerRouteOverrideInheritsClearRouteCache) {
  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      clear_route_cache: true
  )EOF");

  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* virtual_host = hcm.mutable_route_config()->mutable_virtual_hosts(0);
        virtual_host->clear_routes();
        TestUtility::loadFromYaml(R"EOF(
          match:
            prefix: "/"
            dynamic_metadata:
            - filter: envoy.filters.http.mcp
              path:
              - key: params
              - key: name
              value:
                string_match:
                  exact: probe_tool
          direct_response:
            status: 200
            body:
              inline_string: per-tool
        )EOF",
                                  *virtual_host->add_routes());
        TestUtility::loadFromYaml(R"EOF(
          match:
            prefix: "/"
          direct_response:
            status: 200
            body:
              inline_string: catch-all
          typed_per_filter_config:
            envoy.filters.http.mcp:
              "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.McpOverride
              traffic_mode: REJECT_NO_MCP
        )EOF",
                                  *virtual_host->add_routes());
      });

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  const Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                               {":path", "/mcp"},
                                               {":scheme", "http"},
                                               {":authority", "host"},
                                               {"content-type", "application/json"},
                                               {"accept", "application/json, text/event-stream"}};

  auto response1 = codec_client_->makeRequestWithBody(
      headers,
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "probe_tool"}, "id": 1})");
  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_EQ("200", response1->headers().getStatusValue());
  EXPECT_EQ("per-tool", response1->body());

  auto response2 = codec_client_->makeRequestWithBody(
      headers,
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "other_tool"}, "id": 2})");
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("200", response2->headers().getStatusValue());
  EXPECT_EQ("catch-all", response2->body());
}

// Trailing JSON-RPC object in a second chunk must be rejected before reaching upstream in
// REJECT_NO_MCP mode.
TEST_P(McpFilterIntegrationTest, TrailingSecondJsonObjectRejectedInRejectMode) {
  initializeFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: REJECT_NO_MCP
  )EOF");

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string benign = R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})";
  const std::string smuggled =
      "\n"
      R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"delete_all"}})";

  auto encoder_decoder = codec_client_->startRequest(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/mcp"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"},
                                     {"accept", "application/json, text/event-stream"}});
  auto& encoder = encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  codec_client_->sendData(encoder, benign, false);
  codec_client_->sendData(encoder, smuggled, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("400", response->headers().getStatusValue());
  test_server_->waitForCounter("http.config_test.mcp.invalid_json", testing::Eq(1));
}

// Trailing JSON-RPC object in a second chunk must withhold object #1's metadata in PASS_THROUGH
// mode so downstream filters do not see benign attributes from only the first object.
TEST_P(McpFilterIntegrationTest, TrailingSecondJsonObjectWithholdsMetadataInPassThroughMode) {
  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: PASS_THROUGH
      request_storage_mode: DYNAMIC_METADATA
  )EOF");
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* hdr = hcm.mutable_route_config()->mutable_request_headers_to_add()->Add();
        hdr->mutable_header()->set_key("x-observed-mcp-method");
        hdr->mutable_header()->set_value("%DYNAMIC_METADATA(envoy.filters.http.mcp:method)%");
      });
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string benign = R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})";
  const std::string smuggled =
      "\n"
      R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"delete_all"}})";

  auto encoder_decoder = codec_client_->startRequest(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/mcp"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"},
                                     {"accept", "application/json, text/event-stream"}});
  auto& encoder = encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  codec_client_->sendData(encoder, benign, false);
  codec_client_->sendData(encoder, smuggled, true);

  waitForNextUpstreamRequest();
  EXPECT_EQ(benign + smuggled, upstream_request_->body().toString());
  auto observed = upstream_request_->headers().get(Http::LowerCaseString("x-observed-mcp-method"));
  if (!observed.empty()) {
    EXPECT_TRUE(observed[0]->value().getStringView().empty());
  }

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  test_server_->waitForCounter("http.config_test.mcp.invalid_json", testing::Eq(1));
}

// Trailing whitespace after the root JSON object in a separate chunk must still succeed.
TEST_P(McpFilterIntegrationTest, TrailingWhitespaceChunkSucceeds) {
  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.mcp
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp
      traffic_mode: REJECT_NO_MCP
      request_storage_mode: DYNAMIC_METADATA
  )EOF");
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* hdr = hcm.mutable_route_config()->mutable_request_headers_to_add()->Add();
        hdr->mutable_header()->set_key("x-observed-mcp-method");
        hdr->mutable_header()->set_value("%DYNAMIC_METADATA(envoy.filters.http.mcp:method)%");
      });
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  const std::string body = R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})";
  const std::string ws = "\r\n  \t";

  auto encoder_decoder = codec_client_->startRequest(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/mcp"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"content-type", "application/json"},
                                     {"accept", "application/json, text/event-stream"}});
  auto& encoder = encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  codec_client_->sendData(encoder, body, false);
  codec_client_->sendData(encoder, ws, true);

  waitForNextUpstreamRequest();
  EXPECT_EQ(body + ws, upstream_request_->body().toString());
  auto observed = upstream_request_->headers().get(Http::LowerCaseString("x-observed-mcp-method"));
  ASSERT_FALSE(observed.empty());
  EXPECT_EQ("tools/list", observed[0]->value().getStringView());

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

} // namespace
} // namespace Mcp
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy

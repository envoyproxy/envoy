#include "source/common/network/address_impl.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/extensions/access_loggers/dynamic_modules/access_log.h"
#include "source/extensions/dynamic_modules/abi/abi.h"

#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/tracing/mocks.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/mocks/upstream/host.h"
#include "test/test_common/utility.h"

namespace Envoy {
namespace Extensions {
namespace AccessLoggers {
namespace DynamicModules {
namespace {

class MockStreamIdProvider : public StreamInfo::StreamIdProvider {
public:
  MOCK_METHOD(std::optional<absl::string_view>, toStringView, (), (const));
  MOCK_METHOD(std::optional<uint64_t>, toInteger, (), (const));
};

class DynamicModuleAccessLogAbiTest : public testing::Test {
public:
  void SetUp() override {
    stream_info_.response_code_ = 200;
    stream_info_.protocol_ = Http::Protocol::Http11;
  }

  void* createThreadLocalLogger(const Formatter::Context& context,
                                const StreamInfo::StreamInfo& stream_info) {
    logger_ = std::make_unique<ThreadLocalLogger>(nullptr, nullptr, 1);
    logger_->log_context_ = &context;
    logger_->stream_info_ = &stream_info;
    return static_cast<void*>(logger_.get());
  }

  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
  std::unique_ptr<ThreadLocalLogger> logger_;
  Http::TestRequestHeaderMapImpl request_headers_{{"x-request-id", "req-123"},
                                                  {"host", "example.com"}};
  Http::TestResponseHeaderMapImpl response_headers_{
      {"content-type", "application/json"}, {"x-custom", "value1"}, {"x-custom", "value2"}};
  Http::TestResponseTrailerMapImpl response_trailers_{{"x-trailer", "trailer-value"}};
};

// =============================================================================
// Header Access Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, HeadersSizeRequestHeaders) {
  Formatter::Context log_context(&request_headers_, &response_headers_, &response_trailers_);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(2, envoy_dynamic_module_callback_access_logger_get_headers_size(
                   env_ptr, envoy_dynamic_module_type_http_header_type_RequestHeader));
}

TEST_F(DynamicModuleAccessLogAbiTest, HeadersSizeResponseHeaders) {
  Formatter::Context log_context(&request_headers_, &response_headers_, &response_trailers_);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  // 3 headers: content-type, x-custom, x-custom.
  EXPECT_EQ(3, envoy_dynamic_module_callback_access_logger_get_headers_size(
                   env_ptr, envoy_dynamic_module_type_http_header_type_ResponseHeader));
}

TEST_F(DynamicModuleAccessLogAbiTest, HeadersSizeRequestTrailers) {
  Http::TestRequestTrailerMapImpl request_trailers{{"x-trailer", "trailer-value"}};
  Formatter::Context log_context(&request_headers_, &response_headers_, &response_trailers_);
  log_context.setRequestTrailers(request_trailers);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(1, envoy_dynamic_module_callback_access_logger_get_headers_size(
                   env_ptr, envoy_dynamic_module_type_http_header_type_RequestTrailer));
}

TEST_F(DynamicModuleAccessLogAbiTest, HeadersSizeResponseTrailers) {
  Formatter::Context log_context(&request_headers_, &response_headers_, &response_trailers_);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(1, envoy_dynamic_module_callback_access_logger_get_headers_size(
                   env_ptr, envoy_dynamic_module_type_http_header_type_ResponseTrailer));
}

TEST_F(DynamicModuleAccessLogAbiTest, HeadersSizeNullHeaders) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_headers_size(
                   env_ptr, envoy_dynamic_module_type_http_header_type_RequestHeader));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetHeaders) {
  Formatter::Context log_context(&request_headers_, &response_headers_, &response_trailers_);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  std::vector<envoy_dynamic_module_type_envoy_http_header> headers(2);
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_headers(
      env_ptr, envoy_dynamic_module_type_http_header_type_RequestHeader, headers.data()));

  // Order isn't guaranteed by map iteration, but for small maps typically consistent.
  // We just verify the contents exist.
  std::vector<std::pair<std::string, std::string>> result;
  result.reserve(headers.size());
  for (const auto& h : headers) {
    result.push_back(
        {std::string(h.key_ptr, h.key_length), std::string(h.value_ptr, h.value_length)});
  }
  EXPECT_THAT(result, testing::UnorderedElementsAre(testing::Pair("x-request-id", "req-123"),
                                                    testing::Pair(":authority", "example.com")));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetHeadersNull) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_headers(
      env_ptr, envoy_dynamic_module_type_http_header_type_RequestHeader, nullptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetHeaderValueFound) {
  Formatter::Context log_context(&request_headers_, &response_headers_, &response_trailers_);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer key = {"x-request-id", 12};
  envoy_dynamic_module_type_envoy_buffer result;
  size_t count = 0;

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_header_value(
      env_ptr, envoy_dynamic_module_type_http_header_type_RequestHeader, key, &result, 0, &count));
  EXPECT_EQ("req-123", std::string(result.ptr, result.length));
  EXPECT_EQ(1, count);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetHeaderValueMultiValue) {
  Formatter::Context log_context(&request_headers_, &response_headers_, &response_trailers_);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer key = {"x-custom", 8};
  envoy_dynamic_module_type_envoy_buffer result;
  size_t count = 0;

  // Get first value.
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_header_value(
      env_ptr, envoy_dynamic_module_type_http_header_type_ResponseHeader, key, &result, 0, &count));
  EXPECT_EQ("value1", std::string(result.ptr, result.length));
  EXPECT_EQ(2, count);

  // Get second value.
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_header_value(
      env_ptr, envoy_dynamic_module_type_http_header_type_ResponseHeader, key, &result, 1, &count));
  EXPECT_EQ("value2", std::string(result.ptr, result.length));
  EXPECT_EQ(2, count);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetHeaderValueNullCount) {
  Formatter::Context log_context(&request_headers_, &response_headers_, &response_trailers_);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer key = {"x-request-id", 12};
  envoy_dynamic_module_type_envoy_buffer result;

  // Passing nullptr for total_count_out should still work.
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_header_value(
      env_ptr, envoy_dynamic_module_type_http_header_type_RequestHeader, key, &result, 0, nullptr));
  EXPECT_EQ("req-123", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetHeaderValueNullCountMissing) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer key = {"x-request-id", 12};
  envoy_dynamic_module_type_envoy_buffer result;

  // Passing nullptr for total_count_out with null headers should still work.
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_header_value(
      env_ptr, envoy_dynamic_module_type_http_header_type_RequestHeader, key, &result, 0, nullptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetHeaderValueNotFound) {
  Formatter::Context log_context(&request_headers_, &response_headers_, &response_trailers_);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer key = {"nonexistent", 11};
  envoy_dynamic_module_type_envoy_buffer result;
  size_t count = 0;

  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_header_value(
      env_ptr, envoy_dynamic_module_type_http_header_type_RequestHeader, key, &result, 0, &count));
  EXPECT_EQ(0, count);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetHeaderValueIndexOutOfBounds) {
  Formatter::Context log_context(&request_headers_, &response_headers_, &response_trailers_);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer key = {"x-request-id", 12};
  envoy_dynamic_module_type_envoy_buffer result;
  size_t count = 0;

  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_header_value(
      env_ptr, envoy_dynamic_module_type_http_header_type_RequestHeader, key, &result, 1, &count));
  EXPECT_EQ(1, count);
}

// =============================================================================
// Stream Info Basic Tests
// =============================================================================

// Tests for deprecated wrapper functions that delegate to generic attribute accessors.

TEST_F(DynamicModuleAccessLogAbiTest, GetResponseCode) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(envoy_dynamic_module_callback_access_logger_get_response_code(env_ptr), 200);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetResponseCodeNotSet) {
  stream_info_.response_code_ = std::nullopt;
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(envoy_dynamic_module_callback_access_logger_get_response_code(env_ptr), 0);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetResponseCodeDetails) {
  stream_info_.response_code_details_ = "details";
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_response_code_details(env_ptr, &result));
  EXPECT_EQ("details", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetResponseCodeDetailsNotSet) {
  stream_info_.response_code_details_ = std::nullopt;
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_response_code_details(env_ptr, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetProtocol) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer protocol;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_protocol(env_ptr, &protocol));
  EXPECT_EQ("HTTP/1.1", std::string(protocol.ptr, protocol.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetProtocolHttp2) {
  stream_info_.protocol_ = Http::Protocol::Http2;
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer protocol;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_protocol(env_ptr, &protocol));
  EXPECT_EQ("HTTP/2", std::string(protocol.ptr, protocol.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetProtocolNotSet) {
  stream_info_.protocol_ = std::nullopt;
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer protocol;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_protocol(env_ptr, &protocol));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetResponseFlags) {
  stream_info_.setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamConnectionFailure);
  stream_info_.setResponseFlag(StreamInfo::CoreResponseFlag::NoRouteFound);
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_has_response_flag(
      env_ptr, envoy_dynamic_module_type_response_flag_UpstreamConnectionFailure));
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_has_response_flag(
      env_ptr, envoy_dynamic_module_type_response_flag_NoRouteFound));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_has_response_flag(
      env_ptr, envoy_dynamic_module_type_response_flag_RateLimited));

  uint64_t flags = envoy_dynamic_module_callback_access_logger_get_response_flags(env_ptr);
  EXPECT_EQ(stream_info_.legacyResponseFlags(), flags);
}

TEST_F(DynamicModuleAccessLogAbiTest, IsHealthCheck) {
  ON_CALL(stream_info_, healthCheck()).WillByDefault(testing::Return(true));
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_is_health_check(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, IsNotHealthCheck) {
  ON_CALL(stream_info_, healthCheck()).WillByDefault(testing::Return(false));
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_is_health_check(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetRouteName) {
  auto route = std::make_shared<NiceMock<Router::MockRoute>>();
  route->route_name_ = "test_route";
  stream_info_.route_ = route;
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_route_name(env_ptr, &result));
  EXPECT_EQ("test_route", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetRouteNameEmpty) {
  auto route = std::make_shared<NiceMock<Router::MockRoute>>();
  route->route_name_.clear();
  stream_info_.route_ = route;
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_route_name(env_ptr, &result));
  EXPECT_EQ(0, result.length);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetVirtualClusterName) {
  stream_info_.virtual_cluster_name_ = "test_vcluster";
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_virtual_cluster_name(env_ptr, &result));
  EXPECT_EQ("test_vcluster", std::string(result.ptr, result.length));
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsVirtualClusterName, &result));
  EXPECT_EQ("test_vcluster", std::string(result.ptr, result.length));

  uint64_t number_result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsVirtualClusterName, &number_result));
  bool bool_result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_bool(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsVirtualClusterName, &bool_result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetVirtualClusterNameEmpty) {
  stream_info_.virtual_cluster_name_ = "";
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_virtual_cluster_name(env_ptr, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsVirtualClusterName, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetVirtualClusterNameNotSet) {
  stream_info_.virtual_cluster_name_ = std::nullopt;
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_virtual_cluster_name(env_ptr, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsVirtualClusterName, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttemptCount) {
  stream_info_.attempt_count_ = 3;
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(envoy_dynamic_module_callback_access_logger_get_attempt_count(env_ptr), 3);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttemptCountNotSet) {
  stream_info_.attempt_count_ = std::nullopt;
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(envoy_dynamic_module_callback_access_logger_get_attempt_count(env_ptr), 0);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetConnectionTerminationDetails) {
  stream_info_.connection_termination_details_ = "connection_timeout";
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_connection_termination_details(
      env_ptr, &result));
  EXPECT_EQ("connection_timeout", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetConnectionTerminationDetailsEmpty) {
  stream_info_.connection_termination_details_ = "";
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_connection_termination_details(
      env_ptr, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetConnectionTerminationDetailsNotSet) {
  stream_info_.connection_termination_details_ = std::nullopt;
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_connection_termination_details(
      env_ptr, &result));
}

// =============================================================================
// Timing and Bytes Info Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetTimingInfo) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_timing_info timing;
  envoy_dynamic_module_callback_access_logger_get_timing_info(env_ptr, &timing);

  // At minimum, start time should be set.
  EXPECT_GE(timing.start_time_unix_ns, 0);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetTimingInfoNoDownstreamOrUpstream) {
  // Force downstream timing to null (const overload).
  ON_CALL(Const(stream_info_), downstreamTiming())
      .WillByDefault(testing::Return(OptRef<const StreamInfo::DownstreamTiming>()));
  // Force upstream info to null.
  ON_CALL(stream_info_, upstreamInfo())
      .WillByDefault(testing::Return(std::shared_ptr<StreamInfo::UpstreamInfo>()));
  ON_CALL(Const(stream_info_), upstreamInfo())
      .WillByDefault(testing::Return(OptRef<const StreamInfo::UpstreamInfo>()));

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_timing_info_v2 timing;
  envoy_dynamic_module_callback_access_logger_get_timing_info_v2(env_ptr, &timing);

  EXPECT_EQ(-1, timing.first_downstream_tx_byte_sent_ns);
  EXPECT_EQ(-1, timing.last_downstream_tx_byte_sent_ns);
  EXPECT_EQ(-1, timing.last_downstream_header_rx_byte_received_ns);
  EXPECT_EQ(-1, timing.last_downstream_rx_byte_received_ns);
  EXPECT_EQ(-1, timing.first_upstream_tx_byte_sent_ns);
  EXPECT_EQ(-1, timing.last_upstream_tx_byte_sent_ns);
  EXPECT_EQ(-1, timing.first_upstream_rx_byte_received_ns);
  EXPECT_EQ(-1, timing.last_upstream_rx_byte_received_ns);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetTimingInfoWithValues) {
  // Set start and completion times.
  stream_info_.start_time_monotonic_ = MonotonicTime(std::chrono::seconds(1));
  stream_info_.start_time_ = SystemTime(std::chrono::seconds(10));
  stream_info_.end_time_ = std::chrono::nanoseconds(5'000'000); // 5 ms

  // Downstream timing.
  stream_info_.downstream_timing_.first_downstream_tx_byte_sent_ =
      stream_info_.start_time_monotonic_ + std::chrono::milliseconds(2);
  stream_info_.downstream_timing_.last_downstream_tx_byte_sent_ =
      stream_info_.start_time_monotonic_ + std::chrono::milliseconds(3);
  stream_info_.downstream_timing_.last_downstream_header_rx_byte_received_ =
      stream_info_.start_time_monotonic_;
  stream_info_.downstream_timing_.last_downstream_rx_byte_received_ =
      stream_info_.start_time_monotonic_ + std::chrono::milliseconds(1);

  // Upstream timing.
  auto* upstream =
      dynamic_cast<NiceMock<StreamInfo::MockUpstreamInfo>*>(stream_info_.upstream_info_.get());
  ASSERT_NE(upstream, nullptr);
  upstream->upstream_timing_.first_upstream_tx_byte_sent_ =
      stream_info_.start_time_monotonic_ + std::chrono::milliseconds(4);
  upstream->upstream_timing_.last_upstream_tx_byte_sent_ =
      stream_info_.start_time_monotonic_ + std::chrono::milliseconds(5);
  upstream->upstream_timing_.first_upstream_rx_byte_received_ =
      stream_info_.start_time_monotonic_ + std::chrono::milliseconds(6);
  upstream->upstream_timing_.last_upstream_rx_byte_received_ =
      stream_info_.start_time_monotonic_ + std::chrono::milliseconds(7);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_timing_info_v2 timing;
  envoy_dynamic_module_callback_access_logger_get_timing_info_v2(env_ptr, &timing);

  EXPECT_EQ(5'000'000, timing.request_complete_duration_ns); // 5 ms
  EXPECT_EQ(2'000'000, timing.first_downstream_tx_byte_sent_ns);
  EXPECT_EQ(3'000'000, timing.last_downstream_tx_byte_sent_ns);
  EXPECT_EQ(0, timing.last_downstream_header_rx_byte_received_ns);
  EXPECT_EQ(1'000'000, timing.last_downstream_rx_byte_received_ns);
  EXPECT_EQ(4'000'000, timing.first_upstream_tx_byte_sent_ns);
  EXPECT_EQ(5'000'000, timing.last_upstream_tx_byte_sent_ns);
  EXPECT_EQ(6'000'000, timing.first_upstream_rx_byte_received_ns);
  EXPECT_EQ(7'000'000, timing.last_upstream_rx_byte_received_ns);

  envoy_dynamic_module_type_timing_info original_timing;
  envoy_dynamic_module_callback_access_logger_get_timing_info(env_ptr, &original_timing);
  EXPECT_EQ(8 * sizeof(int64_t), sizeof(original_timing));
  EXPECT_EQ(10'000'000'000, original_timing.start_time_unix_ns);
  EXPECT_EQ(5'000'000, original_timing.request_complete_duration_ns);
  EXPECT_EQ(4'000'000, original_timing.first_upstream_tx_byte_sent_ns);
  EXPECT_EQ(5'000'000, original_timing.last_upstream_tx_byte_sent_ns);
  EXPECT_EQ(6'000'000, original_timing.first_upstream_rx_byte_received_ns);
  EXPECT_EQ(7'000'000, original_timing.last_upstream_rx_byte_received_ns);
  EXPECT_EQ(2'000'000, original_timing.first_downstream_tx_byte_sent_ns);
  EXPECT_EQ(3'000'000, original_timing.last_downstream_tx_byte_sent_ns);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetBytesInfo) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_bytes_info bytes;
  envoy_dynamic_module_callback_access_logger_get_bytes_info(env_ptr, &bytes);

  // These should be zeroes for our mock.
  EXPECT_EQ(0, bytes.bytes_received);
  EXPECT_EQ(0, bytes.bytes_sent);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetBytesInfoWithUpstreamBytesMeter) {
  auto meter = std::make_shared<StreamInfo::BytesMeter>();
  meter->addWireBytesReceived(123);
  meter->addWireBytesSent(456);
  stream_info_.setUpstreamBytesMeter(meter);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_bytes_info bytes;
  envoy_dynamic_module_callback_access_logger_get_bytes_info(env_ptr, &bytes);

  EXPECT_EQ(123, bytes.wire_bytes_received);
  EXPECT_EQ(456, bytes.wire_bytes_sent);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDownstreamWireBytesWithoutMeter) {
  auto upstream = std::make_shared<StreamInfo::BytesMeter>();
  upstream->addWireBytesReceived(123);
  upstream->addWireBytesSent(456);
  stream_info_.setUpstreamBytesMeter(upstream);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_downstream_wire_bytes bytes{123, 456};
  envoy_dynamic_module_callback_access_logger_get_downstream_wire_bytes(env_ptr, &bytes);

  EXPECT_EQ(0, bytes.bytes_received);
  EXPECT_EQ(0, bytes.bytes_sent);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDownstreamWireBytesWithoutUpstream) {
  auto meter = std::make_shared<StreamInfo::BytesMeter>();
  meter->addWireBytesReceived(129);
  meter->addWireBytesSent(476);
  stream_info_.setDownstreamBytesMeter(meter);
  stream_info_.setUpstreamBytesMeter(nullptr);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_downstream_wire_bytes bytes;
  envoy_dynamic_module_callback_access_logger_get_downstream_wire_bytes(env_ptr, &bytes);

  EXPECT_EQ(129, bytes.bytes_received);
  EXPECT_EQ(476, bytes.bytes_sent);

  envoy_dynamic_module_type_bytes_info upstream_bytes;
  envoy_dynamic_module_callback_access_logger_get_bytes_info(env_ptr, &upstream_bytes);
  EXPECT_EQ(0, upstream_bytes.wire_bytes_received);
  EXPECT_EQ(0, upstream_bytes.wire_bytes_sent);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDownstreamWireBytesIndependentOfUpstreamAndBodyBytes) {
  stream_info_.bytes_received_ = 11;
  stream_info_.bytes_sent_ = 22;
  auto downstream = std::make_shared<StreamInfo::BytesMeter>();
  downstream->addWireBytesReceived(123);
  downstream->addWireBytesSent(456);
  stream_info_.setDownstreamBytesMeter(downstream);
  auto upstream = std::make_shared<StreamInfo::BytesMeter>();
  upstream->addWireBytesReceived(789);
  upstream->addWireBytesSent(1024);
  stream_info_.setUpstreamBytesMeter(upstream);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_downstream_wire_bytes bytes;
  envoy_dynamic_module_callback_access_logger_get_downstream_wire_bytes(env_ptr, &bytes);
  EXPECT_EQ(123, bytes.bytes_received);
  EXPECT_EQ(456, bytes.bytes_sent);

  envoy_dynamic_module_type_bytes_info existing_bytes;
  envoy_dynamic_module_callback_access_logger_get_bytes_info(env_ptr, &existing_bytes);
  EXPECT_EQ(11, existing_bytes.bytes_received);
  EXPECT_EQ(22, existing_bytes.bytes_sent);
  EXPECT_EQ(789, existing_bytes.wire_bytes_received);
  EXPECT_EQ(1024, existing_bytes.wire_bytes_sent);

  downstream->addWireBytesReceived(10);
  downstream->addWireBytesSent(20);
  envoy_dynamic_module_callback_access_logger_get_downstream_wire_bytes(env_ptr, &bytes);
  EXPECT_EQ(133, bytes.bytes_received);
  EXPECT_EQ(476, bytes.bytes_sent);
}

// =============================================================================
// Upstream Info and Transport Failure Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamCluster) {
  auto cluster_info = std::make_shared<NiceMock<Upstream::MockClusterInfo>>();
  ON_CALL(*cluster_info, name()).WillByDefault(testing::ReturnRefOfCopy(std::string("cluster-a")));
  stream_info_.setUpstreamClusterInfo(cluster_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_upstream_cluster(env_ptr, &result));
  EXPECT_EQ("cluster-a", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamClusterMissing) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_upstream_cluster(env_ptr, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamHost) {
  auto upstream_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  ON_CALL(*upstream_host, hostname())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("host-a")));
  stream_info_.upstream_info_->setUpstreamHost(upstream_host);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_upstream_host(env_ptr, &result));
  EXPECT_EQ("host-a", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamHostMissing) {
  stream_info_.upstream_info_->setUpstreamHost(Upstream::HostDescriptionConstSharedPtr{});

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_upstream_host(env_ptr, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamTransportFailureReason) {
  stream_info_.upstream_info_->setUpstreamTransportFailureReason("refused");

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_upstream_transport_failure_reason(
      env_ptr, &result));
  EXPECT_EQ("refused", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamTransportFailureReasonMissing) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_upstream_transport_failure_reason(
      env_ptr, &result));
}

// =============================================================================
// Connection / TLS Info Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetConnectionId) {
  stream_info_.downstream_connection_info_provider_->setConnectionID(98765);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(98765, envoy_dynamic_module_callback_access_logger_get_connection_id(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetConnectionIdMissing) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_connection_id(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamTlsFields) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, peerCertificatePresented()).WillByDefault(testing::Return(true));
  ON_CALL(*ssl_info, tlsVersion()).WillByDefault(testing::ReturnRefOfCopy(std::string("TLSv1.2")));
  ON_CALL(*ssl_info, subjectPeerCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("CN=subj")));
  ON_CALL(*ssl_info, sha256PeerCertificateDigest())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("digest123")));

  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  stream_info_.downstream_connection_info_provider_->setRequestedServerName("example.test");

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer buf;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_requested_server_name(env_ptr, &buf));
  EXPECT_EQ("example.test", std::string(buf.ptr, buf.length));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_tls_version(env_ptr, &buf));
  EXPECT_EQ("TLSv1.2", std::string(buf.ptr, buf.length));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_subject(env_ptr, &buf));
  EXPECT_EQ("CN=subj", std::string(buf.ptr, buf.length));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_digest(env_ptr, &buf));
  EXPECT_EQ("digest123", std::string(buf.ptr, buf.length));

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_is_mtls(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamTlsMissing) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer buf;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_requested_server_name(env_ptr, &buf));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_tls_version(env_ptr, &buf));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_subject(env_ptr, &buf));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_digest(env_ptr, &buf));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_is_mtls(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetConnectionInfo) {
  stream_info_.downstream_connection_info_provider_->setConnectionID(12345);
  stream_info_.downstream_connection_info_provider_->setRequestedServerName("example.com");

  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, peerCertificatePresented()).WillByDefault(testing::Return(true));
  ON_CALL(*ssl_info, tlsVersion()).WillByDefault(testing::ReturnRefOfCopy(std::string("TLSv1.3")));
  ON_CALL(*ssl_info, subjectPeerCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("CN=client")));
  ON_CALL(*ssl_info, sha256PeerCertificateDigest())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("digest")));

  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(12345, envoy_dynamic_module_callback_access_logger_get_connection_id(env_ptr));

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_requested_server_name(env_ptr, &result));
  EXPECT_EQ("example.com", std::string(result.ptr, result.length));

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_is_mtls(env_ptr));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_tls_version(env_ptr, &result));
  EXPECT_EQ("TLSv1.3", std::string(result.ptr, result.length));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_subject(env_ptr, &result));
  EXPECT_EQ("CN=client", std::string(result.ptr, result.length));

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_digest(env_ptr,
                                                                                          &result));
  EXPECT_EQ("digest", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamTlsEmptySubjectAndDigest) {
  stream_info_.downstream_connection_info_provider_->setRequestedServerName("");

  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, peerCertificatePresented()).WillByDefault(testing::Return(true));
  ON_CALL(*ssl_info, tlsVersion()).WillByDefault(testing::ReturnRefOfCopy(std::string("TLSv1.3")));
  ON_CALL(*ssl_info, subjectPeerCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("")));
  ON_CALL(*ssl_info, sha256PeerCertificateDigest())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("")));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_requested_server_name(env_ptr, &result));
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_tls_version(env_ptr, &result));
  EXPECT_EQ("TLSv1.3", std::string(result.ptr, result.length));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_subject(env_ptr, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_digest(
      env_ptr, &result));
}

// =============================================================================
// Request ID Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetRequestIdMissingProvider) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_request_id(env_ptr, &result));
}

// =============================================================================
// Filter State Tests
// =============================================================================

// A filter state object with a string field "ip" and an integer field "port". With field support
// disabled it still returns values, so a reader that skips hasFieldSupport() fails the tests.
class FieldObject : public StreamInfo::FilterState::Object {
public:
  FieldObject(std::string ip, bool field_support = true)
      : ip_(std::move(ip)), field_support_(field_support) {}
  bool hasFieldSupport() const override { return field_support_; }
  FieldType getField(absl::string_view name) const override {
    if (name == "ip") {
      return ip_;
    }
    if (name == "port") {
      return int64_t{8443};
    }
    return absl::monostate{};
  }

private:
  const std::string ip_;
  const bool field_support_;
};

// Key and field buffers are prefixes of longer strings, so a read that ignores the length finds
// a different name.
constexpr absl::string_view KeyStorage = "connection.state.extra";
constexpr envoy_dynamic_module_type_module_buffer Key{KeyStorage.data(), 16};
constexpr absl::string_view IpStorage = "ipv6";
constexpr envoy_dynamic_module_type_module_buffer IpField{IpStorage.data(), 2};
constexpr absl::string_view PortStorage = "ports";
constexpr envoy_dynamic_module_type_module_buffer PortField{PortStorage.data(), 4};

TEST_F(DynamicModuleAccessLogAbiTest, ReadsSelectedUpstreamConnectionStateAtLogTime) {
  Formatter::Context log_context(&request_headers_, &response_headers_, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);
  const std::string key_name(Key.ptr, Key.length);
  envoy_dynamic_module_type_envoy_buffer result{"stale", 5};
  auto read = [&] {
    return envoy_dynamic_module_callback_access_logger_get_filter_state_field_string(
        env_ptr, envoy_dynamic_module_type_filter_state_source_Upstream, Key, IpField, &result);
  };
  stream_info_.upstream_info_.reset();
  EXPECT_FALSE(read());
  EXPECT_EQ(nullptr, result.ptr);
  EXPECT_EQ(0, result.length);
  stream_info_.upstream_info_ = std::make_shared<StreamInfo::UpstreamInfoImpl>();
  EXPECT_FALSE(read());
  auto first_connection =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::Connection);
  stream_info_.upstream_info_->setUpstreamFilterState(first_connection);
  EXPECT_FALSE(read());

  auto object = std::make_shared<FieldObject>("192.0.2.1");
  first_connection->setData(key_name, object, StreamInfo::FilterState::Connection);
  // The full-length names select nothing.
  first_connection->setData(KeyStorage, std::make_shared<FieldObject>("203.0.113.1"),
                            StreamInfo::FilterState::Connection);
  EXPECT_TRUE(read());
  EXPECT_EQ("192.0.2.1", absl::string_view(result.ptr, result.length));
  // This is a borrowed field, not an allocated serialization.
  EXPECT_EQ(absl::get<absl::string_view>(object->getField("ip")).data(), result.ptr);
  EXPECT_TRUE(read()); // A subsequent periodic/final callback sees the same connection state.

  auto second_connection =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::Connection);
  stream_info_.upstream_info_->setUpstreamFilterState(second_connection);
  EXPECT_FALSE(read()); // An upstream retry cannot pick up the previous connection's state.
  EXPECT_EQ(nullptr, result.ptr);
  second_connection->setData(key_name, std::make_shared<FieldObject>("2001:db8::1"),
                             StreamInfo::FilterState::Connection);
  EXPECT_TRUE(read());
  EXPECT_EQ("2001:db8::1", absl::string_view(result.ptr, result.length));
  // The request keeps the selected connection's state alive for its final log.
  second_connection.reset();
  EXPECT_TRUE(read());

  // The integer getter reads the same selected connection's state.
  int64_t port = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_filter_state_field_int(
      env_ptr, envoy_dynamic_module_type_filter_state_source_Upstream, Key, PortField, &port));
  EXPECT_EQ(8443, port);
  // The stream's own filter state has no such object, so the upstream source is what was read.
  port = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_filter_state_field_int(
      env_ptr, envoy_dynamic_module_type_filter_state_source_Stream, Key, PortField, &port));
  EXPECT_EQ(0, port);

  // The stream's own filter state is a different source.
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_filter_state_field_string(
      env_ptr, envoy_dynamic_module_type_filter_state_source_Stream, Key, IpField, &result));
  EXPECT_EQ(nullptr, result.ptr);
}

TEST_F(DynamicModuleAccessLogAbiTest, ReadsStreamFilterStateFields) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);
  stream_info_.filterState()->setData(std::string(Key.ptr, Key.length),
                                      std::make_shared<FieldObject>("192.0.2.9"),
                                      StreamInfo::FilterState::FilterChain);
  envoy_dynamic_module_type_envoy_buffer result{"stale", 5};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_filter_state_field_string(
      env_ptr, envoy_dynamic_module_type_filter_state_source_Stream, Key, IpField, &result));
  EXPECT_EQ("192.0.2.9", absl::string_view(result.ptr, result.length));
  int64_t number = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_filter_state_field_int(
      env_ptr, envoy_dynamic_module_type_filter_state_source_Stream, Key, PortField, &number));
  EXPECT_EQ(8443, number);
}

TEST_F(DynamicModuleAccessLogAbiTest, FilterStateFieldFalseCases) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);
  auto state = std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::Connection);
  stream_info_.upstream_info_ = std::make_shared<StreamInfo::UpstreamInfoImpl>();
  stream_info_.upstream_info_->setUpstreamFilterState(state);
  const auto upstream = envoy_dynamic_module_type_filter_state_source_Upstream;
  envoy_dynamic_module_type_envoy_buffer result{"stale", 5};
  int64_t number = 7;
  auto expect_absent = [&](envoy_dynamic_module_type_module_buffer field) {
    result = {"stale", 5};
    EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_filter_state_field_string(
        env_ptr, upstream, Key, field, &result));
    EXPECT_EQ(nullptr, result.ptr);
    EXPECT_EQ(0, result.length);
    EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_filter_state_field_int(
        env_ptr, upstream, Key, field, &number));
    EXPECT_EQ(7, number);
  };

  // No object under the key.
  expect_absent(IpField);
  // An object without field support, even though its getField() returns values.
  state->setData(std::string(Key.ptr, Key.length),
                 std::make_shared<FieldObject>("192.0.2.1", false),
                 StreamInfo::FilterState::Connection);
  expect_absent(IpField);
  expect_absent(PortField);
  // A field the object does not have.
  state->setData(std::string(Key.ptr, Key.length), std::make_shared<FieldObject>("192.0.2.1"),
                 StreamInfo::FilterState::Connection);
  expect_absent({"missing", 7});
  // A field of the other type.
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_filter_state_field_string(
      env_ptr, upstream, Key, PortField, &result));
  EXPECT_EQ(nullptr, result.ptr);
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_filter_state_field_int(
      env_ptr, upstream, Key, IpField, &number));
  EXPECT_EQ(7, number);

  // A source this Envoy does not know, such as one a newer ABI defines, reads nothing from either
  // filter state even though both hold the object.
  stream_info_.filterState()->setData(std::string(Key.ptr, Key.length),
                                      std::make_shared<FieldObject>("192.0.2.2"),
                                      StreamInfo::FilterState::FilterChain);
  for (const auto unknown : {static_cast<envoy_dynamic_module_type_filter_state_source>(2),
                             envoy_dynamic_module_type_filter_state_source_Sentinel}) {
    result = {"stale", 5};
    EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_filter_state_field_string(
        env_ptr, unknown, Key, IpField, &result));
    EXPECT_EQ(nullptr, result.ptr);
    EXPECT_EQ(0, result.length);
    EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_filter_state_field_int(
        env_ptr, unknown, Key, PortField, &number));
    EXPECT_EQ(7, number);
  }
}

TEST_F(DynamicModuleAccessLogAbiTest, GetFilterState) {
  stream_info_.filterState()->setData("bytes", std::make_shared<Router::StringAccessorImpl>("v1"),
                                      StreamInfo::FilterState::FilterChain);
  stream_info_.filterState()->setData("object", std::make_shared<FieldObject>("192.0.2.9"),
                                      StreamInfo::FilterState::FilterChain);
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  // The key is a prefix of a longer string, so a read that ignores its length finds no value.
  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_filter_state(
      env_ptr, {"bytes.extra", 5}, &result));
  EXPECT_EQ("v1", absl::string_view(result.ptr, result.length));

  // An absent key, or an object with no serialized form, reads false.
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_filter_state(env_ptr, {"missing", 7},
                                                                            &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_filter_state(env_ptr, {"object", 6},
                                                                            &result));
}

// =============================================================================
// Address Info Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetDownstreamAddresses) {
  auto local_addr = Network::Address::InstanceConstSharedPtr{
      new Network::Address::Ipv4Instance("127.0.0.1", 8080)};
  auto remote_addr = Network::Address::InstanceConstSharedPtr{
      new Network::Address::Ipv4Instance("10.0.0.1", 12345)};

  stream_info_.downstream_connection_info_provider_->setLocalAddress(local_addr);
  stream_info_.downstream_connection_info_provider_->setRemoteAddress(remote_addr);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer addr;
  uint32_t port;

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_downstream_local_address(
      env_ptr, &addr, &port));
  EXPECT_EQ("127.0.0.1", std::string(addr.ptr, addr.length));
  EXPECT_EQ(8080, port);

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_downstream_remote_address(
      env_ptr, &addr, &port));
  EXPECT_EQ("10.0.0.1", std::string(addr.ptr, addr.length));
  EXPECT_EQ(12345, port);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDownstreamRemoteAddressNonIp) {
  auto non_ip =
      Network::Address::InstanceConstSharedPtr(new Network::Address::EnvoyInternalInstance(
          "internal-remote", "", &Network::SocketInterfaceSingleton::get()));
  stream_info_.downstream_connection_info_provider_->setRemoteAddress(non_ip);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer addr;
  uint32_t port;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_downstream_remote_address(
      env_ptr, &addr, &port));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDownstreamLocalAddressNonIp) {
  auto non_ip =
      Network::Address::InstanceConstSharedPtr(new Network::Address::EnvoyInternalInstance(
          "internal-local", "", &Network::SocketInterfaceSingleton::get()));
  stream_info_.downstream_connection_info_provider_->setLocalAddress(non_ip);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer addr;
  uint32_t port;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_downstream_local_address(
      env_ptr, &addr, &port));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDownstreamDirectAddresses) {
  auto direct_remote = Network::Address::InstanceConstSharedPtr{
      new Network::Address::Ipv4Instance("10.0.0.5", 9999)};
  auto direct_local = Network::Address::InstanceConstSharedPtr{
      new Network::Address::Ipv4Instance("192.168.0.1", 443)};

  stream_info_.downstream_connection_info_provider_->setDirectRemoteAddressForTest(direct_remote);
  stream_info_.downstream_connection_info_provider_->setDirectLocalAddressForTest(direct_local);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer addr;
  uint32_t port;

  // Direct remote address should be the physical peer address.
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_downstream_direct_remote_address(
      env_ptr, &addr, &port));
  EXPECT_EQ("10.0.0.5", std::string(addr.ptr, addr.length));
  EXPECT_EQ(9999, port);

  // Direct local address should be the physical listener address.
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_downstream_direct_local_address(
      env_ptr, &addr, &port));
  EXPECT_EQ("192.168.0.1", std::string(addr.ptr, addr.length));
  EXPECT_EQ(443, port);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDownstreamDirectRemoteAddressNonIp) {
  auto non_ip =
      Network::Address::InstanceConstSharedPtr(new Network::Address::EnvoyInternalInstance(
          "internal-direct", "", &Network::SocketInterfaceSingleton::get()));
  stream_info_.downstream_connection_info_provider_->setDirectRemoteAddressForTest(non_ip);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer addr;
  uint32_t port;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_downstream_direct_remote_address(
      env_ptr, &addr, &port));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDownstreamDirectLocalAddressNonIp) {
  auto non_ip =
      Network::Address::InstanceConstSharedPtr(new Network::Address::EnvoyInternalInstance(
          "internal-direct-local", "", &Network::SocketInterfaceSingleton::get()));
  stream_info_.downstream_connection_info_provider_->setDirectLocalAddressForTest(non_ip);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer addr;
  uint32_t port;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_downstream_direct_local_address(
      env_ptr, &addr, &port));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamAddresses) {
  auto local_addr = Network::Address::InstanceConstSharedPtr{
      new Network::Address::Ipv4Instance("192.168.1.2", 20000)};
  auto remote_addr = Network::Address::InstanceConstSharedPtr{
      new Network::Address::Ipv4Instance("192.168.1.1", 80)};
  // The host's primary address differs from the address the connection reached, as it does when
  // happy eyeballs connects to another address of the host.
  auto host_addr = Network::Address::InstanceConstSharedPtr{
      new Network::Address::Ipv4Instance("192.168.1.9", 8080)};

  auto upstream_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  ON_CALL(*upstream_host, address()).WillByDefault(testing::Return(host_addr));

  stream_info_.upstream_info_->setUpstreamLocalAddress(local_addr);
  stream_info_.upstream_info_->setUpstreamRemoteAddress(remote_addr);
  stream_info_.upstream_info_->setUpstreamHost(upstream_host);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer addr;
  uint32_t port;

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_upstream_local_address(env_ptr, &addr,
                                                                                     &port));
  EXPECT_EQ("192.168.1.2", std::string(addr.ptr, addr.length));
  EXPECT_EQ(20000, port);

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_upstream_remote_address(
      env_ptr, &addr, &port));
  EXPECT_EQ("192.168.1.1", std::string(addr.ptr, addr.length));
  EXPECT_EQ(80, port);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamRemoteAddressNonIp) {
  auto non_ip =
      Network::Address::InstanceConstSharedPtr(new Network::Address::EnvoyInternalInstance(
          "internal-upstream", "", &Network::SocketInterfaceSingleton::get()));
  stream_info_.upstream_info_->setUpstreamRemoteAddress(non_ip);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer addr;
  uint32_t port;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_upstream_remote_address(
      env_ptr, &addr, &port));
}

// A host was selected but no upstream connection was established, as after a connect failure, so
// there is no upstream remote address to return.
TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamRemoteAddressNoConnection) {
  auto host_addr = Network::Address::InstanceConstSharedPtr{
      new Network::Address::Ipv4Instance("192.168.1.9", 8080)};
  auto upstream_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  ON_CALL(*upstream_host, address()).WillByDefault(testing::Return(host_addr));
  stream_info_.upstream_info_->setUpstreamHost(upstream_host);
  stream_info_.upstream_info_->setUpstreamRemoteAddress(nullptr);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer addr;
  uint32_t port;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_upstream_remote_address(
      env_ptr, &addr, &port));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamRemoteAddressMissingUpstream) {
  stream_info_.setUpstreamInfo(std::shared_ptr<StreamInfo::UpstreamInfo>());
  ON_CALL(stream_info_, upstreamInfo())
      .WillByDefault(testing::Return(std::shared_ptr<StreamInfo::UpstreamInfo>()));
  ON_CALL(Const(stream_info_), upstreamInfo())
      .WillByDefault(testing::Return(OptRef<const StreamInfo::UpstreamInfo>()));

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer addr;
  uint32_t port;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_upstream_remote_address(
      env_ptr, &addr, &port));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamLocalAddressMissingAndNonIp) {
  // Missing upstream info -> null optional.
  auto upstream_info = std::make_shared<NiceMock<StreamInfo::MockUpstreamInfo>>();
  upstream_info->upstream_local_address_ = Network::Address::InstanceConstSharedPtr{};
  ON_CALL(*upstream_info, upstreamLocalAddress())
      .WillByDefault(testing::ReturnRef(upstream_info->upstream_local_address_));
  stream_info_.setUpstreamInfo(upstream_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);
  envoy_dynamic_module_type_envoy_buffer addr;
  uint32_t port;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_upstream_local_address(
      env_ptr, &addr, &port));

  // Non-IP upstream local address.
  auto non_ip =
      Network::Address::InstanceConstSharedPtr(new Network::Address::EnvoyInternalInstance(
          "internal-upstream-local", "", &Network::SocketInterfaceSingleton::get()));
  upstream_info->upstream_local_address_ = non_ip;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_upstream_local_address(
      env_ptr, &addr, &port));
}

// =============================================================================
// Upstream Info Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamInfo) {
  auto cluster_info = std::make_shared<NiceMock<Upstream::MockClusterInfo>>();
  ON_CALL(*cluster_info, name()).WillByDefault(testing::ReturnRefOfCopy(std::string("my_cluster")));

  auto upstream_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  ON_CALL(*upstream_host, hostname()).WillByDefault(testing::ReturnRefOfCopy(std::string("host1")));

  stream_info_.setUpstreamClusterInfo(cluster_info);
  stream_info_.upstream_info_->setUpstreamHost(upstream_host);
  stream_info_.upstream_info_->setUpstreamTransportFailureReason("connection_refused");

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_upstream_cluster(env_ptr, &result));
  EXPECT_EQ("my_cluster", std::string(result.ptr, result.length));

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_upstream_host(env_ptr, &result));
  EXPECT_EQ("host1", std::string(result.ptr, result.length));

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_upstream_transport_failure_reason(
      env_ptr, &result));
  EXPECT_EQ("connection_refused", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamConnectionId) {
  stream_info_.upstream_info_->setUpstreamConnectionId(54321);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(54321, envoy_dynamic_module_callback_access_logger_get_upstream_connection_id(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamConnectionIdMissing) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_upstream_connection_id(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamTlsFields) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, tlsVersion()).WillByDefault(testing::ReturnRefOfCopy(std::string("TLSv1.3")));
  ON_CALL(*ssl_info, ciphersuiteString()).WillByDefault(testing::Return("TLS_AES_256_GCM_SHA384"));
  ON_CALL(*ssl_info, sessionId())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("upstream_session")));
  ON_CALL(*ssl_info, subjectPeerCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("CN=upstream")));
  ON_CALL(*ssl_info, issuerPeerCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("CN=upstream_issuer")));

  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_upstream_tls_version(env_ptr, &result));
  EXPECT_EQ("TLSv1.3", std::string(result.ptr, result.length));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_upstream_tls_cipher(env_ptr, &result));
  EXPECT_EQ("TLS_AES_256_GCM_SHA384", std::string(result.ptr, result.length));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_upstream_tls_session_id(env_ptr, &result));
  EXPECT_EQ("upstream_session", std::string(result.ptr, result.length));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_subject(env_ptr, &result));
  EXPECT_EQ("CN=upstream", std::string(result.ptr, result.length));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_issuer(env_ptr, &result));
  EXPECT_EQ("CN=upstream_issuer", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamTlsFieldsMissing) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_tls_version(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_tls_cipher(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_tls_session_id(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_subject(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_issuer(env_ptr, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamTlsFieldsEmpty) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, tlsVersion()).WillByDefault(testing::ReturnRefOfCopy(std::string("")));
  ON_CALL(*ssl_info, ciphersuiteString()).WillByDefault(testing::Return(""));
  ON_CALL(*ssl_info, sessionId()).WillByDefault(testing::ReturnRefOfCopy(std::string("")));
  ON_CALL(*ssl_info, subjectPeerCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("")));
  ON_CALL(*ssl_info, issuerPeerCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("")));

  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_tls_version(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_tls_cipher(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_tls_session_id(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_subject(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_issuer(env_ptr, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamTlsFieldsMissingUpstreamInfo) {
  stream_info_.setUpstreamInfo(std::shared_ptr<StreamInfo::UpstreamInfo>());
  ON_CALL(stream_info_, upstreamInfo())
      .WillByDefault(testing::Return(std::shared_ptr<StreamInfo::UpstreamInfo>()));
  ON_CALL(Const(stream_info_), upstreamInfo())
      .WillByDefault(testing::Return(OptRef<const StreamInfo::UpstreamInfo>()));

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_upstream_connection_id(env_ptr));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_tls_version(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_tls_cipher(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_tls_session_id(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_subject(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_issuer(env_ptr, &result));
}

// =============================================================================
// Connection/TLS Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamTlsExtendedFields) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, ciphersuiteString()).WillByDefault(testing::Return("TLS_AES_128_GCM_SHA256"));
  ON_CALL(*ssl_info, sessionId())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("session123")));
  ON_CALL(*ssl_info, issuerPeerCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("CN=issuer")));
  ON_CALL(*ssl_info, serialNumberPeerCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("1234567890")));
  ON_CALL(*ssl_info, sha1PeerCertificateDigest())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("sha1digest")));
  ON_CALL(*ssl_info, subjectLocalCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("CN=envoy")));

  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_tls_cipher(env_ptr, &result));
  EXPECT_EQ("TLS_AES_128_GCM_SHA256", std::string(result.ptr, result.length));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_tls_session_id(env_ptr, &result));
  EXPECT_EQ("session123", std::string(result.ptr, result.length));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_issuer(env_ptr, &result));
  EXPECT_EQ("CN=issuer", std::string(result.ptr, result.length));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_serial(env_ptr, &result));
  EXPECT_EQ("1234567890", std::string(result.ptr, result.length));

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_downstream_peer_fingerprint_1(
      env_ptr, &result));
  EXPECT_EQ("sha1digest", std::string(result.ptr, result.length));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_local_subject(env_ptr, &result));
  EXPECT_EQ("CN=envoy", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamTlsExtendedFieldsMissing) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_tls_cipher(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_tls_session_id(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_issuer(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_serial(env_ptr, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_downstream_peer_fingerprint_1(
      env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_local_subject(env_ptr, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamTlsExtendedFieldsEmpty) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, ciphersuiteString()).WillByDefault(testing::Return(""));
  ON_CALL(*ssl_info, sessionId()).WillByDefault(testing::ReturnRefOfCopy(std::string("")));
  ON_CALL(*ssl_info, issuerPeerCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("")));
  ON_CALL(*ssl_info, serialNumberPeerCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("")));
  ON_CALL(*ssl_info, sha1PeerCertificateDigest())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("")));
  ON_CALL(*ssl_info, subjectLocalCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("")));

  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_tls_cipher(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_tls_session_id(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_issuer(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_serial(env_ptr, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_downstream_peer_fingerprint_1(
      env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_local_subject(env_ptr, &result));
}

// =============================================================================
// Downstream Certificate Status and Validity Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamPeerCertPresentedAndValidated) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, peerCertificatePresented()).WillByDefault(testing::Return(true));
  ON_CALL(*ssl_info, peerCertificateValidated()).WillByDefault(testing::Return(true));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_presented(env_ptr));
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_validated(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamPeerCertNotPresentedNotValidated) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, peerCertificatePresented()).WillByDefault(testing::Return(false));
  ON_CALL(*ssl_info, peerCertificateValidated()).WillByDefault(testing::Return(false));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_presented(env_ptr));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_validated(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamPeerCertStatusNoSsl) {
  // No SSL connection set.
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_presented(env_ptr));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_validated(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamPeerCertValidity) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  SystemTime start = SystemTime(std::chrono::seconds(1700000000));
  SystemTime end = SystemTime(std::chrono::seconds(1800000000));
  ON_CALL(*ssl_info, validFromPeerCertificate()).WillByDefault(testing::Return(start));
  ON_CALL(*ssl_info, expirationPeerCertificate()).WillByDefault(testing::Return(end));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(1700000000,
            envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_v_start(env_ptr));
  EXPECT_EQ(1800000000,
            envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_v_end(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamPeerCertValidityMissing) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, validFromPeerCertificate()).WillByDefault(testing::Return(std::nullopt));
  ON_CALL(*ssl_info, expirationPeerCertificate()).WillByDefault(testing::Return(std::nullopt));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(0,
            envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_v_start(env_ptr));
  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_v_end(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamPeerCertValidityNoSsl) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(0,
            envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_v_start(env_ptr));
  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_v_end(env_ptr));
}

// =============================================================================
// Downstream SAN Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamPeerUriSan) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"spiffe://cluster.local/ns/default/sa/app",
                                   "spiffe://cluster.local/ns/test/sa/svc"};
  ON_CALL(*ssl_info, uriSanPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(2,
            envoy_dynamic_module_callback_access_logger_get_downstream_peer_uri_san_size(env_ptr));

  envoy_dynamic_module_type_envoy_buffer buffers[2] = {};
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_uri_san(env_ptr, buffers));
  EXPECT_EQ(sans[0], std::string(buffers[0].ptr, buffers[0].length));
  EXPECT_EQ(sans[1], std::string(buffers[1].ptr, buffers[1].length));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamLocalUriSan) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"spiffe://cluster.local/ns/envoy/sa/proxy"};
  ON_CALL(*ssl_info, uriSanLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(1,
            envoy_dynamic_module_callback_access_logger_get_downstream_local_uri_san_size(env_ptr));

  envoy_dynamic_module_type_envoy_buffer buffers[1] = {};
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_local_uri_san(env_ptr, buffers));
  EXPECT_EQ(sans[0], std::string(buffers[0].ptr, buffers[0].length));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamPeerDnsSan) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"app.example.com", "*.example.com"};
  ON_CALL(*ssl_info, dnsSansPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(2,
            envoy_dynamic_module_callback_access_logger_get_downstream_peer_dns_san_size(env_ptr));

  envoy_dynamic_module_type_envoy_buffer buffers[2] = {};
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_dns_san(env_ptr, buffers));
  EXPECT_EQ(sans[0], std::string(buffers[0].ptr, buffers[0].length));
  EXPECT_EQ(sans[1], std::string(buffers[1].ptr, buffers[1].length));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamLocalDnsSan) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"envoy.example.com"};
  ON_CALL(*ssl_info, dnsSansLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(1,
            envoy_dynamic_module_callback_access_logger_get_downstream_local_dns_san_size(env_ptr));

  envoy_dynamic_module_type_envoy_buffer buffers[1] = {};
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_downstream_local_dns_san(env_ptr, buffers));
  EXPECT_EQ(sans[0], std::string(buffers[0].ptr, buffers[0].length));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamSansNoSsl) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(0,
            envoy_dynamic_module_callback_access_logger_get_downstream_peer_uri_san_size(env_ptr));
  EXPECT_EQ(0,
            envoy_dynamic_module_callback_access_logger_get_downstream_local_uri_san_size(env_ptr));
  EXPECT_EQ(0,
            envoy_dynamic_module_callback_access_logger_get_downstream_peer_dns_san_size(env_ptr));
  EXPECT_EQ(0,
            envoy_dynamic_module_callback_access_logger_get_downstream_local_dns_san_size(env_ptr));

  // Data retrieval functions should return false when no SSL is present.
  envoy_dynamic_module_type_envoy_buffer buf;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_uri_san(env_ptr, &buf));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_local_uri_san(env_ptr, &buf));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_peer_dns_san(env_ptr, &buf));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_downstream_local_dns_san(env_ptr, &buf));
}

TEST_F(DynamicModuleAccessLogAbiTest, DownstreamSansEmpty) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> empty;
  ON_CALL(*ssl_info, uriSanPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(empty)));
  ON_CALL(*ssl_info, uriSanLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(empty)));
  ON_CALL(*ssl_info, dnsSansPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(empty)));
  ON_CALL(*ssl_info, dnsSansLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(empty)));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(0,
            envoy_dynamic_module_callback_access_logger_get_downstream_peer_uri_san_size(env_ptr));
  EXPECT_EQ(0,
            envoy_dynamic_module_callback_access_logger_get_downstream_local_uri_san_size(env_ptr));
  EXPECT_EQ(0,
            envoy_dynamic_module_callback_access_logger_get_downstream_peer_dns_san_size(env_ptr));
  EXPECT_EQ(0,
            envoy_dynamic_module_callback_access_logger_get_downstream_local_dns_san_size(env_ptr));
}

// =============================================================================
// Upstream Certificate Extended Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamLocalSubjectAndPeerDigest) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, subjectLocalCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("CN=envoy-upstream")));
  ON_CALL(*ssl_info, sha256PeerCertificateDigest())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("abcdef1234567890")));

  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_upstream_local_subject(env_ptr, &result));
  EXPECT_EQ("CN=envoy-upstream", std::string(result.ptr, result.length));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_digest(env_ptr, &result));
  EXPECT_EQ("abcdef1234567890", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamLocalSubjectAndPeerDigestMissing) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_local_subject(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_digest(env_ptr, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamLocalSubjectAndPeerDigestEmpty) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, subjectLocalCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("")));
  ON_CALL(*ssl_info, sha256PeerCertificateDigest())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("")));

  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_local_subject(env_ptr, &result));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_digest(env_ptr, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamPeerCertValidity) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  SystemTime start = SystemTime(std::chrono::seconds(1600000000));
  SystemTime end = SystemTime(std::chrono::seconds(1700000000));
  ON_CALL(*ssl_info, validFromPeerCertificate()).WillByDefault(testing::Return(start));
  ON_CALL(*ssl_info, expirationPeerCertificate()).WillByDefault(testing::Return(end));

  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(1600000000,
            envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_v_start(env_ptr));
  EXPECT_EQ(1700000000,
            envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_v_end(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamPeerCertValidityMissing) {
  // No SSL connection at all.
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_v_start(env_ptr));
  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_v_end(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamPeerCertValidityNullopt) {
  // SSL connection exists but validity times are not set.
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, validFromPeerCertificate()).WillByDefault(testing::Return(std::nullopt));
  ON_CALL(*ssl_info, expirationPeerCertificate()).WillByDefault(testing::Return(std::nullopt));

  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_v_start(env_ptr));
  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_v_end(env_ptr));
}

// =============================================================================
// Upstream SAN Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamPeerUriSan) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"spiffe://cluster.local/ns/backend/sa/api"};
  ON_CALL(*ssl_info, uriSanPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));

  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(1, envoy_dynamic_module_callback_access_logger_get_upstream_peer_uri_san_size(env_ptr));

  envoy_dynamic_module_type_envoy_buffer buffers[1] = {};
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_uri_san(env_ptr, buffers));
  EXPECT_EQ(sans[0], std::string(buffers[0].ptr, buffers[0].length));
}

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamLocalUriSan) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"spiffe://cluster.local/ns/envoy/sa/proxy"};
  ON_CALL(*ssl_info, uriSanLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));

  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(1,
            envoy_dynamic_module_callback_access_logger_get_upstream_local_uri_san_size(env_ptr));

  envoy_dynamic_module_type_envoy_buffer buffers[1] = {};
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_upstream_local_uri_san(env_ptr, buffers));
  EXPECT_EQ(sans[0], std::string(buffers[0].ptr, buffers[0].length));
}

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamPeerDnsSan) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"backend.example.com"};
  ON_CALL(*ssl_info, dnsSansPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));

  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(1, envoy_dynamic_module_callback_access_logger_get_upstream_peer_dns_san_size(env_ptr));

  envoy_dynamic_module_type_envoy_buffer buffers[1] = {};
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_dns_san(env_ptr, buffers));
  EXPECT_EQ(sans[0], std::string(buffers[0].ptr, buffers[0].length));
}

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamLocalDnsSan) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"envoy-upstream.example.com"};
  ON_CALL(*ssl_info, dnsSansLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));

  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(1,
            envoy_dynamic_module_callback_access_logger_get_upstream_local_dns_san_size(env_ptr));

  envoy_dynamic_module_type_envoy_buffer buffers[1] = {};
  EXPECT_TRUE(
      envoy_dynamic_module_callback_access_logger_get_upstream_local_dns_san(env_ptr, buffers));
  EXPECT_EQ(sans[0], std::string(buffers[0].ptr, buffers[0].length));
}

TEST_F(DynamicModuleAccessLogAbiTest, UpstreamSansMissing) {
  // Upstream info exists but no SSL connection.
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_upstream_peer_uri_san_size(env_ptr));
  EXPECT_EQ(0,
            envoy_dynamic_module_callback_access_logger_get_upstream_local_uri_san_size(env_ptr));
  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_upstream_peer_dns_san_size(env_ptr));
  EXPECT_EQ(0,
            envoy_dynamic_module_callback_access_logger_get_upstream_local_dns_san_size(env_ptr));

  // Data retrieval functions should return false when no SSL is present.
  envoy_dynamic_module_type_envoy_buffer buf;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_uri_san(env_ptr, &buf));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_local_uri_san(env_ptr, &buf));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_peer_dns_san(env_ptr, &buf));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_access_logger_get_upstream_local_dns_san(env_ptr, &buf));
}

// =============================================================================
// Metadata and Other Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetDynamicMetadata) {
  Protobuf::Struct struct_obj;
  auto& fields = *struct_obj.mutable_fields();
  fields["key"] = ValueUtil::stringValue("value");

  // Manually set metadata on the mock's storage since the setter is mocked.
  (*stream_info_.metadata_.mutable_filter_metadata())["test_filter"] = struct_obj;

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer filter = {"test_filter", 11};
  envoy_dynamic_module_type_module_buffer key = {"key", 3};
  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};

  ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_dynamic_metadata(env_ptr, filter, key,
                                                                               &result));
  EXPECT_EQ("value", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDynamicMetadataNotSet) {
  // No metadata set; should return false due to KIND_NOT_SET.
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer filter = {"test_filter", 11};
  envoy_dynamic_module_type_module_buffer key = {"key", 3};
  envoy_dynamic_module_type_envoy_buffer result{};

  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_dynamic_metadata(env_ptr, filter,
                                                                                key, &result));
}

// Verifies that a null metadata path is handled without crashing and resolves to no value.
TEST_F(DynamicModuleAccessLogAbiTest, GetDynamicMetadataNullPath) {
  Protobuf::Struct struct_obj;
  auto& fields = *struct_obj.mutable_fields();
  fields["key"] = ValueUtil::stringValue("value");
  (*stream_info_.metadata_.mutable_filter_metadata())["test_filter"] = struct_obj;

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer filter = {"test_filter", 11};
  envoy_dynamic_module_type_module_buffer key = {nullptr, 0};
  envoy_dynamic_module_type_envoy_buffer result{};

  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_dynamic_metadata(env_ptr, filter,
                                                                                key, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDynamicMetadataNonStringValue) {
  Protobuf::Struct struct_obj;
  auto& fields = *struct_obj.mutable_fields();
  fields["key"] = ValueUtil::numberValue(1.23);
  (*stream_info_.metadata_.mutable_filter_metadata())["test_filter"] = struct_obj;

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer filter = {"test_filter", 11};
  envoy_dynamic_module_type_module_buffer key = {"key", 3};
  envoy_dynamic_module_type_envoy_buffer result;

  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_dynamic_metadata(env_ptr, filter,
                                                                                key, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDynamicMetadataNumber) {
  Protobuf::Struct struct_obj;
  auto& fields = *struct_obj.mutable_fields();
  fields["handshake_state"] = ValueUtil::numberValue(3.0);
  (*stream_info_.metadata_.mutable_filter_metadata())["test_filter"] = struct_obj;

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer filter = {"test_filter", 11};
  envoy_dynamic_module_type_module_buffer key = {"handshake_state", 15};
  double result = 0;

  ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_number(
      env_ptr, filter, key, &result));
  EXPECT_DOUBLE_EQ(3.0, result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDynamicMetadataNumberZero) {
  Protobuf::Struct struct_obj;
  auto& fields = *struct_obj.mutable_fields();
  fields["handshake_state"] = ValueUtil::numberValue(0.0);
  (*stream_info_.metadata_.mutable_filter_metadata())["test_filter"] = struct_obj;

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer filter = {"test_filter", 11};
  envoy_dynamic_module_type_module_buffer key = {"handshake_state", 15};
  // Initialize to a sentinel to prove that a stored zero is written, not absence.
  double result = 999.0;

  ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_number(
      env_ptr, filter, key, &result));
  EXPECT_DOUBLE_EQ(0.0, result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDynamicMetadataNumberNestedPath) {
  Protobuf::Struct struct_obj;
  auto& nested = *(*struct_obj.mutable_fields())["nested"].mutable_struct_value();
  (*nested.mutable_fields())["handshake_state"] = ValueUtil::numberValue(2.0);
  (*stream_info_.metadata_.mutable_filter_metadata())["test_filter"] = struct_obj;

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer filter = {"test_filter", 11};
  envoy_dynamic_module_type_module_buffer key = {"nested.handshake_state", 22};
  double result = 0;

  ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_number(
      env_ptr, filter, key, &result));
  EXPECT_DOUBLE_EQ(2.0, result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDynamicMetadataNumberNotSet) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer filter = {"test_filter", 11};
  envoy_dynamic_module_type_module_buffer key = {"handshake_state", 15};
  double result = 0;

  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_number(
      env_ptr, filter, key, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDynamicMetadataNonNumberValue) {
  Protobuf::Struct struct_obj;
  auto& fields = *struct_obj.mutable_fields();
  fields["handshake_state"] = ValueUtil::stringValue("not_a_number");
  (*stream_info_.metadata_.mutable_filter_metadata())["test_filter"] = struct_obj;

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer filter = {"test_filter", 11};
  envoy_dynamic_module_type_module_buffer key = {"handshake_state", 15};
  double result = 0;

  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_number(
      env_ptr, filter, key, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDynamicMetadataBool) {
  Protobuf::Struct struct_obj;
  auto& fields = *struct_obj.mutable_fields();
  fields["tls_enabled"] = ValueUtil::boolValue(true);
  (*stream_info_.metadata_.mutable_filter_metadata())["test_filter"] = struct_obj;

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer filter = {"test_filter", 11};
  envoy_dynamic_module_type_module_buffer key = {"tls_enabled", 11};
  bool result = false;

  ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_bool(env_ptr, filter,
                                                                                    key, &result));
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDynamicMetadataBoolFalse) {
  Protobuf::Struct struct_obj;
  auto& fields = *struct_obj.mutable_fields();
  fields["tls_enabled"] = ValueUtil::boolValue(false);
  (*stream_info_.metadata_.mutable_filter_metadata())["test_filter"] = struct_obj;

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer filter = {"test_filter", 11};
  envoy_dynamic_module_type_module_buffer key = {"tls_enabled", 11};
  // Initialize to true to prove that a stored false is written, not absence.
  bool result = true;

  ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_bool(env_ptr, filter,
                                                                                    key, &result));
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDynamicMetadataBoolNotSet) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer filter = {"test_filter", 11};
  envoy_dynamic_module_type_module_buffer key = {"tls_enabled", 11};
  bool result = false;

  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_bool(
      env_ptr, filter, key, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDynamicMetadataNonBoolValue) {
  Protobuf::Struct struct_obj;
  auto& fields = *struct_obj.mutable_fields();
  fields["tls_enabled"] = ValueUtil::numberValue(1.0);
  (*stream_info_.metadata_.mutable_filter_metadata())["test_filter"] = struct_obj;

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_module_buffer filter = {"test_filter", 11};
  envoy_dynamic_module_type_module_buffer key = {"tls_enabled", 11};
  bool result = false;

  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_bool(
      env_ptr, filter, key, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetRequestId) {
  auto provider = std::make_shared<NiceMock<MockStreamIdProvider>>();
  ON_CALL(*provider, toStringView())
      .WillByDefault(testing::Return(std::optional<absl::string_view>("req-id")));

  ON_CALL(stream_info_, getStreamIdProvider())
      .WillByDefault(testing::Return(makeOptRef<const StreamInfo::StreamIdProvider>(*provider)));

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_request_id(env_ptr, &result));
  EXPECT_EQ("req-id", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetLocalReplyBody) {
  // Can't easily set local reply body on Formatter::Context since it's const.
  // But we can create a context with a string view.
  Http::TestRequestHeaderMapImpl request_headers;
  std::string body = "local reply";
  Formatter::Context log_context(&request_headers, nullptr, nullptr, body,
                                 AccessLog::AccessLogType::NotSet, nullptr);

  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_local_reply_body(env_ptr, &result));
  EXPECT_EQ("local reply", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetLocalReplyBodyEmpty) {
  Http::TestRequestHeaderMapImpl request_headers;
  std::string body = "";
  Formatter::Context log_context(&request_headers, nullptr, nullptr, body,
                                 AccessLog::AccessLogType::NotSet, nullptr);

  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_local_reply_body(env_ptr, &result));
}

// =============================================================================
// `JA3`/`JA4` Hash Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetJa3Hash) {
  stream_info_.downstream_connection_info_provider_->setJA3Hash("abc123fingerprint");

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_ja3_hash(env_ptr, &result));
  EXPECT_EQ("abc123fingerprint", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetJa3HashEmpty) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_ja3_hash(env_ptr, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetJa4Hash) {
  stream_info_.downstream_connection_info_provider_->setJA4Hash("ja4hashvalue");

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_ja4_hash(env_ptr, &result));
  EXPECT_EQ("ja4hashvalue", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetJa4HashEmpty) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_ja4_hash(env_ptr, &result));
}

// =============================================================================
// Downstream Transport Failure Reason Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetDownstreamTransportFailureReason) {
  stream_info_.downstream_transport_failure_reason_ = "tls_handshake_failed";

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_downstream_transport_failure_reason(
      env_ptr, &result));
  EXPECT_EQ("tls_handshake_failed", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetDownstreamTransportFailureReasonEmpty) {
  stream_info_.downstream_transport_failure_reason_ = "";

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_downstream_transport_failure_reason(
      env_ptr, &result));
}

// =============================================================================
// Header Bytes Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetRequestHeadersBytes) {
  Formatter::Context log_context(&request_headers_, &response_headers_, &response_trailers_);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  // The test fixture has 2 request headers: {x-request-id: req-123} and {host: example.com}.
  // byteSize() returns the sum of key + value sizes for all headers.
  uint64_t bytes = envoy_dynamic_module_callback_access_logger_get_request_headers_bytes(env_ptr);
  EXPECT_GT(bytes, 0);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetRequestHeadersBytesNull) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_request_headers_bytes(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetResponseHeadersBytes) {
  Formatter::Context log_context(&request_headers_, &response_headers_, &response_trailers_);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t bytes = envoy_dynamic_module_callback_access_logger_get_response_headers_bytes(env_ptr);
  EXPECT_GT(bytes, 0);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetResponseHeadersBytesNull) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_response_headers_bytes(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetResponseTrailersBytes) {
  Formatter::Context log_context(&request_headers_, &response_headers_, &response_trailers_);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t bytes = envoy_dynamic_module_callback_access_logger_get_response_trailers_bytes(env_ptr);
  EXPECT_GT(bytes, 0);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetResponseTrailersBytesNull) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(0, envoy_dynamic_module_callback_access_logger_get_response_trailers_bytes(env_ptr));
}

// =============================================================================
// Upstream Protocol Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamProtocol) {
  stream_info_.upstream_info_->setUpstreamProtocol(Http::Protocol::Http2);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_upstream_protocol(env_ptr, &result));
  EXPECT_EQ("HTTP/2", std::string(result.ptr, result.length));
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamProtocol, &result));
  EXPECT_EQ("HTTP/2", std::string(result.ptr, result.length));
  uint64_t int_result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamProtocol, &int_result));
  bool bool_result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_bool(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamProtocol, &bool_result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamProtocolHttp11) {
  stream_info_.upstream_info_->setUpstreamProtocol(Http::Protocol::Http11);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_upstream_protocol(env_ptr, &result));
  EXPECT_EQ("HTTP/1.1", std::string(result.ptr, result.length));
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamProtocol, &result));
  EXPECT_EQ("HTTP/1.1", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamProtocolMissing) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_upstream_protocol(env_ptr, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamProtocol, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamProtocolMissingUpstreamInfo) {
  stream_info_.setUpstreamInfo(std::shared_ptr<StreamInfo::UpstreamInfo>());
  ON_CALL(stream_info_, upstreamInfo())
      .WillByDefault(testing::Return(std::shared_ptr<StreamInfo::UpstreamInfo>()));
  ON_CALL(Const(stream_info_), upstreamInfo())
      .WillByDefault(testing::Return(OptRef<const StreamInfo::UpstreamInfo>()));

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_upstream_protocol(env_ptr, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamProtocol, &result));
}

// =============================================================================
// Upstream Connection Pool Ready Duration Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamConnectionPoolReadyDuration) {
  auto* upstream =
      dynamic_cast<NiceMock<StreamInfo::MockUpstreamInfo>*>(stream_info_.upstream_info_.get());
  ASSERT_NE(upstream, nullptr);
  upstream->upstream_timing_.connection_pool_callback_latency_ = std::chrono::milliseconds(42);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  // 42 ms = 42,000,000 ns.
  EXPECT_EQ(
      42'000'000,
      envoy_dynamic_module_callback_access_logger_get_upstream_pool_ready_duration_ns(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamConnectionPoolReadyDurationNotSet) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(
      -1, envoy_dynamic_module_callback_access_logger_get_upstream_pool_ready_duration_ns(env_ptr));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetUpstreamConnectionPoolReadyDurationNoUpstream) {
  stream_info_.setUpstreamInfo(std::shared_ptr<StreamInfo::UpstreamInfo>());
  ON_CALL(stream_info_, upstreamInfo())
      .WillByDefault(testing::Return(std::shared_ptr<StreamInfo::UpstreamInfo>()));
  ON_CALL(Const(stream_info_), upstreamInfo())
      .WillByDefault(testing::Return(OptRef<const StreamInfo::UpstreamInfo>()));

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  EXPECT_EQ(
      -1, envoy_dynamic_module_callback_access_logger_get_upstream_pool_ready_duration_ns(env_ptr));
}

// =============================================================================
// Tracing Tests
// =============================================================================

// Outside the module's log callback there is no log context, so a read of the trace and span IDs
// returns false without calling the span. access_log_test.cc reads them inside the callback.
TEST_F(DynamicModuleAccessLogAbiTest, GetTraceAndSpanIdOutsideLogEvent) {
  NiceMock<Tracing::MockSpan> span;
  EXPECT_CALL(span, getTraceId()).Times(0);
  EXPECT_CALL(span, getSpanId()).Times(0);
  Formatter::Context log_context(nullptr, nullptr, nullptr, {}, AccessLog::AccessLogType::NotSet,
                                 &span);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);
  logger_->log_context_ = nullptr;
  logger_->stream_info_ = nullptr;

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_trace_id(env_ptr, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_span_id(env_ptr, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, IsTraceSampled) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  ON_CALL(stream_info_, traceReason())
      .WillByDefault(testing::Return(Tracing::Reason::NotTraceable));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_is_trace_sampled(env_ptr));

  ON_CALL(stream_info_, traceReason()).WillByDefault(testing::Return(Tracing::Reason::Sampling));
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_is_trace_sampled(env_ptr));
}

// =============================================================================
// Misc ABI Callback Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetWorkerIndex) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  // The worker_index is set to 1 in createThreadLocalLogger.
  uint32_t worker_index = envoy_dynamic_module_callback_access_logger_get_worker_index(env_ptr);
  EXPECT_EQ(1u, worker_index);
}

// =============================================================================
// Generic Attribute Accessor Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringProtocol) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_RequestProtocol, &result));
  EXPECT_EQ("HTTP/1.1", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringProtocolNotAvailable) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  stream_info_.protocol_ = std::nullopt;
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_RequestProtocol, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringResponseCodeDetails) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  stream_info_.response_code_details_ = "via_upstream";
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ResponseCodeDetails, &result));
  EXPECT_EQ("via_upstream", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringRouteName) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto route = std::make_shared<NiceMock<Router::MockRoute>>();
  route->route_name_ = "test_route";
  stream_info_.route_ = route;
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsRouteName, &result));
  EXPECT_EQ("test_route", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringRouteNameEmpty) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto route = std::make_shared<NiceMock<Router::MockRoute>>();
  route->route_name_.clear();
  stream_info_.route_ = route;
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsRouteName, &result));
  EXPECT_EQ(0, result.length);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringRouteNameNotSet) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  stream_info_.route_.reset();
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsRouteName, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeXdsScalars) {
  auto cluster_info = std::make_shared<NiceMock<Upstream::MockClusterInfo>>();
  const std::string cluster_name = "service_cluster";
  ON_CALL(*cluster_info, name()).WillByDefault(testing::ReturnRef(cluster_name));
  stream_info_.upstream_cluster_info_ = cluster_info;

  auto listener_info = std::make_shared<NiceMock<Network::MockListenerInfo>>();
  ON_CALL(*listener_info, direction())
      .WillByDefault(testing::Return(envoy::config::core::v3::OUTBOUND));
  stream_info_.downstream_connection_info_provider_->setListenerInfo(listener_info);

  auto filter_chain_info = std::make_shared<NiceMock<Network::MockFilterChainInfo>>();
  filter_chain_info->filter_chain_name_ = "service_filter_chain";
  stream_info_.downstream_connection_info_provider_->setFilterChainInfo(filter_chain_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);
  envoy_dynamic_module_type_envoy_buffer string_result{};
  uint64_t int_result = 0;

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsClusterName, &string_result));
  EXPECT_EQ("service_cluster", absl::string_view(string_result.ptr, string_result.length));
  stream_info_.upstream_cluster_info_.reset();
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsClusterName, &string_result));
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsFilterChainName, &string_result));
  EXPECT_EQ("service_filter_chain", absl::string_view(string_result.ptr, string_result.length));
  stream_info_.downstream_connection_info_provider_->setFilterChainInfo(nullptr);
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsFilterChainName, &string_result));
  EXPECT_EQ(0, string_result.length);
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsListenerDirection, &int_result));
  EXPECT_EQ(static_cast<uint64_t>(envoy::config::core::v3::OUTBOUND), int_result);
  stream_info_.downstream_connection_info_provider_->setListenerInfo(nullptr);
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsListenerDirection, &int_result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringRequestId) {
  auto provider = std::make_shared<NiceMock<MockStreamIdProvider>>();
  ON_CALL(*provider, toStringView())
      .WillByDefault(testing::Return(std::optional<absl::string_view>("stream-id-123")));
  ON_CALL(stream_info_, getStreamIdProvider())
      .WillByDefault(testing::Return(makeOptRef<const StreamInfo::StreamIdProvider>(*provider)));

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_RequestId, &result));
  EXPECT_EQ("stream-id-123", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringSourceAddress) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_SourceAddress, &result));
  // The mock stream info provides a default remote address.
  EXPECT_GT(result.length, 0u);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionRequestedServerName) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  stream_info_.downstream_connection_info_provider_->setRequestedServerName("example.com");
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionRequestedServerName, &result));
  EXPECT_EQ("example.com", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionTlsVersion) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, tlsVersion()).WillByDefault(testing::ReturnRefOfCopy(std::string("TLSv1.3")));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionTlsVersion, &result));
  EXPECT_EQ("TLSv1.3", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionSubjectPeerCert) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, subjectPeerCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("CN=peer")));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionSubjectPeerCertificate, &result));
  EXPECT_EQ("CN=peer", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamTransportFailureReason) {
  stream_info_.upstream_info_->setUpstreamTransportFailureReason("SSL handshake failure");

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamTransportFailureReason, &result));
  EXPECT_EQ("SSL handshake failure", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUnsupported) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_RequestPath, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntResponseCode) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_ResponseCode, &result));
  EXPECT_EQ(200u, result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntConnectionId) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  stream_info_.downstream_connection_info_provider_->setConnectionID(42);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionId, &result));
  EXPECT_EQ(42u, result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntSourcePort) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  // The mock stream info provides a default remote address with a port.
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_SourcePort, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntAttemptCount) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  stream_info_.setAttemptCount(3);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamRequestAttemptCount, &result));
  EXPECT_EQ(3u, result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntUnsupported) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_RequestPath, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeBoolMtls) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, peerCertificatePresented()).WillByDefault(testing::Return(true));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  bool result = false;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_bool(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionMtls, &result));
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeBoolMtlsNoSsl) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  bool result = true;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_bool(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionMtls, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeBoolUnsupported) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  bool result = false;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_bool(
      env_ptr, envoy_dynamic_module_type_attribute_id_RequestPath, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeBoolHealthCheck) {
  ON_CALL(stream_info_, healthCheck()).WillByDefault(testing::Return(true));
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  bool result = false;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_bool(
      env_ptr, envoy_dynamic_module_type_attribute_id_HealthCheck, &result));
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeBoolHealthCheckFalse) {
  ON_CALL(stream_info_, healthCheck()).WillByDefault(testing::Return(false));
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  bool result = true;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_bool(
      env_ptr, envoy_dynamic_module_type_attribute_id_HealthCheck, &result));
  EXPECT_FALSE(result);
}

// =============================================================================
// Generic Attribute Accessor Coverage Tests
// =============================================================================

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringResponseCodeDetailsNotSet) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  // response_code_details_ defaults to std::nullopt.
  stream_info_.response_code_details_ = std::nullopt;
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ResponseCodeDetails, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringVirtualHostName) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto virtual_host = std::make_shared<NiceMock<Router::MockVirtualHost>>();
  virtual_host->name_ = "my_vhost";
  stream_info_.virtual_host_ = virtual_host;
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsVirtualHostName, &result));
  EXPECT_EQ("my_vhost", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringVirtualHostNameEmpty) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto virtual_host = std::make_shared<NiceMock<Router::MockVirtualHost>>();
  virtual_host->name_.clear();
  stream_info_.virtual_host_ = virtual_host;
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsVirtualHostName, &result));
  EXPECT_EQ(0, result.length);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringVirtualHostNameNotSet) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  stream_info_.virtual_host_.reset();
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_XdsVirtualHostName, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionTerminationDetails) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  std::optional<std::string> details = "connection_timeout";
  ON_CALL(stream_info_, connectionTerminationDetails()).WillByDefault(testing::ReturnRef(details));
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionTerminationDetails, &result));
  EXPECT_EQ("connection_timeout", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionTransportFailureReason) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  ON_CALL(stream_info_, downstreamTransportFailureReason())
      .WillByDefault(testing::Return("TLS alert"));
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionTransportFailureReason, &result));
  EXPECT_EQ("TLS alert", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringDestinationAddress) {
  auto local_addr = Network::Address::InstanceConstSharedPtr{
      new Network::Address::Ipv4Instance("127.0.0.1", 8080)};
  stream_info_.downstream_connection_info_provider_->setLocalAddress(local_addr);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_DestinationAddress, &result));
  EXPECT_EQ("127.0.0.1:8080", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeMissingConnectionValues) {
  stream_info_.downstream_connection_info_provider_->setRemoteAddress(nullptr);
  stream_info_.downstream_connection_info_provider_->setLocalAddress(nullptr);
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);
  envoy_dynamic_module_type_envoy_buffer string_result{};
  uint64_t int_result = 0;

  for (const auto id : {envoy_dynamic_module_type_attribute_id_SourceAddress,
                        envoy_dynamic_module_type_attribute_id_DestinationAddress}) {
    EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(env_ptr, id,
                                                                                  &string_result));
  }
  for (const auto id : {envoy_dynamic_module_type_attribute_id_SourcePort,
                        envoy_dynamic_module_type_attribute_id_DestinationPort,
                        envoy_dynamic_module_type_attribute_id_ConnectionId}) {
    EXPECT_FALSE(
        envoy_dynamic_module_callback_access_logger_get_attribute_int(env_ptr, id, &int_result));
  }
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeNonIpConnectionValues) {
  auto pipe_or_error = Network::Address::PipeInstance::create("dynamic-module-attribute-test");
  ASSERT_TRUE(pipe_or_error.ok());
  Network::Address::InstanceConstSharedPtr pipe_address(std::move(pipe_or_error).value());
  stream_info_.downstream_connection_info_provider_->setRemoteAddress(pipe_address);
  stream_info_.downstream_connection_info_provider_->setLocalAddress(pipe_address);
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);
  envoy_dynamic_module_type_envoy_buffer string_result{};
  uint64_t int_result = 0;

  for (const auto id : {envoy_dynamic_module_type_attribute_id_SourceAddress,
                        envoy_dynamic_module_type_attribute_id_DestinationAddress}) {
    EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(env_ptr, id,
                                                                                 &string_result));
    EXPECT_EQ("dynamic-module-attribute-test",
              absl::string_view(string_result.ptr, string_result.length));
  }
  for (const auto id : {envoy_dynamic_module_type_attribute_id_SourcePort,
                        envoy_dynamic_module_type_attribute_id_DestinationPort}) {
    EXPECT_FALSE(
        envoy_dynamic_module_callback_access_logger_get_attribute_int(env_ptr, id, &int_result));
  }
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamAddress) {
  auto remote_addr = Network::Address::InstanceConstSharedPtr{
      new Network::Address::Ipv4Instance("192.168.1.1", 80)};
  auto upstream_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  ON_CALL(*upstream_host, address()).WillByDefault(testing::Return(remote_addr));
  stream_info_.upstream_info_->setUpstreamHost(upstream_host);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamAddress, &result));
  EXPECT_EQ("192.168.1.1:80", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamAddressMissing) {
  stream_info_.upstream_info_->setUpstreamHost(Upstream::HostDescriptionConstSharedPtr{});

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamAddress, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamLocalAddress) {
  auto local_addr = Network::Address::InstanceConstSharedPtr{
      new Network::Address::Ipv4Instance("192.168.1.2", 20000)};
  stream_info_.upstream_info_->setUpstreamLocalAddress(local_addr);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamLocalAddress, &result));
  EXPECT_EQ("192.168.1.2:20000", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamLocalAddressMissing) {
  auto upstream_info = std::make_shared<NiceMock<StreamInfo::MockUpstreamInfo>>();
  upstream_info->upstream_local_address_ = Network::Address::InstanceConstSharedPtr{};
  ON_CALL(*upstream_info, upstreamLocalAddress())
      .WillByDefault(testing::ReturnRef(upstream_info->upstream_local_address_));
  stream_info_.setUpstreamInfo(upstream_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamLocalAddress, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionSubjectLocalCert) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, subjectLocalCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("CN=local")));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionSubjectLocalCertificate, &result));
  EXPECT_EQ("CN=local", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionSha256PeerCertDigest) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, sha256PeerCertificateDigest())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("sha256digest")));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionSha256PeerCertificateDigest,
      &result));
  EXPECT_EQ("sha256digest", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionDnsSanLocalCert) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"local.example.com"};
  ON_CALL(*ssl_info, dnsSansLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionDnsSanLocalCertificate, &result));
  EXPECT_EQ("local.example.com", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionDnsSanLocalCertEmpty) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> empty;
  ON_CALL(*ssl_info, dnsSansLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(empty)));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionDnsSanLocalCertificate, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionDnsSanPeerCert) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"peer.example.com"};
  ON_CALL(*ssl_info, dnsSansPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionDnsSanPeerCertificate, &result));
  EXPECT_EQ("peer.example.com", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionDnsSanPeerCertEmpty) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> empty;
  ON_CALL(*ssl_info, dnsSansPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(empty)));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionDnsSanPeerCertificate, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionUriSanLocalCert) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"spiffe://cluster.local/ns/default/sa/local"};
  ON_CALL(*ssl_info, uriSanLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionUriSanLocalCertificate, &result));
  EXPECT_EQ("spiffe://cluster.local/ns/default/sa/local",
            absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionUriSanLocalCertEmpty) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> empty;
  ON_CALL(*ssl_info, uriSanLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(empty)));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionUriSanLocalCertificate, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionUriSanPeerCert) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"spiffe://cluster.local/ns/default/sa/peer"};
  ON_CALL(*ssl_info, uriSanPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionUriSanPeerCertificate, &result));
  EXPECT_EQ("spiffe://cluster.local/ns/default/sa/peer",
            absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringConnectionUriSanPeerCertEmpty) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> empty;
  ON_CALL(*ssl_info, uriSanPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(empty)));
  stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_info);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionUriSanPeerCertificate, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamTlsVersion) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, tlsVersion()).WillByDefault(testing::ReturnRefOfCopy(std::string("TLSv1.2")));
  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamTlsVersion, &result));
  EXPECT_EQ("TLSv1.2", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamSubjectPeerCert) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, subjectPeerCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("CN=upstream_peer")));
  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamSubjectPeerCertificate, &result));
  EXPECT_EQ("CN=upstream_peer", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamSubjectLocalCert) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, subjectLocalCertificate())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("CN=upstream_local")));
  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamSubjectLocalCertificate, &result));
  EXPECT_EQ("CN=upstream_local", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamSha256PeerCertDigest) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl_info, sha256PeerCertificateDigest())
      .WillByDefault(testing::ReturnRefOfCopy(std::string("upstream_sha256")));
  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamSha256PeerCertificateDigest,
      &result));
  EXPECT_EQ("upstream_sha256", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamDnsSanLocalCert) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"upstream-local.example.com"};
  ON_CALL(*ssl_info, dnsSansLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));
  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamDnsSanLocalCertificate, &result));
  EXPECT_EQ("upstream-local.example.com", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamDnsSanLocalCertEmpty) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> empty;
  ON_CALL(*ssl_info, dnsSansLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(empty)));
  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamDnsSanLocalCertificate, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamDnsSanPeerCert) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"upstream-peer.example.com"};
  ON_CALL(*ssl_info, dnsSansPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));
  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamDnsSanPeerCertificate, &result));
  EXPECT_EQ("upstream-peer.example.com", absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamDnsSanPeerCertEmpty) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> empty;
  ON_CALL(*ssl_info, dnsSansPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(empty)));
  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamDnsSanPeerCertificate, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamUriSanLocalCert) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"spiffe://cluster.local/ns/envoy/sa/upstream-local"};
  ON_CALL(*ssl_info, uriSanLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));
  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamUriSanLocalCertificate, &result));
  EXPECT_EQ("spiffe://cluster.local/ns/envoy/sa/upstream-local",
            absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamUriSanLocalCertEmpty) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> empty;
  ON_CALL(*ssl_info, uriSanLocalCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(empty)));
  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamUriSanLocalCertificate, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamUriSanPeerCert) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"spiffe://cluster.local/ns/envoy/sa/upstream-peer"};
  ON_CALL(*ssl_info, uriSanPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(sans)));
  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamUriSanPeerCertificate, &result));
  EXPECT_EQ("spiffe://cluster.local/ns/envoy/sa/upstream-peer",
            absl::string_view(result.ptr, result.length));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamUriSanPeerCertEmpty) {
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> empty;
  ON_CALL(*ssl_info, uriSanPeerCertificate())
      .WillByDefault(testing::Return(absl::Span<const std::string>(empty)));
  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamUriSanPeerCertificate, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringUpstreamSslMissing) {
  // Upstream info exists but no SSL connection — all upstream TLS attributes should fail.
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamTlsVersion, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamSubjectPeerCertificate, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamSubjectLocalCertificate, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamSha256PeerCertificateDigest,
      &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeStringDownstreamSslMissing) {
  // No SSL connection set — all downstream TLS attributes should fail.
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionSubjectLocalCertificate, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionSha256PeerCertificateDigest,
      &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionDnsSanLocalCertificate, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionDnsSanPeerCertificate, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionUriSanLocalCertificate, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_ConnectionUriSanPeerCertificate, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeUpstreamRequestedServerName) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);
  envoy_dynamic_module_type_envoy_buffer string_result{};

  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamRequestedServerName, &string_result));

  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::string sni;
  ON_CALL(*ssl_info, sni()).WillByDefault(testing::ReturnRef(sni));
  stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamRequestedServerName, &string_result));

  sni = "upstream.example.com";
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamRequestedServerName, &string_result));
  EXPECT_EQ("upstream.example.com", absl::string_view(string_result.ptr, string_result.length));
  bool bool_result = false;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_bool(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamRequestedServerName, &bool_result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeUpstreamRequestedServerNameWithoutUpstreamInfo) {
  stream_info_.upstream_info_.reset();
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  envoy_dynamic_module_type_envoy_buffer string_result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_string(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamRequestedServerName, &string_result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntDestinationPort) {
  auto local_addr = Network::Address::InstanceConstSharedPtr{
      new Network::Address::Ipv4Instance("127.0.0.1", 8443)};
  stream_info_.downstream_connection_info_provider_->setLocalAddress(local_addr);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_DestinationPort, &result));
  EXPECT_EQ(8443u, result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntUpstreamPort) {
  auto remote_addr = Network::Address::InstanceConstSharedPtr{
      new Network::Address::Ipv4Instance("192.168.1.1", 80)};
  auto upstream_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  ON_CALL(*upstream_host, address()).WillByDefault(testing::Return(remote_addr));
  stream_info_.upstream_info_->setUpstreamHost(upstream_host);

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamPort, &result));
  EXPECT_EQ(80u, result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntUpstreamPortMissing) {
  stream_info_.upstream_info_->setUpstreamHost(Upstream::HostDescriptionConstSharedPtr{});

  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_UpstreamPort, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntResponseCodeNotSet) {
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  stream_info_.response_code_ = std::nullopt;
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_ResponseCode, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntRequestSizes) {
  stream_info_.protocol_ = Http::Protocol::Http11;
  stream_info_.bytes_received_ = 17;
  Http::TestRequestHeaderMapImpl request_headers{{"content-length", "0"}, {"x-test", "value"}};
  Http::TestRequestTrailerMapImpl request_trailers{{"x-trailer", "value"}};
  Formatter::Context log_context(&request_headers, nullptr, nullptr);
  log_context.setRequestTrailers(request_trailers);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 1;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_RequestSize, &result));
  EXPECT_EQ(17, result);

  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_RequestTotalSize, &result));
  EXPECT_EQ(17 + request_headers.byteSize() + request_trailers.byteSize(), result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntSizeFallbacks) {
  stream_info_.protocol_ = Http::Protocol::Http11;
  stream_info_.bytes_received_ = 23;
  stream_info_.bytes_sent_ = 29;
  Http::TestRequestHeaderMapImpl request_headers{{"x-test", "value"}};
  Formatter::Context log_context(&request_headers, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_RequestSize, &result));
  EXPECT_EQ(23, result);

  Formatter::Context no_headers(nullptr, nullptr, nullptr);
  env_ptr = createThreadLocalLogger(no_headers, stream_info_);
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_RequestSize, &result));
  EXPECT_EQ(23, result);
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_RequestTotalSize, &result));
  EXPECT_EQ(23, result);
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_ResponseTotalSize, &result));
  EXPECT_EQ(29, result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntRequestSizeIgnoresInvalidContentLength) {
  stream_info_.protocol_ = Http::Protocol::Http11;
  stream_info_.bytes_received_ = 23;
  Http::TestRequestHeaderMapImpl request_headers{{"content-length", "invalid"}};
  Formatter::Context log_context(&request_headers, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_RequestSize, &result));
  EXPECT_EQ(23, result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntResponseTotalSize) {
  stream_info_.protocol_ = Http::Protocol::Http11;
  stream_info_.bytes_sent_ = 29;
  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}, {"x-test", "value"}};
  Http::TestResponseTrailerMapImpl response_trailers{{"x-trailer", "value"}};
  Formatter::Context log_context(nullptr, &response_headers, &response_trailers);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_ResponseTotalSize, &result));
  EXPECT_EQ(29 + response_headers.byteSize() + response_trailers.byteSize(), result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntGrpcStatusPrecedence) {
  stream_info_.protocol_ = Http::Protocol::Http11;
  Http::TestResponseHeaderMapImpl response_headers{{"grpc-status", "3"}};
  Http::TestResponseTrailerMapImpl response_trailers{{"grpc-status", "7"}};
  Formatter::Context log_context(nullptr, &response_headers, &response_trailers);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_ResponseGrpcStatus, &result));
  EXPECT_EQ(7, result);

  Formatter::Context headers_only(nullptr, &response_headers, nullptr);
  env_ptr = createThreadLocalLogger(headers_only, stream_info_);
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_ResponseGrpcStatus, &result));
  EXPECT_EQ(3, result);
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeIntGrpcStatusFallbacks) {
  stream_info_.protocol_ = Http::Protocol::Http11;
  Formatter::Context log_context(nullptr, nullptr, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_ResponseGrpcStatus, &result));
  EXPECT_EQ(2, result);

  stream_info_.response_code_ = std::nullopt;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_attribute_int(
      env_ptr, envoy_dynamic_module_type_attribute_id_ResponseGrpcStatus, &result));
}

TEST_F(DynamicModuleAccessLogAbiTest, GetAttributeHttpIntsWithoutProtocol) {
  stream_info_.protocol_ = std::nullopt;
  Http::TestRequestHeaderMapImpl request_headers{{"content-length", "17"}};
  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  Formatter::Context log_context(&request_headers, &response_headers, nullptr);
  void* env_ptr = createThreadLocalLogger(log_context, stream_info_);

  uint64_t result = 0;
  for (const auto id : {envoy_dynamic_module_type_attribute_id_RequestSize,
                        envoy_dynamic_module_type_attribute_id_RequestTotalSize,
                        envoy_dynamic_module_type_attribute_id_ResponseGrpcStatus,
                        envoy_dynamic_module_type_attribute_id_ResponseTotalSize}) {
    EXPECT_FALSE(
        envoy_dynamic_module_callback_access_logger_get_attribute_int(env_ptr, id, &result));
  }
}

} // namespace
} // namespace DynamicModules
} // namespace AccessLoggers
} // namespace Extensions
} // namespace Envoy

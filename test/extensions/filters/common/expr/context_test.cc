#include "envoy/config/core/v3/base.pb.h"

#include "source/common/network/address_impl.h"
#include "source/common/network/filter_state_dst_address.h"
#include "source/common/network/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/extensions/filters/common/expr/cel_state.h"
#include "source/extensions/filters/common/expr/context.h"

#include "test/mocks/local_info/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/upstream/host.h"
#include "test/test_common/environment.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/time/time.h"
#include "flatbuffers/idl.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace Expr {
namespace {

constexpr absl::string_view Undefined = "undefined";

TEST(Context, EmptyHeadersAttributes) {
  Protobuf::Arena arena;
  HeadersWrapper<Http::RequestHeaderMap> headers(arena, nullptr);
  auto header = headers[CelValue::CreateStringView(Referer)];
  EXPECT_FALSE(header.has_value());
  EXPECT_EQ(0, headers.size());
  EXPECT_TRUE(headers.empty());
  EXPECT_OK(headers.ListKeys());
  EXPECT_EQ(0, headers.ListKeys().value()->size());
}

TEST(Context, InvalidRequest) {
  Http::TestRequestHeaderMapImpl header_map{{"referer", "dogs.com"}};
  Protobuf::Arena arena;
  HeadersWrapper<Http::RequestHeaderMap> headers(arena, &header_map);
  auto header = headers[CelValue::CreateStringView("referer\n")];
  EXPECT_FALSE(header.has_value());
}

TEST(Context, RequestAttributes) {
  NiceMock<StreamInfo::MockStreamInfo> info;
  NiceMock<StreamInfo::MockStreamInfo> empty_info;
  Http::TestRequestHeaderMapImpl header_map{
      {":method", "POST"},           {":scheme", "http"},      {":path", "/meow?yes=1"},
      {":authority", "kittens.com"}, {"referer", "dogs.com"},  {"user-agent", "envoy-mobile"},
      {"content-length", "10"},      {"x-request-id", "blah"}, {"double-header", "foo"},
      {"double-header", "bar"}};
  Protobuf::Arena arena;
  RequestWrapper request(arena, &header_map, info);
  RequestWrapper empty_request(arena, nullptr, empty_info);

  EXPECT_CALL(info, bytesReceived()).WillRepeatedly(Return(10));
  // "2018-04-03T23:06:09.123Z".
  const SystemTime start_time(std::chrono::milliseconds(1522796769123));
  EXPECT_CALL(info, startTime()).WillRepeatedly(Return(start_time));
  std::optional<std::chrono::nanoseconds> dur = std::chrono::nanoseconds(15000000);
  EXPECT_CALL(info, requestComplete()).WillRepeatedly(Return(dur));
  EXPECT_CALL(info, protocol()).WillRepeatedly(Return(Http::Protocol::Http2));

  {
    auto value = request[CelValue::CreateStringView(Undefined)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = request[CelValue::CreateInt64(13)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = request[CelValue::CreateStringView(Scheme)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("http", value.value().StringOrDie().value());
  }

  {
    auto value = empty_request[CelValue::CreateStringView(Scheme)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = request[CelValue::CreateStringView(Host)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("kittens.com", value.value().StringOrDie().value());
  }

  {
    auto value = request[CelValue::CreateStringView(Path)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("/meow?yes=1", value.value().StringOrDie().value());
  }

  {
    auto value = request[CelValue::CreateStringView(UrlPath)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("/meow", value.value().StringOrDie().value());
  }

  {
    auto value = request[CelValue::CreateStringView(Query)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("yes=1", value.value().StringOrDie().value());
  }

  {
    auto value = request[CelValue::CreateStringView(Method)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("POST", value.value().StringOrDie().value());
  }

  {
    auto value = request[CelValue::CreateStringView(Referer)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("dogs.com", value.value().StringOrDie().value());
  }

  {
    auto value = request[CelValue::CreateStringView(UserAgent)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("envoy-mobile", value.value().StringOrDie().value());
  }

  {
    auto value = request[CelValue::CreateStringView(ID)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("blah", value.value().StringOrDie().value());
  }

  {
    auto value = request[CelValue::CreateStringView(Size)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(10, value.value().Int64OrDie());
  }

  {
    auto value = request[CelValue::CreateStringView(TotalSize)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    // this includes the headers size
    EXPECT_EQ(170, value.value().Int64OrDie());
  }

  {
    auto value = empty_request[CelValue::CreateStringView(TotalSize)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    // this includes the headers size
    EXPECT_EQ(0, value.value().Int64OrDie());
  }

  {
    auto value = request[CelValue::CreateStringView(Time)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsTimestamp());
    EXPECT_EQ("2018-04-03T23:06:09.123+00:00", absl::FormatTime(value.value().TimestampOrDie()));
  }

  {
    auto value = request[CelValue::CreateStringView(HeadersBytes)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    // this equals to total_size-size
    EXPECT_EQ(160, value.value().Int64OrDie());
  }

  {
    auto value = request[CelValue::CreateStringView(Headers)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsMap());
    auto& map = *value.value().MapOrDie();
    EXPECT_FALSE(map.empty());
    EXPECT_EQ(9, map.size());
    EXPECT_OK(map.ListKeys());
    EXPECT_EQ(9, map.ListKeys().value()->size());

    auto header = map[CelValue::CreateStringView(Referer)];
    EXPECT_TRUE(header.has_value());
    ASSERT_TRUE(header.value().IsString());
    EXPECT_EQ("dogs.com", header.value().StringOrDie().value());

    auto header2 = map[CelValue::CreateStringView("double-header")];
    EXPECT_TRUE(header2.has_value());
    ASSERT_TRUE(header2.value().IsString());
    EXPECT_EQ("foo,bar", header2.value().StringOrDie().value());
  }

  {
    auto value = request[CelValue::CreateStringView(Duration)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsDuration());
    EXPECT_EQ("15ms", absl::FormatDuration(value.value().DurationOrDie()));
  }

  {
    auto value = empty_request[CelValue::CreateStringView(Duration)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = request[CelValue::CreateStringView(Protocol)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("HTTP/2", value.value().StringOrDie().value());
  }

  {
    auto value = empty_request[CelValue::CreateStringView(Protocol)];
    EXPECT_FALSE(value.has_value());
  }

  {
    Http::TestRequestHeaderMapImpl invalid_length_headers{
        {":method", "POST"},
        {":scheme", "http"},
        {":path", "/meow?yes=1"},
        {":authority", "kittens.com"},
        {"content-length", "invalid"} // Invalid content length value
    };
    RequestWrapper invalid_request(arena, &invalid_length_headers, info);
    auto value = invalid_request[CelValue::CreateStringView(Size)];
    EXPECT_FALSE(value.has_value());
  }
}

TEST(Context, HeadersValueList) {
  Http::TestRequestHeaderMapImpl header_map{
      {":method", "POST"},          {"referer", "dogs.com"},
      {"double-header", "foo"},     {"double-header", "bar"},
      {"csv-header", "a, b , , c"}, {"mixed-header", "x, y"},
      {"mixed-header", "z"},        {"x-empty", ""},
      {"x-commas-only", " , , "},   {"cookie", "a=1; b=2; c=3"},
  };
  Protobuf::Arena arena;
  HeadersWrapper<Http::RequestHeaderMap> headers(arena, &header_map);
  HeadersWrapper<Http::RequestHeaderMap> empty_headers(arena, nullptr);

  {
    const auto* values = headers.valueList(arena, "double-header");
    ASSERT_NE(values, nullptr);
    ASSERT_EQ(2, values->size());
    EXPECT_EQ("foo", (*values)[0].StringOrDie().value());
    EXPECT_EQ("bar", (*values)[1].StringOrDie().value());
  }

  {
    const auto* values = headers.valueList(arena, "DOUBLE-HEADER");
    ASSERT_NE(values, nullptr);
    ASSERT_EQ(2, values->size());
    EXPECT_EQ("foo", (*values)[0].StringOrDie().value());
    EXPECT_EQ("bar", (*values)[1].StringOrDie().value());
  }

  {
    const auto* values = headers.valueList(arena, "referer");
    ASSERT_NE(values, nullptr);
    ASSERT_EQ(1, values->size());
    EXPECT_EQ("dogs.com", (*values)[0].StringOrDie().value());
  }

  {
    const auto* values = headers.valueList(arena, ":method");
    ASSERT_NE(values, nullptr);
    ASSERT_EQ(1, values->size());
    EXPECT_EQ("POST", (*values)[0].StringOrDie().value());
  }

  {
    const auto* values = headers.valueList(arena, "csv-header");
    ASSERT_NE(values, nullptr);
    ASSERT_EQ(3, values->size());
    EXPECT_EQ("a", (*values)[0].StringOrDie().value());
    EXPECT_EQ("b", (*values)[1].StringOrDie().value());
    EXPECT_EQ("c", (*values)[2].StringOrDie().value());
  }

  {
    const auto* values = headers.valueList(arena, "mixed-header");
    ASSERT_NE(values, nullptr);
    ASSERT_EQ(3, values->size());
    EXPECT_EQ("x", (*values)[0].StringOrDie().value());
    EXPECT_EQ("y", (*values)[1].StringOrDie().value());
    EXPECT_EQ("z", (*values)[2].StringOrDie().value());
  }

  {
    const auto* values = headers.valueList(arena, "x-empty");
    ASSERT_NE(values, nullptr);
    EXPECT_EQ(0, values->size());
  }

  {
    const auto* values = headers.valueList(arena, "x-commas-only");
    ASSERT_NE(values, nullptr);
    EXPECT_EQ(0, values->size());
  }

  {
    const auto* values = headers.valueList(arena, Undefined);
    ASSERT_NE(values, nullptr);
    EXPECT_EQ(0, values->size());
  }

  {
    const auto* values = headers.valueList(arena, "");
    ASSERT_NE(values, nullptr);
    EXPECT_EQ(0, values->size());
  }

  {
    const auto* values = headers.valueList(arena, "referer\n");
    ASSERT_NE(values, nullptr);
    EXPECT_EQ(0, values->size());
  }

  {
    const auto* values = headers.valueList(arena, ":");
    ASSERT_NE(values, nullptr);
    EXPECT_EQ(0, values->size());
  }

  {
    const auto* values = headers.valueList(arena, absl::string_view("bad\0name", 8));
    ASSERT_NE(values, nullptr);
    EXPECT_EQ(0, values->size());
  }

  {
    const auto* values = empty_headers.valueList(arena, "referer");
    ASSERT_NE(values, nullptr);
    EXPECT_EQ(0, values->size());
  }

  // Semicolon-delimited Cookie header is not split into individual cookies.
  {
    const auto* values = headers.valueList(arena, "Cookie");
    ASSERT_NE(values, nullptr);
    ASSERT_EQ(1, values->size());
    EXPECT_EQ("a=1; b=2; c=3", (*values)[0].StringOrDie().value());
  }

  {
    Http::TestResponseHeaderMapImpl response_header_map{{"list", "a=1"}, {"list", "b=2"}};
    HeadersWrapper<Http::ResponseHeaderMap> response_headers(arena, &response_header_map);
    const auto* values = response_headers.valueList(arena, "list");
    ASSERT_NE(values, nullptr);
    ASSERT_EQ(2, values->size());
    EXPECT_EQ("a=1", (*values)[0].StringOrDie().value());
    EXPECT_EQ("b=2", (*values)[1].StringOrDie().value());
  }

  {
    Http::TestRequestTrailerMapImpl request_trailer_map{{"x-req-tr", "t1"}, {"x-req-tr", "t2"}};
    HeadersWrapper<Http::RequestTrailerMap> request_trailers(arena, &request_trailer_map);
    const auto* values = request_trailers.valueList(arena, "x-req-tr");
    ASSERT_NE(values, nullptr);
    ASSERT_EQ(2, values->size());
    EXPECT_EQ("t1", (*values)[0].StringOrDie().value());
    EXPECT_EQ("t2", (*values)[1].StringOrDie().value());
  }

  {
    Http::TestResponseTrailerMapImpl response_trailer_map{{"x-resp-tr", "r1"}, {"x-resp-tr", "r2"}};
    HeadersWrapper<Http::ResponseTrailerMap> response_trailers(arena, &response_trailer_map);
    const auto* values = response_trailers.valueList(arena, "x-resp-tr");
    ASSERT_NE(values, nullptr);
    ASSERT_EQ(2, values->size());
    EXPECT_EQ("r1", (*values)[0].StringOrDie().value());
    EXPECT_EQ("r2", (*values)[1].StringOrDie().value());
  }
}

TEST(Context, RequestAttributesNoHeaders) {
  NiceMock<StreamInfo::MockStreamInfo> info;
  Http::TestRequestHeaderMapImpl header_map{};
  Protobuf::Arena arena;
  RequestWrapper request(arena, &header_map, info);

  EXPECT_CALL(info, bytesReceived()).WillRepeatedly(Return(10));

  {
    auto value = request[CelValue::CreateStringView(UrlPath)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("", value.value().StringOrDie().value());
  }

  {
    auto value = request[CelValue::CreateStringView(Query)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("", value.value().StringOrDie().value());
  }
}

TEST(Context, RequestFallbackAttributes) {
  NiceMock<StreamInfo::MockStreamInfo> info;
  Http::TestRequestHeaderMapImpl header_map{
      {":method", "POST"},
      {":scheme", "http"},
      {":path", "/meow"},
  };
  Protobuf::Arena arena;
  RequestWrapper request(arena, &header_map, info);

  EXPECT_CALL(info, bytesReceived()).WillRepeatedly(Return(10));

  {
    auto value = request[CelValue::CreateStringView(Size)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(10, value.value().Int64OrDie());
  }

  {
    auto value = request[CelValue::CreateStringView(UrlPath)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("/meow", value.value().StringOrDie().value());
  }

  {
    auto value = request[CelValue::CreateStringView(Query)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("", value.value().StringOrDie().value());
  }
}

TEST(Context, RequestPathFragment) {
  NiceMock<StreamInfo::MockStreamInfo> info;
  Http::TestRequestHeaderMapImpl header_map{
      {":method", "POST"},
      {":scheme", "http"},
      {":path", "/meow?page=1&item=3#heading"},
  };
  Protobuf::Arena arena;
  RequestWrapper request(arena, &header_map, info);
  {
    auto value = request[CelValue::CreateStringView(Query)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("page=1&item=3", value.value().StringOrDie().value());
  }
}

TEST(Context, ResponseAttributes) {
  NiceMock<StreamInfo::MockStreamInfo> info;
  NiceMock<StreamInfo::MockStreamInfo> empty_info;
  const std::string header_name = "test-header";
  const std::string trailer_name = "test-trailer";
  const std::string grpc_status = "grpc-status";
  Http::TestResponseHeaderMapImpl header_map{{header_name, "a"}};
  Http::TestResponseTrailerMapImpl trailer_map{{trailer_name, "b"}, {grpc_status, "8"}};
  Protobuf::Arena arena;
  ResponseWrapper response(arena, &header_map, &trailer_map, info);
  ResponseWrapper empty_response(arena, nullptr, nullptr, empty_info);
  UpstreamWrapper upstream(arena, info);

  EXPECT_CALL(info, responseCode()).WillRepeatedly(Return(404));
  EXPECT_CALL(info, bytesSent()).WillRepeatedly(Return(123));
  EXPECT_CALL(info, legacyResponseFlags()).WillRepeatedly(Return(0x1));

  auto cx_pool_start_time = MonotonicTime(std::chrono::nanoseconds(10000000));
  MockTimeSystem time_system;
  EXPECT_CALL(time_system, monotonicTime)
      .WillOnce(Return(MonotonicTime(std::chrono::nanoseconds(25000000))));

  const std::optional<std::string> code_details = "unauthorized";
  EXPECT_CALL(info, responseCodeDetails()).WillRepeatedly(ReturnRef(code_details));

  {
    auto value = response[CelValue::CreateStringView(Undefined)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = response[CelValue::CreateInt64(13)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = response[CelValue::CreateStringView(Size)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(123, value.value().Int64OrDie());
  }

  {
    auto value = response[CelValue::CreateStringView(TotalSize)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(160, value.value().Int64OrDie());
  }

  {
    auto value = empty_response[CelValue::CreateStringView(TotalSize)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(0, value.value().Int64OrDie());
  }

  {
    auto value = response[CelValue::CreateStringView(Code)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(404, value.value().Int64OrDie());
  }

  {
    auto value = response[CelValue::CreateStringView(CodeDetails)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(code_details.value(), value.value().StringOrDie().value());
  }

  {
    auto value = response[CelValue::CreateStringView(HeadersBytes)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    // this equals to total_size-size
    EXPECT_EQ(12, value.value().Int64OrDie());
  }

  {
    auto value = response[CelValue::CreateStringView(Headers)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsMap());
    auto& map = *value.value().MapOrDie();
    EXPECT_FALSE(map.empty());
    EXPECT_EQ(1, map.size());

    auto header = map[CelValue::CreateStringView(header_name)];
    EXPECT_TRUE(header.has_value());
    ASSERT_TRUE(header.value().IsString());
    EXPECT_EQ("a", header.value().StringOrDie().value());

    auto missing = map[CelValue::CreateStringView(Undefined)];
    EXPECT_FALSE(missing.has_value());
  }

  {
    auto value = response[CelValue::CreateStringView(Trailers)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsMap());
    auto& map = *value.value().MapOrDie();
    EXPECT_FALSE(map.empty());
    EXPECT_EQ(2, map.size());

    auto header = map[CelValue::CreateString(&trailer_name)];
    EXPECT_TRUE(header.has_value());
    ASSERT_TRUE(header.value().IsString());
    EXPECT_EQ("b", header.value().StringOrDie().value());
  }

  {
    auto value = response[CelValue::CreateStringView(Flags)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(0x1, value.value().Int64OrDie());
  }

  {
    auto value = response[CelValue::CreateStringView(GrpcStatus)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(0x8, value.value().Int64OrDie());
  }

  {
    auto value = empty_response[CelValue::CreateStringView(GrpcStatus)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = empty_response[CelValue::CreateStringView(Code)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = empty_response[CelValue::CreateStringView(CodeDetails)];
    EXPECT_FALSE(value.has_value());
  }

  {
    info.setUpstreamInfo(std::make_shared<StreamInfo::UpstreamInfoImpl>());
    StreamInfo::UpstreamTiming& upstream_timing = info.upstreamInfo()->upstreamTiming();
    upstream_timing.onFirstUpstreamTxByteSent(info.timeSource());
    upstream_timing.onLastUpstreamRxByteReceived(info.timeSource());
    EXPECT_TRUE(response[CelValue::CreateStringView(BackendLatency)].has_value());
  }

  {
    info.setUpstreamInfo(std::make_shared<StreamInfo::UpstreamInfoImpl>());
    StreamInfo::UpstreamTiming& upstream_timing = info.upstreamInfo()->upstreamTiming();
    upstream_timing.recordConnectionPoolCallbackLatency(cx_pool_start_time, time_system);
    auto value = upstream[CelValue::CreateStringView(UpstreamConnectionPoolReadyDuration)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsDuration());
    EXPECT_EQ("15ms", absl::FormatDuration(value.value().DurationOrDie()));
  }

  {
    Http::TestResponseHeaderMapImpl header_map{{header_name, "a"}, {grpc_status, "7"}};
    Http::TestResponseTrailerMapImpl trailer_map{{trailer_name, "b"}};
    Protobuf::Arena arena;
    ResponseWrapper response_header_status(arena, &header_map, &trailer_map, info);
    auto value = response_header_status[CelValue::CreateStringView(GrpcStatus)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(0x7, value.value().Int64OrDie());
  }
  {
    Http::TestResponseHeaderMapImpl header_map{{header_name, "a"}};
    Http::TestResponseTrailerMapImpl trailer_map{{trailer_name, "b"}};
    Protobuf::Arena arena;
    ResponseWrapper response_no_status(arena, &header_map, &trailer_map, info);
    auto value = response_no_status[CelValue::CreateStringView(GrpcStatus)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(0xc, value.value().Int64OrDie()); // http:404 -> grpc:12
  }
  {
    NiceMock<StreamInfo::MockStreamInfo> info_without_code;
    Http::TestResponseHeaderMapImpl header_map{{header_name, "a"}};
    Http::TestResponseTrailerMapImpl trailer_map{{trailer_name, "b"}};
    Protobuf::Arena arena;
    ResponseWrapper response_no_status(arena, &header_map, &trailer_map, info_without_code);
    auto value = response_no_status[CelValue::CreateStringView(GrpcStatus)];
    EXPECT_FALSE(value.has_value());
  }
}

TEST(Context, ConnectionFallbackAttributes) {
  NiceMock<StreamInfo::MockStreamInfo> info;
  Protobuf::Arena arena;
  ConnectionWrapper connection(arena, info);
  UpstreamWrapper upstream(arena, info);
  {
    auto value = connection[CelValue::CreateStringView(Undefined)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = connection[CelValue::CreateStringView(ID)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(Undefined)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = upstream[CelValue::CreateInt64(1)];
    EXPECT_FALSE(value.has_value());
  }
}

TEST(Context, ConnectionPeerCertificateNotValidated) {
  // Presented but not validated (e.g. ACCEPT_UNTRUSTED): mtls=true, peer_certificate_valid=false.
  NiceMock<StreamInfo::MockStreamInfo> info;
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  info.downstream_connection_info_provider_->setSslConnection(ssl_info);
  EXPECT_CALL(*ssl_info, peerCertificatePresented()).WillRepeatedly(Return(true));
  EXPECT_CALL(*ssl_info, peerCertificateValidated()).WillRepeatedly(Return(false));

  Protobuf::Arena arena;
  ConnectionWrapper connection(arena, info);

  {
    auto value = connection[CelValue::CreateStringView(MTLS)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsBool());
    EXPECT_TRUE(value.value().BoolOrDie());
  }

  {
    auto value = connection[CelValue::CreateStringView(PeerCertificateValid)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsBool());
    EXPECT_FALSE(value.value().BoolOrDie());
  }
}

TEST(Context, ConnectionAttributes) {
  NiceMock<StreamInfo::MockStreamInfo> info;
  std::shared_ptr<NiceMock<Upstream::MockClusterInfo>> cluster_info(
      new NiceMock<Upstream::MockClusterInfo>());
  info.upstream_cluster_info_ = cluster_info;
  std::shared_ptr<NiceMock<Envoy::Upstream::MockHostDescription>> upstream_host(
      new NiceMock<Envoy::Upstream::MockHostDescription>());
  auto downstream_ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  auto upstream_ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  Protobuf::Arena arena;
  ConnectionWrapper connection(arena, info);
  UpstreamWrapper upstream(arena, info);
  PeerWrapper source(arena, info, false);
  PeerWrapper destination(arena, info, true);

  Network::Address::InstanceConstSharedPtr local =
      Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 123, false);
  Network::Address::InstanceConstSharedPtr remote =
      Network::Utility::parseInternetAddressNoThrow("10.20.30.40", 456, false);
  Network::Address::InstanceConstSharedPtr upstream_address =
      Network::Utility::parseInternetAddressNoThrow("10.1.2.3", 679, false);
  Network::Address::InstanceConstSharedPtr upstream_local_address =
      Network::Utility::parseInternetAddressNoThrow("10.1.2.3", 1000, false);
  ::envoy::config::core::v3::Locality upstream_locality;
  upstream_locality.set_region("upstream_locality_region");
  upstream_locality.set_zone("upstream_locality_zone");
  upstream_locality.set_sub_zone("upstream_locality_sub_zone");
  const std::string sni_name = "kittens.com";
  info.downstream_connection_info_provider_->setLocalAddress(local);
  info.downstream_connection_info_provider_->setRemoteAddress(remote);
  info.downstream_connection_info_provider_->setRequestedServerName(sni_name);
  info.downstream_connection_info_provider_->setSslConnection(downstream_ssl_info);
  const std::string upstream_transport_failure_reason = "ConnectionTermination";
  info.upstreamInfo()->setUpstreamSslConnection(upstream_ssl_info);
  info.upstreamInfo()->setUpstreamHost(upstream_host);
  info.upstreamInfo()->setUpstreamLocalAddress(upstream_local_address);
  info.upstreamInfo()->setUpstreamTransportFailureReason(upstream_transport_failure_reason);
  EXPECT_CALL(info, connectionID()).WillRepeatedly(Return(123));
  info.downstream_connection_info_provider_->setConnectionID(123);
  const std::optional<std::string> connection_termination_details = "unauthorized";
  EXPECT_CALL(info, connectionTerminationDetails())
      .WillRepeatedly(ReturnRef(connection_termination_details));
  const std::string downstream_transport_failure_reason = "TlsError";
  info.setDownstreamTransportFailureReason(downstream_transport_failure_reason);
  const uint32_t upstream_request_attempt_count = 3;
  info.setAttemptCount(upstream_request_attempt_count);

  EXPECT_CALL(*downstream_ssl_info, peerCertificatePresented()).WillRepeatedly(Return(true));
  EXPECT_CALL(*upstream_ssl_info, peerCertificatePresented()).WillRepeatedly(Return(true));
  EXPECT_CALL(*downstream_ssl_info, peerCertificateValidated()).WillRepeatedly(Return(true));
  EXPECT_CALL(*upstream_host, address()).WillRepeatedly(Return(upstream_address));
  EXPECT_CALL(*upstream_host, locality()).WillRepeatedly(ReturnRef(upstream_locality));

  const std::string tls_version = "TLSv1";
  EXPECT_CALL(*downstream_ssl_info, tlsVersion()).WillRepeatedly(ReturnRef(tls_version));
  EXPECT_CALL(*upstream_ssl_info, tlsVersion()).WillRepeatedly(ReturnRef(tls_version));
  std::vector<std::string> dns_sans_peer = {"www.peer.com"};
  EXPECT_CALL(*downstream_ssl_info, dnsSansPeerCertificate()).WillRepeatedly(Return(dns_sans_peer));
  EXPECT_CALL(*upstream_ssl_info, dnsSansPeerCertificate()).WillRepeatedly(Return(dns_sans_peer));
  std::vector<std::string> dns_sans_local = {"www.local.com"};
  EXPECT_CALL(*downstream_ssl_info, dnsSansLocalCertificate())
      .WillRepeatedly(Return(dns_sans_local));
  EXPECT_CALL(*upstream_ssl_info, dnsSansLocalCertificate()).WillRepeatedly(Return(dns_sans_local));
  std::vector<std::string> uri_sans_peer = {"www.peer.com/uri"};
  EXPECT_CALL(*downstream_ssl_info, uriSanPeerCertificate()).WillRepeatedly(Return(uri_sans_peer));
  EXPECT_CALL(*upstream_ssl_info, uriSanPeerCertificate()).WillRepeatedly(Return(uri_sans_peer));
  std::vector<std::string> uri_sans_local = {"www.local.com/uri"};
  EXPECT_CALL(*downstream_ssl_info, uriSanLocalCertificate())
      .WillRepeatedly(Return(uri_sans_local));
  EXPECT_CALL(*upstream_ssl_info, uriSanLocalCertificate()).WillRepeatedly(Return(uri_sans_local));
  const std::string subject_local = "local.com";
  EXPECT_CALL(*downstream_ssl_info, subjectLocalCertificate())
      .WillRepeatedly(ReturnRef(subject_local));
  EXPECT_CALL(*upstream_ssl_info, subjectLocalCertificate())
      .WillRepeatedly(ReturnRef(subject_local));
  const std::string subject_peer = "peer.com";
  EXPECT_CALL(*downstream_ssl_info, subjectPeerCertificate())
      .WillRepeatedly(ReturnRef(subject_peer));
  EXPECT_CALL(*upstream_ssl_info, subjectPeerCertificate()).WillRepeatedly(ReturnRef(subject_peer));
  const std::string peer_certificate_digest = "c58ccaf8e9276ebd095652e56e89c7d56e92e6c0";
  EXPECT_CALL(*downstream_ssl_info, sha256PeerCertificateDigest())
      .WillRepeatedly(ReturnRef(peer_certificate_digest));
  EXPECT_CALL(*upstream_ssl_info, sha256PeerCertificateDigest())
      .WillRepeatedly(ReturnRef(peer_certificate_digest));
  const std::string peer_cert_pem =
      "-----BEGIN CERTIFICATE-----\n"
      "MIIEoTCCA4mgAwIBAgIUQRkh3sY/JN5+tu5NX3Tbyx0Y8mIwDQYJKoZIhvcNAQEL\n"
      "BQAwdjELMAkGA1UEBhMCVVMxEzARBgNVBAgMCkNhbGlmb3JuaWExFjAUBgNVBAcM\n"
      "DVNhbiBGcmFuY2lzY28xDTALBgNVBAoMBEx5ZnQxGTAXBgNVBAsMEEx5ZnQgRW5n\n"
      "aW5lZXJpbmcxEDAOBgNVBAMMB1Rlc3QgQ0EwHhcNMjQwNDA4MTA0MjUzWhcNMjYw\n"
      "NDA4MTA0MjUzWjCBqDELMAkGA1UEBhMCVVMxEzARBgNVBAgMCkNhbGlmb3JuaWEx\n"
      "FjAUBgNVBAcMDVNhbiBGcmFuY2lzY28xDTALBgNVBAoMBEx5ZnQxGTAXBgNVBAsM\n"
      "EEx5ZnQgRW5naW5lZXJpbmcxGzAZBgNVBAMMElRlc3QgRnJvbnRlbmQgVGVhbTEl\n"
      "MCMGCSqGSIb3DQEJARYWZnJvbnRlbmQtdGVhbUBseWZ0LmNvbTCCASIwDQYJKoZI\n"
      "hvcNAQEBBQADggEPADCCAQoCggEBAKfEnhbPuNbkPue6HWQS6TJK48my/JEh+3vb\n"
      "HVjiaMKe9ERxXW19xfFXHBCaB4dRrVTxrKlS3XivQkTck1P99s2YkCvDYUns9B4o\n"
      "mUnjj/mdVL0OPgdu5mfAmgKB5BqD2psSt117FzIT9AnXQ80pSpQHmDrC5ZSEYkqb\n"
      "FAOU5QTp7AA5NJMB7ZKbgjeohehLwG92G8tk4ARgB1M/615sVdz3vlbOsa4VLDKS\n"
      "UbgnGRNiQoVFzSUHQhb6cl+/hDtW2q5nBGiHW3zeYIdCM718XUPlOnOj45Y+2E0d\n"
      "XVM3txLXJ0huWylitiCtK0jBpy7kSI7Ubcaw1LhWuYrwO6S8bdECAwEAAaOB8zCB\n"
      "8DAMBgNVHRMBAf8EAjAAMAsGA1UdDwQEAwIF4DAdBgNVHSUEFjAUBggrBgEFBQcD\n"
      "AgYIKwYBBQUHAwEwdAYDVR0RBG0wa4Yfc3BpZmZlOi8vbHlmdC5jb20vZnJvbnRl\n"
      "bmQtdGVhbYYYaHR0cDovL2Zyb250ZW5kLmx5ZnQuY29tgghseWZ0LmNvbYIMd3d3\n"
      "Lmx5ZnQuY29thwQBAgMEhxAAAAABAAIAAwAAAAAAAAAEMB0GA1UdDgQWBBSS/zHJ\n"
      "9Mtc3XtVgk7+VxF6kS1YDDAfBgNVHSMEGDAWgBQZ/nNEIOqmw8nxkUzZNY87irkj\n"
      "AgDANBgkqhkiG9w0BAQsFAAOCAQEAnYBoTWYkhMMsr10lagEJOPMHK9EIz/h/W8Rc\n"
      "r9DhREZA1+uEQrsFpzsqHhDqDEhjjmakU14VeNmTpZ+HUvDFY3YaAoZnXFYmg/6+\n"
      "jtxLkzRjjtCIaEHRiiIS7xMw8wyhMcmoQY9mQNbyWonIVpykvYFf0h5fVo11BAv7\n"
      "ELUKZeCqFJBifLdfME0cIub/PhoJfk/hM6X2lRUUe2wvtOP8Vd9wHfrzktJysSLI\n"
      "TwHES7ftFo9+vYn5qM27PGW9TWPvCF2EFiUziqAoaZkP5YwiFEIY2N9uRFliXm1/\n"
      "Jg3xZwtsjs+9jsVHQqKSUHivUR3s7NenUF8s3bOMtqkccaVcww==\n"
      "-----END CERTIFICATE-----";
  EXPECT_CALL(*downstream_ssl_info, pemEncodedPeerCertificate())
      .WillRepeatedly(ReturnRef(peer_cert_pem));
  EXPECT_CALL(*upstream_ssl_info, pemEncodedPeerCertificate())
      .WillRepeatedly(ReturnRef(peer_cert_pem));

  {
    auto value = connection[CelValue::CreateStringView(Undefined)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = connection[CelValue::CreateInt64(13)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = source[CelValue::CreateStringView(Undefined)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = source[CelValue::CreateInt64(13)];
    EXPECT_FALSE(value.has_value());
  }

  {
    auto value = destination[CelValue::CreateStringView(Address)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("1.2.3.4:123", value.value().StringOrDie().value());
  }

  {
    auto value = destination[CelValue::CreateStringView(Port)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(123, value.value().Int64OrDie());
  }

  {
    auto value = source[CelValue::CreateStringView(Address)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("10.20.30.40:456", value.value().StringOrDie().value());
  }

  {
    auto value = source[CelValue::CreateStringView(Port)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(456, value.value().Int64OrDie());
  }

  {
    auto value = upstream[CelValue::CreateStringView(Address)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("10.1.2.3:679", value.value().StringOrDie().value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(Port)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(679, value.value().Int64OrDie());
  }

  {
    auto value = connection[CelValue::CreateStringView(MTLS)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsBool());
    EXPECT_TRUE(value.value().BoolOrDie());
  }

  {
    auto value = connection[CelValue::CreateStringView(PeerCertificateValid)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsBool());
    EXPECT_TRUE(value.value().BoolOrDie());
  }

  {
    auto value = connection[CelValue::CreateStringView(RequestedServerName)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(sni_name, value.value().StringOrDie().value());
  }

  {
    auto value = connection[CelValue::CreateStringView(TLSVersion)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(tls_version, value.value().StringOrDie().value());
  }

  {
    auto value = connection[CelValue::CreateStringView(DNSSanLocalCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(dns_sans_local[0], value.value().StringOrDie().value());
  }

  {
    auto value = connection[CelValue::CreateStringView(DNSSanPeerCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(dns_sans_peer[0], value.value().StringOrDie().value());
  }

  {
    auto value = connection[CelValue::CreateStringView(URISanLocalCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(uri_sans_local[0], value.value().StringOrDie().value());
  }

  {
    auto value = connection[CelValue::CreateStringView(URISanPeerCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(uri_sans_peer[0], value.value().StringOrDie().value());
  }

  {
    auto value = connection[CelValue::CreateStringView(SubjectLocalCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(subject_local, value.value().StringOrDie().value());
  }

  {
    auto value = connection[CelValue::CreateStringView(SubjectPeerCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(subject_peer, value.value().StringOrDie().value());
  }

  {
    auto value = connection[CelValue::CreateStringView(SHA256PeerCertificateDigest)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(peer_certificate_digest, value.value().StringOrDie().value());
  }

  {
    auto value = connection[CelValue::CreateStringView(PeerCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(peer_cert_pem, value.value().StringOrDie().value());
  }

  {
    auto value = connection[CelValue::CreateStringView(ID)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsUint64());
    EXPECT_EQ(123, value.value().Uint64OrDie());
  }

  {
    auto value = connection[CelValue::CreateStringView(ConnectionTerminationDetails)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(connection_termination_details.value(), value.value().StringOrDie().value());
  }

  {
    auto value = connection[CelValue::CreateStringView(DownstreamTransportFailureReason)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(downstream_transport_failure_reason, value.value().StringOrDie().value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(UpstreamRequestAttemptCount)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsUint64());
    EXPECT_EQ(upstream_request_attempt_count, value.value().Uint64OrDie());
  }

  {
    auto value = upstream[CelValue::CreateStringView(TLSVersion)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(tls_version, value.value().StringOrDie().value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(DNSSanLocalCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(dns_sans_local[0], value.value().StringOrDie().value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(DNSSanPeerCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(dns_sans_peer[0], value.value().StringOrDie().value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(URISanLocalCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(uri_sans_local[0], value.value().StringOrDie().value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(URISanPeerCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(uri_sans_peer[0], value.value().StringOrDie().value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(SubjectLocalCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(subject_local, value.value().StringOrDie().value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(SubjectPeerCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(subject_peer, value.value().StringOrDie().value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(SHA256PeerCertificateDigest)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(peer_certificate_digest, value.value().StringOrDie().value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(PeerCertificate)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(peer_cert_pem, value.value().StringOrDie().value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(UpstreamLocalAddress)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(upstream_local_address->asStringView(), value.value().StringOrDie().value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(UpstreamTransportFailureReason)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(upstream_transport_failure_reason, value.value().StringOrDie().value());
  }

  {
    auto value = upstream[CelValue::CreateStringView(UpstreamLocality)];
    ASSERT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsMessage());
    EXPECT_TRUE(Protobuf::util::MessageDifferencer::Equals(*value.value().MessageOrDie(),
                                                           upstream_locality));
  }

  {
    cluster_info->endpoint_stats_.membership_total_.set(1);
    auto value = upstream[CelValue::CreateStringView(UpstreamNumEndpoints)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsUint64());
    EXPECT_EQ(1, value.value().Uint64OrDie());
  }

  {
    cluster_info->endpoint_stats_.membership_total_.set(0);
    auto value = upstream[CelValue::CreateStringView(UpstreamNumEndpoints)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsUint64());
    EXPECT_EQ(0, value.value().Uint64OrDie());
  }

  {
    info.upstream_cluster_info_ = nullptr;
    auto value = upstream[CelValue::CreateStringView(UpstreamNumEndpoints)];
    EXPECT_FALSE(value.has_value());
  }
}

TEST(Context, FilterStateAttributes) {
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::FilterChain);
  Protobuf::Arena arena;
  FilterStateWrapper wrapper(arena, filter_state);
  auto status_or = wrapper.ListKeys(&arena);
  EXPECT_EQ(status_or.status().message(), "ListKeys() is not implemented");

  const std::string key = "filter_state_key";
  const std::string serialized = "filter_state_value";
  const std::string missing = "missing_key";

  auto accessor = std::make_shared<Envoy::Router::StringAccessorImpl>(serialized);
  filter_state.setData(key, accessor);

  EXPECT_EQ(0, wrapper.size());

  {
    auto value = wrapper[CelValue::CreateStringView(missing)];
    EXPECT_FALSE(value.has_value());
  }
  {
    auto value = wrapper[CelValue::CreateInt64(1)];
    EXPECT_FALSE(value.has_value());
  }
  {
    auto value = wrapper[CelValue::CreateStringView(key)];
    EXPECT_TRUE(value.has_value());
    EXPECT_TRUE(value.value().IsBytes());
    EXPECT_EQ(serialized, value.value().BytesOrDie().value());
  }

  CelStatePrototype prototype(true, CelStateType::Protobuf,
                              "type.googleapis.com/google.protobuf.DoubleValue",
                              StreamInfo::FilterState::LifeSpan::FilterChain);
  auto cel_state = std::make_shared<CelState>(prototype);
  Protobuf::DoubleValue v;
  v.set_value(1.0);
  cel_state->setValue(v.SerializeAsString());
  EXPECT_TRUE(cel_state->serializeAsString().has_value());
  const std::string cel_key = "cel_state_key";
  filter_state.setData(cel_key, cel_state);

  {
    auto value = wrapper[CelValue::CreateStringView(cel_key)];
    EXPECT_TRUE(value.has_value());
    EXPECT_TRUE(value.value().IsDouble());
    EXPECT_EQ(value.value().DoubleOrDie(), 1.0);
  }

  const std::string address_key = "envoy.network.transport_socket.original_dst_address";
  const std::string ip_string = "ip";
  const std::string port_string = "port";
  filter_state.setData(address_key,
                       std::make_unique<Network::AddressObject>(
                           std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11", 6666)));
  {
    auto value = wrapper[CelValue::CreateStringView(address_key)];
    ASSERT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsMap());
    auto& map = *value.value().MapOrDie();
    EXPECT_FALSE(map[CelValue::CreateInt64(5)].has_value());
    EXPECT_EQ(0, map.size());
    EXPECT_TRUE(map.empty());
    EXPECT_EQ(0, map.ListKeys().value()->size());
    auto ip = map[CelValue::CreateStringView(ip_string)];
    EXPECT_TRUE(ip.has_value());
    EXPECT_TRUE(ip->IsString());
    EXPECT_EQ("10.10.11.11", ip->StringOrDie().value());
    auto port = map[CelValue::CreateStringView(port_string)];
    EXPECT_TRUE(port.has_value());
    EXPECT_TRUE(port->IsInt64());
    EXPECT_EQ(6666, port->Int64OrDie());
    auto other = map[CelValue::CreateStringView(address_key)];
    EXPECT_FALSE(other.has_value());
  }

  // Test CelState with FlatBuffers
  std::string schema_file;
  EXPECT_TRUE(
      flatbuffers::LoadFile(TestEnvironment::runfilesPath(
                                "test/extensions/filters/common/expr/test_data/flatbuffers.bfbs")
                                .c_str(),
                            true, &schema_file));
  flatbuffers::Parser parser;
  EXPECT_TRUE(
      parser.Deserialize(reinterpret_cast<const uint8_t*>(schema_file.data()), schema_file.size()));
  EXPECT_TRUE(parser.Parse(R"({
      f_int: 42,
      f_string: "hello_flatbuffers"
  })"));
  CelStatePrototype fb_prototype(true, CelStateType::FlatBuffers, schema_file,
                                 StreamInfo::FilterState::LifeSpan::FilterChain);
  auto fb_cel_state = std::make_shared<CelState>(fb_prototype);
  fb_cel_state->setValue(
      absl::string_view(reinterpret_cast<const char*>(parser.builder_.GetBufferPointer()),
                        parser.builder_.GetSize()));
  const std::string fb_cel_key = "fb_cel_state_key";
  filter_state.setData(fb_cel_key, fb_cel_state);

  {
    auto value = wrapper[CelValue::CreateStringView(fb_cel_key)];
    ASSERT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsMap());
    auto& map = *value.value().MapOrDie();
    auto int_val = map[CelValue::CreateStringView("f_int")];
    ASSERT_TRUE(int_val.has_value());
    ASSERT_TRUE(int_val.value().IsInt64());
    EXPECT_EQ(int_val.value().Int64OrDie(), 42);

    auto str_val = map[CelValue::CreateStringView("f_string")];
    ASSERT_TRUE(str_val.has_value());
    ASSERT_TRUE(str_val.value().IsString());
    EXPECT_EQ(str_val.value().StringOrDie().value(), "hello_flatbuffers");
  }
}

TEST(Context, XDSAttributes) {
  NiceMock<LocalInfo::MockLocalInfo> local_info;
  NiceMock<StreamInfo::MockStreamInfo> info;
  std::shared_ptr<NiceMock<Upstream::MockClusterInfo>> cluster_info(
      new NiceMock<Upstream::MockClusterInfo>());
  info.upstream_cluster_info_ = cluster_info;
  std::shared_ptr<NiceMock<Envoy::Upstream::MockHostDescription>> upstream_host(
      new NiceMock<Envoy::Upstream::MockHostDescription>());
  auto host_metadata = std::make_shared<const envoy::config::core::v3::Metadata>();
  auto locality_metadata = std::make_shared<const envoy::config::core::v3::Metadata>();
  EXPECT_CALL(*upstream_host, metadata()).WillRepeatedly(Return(host_metadata));
  EXPECT_CALL(*upstream_host, localityMetadata()).WillRepeatedly(Return(locality_metadata));
  info.upstreamInfo()->setUpstreamHost(upstream_host);
  std::shared_ptr<NiceMock<Router::MockRoute>> route{new NiceMock<Router::MockRoute>()};
  info.route_ = route;
  info.virtual_host_ = route->virtual_host_;

  const std::string chain_name = "fake_filter_chain_name";

  auto filter_chain_info = std::make_shared<NiceMock<Network::MockFilterChainInfo>>();
  filter_chain_info->filter_chain_name_ = "fake_filter_chain_name";
  info.downstream_connection_info_provider_->setFilterChainInfo(filter_chain_info);

  auto listener_info = std::make_shared<NiceMock<Network::MockListenerInfo>>();
  envoy::config::core::v3::Metadata listener_metadata;
  EXPECT_CALL(*listener_info, metadata()).WillRepeatedly(ReturnRef(listener_metadata));
  EXPECT_CALL(*listener_info, direction())
      .WillRepeatedly(Return(envoy::config::core::v3::TrafficDirection::OUTBOUND));
  info.downstream_connection_info_provider_->setListenerInfo(listener_info);

  Protobuf::Arena arena;
  XDSWrapper wrapper(arena, &info, &local_info);

  {
    const auto value = wrapper[CelValue::CreateStringView(ClusterName)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("fake_cluster", value.value().StringOrDie().value());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(ClusterMetadata)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsMessage());
    EXPECT_EQ(&cluster_info->metadata_, value.value().MessageOrDie());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(RouteName)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("fake_route_name", value.value().StringOrDie().value());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(RouteMetadata)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsMessage());
    EXPECT_EQ(&route->metadata_, value.value().MessageOrDie());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(VirtualHostName)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ("fake_vhost", value.value().StringOrDie().value());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(VirtualHostMetadata)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsMessage());
    EXPECT_EQ(&route->virtual_host_->metadata_, value.value().MessageOrDie());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(UpstreamHostMetadata)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsMessage());
    EXPECT_EQ(host_metadata.get(), value.value().MessageOrDie());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(UpstreamHostLocalityMetadata)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsMessage());
    EXPECT_EQ(locality_metadata.get(), value.value().MessageOrDie());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(FilterChainName)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsString());
    EXPECT_EQ(chain_name, value.value().StringOrDie().value());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(ListenerMetadata)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsMessage());
    EXPECT_EQ(&listener_metadata, value.value().MessageOrDie());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(ListenerDirection)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsInt64());
    EXPECT_EQ(2, value.value().Int64OrDie());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(XDS)];
    EXPECT_FALSE(value.has_value());
  }
  {
    const auto value = wrapper[CelValue::CreateInt64(5)];
    EXPECT_FALSE(value.has_value());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(Node)];
    EXPECT_TRUE(value.has_value());
    ASSERT_TRUE(value.value().IsMessage());
  }
}

TEST(Context, XDSAttributesEdgeCases) {
  NiceMock<LocalInfo::MockLocalInfo> local_info;
  NiceMock<StreamInfo::MockStreamInfo> info;
  std::shared_ptr<NiceMock<Upstream::MockClusterInfo>> cluster_info(
      new NiceMock<Upstream::MockClusterInfo>());
  // cluster_info is declared but not set - upstreamClusterInfo() returns empty OptRef by default
  std::shared_ptr<NiceMock<Router::MockRoute>> route{new NiceMock<Router::MockRoute>()};
  info.route_ = route;
  info.downstream_connection_info_provider_->setListenerInfo(nullptr);

  Protobuf::Arena arena;
  XDSWrapper wrapper(arena, &info, &local_info);

  {
    const auto value = wrapper[CelValue::CreateStringView(ClusterName)];
    EXPECT_FALSE(value.has_value());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(ListenerMetadata)];
    EXPECT_FALSE(value.has_value());
  }
  {
    const auto value = wrapper[CelValue::CreateStringView(ListenerDirection)];
    EXPECT_FALSE(value.has_value());
  }
}

TEST(Context, EmptyXdsWrapper) {
  Protobuf::Arena arena;
  XDSWrapper wrapper(arena, nullptr, nullptr);

  {
    const auto value = wrapper[CelValue::CreateStringView(Node)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = wrapper[CelValue::CreateStringView(ClusterName)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = wrapper[CelValue::CreateStringView(ClusterMetadata)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = wrapper[CelValue::CreateStringView(RouteName)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = wrapper[CelValue::CreateStringView(RouteMetadata)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = wrapper[CelValue::CreateStringView(VirtualHostName)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = wrapper[CelValue::CreateStringView(VirtualHostMetadata)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = wrapper[CelValue::CreateStringView(UpstreamHostMetadata)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = wrapper[CelValue::CreateStringView(FilterChainName)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = wrapper[CelValue::CreateStringView(ListenerMetadata)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = wrapper[CelValue::CreateStringView(ListenerDirection)];
    EXPECT_FALSE(value.has_value());
  }
}

TEST(Context, EdgeCaseTests) {
  // Set up mocks correctly
  NiceMock<StreamInfo::MockStreamInfo> info;

  // Fix ConnectionInfoProvider mocks
  info.downstream_connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(nullptr, nullptr);

  // Test UpstreamWrapper with null addresses
  {
    Protobuf::Arena arena;
    UpstreamWrapper upstream(arena, info);

    auto upstream_info_impl = std::make_shared<StreamInfo::UpstreamInfoImpl>();
    info.setUpstreamInfo(upstream_info_impl);

    // Test with null upstream host
    auto no_host = upstream[CelValue::CreateStringView(Address)];
    EXPECT_FALSE(no_host.has_value());

    // Test with host but null address
    auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
    EXPECT_CALL(*host, address()).WillRepeatedly(Return(nullptr));
    upstream_info_impl->setUpstreamHost(host);
    auto no_address = upstream[CelValue::CreateStringView(Address)];
    EXPECT_FALSE(no_address.has_value());
  }
}

TEST(Context, BackendLatencyEdgeCases) {
  NiceMock<StreamInfo::MockStreamInfo> info;
  Http::TestResponseHeaderMapImpl header_map{};
  Http::TestResponseTrailerMapImpl trailer_map{};
  Protobuf::Arena arena;
  ResponseWrapper response(arena, &header_map, &trailer_map, info);

  // Test when upstreamInfo is not available - setup mock first
  EXPECT_CALL(info, upstreamInfo())
      .WillRepeatedly(Return(std::shared_ptr<StreamInfo::UpstreamInfo>(nullptr)));

  // Then make the call we want to test
  auto no_latency = response[CelValue::CreateStringView(BackendLatency)];
  EXPECT_FALSE(no_latency.has_value());

  // Test with UpstreamInfo but incomplete timing
  auto upstream_info = std::make_shared<StreamInfo::UpstreamInfoImpl>();
  info.setUpstreamInfo(upstream_info);

  auto incomplete_timing = response[CelValue::CreateStringView(BackendLatency)];
  EXPECT_FALSE(incomplete_timing.has_value());
}

TEST(Context, UpstreamEdgeCases) {
  NiceMock<StreamInfo::MockStreamInfo> info;
  info.setUpstreamInfo(nullptr);
  EXPECT_CALL(info, upstreamInfo())
      .WillRepeatedly(Return(std::shared_ptr<StreamInfo::UpstreamInfo>(nullptr)));
  Protobuf::Arena arena;
  UpstreamWrapper upstream(arena, info);

  {
    const auto value = upstream[CelValue::CreateStringView(Address)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = upstream[CelValue::CreateStringView(Port)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = upstream[CelValue::CreateStringView(UpstreamLocalAddress)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = upstream[CelValue::CreateStringView(UpstreamTransportFailureReason)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = upstream[CelValue::CreateStringView(UpstreamConnectionPoolReadyDuration)];
    EXPECT_FALSE(value.has_value());
  }

  {
    const auto value = upstream[CelValue::CreateStringView(UpstreamLocality)];
    EXPECT_FALSE(value.has_value());
  }
}

TEST(Context, UpstreamServerName) {
  Protobuf::Arena arena;

  {
    // TLS connection with SNI set — returns actual SNI from connection.
    NiceMock<StreamInfo::MockStreamInfo> info;
    auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
    const std::string sni = "tls.example.com";
    EXPECT_CALL(*ssl_info, sni()).WillRepeatedly(ReturnRef(sni));
    info.upstreamInfo()->setUpstreamSslConnection(ssl_info);

    UpstreamWrapper upstream(arena, info);
    const auto value = upstream[CelValue::CreateStringView(UpstreamServerName)];
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ("tls.example.com", value->StringOrDie().value());
  }

  {
    // No TLS connection — returns empty.
    NiceMock<StreamInfo::MockStreamInfo> info;
    info.upstreamInfo()->setUpstreamSslConnection(nullptr);

    UpstreamWrapper upstream(arena, info);
    const auto value = upstream[CelValue::CreateStringView(UpstreamServerName)];
    EXPECT_FALSE(value.has_value());
  }

  {
    // No upstream info — returns empty.
    NiceMock<StreamInfo::MockStreamInfo> info;
    EXPECT_CALL(info, upstreamInfo())
        .WillRepeatedly(Return(std::shared_ptr<StreamInfo::UpstreamInfo>(nullptr)));

    UpstreamWrapper upstream(arena, info);
    const auto value = upstream[CelValue::CreateStringView(UpstreamServerName)];
    EXPECT_FALSE(value.has_value());
  }
}

TEST(Context, ExtractSslInfoEmptyValues) {
  NiceMock<StreamInfo::MockStreamInfo> info;
  std::shared_ptr<NiceMock<Envoy::Upstream::MockHostDescription>> upstream_host(
      new NiceMock<Envoy::Upstream::MockHostDescription>());
  auto downstream_ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  auto upstream_ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  const std::string sni_name = "kittens.com";
  info.downstream_connection_info_provider_->setRequestedServerName(sni_name);
  info.downstream_connection_info_provider_->setSslConnection(downstream_ssl_info);
  info.upstreamInfo()->setUpstreamSslConnection(upstream_ssl_info);

  Protobuf::Arena arena;
  ConnectionWrapper connection(arena, info);
  UpstreamWrapper upstream(arena, info);
  const std::string empty_str;
  EXPECT_CALL(*downstream_ssl_info, sha256PeerCertificateDigest())
      .WillRepeatedly(ReturnRef(empty_str));

  {
    auto value = connection[CelValue::CreateStringView(SHA256PeerCertificateDigest)];
    EXPECT_FALSE(value.has_value());
  }

  // Test connection.peer_certificate when certificate is not presented
  EXPECT_CALL(*downstream_ssl_info, pemEncodedPeerCertificate())
      .WillRepeatedly(ReturnRef(empty_str));
  {
    auto value = connection[CelValue::CreateStringView(PeerCertificate)];
    EXPECT_FALSE(value.has_value());
  }

  // Test upstream.peer_certificate when certificate is not presented
  EXPECT_CALL(*upstream_ssl_info, pemEncodedPeerCertificate()).WillRepeatedly(ReturnRef(empty_str));
  {
    auto value = upstream[CelValue::CreateStringView(PeerCertificate)];
    EXPECT_FALSE(value.has_value());
  }
}

} // namespace
} // namespace Expr
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy

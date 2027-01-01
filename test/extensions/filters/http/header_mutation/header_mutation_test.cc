#include "source/extensions/filters/http/header_mutation/header_mutation.h"

#include "test/common/formatter/command_extension.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/test_common/registry.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace HeaderMutation {
namespace {

using testing::NiceMock;

TEST(HeaderMutationFilterTest, RequestMutationTest) {
  const std::string route_config_yaml = R"EOF(
  mutations:
    request_mutations:
    - remove: "flag-header"
    - append:
        header:
          key: "flag-header"
          value: "%REQ(ANOTHER-FLAG-HEADER)%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-2"
          value: "flag-header-2-value"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-3"
          value: "flag-header-3-value"
        append_action: "ADD_IF_ABSENT"
    - append:
        header:
          key: "flag-header-4"
          value: "flag-header-4-value"
        append_action: "OVERWRITE_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-5"
          value: "flag-header-5-value"
        append_action: "OVERWRITE_IF_EXISTS"
    - append:
        header:
          key: "flag-header-6"
          value: "flag-header-6-value"
        append_action: "OVERWRITE_IF_EXISTS"
    - append:
        header:
          key: "flag-header-7"
          value: "%TRACE_ID%"
        append_action: "OVERWRITE_IF_EXISTS_OR_ADD"
  )EOF";

  const std::string config_yaml = R"EOF(
  mutations:
    request_mutations:
    - append:
        header:
          key: "global-flag-header"
          value: "global-flag-header-value"
        append_action: "ADD_IF_ABSENT"
  )EOF";

  NiceMock<Server::Configuration::MockFactoryContext> context;

  PerRouteProtoConfig per_route_proto_config;
  TestUtility::loadFromYaml(route_config_yaml, per_route_proto_config);

  absl::Status creation_status = absl::OkStatus();
  PerRouteHeaderMutationSharedPtr config =
      std::make_shared<PerRouteHeaderMutation>(per_route_proto_config, context, creation_status);

  ProtoConfig proto_config;
  TestUtility::loadFromYaml(config_yaml, proto_config);
  HeaderMutationConfigSharedPtr global_config =
      std::make_shared<HeaderMutationConfig>(proto_config, context, creation_status);

  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

    HeaderMutation filter{global_config};
    filter.setDecoderFilterCallbacks(decoder_callbacks);
    filter.setEncoderFilterCallbacks(encoder_callbacks);

    EXPECT_CALL(decoder_callbacks, activeSpan());
    EXPECT_CALL(decoder_callbacks.active_span_, getTraceId())
        .WillOnce(testing::Return("trace-id-value"));

    EXPECT_CALL(*decoder_callbacks.route_, perFilterConfigs(_))
        .WillOnce([&](absl::string_view) -> Router::RouteSpecificFilterConfigs {
          return {config.get()};
        });

    Envoy::Http::TestRequestHeaderMapImpl headers = {
        {"flag-header", "flag-header-value"},
        {"another-flag-header", "another-flag-header-value"},
        {"flag-header-2", "flag-header-2-value-old"},
        {"flag-header-3", "flag-header-3-value-old"},
        {"flag-header-4", "flag-header-4-value-old"},
        {"flag-header-6", "flag-header-6-value-old"},
        {":method", "GET"},
        {":path", "/path"},
        {":scheme", "http"},
        {":authority", "host"}};

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter.decodeHeaders(headers, true));

    // 'flag-header' is removed and new 'flag-header' is added.
    EXPECT_EQ("another-flag-header-value", headers.get_("flag-header"));
    // 'flag-header-2' is appended.
    EXPECT_EQ(2, headers.get(Envoy::Http::LowerCaseString("flag-header-2")).size());
    // 'flag-header-3' is not appended and keep the old value.
    EXPECT_EQ(1, headers.get(Envoy::Http::LowerCaseString("flag-header-3")).size());
    EXPECT_EQ("flag-header-3-value-old", headers.get_("flag-header-3"));
    // 'flag-header-4' is overwritten.
    EXPECT_EQ(1, headers.get(Envoy::Http::LowerCaseString("flag-header-4")).size());
    EXPECT_EQ("flag-header-4-value", headers.get_("flag-header-4"));
    // 'flag-header-5' was not present, so will not be present after mutation.
    EXPECT_FALSE(headers.has("flag-header-5"));
    // 'flag-header-6' was present and should be overwritten.
    EXPECT_EQ("flag-header-6-value", headers.get_("flag-header-6"));
    // 'flag-header-7' should the value extracted from the trace ID.
    EXPECT_EQ("trace-id-value", headers.get_("flag-header-7"));
    // global header is added.
    EXPECT_EQ("global-flag-header-value", headers.get_("global-flag-header"));
  }
}

TEST(HeaderMutationFilterTest, ResponseMutationTest) {
  const std::string route_config_yaml = R"EOF(
  mutations:
    response_mutations:
    - remove: "flag-header"
    - append:
        header:
          key: "flag-header"
          value: "%RESP(ANOTHER-FLAG-HEADER)%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-2"
          value: "flag-header-2-value"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-3"
          value: "flag-header-3-value"
        append_action: "ADD_IF_ABSENT"
    - append:
        header:
          key: "flag-header-4"
          value: "flag-header-4-value"
        append_action: "OVERWRITE_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-5"
          value: "flag-header-5-value"
        append_action: "OVERWRITE_IF_EXISTS"
    - append:
        header:
          key: "flag-header-6"
          value: "flag-header-6-value"
        append_action: "OVERWRITE_IF_EXISTS"
    - append:
        header:
          key: "flag-header-7"
          value: "%TRACE_ID%"
        append_action: "OVERWRITE_IF_EXISTS_OR_ADD"
  )EOF";

  const std::string config_yaml = R"EOF(
  mutations:
    response_mutations:
    - remove: "global-flag-header"
  )EOF";

  NiceMock<Server::Configuration::MockFactoryContext> context;

  PerRouteProtoConfig per_route_proto_config;
  TestUtility::loadFromYaml(route_config_yaml, per_route_proto_config);

  absl::Status creation_status = absl::OkStatus();
  PerRouteHeaderMutationSharedPtr config =
      std::make_shared<PerRouteHeaderMutation>(per_route_proto_config, context, creation_status);

  ProtoConfig proto_config;
  TestUtility::loadFromYaml(config_yaml, proto_config);
  HeaderMutationConfigSharedPtr global_config =
      std::make_shared<HeaderMutationConfig>(proto_config, context, creation_status);

  // Case where the decodeHeaders() is not called and the encodeHeaders() is called.
  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

    HeaderMutation filter{global_config};
    filter.setDecoderFilterCallbacks(decoder_callbacks);
    filter.setEncoderFilterCallbacks(encoder_callbacks);

    EXPECT_CALL(encoder_callbacks, activeSpan());
    EXPECT_CALL(encoder_callbacks.active_span_, getTraceId())
        .WillOnce(testing::Return("trace-id-value"));

    EXPECT_CALL(*encoder_callbacks.route_, perFilterConfigs(_))
        .WillOnce([&](absl::string_view) -> Router::RouteSpecificFilterConfigs {
          return {config.get()};
        });

    Envoy::Http::TestResponseHeaderMapImpl headers = {
        {"flag-header", "flag-header-value"},
        {"another-flag-header", "another-flag-header-value"},
        {"global-flag-header", "global-flag-header-value"},
        {"flag-header-2", "flag-header-2-value-old"},
        {"flag-header-3", "flag-header-3-value-old"},
        {"flag-header-4", "flag-header-4-value-old"},
        {"flag-header-6", "flag-header-6-value-old"},
        {":status", "200"},
    };

    Http::RequestHeaderMap* request_headers_pointer =
        Http::StaticEmptyHeaders::get().request_headers.get();
    EXPECT_CALL(encoder_callbacks, requestHeaders())
        .WillOnce(testing::Return(makeOptRefFromPtr(request_headers_pointer)));

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter.encodeHeaders(headers, true));

    // 'flag-header' is removed and new 'flag-header' is added.
    EXPECT_EQ("another-flag-header-value", headers.get_("flag-header"));
    // 'flag-header-2' is appended.
    EXPECT_EQ(2, headers.get(Envoy::Http::LowerCaseString("flag-header-2")).size());
    // 'flag-header-3' is not appended and keep the old value.
    EXPECT_EQ(1, headers.get(Envoy::Http::LowerCaseString("flag-header-3")).size());
    EXPECT_EQ("flag-header-3-value-old", headers.get_("flag-header-3"));
    // 'flag-header-4' is overwritten.
    EXPECT_EQ(1, headers.get(Envoy::Http::LowerCaseString("flag-header-4")).size());
    EXPECT_EQ("flag-header-4-value", headers.get_("flag-header-4"));
    // 'flag-header-5' was not present, so will not be present after mutation.
    EXPECT_FALSE(headers.has("flag-header-5"));
    // 'flag-header-6' was present and should be overwritten.
    EXPECT_EQ("flag-header-6-value", headers.get_("flag-header-6"));
    // 'flag-header-7' should the value extracted from the trace ID.
    EXPECT_EQ("trace-id-value", headers.get_("flag-header-7"));
    // global header is removed.
    EXPECT_FALSE(headers.has("global-flag-header"));
  }

  // Case where the decodeHeaders() is not called and the encodeHeaders() is called and
  // the request header map is nullptr.
  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

    HeaderMutation filter{global_config};
    filter.setDecoderFilterCallbacks(decoder_callbacks);
    filter.setEncoderFilterCallbacks(encoder_callbacks);

    EXPECT_CALL(*encoder_callbacks.route_, perFilterConfigs(_))
        .WillOnce([&](absl::string_view) -> Router::RouteSpecificFilterConfigs {
          return {config.get()};
        });

    Envoy::Http::TestResponseHeaderMapImpl headers = {
        {"flag-header", "flag-header-value"},
        {"another-flag-header", "another-flag-header-value"},
        {"global-flag-header", "global-flag-header-value"},
        {"flag-header-2", "flag-header-2-value-old"},
        {"flag-header-3", "flag-header-3-value-old"},
        {"flag-header-4", "flag-header-4-value-old"},
        {"flag-header-6", "flag-header-6-value-old"},
        {":status", "200"},
    };

    EXPECT_CALL(encoder_callbacks, requestHeaders())
        .WillOnce(testing::Return(Http::RequestHeaderMapOptRef{}));

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter.encodeHeaders(headers, true));

    // 'flag-header' is removed and new 'flag-header' is added.
    EXPECT_EQ("another-flag-header-value", headers.get_("flag-header"));
    // 'flag-header-2' is appended.
    EXPECT_EQ(2, headers.get(Envoy::Http::LowerCaseString("flag-header-2")).size());
    // 'flag-header-3' is not appended and keep the old value.
    EXPECT_EQ(1, headers.get(Envoy::Http::LowerCaseString("flag-header-3")).size());
    EXPECT_EQ("flag-header-3-value-old", headers.get_("flag-header-3"));
    // 'flag-header-4' is overwritten.
    EXPECT_EQ(1, headers.get(Envoy::Http::LowerCaseString("flag-header-4")).size());
    EXPECT_EQ("flag-header-4-value", headers.get_("flag-header-4"));
    // 'flag-header-5' was not present, so will not be present after mutation.
    EXPECT_FALSE(headers.has("flag-header-5"));
    // 'flag-header-6' was present and should be overwritten.
    EXPECT_EQ("flag-header-6-value", headers.get_("flag-header-6"));
    // global header is removed.
    EXPECT_FALSE(headers.has("global-flag-header"));
  }
}

TEST(HeaderMutationFilterTest, ResponseTrailerMutationTest) {
  const std::string route_config_yaml = R"EOF(
  mutations:
    response_trailers_mutations:
    - remove: "flag-header"
    - append:
        header:
          key: "flag-header"
          value: "%TRAILER(ANOTHER-FLAG-HEADER)%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-from-req"
          value: "%REQ(REQ-FLAG-HEADER)%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-from-resp"
          value: "%RESP(RESP-FLAG-HEADER)%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-2"
          value: "flag-header-2-value"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-3"
          value: "flag-header-3-value"
        append_action: "ADD_IF_ABSENT"
    - append:
        header:
          key: "flag-header-4"
          value: "flag-header-4-value"
        append_action: "OVERWRITE_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-5"
          value: "flag-header-5-value"
        append_action: "OVERWRITE_IF_EXISTS"
    - append:
        header:
          key: "flag-header-6"
          value: "flag-header-6-value"
        append_action: "OVERWRITE_IF_EXISTS"
    - append:
        header:
          key: "flag-header-7"
          value: "%TRACE_ID%"
        append_action: "OVERWRITE_IF_EXISTS_OR_ADD"
  )EOF";

  const std::string config_yaml = R"EOF(
  mutations:
    response_trailers_mutations:
    - remove: "global-flag-header"
  )EOF";

  NiceMock<Server::Configuration::MockFactoryContext> context;

  PerRouteProtoConfig per_route_proto_config;
  TestUtility::loadFromYaml(route_config_yaml, per_route_proto_config);

  absl::Status creation_status = absl::OkStatus();
  PerRouteHeaderMutationSharedPtr config =
      std::make_shared<PerRouteHeaderMutation>(per_route_proto_config, context, creation_status);

  ProtoConfig proto_config;
  TestUtility::loadFromYaml(config_yaml, proto_config);
  HeaderMutationConfigSharedPtr global_config =
      std::make_shared<HeaderMutationConfig>(proto_config, context, creation_status);

  // Case where the decodeHeaders() is not called and the encodeHeaders() is called.
  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

    HeaderMutation filter{global_config};
    filter.setDecoderFilterCallbacks(decoder_callbacks);
    filter.setEncoderFilterCallbacks(encoder_callbacks);

    EXPECT_CALL(encoder_callbacks, activeSpan());
    EXPECT_CALL(encoder_callbacks.active_span_, getTraceId())
        .WillOnce(testing::Return("trace-id-value"));

    EXPECT_CALL(*encoder_callbacks.route_, perFilterConfigs(_))
        .WillOnce([&](absl::string_view) -> Router::RouteSpecificFilterConfigs {
          return {config.get()};
        });

    Envoy::Http::TestResponseTrailerMapImpl trailers = {
        {"flag-header", "flag-header-value"},
        {"another-flag-header", "another-flag-header-value"},
        {"global-flag-header", "global-flag-header-value"},
        {"flag-header-2", "flag-header-2-value-old"},
        {"flag-header-3", "flag-header-3-value-old"},
        {"flag-header-4", "flag-header-4-value-old"},
        {"flag-header-6", "flag-header-6-value-old"},
        {":status", "200"},
    };

    Http::RequestHeaderMapPtr request_headers_pointer{
        new Envoy::Http::TestRequestHeaderMapImpl{{"req-flag-header", "req-header-value"}}};
    EXPECT_CALL(encoder_callbacks, requestHeaders())
        .WillOnce(testing::Return(makeOptRefFromPtr(request_headers_pointer.get())));

    Http::ResponseHeaderMapPtr response_headers_pointer{
        new Envoy::Http::TestResponseHeaderMapImpl{{"resp-flag-header", "resp-header-value"}}};
    EXPECT_CALL(encoder_callbacks, responseHeaders())
        .WillOnce(testing::Return(makeOptRefFromPtr(response_headers_pointer.get())));

    EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter.encodeTrailers(trailers));

    // 'flag-header' is removed and new 'flag-header' is added.
    EXPECT_EQ("another-flag-header-value", trailers.get_("flag-header"));
    // 'flag-header-from-req' is added by a request header.
    EXPECT_EQ("req-header-value", trailers.get_("flag-header-from-req"));
    // 'flag-header-from-resp' is added by a response header.
    EXPECT_EQ("resp-header-value", trailers.get_("flag-header-from-resp"));
    // 'flag-header-2' is appended.
    EXPECT_EQ(2, trailers.get(Envoy::Http::LowerCaseString("flag-header-2")).size());
    // 'flag-header-3' is not appended and keep the old value.
    EXPECT_EQ(1, trailers.get(Envoy::Http::LowerCaseString("flag-header-3")).size());
    EXPECT_EQ("flag-header-3-value-old", trailers.get_("flag-header-3"));
    // 'flag-header-4' is overwritten.
    EXPECT_EQ(1, trailers.get(Envoy::Http::LowerCaseString("flag-header-4")).size());
    EXPECT_EQ("flag-header-4-value", trailers.get_("flag-header-4"));
    // 'flag-header-5' was not present, so will not be present after mutation.
    EXPECT_FALSE(trailers.has("flag-header-5"));
    // 'flag-header-6' was present and should be overwritten.
    EXPECT_EQ("flag-header-6-value", trailers.get_("flag-header-6"));
    // 'flag-header-7' should the value extracted from the trace ID.
    EXPECT_EQ("trace-id-value", trailers.get_("flag-header-7"));
    // global header is removed.
    EXPECT_FALSE(trailers.has("global-flag-header"));
  }

  // Case where the decodeHeaders() is not called and the encodeHeaders() is called and
  // the request header map is nullptr.
  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

    HeaderMutation filter{global_config};
    filter.setDecoderFilterCallbacks(decoder_callbacks);
    filter.setEncoderFilterCallbacks(encoder_callbacks);

    EXPECT_CALL(*encoder_callbacks.route_, perFilterConfigs(_))
        .WillOnce([&](absl::string_view) -> Router::RouteSpecificFilterConfigs {
          return {config.get()};
        });

    Envoy::Http::TestResponseTrailerMapImpl trailers = {
        {"flag-header", "flag-header-value"},
        {"another-flag-header", "another-flag-header-value"},
        {"global-flag-header", "global-flag-header-value"},
        {"flag-header-2", "flag-header-2-value-old"},
        {"flag-header-3", "flag-header-3-value-old"},
        {"flag-header-4", "flag-header-4-value-old"},
        {"flag-header-6", "flag-header-6-value-old"},
        {":status", "200"},
    };

    EXPECT_CALL(encoder_callbacks, requestHeaders())
        .WillOnce(testing::Return(Http::RequestHeaderMapOptRef{}));

    EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter.encodeTrailers(trailers));

    // 'flag-header' is removed and new 'flag-header' is added.
    EXPECT_EQ("another-flag-header-value", trailers.get_("flag-header"));
    // 'flag-header-2' is appended.
    EXPECT_EQ(2, trailers.get(Envoy::Http::LowerCaseString("flag-header-2")).size());
    // 'flag-header-3' is not appended and keep the old value.
    EXPECT_EQ(1, trailers.get(Envoy::Http::LowerCaseString("flag-header-3")).size());
    EXPECT_EQ("flag-header-3-value-old", trailers.get_("flag-header-3"));
    // 'flag-header-4' is overwritten.
    EXPECT_EQ(1, trailers.get(Envoy::Http::LowerCaseString("flag-header-4")).size());
    EXPECT_EQ("flag-header-4-value", trailers.get_("flag-header-4"));
    // 'flag-header-5' was not present, so will not be present after mutation.
    EXPECT_FALSE(trailers.has("flag-header-5"));
    // 'flag-header-6' was present and should be overwritten.
    EXPECT_EQ("flag-header-6-value", trailers.get_("flag-header-6"));
    // global header is removed.
    EXPECT_FALSE(trailers.has("global-flag-header"));
  }
}

TEST(HeaderMutationFilterTest, HybridMutationTest) {
  const std::string route_config_yaml = R"EOF(
  mutations:
    request_mutations:
    - remove: "flag-header"
    - append:
        header:
          key: "flag-header"
          value: "%REQ(ANOTHER-FLAG-HEADER)%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    request_trailers_mutations:
    - remove: "flag-request-trailer"
    - append:
        header:
          key: "flag-request-trailer"
          value: "hardcoded-value"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    response_mutations:
    - remove: "flag-header"
    - append:
        header:
          key: "flag-header"
          value: "%RESP(ANOTHER-FLAG-HEADER)%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    response_trailers_mutations:
    - remove: "flag-trailer"
    - append:
        header:
          key: "flag-trailer"
          value: "%TRAILER(ANOTHER-FLAG-TRAILER)%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    query_parameter_mutations:
    - remove: "flag-query"
    - append:
        record:
          key: "flag-query"
          value: "%REQ(ANOTHER-FLAG-QUERY)%"
        action: "APPEND_IF_EXISTS_OR_ADD"
  )EOF";

  const std::string config_yaml = R"EOF(
  mutations:
    request_mutations:
    - append:
        header:
          key: "global-flag-header"
          value: "global-flag-header-value"
    response_mutations:
    - remove: "global-flag-header"
  )EOF";

  NiceMock<Server::Configuration::MockFactoryContext> context;

  PerRouteProtoConfig per_route_proto_config;
  TestUtility::loadFromYaml(route_config_yaml, per_route_proto_config);

  absl::Status creation_status = absl::OkStatus();
  PerRouteHeaderMutationSharedPtr config =
      std::make_shared<PerRouteHeaderMutation>(per_route_proto_config, context, creation_status);

  ProtoConfig proto_config;
  TestUtility::loadFromYaml(config_yaml, proto_config);
  HeaderMutationConfigSharedPtr global_config =
      std::make_shared<HeaderMutationConfig>(proto_config, context, creation_status);

  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

    HeaderMutation filter{global_config};
    filter.setDecoderFilterCallbacks(decoder_callbacks);
    filter.setEncoderFilterCallbacks(encoder_callbacks);

    EXPECT_CALL(*decoder_callbacks.route_, perFilterConfigs(_))
        .WillOnce([&](absl::string_view) -> Router::RouteSpecificFilterConfigs {
          return {config.get()};
        });

    Envoy::Http::TestRequestHeaderMapImpl request_headers = {
        {"flag-header", "flag-header-value"},
        {"another-flag-header", "another-flag-header-value"},
        {"another-flag-query", "another-flag-query-value"},
        {":method", "GET"},
        {":path", "/path?flag-query=flag-query-value"},
        {":scheme", "http"},
        {":authority", "host"}};

    Envoy::Http::TestRequestTrailerMapImpl request_trailers{{"flag-request-trailer", "value"}};

    Envoy::Http::TestResponseHeaderMapImpl response_headers = {
        {"global-flag-header", "global-flag-header-value"},
        {"flag-header", "flag-header-value"},
        {"another-flag-header", "another-flag-header-value"},
        {":status", "200"},
    };

    Envoy::Http::TestResponseTrailerMapImpl response_trailers{
        {"another-flag-trailer", "another-flag-header-value"}};

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter.decodeHeaders(request_headers, true));
    EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter.decodeTrailers(request_trailers));
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter.encodeHeaders(response_headers, true));
    EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter.encodeTrailers(response_trailers));

    // Request header mutation.
    // 'flag-header' is removed and new 'flag-header' is added.
    EXPECT_EQ("another-flag-header-value", request_headers.get_("flag-header"));
    // global header is added.
    EXPECT_EQ("global-flag-header-value", request_headers.get_("global-flag-header"));
    // 'flag-query' is removed and new 'flag-query' is added.
    auto params =
        Http::Utility::QueryParamsMulti::parseAndDecodeQueryString(request_headers.getPathValue());
    EXPECT_EQ("another-flag-query-value", params.data().at("flag-query").front());

    // Request trailer mutation.
    EXPECT_EQ("hardcoded-value", request_trailers.get_("flag-request-trailer"));

    // Response header mutation.
    // 'flag-header' is removed and new 'flag-header' is added.
    EXPECT_EQ("another-flag-header-value", response_headers.get_("flag-header"));
    // global header is removed.
    EXPECT_FALSE(response_headers.has("global-flag-header"));

    // Response trailer mutation.
    EXPECT_EQ("another-flag-header-value", response_trailers.get_("flag-trailer"));
  }
}

TEST(HeaderMutationFilterTest, QueryParameterMutationTest) {
  const std::string route_config_yaml = R"EOF(
  mutations:
    query_parameter_mutations:
    - remove: "flag-query"
    - append:
        record:
          key: "flag-query"
          value: "%REQ(ANOTHER-FLAG-QUERY)%"
        action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        record:
          key: "flag-query-2"
          value: "flag-query-2-value"
        action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        record:
          key: "flag-query-3"
          value: "flag-query-3-value"
        action: "ADD_IF_ABSENT"
    - append:
        record:
          key: "flag-query-4"
          value: "flag-query-4-value"
        action: "OVERWRITE_IF_EXISTS_OR_ADD"
    - append:
        record:
          key: "flag-query-5"
          value: "flag-query-5-value"
        action: "OVERWRITE_IF_EXISTS"
    - append:
        record:
          key: "flag-query-6"
          value: "flag-query-6-value"
        action: "OVERWRITE_IF_EXISTS"
  )EOF";

  const std::string config_yaml = R"EOF(
  mutations:
    request_mutations:
    - append:
        header:
          key: "global-flag-header"
          value: "global-flag-header-value"
        append_action: "ADD_IF_ABSENT"
    query_parameter_mutations:
    - append:
        record:
          key: "global-param-key"
          value: "global-param-value"
        action: "ADD_IF_ABSENT"
    response_mutations:
    - remove: "global-flag-header"
  )EOF";

  NiceMock<Server::Configuration::MockFactoryContext> context;

  PerRouteProtoConfig per_route_proto_config;
  TestUtility::loadFromYaml(route_config_yaml, per_route_proto_config);

  absl::Status creation_status = absl::OkStatus();
  PerRouteHeaderMutationSharedPtr config =
      std::make_shared<PerRouteHeaderMutation>(per_route_proto_config, context, creation_status);

  ProtoConfig proto_config;
  TestUtility::loadFromYaml(config_yaml, proto_config);
  HeaderMutationConfigSharedPtr global_config =
      std::make_shared<HeaderMutationConfig>(proto_config, context, creation_status);

  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

    HeaderMutation filter{global_config};
    filter.setDecoderFilterCallbacks(decoder_callbacks);
    filter.setEncoderFilterCallbacks(encoder_callbacks);

    EXPECT_CALL(*decoder_callbacks.route_, perFilterConfigs(_))
        .WillOnce([&](absl::string_view) -> Router::RouteSpecificFilterConfigs {
          return {config.get()};
        });

    Envoy::Http::TestRequestHeaderMapImpl headers = {
        {"another-flag-query", "another-flag-query-value"},
        {":method", "GET"},
        {":path", "/path?"
                  "flag-query=flag-query-value&"
                  "flag-query-2=flag-query-2-value-old&"
                  "flag-query-3=flag-query-3-value-old&"
                  "flag-query-4=flag-query-4-value-old&"
                  "flag-query-6=flag-query-6-value-old"},
        {":scheme", "http"},
        {":authority", "host"}};

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter.decodeHeaders(headers, true));

    auto params =
        Http::Utility::QueryParamsMulti::parseAndDecodeQueryString(headers.getPathValue());
    // 'flag-query' is removed and new 'flag-query' is added.
    EXPECT_EQ("another-flag-query-value", params.data().at("flag-query").front());
    // 'flag-query-2' is appended.
    EXPECT_EQ(2, params.data().at("flag-query-2").size());
    // 'flag-query-3' is not appended and keep the old value.
    EXPECT_EQ("flag-query-3-value-old", params.data().at("flag-query-3").front());
    // 'flag-query-4' is overwritten.
    EXPECT_EQ(1, params.data().at("flag-query-4").size());
    EXPECT_EQ("flag-query-4-value", params.data().at("flag-query-4").front());
    // 'flag-query-5' was not present, so will not be present after mutation.
    EXPECT_FALSE(params.data().contains("flag-query-5"));
    // 'flag-query-6' was present and should be overwritten.
    EXPECT_EQ("flag-query-6-value", params.data().at("flag-query-6").front());
    // global query parameter is added.
    EXPECT_EQ("global-param-value", params.data().at("global-param-key").front());
  }
}

TEST(HeaderMutationFilterTest, RequestTrailerMutationTest) {
  const std::string route_config_yaml = R"EOF(
  mutations:
    request_trailers_mutations:
    - remove: "flag-header"
    - append:
        header:
          key: "flag-header-from-req"
          value: "%REQ(REQ-FLAG-HEADER)%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-from-resp"
          value: "%RESP(RESP-FLAG-HEADER)%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-2"
          value: "flag-header-2-value"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-3"
          value: "flag-header-3-value"
        append_action: "ADD_IF_ABSENT"
    - append:
        header:
          key: "flag-header-4"
          value: "flag-header-4-value"
        append_action: "OVERWRITE_IF_EXISTS_OR_ADD"
    - append:
        header:
          key: "flag-header-5"
          value: "flag-header-5-value"
        append_action: "OVERWRITE_IF_EXISTS"
    - append:
        header:
          key: "flag-header-6"
          value: "flag-header-6-value"
        append_action: "OVERWRITE_IF_EXISTS"
    - append:
        header:
          key: "flag-header-7"
          value: "%TRACE_ID%"
        append_action: "OVERWRITE_IF_EXISTS_OR_ADD"
  )EOF";

  const std::string config_yaml = R"EOF(
  mutations:
    request_trailers_mutations:
    - remove: "global-flag-header"
  )EOF";

  NiceMock<Server::Configuration::MockFactoryContext> context;

  PerRouteProtoConfig per_route_proto_config;
  TestUtility::loadFromYaml(route_config_yaml, per_route_proto_config);

  absl::Status creation_status = absl::OkStatus();
  PerRouteHeaderMutationSharedPtr config =
      std::make_shared<PerRouteHeaderMutation>(per_route_proto_config, context, creation_status);

  ProtoConfig proto_config;
  TestUtility::loadFromYaml(config_yaml, proto_config);
  HeaderMutationConfigSharedPtr global_config =
      std::make_shared<HeaderMutationConfig>(proto_config, context, creation_status);

  // Case where the decodeHeaders() is not called and the encodeHeaders() is called.
  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

    HeaderMutation filter{global_config};
    filter.setDecoderFilterCallbacks(decoder_callbacks);
    filter.setEncoderFilterCallbacks(encoder_callbacks);

    EXPECT_CALL(decoder_callbacks, activeSpan());
    EXPECT_CALL(decoder_callbacks.active_span_, getTraceId())
        .WillOnce(testing::Return("trace-id-value"));

    EXPECT_CALL(*decoder_callbacks.route_, perFilterConfigs(_))
        .WillOnce([&](absl::string_view) -> Router::RouteSpecificFilterConfigs {
          return {config.get()};
        });

    Envoy::Http::TestRequestTrailerMapImpl trailers = {
        {"flag-header", "flag-header-value"},
        {"another-flag-header", "another-flag-header-value"},
        {"global-flag-header", "global-flag-header-value"},
        {"flag-header-2", "flag-header-2-value-old"},
        {"flag-header-3", "flag-header-3-value-old"},
        {"flag-header-4", "flag-header-4-value-old"},
        {"flag-header-6", "flag-header-6-value-old"},
        {":status", "200"},
    };

    Http::RequestHeaderMapPtr request_headers_pointer{
        new Envoy::Http::TestRequestHeaderMapImpl{{"req-flag-header", "req-header-value"}}};
    EXPECT_CALL(decoder_callbacks, requestHeaders())
        .WillOnce(testing::Return(makeOptRefFromPtr(request_headers_pointer.get())));

    EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter.decodeTrailers(trailers));

    // 'flag-header' is removed.
    EXPECT_FALSE(trailers.has("flag-header"));
    // 'flag-header-from-req' is added by a request header.
    EXPECT_EQ("req-header-value", trailers.get_("flag-header-from-req"));
    // 'flag-header-2' is appended.
    EXPECT_EQ(2, trailers.get(Envoy::Http::LowerCaseString("flag-header-2")).size());
    // 'flag-header-3' is not appended and keep the old value.
    EXPECT_EQ(1, trailers.get(Envoy::Http::LowerCaseString("flag-header-3")).size());
    EXPECT_EQ("flag-header-3-value-old", trailers.get_("flag-header-3"));
    // 'flag-header-4' is overwritten.
    EXPECT_EQ(1, trailers.get(Envoy::Http::LowerCaseString("flag-header-4")).size());
    EXPECT_EQ("flag-header-4-value", trailers.get_("flag-header-4"));
    // 'flag-header-5' was not present, so will not be present after mutation.
    EXPECT_FALSE(trailers.has("flag-header-5"));
    // 'flag-header-6' was present and should be overwritten.
    EXPECT_EQ("flag-header-6-value", trailers.get_("flag-header-6"));
    // 'flag-header-7' should the value extracted from the trace ID.
    EXPECT_EQ("trace-id-value", trailers.get_("flag-header-7"));
    // global header is removed.
    EXPECT_FALSE(trailers.has("global-flag-header"));
  }

  // Case where the decodeHeaders() is not called and the encodeHeaders() is called and
  // the request header map is nullptr.
  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

    HeaderMutation filter{global_config};
    filter.setDecoderFilterCallbacks(decoder_callbacks);
    filter.setEncoderFilterCallbacks(encoder_callbacks);

    EXPECT_CALL(*decoder_callbacks.route_, perFilterConfigs(_))
        .WillOnce([&](absl::string_view) -> Router::RouteSpecificFilterConfigs {
          return {config.get()};
        });

    Envoy::Http::TestRequestTrailerMapImpl trailers = {
        {"flag-header", "flag-header-value"},
        {"another-flag-header", "another-flag-header-value"},
        {"global-flag-header", "global-flag-header-value"},
        {"flag-header-2", "flag-header-2-value-old"},
        {"flag-header-3", "flag-header-3-value-old"},
        {"flag-header-4", "flag-header-4-value-old"},
        {"flag-header-6", "flag-header-6-value-old"},
        {":status", "200"},
    };

    EXPECT_CALL(decoder_callbacks, requestHeaders())
        .WillOnce(testing::Return(Http::RequestHeaderMapOptRef{}));

    EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter.decodeTrailers(trailers));

    // 'flag-header' is removed.
    EXPECT_FALSE(trailers.has("flag-header"));
    // 'flag-header-2' is appended.
    EXPECT_EQ(2, trailers.get(Envoy::Http::LowerCaseString("flag-header-2")).size());
    // 'flag-header-3' is not appended and keep the old value.
    EXPECT_EQ(1, trailers.get(Envoy::Http::LowerCaseString("flag-header-3")).size());
    EXPECT_EQ("flag-header-3-value-old", trailers.get_("flag-header-3"));
    // 'flag-header-4' is overwritten.
    EXPECT_EQ(1, trailers.get(Envoy::Http::LowerCaseString("flag-header-4")).size());
    EXPECT_EQ("flag-header-4-value", trailers.get_("flag-header-4"));
    // 'flag-header-5' was not present, so will not be present after mutation.
    EXPECT_FALSE(trailers.has("flag-header-5"));
    // 'flag-header-6' was present and should be overwritten.
    EXPECT_EQ("flag-header-6-value", trailers.get_("flag-header-6"));
    // global header is removed.
    EXPECT_FALSE(trailers.has("global-flag-header"));
  }
}

// Test that query parameter values are URL-encoded to prevent injection attacks.
TEST(HeaderMutationFilterTest, QueryParameterMutationUrlEncodingTest) {
  const std::string config_yaml = R"EOF(
  mutations:
    query_parameter_mutations:
    - append:
        record:
          key: "user"
          value: "%REQ(X-User)%"
        action: "APPEND_IF_EXISTS_OR_ADD"
  )EOF";

  NiceMock<Server::Configuration::MockFactoryContext> context;

  ProtoConfig proto_config;
  TestUtility::loadFromYaml(config_yaml, proto_config);

  absl::Status creation_status = absl::OkStatus();
  HeaderMutationConfigSharedPtr global_config =
      std::make_shared<HeaderMutationConfig>(proto_config, context, creation_status);

  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

    HeaderMutation filter{global_config};
    filter.setDecoderFilterCallbacks(decoder_callbacks);
    filter.setEncoderFilterCallbacks(encoder_callbacks);

    EXPECT_CALL(*decoder_callbacks.route_, perFilterConfigs(_))
        .WillOnce([&](absl::string_view) -> Router::RouteSpecificFilterConfigs { return {}; });

    // Malicious header value attempting to inject an "admin=true" parameter.
    Envoy::Http::TestRequestHeaderMapImpl headers = {{"x-user", "injected&admin=true"},
                                                     {":method", "GET"},
                                                     {":path", "/path"},
                                                     {":scheme", "http"},
                                                     {":authority", "host"}};

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter.decodeHeaders(headers, true));

    auto params =
        Http::Utility::QueryParamsMulti::parseAndDecodeQueryString(headers.getPathValue());

    // The "user" parameter should contain the full URL-decoded value.
    EXPECT_EQ("injected&admin=true", params.data().at("user").front());
    // There should be NO "admin" parameter - the injection should have been prevented.
    EXPECT_FALSE(params.data().contains("admin"));
  }
}

TEST(HeaderMutationFilterTest, CustomFormatterTest) {
  Formatter::TestCommandFactory factory;
  Registry::InjectFactory<Formatter::CommandParserFactory> register_factory(factory);

  const std::string config_yaml = R"EOF(
  mutations:
    request_mutations:
    - append:
        header:
          key: "flag-header"
          value: "%COMMAND_EXTENSION()%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    query_parameter_mutations:
    - append:
        record:
          key: "flag-query"
          value: "%COMMAND_EXTENSION()%"
        action: "APPEND_IF_EXISTS_OR_ADD"
    response_mutations:
    - append:
        header:
          key: "flag-header"
          value: "%COMMAND_EXTENSION()%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    request_trailers_mutations:
    - append:
        header:
          key: "flag-header"
          value: "%COMMAND_EXTENSION()%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    response_trailers_mutations:
    - append:
        header:
          key: "flag-header"
          value: "%COMMAND_EXTENSION()%"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
    formatters:
    - name: envoy.formatter.TestFormatter
      typed_config:
        "@type": type.googleapis.com/google.protobuf.StringValue
  )EOF";

  NiceMock<Server::Configuration::MockFactoryContext> context;

  ProtoConfig proto_config;
  TestUtility::loadFromYaml(config_yaml, proto_config);
  absl::Status creation_status = absl::OkStatus();
  HeaderMutationConfigSharedPtr global_config =
      std::make_shared<HeaderMutationConfig>(proto_config, context, creation_status);
  ASSERT_TRUE(creation_status.ok());

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

  HeaderMutation filter{global_config};
  filter.setDecoderFilterCallbacks(decoder_callbacks);
  filter.setEncoderFilterCallbacks(encoder_callbacks);

  EXPECT_CALL(*decoder_callbacks.route_, perFilterConfigs(_))
      .WillOnce([&](absl::string_view) -> Router::RouteSpecificFilterConfigs { return {}; });

  Envoy::Http::TestRequestHeaderMapImpl request_headers = {
      {":method", "GET"}, {":path", "/path"}, {":scheme", "http"}, {":authority", "host"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter.decodeHeaders(request_headers, false));
  EXPECT_EQ("TestFormatter", request_headers.get_("flag-header"));
  EXPECT_EQ("/path?flag-query=TestFormatter", request_headers.getPathValue());

  Envoy::Http::TestRequestTrailerMapImpl request_trailers;
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter.decodeTrailers(request_trailers));
  EXPECT_EQ("TestFormatter", request_trailers.get_("flag-header"));

  Envoy::Http::TestResponseHeaderMapImpl response_headers = {{":status", "200"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter.encodeHeaders(response_headers, false));
  EXPECT_EQ("TestFormatter", response_headers.get_("flag-header"));

  Envoy::Http::TestResponseTrailerMapImpl response_trailers;
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter.encodeTrailers(response_trailers));
  EXPECT_EQ("TestFormatter", response_trailers.get_("flag-header"));
}

class RequestCookieMutationTest : public testing::Test {
protected:
  void initialize(const std::string& config_yaml,
                  const std::vector<std::string>& route_config_yamls = {}) {
    ProtoConfig proto_config;
    TestUtility::loadFromYaml(config_yaml, proto_config);
    absl::Status creation_status = absl::OkStatus();
    config_ = std::make_shared<HeaderMutationConfig>(proto_config, context_, creation_status);
    ASSERT_TRUE(creation_status.ok());

    // Route configs are listed from the least specific level to the most specific level.
    for (const std::string& route_config_yaml : route_config_yamls) {
      PerRouteProtoConfig per_route_proto_config;
      TestUtility::loadFromYaml(route_config_yaml, per_route_proto_config);
      route_configs_.push_back(std::make_shared<PerRouteHeaderMutation>(per_route_proto_config,
                                                                        context_, creation_status));
      ASSERT_TRUE(creation_status.ok());
    }
  }

  void decodeHeaders(Http::TestRequestHeaderMapImpl& headers) {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    HeaderMutation filter{config_};
    filter.setDecoderFilterCallbacks(decoder_callbacks);

    EXPECT_CALL(*decoder_callbacks.route_, perFilterConfigs(_))
        .WillOnce([&](absl::string_view) -> Router::RouteSpecificFilterConfigs {
          Router::RouteSpecificFilterConfigs configs;
          for (const auto& route_config : route_configs_) {
            configs.push_back(route_config.get());
          }
          return configs;
        });

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter.decodeHeaders(headers, true));
  }

  // Returns the request cookies after decoding, one entry per cookie header.
  std::vector<std::string> decodeCookies(const std::vector<std::string>& cookie_headers) {
    Http::TestRequestHeaderMapImpl headers{
        {":method", "GET"}, {":path", "/path"}, {":scheme", "http"}, {":authority", "host"}};
    for (const std::string& cookie_header : cookie_headers) {
      headers.addCopy(Http::LowerCaseString("cookie"), cookie_header);
    }
    decodeHeaders(headers);
    return cookieValues(headers);
  }

  static std::vector<std::string> cookieValues(const Http::RequestHeaderMap& headers) {
    std::vector<std::string> values;
    const auto cookie_headers = headers.get(Http::LowerCaseString("cookie"));
    for (size_t i = 0; i < cookie_headers.size(); i++) {
      values.emplace_back(cookie_headers[i]->value().getStringView());
    }
    return values;
  }

  NiceMock<Server::Configuration::MockFactoryContext> context_;
  HeaderMutationConfigSharedPtr config_;
  std::vector<PerRouteHeaderMutationSharedPtr> route_configs_;
};

TEST_F(RequestCookieMutationTest, DisallowedCookies) {
  initialize(R"EOF(
  mutations:
    request_cookie_rules:
      disallowed_cookies:
        patterns:
        - exact: "b"
        - prefix: "id-"
  )EOF");

  EXPECT_THAT(decodeCookies({"a=1; b=2; c=3; id-x=4; id-y=5"}), testing::ElementsAre("a=1; c=3"));
  // Every cookie with a matching name is removed.
  EXPECT_THAT(decodeCookies({"b=1; a=2; b=3"}), testing::ElementsAre("a=2"));
  // Matching is case-sensitive unless the matcher sets ignore_case.
  EXPECT_THAT(decodeCookies({"B=1; b=2"}), testing::ElementsAre("B=1"));
  // Whitespace around a name does not prevent a removal.
  EXPECT_THAT(decodeCookies({"a=1; b =2;\tb=3; id-z = 4"}), testing::ElementsAre("a=1"));
  // An entry without '=' that does not match is kept.
  EXPECT_THAT(decodeCookies({"flag; b=2"}), testing::ElementsAre("flag"));
}

TEST_F(RequestCookieMutationTest, DisallowedCookiesMatchEntriesWithoutEquals) {
  initialize(R"EOF(
  mutations:
    request_cookie_rules:
      disallowed_cookies:
        patterns:
        - exact: "b"
        - prefix: "id-"
  )EOF");

  // Some parsers read an entry without '=' as a name with an empty value, so its whole text is
  // matched against the disallowed list.
  EXPECT_THAT(decodeCookies({"a=1; b"}), testing::ElementsAre("a=1"));
  EXPECT_THAT(decodeCookies({"b; a=1; id-x"}), testing::ElementsAre("a=1"));
  // Whitespace around the entry does not prevent a removal.
  EXPECT_THAT(decodeCookies({"a=1;  b\t; c"}), testing::ElementsAre("a=1; c"));
  // An entry left alone in its header removes the header.
  EXPECT_THAT(decodeCookies({"a=1", "b"}), testing::ElementsAre("a=1"));
  // Entries that do not match are kept, and the header is not modified.
  EXPECT_THAT(decodeCookies({"a=1;bb;  c"}), testing::ElementsAre("a=1;bb;  c"));
}

TEST_F(RequestCookieMutationTest, EntriesWithoutEqualsAreNeverAllowed) {
  initialize(R"EOF(
  mutations:
    request_cookie_rules:
      allowed_cookies:
        patterns:
        - exact: "a"
        - exact: "flag"
      disallowed_cookies:
        patterns:
        - exact: "b"
  )EOF");

  // An entry without '=' is removed when allowed_cookies is set, even if its text matches.
  EXPECT_THAT(decodeCookies({"a=1; flag; b; flag=2"}), testing::ElementsAre("a=1; flag=2"));
}

TEST_F(RequestCookieMutationTest, IgnoreCase) {
  initialize(R"EOF(
  mutations:
    request_cookie_rules:
      disallowed_cookies:
        patterns:
        - exact: "b"
          ignore_case: true
  )EOF");

  EXPECT_THAT(decodeCookies({"a=1; B=2; b=3"}), testing::ElementsAre("a=1"));
}

TEST_F(RequestCookieMutationTest, OtherCookiesAreKeptAsTheyAre) {
  initialize(R"EOF(
  mutations:
    request_cookie_rules:
      disallowed_cookies:
        patterns:
        - exact: "b"
  )EOF");

  // Quoted values, values with '=' and entries without '=' are kept as they are. Only the
  // separators and the whitespace around each cookie are rewritten.
  EXPECT_THAT(decodeCookies({R"(a="x=y";flag;  b=2 ;c=3==;;)"}),
              testing::ElementsAre(R"(a="x=y"; flag; c=3==)"));
  // An empty name only matches a pattern that matches the empty string.
  EXPECT_THAT(decodeCookies({"=1; b=2"}), testing::ElementsAre("=1"));
}

TEST_F(RequestCookieMutationTest, HeaderNotModifiedWhenNothingIsRemoved) {
  initialize(R"EOF(
  mutations:
    request_cookie_rules:
      disallowed_cookies:
        patterns:
        - exact: "b"
  )EOF");

  EXPECT_THAT(decodeCookies({"a=1;c=2;;  ab=3"}), testing::ElementsAre("a=1;c=2;;  ab=3"));
  EXPECT_THAT(decodeCookies({"a=1", "c=2"}), testing::ElementsAre("a=1", "c=2"));
  EXPECT_THAT(decodeCookies({}), testing::IsEmpty());
}

TEST_F(RequestCookieMutationTest, HeaderRemovedWhenEveryCookieIsRemoved) {
  initialize(R"EOF(
  mutations:
    request_cookie_rules:
      disallowed_cookies:
        patterns:
        - exact: "a"
  )EOF");

  EXPECT_THAT(decodeCookies({"a=1; a=2"}), testing::IsEmpty());
  EXPECT_THAT(decodeCookies({"a=1", "a=2"}), testing::IsEmpty());
}

TEST_F(RequestCookieMutationTest, MultipleCookieHeaders) {
  initialize(R"EOF(
  mutations:
    request_cookie_rules:
      disallowed_cookies:
        patterns:
        - exact: "b"
  )EOF");

  // One header is kept per original header, and a header left empty is dropped.
  EXPECT_THAT(decodeCookies({"a=1; b=2", "b=3", "c=4"}), testing::ElementsAre("a=1", "c=4"));
}

TEST_F(RequestCookieMutationTest, AllowedCookies) {
  initialize(R"EOF(
  mutations:
    request_cookie_rules:
      allowed_cookies:
        patterns:
        - exact: "a"
        - prefix: "x-"
  )EOF");

  // Entries without '=' are removed too.
  EXPECT_THAT(decodeCookies({"a=1; flag; b=2; x-1=3; a=4"}),
              testing::ElementsAre("a=1; x-1=3; a=4"));
  EXPECT_THAT(decodeCookies({"a=1; x-2=2"}), testing::ElementsAre("a=1; x-2=2"));
  EXPECT_THAT(decodeCookies({"b=1; flag"}), testing::IsEmpty());
}

TEST_F(RequestCookieMutationTest, DisallowedCookiesOverrideAllowedCookies) {
  initialize(R"EOF(
  mutations:
    request_cookie_rules:
      allowed_cookies:
        patterns:
        - prefix: "a"
      disallowed_cookies:
        patterns:
        - exact: "a2"
        - exact: "b"
  )EOF");

  // a1: allowed only, kept. a2: allowed and disallowed, removed. b: disallowed only, removed.
  // c: in neither list, removed because allowed_cookies is set.
  EXPECT_THAT(decodeCookies({"a1=1; a2=2; b=3; c=4"}), testing::ElementsAre("a1=1"));
}

TEST_F(RequestCookieMutationTest, EmptyRulesDoNothing) {
  initialize(R"EOF(
  mutations:
    request_cookie_rules: {}
  )EOF");

  EXPECT_THAT(decodeCookies({"a=1; flag"}), testing::ElementsAre("a=1; flag"));
}

TEST_F(RequestCookieMutationTest, AppliedAfterRequestMutationsAndBeforeQueryParameters) {
  initialize(R"EOF(
  mutations:
    request_mutations:
    - append:
        header:
          key: "cookie"
          value: "added=1; other=2"
        append_action: "ADD_IF_ABSENT"
    request_cookie_rules:
      disallowed_cookies:
        patterns:
        - exact: "added"
    query_parameter_mutations:
    - remove: "flag"
  )EOF");

  Http::TestRequestHeaderMapImpl headers{
      {":method", "GET"}, {":path", "/path?flag=1"}, {":scheme", "http"}, {":authority", "host"}};
  decodeHeaders(headers);
  EXPECT_THAT(cookieValues(headers), testing::ElementsAre("other=2"));
  EXPECT_EQ("/path", headers.getPathValue());
}

TEST_F(RequestCookieMutationTest, EveryLevelIsApplied) {
  initialize(R"EOF(
  mutations:
    request_cookie_rules:
      allowed_cookies:
        patterns:
        - exact: "a"
        - exact: "b"
        - exact: "c"
  )EOF",
             {R"EOF(
  mutations:
    request_cookie_rules:
      allowed_cookies:
        patterns:
        - exact: "b"
        - exact: "c"
        - exact: "d"
  )EOF",
              R"EOF(
  mutations:
    request_cookie_rules:
      disallowed_cookies:
        patterns:
        - exact: "c"
  )EOF"});

  // Only the cookies kept at every level remain, and 'c' is removed by a route level. The result
  // does not depend on the order of the levels, because every level only removes cookies.
  EXPECT_THAT(decodeCookies({"a=1; b=2; c=3; d=4; e=5"}), testing::ElementsAre("b=2"));
}

TEST_F(RequestCookieMutationTest, CookieAddedByLaterLevelIsForwarded) {
  initialize(R"EOF(
  mutations:
    request_cookie_rules:
      disallowed_cookies:
        patterns:
        - exact: "a"
  )EOF",
             {R"EOF(
  mutations:
    request_mutations:
    - append:
        header:
          key: "cookie"
          value: "a=1"
        append_action: "APPEND_IF_EXISTS_OR_ADD"
  )EOF"});

  // The filter level removes the 'a' cookie of the request, but it does not check the one that the
  // route level adds after it.
  EXPECT_THAT(decodeCookies({"a=0; b=2"}), testing::ElementsAre("b=2", "a=1"));
}


TEST(HeaderMutationFilterTest, QueryMutationPreservesEncodedParametersTest) {
  const std::string config_yaml = R"EOF(
  mutations:
    query_parameter_mutations:
    - append:
        record:
          key: "c"
          value: "v#w"
        action: "APPEND_IF_EXISTS_OR_ADD"
    - append:
        record:
          key: "a"
          value: "p&q"
        action: "OVERWRITE_IF_EXISTS"
  )EOF";

  NiceMock<Server::Configuration::MockFactoryContext> context;

  ProtoConfig proto_config;
  TestUtility::loadFromYaml(config_yaml, proto_config);
  absl::Status creation_status = absl::OkStatus();
  HeaderMutationConfigSharedPtr global_config =
      std::make_shared<HeaderMutationConfig>(proto_config, context, creation_status);
  ASSERT_TRUE(creation_status.ok()) << creation_status.message();

  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

    HeaderMutation filter{global_config};
    filter.setDecoderFilterCallbacks(decoder_callbacks);
    filter.setEncoderFilterCallbacks(encoder_callbacks);

    Envoy::Http::TestRequestHeaderMapImpl request_headers = {
        {":method", "GET"},
        {":path", "/path?a=1%26b=%23x"},
        {":scheme", "http"},
        {":authority", "host"}};

    filter.decodeHeaders(request_headers, false);

    // Parameters the filter does not touch are re-serialized byte-for-byte ('%26' stays an
    // encoded '&', '%23' stays an encoded '#') and the mutation values are URL-encoded exactly
    // once. Mutations are applied in key order of the sorted map ('a', then the append of 'c').
    EXPECT_EQ("/path?a=p%26q&b=%23x&c=v%23w", request_headers.getPathValue());
  }
}

} // namespace
} // namespace HeaderMutation
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy

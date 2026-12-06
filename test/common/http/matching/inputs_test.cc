#include <cstddef>
#include <memory>

#include "envoy/common/exception.h"
#include "envoy/http/filter.h"
#include "envoy/matcher/matcher.h"
#include "envoy/registry/registry.h"

#include "source/common/http/matching/data_impl.h"
#include "source/common/http/matching/inputs.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/socket_impl.h"
#include "source/common/protobuf/message_validator_impl.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/extensions/matching/network/common/inputs.h"

#include "test/test_common/test_time.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Http {
namespace Matching {

std::shared_ptr<Network::ConnectionInfoSetterImpl> connectionInfoProvider() {
  CONSTRUCT_ON_FIRST_USE(std::shared_ptr<Network::ConnectionInfoSetterImpl>,
                         std::make_shared<Network::ConnectionInfoSetterImpl>(
                             std::make_shared<Network::Address::Ipv4Instance>(80),
                             std::make_shared<Network::Address::Ipv4Instance>(80)));
}

StreamInfo::StreamInfoImpl createStreamInfo() {
  CONSTRUCT_ON_FIRST_USE(
      StreamInfo::StreamInfoImpl,
      StreamInfo::StreamInfoImpl(Http::Protocol::Http2, Event::GlobalTimeSystem().timeSystem(),
                                 connectionInfoProvider(),
                                 StreamInfo::FilterState::LifeSpan::FilterChain));
}

TEST(MatchingData, HttpRequestHeadersDataInput) {
  HttpRequestHeadersDataInput input("header");
  HttpMatchingDataImpl data(createStreamInfo());

  {
    TestRequestHeaderMapImpl request_headers({{"header", "bar"}});
    data.onRequestHeaders(request_headers);

    EXPECT_EQ(input.get(data).stringData().value(), "bar");
  }

  {
    TestRequestHeaderMapImpl request_headers({{"not-header", "baz"}});
    data.onRequestHeaders(request_headers);
    auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, HttpRequestHeadersDataInputSingleValueIsView) {
  HttpRequestHeadersDataInput input("header");
  HttpMatchingDataImpl data(createStreamInfo());
  const std::string value(64, 'a');
  TestRequestHeaderMapImpl request_headers({{"header", value}});
  data.onRequestHeaders(request_headers);

  const auto result = input.get(data);
  const absl::string_view header_value =
      request_headers.get(LowerCaseString("header"))[0]->value().getStringView();
  ASSERT_TRUE(result.stringData().has_value());
  EXPECT_EQ(result.stringData()->data(), header_value.data());
  EXPECT_EQ(*result.stringData(), value);
}

TEST(MatchingData, HttpRequestHeadersDataInputMultipleValues) {
  HttpRequestHeadersDataInput input("header");
  HttpMatchingDataImpl data(createStreamInfo());
  TestRequestHeaderMapImpl request_headers({{"header", "foo"}, {"header", "bar"}});
  data.onRequestHeaders(request_headers);

  EXPECT_EQ(input.get(data).stringData().value(), "foo,bar");
}

TEST(MatchingData, HttpRequestTrailersDataInput) {
  HttpRequestTrailersDataInput input("header");
  HttpMatchingDataImpl data(createStreamInfo());

  {
    TestRequestTrailerMapImpl request_trailers({{"header", "bar"}});
    data.onRequestTrailers(request_trailers);

    auto result = input.get(data);
    EXPECT_EQ(result.stringData().value(), "bar");
  }

  {
    TestRequestTrailerMapImpl request_trailers({{"not-header", "baz"}});
    data.onRequestTrailers(request_trailers);
    auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, HttpResponseHeadersDataInput) {
  HttpResponseHeadersDataInput input("header");
  Network::ConnectionInfoSetterImpl connection_info_provider(
      std::make_shared<Network::Address::Ipv4Instance>(80),
      std::make_shared<Network::Address::Ipv4Instance>(80));
  HttpMatchingDataImpl data(createStreamInfo());

  {
    TestResponseHeaderMapImpl response_headers({{"header", "bar"}});
    data.onResponseHeaders(response_headers);

    auto result = input.get(data);
    EXPECT_EQ(result.stringData().value(), "bar");
  }

  {
    TestResponseHeaderMapImpl response_headers({{"not-header", "baz"}});
    data.onResponseHeaders(response_headers);
    auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, HttpResponseTrailersDataInput) {
  HttpResponseTrailersDataInput input("header");
  Network::ConnectionInfoSetterImpl connection_info_provider(
      std::make_shared<Network::Address::Ipv4Instance>(80),
      std::make_shared<Network::Address::Ipv4Instance>(80));
  HttpMatchingDataImpl data(createStreamInfo());

  {
    TestResponseTrailerMapImpl response_trailers({{"header", "bar"}});
    data.onResponseTrailers(response_trailers);

    auto result = input.get(data);
    EXPECT_EQ(result.stringData().value(), "bar");
  }

  {
    TestResponseTrailerMapImpl response_trailers({{"not-header", "baz"}});
    data.onResponseTrailers(response_trailers);
    auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, HttpRequestQueryParamsDataInput) {
  Network::ConnectionInfoSetterImpl connection_info_provider(
      std::make_shared<Network::Address::Ipv4Instance>(80),
      std::make_shared<Network::Address::Ipv4Instance>(80));
  HttpMatchingDataImpl data(createStreamInfo());

  {
    HttpRequestQueryParamsDataInput input("arg");
    auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::NotAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  {
    HttpRequestQueryParamsDataInput input("user name");
    TestRequestHeaderMapImpl request_headers({{":path", "/test?user%20name=foo%20bar"}});
    data.onRequestHeaders(request_headers);

    EXPECT_EQ(input.get(data).stringData().value(), "foo bar");
  }

  {
    HttpRequestQueryParamsDataInput input("username");
    TestRequestHeaderMapImpl request_headers({{":path", "/test?username=fooA&username=fooB"}});
    data.onRequestHeaders(request_headers);

    EXPECT_EQ(input.get(data).stringData().value(), "fooA");
  }

  {
    HttpRequestQueryParamsDataInput input("username");
    TestRequestHeaderMapImpl request_headers({{":path", "/test"}});
    data.onRequestHeaders(request_headers);

    const auto result = input.get(data);

    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  {
    HttpRequestQueryParamsDataInput input("username");
    TestRequestHeaderMapImpl request_headers;
    data.onRequestHeaders(request_headers);

    const auto result = input.get(data);

    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, HttpRequestQueryParamsDataInputEdgeCasesAndFragments) {
  HttpMatchingDataImpl data(createStreamInfo());

  // Empty query string returns NoData.
  {
    HttpRequestQueryParamsDataInput input("foo");
    TestRequestHeaderMapImpl request_headers({{":path", "/test?"}});
    data.onRequestHeaders(request_headers);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  // Fragment after query value is stripped and does not leak into the matched value.
  {
    HttpRequestQueryParamsDataInput input("foo");
    TestRequestHeaderMapImpl request_headers({{":path", "/test?foo=bar#section&baz=1"}});
    data.onRequestHeaders(request_headers);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "bar");

    HttpRequestQueryParamsDataInput fragment_param("baz");
    const auto fragment_result = fragment_param.get(data);
    EXPECT_EQ(fragment_result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(fragment_result.stringData(), std::nullopt);
  }

  // A '?' inside a fragment is not treated as a query string.
  {
    HttpRequestQueryParamsDataInput input("foo");
    TestRequestHeaderMapImpl request_headers({{":path", "/test#?foo=bar"}});
    data.onRequestHeaders(request_headers);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  // Valueless and empty-value parameters, duplicate ampersands, and '=' inside values.
  {
    TestRequestHeaderMapImpl request_headers(
        {{":path", "/test?flag&empty=&&token=abc=def&tail#frag"}});
    data.onRequestHeaders(request_headers);

    EXPECT_EQ(HttpRequestQueryParamsDataInput("flag").get(data).stringData().value(), "");
    EXPECT_EQ(HttpRequestQueryParamsDataInput("empty").get(data).stringData().value(), "");
    EXPECT_EQ(HttpRequestQueryParamsDataInput("token").get(data).stringData().value(), "abc=def");
    EXPECT_EQ(HttpRequestQueryParamsDataInput("tail").get(data).stringData().value(), "");
  }

  // Percent-encoded keys/values, invalid hex escapes, and encoded first occurrence of repeated key.
  {
    TestRequestHeaderMapImpl request_headers(
        {{":path", "/test?a%26b=c%26d&%61=first&a=second&params_%xy_%%yz=%xy%%yz&trunc=foo%2#f"}});
    data.onRequestHeaders(request_headers);

    EXPECT_EQ(HttpRequestQueryParamsDataInput("a&b").get(data).stringData().value(), "c&d");
    EXPECT_EQ(HttpRequestQueryParamsDataInput("a").get(data).stringData().value(), "first");
    EXPECT_EQ(HttpRequestQueryParamsDataInput("params_%xy_%%yz").get(data).stringData().value(),
              "%xy%%yz");
    EXPECT_EQ(HttpRequestQueryParamsDataInput("trunc").get(data).stringData().value(), "foo%2");
  }

  // Factory rejects empty query_param via PGV validation.
  {
    HttpRequestQueryParamsDataInputFactory factory;
    envoy::type::matcher::v3::HttpRequestQueryParamMatchInput config;
    ProtobufMessage::NullValidationVisitorImpl validation_visitor;
    EXPECT_THROW(factory.createDataInputFactoryCb(config, validation_visitor), EnvoyException);
  }
}

TEST(MatchingData, HttpRequestQueryParamsDataInputUnencodedValueIsView) {
  HttpMatchingDataImpl data(createStreamInfo());
  const std::string long_value(64, 'v');
  const std::string path = "/test?other=1&key=" + long_value + "&tail=2#frag";
  TestRequestHeaderMapImpl request_headers({{":path", path}});
  data.onRequestHeaders(request_headers);

  HttpRequestQueryParamsDataInput input("key");
  const auto result = input.get(data);
  ASSERT_TRUE(result.stringData().has_value());
  EXPECT_EQ(*result.stringData(), long_value);
  const absl::string_view header_path = request_headers.getPathValue();
  const size_t value_offset = header_path.find(long_value);
  ASSERT_NE(value_offset, absl::string_view::npos);
  EXPECT_EQ(result.stringData()->data(), header_path.data() + value_offset);
}

TEST(MatchingData, FilterStateInput) {
  StreamInfo::StreamInfoImpl stream_info(createStreamInfo());
  HttpMatchingDataImpl data(stream_info);

  {
    Network::Matching::FilterStateInput<HttpMatchingData> input("filter_state_key");
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  stream_info.filterState()->setData("unknown_key",
                                     std::make_shared<Router::StringAccessorImpl>("some_value"),
                                     StreamInfo::FilterState::LifeSpan::Connection);

  {
    Network::Matching::FilterStateInput<HttpMatchingData> input("filter_state_key");
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  stream_info.filterState()->setData(
      "filter_state_key", std::make_shared<Router::StringAccessorImpl>("filter_state_value"),
      StreamInfo::FilterState::LifeSpan::Connection);

  {
    Network::Matching::FilterStateInput<HttpMatchingData> input("filter_state_key");
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "filter_state_value");
  }
}

TEST(MatchingData, HttpRequestPathDataInput) {
  StreamInfo::StreamInfoImpl stream_info(createStreamInfo());
  HttpMatchingDataImpl data(stream_info);

  // Request headers not available yet.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/false, /*ensure_trailing_slash=*/false);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::NotAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  // Missing :path header when request headers are present.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/false, /*ensure_trailing_slash=*/false);
    TestRequestHeaderMapImpl request_headers({{"host", "example.com"}});
    data.onRequestHeaders(request_headers);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  // Case-sensitive clean path strips query parameters and fragment (zero-copy view).
  {
    HttpRequestPathDataInput input(/*ignore_case=*/false, /*ensure_trailing_slash=*/false);
    TestRequestHeaderMapImpl request_headers({{":path", "/Api/V1/Items?foo=bar&baz=1#section"}});
    data.onRequestHeaders(request_headers);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    ASSERT_TRUE(result.stringData().has_value());
    EXPECT_EQ(*result.stringData(), "/Api/V1/Items");
    EXPECT_EQ(result.stringData()->data(), request_headers.getPathValue().data());
  }

  // Fragment before '?' strips from the first '#' as well.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/false, /*ensure_trailing_slash=*/false);
    TestRequestHeaderMapImpl request_headers({{":path", "/Api/V1#section?notquery"}});
    data.onRequestHeaders(request_headers);
    const auto result = input.get(data);
    ASSERT_TRUE(result.stringData().has_value());
    EXPECT_EQ(*result.stringData(), "/Api/V1");
    EXPECT_EQ(result.stringData()->data(), request_headers.getPathValue().data());
  }

  // Case-insensitive clean path lowercases ASCII characters (including percent-encoded hex digits),
  // leaves non-ASCII UTF-8 bytes untouched, and strips query/fragment.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/true, /*ensure_trailing_slash=*/false);
    TestRequestHeaderMapImpl request_headers({{":path", "/Api/V1/%2FItems/\xC3\x89?Foo=Bar#Top"}});
    data.onRequestHeaders(request_headers);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "/api/v1/%2fitems/\xC3\x89");
  }

  // Matrix parameters (';param') are preserved as part of the path.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/false, /*ensure_trailing_slash=*/false);
    HttpRequestPathDataInput slash_input(/*ignore_case=*/false, /*ensure_trailing_slash=*/true);
    TestRequestHeaderMapImpl request_headers({{":path", "/api;v=1/items;x=2?q=1"}});
    data.onRequestHeaders(request_headers);
    EXPECT_EQ(input.get(data).stringData().value(), "/api;v=1/items;x=2");
    EXPECT_EQ(slash_input.get(data).stringData().value(), "/api;v=1/items;x=2/");
  }

  // ensure_trailing_slash appends '/' when missing, preserves existing '/', and handles root '/'.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/false, /*ensure_trailing_slash=*/true);

    TestRequestHeaderMapImpl root_headers({{":path", "/?q=1"}});
    data.onRequestHeaders(root_headers);
    const auto root_result = input.get(data);
    ASSERT_TRUE(root_result.stringData().has_value());
    EXPECT_EQ(*root_result.stringData(), "/");
    EXPECT_EQ(root_result.stringData()->data(), root_headers.getPathValue().data());

    TestRequestHeaderMapImpl no_slash_headers({{":path", "/api?q=1#frag"}});
    data.onRequestHeaders(no_slash_headers);
    EXPECT_EQ(input.get(data).stringData().value(), "/api/");

    TestRequestHeaderMapImpl with_slash_headers({{":path", "/api/?q=1"}});
    data.onRequestHeaders(with_slash_headers);
    const auto with_slash_result = input.get(data);
    ASSERT_TRUE(with_slash_result.stringData().has_value());
    EXPECT_EQ(*with_slash_result.stringData(), "/api/");
    EXPECT_EQ(with_slash_result.stringData()->data(), with_slash_headers.getPathValue().data());

    TestRequestHeaderMapImpl empty_path_headers({{":path", "?q=1"}});
    data.onRequestHeaders(empty_path_headers);
    EXPECT_EQ(input.get(data).stringData().value(), "");
  }

  // Combined ignore_case + ensure_trailing_slash, including long (> SSO) paths and existing '/'.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/true, /*ensure_trailing_slash=*/true);
    TestRequestHeaderMapImpl request_headers({{":path", "/ApI/V1?Query=Upper"}});
    data.onRequestHeaders(request_headers);
    EXPECT_EQ(input.get(data).stringData().value(), "/api/v1/");

    TestRequestHeaderMapImpl upper_with_slash_headers({{":path", "/ApI/V1/?Query=Upper"}});
    data.onRequestHeaders(upper_with_slash_headers);
    EXPECT_EQ(input.get(data).stringData().value(), "/api/v1/");

    TestRequestHeaderMapImpl empty_headers({{":path", ""}});
    data.onRequestHeaders(empty_headers);
    EXPECT_EQ(input.get(data).stringData().value(), "");

    TestRequestHeaderMapImpl fragment_only_headers({{":path", "#FRAG"}});
    data.onRequestHeaders(fragment_only_headers);
    EXPECT_EQ(input.get(data).stringData().value(), "");

    const std::string long_lower = "/" + std::string(64, 'a');
    TestRequestHeaderMapImpl long_lower_headers({{":path", long_lower + "?q=1"}});
    data.onRequestHeaders(long_lower_headers);
    EXPECT_EQ(input.get(data).stringData().value(), long_lower + "/");

    const std::string long_upper = "/" + std::string(64, 'A');
    TestRequestHeaderMapImpl long_upper_headers({{":path", long_upper + "?q=1"}});
    data.onRequestHeaders(long_upper_headers);
    EXPECT_EQ(input.get(data).stringData().value(), long_lower + "/");

    TestRequestHeaderMapImpl long_upper_with_slash_headers({{":path", long_upper + "/?q=1"}});
    data.onRequestHeaders(long_upper_with_slash_headers);
    EXPECT_EQ(input.get(data).stringData().value(), long_lower + "/");
  }

  // Factory creation and registration.
  {
    auto* factory =
        Registry::FactoryRegistry<Matcher::DataInputFactory<HttpMatchingData>>::getFactory(
            "envoy.matching.inputs.request_path");
    ASSERT_NE(factory, nullptr);
    EXPECT_EQ(factory->name(), "envoy.matching.inputs.request_path");
    EXPECT_NE(factory->createEmptyConfigProto(), nullptr);
    envoy::type::matcher::v3::HttpRequestPathMatchInput config;
    config.set_ignore_case(true);
    config.set_ensure_trailing_slash(true);
    ProtobufMessage::NullValidationVisitorImpl validation_visitor;
    auto data_input = factory->createDataInputFactoryCb(config, validation_visitor)();
    TestRequestHeaderMapImpl request_headers({{":path", "/Users?id=7"}});
    data.onRequestHeaders(request_headers);
    EXPECT_EQ(data_input->get(data).stringData().value(), "/users/");
  }
}

TEST(MatchingData, HttpRequestPathDataInputZeroCopyFastPaths) {
  StreamInfo::StreamInfoImpl stream_info(createStreamInfo());
  HttpMatchingDataImpl data(stream_info);

  const std::string long_lower_no_slash = "/" + std::string(64, 'a');
  const std::string long_lower_with_slash = long_lower_no_slash + "/";
  const std::string long_mixed_with_slash = "/" + std::string(64, 'A') + "/";

  // Case-sensitive without trailing slash normalization returns a view.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/false, /*ensure_trailing_slash=*/false);
    TestRequestHeaderMapImpl request_headers({{":path", long_mixed_with_slash + "?q=1"}});
    data.onRequestHeaders(request_headers);
    const auto result = input.get(data);
    ASSERT_TRUE(result.stringData().has_value());
    EXPECT_EQ(*result.stringData(), long_mixed_with_slash);
    EXPECT_EQ(result.stringData()->data(), request_headers.getPathValue().data());
  }

  // ignore_case on an already-lowercase path returns a view without allocating.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/true, /*ensure_trailing_slash=*/false);
    TestRequestHeaderMapImpl request_headers({{":path", long_lower_no_slash + "?Q=UPPER"}});
    data.onRequestHeaders(request_headers);
    const auto result = input.get(data);
    ASSERT_TRUE(result.stringData().has_value());
    EXPECT_EQ(*result.stringData(), long_lower_no_slash);
    EXPECT_EQ(result.stringData()->data(), request_headers.getPathValue().data());
  }

  // ensure_trailing_slash on a path already ending in '/' returns a view without allocating.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/false, /*ensure_trailing_slash=*/true);
    TestRequestHeaderMapImpl request_headers({{":path", long_mixed_with_slash + "?q=1"}});
    data.onRequestHeaders(request_headers);
    const auto result = input.get(data);
    ASSERT_TRUE(result.stringData().has_value());
    EXPECT_EQ(*result.stringData(), long_mixed_with_slash);
    EXPECT_EQ(result.stringData()->data(), request_headers.getPathValue().data());
  }

  // ignore_case + ensure_trailing_slash on an already-lowercase path ending in '/' returns a view.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/true, /*ensure_trailing_slash=*/true);
    TestRequestHeaderMapImpl request_headers({{":path", long_lower_with_slash + "#FRAG"}});
    data.onRequestHeaders(request_headers);
    const auto result = input.get(data);
    ASSERT_TRUE(result.stringData().has_value());
    EXPECT_EQ(*result.stringData(), long_lower_with_slash);
    EXPECT_EQ(result.stringData()->data(), request_headers.getPathValue().data());
  }
}

} // namespace Matching
} // namespace Http
} // namespace Envoy

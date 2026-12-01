#include <memory>

#include "envoy/http/filter.h"

#include "source/common/http/matching/data_impl.h"
#include "source/common/http/matching/inputs.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/socket_impl.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/extensions/matching/network/common/inputs.h"

#include "test/test_common/test_time.h"
#include "test/test_common/utility.h"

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

    EXPECT_EQ(result.availability(), Matcher::DataAvailability::NotAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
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

  // Case-sensitive clean path strips query parameters and fragment.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/false, /*ensure_trailing_slash=*/false);
    TestRequestHeaderMapImpl request_headers({{":path", "/Api/V1/Items?foo=bar&baz=1#section"}});
    data.onRequestHeaders(request_headers);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "/Api/V1/Items");
  }

  // Case-insensitive clean path lowercases ASCII characters and strips query/fragment.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/true, /*ensure_trailing_slash=*/false);
    TestRequestHeaderMapImpl request_headers({{":path", "/Api/V1/Items?Foo=Bar#Top"}});
    data.onRequestHeaders(request_headers);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "/api/v1/items");
  }

  // ensure_trailing_slash appends '/' when missing, preserves existing '/', and handles root '/'.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/false, /*ensure_trailing_slash=*/true);

    TestRequestHeaderMapImpl root_headers({{":path", "/?q=1"}});
    data.onRequestHeaders(root_headers);
    EXPECT_EQ(input.get(data).stringData().value(), "/");

    TestRequestHeaderMapImpl no_slash_headers({{":path", "/api?q=1#frag"}});
    data.onRequestHeaders(no_slash_headers);
    EXPECT_EQ(input.get(data).stringData().value(), "/api/");

    TestRequestHeaderMapImpl with_slash_headers({{":path", "/api/?q=1"}});
    data.onRequestHeaders(with_slash_headers);
    EXPECT_EQ(input.get(data).stringData().value(), "/api/");

    TestRequestHeaderMapImpl empty_path_headers({{":path", "?q=1"}});
    data.onRequestHeaders(empty_path_headers);
    EXPECT_EQ(input.get(data).stringData().value(), "");
  }

  // Combined ignore_case + ensure_trailing_slash.
  {
    HttpRequestPathDataInput input(/*ignore_case=*/true, /*ensure_trailing_slash=*/true);
    TestRequestHeaderMapImpl request_headers({{":path", "/ApI/V1?Query=Upper"}});
    data.onRequestHeaders(request_headers);
    EXPECT_EQ(input.get(data).stringData().value(), "/api/v1/");
  }

  // Factory creation and registration.
  {
    HttpRequestPathDataInputFactory factory;
    EXPECT_EQ(factory.name(), "envoy.matching.inputs.request_path");
    envoy::type::matcher::v3::HttpRequestPathMatchInput config;
    config.set_ignore_case(true);
    config.set_ensure_trailing_slash(true);
    ProtobufMessage::NullValidationVisitorImpl validation_visitor;
    auto data_input = factory.createDataInputFactoryCb(config, validation_visitor)();
    TestRequestHeaderMapImpl request_headers({{":path", "/Users?id=7"}});
    data.onRequestHeaders(request_headers);
    EXPECT_EQ(data_input->get(data).stringData().value(), "/users/");
  }
}

} // namespace Matching
} // namespace Http
} // namespace Envoy

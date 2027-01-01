#include <optional>
#include <string>
#include <tuple>

#include "envoy/config/core/v3/extension.pb.h"
#include "envoy/extensions/common/matching/v3/extension_matcher.pb.validate.h"
#include "envoy/extensions/filters/http/composite/v3/composite.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/matcher/matcher.h"
#include "envoy/network/address.h"
#include "envoy/type/matcher/v3/http_inputs.pb.h"
#include "envoy/type/matcher/v3/http_inputs.pb.validate.h"

#include "source/common/http/matching/inputs.h"
#include "source/common/protobuf/protobuf.h"
#include "source/extensions/filters/http/match_delegate/config.h"

#include "test/common/grpc/grpc_client_integration.h"
#include "test/common/http/common.h"
#include "test/integration/filters/add_body_filter.pb.h"
#include "test/integration/filters/server_factory_context_filter_config.pb.h"
#include "test/integration/filters/set_response_code_filter_config.pb.h"
#include "test/integration/http_integration.h"
#include "test/mocks/http/mocks.h"
#include "test/proto/helloworld.pb.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_format.h"
#include "gtest/gtest.h"

namespace Envoy {

namespace {

using envoy::extensions::common::matching::v3::ExtensionWithMatcherPerRoute;
using envoy::extensions::filters::http::composite::v3::CompositePerRoute;
using envoy::extensions::filters::http::composite::v3::ExecuteFilterAction;
using envoy::type::matcher::v3::HttpRequestHeaderMatchInput;
using test::integration::filters::SetResponseCodeFilterConfig;
using test::integration::filters::SetResponseCodeFilterConfigDual;
using test::integration::filters::SetResponseCodePerRouteFilterConfig;
using test::integration::filters::SetResponseCodePerRouteFilterConfigDual;
using testing::Ge;
using xds::type::matcher::v3::Matcher_OnMatch;

// Returns the complete YAML for a composite filter config, wrapping the given matcher_yaml.
// For inline matcher: uses the Composite type with a "matcher:" key.
// For ExtensionWithMatcher: uses the ExtensionWithMatcher type with an "xds_matcher:" key.
// If matcher_yaml is empty, generates a config without any matcher section.
std::string buildCompositeFilterConfig(const std::string& name, bool use_inline_matcher,
                                       const std::string& matcher_yaml = "") {
  if (use_inline_matcher) {
    std::string config = absl::StrFormat(R"EOF(
      name: %s
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.Composite
)EOF",
                                         name);
    if (!matcher_yaml.empty()) {
      config += "        matcher:\n";
      config += matcher_yaml;
    }
    return config;
  }
  std::string config = absl::StrFormat(R"EOF(
      name: %s
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.common.matching.v3.ExtensionWithMatcher
        extension_config:
          name: composite
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.Composite
)EOF",
                                       name);
  if (!matcher_yaml.empty()) {
    config += "        xds_matcher:\n";
    config += matcher_yaml;
  }
  return config;
}

struct CompositeFilterTestParams {
  Network::Address::IpVersion version{};
  bool is_downstream{};
  bool is_dual_factory{};
  bool use_inline_matcher{};
};

class CompositeFilterIntegrationTest : public testing::TestWithParam<CompositeFilterTestParams>,
                                       public HttpIntegrationTest {
public:
  CompositeFilterIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam().version),
        downstream_filter_(GetParam().is_downstream), is_dual_factory_(GetParam().is_dual_factory),
        proto_type_(is_dual_factory_ ? proto_type_dual_ : proto_type_downstream_),
        use_inline_matcher_(GetParam().use_inline_matcher) {}

  ExtensionWithMatcherPerRoute createPerRouteConfig(
      std::function<void(envoy::config::core::v3::TypedExtensionConfig*)> base_action_function) {

    ExtensionWithMatcherPerRoute per_route_config;
    auto matcher_tree = per_route_config.mutable_xds_matcher()->mutable_matcher_tree();

    auto matcher_input = matcher_tree->mutable_input();
    matcher_input->set_name("request-headers");
    HttpRequestHeaderMatchInput match_input;
    match_input.set_header_name("match-header");
    std::ignore = matcher_input->mutable_typed_config()->PackFrom(match_input);

    auto map = matcher_tree->mutable_exact_match_map()->mutable_map();
    Matcher_OnMatch match;
    auto mutable_action = match.mutable_action();
    mutable_action->set_name("composite-action");

    ExecuteFilterAction filter_action;
    base_action_function(filter_action.mutable_typed_config());
    std::ignore = mutable_action->mutable_typed_config()->PackFrom(filter_action);

    (*map)["match"] = match;
    return per_route_config;
  }

  template <class ProtoConfig>
  void addPerRouteResponseCodeFilterTyped(const std::string& filter_name,
                                          const std::string& route_prefix, const int& code,
                                          bool response_prefix = false) {
    if (use_inline_matcher_) {
      // For inline matcher, pack CompositePerRoute instead of ExtensionWithMatcherPerRoute.
      ProtoConfig set_response_code;
      set_response_code.set_code(code);
      if (response_prefix) {
        set_response_code.set_prefix("skipLocalReplyAndContinue");
      }

      CompositePerRoute per_route;
      auto* matcher_tree = per_route.mutable_matcher()->mutable_matcher_tree();
      auto* matcher_input = matcher_tree->mutable_input();
      matcher_input->set_name("request-headers");
      HttpRequestHeaderMatchInput match_input;
      match_input.set_header_name("match-header");
      std::ignore = matcher_input->mutable_typed_config()->PackFrom(match_input);

      auto* map = matcher_tree->mutable_exact_match_map()->mutable_map();
      Matcher_OnMatch on_match;
      auto* mutable_action = on_match.mutable_action();
      mutable_action->set_name("composite-action");
      ExecuteFilterAction filter_action;
      filter_action.mutable_typed_config()->set_name("set-response-code-filter");
      std::ignore =
          filter_action.mutable_typed_config()->mutable_typed_config()->PackFrom(set_response_code);
      std::ignore = mutable_action->mutable_typed_config()->PackFrom(filter_action);
      (*map)["match"] = on_match;

      config_helper_.addConfigModifier([per_route, filter_name,
                                        route_prefix](ConfigHelper::HttpConnectionManager& cm) {
        auto* vh = cm.mutable_route_config()->mutable_virtual_hosts(0);
        auto* route = vh->mutable_routes()->Mutable(0);
        route->mutable_match()->set_prefix(route_prefix);
        route->mutable_route()->set_cluster("cluster_0");
        std::ignore = (*route->mutable_typed_per_filter_config())[filter_name].PackFrom(per_route);
      });
    } else {
      ProtoConfig set_response_code;
      set_response_code.set_code(code);
      if (response_prefix) {
        set_response_code.set_prefix("skipLocalReplyAndContinue");
      }
      auto per_route_config = createPerRouteConfig([set_response_code](auto* cfg) {
        cfg->set_name("set-response-code-filter");
        std::ignore = cfg->mutable_typed_config()->PackFrom(set_response_code);
      });
      config_helper_.addConfigModifier(
          [per_route_config, filter_name, route_prefix](ConfigHelper::HttpConnectionManager& cm) {
            auto* vh = cm.mutable_route_config()->mutable_virtual_hosts(0);
            auto* route = vh->mutable_routes()->Mutable(0);
            route->mutable_match()->set_prefix(route_prefix);
            route->mutable_route()->set_cluster("cluster_0");
            std::ignore =
                (*route->mutable_typed_per_filter_config())[filter_name].PackFrom(per_route_config);
          });
    }
  }

  void addPerRouteResponseCodeFilter(const std::string& filter_name,
                                     const std::string& route_prefix, const int& code,
                                     bool response_prefix = false) {
    if (is_dual_factory_) {
      addPerRouteResponseCodeFilterTyped<SetResponseCodeFilterConfigDual>(filter_name, route_prefix,
                                                                          code, response_prefix);
    } else {
      addPerRouteResponseCodeFilterTyped<SetResponseCodeFilterConfig>(filter_name, route_prefix,
                                                                      code, response_prefix);
    }
  }

  template <class PerRouteProtoConfig>
  void addResponseCodeFilterPerRouteConfigTyped(const std::string& filter_name,
                                                const std::string& route_prefix, const int& code,
                                                bool response_prefix = false) {
    PerRouteProtoConfig set_response_code_per_route_config;
    set_response_code_per_route_config.set_code(code);
    if (response_prefix) {
      set_response_code_per_route_config.set_prefix("skipLocalReplyAndContinue");
    }
    config_helper_.addConfigModifier([set_response_code_per_route_config, filter_name,
                                      route_prefix](ConfigHelper::HttpConnectionManager& cm) {
      auto* vh = cm.mutable_route_config()->mutable_virtual_hosts(0);
      auto* route = vh->mutable_routes()->Mutable(0);
      route->mutable_match()->set_prefix(route_prefix);
      route->mutable_route()->set_cluster("cluster_0");
      std::ignore = (*route->mutable_typed_per_filter_config())[filter_name].PackFrom(
          set_response_code_per_route_config);
    });
  }

  void addResponseCodeFilterPerRouteConfig(const std::string& filter_name,
                                           const std::string& route_prefix, const int& code,
                                           bool response_prefix = false) {
    if (is_dual_factory_) {
      addResponseCodeFilterPerRouteConfigTyped<SetResponseCodePerRouteFilterConfigDual>(
          filter_name, route_prefix, code, response_prefix);
    } else {
      addResponseCodeFilterPerRouteConfigTyped<SetResponseCodePerRouteFilterConfig>(
          filter_name, route_prefix, code, response_prefix);
    }
  }

  void prependCompositeFilter(const std::string& name = "composite") {
    const std::string matcher_yaml = absl::StrFormat(R"EOF(          matcher_tree:
            input:
              name: request-headers
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: match-header
            exact_match_map:
              map:
                match:
                  action:
                    name: composite-action
                    typed_config:
                      "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
                      typed_config:
                        name: set-response-code
                        typed_config:
                          "@type": type.googleapis.com/test.integration.filters.%s
                          code: 403
)EOF",
                                                     proto_type_);
    config_helper_.prependFilter(
        buildCompositeFilterConfig(name, use_inline_matcher_, matcher_yaml), downstream_filter_);
  }

  void prependCompositeFilterResponseMatcher(const std::string& name = "composite") {
    const std::string matcher_yaml = R"EOF(          matcher_list:
            matchers:
              - predicate:
                  and_matcher:
                    predicate:
                      - single_predicate:
                          input:
                            name: request-header-match
                            typed_config:
                              "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                              header_name: match-header
                          value_match:
                            exact: match
                      - single_predicate:
                          input:
                            name: response-header-match
                            typed_config:
                              "@type": type.googleapis.com/envoy.type.matcher.v3.HttpResponseHeaderMatchInput
                              header_name: match-response
                          value_match:
                            exact: match
                on_match:
                  action:
                    name: composite-action
                    typed_config:
                      "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
                      typed_config:
                        name: local-reply-during-encode
                        typed_config:
                          "@type": type.googleapis.com/test.integration.filters.LocalReplyDuringEncodeConfig
)EOF";
    config_helper_.prependFilter(
        buildCompositeFilterConfig(name, use_inline_matcher_, matcher_yaml), downstream_filter_);
  }

  void prependCompositeDynamicFilter(const std::string& name = "composite",
                                     const std::string& path = "set_response_code.yaml",
                                     bool sampling = true) {
    int numerator = 100;
    if (!sampling) {
      numerator = 0;
    }
    const std::string matcher_yaml = absl::StrFormat(R"EOF(          matcher_tree:
            input:
              name: request-headers
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: match-header
            exact_match_map:
              map:
                match:
                  action:
                    name: composite-action
                    typed_config:
                        "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
                        sample_percent:
                          default_value:
                            numerator: %d
                            denominator: HUNDRED
                        dynamic_config:
                          name: set-response-code
                          config_discovery:
                            config_source:
                                path_config_source:
                                  path: "{{ test_tmpdir }}/%s"
                            type_urls:
                            - type.googleapis.com/test.integration.filters.%s
)EOF",
                                                     numerator, path, proto_type_);
    config_helper_.prependFilter(TestEnvironment::substitute(buildCompositeFilterConfig(
                                     name, use_inline_matcher_, matcher_yaml)),
                                 downstream_filter_);

    TestEnvironment::writeStringToFileForTest("set_response_code.yaml",
                                              absl::StrFormat(R"EOF(
resources:
  - "@type": type.googleapis.com/envoy.config.core.v3.TypedExtensionConfig
    name: set-response-code
    typed_config:
      "@type": type.googleapis.com/test.integration.filters.%s
      code: 403)EOF",
                                                              proto_type_),
                                              false);
  }

  void prependMissingCompositeDynamicFilter(const std::string& name = "composite") {
    const std::string matcher_yaml = absl::StrFormat(R"EOF(          matcher_tree:
            input:
              name: request-headers
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: match-header
            exact_match_map:
              map:
                match:
                  action:
                    name: composite-action
                    typed_config:
                        "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
                        dynamic_config:
                          name: missing-config
                          config_discovery:
                            config_source:
                                api_config_source:
                                  api_type: GRPC
                                  grpc_services:
                                    envoy_grpc:
                                      cluster_name: "ecds_cluster"
                            type_urls:
                            - type.googleapis.com/test.integration.filters.%s
)EOF",
                                                     proto_type_);
    config_helper_.prependFilter(TestEnvironment::substitute(buildCompositeFilterConfig(
                                     name, use_inline_matcher_, matcher_yaml)),
                                 downstream_filter_);
  }

  void prependEmptyCompositeFilter(const std::string& name = "composite") {
    config_helper_.prependFilter(buildCompositeFilterConfig(name, use_inline_matcher_),
                                 downstream_filter_);
  }

  const Http::TestRequestHeaderMapImpl match_request_headers_ = {{":method", "GET"},
                                                                 {":path", "/somepath"},
                                                                 {":scheme", "http"},
                                                                 {"match-header", "match"},
                                                                 {":authority", "blah"}};

  const Http::TestResponseHeaderMapImpl match_response_headers_ = {{":status", "200"},
                                                                   {"match-response", "match"}};

  void initialize() override {
    if (!downstream_filter_) {
      setUpstreamProtocol(Http::CodecType::HTTP2);
    }
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* ecds_cluster = bootstrap.mutable_static_resources()->add_clusters();
      ecds_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      ecds_cluster->set_name("ecds_cluster");
      ecds_cluster->mutable_load_assignment()->set_cluster_name("ecds_cluster");
    });
    HttpIntegrationTest::initialize();
  }

  void createUpstreams() override {
    BaseIntegrationTest::createUpstreams();
    addFakeUpstream(Http::CodecType::HTTP2);
  }

  static std::vector<CompositeFilterTestParams> getValuesForCompositeFilterTest() {
    std::vector<CompositeFilterTestParams> ret;
    for (auto ip_version : TestEnvironment::getIpVersionsForTest()) {
      for (bool is_downstream : {true, false}) {
        for (bool is_dual_factory : {true, false}) {
          if (!is_downstream && !is_dual_factory) {
            // Skip upstream filter test for non-dual filter.
            continue;
          }
          for (bool use_inline_matcher : {true, false}) {
            CompositeFilterTestParams params;
            params.version = ip_version;
            params.is_downstream = is_downstream;
            params.is_dual_factory = is_dual_factory;
            params.use_inline_matcher = use_inline_matcher;
            ret.push_back(params);
          }
        }
      }
    }
    return ret;
  }

  static std::string compositeFilterTestParamsToString(
      const ::testing::TestParamInfo<CompositeFilterTestParams>& params) {
    return absl::StrCat(
        (params.param.version == Network::Address::IpVersion::v4 ? "IPv4_" : "IPv6_"),
        (params.param.is_downstream ? "Downstream_" : "Upstream_"),
        (params.param.is_dual_factory ? "DualFactory" : "DownstreamFactory"),
        (params.param.use_inline_matcher ? "_InlineMatcher" : "_ExtensionWithMatcher"));
  }

  const std::string proto_type_dual_ = "SetResponseCodeFilterConfigDual";
  const std::string proto_type_downstream_ = "SetResponseCodeFilterConfig";
  bool downstream_filter_{true};
  bool is_dual_factory_{false};
  std::string proto_type_;
  bool use_inline_matcher_{false};
};

INSTANTIATE_TEST_SUITE_P(
    IpVersions, CompositeFilterIntegrationTest,
    testing::ValuesIn(CompositeFilterIntegrationTest::getValuesForCompositeFilterTest()),
    CompositeFilterIntegrationTest::compositeFilterTestParamsToString);

// Verifies that if we don't match the match action the request is proxied as normal, while if the
// match action is hit we apply the specified filter to the stream.
TEST_P(CompositeFilterIntegrationTest, TestBasic) {
  prependCompositeFilter();
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  {
    auto response = codec_client_->makeRequestWithBody(default_request_headers_, 1024);
    waitForNextUpstreamRequest();

    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
  }

  {
    auto response = codec_client_->makeRequestWithBody(match_request_headers_, 1024);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("403"));
  }
}

TEST_P(CompositeFilterIntegrationTest, TestResponseHeaders) {
  prependCompositeFilterResponseMatcher();
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  {
    auto response = codec_client_->makeRequestWithBody(match_request_headers_, 1024);
    waitForNextUpstreamRequest();

    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
  }

  {
    auto response = codec_client_->makeRequestWithBody(match_request_headers_, 1024);
    waitForNextUpstreamRequest();

    upstream_request_->encodeHeaders(match_response_headers_, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(),
                Http::HttpStatusIs("500")); // local-reply-during-encode sets 500.
  }
}

// Verifies that if we don't match the match action the request is proxied as normal, while if the
// match action is hit we apply the specified dynamic filter to the stream.
TEST_P(CompositeFilterIntegrationTest, TestBasicDynamicFilter) {
  prependCompositeDynamicFilter("composite-dynamic");
  initialize();
  if (downstream_filter_) {
    test_server_->waitForCounter(
        "extension_config_discovery.http_filter.set-response-code.config_reload", Ge(1));
  } else {
    test_server_->waitForCounter(
        "extension_config_discovery.upstream_http_filter.set-response-code.config_reload", Ge(1));
  }
  test_server_->waitUntilListenersReady();
  test_server_->waitForGauge("listener_manager.workers_started", Ge(1));

  codec_client_ = makeHttpConnection(lookupPort("http"));

  {
    // Sending default headers, not matching the xDS config, the request reaches backend.
    // 200 is sent back.
    auto response = codec_client_->makeRequestWithBody(default_request_headers_, 1024);
    waitForNextUpstreamRequest();

    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
  }

  {
    // Sending headers matching the xDS config, sampled and the action filter is
    // executed. Local reply with status code 403 is sent back.
    auto response = codec_client_->makeRequestWithBody(match_request_headers_, 1024);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("403"));
  }
}

// Verifies that with dynamic config, if not sampled, then the action filter is skipped.
TEST_P(CompositeFilterIntegrationTest, TestBasicDynamicFilterNoSampling) {
  prependCompositeDynamicFilter("composite-dynamic", "set_response_code.yaml", false);
  initialize();
  if (downstream_filter_) {
    test_server_->waitForCounter(
        "extension_config_discovery.http_filter.set-response-code.config_reload", Ge(1));
  } else {
    test_server_->waitForCounter(
        "extension_config_discovery.upstream_http_filter.set-response-code.config_reload", Ge(1));
  }
  test_server_->waitUntilListenersReady();
  test_server_->waitForGauge("listener_manager.workers_started", Ge(1));

  codec_client_ = makeHttpConnection(lookupPort("http"));
  {
    // Sending default headers, not matching the xDS config, the request reaches backend,
    // 200 is sent back.
    auto response = codec_client_->makeRequestWithBody(default_request_headers_, 1024);
    waitForNextUpstreamRequest();

    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
  }

  {
    // Sending headers matching the xDS config, not sampled. The action filter is
    // skipped. The request reaches backend, and 200 is sent back.
    // 200 is returned back.
    auto response = codec_client_->makeRequestWithBody(match_request_headers_, 1024);
    waitForNextUpstreamRequest();

    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
  }
}

// Verifies that if ECDS response is not sent, the missing filter config is applied that returns
// 500.
TEST_P(CompositeFilterIntegrationTest, TestMissingDynamicFilter) {
  prependMissingCompositeDynamicFilter("composite-dynamic-missing");
  initialize();
  if (downstream_filter_) {
    test_server_->waitForCounter(
        "extension_config_discovery.http_filter.missing-config.config_fail", Ge(1));
  } else {
    test_server_->waitForCounter(
        "extension_config_discovery.upstream_http_filter.missing-config.config_fail", Ge(1));
  }
  test_server_->waitUntilListenersReady();
  test_server_->waitForGauge("listener_manager.workers_started", Ge(1));

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeRequestWithBody(match_request_headers_, 1024);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_THAT(response->headers(), Http::HttpStatusIs("500"));
}

// Verifies function of the per-route config in the ExtensionWithMatcher class.
TEST_P(CompositeFilterIntegrationTest, TestPerRoute) {
  // Per-route configuration only applies to downstream filter.
  if (!downstream_filter_) {
    return;
  }
  prependCompositeFilter();
  addPerRouteResponseCodeFilter(/*filter_name=*/"composite", /*route_prefix=*/"/somepath",
                                /*code=*/401);
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeRequestWithBody(match_request_headers_, 1024);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_THAT(response->headers(), Http::HttpStatusIs("401"));
}

// Verifies set_response_code filter's per-route config overrides the filter config.
TEST_P(CompositeFilterIntegrationTest, TestPerRouteResponseCodeConfig) {
  // Per-route configuration only applies to downstream filter.
  if (!downstream_filter_) {
    return;
  }
  std::string top_level_filter_name = "match_delegate_filter";
  prependCompositeFilter(top_level_filter_name);

  addResponseCodeFilterPerRouteConfig(/*filter_name=*/top_level_filter_name,
                                      /*route_prefix=*/"/somepath",
                                      /*code=*/406);
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeRequestWithBody(match_request_headers_, 1024);
  ASSERT_TRUE(response->waitForEndStream());
  // Verifies that 406 from per route config is used, rather than 403 from filter config.
  EXPECT_THAT(response->headers(), Http::HttpStatusIs("406"));
}

// Test an empty match tree resolving with a per route config.
TEST_P(CompositeFilterIntegrationTest, TestPerRouteEmptyMatcher) {
  // Per-route configuration only applies to downstream filter.
  if (!downstream_filter_) {
    return;
  }
  prependEmptyCompositeFilter("composite");
  addPerRouteResponseCodeFilter(/*filter_name=*/"composite", /*route_prefix=*/"/somepath",
                                /*code=*/402);
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeRequestWithBody(match_request_headers_, 1024);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_THAT(response->headers(), Http::HttpStatusIs("402"));
}

// Test that the specified filters apply per route configs to requests.
TEST_P(CompositeFilterIntegrationTest, TestPerRouteEmptyMatcherMultipleFilters) {
  // Per-route configuration only applies to downstream filter.
  if (!downstream_filter_) {
    return;
  }
  prependEmptyCompositeFilter("composite_2");
  prependEmptyCompositeFilter("composite");

  addPerRouteResponseCodeFilter(/*filter_name=*/"composite", /*route_prefix=*/"/somepath",
                                /*code=*/407, /*response_prefix=*/true);
  addPerRouteResponseCodeFilter(/*filter_name=*/"composite_2", /*route_prefix=*/"/somepath",
                                /*code=*/402);

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeRequestWithBody(match_request_headers_, 1024);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_THAT(response->headers(), Http::HttpStatusIs("402"));
}

class CompositeFilterSeverContextIntegrationTest
    : public HttpIntegrationTest,
      public testing::TestWithParam<
          std::tuple<std::tuple<Network::Address::IpVersion, Grpc::ClientType>, bool>> {
public:
  CompositeFilterSeverContextIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, ipVersion()) {}

  Network::Address::IpVersion ipVersion() const { return std::get<0>(std::get<0>(GetParam())); }
  Grpc::ClientType clientType() const { return std::get<1>(std::get<0>(GetParam())); }
  bool useInlineMatcher() const { return std::get<1>(GetParam()); }

  void createUpstreams() override {
    HttpIntegrationTest::createUpstreams();
    // Create separate "upstreams" for test gRPC servers
    for (int i = 0; i < 2; ++i) {
      grpc_upstreams_.push_back(&addFakeUpstream(Http::CodecType::HTTP2));
    }
  }

  void TearDown() override {
    if (connection_) {
      ASSERT_TRUE(connection_->close());
      ASSERT_TRUE(connection_->waitForDisconnect());
    }
    cleanupUpstreamAndDownstream();
  }

  void initializeConfig(bool downstream_filter, bool downstream, int sample_percent) {
    config_helper_.addConfigModifier([downstream_filter, downstream, sample_percent,
                                      this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      // Ensure "HTTP2 with no prior knowledge." Necessary for gRPC and for headers
      ConfigHelper::setHttp2(
          *(bootstrap.mutable_static_resources()->mutable_clusters()->Mutable(0)));

      // Loading filter config from YAML for cluster_0.
      prependServerFactoryContextFilter(downstream_filter, downstream, sample_percent);
      // Clusters for test gRPC servers. The HTTP filters is not needed for these clusters.
      for (size_t i = 0; i < grpc_upstreams_.size(); ++i) {
        auto* server_cluster = bootstrap.mutable_static_resources()->add_clusters();
        std::string cluster_name = absl::StrCat("test_server_", i);
        server_cluster->set_name(cluster_name);
        server_cluster->mutable_load_assignment()->set_cluster_name(cluster_name);
        auto* address = server_cluster->mutable_load_assignment()
                            ->add_endpoints()
                            ->add_lb_endpoints()
                            ->mutable_endpoint()
                            ->mutable_address()
                            ->mutable_socket_address();
        address->set_address(Network::Test::getLoopbackAddressString(ipVersion()));
        envoy::extensions::upstreams::http::v3::HttpProtocolOptions protocol_options;
        protocol_options.mutable_explicit_http_config()->mutable_http2_protocol_options();
        std::ignore = (*server_cluster->mutable_typed_extension_protocol_options())
                          ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"]
                              .PackFrom(protocol_options);
      }
    });

    setUpstreamProtocol(Http::CodecType::HTTP2);
    setDownstreamProtocol(Http::CodecType::HTTP2);
  }

  void
  prependServerFactoryContextFilter(bool downstream_filter, bool downstream, int sample_percent,
                                    const std::string& name = "envoy.filters.http.match_delegate") {
    std::string context_filter_config = "ServerFactoryContextFilterConfig";
    if (!downstream_filter) {
      context_filter_config = "ServerFactoryContextFilterConfigDual";
    }

    std::string address_prefix = "";
    if (ipVersion() == Network::Address::IpVersion::v6) {
      address_prefix = "ipv6:///";
    }

    std::string grpc_config;
    if (clientType() == Grpc::ClientType::EnvoyGrpc) {
      grpc_config = absl::StrFormat(R"EOF(
                            envoy_grpc:
                              cluster_name: test_server_0

)EOF");
    } else {
      grpc_config = absl::StrFormat(R"EOF(
                            google_grpc:
                              target_uri: %s%s
                              stat_prefix: test_server_0
)EOF",
                                    address_prefix, grpc_upstreams_[0]->localAddress()->asString());
    }

    const std::string matcher_yaml =
        absl::StrFormat(R"EOF(          matcher_tree:
            input:
              name: request-headers
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: match-header
            exact_match_map:
              map:
                match:
                  action:
                    name: composite-action
                    typed_config:
                      "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
                      sample_percent:
                        default_value:
                          numerator: %d
                          denominator: HUNDRED
                      typed_config:
                        name: server-factory-context-filter
                        typed_config:
                          "@type": type.googleapis.com/test.integration.filters.%s
                          grpc_service:
                            %s
)EOF",
                        sample_percent, context_filter_config, grpc_config);
    config_helper_.prependFilter(buildCompositeFilterConfig(name, useInlineMatcher(), matcher_yaml),
                                 downstream);
  }

  void serverContextBasicFlowTest(int sample_percent) {
    HttpIntegrationTest::initialize();

    auto conn = makeClientConnection(lookupPort("http"));
    codec_client_ = makeHttpConnection(std::move(conn));
    const Http::TestRequestHeaderMapImpl request_headers = {{":method", "GET"},
                                                            {":path", "/somepath"},
                                                            {":scheme", "http"},
                                                            {"match-header", "match"},
                                                            {":authority", "blah"}};
    // Send request from downstream to upstream.
    auto response = codec_client_->makeHeaderOnlyRequest(request_headers);

    // Send request to side stream server when all sampled, i.e, sample_percent = 100.
    if (sample_percent == 100) {
      // Wait for side stream request.
      helloworld::HelloRequest request;
      request.set_name("hello");
      ASSERT_TRUE(grpc_upstreams_[0]->waitForHttpConnection(*dispatcher_, connection_));
      ASSERT_TRUE(connection_->waitForNewStream(*dispatcher_, stream_));
      ASSERT_TRUE(stream_->waitForGrpcMessage(*dispatcher_, request));

      // Start the grpc side stream.
      stream_->startGrpcStream();

      // Send the side stream response.
      helloworld::HelloReply reply;
      reply.set_message("ack");
      stream_->sendGrpcMessage(reply);
    }

    // Handle the upstream request.
    ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
    upstream_request_->encodeData(100, true);

    if (sample_percent == 100) {
      // Close the grpc stream.
      stream_->finishGrpcStream(Grpc::Status::Ok);
    }

    // Verify the response from upstream to downstream.
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ(response->headers().getStatusValue(), "200");
  }

  std::vector<FakeUpstream*> grpc_upstreams_;
  FakeHttpConnectionPtr connection_;
  FakeStreamPtr stream_;
};

INSTANTIATE_TEST_SUITE_P(
    IpVersionsClientTypeDeferredProcessing, CompositeFilterSeverContextIntegrationTest,
    testing::Combine(GRPC_CLIENT_INTEGRATION_PARAMS, testing::Bool()),
    [](const testing::TestParamInfo<CompositeFilterSeverContextIntegrationTest::ParamType>& p) {
      const auto& grpc_params = std::get<0>(p.param);
      return absl::StrCat(
          std::get<1>(grpc_params) == Grpc::ClientType::EnvoyGrpc ? "EnvoyGrpc" : "GoogleGrpc",
          std::get<0>(grpc_params) == Network::Address::IpVersion::v4 ? "_IPv4" : "_IPv6",
          std::get<1>(p.param) ? "_InlineMatcher" : "_ExtensionWithMatcher");
    });

TEST_P(CompositeFilterSeverContextIntegrationTest,
       BasicFlowDownstreamFilterInDownstreamAllSampled) {
  initializeConfig(/*downstream_filter*/ true, /*downstream*/ true, /*sample_percent*/ 100);
  serverContextBasicFlowTest(100);
}

TEST_P(CompositeFilterSeverContextIntegrationTest, BasicFlowDualFilterInDownstreamAllSampled) {
  initializeConfig(/*downstream_filter*/ false, /*downstream*/ true, /*sample_percent*/ 100);
  serverContextBasicFlowTest(100);
}

TEST_P(CompositeFilterSeverContextIntegrationTest, BasicFlowDualFilterInUpstreamAllSampled) {
  initializeConfig(/*downstream_filter*/ false, /*downstream*/ false, /*sample_percent*/ 100);
  serverContextBasicFlowTest(100);
}

TEST_P(CompositeFilterSeverContextIntegrationTest,
       BasicFlowDownstreamFilterInDownstreamNoneSampled) {
  initializeConfig(/*downstream_filter*/ true, /*downstream*/ true, /*sample_percent*/ 0);
  serverContextBasicFlowTest(0);
}

TEST_P(CompositeFilterSeverContextIntegrationTest, BasicFlowDualFilterInDownstreamNoneSampled) {
  initializeConfig(/*downstream_filter*/ false, /*downstream*/ true, /*sample_percent*/ 0);
  serverContextBasicFlowTest(0);
}

TEST_P(CompositeFilterSeverContextIntegrationTest, BasicFlowDualFilterInUpstreamNoneSampled) {
  initializeConfig(/*downstream_filter*/ false, /*downstream*/ false, /*sample_percent*/ 0);
  serverContextBasicFlowTest(0);
}

// Tests that a filter chain with multiple filters is executed in order.
class CompositeFilterChainIntegrationTest
    : public testing::TestWithParam<CompositeFilterTestParams>,
      public HttpIntegrationTest {
public:
  CompositeFilterChainIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam().version),
        downstream_filter_(GetParam().is_downstream), is_dual_factory_(GetParam().is_dual_factory),
        proto_type_(is_dual_factory_ ? proto_type_dual_ : proto_type_downstream_),
        use_inline_matcher_(GetParam().use_inline_matcher) {}

  void prependCompositeFilterChain(const std::string& name = "composite-filter-chain") {
    const std::string matcher_yaml = absl::StrFormat(R"EOF(          matcher_tree:
            input:
              name: request-headers
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: match-header
            exact_match_map:
              map:
                match:
                  action:
                    name: composite-action
                    typed_config:
                      "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
                      filter_chain:
                        typed_config:
                          - name: add-header-filter
                            typed_config:
                              "@type": type.googleapis.com/test.integration.filters.AddHeaderEmptyFilterConfig
                          - name: set-response-code
                            typed_config:
                              "@type": type.googleapis.com/test.integration.filters.%s
                              prefix: "/respond-directly"
                              code: 418
)EOF",
                                                     proto_type_);
    config_helper_.prependFilter(
        buildCompositeFilterConfig(name, use_inline_matcher_, matcher_yaml), downstream_filter_);
  }

  const Http::TestRequestHeaderMapImpl match_request_headers_ = {{":method", "GET"},
                                                                 {":path", "/somepath"},
                                                                 {":scheme", "http"},
                                                                 {"match-header", "match"},
                                                                 {":authority", "blah"}};

  const Http::TestRequestHeaderMapImpl match_request_headers_respond_directly_ = {
      {":method", "GET"},
      {":path", "/respond-directly"},
      {":scheme", "http"},
      {"match-header", "match"},
      {":authority", "blah"}};

  void initialize() override {
    if (!downstream_filter_) {
      setUpstreamProtocol(Http::CodecType::HTTP2);
    }
    HttpIntegrationTest::initialize();
  }

  static std::vector<CompositeFilterTestParams> getValuesForFilterChainTest() {
    std::vector<CompositeFilterTestParams> ret;
    for (auto ip_version : TestEnvironment::getIpVersionsForTest()) {
      for (bool is_dual_factory : {true, false}) {
        for (bool use_inline_matcher : {true, false}) {
          CompositeFilterTestParams params;
          params.version = ip_version;
          params.is_downstream = true; // Filter chains only supported for downstream.
          params.is_dual_factory = is_dual_factory;
          params.use_inline_matcher = use_inline_matcher;
          ret.push_back(params);
        }
      }
    }
    return ret;
  }

  static std::string
  filterChainTestParamsToString(const ::testing::TestParamInfo<CompositeFilterTestParams>& params) {
    return absl::StrCat(
        (params.param.version == Network::Address::IpVersion::v4 ? "IPv4_" : "IPv6_"),
        (params.param.is_dual_factory ? "DualFactory" : "DownstreamFactory"),
        (params.param.use_inline_matcher ? "_InlineMatcher" : "_ExtensionWithMatcher"));
  }

  const std::string proto_type_dual_ = "SetResponseCodeFilterConfigDual";
  const std::string proto_type_downstream_ = "SetResponseCodeFilterConfig";
  bool downstream_filter_{true};
  bool is_dual_factory_{false};
  std::string proto_type_;
  bool use_inline_matcher_{false};
};

INSTANTIATE_TEST_SUITE_P(
    IpVersions, CompositeFilterChainIntegrationTest,
    testing::ValuesIn(CompositeFilterChainIntegrationTest::getValuesForFilterChainTest()),
    CompositeFilterChainIntegrationTest::filterChainTestParamsToString);

// Verifies that a filter chain executes all filters in order. When the path matches
// /respond-directly, the second filter should respond with 418.
TEST_P(CompositeFilterChainIntegrationTest, TestFilterChainExecutesInOrder) {
  prependCompositeFilterChain();
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  {
    // Request that doesn't match the filter chain's second filter prefix.
    // Should reach upstream and get 200. First filter should add x-header-to-add header.
    auto response = codec_client_->makeRequestWithBody(match_request_headers_, 1024);
    waitForNextUpstreamRequest();
    // Verify the first filter (add-header-filter) ran by checking for the header it adds.
    EXPECT_FALSE(
        upstream_request_->headers().get(Http::LowerCaseString("x-header-to-add")).empty());
    EXPECT_EQ("value", upstream_request_->headers()
                           .get(Http::LowerCaseString("x-header-to-add"))[0]
                           ->value()
                           .getStringView());
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
  }

  {
    // Request that matches the filter chain's second filter prefix.
    // Should get 418 from the set-response-code filter. First filter still runs before second.
    auto response =
        codec_client_->makeRequestWithBody(match_request_headers_respond_directly_, 1024);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("418"));
  }
}

// Verifies that a request without the match header doesn't trigger the filter chain.
TEST_P(CompositeFilterChainIntegrationTest, TestNoMatchBypassesFilterChain) {
  prependCompositeFilterChain();
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Request without match header should reach upstream even with matching path.
  // The filter chain should not be triggered, so x-header-to-add won't be present.
  auto response = codec_client_->makeRequestWithBody(default_request_headers_, 1024);
  waitForNextUpstreamRequest();

  // Verify the filter chain was not triggered by checking that the header is absent.
  EXPECT_TRUE(upstream_request_->headers().get(Http::LowerCaseString("x-header-to-add")).empty());
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
}

// Verifies that a filter in a delegated filter chain that pauses the stream and resumes it later
// hands the stream on to the rest of the chain, as a downstream and as an upstream filter.
class CompositeFilterChainResumeIntegrationTest
    : public testing::TestWithParam<std::tuple<Network::Address::IpVersion, bool>>,
      public HttpIntegrationTest {
public:
  CompositeFilterChainResumeIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, std::get<0>(GetParam())),
        downstream_filter_(std::get<1>(GetParam())) {}

  // Delegates requests carrying the match header to a filter chain made of `filters_yaml`, a list
  // of TypedExtensionConfig.
  void prependCompositeFilterChain(const std::string& filters_yaml) {
    const std::string matcher_yaml = absl::StrCat(R"EOF(          matcher_tree:
            input:
              name: request-headers
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: match-header
            exact_match_map:
              map:
                match:
                  action:
                    name: composite-action
                    typed_config:
                      "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
                      filter_chain:
                        typed_config:
)EOF",
                                                  filters_yaml);
    config_helper_.prependFilter(buildCompositeFilterConfig("composite", true, matcher_yaml),
                                 downstream_filter_);
  }

  void initialize() override {
    if (!downstream_filter_) {
      setUpstreamProtocol(Http::CodecType::HTTP2);
    }
    HttpIntegrationTest::initialize();
  }

  static std::string paramsToString(
      const ::testing::TestParamInfo<std::tuple<Network::Address::IpVersion, bool>>& params) {
    return absl::StrCat(TestUtility::ipVersionToString(std::get<0>(params.param)),
                        std::get<1>(params.param) ? "_Downstream" : "_Upstream");
  }

  // Stops iteration on a header-only request or response and resumes it from a zero delay timer.
  static constexpr absl::string_view kPauseFilterYaml = R"EOF(
                          - name: stop-iteration-and-continue-filter
                            typed_config:
                              "@type": type.googleapis.com/test.integration.filters.StopAndContinueConfig
)EOF";

  const bool downstream_filter_;
  const Http::TestRequestHeaderMapImpl match_request_headers_{{":method", "GET"},
                                                              {":path", "/somepath"},
                                                              {":scheme", "http"},
                                                              {"match-header", "match"},
                                                              {":authority", "blah"}};
};

INSTANTIATE_TEST_SUITE_P(
    IpVersionsAndFilterLocations, CompositeFilterChainResumeIntegrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()), testing::Bool()),
    CompositeFilterChainResumeIntegrationTest::paramsToString);

// The filter after the paused one runs once the request resumes, and can still respond directly.
TEST_P(CompositeFilterChainResumeIntegrationTest, DecodeRunsFiltersAfterPausedFilter) {
  prependCompositeFilterChain(absl::StrCat(kPauseFilterYaml, R"EOF(
                          - name: set-response-code
                            typed_config:
                              "@type": type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfigDual
                              prefix: "/respond-directly"
                              code: 418
)EOF"));
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  {
    auto response = codec_client_->makeHeaderOnlyRequest(match_request_headers_);
    waitForNextUpstreamRequest();
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
  }

  {
    Http::TestRequestHeaderMapImpl request_headers = match_request_headers_;
    request_headers.setPath("/respond-directly");
    auto response = codec_client_->makeHeaderOnlyRequest(request_headers);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("418"));
  }
}

// Encoding runs the chain in reverse, so the paused filter is the last one in the chain, and the
// filter before it replaces the response with a local reply once the response resumes.
TEST_P(CompositeFilterChainResumeIntegrationTest, EncodeRunsFiltersAfterPausedFilter) {
  prependCompositeFilterChain(absl::StrCat(R"EOF(
                          - name: local-reply-during-encode
                            typed_config:
                              "@type": type.googleapis.com/test.integration.filters.LocalReplyDuringEncodeConfig
)EOF",
                                           kPauseFilterYaml));
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(match_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_THAT(response->headers(), Http::HttpStatusIs("500"));
}

// Tests that a named filter chain defined in Composite config can be referenced by
// filter_chain_name.
class NamedFilterChainIntegrationTest : public testing::TestWithParam<CompositeFilterTestParams>,
                                        public HttpIntegrationTest {
public:
  NamedFilterChainIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam().version),
        downstream_filter_(GetParam().is_downstream), is_dual_factory_(GetParam().is_dual_factory),
        proto_type_(is_dual_factory_ ? proto_type_dual_ : proto_type_downstream_),
        use_inline_matcher_(GetParam().use_inline_matcher) {}

  void addNamedFilterChainAndCompositeFilter(const std::string& chain_name,
                                             const std::string& composite_name = "composite") {
    const std::string matcher_tree_yaml = absl::StrFormat(R"EOF(          matcher_tree:
            input:
              name: request-headers
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: match-header
            exact_match_map:
              map:
                match:
                  action:
                    name: composite-action
                    typed_config:
                      "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
                      filter_chain_name: "%s"
)EOF",
                                                          chain_name);
    std::string filter_config;
    if (use_inline_matcher_) {
      filter_config = absl::StrFormat(R"EOF(
      name: %s
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.Composite
        named_filter_chains:
          %s:
            typed_config:
              - name: add-header-filter
                typed_config:
                  "@type": type.googleapis.com/test.integration.filters.AddHeaderEmptyFilterConfig
              - name: set-response-code
                typed_config:
                  "@type": type.googleapis.com/test.integration.filters.%s
                  code: 418
                  prefix: "/respond-directly"
        matcher:
)EOF",
                                      composite_name, chain_name, proto_type_);
    } else {
      filter_config = absl::StrFormat(R"EOF(
      name: %s
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.common.matching.v3.ExtensionWithMatcher
        extension_config:
          name: composite
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.Composite
            named_filter_chains:
              %s:
                typed_config:
                  - name: add-header-filter
                    typed_config:
                      "@type": type.googleapis.com/test.integration.filters.AddHeaderEmptyFilterConfig
                  - name: set-response-code
                    typed_config:
                      "@type": type.googleapis.com/test.integration.filters.%s
                      code: 418
                      prefix: "/respond-directly"
        xds_matcher:
)EOF",
                                      composite_name, chain_name, proto_type_);
    }
    filter_config += matcher_tree_yaml;
    config_helper_.prependFilter(filter_config, downstream_filter_);
  }

  void addMultipleNamedFilterChains(const std::string& composite_name = "composite") {
    const std::string matcher_tree_yaml = R"EOF(          matcher_tree:
            input:
              name: request-headers
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: match-header
            exact_match_map:
              map:
                use-418:
                  action:
                    name: composite-action-418
                    typed_config:
                      "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
                      filter_chain_name: "chain-418"
                use-503:
                  action:
                    name: composite-action-503
                    typed_config:
                      "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
                      filter_chain_name: "chain-503"
)EOF";
    std::string filter_config;
    if (use_inline_matcher_) {
      filter_config = absl::StrFormat(R"EOF(
      name: %s
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.Composite
        named_filter_chains:
          chain-418:
            typed_config:
              - name: add-header-filter
                typed_config:
                  "@type": type.googleapis.com/test.integration.filters.AddHeaderEmptyFilterConfig
              - name: set-response-code
                typed_config:
                  "@type": type.googleapis.com/test.integration.filters.%s
                  code: 418
                  prefix: "/respond-directly"
          chain-503:
            typed_config:
              - name: set-response-code
                typed_config:
                  "@type": type.googleapis.com/test.integration.filters.%s
                  code: 503
        matcher:
)EOF",
                                      composite_name, proto_type_, proto_type_);
    } else {
      filter_config = absl::StrFormat(R"EOF(
      name: %s
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.common.matching.v3.ExtensionWithMatcher
        extension_config:
          name: composite
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.Composite
            named_filter_chains:
              chain-418:
                typed_config:
                  - name: add-header-filter
                    typed_config:
                      "@type": type.googleapis.com/test.integration.filters.AddHeaderEmptyFilterConfig
                  - name: set-response-code
                    typed_config:
                      "@type": type.googleapis.com/test.integration.filters.%s
                      code: 418
                      prefix: "/respond-directly"
              chain-503:
                typed_config:
                  - name: set-response-code
                    typed_config:
                      "@type": type.googleapis.com/test.integration.filters.%s
                      code: 503
        xds_matcher:
)EOF",
                                      composite_name, proto_type_, proto_type_);
    }
    filter_config += matcher_tree_yaml;
    config_helper_.prependFilter(filter_config, downstream_filter_);
  }

  const Http::TestRequestHeaderMapImpl match_request_headers_ = {{":method", "GET"},
                                                                 {":path", "/somepath"},
                                                                 {":scheme", "http"},
                                                                 {"match-header", "match"},
                                                                 {":authority", "blah"}};

  const Http::TestRequestHeaderMapImpl match_request_headers_418_ = {{":method", "GET"},
                                                                     {":path", "/somepath"},
                                                                     {":scheme", "http"},
                                                                     {"match-header", "use-418"},
                                                                     {":authority", "blah"}};

  const Http::TestRequestHeaderMapImpl match_request_headers_503_ = {{":method", "GET"},
                                                                     {":path", "/somepath"},
                                                                     {":scheme", "http"},
                                                                     {"match-header", "use-503"},
                                                                     {":authority", "blah"}};

  const Http::TestRequestHeaderMapImpl match_request_headers_respond_directly_ = {
      {":method", "GET"},
      {":path", "/respond-directly"},
      {":scheme", "http"},
      {"match-header", "match"},
      {":authority", "blah"}};

  void initialize() override {
    if (!downstream_filter_) {
      setUpstreamProtocol(Http::CodecType::HTTP2);
    }
    HttpIntegrationTest::initialize();
  }

  static std::vector<CompositeFilterTestParams> getValuesForNamedFilterChainTest() {
    std::vector<CompositeFilterTestParams> ret;
    for (auto ip_version : TestEnvironment::getIpVersionsForTest()) {
      for (bool is_dual_factory : {true, false}) {
        for (bool use_inline_matcher : {true, false}) {
          CompositeFilterTestParams params;
          params.version = ip_version;
          params.is_downstream = true; // Named filter chains only supported for downstream.
          params.is_dual_factory = is_dual_factory;
          params.use_inline_matcher = use_inline_matcher;
          ret.push_back(params);
        }
      }
    }
    return ret;
  }

  static std::string namedFilterChainTestParamsToString(
      const ::testing::TestParamInfo<CompositeFilterTestParams>& params) {
    return absl::StrCat(
        (params.param.version == Network::Address::IpVersion::v4 ? "IPv4_" : "IPv6_"),
        (params.param.is_dual_factory ? "DualFactory" : "DownstreamFactory"),
        (params.param.use_inline_matcher ? "_InlineMatcher" : "_ExtensionWithMatcher"));
  }

  const std::string proto_type_dual_ = "SetResponseCodeFilterConfigDual";
  const std::string proto_type_downstream_ = "SetResponseCodeFilterConfig";
  bool downstream_filter_{true};
  bool is_dual_factory_{false};
  std::string proto_type_;
  bool use_inline_matcher_{false};
};

INSTANTIATE_TEST_SUITE_P(
    IpVersions, NamedFilterChainIntegrationTest,
    testing::ValuesIn(NamedFilterChainIntegrationTest::getValuesForNamedFilterChainTest()),
    NamedFilterChainIntegrationTest::namedFilterChainTestParamsToString);

// Verifies that a named filter chain is executed correctly when referenced via filter_chain_name.
TEST_P(NamedFilterChainIntegrationTest, TestNamedFilterChainRef) {
  addNamedFilterChainAndCompositeFilter("test-chain");
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  {
    // Request that matches but doesn't trigger the second filter's prefix.
    // Should reach upstream. First filter should add x-header-to-add header.
    auto response = codec_client_->makeRequestWithBody(match_request_headers_, 1024);
    waitForNextUpstreamRequest();
    // Verify the first filter (add-header-filter) ran by checking for the header it adds.
    EXPECT_FALSE(
        upstream_request_->headers().get(Http::LowerCaseString("x-header-to-add")).empty());
    EXPECT_EQ("value", upstream_request_->headers()
                           .get(Http::LowerCaseString("x-header-to-add"))[0]
                           ->value()
                           .getStringView());
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
  }

  {
    // Request that triggers the second filter to respond with 418.
    auto response =
        codec_client_->makeRequestWithBody(match_request_headers_respond_directly_, 1024);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("418"));
  }
}

// Verifies that a request without the match header doesn't trigger the named filter chain.
TEST_P(NamedFilterChainIntegrationTest, TestNoMatchBypassesNamedFilterChain) {
  addNamedFilterChainAndCompositeFilter("test-chain");
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Request without match header should reach upstream even with matching path.
  // The filter chain should not be triggered, so x-header-to-add won't be present.
  auto response = codec_client_->makeRequestWithBody(default_request_headers_, 1024);
  waitForNextUpstreamRequest();

  // Verify the filter chain was not triggered by checking that the header is absent.
  EXPECT_TRUE(upstream_request_->headers().get(Http::LowerCaseString("x-header-to-add")).empty());
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
}

// Verifies that multiple named filter chains can be defined and different ones
// can be used based on matching criteria.
TEST_P(NamedFilterChainIntegrationTest, TestMultipleNamedFilterChains) {
  addMultipleNamedFilterChains();
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  {
    // Request matching chain-418 should add header and reach upstream.
    auto response = codec_client_->makeRequestWithBody(match_request_headers_418_, 1024);
    waitForNextUpstreamRequest();
    EXPECT_FALSE(
        upstream_request_->headers().get(Http::LowerCaseString("x-header-to-add")).empty());
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
  }

  {
    // Request matching chain-503 should get 503 from the set-response-code filter.
    auto response = codec_client_->makeRequestWithBody(match_request_headers_503_, 1024);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->headers(), Http::HttpStatusIs("503"));
  }
}

// Delivers the composite filter itself through ECDS, behind a filter that pauses decoding until the
// request body arrives. This allows replacing the composite filter configuration while a stream
// that was created from the previous configuration is paused before the composite filter runs.
class CompositeFilterEcdsIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public HttpIntegrationTest {
public:
  CompositeFilterEcdsIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {}

  void TearDown() override { cleanUpXdsConnection(); }

  void createUpstreams() override {
    HttpIntegrationTest::createUpstreams();
    // The ECDS upstream.
    addFakeUpstream(Http::CodecType::HTTP2);
  }

  void initialize() override {
    // The initial configuration delegates to a filter that is itself discovered dynamically, whose
    // configuration provider must be destroyed on the main thread.
    TestEnvironment::writeStringToFileForTest("set_response_code.yaml", R"EOF(
resources:
  - "@type": type.googleapis.com/envoy.config.core.v3.TypedExtensionConfig
    name: set-response-code
    typed_config:
      "@type": type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfig
      code: 403)EOF",
                                              false);
    const auto initial_config = compositeConfig(TestEnvironment::substitute(R"EOF(
                    dynamic_config:
                      name: set-response-code
                      config_discovery:
                        config_source:
                          path_config_source:
                            path: "{{ test_tmpdir }}/set_response_code.yaml"
                        type_urls:
                        - type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfig
)EOF"));

    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* ecds_cluster = bootstrap.mutable_static_resources()->add_clusters();
      ecds_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      ecds_cluster->set_name("ecds_cluster");
      ecds_cluster->mutable_load_assignment()->set_cluster_name("ecds_cluster");
      ConfigHelper::setHttp2(*ecds_cluster);
    });
    config_helper_.addConfigModifier([initial_config](ConfigHelper::HttpConnectionManager& hcm) {
      auto* filter = hcm.add_http_filters();
      filter->set_name("composite");
      auto* discovery = filter->mutable_config_discovery();
      discovery->add_type_urls(
          "type.googleapis.com/envoy.extensions.filters.http.composite.v3.Composite");
      // Serve the initial configuration as the default configuration, so that the listener
      // does not have to wait for ECDS.
      std::ignore = discovery->mutable_default_config()->PackFrom(initial_config);
      discovery->set_apply_default_config_without_warming(true);
      auto* config_source = discovery->mutable_config_source();
      config_source->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
      auto* api_config_source = config_source->mutable_api_config_source();
      api_config_source->set_api_type(envoy::config::core::v3::ApiConfigSource::GRPC);
      api_config_source->set_transport_api_version(envoy::config::core::v3::ApiVersion::V3);
      api_config_source->add_grpc_services()->mutable_envoy_grpc()->set_cluster_name(
          "ecds_cluster");
      // Keep the router last.
      const int size = hcm.http_filters_size();
      hcm.mutable_http_filters()->SwapElements(size - 2, size - 1);
    });
    // This is applied right away, ahead of the config modifiers, so it lands before the composite
    // filter.
    config_helper_.prependFilter(R"EOF(
      name: stop-in-headers-continue-in-body-filter
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.StopInHeadersContinueInBodyFilterConfig
    )EOF");
    HttpIntegrationTest::initialize();

    AssertionResult result =
        fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, xds_connection_);
    RELEASE_ASSERT(result, result.message());
    result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
    RELEASE_ASSERT(result, result.message());
    xds_stream_->startGrpcStream();
  }

  // Returns a composite filter configuration that runs the given action for requests carrying the
  // match header.
  static envoy::extensions::filters::http::composite::v3::Composite
  compositeConfig(const std::string& action_yaml) {
    envoy::extensions::filters::http::composite::v3::Composite config;
    TestUtility::loadFromYaml(R"EOF(
      matcher:
        matcher_tree:
          input:
            name: request-headers
            typed_config:
              "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
              header_name: match-header
          exact_match_map:
            map:
              match:
                action:
                  name: composite-action
                  typed_config:
                    "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
)EOF" + action_yaml,
                              config);
    return config;
  }

  void sendCompositeConfig(const envoy::extensions::filters::http::composite::v3::Composite& config,
                           const std::string& version) {
    envoy::config::core::v3::TypedExtensionConfig typed_config;
    typed_config.set_name("composite");
    std::ignore = typed_config.mutable_typed_config()->PackFrom(config);
    sendDiscoveryResponse<envoy::config::core::v3::TypedExtensionConfig>(
        "type.googleapis.com/envoy.config.core.v3.TypedExtensionConfig", {typed_config},
        {typed_config}, {}, version);
  }

  const Http::TestRequestHeaderMapImpl match_request_headers_ = {{":method", "POST"},
                                                                 {":path", "/somepath"},
                                                                 {":scheme", "http"},
                                                                 {"match-header", "match"},
                                                                 {":authority", "blah"}};
};

INSTANTIATE_TEST_SUITE_P(IpVersions, CompositeFilterEcdsIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Verifies that a stream that is paused before the composite filter runs keeps using the
// composite filter configuration it was created with when an ECDS update replaces that
// configuration in the meantime, and that the replaced configuration is released safely once the
// stream completes.
TEST_P(CompositeFilterEcdsIntegrationTest, UpdateWhileStreamIsPausedBeforeCompositeFilter) {
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // The composite filter is created from the initial configuration together with the rest of the
  // filter chain, but the stream is paused before the composite filter runs.
  auto encoder_decoder = codec_client_->startRequest(match_request_headers_);
  auto response = std::move(encoder_decoder.second);
  test_server_->waitForGauge("http.config_test.downstream_rq_active", testing::Eq(1));

  // Replace the composite filter configuration. The update is complete once the workers and the
  // main thread have all dropped their reference to the initial configuration.
  sendCompositeConfig(compositeConfig(R"EOF(
                    typed_config:
                      name: set-response-code
                      typed_config:
                        "@type": type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfig
                        code: 401
)EOF"),
                      "1");
  test_server_->waitForCounter("extension_config_discovery.http_filter.composite.config_reload",
                               testing::Eq(1));

  // Resume the paused stream. It still delegates according to the initial configuration.
  codec_client_->sendData(encoder_decoder.first, 10, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_THAT(response->headers(), Http::HttpStatusIs("403"));
  test_server_->waitForCounter("http.config_test.composite.filter_delegation_success",
                               testing::Eq(1));

  // New streams use the updated configuration. The local reply may be sent before the end of the
  // request has been read, in which case the connection is closed, so use a new one.
  codec_client_->close();
  codec_client_ = makeHttpConnection(lookupPort("http"));
  response = codec_client_->makeRequestWithBody(match_request_headers_, 10);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_THAT(response->headers(), Http::HttpStatusIs("401"));
  test_server_->waitForCounter("http.config_test.composite.filter_delegation_success",
                               testing::Eq(2));
}

} // namespace
} // namespace Envoy

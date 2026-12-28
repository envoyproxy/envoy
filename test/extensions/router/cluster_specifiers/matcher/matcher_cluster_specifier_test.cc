#include "source/extensions/router/cluster_specifiers/matcher/config.h"
#include "source/extensions/router/cluster_specifiers/matcher/matcher_cluster_specifier.h"

#include "test/mocks/router/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Router {
namespace Matcher {
namespace {

using testing::NiceMock;
using testing::Return;

class TestFieldFilterStateObject : public StreamInfo::FilterState::Object {
public:
  explicit TestFieldFilterStateObject(std::string cluster_key)
      : cluster_key_(std::move(cluster_key)) {}

  void setClusterKey(std::string cluster_key) { cluster_key_ = std::move(cluster_key); }

  bool hasFieldSupport() const override { return true; }
  FieldType getField(absl::string_view field_name) const override {
    if (field_name == "cluster_key" && !cluster_key_.empty()) {
      return absl::string_view(cluster_key_);
    }
    return absl::monostate{};
  }

private:
  std::string cluster_key_;
};

class MatcherClusterSpecifierPluginTest : public testing::Test {
public:
  void setUpTest(const std::string& yaml) {
    MatcherClusterSpecifierConfigProto proto_config{};
    TestUtility::loadFromYaml(yaml, proto_config);

    MatcherClusterSpecifierPluginFactoryConfig factory;

    plugin_ = factory.createClusterSpecifierPlugin(proto_config, server_factory_context_);
  }

  const std::string normal_config_yaml = R"EOF(
cluster_matcher:
  matcher_list:
    matchers:
    - predicate:
        single_predicate:
          input:
            name: "header"
            typed_config:
              '@type': type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
              header_name: env
          value_match:
            exact: staging
      on_match:
        action:
          name: "staging-cluster"
          typed_config:
            '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
            cluster: "staging-cluster"
    - predicate:
        single_predicate:
          input:
            name: "header"
            typed_config:
              '@type': type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
              header_name: env
          value_match:
            exact: prod
      on_match:
        action:
          name: "prod-cluster"
          typed_config:
            '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
            cluster: "prod-cluster"
  # Catch-all with a default cluster.
  on_no_match:
    action:
      name: "default-cluster"
      typed_config:
        '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
        cluster: "default-cluster"
  )EOF";

  const std::string normal_config_yaml_without_default_cluster = R"EOF(
cluster_matcher:
  matcher_list:
    matchers:
    - predicate:
        single_predicate:
          input:
            name: "header"
            typed_config:
              '@type': type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
              header_name: env
          value_match:
            exact: staging
      on_match:
        action:
          name: "staging-cluster"
          typed_config:
            '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
            cluster: "staging-cluster"
    - predicate:
        single_predicate:
          input:
            name: "header"
            typed_config:
              '@type': type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
              header_name: env
          value_match:
            exact: prod
      on_match:
        action:
          name: "prod-cluster"
          typed_config:
            '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
            cluster: "prod-cluster"
  )EOF";

  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
  std::shared_ptr<Envoy::Router::ClusterSpecifierPlugin> plugin_;
};

TEST_F(MatcherClusterSpecifierPluginTest, NormalConfigTest) {
  setUpTest(normal_config_yaml);

  auto mock_route = std::make_shared<NiceMock<Envoy::Router::MockRoute>>();
  {
    Http::TestRequestHeaderMapImpl headers{{":path", "/"}, {"env", "staging"}};
    auto route = plugin_->route(mock_route, headers, stream_info_, 0);
    EXPECT_EQ("staging-cluster", route->routeEntry()->clusterName());
  }

  {
    Http::TestRequestHeaderMapImpl headers{{":path", "/"}, {"env", "prod"}};
    auto route = plugin_->route(mock_route, headers, stream_info_, 0);
    EXPECT_EQ("prod-cluster", route->routeEntry()->clusterName());
  }

  {
    Http::TestRequestHeaderMapImpl headers{{":path", "/"}, {"env", "not-exist"}};
    auto route = plugin_->route(mock_route, headers, stream_info_, 0);
    EXPECT_EQ("default-cluster", route->routeEntry()->clusterName());
  }
}

TEST_F(MatcherClusterSpecifierPluginTest, NormalConfigWithoutDefaultCluster) {
  setUpTest(normal_config_yaml_without_default_cluster);

  auto mock_route = std::make_shared<NiceMock<Envoy::Router::MockRoute>>();
  {
    Http::TestRequestHeaderMapImpl headers{{":path", "/"}, {"env", "staging"}};
    auto route = plugin_->route(mock_route, headers, stream_info_, 0);
    EXPECT_EQ("staging-cluster", route->routeEntry()->clusterName());
  }

  {
    Http::TestRequestHeaderMapImpl headers{{":path", "/"}, {"env", "not-exist"}};
    auto route = plugin_->route(mock_route, headers, stream_info_, 0);
    EXPECT_EQ("", route->routeEntry()->clusterName());
  }
}

TEST_F(MatcherClusterSpecifierPluginTest, PathAndQueryParamMatchInputs) {
  const std::string path_and_query_yaml = R"EOF(
cluster_matcher:
  matcher_list:
    matchers:
    - predicate:
        and_matcher:
          predicate:
          - or_matcher:
              predicate:
              - single_predicate:
                  input:
                    name: envoy.matching.inputs.request_path
                    typed_config:
                      '@type': type.googleapis.com/envoy.type.matcher.v3.HttpRequestPathMatchInput
                      lowercase: true
                  value_match:
                    exact: "/api"
              - single_predicate:
                  input:
                    name: envoy.matching.inputs.request_path
                    typed_config:
                      '@type': type.googleapis.com/envoy.type.matcher.v3.HttpRequestPathMatchInput
                      lowercase: true
                  value_match:
                    prefix: "/api/"
          - single_predicate:
              input:
                name: query_params
                typed_config:
                  '@type': type.googleapis.com/envoy.type.matcher.v3.HttpRequestQueryParamMatchInput
                  query_param: "tier"
              value_match:
                exact: "canary"
      on_match:
        action:
          name: "canary-cluster"
          typed_config:
            '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
            cluster: "canary-cluster"
  on_no_match:
    action:
      name: "default-cluster"
      typed_config:
        '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
        cluster: "default-cluster"
  )EOF";

  setUpTest(path_and_query_yaml);

  auto mock_route = std::make_shared<NiceMock<Envoy::Router::MockRoute>>();
  {
    Http::TestRequestHeaderMapImpl headers{{":path", "/API?tier=canary"}};
    auto route = plugin_->route(mock_route, headers, stream_info_, 0);
    EXPECT_EQ("canary-cluster", route->routeEntry()->clusterName());
  }
  {
    Http::TestRequestHeaderMapImpl headers{{":path", "/apix?tier=canary"}};
    auto route = plugin_->route(mock_route, headers, stream_info_, 0);
    EXPECT_EQ("default-cluster", route->routeEntry()->clusterName());
  }
  // Pathless request falls through cleanly to on_no_match.
  {
    Http::TestRequestHeaderMapImpl headers{{":method", "CONNECT"}, {":authority", "example.com"}};
    auto route = plugin_->route(mock_route, headers, stream_info_, 0);
    EXPECT_EQ("default-cluster", route->routeEntry()->clusterName());
  }
}

TEST_F(MatcherClusterSpecifierPluginTest, RefreshRouteClusterClearsClusterOnNoMatch) {
  setUpTest(normal_config_yaml_without_default_cluster);

  auto mock_route = std::make_shared<NiceMock<Envoy::Router::MockRoute>>();
  Http::TestRequestHeaderMapImpl headers{{":path", "/"}, {"env", "staging"}};
  auto route = plugin_->route(mock_route, headers, stream_info_, 0);
  EXPECT_EQ("staging-cluster", route->routeEntry()->clusterName());

  // When a subsequent refresh no longer matches any branch, the previous cluster name must be
  // cleared instead of retaining stale state from the earlier attempt.
  headers.setCopy(Http::LowerCaseString("env"), "not-exist");
  route->routeEntry()->refreshRouteCluster(headers, stream_info_);
  EXPECT_EQ("", route->routeEntry()->clusterName());

  // A subsequent refresh that matches again updates the cluster name cleanly.
  headers.setCopy(Http::LowerCaseString("env"), "prod");
  route->routeEntry()->refreshRouteCluster(headers, stream_info_);
  EXPECT_EQ("prod-cluster", route->routeEntry()->clusterName());
}

TEST_F(MatcherClusterSpecifierPluginTest, ValidateClusters) {
  setUpTest(normal_config_yaml);
  NiceMock<Upstream::MockClusterManager> cm;

  // All configured clusters (including on_no_match) are checked in deterministic sorted order.
  {
    testing::InSequence s;
    EXPECT_CALL(cm, hasCluster("default-cluster")).WillOnce(Return(true));
    EXPECT_CALL(cm, hasCluster("prod-cluster")).WillOnce(Return(true));
    EXPECT_CALL(cm, hasCluster("staging-cluster")).WillOnce(Return(true));
  }
  EXPECT_TRUE(plugin_->validateClusters(cm).ok());

  {
    testing::InSequence s;
    EXPECT_CALL(cm, hasCluster("default-cluster")).WillOnce(Return(true));
    EXPECT_CALL(cm, hasCluster("prod-cluster")).WillOnce(Return(false));
  }
  const absl::Status status = plugin_->validateClusters(cm);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(status.message(), "route: unknown cluster 'prod-cluster'");
}

TEST_F(MatcherClusterSpecifierPluginTest, RejectsKeepMatchingConfig) {
  const std::string keep_matching_yaml = R"EOF(
cluster_matcher:
  matcher_list:
    matchers:
    - predicate:
        single_predicate:
          input:
            name: "header"
            typed_config:
              '@type': type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
              header_name: env
          value_match:
            exact: staging
      on_match:
        keep_matching: true
        action:
          name: "staging-cluster"
          typed_config:
            '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
            cluster: "staging-cluster"
  on_no_match:
    action:
      name: "default-cluster"
      typed_config:
        '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
        cluster: "default-cluster"
  )EOF";

  EXPECT_THROW_WITH_REGEX(
      setUpTest(keep_matching_yaml), EnvoyException,
      "requirement violation while creating cluster match tree:.*keep_matching is not supported");
}

TEST_F(MatcherClusterSpecifierPluginTest, RejectsUnsupportedDataInput) {
  const std::string unsupported_input_yaml = R"EOF(
cluster_matcher:
  matcher_list:
    matchers:
    - predicate:
        single_predicate:
          input:
            name: envoy.matching.inputs.destination_port
            typed_config:
              '@type': type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationPortInput
          value_match:
            exact: "80"
      on_match:
        action:
          name: "prod-cluster"
          typed_config:
            '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
            cluster: "prod-cluster"
  )EOF";

  EXPECT_THROW_WITH_REGEX(
      setUpTest(unsupported_input_yaml), EnvoyException,
      "requirement violation while creating cluster match tree:.*DestinationPortInput");
}

class ActionThenNullMatchTree : public Envoy::Matcher::MatchTree<Http::HttpMatchingData> {
public:
  Envoy::Matcher::ActionMatchResult match(const Http::HttpMatchingData&,
                                          Envoy::Matcher::SkippedMatchCb) override {
    if (calls_++ == 0) {
      return Envoy::Matcher::ActionMatchResult{action_};
    }
    return Envoy::Matcher::ActionMatchResult{Envoy::Matcher::ActionConstSharedPtr{}};
  }

private:
  uint32_t calls_{};
  const Envoy::Matcher::ActionConstSharedPtr action_{std::make_shared<ClusterAction>("first")};
};

TEST_F(MatcherClusterSpecifierPluginTest, NullActionInMatchResultTreatedAsNoMatch) {
  MatcherClusterSpecifierPlugin plugin(std::make_shared<ActionThenNullMatchTree>(), {});

  auto mock_route = std::make_shared<NiceMock<Envoy::Router::MockRoute>>();
  Http::TestRequestHeaderMapImpl headers{{":path", "/"}};
  auto route = plugin.route(mock_route, headers, stream_info_, 0);
  EXPECT_EQ("first", route->routeEntry()->clusterName());

  route->routeEntry()->refreshRouteCluster(headers, stream_info_);
  EXPECT_EQ("", route->routeEntry()->clusterName());
}

TEST_F(MatcherClusterSpecifierPluginTest, ExactMapFilterStateRefreshAndValidateClusters) {
  const std::string exact_map_yaml = R"EOF(
cluster_matcher:
  matcher_tree:
    input:
      name: envoy.matching.inputs.filter_state
      typed_config:
        '@type': type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.FilterStateInput
        key: test.candidate_route
        field: cluster_key
    exact_match_map:
      map:
        primary:
          action:
            name: cluster
            typed_config:
              '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
              cluster: cluster_a
        primary_alias:
          action:
            name: cluster
            typed_config:
              '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
              cluster: cluster_a
        secondary:
          matcher:
            matcher_list:
              matchers:
              - predicate:
                  single_predicate:
                    input:
                      name: header
                      typed_config:
                        '@type': type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                        header_name: region
                    value_match:
                      exact: eu
                on_match:
                  action:
                    name: cluster
                    typed_config:
                      '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
                      cluster: cluster_b_eu
            on_no_match:
              action:
                name: cluster
                typed_config:
                  '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
                  cluster: cluster_b_us
  )EOF";

  setUpTest(exact_map_yaml);

  // Deduplicated validation covers exact_match_map and nested sub-matchers.
  NiceMock<Upstream::MockClusterManager> cm;
  {
    testing::InSequence s;
    EXPECT_CALL(cm, hasCluster("cluster_a")).WillOnce(Return(true));
    EXPECT_CALL(cm, hasCluster("cluster_b_eu")).WillOnce(Return(true));
    EXPECT_CALL(cm, hasCluster("cluster_b_us")).WillOnce(Return(true));
  }
  EXPECT_TRUE(plugin_->validateClusters(cm).ok());

  {
    testing::InSequence s;
    EXPECT_CALL(cm, hasCluster("cluster_a")).WillOnce(Return(true));
    EXPECT_CALL(cm, hasCluster("cluster_b_eu")).WillOnce(Return(false));
  }
  EXPECT_EQ(plugin_->validateClusters(cm).message(), "route: unknown cluster 'cluster_b_eu'");

  // Verify FilterStateInput field lookup and refreshRouteCluster across retries.
  auto state = std::make_shared<TestFieldFilterStateObject>("primary");
  stream_info_.filterState()->setData("test.candidate_route", state,
                                      StreamInfo::FilterState::LifeSpan::Request);

  auto mock_route = std::make_shared<NiceMock<Envoy::Router::MockRoute>>();
  Http::TestRequestHeaderMapImpl headers{{":path", "/"}, {"region", "eu"}};
  auto route = plugin_->route(mock_route, headers, stream_info_, 0);
  EXPECT_EQ("cluster_a", route->routeEntry()->clusterName());

  state->setClusterKey("secondary");
  route->routeEntry()->refreshRouteCluster(headers, stream_info_);
  EXPECT_EQ("cluster_b_eu", route->routeEntry()->clusterName());

  state->setClusterKey("unmapped");
  route->routeEntry()->refreshRouteCluster(headers, stream_info_);
  EXPECT_EQ("", route->routeEntry()->clusterName());
}

TEST(SenselessTestForCoverage, SenselessTestForCoverage) {
  ClusterActionFactory factory;
  EXPECT_EQ("cluster", factory.name());
}

} // namespace
} // namespace Matcher
} // namespace Router
} // namespace Extensions
} // namespace Envoy

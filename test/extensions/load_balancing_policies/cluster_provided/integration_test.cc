#include <chrono>
#include <cstdint>

#include "envoy/config/endpoint/v3/endpoint_components.pb.h"

#include "source/common/common/base64.h"
#include "source/common/http/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/extensions/load_balancing_policies/cluster_provided/config.h"

#include "test/integration/http_integration.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace ClusterProvided {
namespace {

class ClusterProvidedIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                                       public HttpIntegrationTest {
public:
  ClusterProvidedIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {
    // Create 3 different upstream server.
    setUpstreamCount(3);
  }

  void initializeConfig(bool legacy_api = false, bool worker_local_cache = false) {
    if (worker_local_cache) {
      // The cluster has no endpoints to assign the fake upstream ports to.
      config_helper_.skipPortUsageValidation();
    }
    config_helper_.addConfigModifier(
        [legacy_api, worker_local_cache](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          auto* cluster_0 = bootstrap.mutable_static_resources()->mutable_clusters()->Mutable(0);
          ASSERT(cluster_0->name() == "cluster_0");

          std::string cluster_yaml;
          if (worker_local_cache) {
            cluster_yaml = R"EOF(
            name: cluster_0
            connect_timeout: 1.250s
            lb_policy: CLUSTER_PROVIDED
            cluster_type:
              name: envoy.cluster.original_dst
              typed_config:
                "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
                use_http_header: true
                worker_local_host_cache: {}
          )EOF";
          } else {
            cluster_yaml = R"EOF(
            name: cluster_0
            connect_timeout: 1.250s
            type: ORIGINAL_DST
            lb_policy: CLUSTER_PROVIDED
            original_dst_lb_config:
              use_http_header: true
          )EOF";
          }

          TestUtility::loadFromYaml(cluster_yaml, *cluster_0);

          // If legacy API is used, set the LB policy by the old way.
          if (legacy_api) {
            cluster_0->set_lb_policy(envoy::config::cluster::v3::Cluster::CLUSTER_PROVIDED);
            return;
          }

          auto* policy = cluster_0->mutable_load_balancing_policy();

          const std::string policy_yaml = R"EOF(
          policies:
          - typed_extension_config:
              name: envoy.load_balancing_policies.cluster_provided
              typed_config:
                "@type": type.googleapis.com/envoy.extensions.load_balancing_policies.cluster_provided.v3.ClusterProvided
          )EOF";

          TestUtility::loadFromYaml(policy_yaml, *policy);
        });

    HttpIntegrationTest::initialize();
  }

  void runNormalLoadBalancing(bool worker_local_cache = false) {
    for (uint64_t i = 0; i < 4; i++) {
      for (size_t upstream_index = 0; upstream_index < fake_upstreams_.size(); upstream_index++) {
        codec_client_ = makeHttpConnection(lookupPort("http"));

        const auto& upstream_target_address =
            fake_upstreams_[upstream_index]->localAddress()->asString();

        Http::TestRequestHeaderMapImpl request_headers{
            {":method", "GET"},
            {":path", "/"},
            {":scheme", "http"},
            {":authority", "example.com"},
            {"x-envoy-original-dst-host", upstream_target_address}};

        auto response = codec_client_->makeRequestWithBody(request_headers, 0);

        auto upstream = waitForNextUpstreamRequest({0, 1, 2});
        EXPECT_EQ(upstream.value(), upstream_index);

        upstream_request_->encodeHeaders(default_response_headers_, true);

        ASSERT_TRUE(response->waitForEndStream());

        EXPECT_TRUE(upstream_request_->complete());
        EXPECT_TRUE(response->complete());

        cleanupUpstreamAndDownstream();
      }
    }

    if (worker_local_cache) {
      // The workers created the hosts themselves, without host set updates from the main thread.
      EXPECT_GE(test_server_->counter("cluster.cluster_0.membership_change")->value(), 3);
      EXPECT_EQ(0, test_server_->counter("cluster_manager.cluster_updated")->value());
    } else {
      // Each new host is added to the host set on the main thread.
      test_server_->waitForCounter("cluster_manager.cluster_updated", testing::Ge(3));
    }
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ClusterProvidedIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Test the case where the cluster provided load balancer is configured by the load balancing
// policy API and it works as expected.
TEST_P(ClusterProvidedIntegrationTest, NormalLoadBalancing) {
  initializeConfig();
  runNormalLoadBalancing();
}

// Test the case where the cluster provided load balancer is configured by the legacy cluster LB
// policy API and it works as expected.
TEST_P(ClusterProvidedIntegrationTest, NormalLoadBalancingWithLegacyAPI) {
  initializeConfig(true);
  runNormalLoadBalancing();
}

TEST_P(ClusterProvidedIntegrationTest, NormalLoadBalancingWorkerLocalCache) {
  initializeConfig(/*legacy_api=*/false, /*worker_local_cache=*/true);
  runNormalLoadBalancing(/*worker_local_cache=*/true);
}

TEST_P(ClusterProvidedIntegrationTest, NormalLoadBalancingWithLegacyAPIWorkerLocalCache) {
  initializeConfig(/*legacy_api=*/true, /*worker_local_cache=*/true);
  runNormalLoadBalancing(/*worker_local_cache=*/true);
}

} // namespace
} // namespace ClusterProvided
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy

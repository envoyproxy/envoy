#include "envoy/extensions/load_balancing_policies/dynamic_modules/v3/dynamic_modules.pb.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/integration/http_integration.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace DynamicModules {
namespace {

class DynamicModulesLbIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                                        public HttpIntegrationTest {
public:
  DynamicModulesLbIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {
    autonomous_upstream_ = true;
    Envoy::Extensions::DynamicModules::DynamicModulesTestEnvironment::setModulesSearchPath();
  }

  static envoy::extensions::load_balancing_policies::dynamic_modules::v3::
      DynamicModulesLoadBalancerConfig
      createLbProto(const std::string& module_name, const std::string& config_str = "") {
    envoy::extensions::load_balancing_policies::dynamic_modules::v3::
        DynamicModulesLoadBalancerConfig lb_proto;
    lb_proto.mutable_dynamic_module_config()->set_name(module_name);
    lb_proto.set_lb_policy_name("test_lb");
    if (!config_str.empty()) {
      Protobuf::StringValue val;
      val.set_value(config_str);
      std::ignore = lb_proto.mutable_lb_policy_config()->PackFrom(val);
    }
    return lb_proto;
  }

  void initializeWithLbModule(const std::string& module_name) {
    config_helper_.addConfigModifier(
        [module_name](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          auto* cluster_0 = bootstrap.mutable_static_resources()->mutable_clusters()->Mutable(0);
          auto* policy = cluster_0->mutable_load_balancing_policy();
          auto* entry = policy->add_policies()->mutable_typed_extension_config();
          entry->set_name("envoy.load_balancing_policies.dynamic_modules");
          std::ignore = entry->mutable_typed_config()->PackFrom(createLbProto(module_name));
        });

    HttpIntegrationTest::initialize();
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, DynamicModulesLbIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Verifies that on_server_initialized and on_timer fire during real server startup.
TEST_P(DynamicModulesLbIntegrationTest, StartupLifecycleAndTimer) {
  initializeWithLbModule("lb_integration_test");
  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Ge(1));
  test_server_->waitForCounter("dynamicmodulescustom.timer_fired", testing::Ge(1));
  test_server_->waitForCounter("dynamicmodulescustom.startup_callout_cluster_not_found",
                               testing::Ge(1));
}

// Verifies that an asynchronous HTTP callout sent by the LB module completes through
// Envoy's real async client and delivers the response back to on_http_callout_done.
TEST_P(DynamicModulesLbIntegrationTest, MainThreadHttpCalloutCompletes) {
  initializeWithLbModule("lb_integration_test");
  test_server_->waitForCounter("dynamicmodulescustom.callout_success", testing::Ge(1));

  BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
      lookupPort("http"), "GET", "/test", "", Http::CodecType::HTTP1, version_);
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Verifies that for a cluster added at runtime after server initialization,
// on_server_initialized runs inline during cluster creation and a callout to that cluster
// returns ClusterNotFound because thread-local cluster state is not yet installed.
TEST_P(DynamicModulesLbIntegrationTest,
       RuntimeAddedClusterRunsServerInitializedInlineAndCalloutReturnsClusterNotFound) {
  initializeWithLbModule("lb_integration_test");

  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Ge(1));
  test_server_->waitForCounter("dynamicmodulescustom.callout_success", testing::Ge(1));

  // Build a dynamic cluster at runtime with config "cluster_runtime".
  envoy::config::cluster::v3::Cluster dynamic_cluster;
  dynamic_cluster.set_name("cluster_runtime");
  dynamic_cluster.mutable_connect_timeout()->set_seconds(5);
  dynamic_cluster.set_type(envoy::config::cluster::v3::Cluster::STATIC);
  auto* endpoint = dynamic_cluster.mutable_load_assignment()->add_endpoints();
  auto* lb_endpoint = endpoint->add_lb_endpoints();
  auto* address = lb_endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address();
  address->set_address(Network::Test::getLoopbackAddressString(version_));
  address->set_port_value(fake_upstreams_[0]->localAddress()->ip()->port());

  auto* policy = dynamic_cluster.mutable_load_balancing_policy();
  auto* entry = policy->add_policies()->mutable_typed_extension_config();
  entry->set_name("envoy.load_balancing_policies.dynamic_modules");
  std::ignore = entry->mutable_typed_config()->PackFrom(
      createLbProto("lb_integration_test", "cluster_runtime"));

  absl::Notification cluster_added;
  test_server_->server().dispatcher().post([this, &dynamic_cluster, &cluster_added]() {
    const auto result =
        test_server_->server().clusterManager().addOrUpdateCluster(dynamic_cluster, "1");
    EXPECT_TRUE(result.ok()) << result.status();
    cluster_added.Notify();
  });
  cluster_added.WaitForNotification();

  // Verify that on_server_initialized ran inline and its callout to "cluster_runtime" returned
  // ClusterNotFound.
  test_server_->waitForCounter("dynamicmodulescustom.runtime_callout_cluster_not_found",
                               testing::Ge(1));
  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Ge(2));
}

} // namespace
} // namespace DynamicModules
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy

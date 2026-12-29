#include "envoy/extensions/load_balancing_policies/dynamic_modules/v3/dynamic_modules.pb.h"

#include "source/extensions/dynamic_modules/dynamic_modules.h"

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
      createLbProto(const std::string& module_name, const std::string& lb_config = "") {
    envoy::extensions::load_balancing_policies::dynamic_modules::v3::
        DynamicModulesLoadBalancerConfig lb_proto;
    lb_proto.mutable_dynamic_module_config()->set_name(module_name);
    lb_proto.set_lb_policy_name("test_lb");
    if (!lb_config.empty()) {
      Protobuf::StringValue config_str;
      config_str.set_value(lb_config);
      std::ignore = lb_proto.mutable_lb_policy_config()->PackFrom(config_str);
    }
    return lb_proto;
  }

  void setupClusterEndpoint(envoy::config::cluster::v3::Cluster& cluster) {
    auto* endpoint = cluster.mutable_load_assignment()->add_endpoints();
    auto* lb_endpoint = endpoint->add_lb_endpoints();
    auto* address = lb_endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address();
    address->set_address(Network::Test::getLoopbackAddressString(version_));
    address->set_port_value(fake_upstreams_[0]->localAddress()->ip()->port());
  }

  void initializeWithLbModule(const std::string& module_name, const std::string& lb_config = "") {
    config_helper_.addConfigModifier([this, module_name, lb_config](
                                         envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* cluster_0 = bootstrap.mutable_static_resources()->mutable_clusters()->Mutable(0);
      auto* policy = cluster_0->mutable_load_balancing_policy();
      auto* entry = policy->add_policies()->mutable_typed_extension_config();
      entry->set_name("envoy.load_balancing_policies.dynamic_modules");
      std::ignore = entry->mutable_typed_config()->PackFrom(createLbProto(module_name, lb_config));

      auto* coordinator = bootstrap.mutable_static_resources()->add_clusters();
      coordinator->set_name("coordinator_cluster");
      coordinator->mutable_connect_timeout()->set_seconds(5);
      coordinator->set_type(envoy::config::cluster::v3::Cluster::STATIC);
      coordinator->mutable_load_assignment()->set_cluster_name("coordinator_cluster");
      setupClusterEndpoint(*coordinator);
    });

    HttpIntegrationTest::initialize();
  }

  envoy::config::cluster::v3::Cluster createDynamicCluster(const std::string& cluster_name,
                                                           const std::string& module_name,
                                                           const std::string& lb_config = "") {
    envoy::config::cluster::v3::Cluster dynamic_cluster;
    dynamic_cluster.set_name(cluster_name);
    dynamic_cluster.mutable_connect_timeout()->set_seconds(5);
    dynamic_cluster.set_type(envoy::config::cluster::v3::Cluster::STATIC);
    dynamic_cluster.mutable_load_assignment()->set_cluster_name(cluster_name);
    setupClusterEndpoint(dynamic_cluster);

    auto* policy = dynamic_cluster.mutable_load_balancing_policy();
    auto* entry = policy->add_policies()->mutable_typed_extension_config();
    entry->set_name("envoy.load_balancing_policies.dynamic_modules");
    std::ignore = entry->mutable_typed_config()->PackFrom(createLbProto(module_name, lb_config));
    return dynamic_cluster;
  }

  void addDynamicCluster(const envoy::config::cluster::v3::Cluster& dynamic_cluster,
                         const std::string& version = "1") {
    absl::Notification cluster_added;
    test_server_->server().dispatcher().post([this, &dynamic_cluster, &version, &cluster_added]() {
      const auto result =
          test_server_->server().clusterManager().addOrUpdateCluster(dynamic_cluster, version);
      EXPECT_TRUE(result.ok()) << result.status();
      cluster_added.Notify();
    });
    cluster_added.WaitForNotification();
  }

  void removeCluster(const std::string& cluster_name) {
    absl::Notification cluster_removed;
    test_server_->server().dispatcher().post([this, &cluster_name, &cluster_removed]() {
      const bool removed = test_server_->server().clusterManager().removeCluster(cluster_name);
      EXPECT_TRUE(removed);
      cluster_removed.Notify();
    });
    cluster_removed.WaitForNotification();
  }

  bool hasThreadLocalCluster(const std::string& cluster_name) {
    bool exists = false;
    absl::Notification cluster_checked;
    test_server_->server().dispatcher().post([this, &cluster_name, &exists, &cluster_checked]() {
      exists =
          (test_server_->server().clusterManager().getThreadLocalCluster(cluster_name) != nullptr);
      cluster_checked.Notify();
    });
    cluster_checked.WaitForNotification();
    return exists;
  }

  void verifyTrafficRoutes() {
    BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
        lookupPort("http"), "GET", "/test", "", Http::CodecType::HTTP1, version_);
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, DynamicModulesLbIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// The router reports each attempt to a module that enabled upstream request results as its
// cluster's own policy.
TEST_P(DynamicModulesLbIntegrationTest, UpstreamRequestResultReachesTheModule) {
  // The server loads the same shared object, so these read the counters it writes.
  auto module = Extensions::DynamicModules::newDynamicModule(
      Extensions::DynamicModules::testSharedObjectPath("lb_upstream_request_result", "c"), true);
  ASSERT_TRUE(module.ok());
  module.value()->getFunctionPointer<void (*)()>("lb_upstream_request_result_reset").value()();

  initializeWithLbModule("lb_upstream_request_result");
  verifyTrafficRoutes();

  EXPECT_EQ(
      1,
      module.value()->getFunctionPointer<int (*)()>("lb_upstream_request_result_count").value()());
  EXPECT_EQ(
      200, module.value()
               ->getFunctionPointer<uint32_t (*)()>("lb_upstream_request_result_last_response_code")
               .value()());
  EXPECT_EQ(
      fake_upstreams_[0]->localAddress()->asString(),
      module.value()
          ->getFunctionPointer<const char* (*)()>("lb_upstream_request_result_last_host_address")
          .value()());
  EXPECT_GT(module.value()
                ->getFunctionPointer<uint64_t (*)()>("lb_upstream_request_result_last_latency_ns")
                .value()(),
            0);
  EXPECT_EQ(0, module.value()
                   ->getFunctionPointer<int (*)()>("lb_upstream_request_result_bad_pointer_count")
                   .value()());
}

// Verify that on_server_initialized and on_timer_fired fire during server startup.
TEST_P(DynamicModulesLbIntegrationTest, StartupLifecycleAndTimer) {
  initializeWithLbModule("lb_integration_test");
  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(1));
  test_server_->waitForCounter("dynamicmodulescustom.timer_fired", testing::Ge(1));
  test_server_->waitForCounter("dynamicmodulescustom.startup_callout_cluster_not_found",
                               testing::Eq(1));
}

// Verify that an async HTTP callout sent by the module completes and delivers the response.
TEST_P(DynamicModulesLbIntegrationTest, HttpCalloutSuccess) {
  initializeWithLbModule("lb_integration_test");
  verifyTrafficRoutes();

  test_server_->waitForCounter("dynamicmodulescustom.callout_success", testing::Eq(1));
  EXPECT_EQ(0, test_server_->counter("dynamicmodulescustom.init_complete_signaled")->value());
}

// Verify that a static cluster remains active and serves traffic despite callout failure.
TEST_P(DynamicModulesLbIntegrationTest, StaticClusterCalloutFailure) {
  initializeWithLbModule("lb_integration_test", "fail_callout");

  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(1));
  test_server_->waitForCounter("dynamicmodulescustom.callout_failure", testing::Eq(1));

  EXPECT_EQ(0, test_server_->counter("dynamicmodulescustom.callout_success")->value());
  EXPECT_EQ(0, test_server_->counter("dynamicmodulescustom.init_complete_signaled")->value());

  verifyTrafficRoutes();
}

// Verify that a dynamic cluster holds warming when an initial callout fails.
TEST_P(DynamicModulesLbIntegrationTest, DynamicClusterCalloutFailure) {
  initializeWithLbModule("lb_integration_test");

  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(1));
  test_server_->waitForCounter("dynamicmodulescustom.callout_success", testing::Eq(1));

  addDynamicCluster(
      createDynamicCluster("dynamic_cluster_fail", "lb_integration_test", "fail_callout"));

  // Warming remains held without signal_init_complete.
  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(2));
  test_server_->waitForCounter("dynamicmodulescustom.callout_failure", testing::Eq(1));
  test_server_->waitForGauge("cluster.dynamic_cluster_fail.warming_state", testing::Eq(1));
  EXPECT_EQ(1, test_server_->counter("dynamicmodulescustom.callout_success")->value());
  EXPECT_EQ(0, test_server_->counter("dynamicmodulescustom.init_complete_signaled")->value());
  EXPECT_FALSE(hasThreadLocalCluster("dynamic_cluster_fail"));

  verifyTrafficRoutes();
}

// Verify that a dynamic cluster calling out to its own uninstalled name remains warming.
TEST_P(DynamicModulesLbIntegrationTest, DynamicClusterCallingSelf) {
  initializeWithLbModule("lb_integration_test");

  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(1));
  test_server_->waitForCounter("dynamicmodulescustom.callout_success", testing::Eq(1));

  addDynamicCluster(
      createDynamicCluster("cluster_runtime", "lb_integration_test", "cluster_runtime"));

  test_server_->waitForCounter("dynamicmodulescustom.runtime_callout_cluster_not_found",
                               testing::Eq(1));
  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(2));
  test_server_->waitForGauge("cluster.cluster_runtime.warming_state", testing::Eq(1));
  EXPECT_FALSE(hasThreadLocalCluster("cluster_runtime"));
}

// Verify that a dynamic cluster unblocks warming when its initial callout succeeds.
TEST_P(DynamicModulesLbIntegrationTest, DynamicClusterCalloutSuccess) {
  initializeWithLbModule("lb_integration_test");

  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(1));
  test_server_->waitForCounter("dynamicmodulescustom.callout_success", testing::Eq(1));

  addDynamicCluster(
      createDynamicCluster("dynamic_cluster_success", "lb_integration_test", "cluster_0"));

  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(2));
  test_server_->waitForCounter("dynamicmodulescustom.callout_success", testing::Eq(2));
  test_server_->waitForCounter("dynamicmodulescustom.init_complete_signaled", testing::Eq(1));
  test_server_->waitForGauge("cluster.dynamic_cluster_success.warming_state", testing::Eq(0));
  EXPECT_TRUE(hasThreadLocalCluster("dynamic_cluster_success"));
}

// Verify that in-place CDS update calling out to its active predecessor succeeds without UAF.
TEST_P(DynamicModulesLbIntegrationTest, InPlaceUpdateCalloutToSelf) {
  initializeWithLbModule("lb_integration_test");

  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(1));
  test_server_->waitForCounter("dynamicmodulescustom.callout_success", testing::Eq(1));

  // 1. Add version 1 targeting cluster_0.
  addDynamicCluster(
      createDynamicCluster("dynamic_cluster_update", "lb_integration_test", "cluster_0"));
  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(2));
  test_server_->waitForCounter("dynamicmodulescustom.callout_success", testing::Eq(2));
  test_server_->waitForCounter("dynamicmodulescustom.init_complete_signaled", testing::Eq(1));
  test_server_->waitForGauge("cluster.dynamic_cluster_update.warming_state", testing::Eq(0));
  EXPECT_TRUE(hasThreadLocalCluster("dynamic_cluster_update"));

  // 2. Update to version 2 targeting version 1.
  auto update_cluster = createDynamicCluster("dynamic_cluster_update", "lb_integration_test",
                                             "dynamic_cluster_update");
  addDynamicCluster(update_cluster, "2");

  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(3));
  test_server_->waitForCounter("dynamicmodulescustom.callout_success", testing::Eq(3));
  test_server_->waitForCounter("dynamicmodulescustom.init_complete_signaled", testing::Eq(2));
  test_server_->waitForGauge("cluster.dynamic_cluster_update.warming_state", testing::Eq(0));
  EXPECT_TRUE(hasThreadLocalCluster("dynamic_cluster_update"));
}

// Verify that a dynamic cluster in InitMode::Inline unblocks warming immediately on return.
TEST_P(DynamicModulesLbIntegrationTest, DynamicClusterInlineMode) {
  initializeWithLbModule("lb_integration_test");

  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(1));
  test_server_->waitForCounter("dynamicmodulescustom.callout_success", testing::Eq(1));

  addDynamicCluster(createDynamicCluster("dynamic_inline", "lb_integration_test", "inline"));

  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(2));
  test_server_->waitForGauge("cluster.dynamic_inline.warming_state", testing::Eq(0));
  EXPECT_TRUE(hasThreadLocalCluster("dynamic_inline"));
}

// Verify that a dynamic cluster held in warming can be removed cleanly.
TEST_P(DynamicModulesLbIntegrationTest, RemoveWarmingCluster) {
  initializeWithLbModule("lb_integration_test");

  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(1));
  test_server_->waitForCounter("dynamicmodulescustom.callout_success", testing::Eq(1));

  addDynamicCluster(
      createDynamicCluster("dynamic_cluster_remove", "lb_integration_test", "fail_callout"));

  test_server_->waitForCounter("dynamicmodulescustom.server_initialized", testing::Eq(2));
  test_server_->waitForCounter("dynamicmodulescustom.callout_failure", testing::Eq(1));
  test_server_->waitForGauge("cluster.dynamic_cluster_remove.warming_state", testing::Eq(1));
  EXPECT_FALSE(hasThreadLocalCluster("dynamic_cluster_remove"));

  removeCluster("dynamic_cluster_remove");

  EXPECT_FALSE(hasThreadLocalCluster("dynamic_cluster_remove"));
  verifyTrafficRoutes();
}

} // namespace
} // namespace DynamicModules
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy

#include "envoy/admin/v3/config_dump.pb.h"
#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/extensions/filters/http/dynamic_modules/v3/dynamic_modules.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"

#include "test/integration/ads_integration.h"
#include "test/test_common/environment.h"
#include "test/test_common/resources.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace {

// A listener whose HTTP filter is a dynamic module that refuses its configuration with a rejection
// message is rejected over ADS. The message reaches the xDS rejection that the management server
// receives and the listener's error state in the admin config dump.
class DynamicModuleConfigRejectionIntegrationTest : public AdsIntegrationTest {
public:
  // A listener like buildListener() builds, with the refusing dynamic module filter in front of
  // the router.
  envoy::config::listener::v3::Listener buildRefusedListener(const std::string& name) {
    envoy::config::listener::v3::Listener listener = buildListener(name, "route_config_0");
    auto* hcm_config =
        listener.mutable_filter_chains(0)->mutable_filters(0)->mutable_typed_config();
    envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager hcm;
    EXPECT_TRUE(hcm_config->UnpackTo(&hcm));

    envoy::extensions::filters::http::dynamic_modules::v3::DynamicModuleFilter module_filter;
    module_filter.mutable_dynamic_module_config()->set_name(
        "http_filter_config_new_fail_with_reason");
    module_filter.set_filter_name("foo");
    Protobuf::StringValue module_config;
    module_config.set_value("reason");
    std::ignore = module_filter.mutable_filter_config()->PackFrom(module_config);

    auto* http_filter = hcm.add_http_filters();
    http_filter->set_name("envoy.extensions.filters.http.dynamic_modules");
    std::ignore = http_filter->mutable_typed_config()->PackFrom(module_filter);
    // Move the new filter in front of the router, which must stay last.
    hcm.mutable_http_filters()->SwapElements(0, hcm.http_filters_size() - 1);

    std::ignore = hcm_config->PackFrom(hcm);
    return listener;
  }
};

INSTANTIATE_TEST_SUITE_P(
    IpVersionsClientTypeSotw, DynamicModuleConfigRejectionIntegrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                     testing::ValuesIn(TestEnvironment::getsGrpcVersionsForTest()),
                     testing::Values(Grpc::SotwOrDelta::Sotw)),
    AdsIntegrationTest::protocolTestParamsToString);

TEST_P(DynamicModuleConfigRejectionIntegrationTest, RejectionMessageReachesNackAndConfigDump) {
  TestEnvironment::setEnvVar(
      "ENVOY_DYNAMIC_MODULES_SEARCH_PATH",
      TestEnvironment::substitute("{{ test_rundir }}/test/extensions/dynamic_modules/test_data/c"),
      1);
  initialize();

  // Bring up cluster_0 and listener_0, as AdsIntegrationTestBase::testBasicFlow() does.
  EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Cluster, "", {}, {}, {}, true));
  sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster,
                                                             {buildCluster("cluster_0")},
                                                             {buildCluster("cluster_0")}, {}, "1");
  EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().ClusterLoadAssignment, "",
                                      {"cluster_0"}, {"cluster_0"}, {}));
  sendDiscoveryResponse<envoy::config::endpoint::v3::ClusterLoadAssignment>(
      Config::TestTypeUrl::get().ClusterLoadAssignment, {buildClusterLoadAssignment("cluster_0")},
      {buildClusterLoadAssignment("cluster_0")}, {}, "1");
  EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Cluster, "1", {}, {}, {}));
  EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Listener, "", {}, {}, {}));
  sendDiscoveryResponse<envoy::config::listener::v3::Listener>(
      Config::TestTypeUrl::get().Listener, {buildListener("listener_0", "route_config_0")},
      {buildListener("listener_0", "route_config_0")}, {}, "1");
  EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().ClusterLoadAssignment, "1",
                                      {"cluster_0"}, {}, {}));
  EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().RouteConfiguration, "",
                                      {"route_config_0"}, {"route_config_0"}, {}));
  sendDiscoveryResponse<envoy::config::route::v3::RouteConfiguration>(
      Config::TestTypeUrl::get().RouteConfiguration,
      {buildRouteConfig("route_config_0", "cluster_0")},
      {buildRouteConfig("route_config_0", "cluster_0")}, {}, "1");
  EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Listener, "1", {}, {}, {}));
  EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().RouteConfiguration, "1",
                                      {"route_config_0"}, {}, {}));
  test_server_->waitForCounter("listener_manager.listener_create_success", testing::Ge(1));

  // Add listener_1, whose dynamic module refuses its filter configuration with a message.
  const std::string expected_error = "Failed to create filter config: Failed to initialize dynamic "
                                     "module: invalid directive at line 3";
  sendDiscoveryResponse<envoy::config::listener::v3::Listener>(
      Config::TestTypeUrl::get().Listener,
      {buildListener("listener_0", "route_config_0"), buildRefusedListener("listener_1")},
      {buildListener("listener_0", "route_config_0"), buildRefusedListener("listener_1")}, {}, "2");
  EXPECT_TRUE(compareDiscoveryRequest(
      Config::TestTypeUrl::get().Listener, "1", {}, {}, {}, false,
      Grpc::Status::WellKnownGrpcStatus::Internal,
      "Error adding/updating listener(s) listener_1: " + expected_error + "\n"));

  bool found = false;
  const envoy::admin::v3::ListenersConfigDump listeners_dump = getListenersConfigDump();
  for (const auto& dynamic_listener : listeners_dump.dynamic_listeners()) {
    if (dynamic_listener.name() == "listener_1") {
      found = true;
      EXPECT_EQ(expected_error, dynamic_listener.error_state().details());
    }
  }
  EXPECT_TRUE(found);
}

} // namespace
} // namespace Envoy

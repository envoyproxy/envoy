#include "envoy/admin/v3/clusters.pb.h"
#include "envoy/upstream/admin_endpoint_provider.h"

#include "source/common/network/address_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/server/admin/clusters_handler.h"
#include "source/server/admin/clusters_request.h"

#include "test/common/upstream/utility.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/server/admin/admin_instance.h"

using testing::Return;
using testing::ReturnPointee;
using testing::ReturnRef;

namespace Envoy {
namespace Server {

namespace {

// Makes the mock cluster manager list and look up the clusters in `cluster_maps`.
void setClusters(Upstream::MockClusterManager& cluster_manager,
                 const Upstream::ClusterManager::ClusterInfoMaps& cluster_maps) {
  ON_CALL(cluster_manager, clusters()).WillByDefault(ReturnPointee(&cluster_maps));
  ON_CALL(cluster_manager, getActiveCluster(testing::_))
      .WillByDefault([&cluster_maps](absl::string_view name) -> OptRef<const Upstream::Cluster> {
        const auto it = cluster_maps.active_clusters_.find(name);
        if (it == cluster_maps.active_clusters_.end()) {
          return std::nullopt;
        }
        return it->second.get();
      });
}

} // namespace

INSTANTIATE_TEST_SUITE_P(IpVersions, AdminInstanceTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(AdminInstanceTest, ClustersJsonAndText) {
  Upstream::ClusterManager::ClusterInfoMaps cluster_maps;
  setClusters(server_.cluster_manager_, cluster_maps);

  NiceMock<Upstream::MockClusterMockPrioritySet> cluster;
  cluster_maps.active_clusters_.emplace(cluster.info_->name_, cluster);

  NiceMock<Upstream::Outlier::MockDetector> outlier_detector;
  ON_CALL(Const(cluster), outlierDetector()).WillByDefault(Return(&outlier_detector));
  ON_CALL(outlier_detector,
          successRateEjectionThreshold(
              Upstream::Outlier::DetectorHostMonitor::SuccessRateMonitorType::ExternalOrigin))
      .WillByDefault(Return(6.0));
  ON_CALL(outlier_detector,
          successRateEjectionThreshold(
              Upstream::Outlier::DetectorHostMonitor::SuccessRateMonitorType::LocalOrigin))
      .WillByDefault(Return(9.0));

  ON_CALL(*cluster.info_, addedViaApi()).WillByDefault(Return(true));
  static const std::string mock_eds_service_name = "potato_launcher";
  ON_CALL(*cluster.info_, edsServiceName()).WillByDefault(ReturnRef(mock_eds_service_name));

  Upstream::MockHostSet* host_set = cluster.priority_set_.getMockHostSet(0);
  auto host = std::make_shared<NiceMock<Upstream::MockHost>>();

  envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");
  locality.set_zone("test_zone");
  locality.set_sub_zone("test_sub_zone");
  ON_CALL(*host, locality()).WillByDefault(ReturnRef(locality));

  host_set->hosts_.emplace_back(host);
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://1.2.3.4:80");
  ON_CALL(*host, address()).WillByDefault(Return(address));
  const std::string hostname = "foo.com";
  ON_CALL(*host, hostname()).WillByDefault(ReturnRef(hostname));

  // Add stats in random order and validate that they come in order.
  Stats::PrimitiveCounter test_counter;
  test_counter.add(10);
  Stats::PrimitiveCounter rest_counter;
  rest_counter.add(10);
  Stats::PrimitiveCounter arest_counter;
  arest_counter.add(5);
  std::vector<std::pair<absl::string_view, Stats::PrimitiveCounterReference>> counters = {
      {"arest_counter", arest_counter},
      {"rest_counter", rest_counter},
      {"test_counter", test_counter},
  };
  Stats::PrimitiveGauge test_gauge;
  test_gauge.set(11);
  Stats::PrimitiveGauge atest_gauge;
  atest_gauge.set(10);
  std::vector<std::pair<absl::string_view, Stats::PrimitiveGaugeReference>> gauges = {
      {"atest_gauge", atest_gauge},
      {"test_gauge", test_gauge},
  };
  ON_CALL(*host, counters()).WillByDefault([&counters]() { return counters; });
  ON_CALL(*host, gauges()).WillByDefault([&gauges]() { return gauges; });

  ON_CALL(*host, healthFlagGet(Upstream::Host::HealthFlag::FAILED_ACTIVE_HC))
      .WillByDefault(Return(true));
  ON_CALL(*host, healthFlagGet(Upstream::Host::HealthFlag::FAILED_OUTLIER_CHECK))
      .WillByDefault(Return(true));
  ON_CALL(*host, healthFlagGet(Upstream::Host::HealthFlag::FAILED_EDS_HEALTH))
      .WillByDefault(Return(false));
  ON_CALL(*host, healthFlagGet(Upstream::Host::HealthFlag::EDS_STATUS_DRAINING))
      .WillByDefault(Return(true));
  ON_CALL(*host, healthFlagGet(Upstream::Host::HealthFlag::DEGRADED_ACTIVE_HC))
      .WillByDefault(Return(true));
  ON_CALL(*host, healthFlagGet(Upstream::Host::HealthFlag::DEGRADED_EDS_HEALTH))
      .WillByDefault(Return(true));
  ON_CALL(*host, healthFlagGet(Upstream::Host::HealthFlag::PENDING_DYNAMIC_REMOVAL))
      .WillByDefault(Return(true));

  ON_CALL(
      host->outlier_detector_,
      successRate(Upstream::Outlier::DetectorHostMonitor::SuccessRateMonitorType::ExternalOrigin))
      .WillByDefault(Return(43.2));
  ON_CALL(*host, weight()).WillByDefault(Return(5));
  ON_CALL(host->outlier_detector_,
          successRate(Upstream::Outlier::DetectorHostMonitor::SuccessRateMonitorType::LocalOrigin))
      .WillByDefault(Return(93.2));
  ON_CALL(*host, priority()).WillByDefault(Return(6));

  Buffer::OwnedImpl response;
  Http::TestResponseHeaderMapImpl header_map;
  EXPECT_EQ(Http::Code::OK, getCallback("/clusters?format=json", header_map, response));
  std::string output_json = response.toString();
  envoy::admin::v3::Clusters output_proto;
  TestUtility::loadFromJson(output_json, output_proto);

  const std::string expected_json = R"EOF({
 "cluster_statuses": [
  {
   "name": "fake_cluster",
   "observability_name": "observability_name",
   "eds_service_name": "potato_launcher",
   "success_rate_ejection_threshold": {
    "value": 6
   },
   "local_origin_success_rate_ejection_threshold": {
    "value": 9
   },
   "added_via_api": true,
   "circuit_breakers": {
    "thresholds": [
     {
      "max_connections": 1,
      "max_pending_requests": 1024,
      "max_requests": 1024,
      "max_retries": 1
     },
     {
      "priority": "HIGH",
      "max_connections": 1,
      "max_pending_requests": 1024,
      "max_requests": 1024,
      "max_retries": 1
     }
    ]
   },
   "host_statuses": [
    {
     "address": {
      "socket_address": {
       "protocol": "TCP",
       "address": "1.2.3.4",
       "port_value": 80
      }
     },
     "stats": [
       {
       "name": "arest_counter",
       "value": "5",
       "type": "COUNTER"
       },
       {
       "name": "rest_counter",
       "value": "10",
       "type": "COUNTER"
      },
      {
       "name": "test_counter",
       "value": "10",
       "type": "COUNTER"
      },
      {
       "name": "atest_gauge",
       "value": "10",
       "type": "GAUGE"
      },
      {
       "name": "test_gauge",
       "value": "11",
       "type": "GAUGE"
      }
     ],
     "health_status": {
      "eds_health_status": "DRAINING",
      "failed_active_health_check": true,
      "failed_outlier_check": true,
      "failed_active_degraded_check": true,
      "pending_dynamic_removal": true
     },
     "success_rate": {
      "value": 43.2
     },
     "weight": 5,
     "hostname": "foo.com",
     "priority": 6,
     "local_origin_success_rate": {
      "value": 93.2
     },
     "locality": {
       "region": "test_region",
       "zone": "test_zone",
       "sub_zone": "test_sub_zone"
     }
    }
   ]
  }
 ]
}
)EOF";

  envoy::admin::v3::Clusters expected_proto;
  TestUtility::loadFromJson(expected_json, expected_proto);

  // Ensure the protos created from each JSON are equivalent.
  EXPECT_THAT(output_proto, ProtoEq(expected_proto));

  // Ensure that the normal text format is used by default.
  Buffer::OwnedImpl response2;
  EXPECT_EQ(Http::Code::OK, getCallback("/clusters", header_map, response2));
  const std::string expected_text = R"EOF(fake_cluster::observability_name::observability_name
fake_cluster::outlier::success_rate_average::0
fake_cluster::outlier::success_rate_ejection_threshold::6
fake_cluster::outlier::local_origin_success_rate_average::0
fake_cluster::outlier::local_origin_success_rate_ejection_threshold::9
fake_cluster::default_priority::max_connections::1
fake_cluster::default_priority::max_pending_requests::1024
fake_cluster::default_priority::max_requests::1024
fake_cluster::default_priority::max_retries::1
fake_cluster::high_priority::max_connections::1
fake_cluster::high_priority::max_pending_requests::1024
fake_cluster::high_priority::max_requests::1024
fake_cluster::high_priority::max_retries::1
fake_cluster::added_via_api::true
fake_cluster::eds_service_name::potato_launcher
fake_cluster::1.2.3.4:80::arest_counter::5
fake_cluster::1.2.3.4:80::atest_gauge::10
fake_cluster::1.2.3.4:80::rest_counter::10
fake_cluster::1.2.3.4:80::test_counter::10
fake_cluster::1.2.3.4:80::test_gauge::11
fake_cluster::1.2.3.4:80::hostname::foo.com
fake_cluster::1.2.3.4:80::health_flags::/failed_active_hc/failed_outlier_check/degraded_active_hc/degraded_eds_health/pending_dynamic_removal/eds_status_draining
fake_cluster::1.2.3.4:80::weight::5
fake_cluster::1.2.3.4:80::region::test_region
fake_cluster::1.2.3.4:80::zone::test_zone
fake_cluster::1.2.3.4:80::sub_zone::test_sub_zone
fake_cluster::1.2.3.4:80::canary::false
fake_cluster::1.2.3.4:80::priority::6
fake_cluster::1.2.3.4:80::success_rate::43.2
fake_cluster::1.2.3.4:80::local_origin_success_rate::93.2
)EOF";
  EXPECT_EQ(expected_text, response2.toString());
}

TEST_P(AdminInstanceTest, TestClusterFilter) {
  Upstream::ClusterManager::ClusterInfoMaps cluster_maps;
  setClusters(server_.cluster_manager_, cluster_maps);

  auto createCluster = [&](const std::string& name) {
    auto cluster = std::make_unique<NiceMock<Upstream::MockClusterMockPrioritySet>>();
    ON_CALL(*cluster->info_, name()).WillByDefault(testing::ReturnRefOfCopy(name));
    ON_CALL(Const(*cluster), outlierDetector()).WillByDefault(Return(nullptr));
    cluster_maps.active_clusters_.emplace(name, *cluster);
    return cluster;
  };

  auto cluster1 = createCluster("test-bar-1");
  auto cluster2 = createCluster("test-foo-2");
  auto cluster3 = createCluster("test-baz-3");
  auto cluster4 = createCluster("test-bar-4");

  Buffer::OwnedImpl response;
  Http::TestResponseHeaderMapImpl header_map;
  EXPECT_EQ(Http::Code::OK,
            getCallback("/clusters?format=json&filter=^test-bar-1$", header_map, response));
  std::string output_json = response.toString();
  envoy::admin::v3::Clusters output_proto;
  TestUtility::loadFromJson(output_json, output_proto);
  EXPECT_EQ(1, output_proto.cluster_statuses_size());
  EXPECT_EQ("test-bar-1", output_proto.cluster_statuses(0).name());
  response.drain(response.length());

  EXPECT_EQ(Http::Code::OK,
            getCallback("/clusters?format=json&filter=^test", header_map, response));
  output_json = response.toString();
  TestUtility::loadFromJson(output_json, output_proto);
  std::vector<std::string> cluster_names;
  for (const auto& cluster_status : output_proto.cluster_statuses()) {
    cluster_names.push_back(cluster_status.name());
  }
  EXPECT_THAT(cluster_names, testing::UnorderedElementsAre("test-bar-1", "test-foo-2", "test-baz-3",
                                                           "test-bar-4"));
  response.drain(response.length());
  cluster_names.clear();

  EXPECT_EQ(Http::Code::OK, getCallback("/clusters?format=json&filter=bar", header_map, response));
  output_json = response.toString();
  TestUtility::loadFromJson(output_json, output_proto);
  for (const auto& cluster_status : output_proto.cluster_statuses()) {
    cluster_names.push_back(cluster_status.name());
  }
  EXPECT_THAT(cluster_names, testing::UnorderedElementsAre("test-bar-1", "test-bar-4"));
  response.drain(response.length());
  cluster_names.clear();

  EXPECT_EQ(Http::Code::OK,
            getCallback("/clusters?format=json&filter=test-foo-5", header_map, response));
  output_json = response.toString();
  TestUtility::loadFromJson(output_json, output_proto);
  EXPECT_EQ(0, output_proto.cluster_statuses_size());
  response.drain(response.length());

  EXPECT_EQ(Http::Code::OK, getCallback("/clusters?format=json&filter=", header_map, response));
  output_json = response.toString();
  TestUtility::loadFromJson(output_json, output_proto);
  for (const auto& cluster_status : output_proto.cluster_statuses()) {
    cluster_names.push_back(cluster_status.name());
  }
  EXPECT_THAT(cluster_names, testing::UnorderedElementsAre("test-bar-1", "test-foo-2", "test-baz-3",
                                                           "test-bar-4"));
  response.drain(response.length());
  cluster_names.clear();

  EXPECT_EQ(Http::Code::OK,
            getCallback("/clusters?filter=^(test-bar-1|test-baz-3)$", header_map, response));
  std::string output_text = response.toString();
  EXPECT_THAT(output_text, testing::HasSubstr("test-bar-1"));
  EXPECT_THAT(output_text, testing::HasSubstr("test-baz-3"));
  EXPECT_THAT(output_text, testing::Not(testing::HasSubstr("test-foo-2")));
  EXPECT_THAT(output_text, testing::Not(testing::HasSubstr("test-bar-4")));
}

TEST_P(AdminInstanceTest, TestSetHealthFlag) {
  std::shared_ptr<Upstream::MockClusterInfo> cluster{new NiceMock<Upstream::MockClusterInfo>()};
  Event::MockDispatcher dispatcher;
  auto host = Upstream::makeTestHost(cluster, "tcp://127.0.0.1:9000");
  envoy::admin::v3::HostHealthStatus health_status;

  // FAILED_ACTIVE_HC
  host->healthFlagSet(Upstream::Host::HealthFlag::FAILED_ACTIVE_HC);
  setHealthFlag(Upstream::Host::HealthFlag::FAILED_ACTIVE_HC, *host, health_status);
  EXPECT_TRUE(health_status.failed_active_health_check());

  host->healthFlagClear(Upstream::Host::HealthFlag::FAILED_ACTIVE_HC);
  setHealthFlag(Upstream::Host::HealthFlag::FAILED_ACTIVE_HC, *host, health_status);
  EXPECT_FALSE(health_status.failed_active_health_check());

  // FAILED_OUTLIER_CHECK
  host->healthFlagSet(Upstream::Host::HealthFlag::FAILED_OUTLIER_CHECK);
  setHealthFlag(Upstream::Host::HealthFlag::FAILED_OUTLIER_CHECK, *host, health_status);
  EXPECT_TRUE(health_status.failed_outlier_check());

  host->healthFlagClear(Upstream::Host::HealthFlag::FAILED_OUTLIER_CHECK);
  setHealthFlag(Upstream::Host::HealthFlag::FAILED_OUTLIER_CHECK, *host, health_status);
  EXPECT_FALSE(health_status.failed_outlier_check());

  // FAILED_EDS_HEALTH
  host->healthFlagSet(Upstream::Host::HealthFlag::FAILED_EDS_HEALTH);
  setHealthFlag(Upstream::Host::HealthFlag::FAILED_EDS_HEALTH, *host, health_status);
  EXPECT_EQ(health_status.eds_health_status(), envoy::config::core::v3::UNHEALTHY);

  host->healthFlagClear(Upstream::Host::HealthFlag::FAILED_EDS_HEALTH);

  // DEGRADED_EDS_HEALTH
  host->healthFlagSet(Upstream::Host::HealthFlag::DEGRADED_EDS_HEALTH);
  setHealthFlag(Upstream::Host::HealthFlag::DEGRADED_EDS_HEALTH, *host, health_status);
  EXPECT_EQ(health_status.eds_health_status(), envoy::config::core::v3::DEGRADED);

  // EDS_STATUS_DRAINING
  host->healthFlagSet(Upstream::Host::HealthFlag::EDS_STATUS_DRAINING);
  setHealthFlag(Upstream::Host::HealthFlag::EDS_STATUS_DRAINING, *host, health_status);
  EXPECT_EQ(health_status.eds_health_status(), envoy::config::core::v3::DRAINING);

  health_status.Clear();

  host->healthFlagClear(Upstream::Host::HealthFlag::EDS_STATUS_DRAINING);
  setHealthFlag(Upstream::Host::HealthFlag::EDS_STATUS_DRAINING, *host, health_status);
  EXPECT_FALSE(health_status.eds_health_status());

  // DEGRADED_ACTIVE_HC
  host->healthFlagSet(Upstream::Host::HealthFlag::DEGRADED_ACTIVE_HC);
  setHealthFlag(Upstream::Host::HealthFlag::DEGRADED_ACTIVE_HC, *host, health_status);
  EXPECT_TRUE(health_status.failed_active_degraded_check());

  host->healthFlagClear(Upstream::Host::HealthFlag::DEGRADED_ACTIVE_HC);
  setHealthFlag(Upstream::Host::HealthFlag::DEGRADED_ACTIVE_HC, *host, health_status);
  EXPECT_FALSE(health_status.failed_active_degraded_check());

  // PENDING_DYNAMIC_REMOVAL
  host->healthFlagSet(Upstream::Host::HealthFlag::PENDING_DYNAMIC_REMOVAL);
  setHealthFlag(Upstream::Host::HealthFlag::PENDING_DYNAMIC_REMOVAL, *host, health_status);
  EXPECT_TRUE(health_status.pending_dynamic_removal());

  host->healthFlagClear(Upstream::Host::HealthFlag::PENDING_DYNAMIC_REMOVAL);
  setHealthFlag(Upstream::Host::HealthFlag::PENDING_DYNAMIC_REMOVAL, *host, health_status);
  EXPECT_FALSE(health_status.pending_dynamic_removal());

  // PENDING_ACTIVE_HC
  host->healthFlagSet(Upstream::Host::HealthFlag::PENDING_ACTIVE_HC);
  setHealthFlag(Upstream::Host::HealthFlag::PENDING_ACTIVE_HC, *host, health_status);
  EXPECT_TRUE(health_status.pending_active_hc());

  host->healthFlagClear(Upstream::Host::HealthFlag::PENDING_ACTIVE_HC);
  setHealthFlag(Upstream::Host::HealthFlag::PENDING_ACTIVE_HC, *host, health_status);
  EXPECT_FALSE(health_status.pending_active_hc());

  // EXCLUDED_VIA_IMMEDIATE_HC_FAIL
  host->healthFlagSet(Upstream::Host::HealthFlag::EXCLUDED_VIA_IMMEDIATE_HC_FAIL);
  setHealthFlag(Upstream::Host::HealthFlag::EXCLUDED_VIA_IMMEDIATE_HC_FAIL, *host, health_status);
  EXPECT_TRUE(health_status.excluded_via_immediate_hc_fail());

  host->healthFlagClear(Upstream::Host::HealthFlag::EXCLUDED_VIA_IMMEDIATE_HC_FAIL);
  setHealthFlag(Upstream::Host::HealthFlag::EXCLUDED_VIA_IMMEDIATE_HC_FAIL, *host, health_status);
  EXPECT_FALSE(health_status.excluded_via_immediate_hc_fail());

  // ACTIVE_HC_TIMEOUT
  host->healthFlagSet(Upstream::Host::HealthFlag::ACTIVE_HC_TIMEOUT);
  setHealthFlag(Upstream::Host::HealthFlag::ACTIVE_HC_TIMEOUT, *host, health_status);
  EXPECT_TRUE(health_status.active_hc_timeout());

  host->healthFlagClear(Upstream::Host::HealthFlag::ACTIVE_HC_TIMEOUT);
  setHealthFlag(Upstream::Host::HealthFlag::ACTIVE_HC_TIMEOUT, *host, health_status);
  EXPECT_FALSE(health_status.active_hc_timeout());
}

namespace {

// Minimal AdminEndpointProvider returning a fixed set of endpoints.
class FakeAdminEndpointProvider : public Upstream::AdminEndpointProvider {
public:
  std::vector<AdminEndpoint> adminEndpoints() const override { return endpoints_; }
  std::vector<AdminEndpoint> endpoints_;
};

// A cluster that exposes a caller-provided AdminEndpointProvider.
class MockClusterWithAdminEndpoints : public Upstream::MockClusterMockPrioritySet {
public:
  const Upstream::AdminEndpointProvider* adminEndpointProvider() const override {
    return provider_;
  }
  const Upstream::AdminEndpointProvider* provider_{nullptr};
};

} // namespace

// A cluster's AdminEndpointProvider endpoints are rendered as synthetic host statuses on /clusters,
// in both JSON and text, without being real load-balanced hosts.
TEST_P(AdminInstanceTest, ClustersAdminEndpoints) {
  Upstream::ClusterManager::ClusterInfoMaps cluster_maps;
  setClusters(server_.cluster_manager_, cluster_maps);

  FakeAdminEndpointProvider provider;
  Upstream::AdminEndpointProvider::AdminEndpoint endpoint;
  endpoint.address =
      std::make_shared<Network::Address::EnvoyInternalInstance>("none:cluster-a", "node-a");
  endpoint.hostname = "node-a";
  endpoint.health = envoy::config::core::v3::HEALTHY;
  endpoint.gauges.emplace_back("rt_connection_count", 3);
  provider.endpoints_.push_back(endpoint);

  NiceMock<MockClusterWithAdminEndpoints> cluster;
  cluster.provider_ = &provider;
  cluster_maps.active_clusters_.emplace(cluster.info_->name_, cluster);

  // JSON: the synthetic endpoint appears as a host_status with its address, gauge and health.
  {
    Buffer::OwnedImpl response;
    Http::TestResponseHeaderMapImpl header_map;
    EXPECT_EQ(Http::Code::OK, getCallback("/clusters?format=json", header_map, response));
    envoy::admin::v3::Clusters output;
    TestUtility::loadFromJson(response.toString(), output);
    ASSERT_EQ(1, output.cluster_statuses_size());
    ASSERT_EQ(1, output.cluster_statuses(0).host_statuses_size());
    const auto& host_status = output.cluster_statuses(0).host_statuses(0);
    EXPECT_EQ("node-a", host_status.hostname());
    EXPECT_EQ("none:cluster-a",
              host_status.address().envoy_internal_address().server_listener_name());
    EXPECT_EQ("node-a", host_status.address().envoy_internal_address().endpoint_id());
    EXPECT_EQ(envoy::config::core::v3::HEALTHY, host_status.health_status().eds_health_status());
    EXPECT_EQ(1, host_status.weight());
    ASSERT_EQ(1, host_status.stats_size());
    EXPECT_EQ("rt_connection_count", host_status.stats(0).name());
    EXPECT_EQ(3, host_status.stats(0).value());
    EXPECT_EQ(envoy::admin::v3::SimpleMetric::GAUGE, host_status.stats(0).type());
  }

  // Text: lines for the synthetic endpoint, keyed by its rendered address. Health and weight use
  // the same vocabulary as regular hosts ("healthy", numeric weight).
  {
    Buffer::OwnedImpl response;
    Http::TestResponseHeaderMapImpl header_map;
    EXPECT_EQ(Http::Code::OK, getCallback("/clusters", header_map, response));
    const std::string text = response.toString();
    EXPECT_THAT(text, testing::HasSubstr("envoy://none:cluster-a/node-a::rt_connection_count::3"));
    EXPECT_THAT(text, testing::HasSubstr("envoy://none:cluster-a/node-a::hostname::node-a"));
    EXPECT_THAT(text, testing::HasSubstr("envoy://none:cluster-a/node-a::weight::1"));
    EXPECT_THAT(text, testing::HasSubstr("envoy://none:cluster-a/node-a::health_flags::healthy"));
  }
}

// An AdminEndpoint with a null address is skipped in both JSON and text rendering.
TEST_P(AdminInstanceTest, ClustersAdminEndpointsNullAddressSkipped) {
  Upstream::ClusterManager::ClusterInfoMaps cluster_maps;
  setClusters(server_.cluster_manager_, cluster_maps);

  FakeAdminEndpointProvider provider;
  // Null-address endpoint: must be skipped.
  provider.endpoints_.emplace_back();
  // Valid endpoint: must still be rendered.
  Upstream::AdminEndpointProvider::AdminEndpoint valid;
  valid.address =
      std::make_shared<Network::Address::EnvoyInternalInstance>("none:cluster-a", "node-a");
  valid.hostname = "node-a";
  provider.endpoints_.push_back(valid);

  NiceMock<MockClusterWithAdminEndpoints> cluster;
  cluster.provider_ = &provider;
  cluster_maps.active_clusters_.emplace(cluster.info_->name_, cluster);

  {
    Buffer::OwnedImpl response;
    Http::TestResponseHeaderMapImpl header_map;
    EXPECT_EQ(Http::Code::OK, getCallback("/clusters?format=json", header_map, response));
    envoy::admin::v3::Clusters output;
    TestUtility::loadFromJson(response.toString(), output);
    ASSERT_EQ(1, output.cluster_statuses_size());
    // Only the valid endpoint is rendered.
    ASSERT_EQ(1, output.cluster_statuses(0).host_statuses_size());
    EXPECT_EQ("node-a", output.cluster_statuses(0).host_statuses(0).hostname());
  }

  {
    Buffer::OwnedImpl response;
    Http::TestResponseHeaderMapImpl header_map;
    EXPECT_EQ(Http::Code::OK, getCallback("/clusters", header_map, response));
    EXPECT_THAT(response.toString(),
                testing::HasSubstr("envoy://none:cluster-a/node-a::hostname::node-a"));
  }
}

TEST_P(AdminInstanceTest, ClustersInvalidFilter) {
  for (const absl::string_view path : {"/clusters?filter=[", "/clusters?format=json&filter=["}) {
    Buffer::OwnedImpl response;
    Http::TestResponseHeaderMapImpl header_map;
    EXPECT_EQ(Http::Code::BadRequest, getCallback(path, header_map, response));
    EXPECT_EQ("Invalid re2 regex", response.toString());
  }
}

class ClustersRequestTest : public testing::Test {
public:
  ClustersRequestTest() { setClusters(cluster_manager_, cluster_maps_); }

  void addCluster(const std::string& name) {
    auto cluster = std::make_unique<NiceMock<Upstream::MockClusterMockPrioritySet>>();
    ON_CALL(*cluster->info_, name()).WillByDefault(testing::ReturnRefOfCopy(name));
    ON_CALL(Const(*cluster), outlierDetector()).WillByDefault(Return(nullptr));
    cluster_maps_.active_clusters_.emplace(name, *cluster);
    clusters_.emplace(name, std::move(cluster));
  }

  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  Upstream::ClusterManager::ClusterInfoMaps cluster_maps_;
  std::map<std::string, std::unique_ptr<NiceMock<Upstream::MockClusterMockPrioritySet>>> clusters_;
  Http::TestResponseHeaderMapImpl response_headers_;
  Buffer::OwnedImpl response_;
};

// A cluster that is removed while the response is being streamed is skipped.
TEST_F(ClustersRequestTest, ClusterRemovedBetweenChunks) {
  addCluster("cluster_a");
  addCluster("cluster_b");
  addCluster("cluster_c");

  // The chunk size makes each chunk hold a single cluster.
  ClustersRequest request(cluster_manager_, ClustersRequest::Format::Text, std::nullopt, 1);
  EXPECT_EQ(Http::Code::OK, request.start(response_headers_));
  EXPECT_TRUE(request.nextChunk(response_));

  // The order of the clusters is unspecified, so pick one that has not been written yet.
  std::string removed;
  for (const auto& [name, cluster] : clusters_) {
    if (!absl::StrContains(response_.toString(), name)) {
      removed = name;
      break;
    }
  }
  ASSERT_FALSE(removed.empty());
  cluster_maps_.active_clusters_.erase(removed);
  clusters_.erase(removed);

  while (request.nextChunk(response_)) {
  }
  EXPECT_EQ(2, clusters_.size());
  for (const auto& [name, cluster] : clusters_) {
    EXPECT_THAT(response_.toString(), testing::HasSubstr(name));
  }
  EXPECT_THAT(response_.toString(), testing::Not(testing::HasSubstr(removed)));
}

// The JSON is still valid if all clusters after the first one are removed.
TEST_F(ClustersRequestTest, LastClustersRemovedJson) {
  addCluster("cluster_a");
  addCluster("cluster_b");
  addCluster("cluster_c");

  ClustersRequest request(cluster_manager_, ClustersRequest::Format::Json, std::nullopt, 1);
  EXPECT_EQ(Http::Code::OK, request.start(response_headers_));
  EXPECT_TRUE(request.nextChunk(response_));
  cluster_maps_.active_clusters_.clear();
  while (request.nextChunk(response_)) {
  }

  envoy::admin::v3::Clusters output;
  TestUtility::loadFromJson(response_.toString(), output);
  EXPECT_EQ(1, output.cluster_statuses_size());
}

// The streamed JSON is identical to pretty-printing all clusters as a single proto.
TEST_F(ClustersRequestTest, JsonMatchesPrettyPrintedProto) {
  for (const int num_clusters : {0, 1, 3}) {
    while (static_cast<int>(clusters_.size()) < num_clusters) {
      addCluster(absl::StrCat("cluster_", clusters_.size()));
    }

    ClustersRequest request(cluster_manager_, ClustersRequest::Format::Json, std::nullopt, 1);
    EXPECT_EQ(Http::Code::OK, request.start(response_headers_));
    EXPECT_EQ("application/json", response_headers_.getContentTypeValue());
    Buffer::OwnedImpl response;
    while (request.nextChunk(response)) {
    }

    envoy::admin::v3::Clusters output;
    TestUtility::loadFromJson(response.toString(), output);
    EXPECT_EQ(num_clusters, output.cluster_statuses_size());
    EXPECT_EQ(MessageUtil::getJsonStringFromMessageOrError(output, true), response.toString());
  }
}

} // namespace Server
} // namespace Envoy

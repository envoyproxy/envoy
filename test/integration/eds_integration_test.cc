#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/health_check.pb.h"
#include "envoy/config/endpoint/v3/endpoint.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/thread_local/thread_local.h"
#include "envoy/type/v3/http.pb.h"

#include "source/common/config/metadata.h"
#include "source/common/config/well_known_names.h"
#include "source/common/upstream/load_balancer_context_base.h"

#include "test/config/utility.h"
#include "test/integration/http_integration.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/test_runtime.h"

#include "absl/synchronization/notification.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::Contains;
using testing::Eq;
using testing::Ge;
using testing::Key;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace {

void validateClusters(const Upstream::ClusterManager::ClusterInfoMap& active_cluster_map,
                      const std::string& cluster, size_t expected_active_clusters,
                      size_t hosts_expected, size_t healthy_hosts, size_t degraded_hosts) {
  EXPECT_EQ(expected_active_clusters, active_cluster_map.size());
  ASSERT_EQ(1, active_cluster_map.count(cluster));
  const auto& cluster_ref = active_cluster_map.find(cluster)->second;
  const auto& hostset_per_priority = cluster_ref.get().prioritySet().hostSetsPerPriority();
  EXPECT_EQ(1, hostset_per_priority.size());
  const Envoy::Upstream::HostSetPtr& host_set = hostset_per_priority[0];
  EXPECT_EQ(hosts_expected, host_set->hosts().size());
  EXPECT_EQ(healthy_hosts, host_set->healthyHosts().size());
  EXPECT_EQ(degraded_hosts, host_set->degradedHosts().size());
};

// Integration test for EDS features. EDS is consumed via filesystem
// subscription.
class EdsIntegrationTest
    : public testing::TestWithParam<std::tuple<Network::Address::IpVersion, bool>>,
      public HttpIntegrationTest {
public:
  EdsIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, std::get<0>(GetParam())),
        codec_client_type_(envoy::type::v3::HTTP1),
        deferred_cluster_creation_(std::get<1>(GetParam())) {}

  // We need to supply the endpoints via EDS to provide health status. Use a
  // filesystem delivery to simplify test mechanics.
  void setEndpointsInPriorities(uint32_t first_priority, uint32_t second_priority,
                                bool await_update = true) {
    envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
    cluster_load_assignment.set_cluster_name("cluster_0");

    {
      for (uint32_t i = 0; i < first_priority; ++i) {
        auto* locality_lb_endpoints = cluster_load_assignment.add_endpoints();
        auto* endpoint = locality_lb_endpoints->add_lb_endpoints();
        setUpstreamAddress(i, *endpoint);
      }
    }

    {
      for (uint32_t i = first_priority; i < first_priority + second_priority; ++i) {
        auto* locality_lb_endpoints = cluster_load_assignment.add_endpoints();
        locality_lb_endpoints->set_priority(1);
        auto* endpoint = locality_lb_endpoints->add_lb_endpoints();
        setUpstreamAddress(i, *endpoint);
      }
    }

    if (await_update) {
      eds_helper_.setEdsAndWait({cluster_load_assignment}, *test_server_);
    } else {
      eds_helper_.setEds({cluster_load_assignment});
    }
  }

  void
  sendPlainEds(const envoy::config::endpoint::v3::ClusterLoadAssignment& cluster_load_assignment,
               bool await_update = true) {
    if (await_update) {
      eds_helper_.setEdsAndWait({cluster_load_assignment}, *test_server_);
    } else {
      eds_helper_.setEds({cluster_load_assignment});
    }
  }

  struct EndpointSettingOptions {
    uint32_t total_endpoints = 1;
    uint32_t healthy_endpoints = 0;
    uint32_t degraded_endpoints = 0;
    uint32_t disable_active_hc_endpoints = 0;
    std::optional<uint32_t> load_balancing_weight = std::nullopt;
    std::optional<bool> weighted_priority_health = std::nullopt;
    std::optional<uint32_t> overprovisioning_factor = std::nullopt;
    std::optional<uint32_t> drop_overload_numerator = std::nullopt;
  };

  // We need to supply the endpoints via EDS to provide health status. Use a
  // filesystem delivery to simplify test mechanics.
  void setEndpoints(const EndpointSettingOptions& endpoint_setting, bool remaining_unhealthy = true,
                    bool await_update = true) {
    ASSERT(endpoint_setting.total_endpoints >=
           endpoint_setting.healthy_endpoints + endpoint_setting.degraded_endpoints);
    ASSERT(endpoint_setting.total_endpoints >= endpoint_setting.disable_active_hc_endpoints);
    envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
    cluster_load_assignment.set_cluster_name("cluster_0");
    if (endpoint_setting.overprovisioning_factor.has_value()) {
      cluster_load_assignment.mutable_policy()->mutable_overprovisioning_factor()->set_value(
          endpoint_setting.overprovisioning_factor.value());
    }
    if (endpoint_setting.weighted_priority_health.has_value()) {
      cluster_load_assignment.mutable_policy()->set_weighted_priority_health(
          endpoint_setting.weighted_priority_health.value());
    }

    if (endpoint_setting.drop_overload_numerator.has_value()) {
      auto* drop_overload = cluster_load_assignment.mutable_policy()->add_drop_overloads();
      drop_overload->set_category("test");
      drop_overload->mutable_drop_percentage()->set_denominator(
          envoy::type::v3::FractionalPercent::HUNDRED);
      drop_overload->mutable_drop_percentage()->set_numerator(
          endpoint_setting.drop_overload_numerator.value());
    }

    auto* locality_lb_endpoints = cluster_load_assignment.add_endpoints();

    for (uint32_t i = 0; i < endpoint_setting.total_endpoints; ++i) {
      auto* endpoint = locality_lb_endpoints->add_lb_endpoints();
      setUpstreamAddress(i, *endpoint);
      // First N endpoints are degraded, next M are healthy and the remaining endpoints are
      // unhealthy or unknown depending on remaining_unhealthy.
      if (i < endpoint_setting.degraded_endpoints) {
        endpoint->set_health_status(envoy::config::core::v3::DEGRADED);
      } else if (i >= endpoint_setting.healthy_endpoints + endpoint_setting.degraded_endpoints) {
        endpoint->set_health_status(remaining_unhealthy ? envoy::config::core::v3::UNHEALTHY
                                                        : envoy::config::core::v3::UNKNOWN);
      }
      if (i < endpoint_setting.disable_active_hc_endpoints) {
        endpoint->mutable_endpoint()
            ->mutable_health_check_config()
            ->set_disable_active_health_check(true);
      }
      if (endpoint_setting.load_balancing_weight.has_value()) {
        endpoint->mutable_load_balancing_weight()->set_value(
            endpoint_setting.load_balancing_weight.value());
      }
    }

    if (await_update) {
      eds_helper_.setEdsAndWait({cluster_load_assignment}, *test_server_);
    } else {
      eds_helper_.setEds({cluster_load_assignment});
    }
  }

  void
  initializeTest(bool http_active_hc,
                 std::function<void(envoy::config::cluster::v3::Cluster& cluster)> cluster_modifier,
                 uint32_t upstream_count = 4) {
    setUpstreamCount(upstream_count);
    if (codec_client_type_ == envoy::type::v3::HTTP2) {
      setUpstreamProtocol(Http::CodecType::HTTP2);
    }
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      // Switch predefined cluster_0 to CDS filesystem sourcing.
      bootstrap.mutable_dynamic_resources()->mutable_cds_config()->set_resource_api_version(
          envoy::config::core::v3::ApiVersion::V3);
      bootstrap.mutable_dynamic_resources()
          ->mutable_cds_config()
          ->mutable_path_config_source()
          ->set_path(cds_helper_.cdsPath());
      bootstrap.mutable_static_resources()->clear_clusters();
      bootstrap.mutable_cluster_manager()->set_enable_deferred_cluster_creation(
          deferred_cluster_creation_);
    });

    // Set validate_clusters to false to allow us to reference a CDS cluster.
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) { hcm.mutable_route_config()->mutable_validate_clusters()->set_value(false); });

    cluster_.mutable_connect_timeout()->CopyFrom(
        Protobuf::util::TimeUtil::MillisecondsToDuration(100));
    cluster_.set_name("cluster_0");
    cluster_.set_type(envoy::config::cluster::v3::Cluster::EDS);
    auto* eds_cluster_config = cluster_.mutable_eds_cluster_config();
    eds_cluster_config->mutable_eds_config()->set_resource_api_version(
        envoy::config::core::v3::ApiVersion::V3);
    eds_cluster_config->mutable_eds_config()->mutable_path_config_source()->set_path(
        eds_helper_.edsPath());
    if (http_active_hc) {
      auto* health_check = cluster_.add_health_checks();
      health_check->mutable_timeout()->set_seconds(30);
      // TODO(mattklein123): Consider using simulated time here.
      health_check->mutable_interval()->CopyFrom(
          Protobuf::util::TimeUtil::MillisecondsToDuration(100));
      health_check->mutable_no_traffic_interval()->CopyFrom(
          Protobuf::util::TimeUtil::MillisecondsToDuration(100));
      health_check->mutable_unhealthy_threshold()->set_value(1);
      health_check->mutable_healthy_threshold()->set_value(1);
      health_check->mutable_http_health_check()->set_path("/healthcheck");
      health_check->mutable_http_health_check()->set_codec_client_type(codec_client_type_);
    }
    setEndpoints({/*total_endpoints=*/0}, true, false);

    if (cluster_modifier != nullptr) {
      cluster_modifier(cluster_);
    }
    cds_helper_.setCds({cluster_});
    initialize();
    test_server_->waitForGauge("cluster_manager.warming_clusters", Eq(0));
  }

  void initializeTest(bool http_active_hc) { initializeTest(http_active_hc, nullptr); }

  void dropOverloadTest(uint32_t numerator, const std::string& status) {
    autonomous_upstream_ = true;

    initializeTest(false);
    EndpointSettingOptions options;
    options.total_endpoints = 2;
    options.healthy_endpoints = 2;
    options.drop_overload_numerator = numerator;
    setEndpoints(options);

    // Check deferred.
    if (deferred_cluster_creation_) {
      test_server_->waitForGauge("thread_local_cluster_manager.worker_0.clusters_inflated", Eq(0));
    }
    BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
        lookupPort("http"), "GET", "/cluster_0", "", downstream_protocol_, version_, "foo.com");
    ASSERT_TRUE(response->complete());
    EXPECT_EQ(status, response->headers().getStatusValue());
    if (numerator == 100) {
      EXPECT_THAT(response->headers(),
                  ContainsHeader("x-envoy-unconditional-drop-overload", "true"));
    }
    cleanupUpstreamAndDownstream();
  }

  void initializeRingHashLocalityWeightedTest(uint32_t upstream_count) {
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
          route->mutable_route()->add_hash_policy()->mutable_header()->set_header_name(
              "x-hash-key");
        });

    initializeTest(
        /*http_active_hc=*/true,
        [](envoy::config::cluster::v3::Cluster& cluster) {
          cluster.set_lb_policy(envoy::config::cluster::v3::Cluster::RING_HASH);
          cluster.mutable_common_lb_config()->mutable_locality_weighted_lb_config();
          cluster.mutable_common_lb_config()->mutable_update_merge_window()->set_seconds(0);
          cluster.mutable_eds_cluster_config()->set_graceful_host_removal(true);
          // Keep periodic health checks from racing with initial health checks during the test.
          cluster.mutable_health_checks(0)->mutable_interval()->set_seconds(60);
          cluster.mutable_health_checks(0)->mutable_no_traffic_interval()->set_seconds(60);
        },
        upstream_count);

    hc_conns_.resize(upstream_count);
    hc_streams_.resize(upstream_count);
    data_conns_.resize(upstream_count);
    codec_client_ = makeHttpConnection(lookupPort("http"));
  }

  void addLocalityEndpoints(envoy::config::endpoint::v3::ClusterLoadAssignment& cla,
                            const std::string& zone, uint32_t weight,
                            const std::vector<uint32_t>& upstreams) {
    auto* locality_lb_endpoints = cla.add_endpoints();
    locality_lb_endpoints->mutable_locality()->set_zone(zone);
    locality_lb_endpoints->mutable_load_balancing_weight()->set_value(weight);
    for (uint32_t idx : upstreams) {
      auto* lb_endpoint = locality_lb_endpoints->add_lb_endpoints();
      setUpstreamAddress(idx, *lb_endpoint);
      // Hash by index rather than by address: the upstream ports are random, and with some ports
      // the keys that a test sends all miss one of the hosts.
      Config::Metadata::mutableMetadataValue(*lb_endpoint->mutable_metadata(),
                                             Config::MetadataFilters::get().ENVOY_LB,
                                             Config::MetadataEnvoyLbKeys::get().HASH_KEY)
          .set_string_value(absl::StrCat("upstream_", idx));
    }
  }

  void waitForHealthCheck(uint32_t idx) {
    ASSERT_TRUE(fake_upstreams_[idx]->waitForHttpConnection(*dispatcher_, hc_conns_[idx]));
    ASSERT_TRUE(hc_conns_[idx]->waitForNewStream(*dispatcher_, hc_streams_[idx]));
    ASSERT_TRUE(hc_streams_[idx]->waitForEndStream(*dispatcher_));
    EXPECT_EQ("/healthcheck", hc_streams_[idx]->headers().getPathValue());
  }

  void passHealthCheck(uint32_t idx) {
    hc_streams_[idx]->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  }

  void waitForLbUpdateOnWorkerThread() {
    absl::Notification done_notification;
    ThreadLocal::TypedSlotPtr<> slot;
    test_server_->server().dispatcher().post([&] {
      slot = ThreadLocal::TypedSlot<>::makeUnique(test_server_->server().threadLocal());
      slot->set(
          [](Event::Dispatcher&) -> ThreadLocal::ThreadLocalObjectSharedPtr { return nullptr; });
      slot->runOnAllThreads([](OptRef<ThreadLocal::ThreadLocalObject>) {},
                            [&slot, &done_notification] {
                              slot.reset(nullptr);
                              done_notification.Notify();
                            });
    });
    done_notification.WaitForNotification();
  }

  uint32_t sendHashedRequest(const std::string& key,
                             const std::vector<uint32_t>& active_upstreams) {
    Http::TestRequestHeaderMapImpl headers{{":method", "GET"},
                                           {":path", "/cluster_0"},
                                           {":scheme", "http"},
                                           {":authority", "foo.com"},
                                           {"x-hash-key", key}};
    auto response = codec_client_->makeHeaderOnlyRequest(headers);
    Event::TestTimeSystem::RealTimeBound bound(TestUtility::DefaultTimeout);
    while (bound.withinBound()) {
      for (uint32_t idx : active_upstreams) {
        if (data_conns_[idx] != nullptr && !data_conns_[idx]->connected()) {
          data_conns_[idx].reset();
        }
        if (data_conns_[idx] == nullptr &&
            !fake_upstreams_[idx]->waitForHttpConnection(*dispatcher_, data_conns_[idx],
                                                         std::chrono::milliseconds(5))) {
          continue;
        }
        FakeStreamPtr stream;
        if (data_conns_[idx]->waitForNewStream(*dispatcher_, stream,
                                               std::chrono::milliseconds(5))) {
          RELEASE_ASSERT(stream->waitForEndStream(*dispatcher_), "stream end timeout");
          EXPECT_EQ("/cluster_0", stream->headers().getPathValue());
          stream->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
          RELEASE_ASSERT(response->waitForEndStream(), "response end timeout");
          EXPECT_EQ("200", response->headers().getStatusValue());
          return idx;
        }
      }
    }
    ADD_FAILURE() << "Timed out waiting for upstream request for key " << key;
    return active_upstreams.size();
  }

  void cleanupRingHashConnections() {
    for (auto& conn : hc_conns_) {
      if (conn != nullptr && conn->connected()) {
        ASSERT_TRUE(conn->close());
        ASSERT_TRUE(conn->waitForDisconnect());
      }
    }
    for (auto& conn : data_conns_) {
      if (conn != nullptr && conn->connected()) {
        ASSERT_TRUE(conn->close());
        ASSERT_TRUE(conn->waitForDisconnect());
      }
    }
    codec_client_->close();
  }

  envoy::type::v3::CodecClientType codec_client_type_{};
  const bool deferred_cluster_creation_{};
  EdsHelper eds_helper_;
  CdsHelper cds_helper_;
  envoy::config::cluster::v3::Cluster cluster_;
  std::vector<FakeHttpConnectionPtr> hc_conns_;
  std::vector<FakeStreamPtr> hc_streams_;
  std::vector<FakeHttpConnectionPtr> data_conns_;
};

INSTANTIATE_TEST_SUITE_P(
    IpVersions, EdsIntegrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()), testing::Bool()));

// Validates that endpoints can be added and then moved to other priorities without causing crashes.
// Primarily as a regression test for https://github.com/envoyproxy/envoy/issues/8764
TEST_P(EdsIntegrationTest, Http2UpdatePriorities) {
  codec_client_type_ = envoy::type::v3::HTTP2;
  initializeTest(true);

  setEndpointsInPriorities(2, 2);

  setEndpointsInPriorities(4, 0);

  setEndpointsInPriorities(0, 4);
}

// Verifies that a new cluster can we warmed when using HTTP/2 health checking. Regression test
// of the issue detailed in issue #6951.
TEST_P(EdsIntegrationTest, Http2HcClusterRewarming) {
  codec_client_type_ = envoy::type::v3::HTTP2;
  initializeTest(true);

  // There is 1 total endpoint.
  setEndpoints(EndpointSettingOptions(), false);
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());

  // Wait for the first HC and verify the host is healthy. This should warm the initial cluster.
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(1));
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());

  // Trigger a CDS update. This should cause a new cluster to require warming, blocked on the host
  // being health checked.
  cluster_.mutable_circuit_breakers()->add_thresholds()->mutable_max_connections()->set_value(100);
  cds_helper_.setCds({cluster_});
  test_server_->waitForGauge("cluster_manager.warming_clusters", Eq(1));
  EXPECT_EQ(1, test_server_->gauge("cluster_manager.warming_clusters")->value());

  // We need to do a bunch of work to get a hold of second hc connection.
  FakeHttpConnectionPtr fake_upstream_connection;
  auto result = fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection);
  RELEASE_ASSERT(result, result.message());

  FakeStreamPtr upstream_request;
  result = fake_upstream_connection->waitForNewStream(*dispatcher_, upstream_request);
  RELEASE_ASSERT(result, result.message());
  // Wait for the stream to be completely received.
  result = upstream_request->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Respond with a health check. This will cause the previous cluster to be destroyed inline as
  // part of processing the response.
  upstream_request->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);
  test_server_->waitForGauge("cluster_manager.warming_clusters", Eq(0));
  EXPECT_EQ(0, test_server_->gauge("cluster_manager.warming_clusters")->value());

  // Since the second connection is not managed by the integration test base we need to close it
  // ourselves.
  result = fake_upstream_connection->close();
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection->waitForDisconnect();
  RELEASE_ASSERT(result, result.message());
  fake_upstream_connection.reset();
}

TEST_P(EdsIntegrationTest, EndpointDisableActiveHCFlag) {
  initializeTest(true);
  EndpointSettingOptions options;

  // Total 1 endpoints with all active health check enabled.
  setEndpoints(options, false);
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());

  // Wait for the first HC and verify the host is healthy.
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(1));
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());

  // Disable Active Healthy Check for the host. EDS Unknown is considered as healthy
  options.disable_active_hc_endpoints = 1;
  setEndpoints(options, false);
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());

  // Set the host as unhealthy through EDS.
  setEndpoints(options, true);
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());

  // Set host as healthy through EDS.
  options.healthy_endpoints = 1;
  setEndpoints(options, false);
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());

  // Clear out the host and verify the host is gone.
  setEndpoints({/*total_endpoints=*/0});
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_total")->value());
}

// Verify that a host stabilized via active health checking which is first removed from EDS and
// then fails health checking is removed.
TEST_P(EdsIntegrationTest, RemoveAfterHcFail) {
  initializeTest(true);
  EndpointSettingOptions options;
  setEndpoints(options, false);
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());

  // Wait for the first HC and verify the host is healthy.
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(1));
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());

  // Clear out the host and verify the host is still healthy.
  options.total_endpoints = 0;
  setEndpoints(options);
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());

  // Fail HC and verify the host is gone.
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "503"}, {"connection", "close"}}, true);
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(0));
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_total")->value());
}

// Validates that updating a locality of an actively checked endpoint, reuses
// the previously determined health status.
TEST_P(EdsIntegrationTest, LocalityUpdateActiveHealthStatusReuse) {
  // setup with active-HC.
  initializeTest(true, [](envoy::config::cluster::v3::Cluster& cluster) {
    // Disable the healthy panic threshold, preventing using a non-healthy host.
    cluster.mutable_common_lb_config()->mutable_healthy_panic_threshold();
    cluster.mutable_health_checks(0)->mutable_interval()->CopyFrom(
        Protobuf::util::TimeUtil::MillisecondsToDuration(10000));
    cluster.mutable_health_checks(0)->mutable_no_traffic_interval()->CopyFrom(
        Protobuf::util::TimeUtil::MillisecondsToDuration(10000));
    cluster.set_ignore_health_on_host_removal(true);
  });
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;

  // Create an EDS message with a duplicated endpoint in 2 localities.
  TestUtility::loadFromYaml(R"EOF(
    cluster_name: "cluster_0"
    endpoints:
    - lb_endpoints:
      - endpoint:
      priority: 0
      locality:
        sub_zone: xx
)EOF",
                            cluster_load_assignment);
  auto* endpoint_A = cluster_load_assignment.mutable_endpoints(0)->mutable_lb_endpoints(0);
  setUpstreamAddress(0, *endpoint_A);

  // Send the first EDS response.
  sendPlainEds(cluster_load_assignment);

  // Wait for the first HC to arrive to the upstream.
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  test_server_->waitForCounter("cluster.cluster_0.health_check.attempt", Eq(1));
  test_server_->waitForCounter("cluster.cluster_0.health_check.success", Ge(1));
  cleanupUpstreamAndDownstream();

  // After the first hc there should be no upstream healthy host, and any
  // downstream request will fail, until the update-merge-window ends.
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_none_healthy")->value());
  BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
      lookupPort("http"), "GET", "/cluster_0", "", downstream_protocol_, version_, "foo.com");
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().getStatusValue());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.upstream_cx_none_healthy")->value());
  cleanupUpstreamAndDownstream();
  response.reset();

  // Wait for scheduled updates (update-merge-window).
  test_server_->waitForCounter("cluster_manager.cluster_updated_via_merge", Eq(1));

  // Now the upstream should be healthy.
  // There should only be 1 endpoint, and it should be healthy (according to EDS).
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.health_check.failure")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.membership_change")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());

  // Now a downstream request can be passed to the upstream.
  registerTestServerPorts({"http"});
  testRouterHeaderOnlyRequestAndResponse();
  cleanupUpstreamAndDownstream();

  // 2nd change: Connection is open, send an EDS response changing the order of the
  // priorities in the message, but doesn't impact localities. This should have no
  // impact on the host's health status, and cluster availability.
  cluster_load_assignment.mutable_endpoints(0)->set_priority(1);
  sendPlainEds(cluster_load_assignment, true);

  // No locality update, so the previous pool can be used, and a request will be
  // served.
  testRouterHeaderOnlyRequestAndResponse();
  cleanupUpstreamAndDownstream();

  // There should be 3 membership changes (+2 compared to the previous, as the
  // memberships of priority 0 and 1 have changed).
  test_server_->waitForCounter("cluster.cluster_0.membership_change", Eq(3));
  // There should still be be 1 endpoint, and it should stay healthy.
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());

  // 3rd change: Connection is open, send an EDS response changing the localities in the
  // message. This will cause recreation of the LB, resending the HC to the "new"
  // endpoint. This will impact cluster availability.
  cluster_load_assignment.mutable_endpoints(0)->mutable_locality()->set_sub_zone("xx2");
  sendPlainEds(cluster_load_assignment, true);

  // Wait for first HC for the tcp proxy after EDS update with localities.
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  cleanupUpstreamAndDownstream();

  // Although the host's locality was updated, it will use the previously
  // detected active health-status, so the upstream should be healthy, and a
  // request will be served.
  testRouterHeaderOnlyRequestAndResponse();
  cleanupUpstreamAndDownstream();
  // There should be 3 membership changes (+1 compared to the previous, as the
  // membership of the first locality has changed).
  test_server_->waitForCounter("cluster.cluster_0.membership_change", Eq(4));
  // There should still be be 1 endpoint, and it should stay healthy.
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
}

// Verifies that cluster warming proceeds even if a host is deleted before health checks complete.
// This is a regression test for https://github.com/envoyproxy/envoy/issues/17836.
TEST_P(EdsIntegrationTest, FinishWarmingIgnoreHealthCheck) {
  codec_client_type_ = envoy::type::v3::HTTP2;
  initializeTest(true, [](envoy::config::cluster::v3::Cluster& cluster) {
    cluster.set_ignore_health_on_host_removal(true);
  });
  EndpointSettingOptions options;
  setEndpoints(options, false);
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster_manager.warming_clusters")->value());

  // Trigger a CDS update. This should cause a new cluster to require warming, blocked on the host
  // being health checked.
  cluster_.mutable_circuit_breakers()->add_thresholds()->mutable_max_connections()->set_value(100);
  cds_helper_.setCds({cluster_});
  test_server_->waitForGauge("cluster_manager.warming_clusters", Eq(1));

  // Clear out the host before the health check finishes (regardless of success/error/timeout) and
  // ensure that warming_clusters goes to 0 to avoid a permanent warming state.
  options.total_endpoints = 0;
  setEndpoints(options, true, false);
  test_server_->waitForGauge("cluster_manager.warming_clusters", Eq(0));
}

// Verifies that endpoints are ignored until health checked when configured to.
TEST_P(EdsIntegrationTest, EndpointWarmingSuccessfulHc) {
  cluster_.mutable_common_lb_config()->set_ignore_new_hosts_until_first_hc(true);

  // Endpoints are initially excluded.
  initializeTest(true);
  setEndpoints(EndpointSettingOptions(), false);

  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_excluded")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());

  // Wait for the first HC and verify the host is healthy and that it is no longer being excluded.
  // The other endpoint should still be excluded.
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(0));
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
}

// Verifies that endpoints are ignored until health checked when configured to when the first
// health check fails.
TEST_P(EdsIntegrationTest, EndpointWarmingFailedHc) {
  cluster_.mutable_common_lb_config()->set_ignore_new_hosts_until_first_hc(true);

  // Endpoints are initially excluded.
  initializeTest(true);
  setEndpoints(EndpointSettingOptions(), false);

  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_excluded")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());

  // Wait for the first HC and verify the host is healthy and that it is no longer being excluded.
  // The other endpoint should still be excluded.
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(0));
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
}

// Validate that health status updates are consumed from EDS.
TEST_P(EdsIntegrationTest, HealthUpdate) {
  initializeTest(false);
  EndpointSettingOptions options;
  // Initial state, no cluster members.
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.membership_change")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  // 2/2 healthy endpoints.
  options.total_endpoints = 2;
  options.healthy_endpoints = 2;
  setEndpoints(options);
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.membership_change")->value());
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  // Drop to 0/2 healthy endpoints.
  options.healthy_endpoints = 0;
  setEndpoints(options);
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.membership_change")->value());
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  // Increase to 1/2 healthy endpoints.
  options.healthy_endpoints = 1;
  setEndpoints(options);
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.membership_change")->value());
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  // Add host and modify health to 2/3 healthy endpoints.
  options.total_endpoints = 3;
  options.healthy_endpoints = 2;
  setEndpoints(options);
  EXPECT_EQ(2, test_server_->counter("cluster.cluster_0.membership_change")->value());
  EXPECT_EQ(3, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  // Modify health to 2/3 healthy and 1/3 degraded.
  options.degraded_endpoints = 1;
  setEndpoints(options);
  EXPECT_EQ(2, test_server_->counter("cluster.cluster_0.membership_change")->value());
  EXPECT_EQ(3, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_degraded")->value());
}

// Validate that overprovisioning_factor update are picked up by Envoy.
TEST_P(EdsIntegrationTest, OverprovisioningFactorUpdate) {
  initializeTest(false);
  // Default overprovisioning factor.
  EndpointSettingOptions options;
  options.total_endpoints = 4;
  options.healthy_endpoints = 4;
  setEndpoints(options);
  auto get_and_compare = [this](const uint32_t expected_factor) {
    const auto& cluster_map = test_server_->server().clusterManager().clusters();
    EXPECT_THAT(cluster_map.active_clusters_, UnorderedElementsAre(Key("cluster_0")));
    const auto& cluster_ref = cluster_map.active_clusters_.find("cluster_0")->second;
    const auto& hostset_per_priority = cluster_ref.get().prioritySet().hostSetsPerPriority();
    EXPECT_EQ(1, hostset_per_priority.size());
    const Envoy::Upstream::HostSetPtr& host_set = hostset_per_priority[0];
    EXPECT_EQ(expected_factor, host_set->overprovisioningFactor());
  };
  get_and_compare(Envoy::Upstream::kDefaultOverProvisioningFactor);

  // Use new overprovisioning factor 200.
  options.overprovisioning_factor = 200;
  setEndpoints(options);
  get_and_compare(200);
}

// Validate that weighted_priority_health update are picked up by Envoy.
TEST_P(EdsIntegrationTest, WeightedPriorityHealthUpdate) {
  initializeTest(false);
  // Default overprovisioning factor.
  EndpointSettingOptions options;
  options.total_endpoints = 4;
  options.healthy_endpoints = 4;
  setEndpoints(options);
  auto get_and_compare = [this](bool expected) {
    const auto& cluster_map = test_server_->server().clusterManager().clusters();
    EXPECT_THAT(cluster_map.active_clusters_, UnorderedElementsAre(Key("cluster_0")));
    const auto& cluster_ref = cluster_map.active_clusters_.find("cluster_0")->second;
    const auto& hostset_per_priority = cluster_ref.get().prioritySet().hostSetsPerPriority();
    EXPECT_EQ(1, hostset_per_priority.size());
    const Envoy::Upstream::HostSetPtr& host_set = hostset_per_priority[0];
    EXPECT_EQ(expected, host_set->weightedPriorityHealth());
  };
  get_and_compare(false);

  options.weighted_priority_health = true;
  setEndpoints(options);
  get_and_compare(true);
}

// Verifies that EDS update only triggers member update callbacks once per update.
TEST_P(EdsIntegrationTest, BatchMemberUpdateCb) {
  initializeTest(false);

  uint32_t member_update_count{};

  auto& priority_set = test_server_->server()
                           .clusterManager()
                           .clusters()
                           .active_clusters_.find("cluster_0")
                           ->second.get()
                           .prioritySet();

  // Keep track of how many times we're seeing a member update callback.
  auto member_update_cb = priority_set.addMemberUpdateCb([&](const auto& hosts_added, const auto&) {
    // We should see both hosts present in the member update callback.
    EXPECT_EQ(2, hosts_added.size());
    member_update_count++;
    return absl::OkStatus();
  });

  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("cluster_0");

  {
    auto* locality_lb_endpoints = cluster_load_assignment.add_endpoints();

    auto* endpoint = locality_lb_endpoints->add_lb_endpoints();
    setUpstreamAddress(0, *endpoint);
  }

  auto* locality_lb_endpoints = cluster_load_assignment.add_endpoints();
  locality_lb_endpoints->set_priority(1);

  auto* endpoint = locality_lb_endpoints->add_lb_endpoints();
  setUpstreamAddress(1, *endpoint);

  eds_helper_.setEdsAndWait({cluster_load_assignment}, *test_server_);

  EXPECT_EQ(1, member_update_count);
}

TEST_P(EdsIntegrationTest, StatsReadyFilter) {
  config_helper_.prependFilter(R"EOF(
    name: eds-ready-filter
    typed_config:
      "@type": type.googleapis.com/test.integration.filters.EdsReadyFilterConfig
  )EOF");
  initializeTest(false);

  // Initial state: no healthy endpoints
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
      lookupPort("http"), "GET", "/cluster1", "", downstream_protocol_, version_, "foo.com");
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("500", response->headers().getStatusValue());
  EXPECT_EQ("EDS not ready", response->body());

  cleanupUpstreamAndDownstream();

  // 2/2 healthy endpoints.
  setEndpoints({/*total_endpoint*/ 2, /*healthy_endpoints*/ 2});
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  response = IntegrationUtil::makeSingleRequest(lookupPort("http"), "GET", "/cluster1", "",
                                                downstream_protocol_, version_, "foo.com");
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("EDS is ready", response->body());

  cleanupUpstreamAndDownstream();
}

// Test that a deferred EDS cluster can get created inline for a request.
TEST_P(EdsIntegrationTest, DataplaneTrafficForDeferredCluster) {
  if (!deferred_cluster_creation_) {
    GTEST_SKIP() << "Test depends on deferred cluster creation. Skipping.";
  }
  autonomous_upstream_ = true;

  initializeTest(false);
  EndpointSettingOptions options;
  options.total_endpoints = 4;
  options.healthy_endpoints = 4;
  setEndpoints(options);

  options.total_endpoints = 2;
  options.healthy_endpoints = 2;
  setEndpoints(options);

  // Check deferred.
  test_server_->waitForGauge("thread_local_cluster_manager.worker_0.clusters_inflated", Eq(0));

  BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
      lookupPort("http"), "GET", "/cluster_0", "", downstream_protocol_, version_, "foo.com");
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  cleanupUpstreamAndDownstream();
  test_server_->waitForGauge("thread_local_cluster_manager.worker_0.clusters_inflated", Eq(1));

  const auto& active_cluster_map =
      test_server_->server().clusterManager().clusters().active_clusters_;
  {
    const size_t expected_active_cluster = 1;
    const size_t expected_hosts = 2, healthy_hosts = 2, degraded_hosts = 0;
    validateClusters(active_cluster_map, "cluster_0", expected_active_cluster, expected_hosts,
                     healthy_hosts, degraded_hosts);
  }
}

// Test that a deferred EDS cluster that was created inline can get EDS updates
// and receive traffic after the update.
TEST_P(EdsIntegrationTest, DataplaneTrafficAfterEdsUpdateOfInitializedCluster) {
  if (!deferred_cluster_creation_) {
    GTEST_SKIP() << "Test depends on deferred cluster creation. Skipping.";
  }
  autonomous_upstream_ = true;

  initializeTest(false, [](envoy::config::cluster::v3::Cluster& cluster) {
    // Make the cluster a maglev cluster which relies on the load balancer
    // factory that is created when the cluster is first added.
    cluster.set_lb_policy(::envoy::config::cluster::v3::Cluster::MAGLEV);
  });
  EndpointSettingOptions options;
  options.total_endpoints = 1;
  options.healthy_endpoints = 1;
  setEndpoints(options);

  test_server_->waitForGauge("thread_local_cluster_manager.worker_0.clusters_inflated", Eq(0));
  BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
      lookupPort("http"), "GET", "/cluster_0", "", downstream_protocol_, version_, "foo.com");
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  cleanupUpstreamAndDownstream();
  test_server_->waitForGauge("thread_local_cluster_manager.worker_0.clusters_inflated", Eq(1));
  const auto& active_cluster_map =
      test_server_->server().clusterManager().clusters().active_clusters_;
  {
    const size_t expected_active_cluster = 1;
    const size_t expected_hosts = 1, healthy_hosts = 1, degraded_hosts = 0;
    validateClusters(active_cluster_map, "cluster_0", expected_active_cluster, expected_hosts,
                     healthy_hosts, degraded_hosts);
  }

  options.total_endpoints = 2;
  options.healthy_endpoints = 1;
  options.degraded_endpoints = 1;
  setEndpoints(options);

  response = IntegrationUtil::makeSingleRequest(lookupPort("http"), "GET", "/cluster_0", "",
                                                downstream_protocol_, version_, "foo.com");
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  cleanupUpstreamAndDownstream();
  {
    const size_t expected_active_cluster = 1;
    const size_t expected_hosts = 2, healthy_hosts = 1, degraded_hosts = 1;
    validateClusters(active_cluster_map, "cluster_0", expected_active_cluster, expected_hosts,
                     healthy_hosts, degraded_hosts);
  }
}

// Test EDS cluster DROP_OVERLOAD configuration.
TEST_P(EdsIntegrationTest, DropOverloadTestForEdsClusterNoDrop) { dropOverloadTest(0, "200"); }

TEST_P(EdsIntegrationTest, DropOverloadTestForEdsClusterAllDrop) { dropOverloadTest(100, "503"); }

TEST_P(EdsIntegrationTest, LoadBalancerRejectsEndpoints) {
  autonomous_upstream_ = true;
  initializeTest(false /* http_active_hc */, [](envoy::config::cluster::v3::Cluster& cluster) {
    // Maglev (and all load balancers that inherit `ThreadAwareLoadBalancerBase`) has a
    // constraint that the total endpoint weights must not exceed uint32_max. Use this to generate
    // errors instead of writing a test load balancing extension.
    cluster.set_lb_policy(::envoy::config::cluster::v3::Cluster::MAGLEV);
  });
  EndpointSettingOptions options;
  options.total_endpoints = 4;
  options.healthy_endpoints = 4;
  options.load_balancing_weight = UINT32_MAX - 1;
  setEndpoints(options, true, false);
  test_server_->waitForCounter("cluster.cluster_0.update_rejected", Ge(1));
}

TEST_P(EdsIntegrationTest, LoadBalancerRejectsEndpointsWithHealthcheck) {
  cluster_.mutable_common_lb_config()->set_ignore_new_hosts_until_first_hc(true);
  autonomous_upstream_ = true;
  initializeTest(true /* http_active_hc */, [](envoy::config::cluster::v3::Cluster& cluster) {
    // Disable the healthy panic threshold, which causes the initial update from the EDS update
    // to not include any of the hosts so that there isn't an error detected for the weights
    // until after a health check passes.
    cluster.mutable_common_lb_config()->mutable_healthy_panic_threshold();

    // Maglev (and all load balancers that inherit `ThreadAwareLoadBalancerBase`) has a
    // constraint that the total endpoint weights must not exceed uint32_max. Use this to generate
    // errors instead of writing a test load balancing extension.
    cluster.set_lb_policy(::envoy::config::cluster::v3::Cluster::MAGLEV);
  });

  EndpointSettingOptions options;
  options.total_endpoints = 4;
  options.healthy_endpoints = 4;
  options.load_balancing_weight = UINT32_MAX - 1;
  setEndpoints(options, true, false);
  test_server_->waitForCounter("cluster.cluster_0.update_rejected", Ge(1));
}

// Verify RING_HASH with locality_weighted_lb_config and graceful_host_removal across two
// localities in a single priority when removing and adding localities/endpoints.
TEST_P(EdsIntegrationTest, GracefulHostRemovalRingHashLocalityWeighted) {
  initializeRingHashLocalityWeightedTest(/*upstream_count=*/6);

  // Step 1: Initial single-priority configuration with locality A (upstream 0) and B (upstream 1).
  envoy::config::endpoint::v3::ClusterLoadAssignment cla;
  cla.set_cluster_name("cluster_0");
  addLocalityEndpoints(cla, "loc_a", 50, {0});
  addLocalityEndpoints(cla, "loc_b", 50, {1});
  sendPlainEds(cla);
  waitForHealthCheck(0);
  waitForHealthCheck(1);
  passHealthCheck(0);
  passHealthCheck(1);
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(2));
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(0));
  waitForLbUpdateOnWorkerThread();

  absl::flat_hash_set<uint32_t> hit_upstreams;
  for (int i = 0; i < 24; ++i) {
    hit_upstreams.insert(sendHashedRequest(absl::StrCat("step1-", i), {0, 1}));
  }
  EXPECT_THAT(hit_upstreams, UnorderedElementsAre(0, 1));

  // Step 2: Remove locality A completely from EDS and replace locality B's endpoint 1 with two
  // warming endpoints (2, 3) in locality B. Both 0 (in removed loc_a) and 1 (in loc_b) are
  // retained with preserved locality weights so RING_HASH continues routing to both localities.
  cla.clear_endpoints();
  addLocalityEndpoints(cla, "loc_b", 50, {2, 3});
  sendPlainEds(cla);
  waitForHealthCheck(2);
  waitForHealthCheck(3);
  EXPECT_EQ(4, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_excluded")->value());
  waitForLbUpdateOnWorkerThread();

  hit_upstreams.clear();
  for (int i = 0; i < 24; ++i) {
    hit_upstreams.insert(sendHashedRequest(absl::StrCat("step2-", i), {0, 1}));
  }
  EXPECT_THAT(hit_upstreams, UnorderedElementsAre(0, 1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.lb_healthy_panic")->value());

  // Step 3: Endpoint 2 in loc_b passes HC (1/2 = 50% >= 50%), dropping retained 0 and 1 and
  // pruning loc_a. Traffic now routes exclusively to 2 while 3 is still warming.
  passHealthCheck(2);
  test_server_->waitForGauge("cluster.cluster_0.membership_total", Eq(2));
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(1));
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(1));
  waitForLbUpdateOnWorkerThread();

  hit_upstreams.clear();
  for (int i = 0; i < 8; ++i) {
    hit_upstreams.insert(sendHashedRequest(absl::StrCat("step3-", i), {2}));
  }
  EXPECT_THAT(hit_upstreams, UnorderedElementsAre(2));

  // Step 4: Endpoint 3 passes HC, then remove loc_b and add loc_a (weight 80) with warming
  // endpoints 4 and 5. Retained endpoints 2 and 3 in loc_b keep serving while loc_a warms up.
  passHealthCheck(3);
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(2));
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(0));

  cla.clear_endpoints();
  addLocalityEndpoints(cla, "loc_a", 80, {4, 5});
  sendPlainEds(cla);
  waitForHealthCheck(4);
  waitForHealthCheck(5);
  EXPECT_EQ(4, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_excluded")->value());
  waitForLbUpdateOnWorkerThread();

  hit_upstreams.clear();
  for (int i = 0; i < 24; ++i) {
    hit_upstreams.insert(sendHashedRequest(absl::StrCat("step4-", i), {2, 3}));
  }
  EXPECT_THAT(hit_upstreams, UnorderedElementsAre(2, 3));

  // Endpoint 4 in loc_a passes HC (1/2 = 50%): retained 2 and 3 are dropped and loc_b is pruned.
  passHealthCheck(4);
  test_server_->waitForGauge("cluster.cluster_0.membership_total", Eq(2));
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(1));
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(1));
  waitForLbUpdateOnWorkerThread();
  EXPECT_EQ(4U, sendHashedRequest("step4-done", {4}));

  passHealthCheck(5);
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(2));
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(0));
  waitForLbUpdateOnWorkerThread();
  hit_upstreams.clear();
  for (int i = 0; i < 24; ++i) {
    hit_upstreams.insert(sendHashedRequest(absl::StrCat("step5-", i), {4, 5}));
  }
  EXPECT_THAT(hit_upstreams, UnorderedElementsAre(4, 5));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.lb_healthy_panic")->value());

  cleanupRingHashConnections();
}

// Verify RING_HASH with locality_weighted_lb_config and graceful_host_removal when partially
// replacing endpoints across two localities in a single priority (keeping one locality healthy
// while replacing the other, then vice versa).
TEST_P(EdsIntegrationTest, GracefulHostRemovalRingHashLocalityWeightedPartialReplacement) {
  initializeRingHashLocalityWeightedTest(/*upstream_count=*/7);

  // Start with upstream 0 in loc_a (weight 60) and upstreams 1, 2 in loc_b (weight 40).
  envoy::config::endpoint::v3::ClusterLoadAssignment cla;
  cla.set_cluster_name("cluster_0");
  addLocalityEndpoints(cla, "loc_a", 60, {0});
  addLocalityEndpoints(cla, "loc_b", 40, {1, 2});
  sendPlainEds(cla);
  for (uint32_t idx : {0U, 1U, 2U}) {
    waitForHealthCheck(idx);
    passHealthCheck(idx);
  }
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(3));
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(0));
  waitForLbUpdateOnWorkerThread();

  // Keep 0 in loc_a, replace 1 and 2 in loc_b with warming 3 and 4 (1/3 = 33% < 50%).
  // Both 1 and 2 in loc_b are retained alongside kept 0 in loc_a.
  cla.clear_endpoints();
  addLocalityEndpoints(cla, "loc_a", 60, {0});
  addLocalityEndpoints(cla, "loc_b", 40, {3, 4});
  sendPlainEds(cla);
  waitForHealthCheck(3);
  waitForHealthCheck(4);
  EXPECT_EQ(5, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(3, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_excluded")->value());
  waitForLbUpdateOnWorkerThread();

  absl::flat_hash_set<uint32_t> hit_upstreams;
  for (int i = 0; i < 40; ++i) {
    hit_upstreams.insert(sendHashedRequest(absl::StrCat("partial1-", i), {0, 1, 2}));
  }
  EXPECT_THAT(hit_upstreams, UnorderedElementsAre(0, 1, 2));

  // 3 in loc_b passes HC (2/3 >= 50%), dropping retained 1 and 2 while 4 warms up.
  passHealthCheck(3);
  test_server_->waitForGauge("cluster.cluster_0.membership_total", Eq(3));
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(2));
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(1));

  // Wait for 4 to pass HC, then keep 3 in loc_b (remove 4) and replace 0 in loc_a with warming 5
  // and 6 (1/3 = 33% < 50%): 0 in loc_a and 4 in loc_b are retained alongside kept 3 in loc_b.
  passHealthCheck(4);
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(3));
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(0));

  cla.clear_endpoints();
  addLocalityEndpoints(cla, "loc_a", 60, {5, 6});
  addLocalityEndpoints(cla, "loc_b", 40, {3});
  sendPlainEds(cla);
  waitForHealthCheck(5);
  waitForHealthCheck(6);
  EXPECT_EQ(5, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(3, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_excluded")->value());
  waitForLbUpdateOnWorkerThread();

  hit_upstreams.clear();
  for (int i = 0; i < 40; ++i) {
    hit_upstreams.insert(sendHashedRequest(absl::StrCat("partial2-", i), {0, 3, 4}));
  }
  EXPECT_THAT(hit_upstreams, UnorderedElementsAre(0, 3, 4));

  // 5 in loc_a passes HC (2/3 >= 50%), dropping retained 0 and 4.
  passHealthCheck(5);
  test_server_->waitForGauge("cluster.cluster_0.membership_total", Eq(3));
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(2));
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(1));
  passHealthCheck(6);
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(3));
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(0));
  waitForLbUpdateOnWorkerThread();

  hit_upstreams.clear();
  for (int i = 0; i < 40; ++i) {
    hit_upstreams.insert(sendHashedRequest(absl::StrCat("partial3-", i), {3, 5, 6}));
  }
  EXPECT_THAT(hit_upstreams, UnorderedElementsAre(3, 5, 6));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.lb_healthy_panic")->value());

  cleanupRingHashConnections();
}

// Verify RING_HASH with locality_weighted_lb_config and graceful_host_removal when rotating
// between two individually valid high-weight localities whose combined weight exceeds UINT32_MAX.
TEST_P(EdsIntegrationTest, GracefulHostRemovalRingHashHighLocalityWeights) {
  initializeRingHashLocalityWeightedTest(/*upstream_count=*/2);

  // Start with upstream 0 in loc_a with weight 3,000,000,000.
  envoy::config::endpoint::v3::ClusterLoadAssignment cla;
  cla.set_cluster_name("cluster_0");
  addLocalityEndpoints(cla, "loc_a", 3000000000U, {0});
  sendPlainEds(cla);
  waitForHealthCheck(0);
  passHealthCheck(0);
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(1));
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(0));
  waitForLbUpdateOnWorkerThread();

  // Replace loc_a with loc_b (weight 3,000,000,000, warming upstream 1). The combined weight (6e9)
  // exceeds UINT32_MAX and must be scaled down so RING_HASH builds cleanly without an ENVOY_BUG.
  cla.clear_endpoints();
  addLocalityEndpoints(cla, "loc_b", 3000000000U, {1});
  sendPlainEds(cla);
  waitForHealthCheck(1);
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_healthy")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_0.membership_excluded")->value());
  waitForLbUpdateOnWorkerThread();

  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(0U, sendHashedRequest(absl::StrCat("highweight-warm-", i), {0}));
  }

  // Upstream 1 passes HC, dropping retained upstream 0 and pruning loc_a.
  passHealthCheck(1);
  test_server_->waitForGauge("cluster.cluster_0.membership_total", Eq(1));
  test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(1));
  test_server_->waitForGauge("cluster.cluster_0.membership_excluded", Eq(0));
  waitForLbUpdateOnWorkerThread();

  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(1U, sendHashedRequest(absl::StrCat("highweight-done-", i), {1}));
  }
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.lb_healthy_panic")->value());

  cleanupRingHashConnections();
}

} // namespace
} // namespace Envoy

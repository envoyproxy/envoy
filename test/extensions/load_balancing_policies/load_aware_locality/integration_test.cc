#include <chrono>
#include <cstdint>
#include <numeric>
#include <vector>

#include "source/common/common/base64.h"
#include "source/common/grpc/common.h"
#include "source/common/protobuf/protobuf.h"

#include "test/integration/http_integration.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"
#include "xds/data/orca/v3/orca_load_report.pb.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace LoadAwareLocality {
namespace {

// Simulated time: the weight-update timer is driven by advanceWeightTick() rather than by sleeping
// through each weight_update_period, and the utilization timestamps the tick compares against
// advance by the same amount.
class LoadAwareLocalityIntegrationTest : public Event::TestUsingSimulatedTime,
                                         public testing::TestWithParam<Network::Address::IpVersion>,
                                         public HttpIntegrationTest {
public:
  LoadAwareLocalityIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {
    use_bootstrap_node_metadata_ = true;
  }

  void TearDown() override {
    for (auto& connection : upstream_connections_) {
      if (connection != nullptr) {
        AssertionResult result = connection->close();
        RELEASE_ASSERT(result, result.message());
        result = connection->waitForDisconnect();
        RELEASE_ASSERT(result, result.message());
      }
    }
    upstream_connections_.clear();
    HttpIntegrationTest::cleanupUpstreamAndDownstream();
  }

  void initializeConfig(double variance_threshold = 0.1, double remote_probe_fraction = 0.1,
                        int weight_update_period_seconds = 10,
                        int smoothing_time_constant_seconds = 1,
                        std::vector<std::string> remote_zones = {"zone-b"},
                        uint32_t endpoints_per_zone = 2) {
    endpoints_per_zone_ = endpoints_per_zone;
    num_upstreams_ = endpoints_per_zone_ * static_cast<uint32_t>(1 + remote_zones.size());
    setUpstreamCount(num_upstreams_);
    upstream_connections_.resize(num_upstreams_);

    const auto ip_version = GetParam();
    config_helper_.addConfigModifier(
        [ip_version, variance_threshold, remote_probe_fraction, weight_update_period_seconds,
         smoothing_time_constant_seconds, remote_zones,
         endpoints_per_zone](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          auto* node = bootstrap.mutable_node();
          node->set_id("node_name");
          node->set_cluster("cluster_name");
          auto* locality = node->mutable_locality();
          locality->set_region("test-region");
          locality->set_zone("zone-a");

          auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters()->Mutable(0);
          ASSERT(cluster->name() == "cluster_0");
          cluster->mutable_load_assignment()->clear_endpoints();
          cluster->mutable_load_assignment()->set_cluster_name("cluster_0");

          const std::string local_address = Network::Test::getLoopbackAddressString(ip_version);
          std::vector<std::string> all_zones = {"zone-a"};
          all_zones.insert(all_zones.end(), remote_zones.begin(), remote_zones.end());
          for (const auto& zone : all_zones) {
            auto* locality_pb = cluster->mutable_load_assignment()->add_endpoints();
            locality_pb->mutable_locality()->set_region("test-region");
            locality_pb->mutable_locality()->set_zone(zone);
            for (uint32_t i = 0; i < endpoints_per_zone; ++i) {
              auto* addr = locality_pb->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
              addr->set_address(local_address);
              addr->set_port_value(0);
            }
          }

          const std::string policy_yaml =
              fmt::format(R"EOF(
              policies:
              - typed_extension_config:
                  name: envoy.load_balancing_policies.load_aware_locality
                  typed_config:
                    "@type": type.googleapis.com/envoy.extensions.load_balancing_policies.load_aware_locality.v3.LoadAwareLocality
                    endpoint_picking_policy:
                      policies:
                      - typed_extension_config:
                          name: envoy.load_balancing_policies.round_robin
                          typed_config:
                            "@type": type.googleapis.com/envoy.extensions.load_balancing_policies.round_robin.v3.RoundRobin
                    weight_update_period:
                      seconds: {}
                    utilization_variance_threshold:
                      value: {}
                    remote_probe_fraction:
                      value: {}
                    smoothing_time_constant:
                      seconds: {}
              )EOF",
                          weight_update_period_seconds, variance_threshold, remote_probe_fraction,
                          smoothing_time_constant_seconds);
          TestUtility::loadFromYaml(policy_yaml, *cluster->mutable_load_balancing_policy());
        });

    HttpIntegrationTest::initialize();
  }

  Http::TestResponseHeaderMapImpl
  responseHeadersWithOrcaUtilization(double application_utilization) {
    xds::data::orca::v3::OrcaLoadReport report;
    report.set_application_utilization(application_utilization);
    const std::string proto_string = TestUtility::getProtobufBinaryStringFromMessage(report);
    Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    response_headers.addCopy("endpoint-load-metrics-bin",
                             Envoy::Base64::encode(proto_string.c_str(), proto_string.length()));
    return response_headers;
  }

  // Waits for the next request to arrive on any upstream and returns that upstream's index.
  // Connections are kept open on both sides across requests: the tests measure the balancer's
  // host selection over hundreds of requests, so each one reuses the downstream connection and
  // Envoy's upstream connection pools instead of paying for a connect/close pair per request.
  uint64_t waitForNextRequestOnAnyUpstream() {
    Event::TestTimeSystem::RealTimeBound bound(TestUtility::DefaultTimeout);
    while (bound.withinBound()) {
      for (uint64_t i = 0; i < num_upstreams_; ++i) {
        if (upstream_connections_[i] == nullptr &&
            !fake_upstreams_[i]->waitForHttpConnection(*dispatcher_, upstream_connections_[i],
                                                       std::chrono::milliseconds(5))) {
          continue;
        }
        if (upstream_connections_[i]->waitForNewStream(*dispatcher_, upstream_request_,
                                                       std::chrono::milliseconds(5))) {
          const AssertionResult result = upstream_request_->waitForEndStream(*dispatcher_);
          RELEASE_ASSERT(result, result.message());
          return i;
        }
      }
    }
    RELEASE_ASSERT(false, "Timed out waiting for an upstream request.");
    return 0;
  }

  uint64_t sendRequestWithOrcaResponse(const std::vector<double>& utilizations) {
    if (codec_client_ == nullptr) {
      codec_client_ = makeHttpConnection(lookupPort("http"));
    }
    Http::TestRequestHeaderMapImpl request_headers{
        {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "example.com"}};
    auto response = codec_client_->makeRequestWithBody(request_headers, 0);

    const uint64_t upstream_index = waitForNextRequestOnAnyUpstream();
    upstream_request_->encodeHeaders(
        responseHeadersWithOrcaUtilization(utilizations[upstream_index]), true);
    RELEASE_ASSERT(response->waitForEndStream(), "Expected response");
    return upstream_index;
  }

  std::vector<uint64_t> sendRequestsAndTrack(uint64_t count,
                                             const std::vector<double>& utilizations) {
    std::vector<uint64_t> usage(num_upstreams_, 0);
    for (uint64_t i = 0; i < count; ++i) {
      usage[sendRequestWithOrcaResponse(utilizations)]++;
    }
    return usage;
  }

  void advanceWeightTick(const std::string& counter_name = "") {
    // Capture before advancing: initialize() already ran a no-data tick, so an absolute
    // threshold would be satisfied one tick early and provide no ordering.
    uint64_t before = 0;
    std::string counter;
    if (!counter_name.empty()) {
      counter = fmt::format("cluster.cluster_0.load_aware_locality.{}", counter_name);
      const auto c = test_server_->counter(counter);
      before = c != nullptr ? c->value() : 0;
    }
    timeSystem().advanceTimeWait(std::chrono::seconds(11));
    if (!counter.empty()) {
      test_server_->waitForCounter(counter, testing::Ge(before + 1));
    }
  }

  // Sends requests until every upstream has served one, so every host has reported utilization
  // and the next tick's weight-computation branch is deterministic instead of sampling-dependent.
  void seedAllUpstreams(const std::vector<double>& utilizations) {
    std::vector<bool> seen(num_upstreams_, false);
    uint32_t covered = 0;
    for (int i = 0; i < 500 && covered < num_upstreams_; ++i) {
      const uint64_t idx = sendRequestWithOrcaResponse(utilizations);
      if (!seen[idx]) {
        seen[idx] = true;
        ++covered;
      }
    }
    ASSERT_EQ(num_upstreams_, covered);
  }

  void seedWithTwoCycles(const std::vector<double>& utilizations,
                         const std::string& counter_name = "") {
    seedAllUpstreams(utilizations);
    advanceWeightTick(counter_name);
    sendRequestsAndTrack(30, utilizations);
    advanceWeightTick(counter_name);
  }

  uint64_t zoneTraffic(const std::vector<uint64_t>& usage, size_t zone_index) const {
    const size_t start = zone_index * endpoints_per_zone_;
    return std::accumulate(usage.begin() + start, usage.begin() + start + endpoints_per_zone_, 0u);
  }

  uint64_t localTraffic(const std::vector<uint64_t>& usage) const { return zoneTraffic(usage, 0); }

  static std::string localityGaugeName(const std::string& zone, const std::string& name) {
    return absl::StrCat("cluster.cluster_0.load_aware_locality.priority.0.locality.test-region/",
                        zone, "/.", name);
  }

  uint64_t localityGauge(const std::string& zone, const std::string& name) {
    auto gauge = test_server_->gauge(localityGaugeName(zone, name));
    EXPECT_NE(nullptr, gauge) << localityGaugeName(zone, name);
    return gauge != nullptr ? gauge->value() : 0;
  }

  uint64_t remoteTraffic(const std::vector<uint64_t>& usage) const {
    uint64_t total = 0;
    for (size_t zone = 1; zone < num_upstreams_ / endpoints_per_zone_; ++zone) {
      total += zoneTraffic(usage, zone);
    }
    return total;
  }

protected:
  uint32_t num_upstreams_{4};
  uint32_t endpoints_per_zone_{2};
  std::vector<FakeHttpConnectionPtr> upstream_connections_;
};

INSTANTIATE_TEST_SUITE_P(IpVersions, LoadAwareLocalityIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(LoadAwareLocalityIntegrationTest, StrictLocalWithRoundRobinWithinLocality) {
  initializeConfig(/*variance_threshold=*/0.1, /*remote_probe_fraction=*/0.0,
                   /*weight_update_period_seconds=*/10);

  const std::vector<double> utilizations = {0.05, 0.05, 0.05, 0.05};
  sendRequestsAndTrack(30, utilizations);
  advanceWeightTick("local_preferred_total");

  const auto usage = sendRequestsAndTrack(100, utilizations);

  EXPECT_EQ(100u, localTraffic(usage));
  EXPECT_EQ(0u, remoteTraffic(usage));
  EXPECT_GE(usage[0], 30u);
  EXPECT_LE(usage[0], 70u);
  EXPECT_GE(usage[1], 30u);
  EXPECT_LE(usage[1], 70u);
}

TEST_P(LoadAwareLocalityIntegrationTest, ProbeFloorKeepsRemoteSampledInAllLocalMode) {
  // Balanced utilization keeps the variance snap in all-local mode; the probe floor must still
  // route ~10% of traffic to the remote locality end-to-end so its ORCA data stays fresh.
  initializeConfig(/*variance_threshold=*/0.1, /*remote_probe_fraction=*/0.1,
                   /*weight_update_period_seconds=*/10);

  const std::vector<double> balanced = {0.4, 0.4, 0.4, 0.4};
  seedWithTwoCycles(balanced, "probe_active_total");

  const auto usage = sendRequestsAndTrack(400, balanced);
  const uint64_t local = localTraffic(usage);
  const uint64_t remote = remoteTraffic(usage);
  // Expected remote share is the probe floor: 10% of 400 = ~40. Generous sampling slack, but
  // the floor must be visibly active (not zero, not dominating).
  EXPECT_GE(remote, 15u);
  EXPECT_LE(remote, 90u);
  EXPECT_GT(local, remote);
}

TEST_P(LoadAwareLocalityIntegrationTest, AdaptiveSpillAndRecovery) {
  initializeConfig(/*variance_threshold=*/0.1, /*remote_probe_fraction=*/0.1,
                   /*weight_update_period_seconds=*/10);

  const std::vector<double> overloaded_local = {0.9, 0.9, 0.2, 0.2};
  seedWithTwoCycles(overloaded_local, "spill_active_total");

  const auto phase1_usage = sendRequestsAndTrack(100, overloaded_local);
  const uint64_t phase1_local = localTraffic(phase1_usage);
  const uint64_t phase1_remote = remoteTraffic(phase1_usage);
  EXPECT_GE(phase1_remote, 60u);
  EXPECT_GT(phase1_remote, phase1_local);

  const std::vector<double> rebalanced = {0.3, 0.3, 0.3, 0.3};
  seedAllUpstreams(rebalanced);
  sendRequestsAndTrack(60, rebalanced);
  // Rebalanced utilization snaps local, incrementing local_preferred_total.
  advanceWeightTick("local_preferred_total");

  const auto phase2_usage = sendRequestsAndTrack(100, rebalanced);
  const uint64_t phase2_local = localTraffic(phase2_usage);
  EXPECT_GT(phase2_local, phase1_local);
  EXPECT_GE(phase2_local, 35u);
}

TEST_P(LoadAwareLocalityIntegrationTest, EwmaDampensSpike) {
  // Use one endpoint per locality and a fixed locality percentile so this test observes the
  // damped weight directly instead of relying on a probabilistic 100-request traffic sample.
  // splitMix64(20) / UINT64_MAX ~= 0.211, which is between the local selection fractions before
  // and after an undamped spike, but remains below the fraction after an EWMA-damped spike.
  setDeterministicValue(20);
  initializeConfig(/*variance_threshold=*/0.1, /*remote_probe_fraction=*/0.1,
                   /*weight_update_period_seconds=*/10, /*smoothing_time_constant_seconds=*/14,
                   /*remote_zones=*/{"zone-b"}, /*endpoints_per_zone=*/1);

  // The first request is local because the no-data snapshot prefers local traffic. Establish a
  // 0.2 local EWMA; the remote endpoint intentionally has no report and therefore contributes a
  // utilization of zero.
  EXPECT_EQ(0u, sendRequestWithOrcaResponse({0.2, 0.2}));
  advanceWeightTick("spill_active_total");

  // The fixed percentile still selects local after the spike only because alpha ~= 0.51 dampens
  // the 0.2 -> 0.9 transition. Without EWMA it would select remote.
  const std::vector<double> spiked_local = {0.9, 0.2};
  EXPECT_EQ(0u, sendRequestWithOrcaResponse(spiked_local));
  advanceWeightTick("spill_active_total");

  const auto usage = sendRequestsAndTrack(1, spiked_local);
  EXPECT_EQ(1u, localTraffic(usage));
  EXPECT_EQ(0u, remoteTraffic(usage));
}

TEST_P(LoadAwareLocalityIntegrationTest, LocalityGaugesCarryPriorityAndLocalityTags) {
  initializeConfig();
  seedAllUpstreams({0.3, 0.3, 0.3, 0.3});
  advanceWeightTick("local_preferred_total");

  auto gauge = test_server_->gauge(localityGaugeName("zone-b", "reporting_hosts"));
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(2u, gauge->value());
  EXPECT_EQ("cluster.load_aware_locality.reporting_hosts", gauge->tagExtractedName());
  std::vector<std::pair<std::string, std::string>> tags;
  for (const auto& tag : gauge->tags()) {
    tags.emplace_back(tag.name_, tag.value_);
  }
  EXPECT_THAT(
      tags, testing::UnorderedElementsAre(testing::Pair("envoy.cluster_name", "cluster_0"),
                                          testing::Pair("envoy.priority", "0"),
                                          testing::Pair("envoy.locality", "test-region/zone-b/")));
}

TEST_P(LoadAwareLocalityIntegrationTest, ThreeLocalityDistribution) {
  ASSERT_EQ(concurrency_, 1) << "This test relies on a reproducible seeded RNG draw order";
  setDeterministicSeed(12345);
  initializeConfig(/*variance_threshold=*/0.1, /*remote_probe_fraction=*/0.1,
                   /*weight_update_period_seconds=*/10, /*smoothing_time_constant_seconds=*/1,
                   /*remote_zones=*/{"zone-b", "zone-c"});

  const std::vector<double> utilizations = {0.8, 0.8, 0.3, 0.3, 0.5, 0.5};
  seedWithTwoCycles(utilizations, "spill_active_total");

  const auto usage = sendRequestsAndTrack(400, utilizations);
  const uint64_t zone_a = zoneTraffic(usage, 0);
  const uint64_t zone_b = zoneTraffic(usage, 1);
  const uint64_t zone_c = zoneTraffic(usage, 2);

  constexpr double request_count = 400.0;
  constexpr double total_weight = 0.4 + 1.4 + 1.0;
  // Allow roughly five standard deviations of sampling variance while still detecting the
  // weighting regressions covered by this test.
  constexpr double tolerance = 50.0;
  EXPECT_NEAR(zone_a, (0.4 / total_weight) * request_count, tolerance);
  EXPECT_NEAR(zone_b, (1.4 / total_weight) * request_count, tolerance);
  EXPECT_NEAR(zone_c, (1.0 / total_weight) * request_count, tolerance);
}

// Full load_balancing_policy configs for the OOB fixture. Both use a 1s weight
// tick and 1s OOB reporting period so tests converge quickly.
constexpr absl::string_view kOobWithRoundRobinChildYaml = R"EOF(
policies:
- typed_extension_config:
    name: envoy.load_balancing_policies.load_aware_locality
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.load_balancing_policies.load_aware_locality.v3.LoadAwareLocality
      endpoint_picking_policy:
        policies:
        - typed_extension_config:
            name: envoy.load_balancing_policies.round_robin
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.load_balancing_policies.round_robin.v3.RoundRobin
      weight_update_period:
        seconds: 1
      smoothing_time_constant:
        seconds: 1
      enable_oob_load_report: true
      oob_reporting_period:
        seconds: 1
)EOF";

// LoadAwareLocality enables OOB; the ClientSideWeightedRoundRobin child does not
// (enable_oob_load_report omitted, defaults false). Used to prove fan-out: reports arriving on
// load_aware_locality's own stream still reach the ClientSideWeightedRoundRobin child's host data.
constexpr absl::string_view kOobLalOnlyCswrrChildYaml = R"EOF(
policies:
- typed_extension_config:
    name: envoy.load_balancing_policies.load_aware_locality
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.load_balancing_policies.load_aware_locality.v3.LoadAwareLocality
      endpoint_picking_policy:
        policies:
        - typed_extension_config:
            name: envoy.load_balancing_policies.client_side_weighted_round_robin
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.load_balancing_policies.client_side_weighted_round_robin.v3.ClientSideWeightedRoundRobin
      weight_update_period:
        seconds: 1
      smoothing_time_constant:
        seconds: 1
      enable_oob_load_report: true
      oob_reporting_period:
        seconds: 1
)EOF";

// Both the locality policy AND the ClientSideWeightedRoundRobin child enable OOB.
constexpr absl::string_view kOobBothLevelsYaml = R"EOF(
policies:
- typed_extension_config:
    name: envoy.load_balancing_policies.load_aware_locality
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.load_balancing_policies.load_aware_locality.v3.LoadAwareLocality
      endpoint_picking_policy:
        policies:
        - typed_extension_config:
            name: envoy.load_balancing_policies.client_side_weighted_round_robin
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.load_balancing_policies.client_side_weighted_round_robin.v3.ClientSideWeightedRoundRobin
              enable_oob_load_report: true
              oob_reporting_period:
                seconds: 1
      weight_update_period:
        seconds: 1
      smoothing_time_constant:
        seconds: 1
      enable_oob_load_report: true
      oob_reporting_period:
        seconds: 1
)EOF";

// OOB integration fixture: HTTP/2 upstreams (OOB streams are gRPC), two hosts
// per zone, Envoy local zone is zone-a. Modeled on the ClientSideWeightedRoundRobin OOB fixture.
class LoadAwareLocalityOobIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public HttpIntegrationTest {
public:
  LoadAwareLocalityOobIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {
    use_bootstrap_node_metadata_ = true;
    setUpstreamProtocol(Http::CodecType::HTTP2);
  }

  void TearDown() override { cleanupOobStreams(); }

  void initializeConfig(absl::string_view policy_yaml, std::vector<std::string> remote_zones) {
    setUpstreamCount(2 * (1 + remote_zones.size()));
    const auto ip_version = GetParam();
    config_helper_.addConfigModifier(
        [ip_version, policy_yaml = std::string(policy_yaml),
         remote_zones](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          auto* node = bootstrap.mutable_node();
          node->set_id("node_name");
          node->set_cluster("cluster_name");
          auto* locality = node->mutable_locality();
          locality->set_region("test-region");
          locality->set_zone("zone-a");

          auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters()->Mutable(0);
          ASSERT(cluster->name() == "cluster_0");
          cluster->mutable_load_assignment()->clear_endpoints();
          cluster->mutable_load_assignment()->set_cluster_name("cluster_0");

          const std::string local_address = Network::Test::getLoopbackAddressString(ip_version);
          std::vector<std::string> all_zones = {"zone-a"};
          all_zones.insert(all_zones.end(), remote_zones.begin(), remote_zones.end());
          for (const auto& zone : all_zones) {
            auto* locality_pb = cluster->mutable_load_assignment()->add_endpoints();
            locality_pb->mutable_locality()->set_region("test-region");
            locality_pb->mutable_locality()->set_zone(zone);
            for (int i = 0; i < 2; ++i) {
              auto* addr = locality_pb->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
              addr->set_address(local_address);
              addr->set_port_value(0);
            }
          }
          TestUtility::loadFromYaml(policy_yaml, *cluster->mutable_load_balancing_policy());
        });
    HttpIntegrationTest::initialize();
  }

  // Accept one OOB stream on the given upstream and reply with one
  // server-streamed OrcaLoadReport carrying `utilization`. Connection and
  // stream stay open so the session remains active.
  void acceptOobStream(size_t upstream_index, double utilization) {
    FakeHttpConnectionPtr conn;
    ASSERT_TRUE(fake_upstreams_[upstream_index]->waitForHttpConnection(*dispatcher_, conn));
    FakeStreamPtr stream;
    ASSERT_TRUE(conn->waitForNewStream(*dispatcher_, stream));
    ASSERT_TRUE(stream->waitForEndStream(*dispatcher_));

    Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"},
                                                 {"content-type", "application/grpc"}};
    stream->encodeHeaders(resp_headers, false);

    xds::data::orca::v3::OrcaLoadReport report;
    report.set_application_utilization(utilization);
    auto frame = Grpc::Common::serializeToGrpcFrame(report);
    stream->encodeData(*frame, false);

    stream_holder_.push_back(std::move(stream));
    conn_holder_.push_back(std::move(conn));
  }

  void cleanupOobStreams() {
    for (auto& conn : conn_holder_) {
      if (conn != nullptr) {
        AssertionResult result = conn->close();
        RELEASE_ASSERT(result, result.message());
        result = conn->waitForDisconnect();
        RELEASE_ASSERT(result, result.message());
      }
    }
    stream_holder_.clear();
    conn_holder_.clear();
  }

  std::vector<FakeHttpConnectionPtr> conn_holder_;
  std::vector<FakeStreamPtr> stream_holder_;
};

INSTANTIATE_TEST_SUITE_P(IpVersions, LoadAwareLocalityOobIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()));

// With OOB enabled on the locality policy alone, one stream opens per host and
// server-pushed reports alone -- with no downstream request traffic at all --
// drive the locality weight computation and the spill decision.
TEST_P(LoadAwareLocalityOobIntegrationTest, OobReportsDriveLocalityWeights) {
  initializeConfig(kOobWithRoundRobinChildYaml, /*remote_zones=*/{"zone-b"});

  // Upstreams 0-1 are local zone-a, 2-3 are remote zone-b.
  acceptOobStream(0, /*utilization=*/0.9);
  acceptOobStream(1, /*utilization=*/0.9);
  acceptOobStream(2, /*utilization=*/0.1);
  acceptOobStream(3, /*utilization=*/0.1);

  test_server_->waitForGauge("cluster.cluster_0.lb_orca_oob.active_sessions", testing::Eq(4));
  test_server_->waitForCounter("cluster.cluster_0.lb_orca_oob.reports_received", testing::Ge(4));
  test_server_->waitForCounter("cluster.cluster_0.load_aware_locality.spill_active_total",
                               testing::Ge(1));
}

// When the child endpoint policy also enables OOB, each level runs its own manager, so every
// host receives two independent streams (2 hosts x 2 managers = 4 sessions) and the
// cluster-scoped lb_orca_oob.* stats compose across both. SingleOobStreamFeedsBothPolicies
// below covers the recommended single-level configuration.
TEST_P(LoadAwareLocalityOobIntegrationTest, BothLevelsOpenIndependentStreams) {
  initializeConfig(kOobBothLevelsYaml, /*remote_zones=*/{});

  // Two connections arrive per upstream, one from each manager.
  acceptOobStream(0, /*utilization=*/0.5);
  acceptOobStream(0, /*utilization=*/0.5);
  acceptOobStream(1, /*utilization=*/0.5);
  acceptOobStream(1, /*utilization=*/0.5);

  test_server_->waitForGauge("cluster.cluster_0.lb_orca_oob.active_sessions", testing::Eq(4));
  test_server_->waitForCounter("cluster.cluster_0.lb_orca_oob.reports_received", testing::Ge(4));
}

// Fan-out proof: enabling OOB at one level (load_aware_locality) still feeds both consumers
// even though the ClientSideWeightedRoundRobin child opens no stream of its own. This is the
// configuration the docs recommend.
TEST_P(LoadAwareLocalityOobIntegrationTest, SingleOobStreamFeedsBothPolicies) {
  initializeConfig(kOobLalOnlyCswrrChildYaml, /*remote_zones=*/{"zone-b"});

  // Upstreams 0-1 are local zone-a, 2-3 are remote zone-b. Reports carry only
  // application_utilization (no rps_fractional): load_aware_locality's consumer accepts
  // that, ClientSideWeightedRoundRobin's consumer does not.
  acceptOobStream(0, /*utilization=*/0.9);
  acceptOobStream(1, /*utilization=*/0.9);
  acceptOobStream(2, /*utilization=*/0.1);
  acceptOobStream(3, /*utilization=*/0.1);

  // One manager x 4 hosts: the ClientSideWeightedRoundRobin child opened no streams of its own.
  test_server_->waitForGauge("cluster.cluster_0.lb_orca_oob.active_sessions", testing::Eq(4));

  // report_errors increments only when a recipient's onOrcaLoadReport() returns non-OK.
  // LocalityLbHostData::onOrcaLoadReport always returns OkStatus, while
  // ClientSideWeightedRoundRobin's OrcaHostLbPolicyData::onOrcaLoadReport rejects any report
  // with rps_fractional <= 0 ("QPS must be positive"). So these errors can only come from the
  // ClientSideWeightedRoundRobin child's consumer.
  test_server_->waitForCounter("cluster.cluster_0.lb_orca_oob.report_errors", testing::Ge(4));

  // Proves the load_aware_locality consumer received the same reports.
  test_server_->waitForCounter("cluster.cluster_0.load_aware_locality.spill_active_total",
                               testing::Ge(1));
}

} // namespace
} // namespace LoadAwareLocality
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy

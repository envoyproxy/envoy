#include "source/common/network/utility.h"
#include "source/common/upstream/host_utility.h"
#include "source/common/upstream/upstream_impl.h"

#include "test/common/upstream/utility.h"
#include "test/mocks/common.h"
#include "test/mocks/upstream/host.h"
#include "test/mocks/upstream/load_balancer_context.h"
#include "test/test_common/logging.h"
#include "test/test_common/stats_utility.h"
#include "test/test_common/test_runtime.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::testing::_;
using ::testing::Contains;
using ::testing::Return;
using ::testing::ReturnRef;
using ::testing::UnorderedElementsAreArray;

namespace Envoy {
namespace Upstream {
namespace {

static constexpr HostUtility::HostStatusSet UnknownStatus =
    1u << static_cast<uint32_t>(envoy::config::core::v3::HealthStatus::UNKNOWN);
static constexpr HostUtility::HostStatusSet HealthyStatus =
    1u << static_cast<uint32_t>(envoy::config::core::v3::HealthStatus::HEALTHY);
static constexpr HostUtility::HostStatusSet UnhealthyStatus =
    1u << static_cast<uint32_t>(envoy::config::core::v3::HealthStatus::UNHEALTHY);
static constexpr HostUtility::HostStatusSet DrainingStatus =
    1u << static_cast<uint32_t>(envoy::config::core::v3::HealthStatus::DRAINING);
static constexpr HostUtility::HostStatusSet TimeoutStatus =
    1u << static_cast<uint32_t>(envoy::config::core::v3::HealthStatus::TIMEOUT);
static constexpr HostUtility::HostStatusSet DegradedStatus =
    1u << static_cast<uint32_t>(envoy::config::core::v3::HealthStatus::DEGRADED);

TEST(HostUtilityTest, All) {
  auto cluster = std::make_shared<NiceMock<MockClusterInfo>>();
  HostSharedPtr host = makeTestHost(cluster, "tcp://127.0.0.1:80");
  EXPECT_EQ("healthy", HostUtility::healthFlagsToString(*host));

  host->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  EXPECT_EQ("/failed_active_hc", HostUtility::healthFlagsToString(*host));

  host->healthFlagSet(Host::HealthFlag::FAILED_OUTLIER_CHECK);
  EXPECT_EQ("/failed_active_hc/failed_outlier_check", HostUtility::healthFlagsToString(*host));

  host->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
  EXPECT_EQ("/failed_outlier_check", HostUtility::healthFlagsToString(*host));

  host->healthFlagSet(Host::HealthFlag::FAILED_EDS_HEALTH);
  EXPECT_EQ("/failed_outlier_check/failed_eds_health", HostUtility::healthFlagsToString(*host));

  host->healthFlagClear(Host::HealthFlag::FAILED_EDS_HEALTH);
  EXPECT_EQ("/failed_outlier_check", HostUtility::healthFlagsToString(*host));

  // Invokes healthFlagSet for each health flag.
#define SET_HEALTH_FLAG(name, notused) host->healthFlagSet(Host::HealthFlag::name);
  HEALTH_FLAG_ENUM_VALUES(SET_HEALTH_FLAG)
#undef SET_HEALTH_FLAG
  EXPECT_EQ("/failed_active_hc/failed_outlier_check/failed_eds_health/degraded_active_hc/"
            "degraded_eds_health/pending_dynamic_removal/pending_active_hc/"
            "excluded_via_immediate_hc_fail/active_hc_timeout/eds_status_draining/"
            "degraded_outlier_detection",
            HostUtility::healthFlagsToString(*host));
}

TEST(HostLogging, FmtUtils) {
  auto cluster = std::make_shared<NiceMock<MockClusterInfo>>();
  EXPECT_LOG_CONTAINS("warn", "Logging host info 127.0.0.1:80 end", {
    HostSharedPtr host = makeTestHost(cluster, "tcp://127.0.0.1:80");
    ENVOY_LOG_MISC(warn, "Logging host info {} end", *host);
  });
  EXPECT_LOG_CONTAINS("warn", "Logging host info hostname end", {
    HostSharedPtr host = makeTestHost(cluster, "hostname", "tcp://127.0.0.1:80");
    ENVOY_LOG_MISC(warn, "Logging host info {} end", *host);
  });
}

TEST(HostUtilityTest, CreateOverrideHostStatus) {

  {
    envoy::config::cluster::v3::Cluster::CommonLbConfig lb_config;
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::UNKNOWN);
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::HEALTHY);
    EXPECT_EQ(HostUtility::createOverrideHostStatus(lb_config), UnknownStatus | HealthyStatus);
  }
  {
    envoy::config::cluster::v3::Cluster::CommonLbConfig lb_config;
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::UNHEALTHY);
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::DRAINING);
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::TIMEOUT);

    EXPECT_EQ(HostUtility::createOverrideHostStatus(lb_config),
              UnhealthyStatus | DrainingStatus | TimeoutStatus);
  }
  {
    envoy::config::cluster::v3::Cluster::CommonLbConfig lb_config;
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::DEGRADED);
    EXPECT_EQ(HostUtility::createOverrideHostStatus(lb_config), DegradedStatus);
  }
  {
    envoy::config::cluster::v3::Cluster::CommonLbConfig lb_config;
    EXPECT_EQ(HostUtility::createOverrideHostStatus(lb_config),
              UnknownStatus | HealthyStatus | DegradedStatus);
  }
  {
    envoy::config::cluster::v3::Cluster::CommonLbConfig lb_config;
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::UNHEALTHY);
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::DRAINING);
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::TIMEOUT);
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::UNKNOWN);
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::HEALTHY);

    EXPECT_EQ(HostUtility::createOverrideHostStatus(lb_config),
              UnhealthyStatus | DrainingStatus | TimeoutStatus | UnknownStatus | HealthyStatus);
  }

  {
    envoy::config::cluster::v3::Cluster::CommonLbConfig lb_config;
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::UNHEALTHY);
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::DRAINING);
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::TIMEOUT);
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::UNKNOWN);
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::HEALTHY);
    lb_config.mutable_override_host_status()->add_statuses(
        ::envoy::config::core::v3::HealthStatus::DEGRADED);
    EXPECT_EQ(HostUtility::createOverrideHostStatus(lb_config),
              UnknownStatus | HealthyStatus | UnhealthyStatus | DrainingStatus | TimeoutStatus |
                  DegradedStatus);
  }
}

TEST(HostUtilityTest, SelectOverrideHostTest) {
  using Status = HostUtility::OverrideHostSelectionStatus;

  constexpr auto expect_result = [](HostUtility::OverrideHostSelectionResult result,
                                    HostConstSharedPtr host, bool strict_mode, Status status) {
    EXPECT_EQ(result.host, host);
    EXPECT_EQ(result.strict, strict_mode);
    EXPECT_EQ(result.status, status);
  };

  NiceMock<Upstream::MockLoadBalancerContext> context;

  static const HostUtility::HostStatusSet AllStatuses = UnknownStatus | HealthyStatus |
                                                        UnhealthyStatus | DrainingStatus |
                                                        TimeoutStatus | DegradedStatus;

  {
    // No valid load balancer context.
    auto host_map = std::make_shared<HostMap>();
    auto host_lookup = std::make_shared<FlatHostLookupMap>(host_map);
    expect_result(HostUtility::selectOverrideHost(host_lookup.get(), AllStatuses, nullptr), nullptr,
                  false, Status::Success);
  }

  {
    // No expected host.
    EXPECT_CALL(context, overrideHostToSelect())
        .WillOnce(Return(OptRef<const LoadBalancerContext::OverrideHost>()));
    auto host_map = std::make_shared<HostMap>();
    auto host_lookup = std::make_shared<FlatHostLookupMap>(host_map);
    expect_result(HostUtility::selectOverrideHost(host_lookup.get(), AllStatuses, &context),
                  nullptr, false, Status::Success);
  }

  // Test overriding host in strict and non-strict mode.
  for (const bool strict_mode : {false, true}) {
    {
      // No host map.
      LoadBalancerContext::OverrideHost override_host{"1.2.3.4", strict_mode};
      EXPECT_CALL(context, overrideHostToSelect())
          .WillOnce(Return(OptRef<const LoadBalancerContext::OverrideHost>(override_host)));
      expect_result(HostUtility::selectOverrideHost(nullptr, AllStatuses, &context), nullptr,
                    strict_mode, Status::NotFound);
    }

    {
      // The host map does not contain the expected host.
      LoadBalancerContext::OverrideHost override_host{"1.2.3.4", strict_mode};
      EXPECT_CALL(context, overrideHostToSelect())
          .WillOnce(Return(OptRef<const LoadBalancerContext::OverrideHost>(override_host)));
      auto host_map = std::make_shared<HostMap>();
      auto host_lookup = std::make_shared<FlatHostLookupMap>(host_map);
      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), AllStatuses, &context),
                    nullptr, strict_mode, Status::NotFound);
    }
    {
      auto mock_host = std::make_shared<NiceMock<MockHost>>();
      EXPECT_CALL(*mock_host, healthStatus())
          .WillRepeatedly(Return(envoy::config::core::v3::HealthStatus::UNHEALTHY));

      LoadBalancerContext::OverrideHost override_host{"1.2.3.4", strict_mode};
      EXPECT_CALL(context, overrideHostToSelect())
          .WillRepeatedly(Return(OptRef<const LoadBalancerContext::OverrideHost>(override_host)));

      auto host_map = std::make_shared<HostMap>();
      host_map->insert({"1.2.3.4", mock_host});
      auto host_lookup = std::make_shared<FlatHostLookupMap>(host_map);

      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), UnhealthyStatus, &context),
                    mock_host, strict_mode, Status::Success);
      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), AllStatuses, &context),
                    mock_host, strict_mode, Status::Success);

      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), HealthyStatus, &context),
                    nullptr, strict_mode, Status::Unhealthy);
      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), DegradedStatus, &context),
                    nullptr, strict_mode, Status::Unhealthy);
      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), TimeoutStatus, &context),
                    nullptr, strict_mode, Status::Unhealthy);
      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), DrainingStatus, &context),
                    nullptr, strict_mode, Status::Unhealthy);
      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), UnknownStatus, &context),
                    nullptr, strict_mode, Status::Unhealthy);
    }
    {
      auto mock_host = std::make_shared<NiceMock<MockHost>>();
      EXPECT_CALL(*mock_host, healthStatus())
          .WillRepeatedly(Return(envoy::config::core::v3::HealthStatus::DEGRADED));

      LoadBalancerContext::OverrideHost override_host{"1.2.3.4", strict_mode};
      EXPECT_CALL(context, overrideHostToSelect())
          .WillRepeatedly(Return(OptRef<const LoadBalancerContext::OverrideHost>(override_host)));

      auto host_map = std::make_shared<HostMap>();
      host_map->insert({"1.2.3.4", mock_host});
      auto host_lookup = std::make_shared<FlatHostLookupMap>(host_map);

      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), DegradedStatus, &context),
                    mock_host, strict_mode, Status::Success);
      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), AllStatuses, &context),
                    mock_host, strict_mode, Status::Success);

      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), HealthyStatus, &context),
                    nullptr, strict_mode, Status::Unhealthy);
      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), UnhealthyStatus, &context),
                    nullptr, strict_mode, Status::Unhealthy);
      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), TimeoutStatus, &context),
                    nullptr, strict_mode, Status::Unhealthy);
      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), DrainingStatus, &context),
                    nullptr, strict_mode, Status::Unhealthy);
      expect_result(HostUtility::selectOverrideHost(host_lookup.get(), UnknownStatus, &context),
                    nullptr, strict_mode, Status::Unhealthy);
    }
  }
}

class PerEndpointMetricsTest : public testing::Test, public PerEndpointMetricsTestHelper {
public:
  std::pair<std::vector<Stats::PrimitiveCounterSnapshot>,
            std::vector<Stats::PrimitiveGaugeSnapshot>>
  run() {
    std::vector<Stats::PrimitiveCounterSnapshot> counters;
    std::vector<Stats::PrimitiveGaugeSnapshot> gauges;
    HostUtility::forEachHostMetric(
        cm_,
        [&](Stats::PrimitiveCounterSnapshot&& metric) { counters.emplace_back(std::move(metric)); },
        [&](Stats::PrimitiveGaugeSnapshot&& metric) { gauges.emplace_back(std::move(metric)); });

    return std::make_pair(counters, gauges);
  }
};

template <class MetricType>
std::vector<std::string> metricNames(const std::vector<MetricType>& metrics) {
  std::vector<std::string> names;
  names.reserve(metrics.size());
  for (const auto& metric : metrics) {
    names.push_back(metric.name());
  }
  return names;
}

template <class MetricType>
std::vector<std::pair<std::string, uint64_t>>
metricNamesAndValues(const std::vector<MetricType>& metrics) {
  std::vector<std::pair<std::string, uint64_t>> ret;
  ret.reserve(metrics.size());
  for (const auto& metric : metrics) {
    ret.push_back(std::make_pair(metric.name(), metric.value()));
  }
  return ret;
}

template <class MetricType>
const MetricType& getMetric(absl::string_view name, const std::vector<MetricType>& metrics) {
  for (const auto& metric : metrics) {
    if (metric.name() == name) {
      return metric;
    }
  }
  PANIC("not found");
}

TEST_F(PerEndpointMetricsTest, Basic) {
  makeCluster("mycluster", 1);
  auto [counters, gauges] = run();

  EXPECT_THAT(metricNamesAndValues(counters),
              UnorderedElementsAreArray({
                  std::make_pair("cluster.mycluster.endpoint.127.0.0.1_80.c1", 11),
                  std::make_pair("cluster.mycluster.endpoint.127.0.0.1_80.c2", 12),
              }));
  EXPECT_THAT(metricNamesAndValues(gauges),
              UnorderedElementsAreArray({
                  std::make_pair("cluster.mycluster.endpoint.127.0.0.1_80.g1", 13),
                  std::make_pair("cluster.mycluster.endpoint.127.0.0.1_80.g2", 14),
                  std::make_pair("cluster.mycluster.endpoint.127.0.0.1_80.healthy", 1),
              }));
}

// Warming clusters are not included
TEST_F(PerEndpointMetricsTest, Warming) {
  makeCluster("mycluster", 1);
  makeCluster("warming", 1, true /* warming */);

  auto [counters, gauges] = run();

  EXPECT_THAT(metricNames(counters),
              UnorderedElementsAreArray({"cluster.mycluster.endpoint.127.0.0.1_80.c1",
                                         "cluster.mycluster.endpoint.127.0.0.1_80.c2"}));
  EXPECT_THAT(metricNames(gauges),
              UnorderedElementsAreArray({"cluster.mycluster.endpoint.127.0.0.1_80.g1",
                                         "cluster.mycluster.endpoint.127.0.0.1_80.g2",
                                         "cluster.mycluster.endpoint.127.0.0.1_80.healthy"}));
}

TEST_F(PerEndpointMetricsTest, HealthyGaugeUnhealthy) {
  auto& cluster = makeCluster("mycluster", 0);
  auto& host = addHost(cluster);
  EXPECT_CALL(host, coarseHealth()).WillOnce(Return(Host::Health::Unhealthy));
  auto [counters, gauges] = run();
  EXPECT_EQ(getMetric("cluster.mycluster.endpoint.127.0.0.1_80.healthy", gauges).value(), 0);
}

TEST_F(PerEndpointMetricsTest, HealthyGaugeDegraded) {
  auto& cluster = makeCluster("mycluster", 0);
  auto& host = addHost(cluster);
  EXPECT_CALL(host, coarseHealth()).WillOnce(Return(Host::Health::Degraded));
  auto [counters, gauges] = run();
  EXPECT_EQ(getMetric("cluster.mycluster.endpoint.127.0.0.1_80.healthy", gauges).value(), 0);
}

TEST_F(PerEndpointMetricsTest, MultipleClustersAndHosts) {
  makeCluster("cluster1", 2);
  makeCluster("cluster2", 3);

  auto [counters, gauges] = run();

  EXPECT_THAT(metricNamesAndValues(counters),
              UnorderedElementsAreArray({
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.1_80.c1", 11),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.1_80.c2", 12),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.2_80.c1", 21),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.2_80.c2", 22),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.3_80.c1", 31),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.3_80.c2", 32),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.4_80.c1", 41),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.4_80.c2", 42),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.5_80.c1", 51),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.5_80.c2", 52),
              }));
  EXPECT_THAT(metricNamesAndValues(gauges),
              UnorderedElementsAreArray({
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.1_80.g1", 13),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.1_80.g2", 14),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.1_80.healthy", 1),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.2_80.g1", 23),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.2_80.g2", 24),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.2_80.healthy", 1),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.3_80.g1", 33),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.3_80.g2", 34),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.3_80.healthy", 1),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.4_80.g1", 43),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.4_80.g2", 44),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.4_80.healthy", 1),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.5_80.g1", 53),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.5_80.g2", 54),
                  std::make_pair("cluster.cluster2.endpoint.127.0.0.5_80.healthy", 1),
              }));
}

TEST_F(PerEndpointMetricsTest, MultiplePriorityLevels) {
  auto& cluster = makeCluster("cluster1", 1);
  addHost(cluster, 2 /* non-default priority level */);

  auto [counters, gauges] = run();

  EXPECT_THAT(metricNamesAndValues(counters),
              UnorderedElementsAreArray({
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.1_80.c1", 11),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.1_80.c2", 12),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.2_80.c1", 21),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.2_80.c2", 22),
              }));
  EXPECT_THAT(metricNamesAndValues(gauges),
              UnorderedElementsAreArray({
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.1_80.g1", 13),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.1_80.g2", 14),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.1_80.healthy", 1),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.2_80.g1", 23),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.2_80.g2", 24),
                  std::make_pair("cluster.cluster1.endpoint.127.0.0.2_80.healthy", 1),
              }));
}

TEST_F(PerEndpointMetricsTest, Tags) {
  auto& cluster = makeCluster("cluster1", 0);
  auto& host1 = addHost(cluster);
  std::string hostname = "host.example.com";
  EXPECT_CALL(host1, hostname()).WillOnce(ReturnRef(hostname));
  addHost(cluster);

  auto [counters, gauges] = run();

  // Only the first host has a hostname, so only it has that tag.
  EXPECT_THAT(getMetric("cluster.cluster1.endpoint.127.0.0.1_80.c1", counters).tags(),
              UnorderedElementsAreArray({
                  Stats::Tag{"envoy.cluster_name", "cluster1"},
                  Stats::Tag{"envoy.endpoint_address", "127.0.0.1:80"},
                  Stats::Tag{"envoy.endpoint_hostname", hostname},
              }));

  EXPECT_THAT(getMetric("cluster.cluster1.endpoint.127.0.0.2_80.c1", counters).tags(),
              UnorderedElementsAreArray({
                  Stats::Tag{"envoy.cluster_name", "cluster1"},
                  Stats::Tag{"envoy.endpoint_address", "127.0.0.2:80"},
              }));
}

TEST_F(PerEndpointMetricsTest, CustomEndpointStatName) {
  auto& cluster = makeCluster("cluster1", 0);
  auto& host = addHost(cluster);
  host.observability_name_ = "shared.backend/a";

  auto [counters, gauges] = run();

  EXPECT_THAT(metricNamesAndValues(counters),
              UnorderedElementsAreArray({
                  std::make_pair("cluster.cluster1.endpoint.shared.backend/a.c1", 11),
                  std::make_pair("cluster.cluster1.endpoint.shared.backend/a.c2", 12),
              }));
  EXPECT_THAT(metricNamesAndValues(gauges),
              UnorderedElementsAreArray({
                  std::make_pair("cluster.cluster1.endpoint.shared.backend/a.g1", 13),
                  std::make_pair("cluster.cluster1.endpoint.shared.backend/a.g2", 14),
                  std::make_pair("cluster.cluster1.endpoint.shared.backend/a.healthy", 1),
              }));

  EXPECT_THAT(getMetric("cluster.cluster1.endpoint.shared.backend/a.c1", counters).tags(),
              UnorderedElementsAreArray({
                  Stats::Tag{"envoy.cluster_name", "cluster1"},
                  Stats::Tag{"envoy.endpoint_address", "shared.backend/a"},
              }));
}

// Only clusters with the setting enabled produce metrics.
TEST_F(PerEndpointMetricsTest, Enabled) {
  auto& disabled = makeCluster("disabled", 1);
  auto& enabled = makeCluster("enabled", 1);
  EXPECT_CALL(*disabled.info_, perEndpointStatsEnabled()).WillOnce(Return(false));
  EXPECT_CALL(*enabled.info_, perEndpointStatsEnabled()).WillOnce(Return(true));

  auto [counters, gauges] = run();

  EXPECT_THAT(metricNames(counters),
              UnorderedElementsAreArray({"cluster.enabled.endpoint.127.0.0.2_80.c1",
                                         "cluster.enabled.endpoint.127.0.0.2_80.c2"}));
  EXPECT_THAT(metricNames(gauges),
              UnorderedElementsAreArray({"cluster.enabled.endpoint.127.0.0.2_80.g1",
                                         "cluster.enabled.endpoint.127.0.0.2_80.g2",
                                         "cluster.enabled.endpoint.127.0.0.2_80.healthy"}));
}

// Stats use observability name, and are sanitized.
TEST_F(PerEndpointMetricsTest, SanitizedObservabilityName) {
  auto& cluster = makeCluster("notthisname", 1);
  std::string name = "observability:name";
  EXPECT_CALL(*cluster.info_, observabilityName()).WillOnce(ReturnRef(name));

  auto [counters, gauges] = run();

  EXPECT_THAT(metricNames(counters),
              UnorderedElementsAreArray({"cluster.observability_name.endpoint.127.0.0.1_80.c1",
                                         "cluster.observability_name.endpoint.127.0.0.1_80.c2"}));
  EXPECT_THAT(
      metricNames(gauges),
      UnorderedElementsAreArray({"cluster.observability_name.endpoint.127.0.0.1_80.g1",
                                 "cluster.observability_name.endpoint.127.0.0.1_80.g2",
                                 "cluster.observability_name.endpoint.127.0.0.1_80.healthy"}));

  EXPECT_THAT(getMetric("cluster.observability_name.endpoint.127.0.0.1_80.c1", counters).tags(),
              Contains(Stats::Tag{"envoy.cluster_name", "observability_name"}));
}

class HostUtilityLoadStatsTest : public testing::TestWithParam<bool> {
protected:
  HostUtilityLoadStatsTest() {
    scoped_runtime_.mergeValues(
        {{"envoy.restart_features.lrs_skip_idle_clusters", GetParam() ? "true" : "false"}});
  }

  TestScopedRuntime scoped_runtime_;
};

INSTANTIATE_TEST_SUITE_P(SkipIdleClusters, HostUtilityLoadStatsTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "SkipIdleClusters" : "VisitAllClusters";
                         });

// Verify that chargeRequestIssued/Success/Error update the expected HostStats counters/gauges and
// mark ClusterInfo::hostLoadUpdates() if and only if envoy.restart_features.lrs_skip_idle_clusters
// is enabled.
TEST_P(HostUtilityLoadStatsTest, ChargeRequestStatsAndMarkHostLoadUpdates) {
  auto cluster = std::make_shared<NiceMock<MockClusterInfo>>();
  HostSharedPtr host = makeTestHost(cluster, "tcp://127.0.0.1:80");
  HostLoadUpdates& host_load_updates = cluster->host_load_updates_;
  const bool mark_expected = GetParam();

  EXPECT_FALSE(host_load_updates.take());

  HostUtility::chargeRequestIssued(*host);
  EXPECT_EQ(1U, host->stats().rqTotal().value());
  EXPECT_EQ(1U, host->stats().rq_active_.value());
  EXPECT_EQ(0U, host->stats().rqSuccess().value());
  EXPECT_EQ(0U, host->stats().rqError().value());
  EXPECT_EQ(mark_expected, host_load_updates.take());

  HostUtility::chargeRequestSuccess(*host);
  EXPECT_EQ(1U, host->stats().rqTotal().value());
  EXPECT_EQ(1U, host->stats().rq_active_.value());
  EXPECT_EQ(1U, host->stats().rqSuccess().value());
  EXPECT_EQ(0U, host->stats().rqError().value());
  EXPECT_EQ(mark_expected, host_load_updates.take());

  HostUtility::chargeRequestError(*host);
  EXPECT_EQ(1U, host->stats().rqTotal().value());
  EXPECT_EQ(1U, host->stats().rq_active_.value());
  EXPECT_EQ(1U, host->stats().rqSuccess().value());
  EXPECT_EQ(1U, host->stats().rqError().value());
  EXPECT_EQ(mark_expected, host_load_updates.take());
}

// Verify that latchRequestIssued/Success/Error return and clear the pending counter deltas without
// marking ClusterInfo::hostLoadUpdates().
TEST_P(HostUtilityLoadStatsTest, LatchRequestStatsDoesNotMarkHostLoadUpdates) {
  auto cluster = std::make_shared<NiceMock<MockClusterInfo>>();
  HostSharedPtr host = makeTestHost(cluster, "tcp://127.0.0.1:80");
  HostLoadUpdates& host_load_updates = cluster->host_load_updates_;

  HostUtility::chargeRequestIssued(*host);
  HostUtility::chargeRequestIssued(*host);
  HostUtility::chargeRequestSuccess(*host);
  HostUtility::chargeRequestError(*host);
  HostUtility::chargeRequestError(*host);
  HostUtility::chargeRequestError(*host);
  host_load_updates.take();

  EXPECT_EQ(2U, HostUtility::latchRequestIssued(*host));
  EXPECT_EQ(1U, HostUtility::latchRequestSuccess(*host));
  EXPECT_EQ(3U, HostUtility::latchRequestError(*host));
  EXPECT_FALSE(host_load_updates.take());

  // Latching again returns 0 while leaving total counter values intact.
  EXPECT_EQ(0U, HostUtility::latchRequestIssued(*host));
  EXPECT_EQ(0U, HostUtility::latchRequestSuccess(*host));
  EXPECT_EQ(0U, HostUtility::latchRequestError(*host));
  EXPECT_EQ(2U, host->stats().rqTotal().value());
  EXPECT_EQ(1U, host->stats().rqSuccess().value());
  EXPECT_EQ(3U, host->stats().rqError().value());
  EXPECT_FALSE(host_load_updates.take());
}

// ORCA load reports and upstream request outcomes each reach only the LB policy data entries that
// opt into them.
TEST(HostUtilityTest, LbPolicyDataReceivesOnlyWhatItOptsInto) {
  NiceMock<MockHostDescription> host;
  auto orca_only = std::make_unique<MockHostLbPolicyData>(/*receives_orca_load_report=*/true,
                                                          /*receives_upstream_request_outcome=*/false);
  auto outcome_only = std::make_unique<MockHostLbPolicyData>(
      /*receives_orca_load_report=*/false, /*receives_upstream_request_outcome=*/true);
  auto both = std::make_unique<MockHostLbPolicyData>(/*receives_orca_load_report=*/true,
                                                     /*receives_upstream_request_outcome=*/true);
  MockHostLbPolicyData* orca_only_ptr = orca_only.get();
  MockHostLbPolicyData* outcome_only_ptr = outcome_only.get();
  MockHostLbPolicyData* both_ptr = both.get();
  host.addLbPolicyData(std::move(orca_only));
  host.addLbPolicyData(std::move(outcome_only));
  host.addLbPolicyData(std::move(both));

  std::vector<HostLbPolicyData*> orca_recipients;
  HostUtility::forEachOrcaLoadReportRecipient(
      host, [&orca_recipients](HostLbPolicyData& data) { orca_recipients.push_back(&data); });
  EXPECT_EQ((std::vector<HostLbPolicyData*>{orca_only_ptr, both_ptr}), orca_recipients);

  EXPECT_CALL(*orca_only_ptr, onUpstreamRequestOutcome(_)).Times(0);
  for (MockHostLbPolicyData* data : {outcome_only_ptr, both_ptr}) {
    EXPECT_CALL(*data, onUpstreamRequestOutcome(_))
        .WillOnce([](const UpstreamRequestOutcome& outcome) {
          EXPECT_EQ(std::optional<uint64_t>(204), outcome.response_code);
          EXPECT_EQ(std::chrono::milliseconds(3), outcome.latency);
        });
  }
  HostUtility::reportUpstreamRequestOutcome(host, {204, std::chrono::milliseconds(3)});
  EXPECT_TRUE(HostUtility::receivesUpstreamRequestOutcome(host));

  NiceMock<MockHostDescription> orca_only_host;
  orca_only_host.addLbPolicyData(std::make_unique<MockHostLbPolicyData>(
      /*receives_orca_load_report=*/true, /*receives_upstream_request_outcome=*/false));
  EXPECT_FALSE(HostUtility::receivesUpstreamRequestOutcome(orca_only_host));
}

} // namespace
} // namespace Upstream
} // namespace Envoy

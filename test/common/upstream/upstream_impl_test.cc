#include <chrono>
#include <cstdint>
#include <limits>
#include <list>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "envoy/api/api.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/cluster/v3/cluster.pb.validate.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/core/v3/health_check.pb.h"
#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/http/client_codec_factory.h"
#include "envoy/http/codec.h"
#include "envoy/network/address.h"
#include "envoy/router/router.h"
#include "envoy/stats/scope.h"
#include "envoy/upstream/cluster_manager.h"
#include "envoy/upstream/health_check_host_monitor.h"
#include "envoy/upstream/upstream.h"

#include "source/common/common/hash.h"
#include "source/common/config/metadata.h"
#include "source/common/conn_pool/pending_stream.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/resolver_impl.h"
#include "source/common/network/socket_option_impl.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/common/network/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/common/queue_policy/fifo_queue_policy.h"
#include "source/common/queue_policy/queue_policy_base.h"
#include "source/common/singleton/manager_impl.h"
#include "source/common/upstream/host_lookup_map.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/extensions/clusters/common/dns_cluster_backcompat.h"
#include "source/extensions/clusters/dns/dns_cluster.h"
#include "source/extensions/clusters/static/static_cluster.h"
#include "source/extensions/load_balancing_policies/least_request/config.h"
#include "source/extensions/load_balancing_policies/round_robin/config.h"
#include "source/server/transport_socket_config_impl.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/common/upstream/snapshot_host_set.h"
#include "test/common/upstream/test_local_address_selector.h"
#include "test/common/upstream/utility.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/admin.h"
#include "test/mocks/server/options.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/health_checker.h"
#include "test/mocks/upstream/host.h"
#include "test/mocks/upstream/load_balancer_context.h"
#include "test/mocks/upstream/priority_set.h"
#include "test/mocks/upstream/thread_aware_load_balancer.h"
#include "test/mocks/upstream/transport_socket_match.h"
#include "test/mocks/upstream/typed_load_balancer_factory.h"
#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/status/status.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::Envoy::StatusHelpers::HasStatus;
using testing::_;
using testing::AnyNumber;
using testing::ContainerEq;
using testing::MockFunction;
using testing::NiceMock;
using testing::Return;
using testing::ReturnPointee;
using testing::ReturnRef;

using testing::Contains;
using testing::Key;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Upstream {

using MockInitializeCallback = MockFunction<absl::Status()>;
using MockPriorityUpdateCallback =
    MockFunction<absl::Status(uint32_t, const HostVector&, const HostVector&)>;

class UpstreamImplTestBase {
protected:
  UpstreamImplTestBase() { ON_CALL(server_context_, api()).WillByDefault(ReturnRef(*api_)); }
  std::shared_ptr<StaticClusterImpl>
  createCluster(const envoy::config::cluster::v3::Cluster& cluster,
                ClusterFactoryContext& context) {
    StaticClusterFactory factory;
    auto status_or_cluster = factory.createClusterImpl(cluster, context);
    THROW_IF_NOT_OK_REF(status_or_cluster.status());
    return std::dynamic_pointer_cast<StaticClusterImpl>(status_or_cluster->first);
  }

  absl::StatusOr<std::shared_ptr<ClusterImplBase>>
  createStrictDnsCluster(const envoy::config::cluster::v3::Cluster& cluster_config,
                         ClusterFactoryContext& factory_context,
                         std::shared_ptr<Network::DnsResolver> dns_resolver) {
    ClusterFactoryContextImpl::LazyCreateDnsResolver resolver_fn = [&]() { return dns_resolver; };
    auto status_or_cluster =
        ClusterFactoryImplBase::create(cluster_config, factory_context.serverFactoryContext(),
                                       resolver_fn, nullptr, factory_context.addedViaApi());

    if (!status_or_cluster.ok()) {
      return status_or_cluster.status();
    }
    return (std::dynamic_pointer_cast<ClusterImplBase>(status_or_cluster->first));
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  Stats::TestUtil::TestStore& stats_ = server_context_.store_;
  NiceMock<Random::MockRandomGenerator> random_;
  Api::ApiPtr api_ = Api::createApiForTest(stats_, random_);
  NiceMock<Runtime::MockLoader>& runtime_ = server_context_.runtime_loader_;
};

namespace {

std::list<std::string> hostListToAddresses(const HostVector& hosts) {
  std::list<std::string> addresses;
  for (const HostSharedPtr& host : hosts) {
    addresses.push_back(host->address()->asString());
  }

  return addresses;
}

struct ResolverData {
  ResolverData(Network::MockDnsResolver& dns_resolver, Event::MockDispatcher& dispatcher) {
    timer_ = new Event::MockTimer(&dispatcher);
    expectResolve(dns_resolver);
  }

  void expectResolve(Network::MockDnsResolver& dns_resolver) {
    EXPECT_CALL(dns_resolver, resolve(_, _, _))
        .WillOnce([&](const std::string&, Network::DnsLookupFamily,
                      Network::DnsResolver::ResolveCb cb) -> Network::ActiveDnsQuery* {
          dns_callback_ = cb;
          return &active_dns_query_;
        })
        .RetiresOnSaturation();
  }

  Event::MockTimer* timer_;
  Network::DnsResolver::ResolveCb dns_callback_;
  Network::MockActiveDnsQuery active_dns_query_;
};

using StrictDnsConfigTuple =
    std::tuple<std::string, Network::DnsLookupFamily, std::list<std::string>, std::string>;
std::vector<StrictDnsConfigTuple> generateStrictDnsParams() {
  std::vector<StrictDnsConfigTuple> dns_config;
  {
    std::string family_yaml("");
    Network::DnsLookupFamily family(Network::DnsLookupFamily::Auto);
    std::list<std::string> dns_response{"127.0.0.1", "127.0.0.2"};
    dns_config.push_back(std::make_tuple(family_yaml, family, dns_response, "true"));
    dns_config.push_back(std::make_tuple(family_yaml, family, dns_response, "false"));
  }
  {
    std::string family_yaml(R"EOF(dns_lookup_family: v4_only
                            )EOF");
    Network::DnsLookupFamily family(Network::DnsLookupFamily::V4Only);
    std::list<std::string> dns_response{"127.0.0.1", "127.0.0.2"};
    dns_config.push_back(std::make_tuple(family_yaml, family, dns_response, "true"));
    dns_config.push_back(std::make_tuple(family_yaml, family, dns_response, "false"));
  }
  {
    std::string family_yaml(R"EOF(dns_lookup_family: v6_only
                            )EOF");
    Network::DnsLookupFamily family(Network::DnsLookupFamily::V6Only);
    std::list<std::string> dns_response{"::1", "::2"};
    dns_config.push_back(std::make_tuple(family_yaml, family, dns_response, "true"));
    dns_config.push_back(std::make_tuple(family_yaml, family, dns_response, "false"));
  }
  {
    std::string family_yaml(R"EOF(dns_lookup_family: auto
                            )EOF");
    Network::DnsLookupFamily family(Network::DnsLookupFamily::Auto);
    std::list<std::string> dns_response{"127.0.0.1", "127.0.0.2"};
    dns_config.push_back(std::make_tuple(family_yaml, family, dns_response, "true"));
    dns_config.push_back(std::make_tuple(family_yaml, family, dns_response, "false"));
  }
  return dns_config;
}

class StrictDnsParamTest : public testing::TestWithParam<StrictDnsConfigTuple>,
                           public UpstreamImplTestBase {
public:
  void dropOverloadRuntimeTest(uint64_t numerator, float drop_ratio) {
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues(
        {{"envoy.reloadable_features.enable_new_dns_implementation", std::get<3>(GetParam())}});
    auto dns_resolver = std::make_shared<NiceMock<Network::MockDnsResolver>>();
    const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: strict_dns
    )EOF" + std::get<0>(GetParam()) +
                             R"EOF(
    lb_policy: round_robin
    load_assignment:
        policy:
          drop_overloads:
            category: test
            drop_percentage:
              numerator: 50
              denominator: HUNDRED
    )EOF";

    EXPECT_CALL(runtime_.snapshot_, getInteger(_, _)).WillRepeatedly(Return(numerator));
    envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    if (numerator <= 100) {
      auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver);
      EXPECT_EQ(drop_ratio, cluster->dropOverload().value());
    } else {
      EXPECT_EQ(
          createStrictDnsCluster(cluster_config, factory_context, dns_resolver).status().message(),
          fmt::format("load_balancing_policy.drop_overload_limit runtime key config {} is invalid. "
                      "The valid range is 0~100",
                      numerator));
    }
  }
};

INSTANTIATE_TEST_SUITE_P(DnsParam, StrictDnsParamTest,
                         testing::ValuesIn(generateStrictDnsParams()));

TEST_P(StrictDnsParamTest, ImmediateResolve) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", std::get<3>(GetParam())}});
  auto dns_resolver = std::make_shared<NiceMock<Network::MockDnsResolver>>();
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: strict_dns
    )EOF" + std::get<0>(GetParam()) +
                           R"EOF(
    lb_policy: round_robin
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF";
  EXPECT_CALL(*dns_resolver, resolve("foo.bar.com", std::get<1>(GetParam()), _))
      .WillOnce([&](const std::string&, Network::DnsLookupFamily,
                    Network::DnsResolver::ResolveCb cb) -> Network::ActiveDnsQuery* {
        cb(Network::DnsResolver::ResolutionStatus::Completed, "",
           TestUtility::makeDnsResponse(std::get<2>(GetParam())));
        return nullptr;
      });
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver);

  {
    MockInitializeCallback initialize_cb;
    EXPECT_CALL(initialize_cb, Call).WillOnce(Return(absl::OkStatus()));
    cluster->initialize(initialize_cb.AsStdFunction());
    // initialize_cb going out of scope ensures it was called here.
  }
  EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
}

TEST_P(StrictDnsParamTest, DropOverLoadConfigTestBasicMillion) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", std::get<3>(GetParam())}});
  auto dns_resolver = std::make_shared<NiceMock<Network::MockDnsResolver>>();
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: strict_dns
    )EOF" + std::get<0>(GetParam()) +
                           R"EOF(
    lb_policy: round_robin
    load_assignment:
        policy:
          drop_overloads:
            category: test
            drop_percentage:
              numerator: 35
              denominator: MILLION
  )EOF";
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver);
  EXPECT_EQ(0.000035f, cluster->dropOverload().value());
  EXPECT_EQ("test", cluster->dropCategory());
}

TEST_P(StrictDnsParamTest, DropOverLoadConfigTestBasicTenThousand) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", std::get<3>(GetParam())}});
  auto dns_resolver = std::make_shared<NiceMock<Network::MockDnsResolver>>();
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: strict_dns
    )EOF" + std::get<0>(GetParam()) +
                           R"EOF(
    lb_policy: round_robin
    load_assignment:
        policy:
          drop_overloads:
            category: foo
            drop_percentage:
              numerator: 1000
              denominator: TEN_THOUSAND
  )EOF";
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver);
  EXPECT_EQ(0.1f, cluster->dropOverload().value());
  EXPECT_EQ("foo", cluster->dropCategory());
}

TEST_P(StrictDnsParamTest, DropOverLoadConfigTestBadDenominator) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", std::get<3>(GetParam())}});
  auto dns_resolver = std::make_shared<NiceMock<Network::MockDnsResolver>>();
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: strict_dns
    )EOF" + std::get<0>(GetParam()) +
                           R"EOF(
    lb_policy: round_robin
    load_assignment:
        policy:
          drop_overloads:
            category: test
            drop_percentage:
              numerator: 35
              denominator: 4
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  EXPECT_EQ(
      createStrictDnsCluster(cluster_config, factory_context, dns_resolver).status().message(),
      "Cluster drop_overloads config denominator setting is invalid : 4. Valid range 0~2.");
}

TEST_P(StrictDnsParamTest, DropOverLoadConfigTestBadNumerator) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", std::get<3>(GetParam())}});
  auto dns_resolver = std::make_shared<NiceMock<Network::MockDnsResolver>>();
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: strict_dns
    )EOF" + std::get<0>(GetParam()) +
                           R"EOF(
    lb_policy: round_robin
    load_assignment:
        policy:
          drop_overloads:
            category: test
            drop_percentage:
              numerator: 200
              denominator: HUNDRED
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  EXPECT_EQ(
      createStrictDnsCluster(cluster_config, factory_context, dns_resolver).status().message(),
      "Cluster drop_overloads config is invalid. drop_ratio=2(Numerator 200 / Denominator 100). "
      "The valid range is 0~1.");
}

TEST_P(StrictDnsParamTest, DropOverLoadConfigTestMultipleCategory) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", std::get<3>(GetParam())}});
  auto dns_resolver = std::make_shared<NiceMock<Network::MockDnsResolver>>();
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: strict_dns
    )EOF" + std::get<0>(GetParam()) +
                           R"EOF(
    lb_policy: round_robin
    load_assignment:
        policy:
          drop_overloads:
            - category: foo
              drop_percentage:
                numerator: 35
            - category: bar
              drop_percentage:
                numerator: 10
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  EXPECT_EQ(
      createStrictDnsCluster(cluster_config, factory_context, dns_resolver).status().message(),
      "Cluster drop_overloads config has 2 categories. Envoy only support one.");
}

// Drop overload runtime key configuration test
TEST_P(StrictDnsParamTest, DropOverLoadRuntimeOverrideSmall) { dropOverloadRuntimeTest(10, 0.1); }

TEST_P(StrictDnsParamTest, DropOverLoadRuntimeOverrideLarge) { dropOverloadRuntimeTest(80, 0.5); }

// Edge condition test
TEST_P(StrictDnsParamTest, DropOverLoadRuntimeOverrideLowerBound) { dropOverloadRuntimeTest(0, 0); }

TEST_P(StrictDnsParamTest, DropOverLoadRuntimeOverrideUpperBound) {
  dropOverloadRuntimeTest(100, 0.5);
}

// Error configuration test
TEST_P(StrictDnsParamTest, DropOverLoadRuntimeOverrideTooLarge) {
  dropOverloadRuntimeTest(150, 0.5);
}

class StrictDnsClusterImplTest : public testing::Test, public UpstreamImplTestBase {
protected:
  std::shared_ptr<Network::MockDnsResolver> dns_resolver_ =
      std::make_shared<Network::MockDnsResolver>();
};

class StrictDnsClusterImplParamTest : public StrictDnsClusterImplTest,
                                      public testing::WithParamInterface<const char*> {
public:
  TestScopedRuntime scoped_runtime;
};

INSTANTIATE_TEST_SUITE_P(DnsImplementations, StrictDnsClusterImplParamTest,
                         testing::ValuesIn({"true", "false"}));

TEST_P(StrictDnsClusterImplParamTest, ZeroHostsIsInializedImmediately) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
      endpoints:
      - lb_endpoints:
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);

  {
    MockInitializeCallback initialize_cb;
    EXPECT_CALL(initialize_cb, Call).WillOnce(Return(absl::OkStatus()));
    cluster->initialize(initialize_cb.AsStdFunction());
    // initialize_cb going out of scope ensures it was called here.
  }
  EXPECT_EQ(0UL, cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
}

// Resolve zero hosts, while using health checking.
TEST_P(StrictDnsClusterImplParamTest, ZeroHostsHealthChecker) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF";

  ResolverData resolver(*dns_resolver_, server_context_.dispatcher_);
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);
  std::shared_ptr<MockHealthChecker> health_checker(new MockHealthChecker());
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_));
  cluster->setHealthChecker(health_checker);

  MockInitializeCallback initialize_cb;
  cluster->initialize(initialize_cb.AsStdFunction());

  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_));
  // We expect initialize_cb to only be called on resolve, not during initialize.
  EXPECT_CALL(initialize_cb, Call).WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(*resolver.timer_, enableTimer(_, _));
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "", {});
  EXPECT_EQ(0UL, cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
}

// A replacement cluster shares its membership gauges with the cluster it replaces. If its first
// DNS lookup fails, it goes active with no hosts and must report zero, not the old cluster's count.
TEST_P(StrictDnsClusterImplParamTest, ReplacementClusterResetsMembershipStatsOnFailedLookup) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF";
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  // The original cluster resolves one host.
  ResolverData old_resolver(*dns_resolver_, server_context_.dispatcher_);
  auto old_cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);
  MockInitializeCallback old_initialize_cb;
  EXPECT_CALL(old_initialize_cb, Call).WillOnce(Return(absl::OkStatus()));
  old_cluster->initialize(old_initialize_cb.AsStdFunction());
  EXPECT_CALL(*old_resolver.timer_, enableTimer(_, _));
  old_resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                             TestUtility::makeDnsResponse({"127.0.0.1"}));
  EXPECT_EQ(1UL, old_cluster->info()->endpointStats().membership_total_.value());
  EXPECT_EQ(1UL, old_cluster->info()->endpointStats().membership_healthy_.value());

  // The replacement cluster sees the old cluster's values while it warms.
  ResolverData new_resolver(*dns_resolver_, server_context_.dispatcher_);
  auto new_cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);
  EXPECT_EQ(1UL, new_cluster->info()->endpointStats().membership_total_.value());
  MockInitializeCallback new_initialize_cb;
  new_cluster->initialize(new_initialize_cb.AsStdFunction());

  // Its first lookup fails, so it goes active with no hosts and the gauges drop to zero.
  EXPECT_CALL(new_initialize_cb, Call).WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(*new_resolver.timer_, enableTimer(_, _));
  new_resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Failure, "", {});
  EXPECT_EQ(0UL, new_cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0UL, new_cluster->info()->endpointStats().membership_total_.value());
  EXPECT_EQ(0UL, new_cluster->info()->endpointStats().membership_healthy_.value());
}

TEST_P(StrictDnsClusterImplParamTest, DontWaitForDNSOnInit) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});
  ResolverData resolver(*dns_resolver_, server_context_.dispatcher_);

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    dns_refresh_rate: 4s
    dns_failure_refresh_rate:
      base_interval: 7s
      max_interval: 10s
    wait_for_warm_on_init: false
    load_assignment:
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: foo.com
                port_value: 443
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);
  {
    MockInitializeCallback initialize_cb;
    EXPECT_CALL(initialize_cb, Call).WillOnce(Return(absl::OkStatus()));
    cluster->initialize(initialize_cb.AsStdFunction());
    // initialize_cb going out of scope validates that it was called here.
  }

  MockPriorityUpdateCallback priority_update_cb;
  auto priority_update_handle =
      cluster->prioritySet().addPriorityUpdateCb(priority_update_cb.AsStdFunction());

  EXPECT_CALL(*resolver.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                         TestUtility::makeDnsResponse({"127.0.0.2", "127.0.0.1"}));
}

TEST_P(StrictDnsClusterImplParamTest, Basic) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});
  // gmock matches in LIFO order which is why these are swapped.
  ResolverData resolver2(*dns_resolver_, server_context_.dispatcher_);
  ResolverData resolver1(*dns_resolver_, server_context_.dispatcher_);

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: strict_dns
    dns_refresh_rate: 4s
    dns_failure_refresh_rate:
      base_interval: 7s
      max_interval: 10s
    lb_policy: round_robin
    circuit_breakers:
      thresholds:
      - priority: DEFAULT
        max_connections: 43
        max_pending_requests: 57
        max_requests: 50
        max_retries: 10
      - priority: HIGH
        max_connections: 1
        max_pending_requests: 2
        max_requests: 3
        max_retries: 4
      per_host_thresholds:
      - priority: DEFAULT
        max_connections: 1
      - priority: HIGH
        max_connections: 990
    max_requests_per_connection: 3
    protocol_selection: USE_DOWNSTREAM_PROTOCOL
    http2_protocol_options:
      hpack_table_size: 0
    http_protocol_options:
      header_key_format:
        proper_case_words: {}
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: localhost1
                    port_value: 11001
            - endpoint:
                hostname: foo
                address:
                  socket_address:
                    address: localhost2
                    port_value: 11002
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);

  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.default.max_connections", 43))
      .Times(AnyNumber());
  EXPECT_EQ(43U, cluster->info()->resourceManager(ResourcePriority::Default).connections().max());
  EXPECT_CALL(runtime_.snapshot_,
              getInteger("circuit_breakers.name.default.max_pending_requests", 57));
  EXPECT_EQ(57U,
            cluster->info()->resourceManager(ResourcePriority::Default).pendingRequests().max());
  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.default.max_requests", 50));
  EXPECT_EQ(50U, cluster->info()->resourceManager(ResourcePriority::Default).requests().max());
  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.default.max_retries", 10));
  EXPECT_EQ(10U, cluster->info()->resourceManager(ResourcePriority::Default).retries().max());
  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.high.max_connections", 1));
  EXPECT_EQ(1U, cluster->info()->resourceManager(ResourcePriority::High).connections().max());
  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.high.max_pending_requests", 2));
  EXPECT_EQ(2U, cluster->info()->resourceManager(ResourcePriority::High).pendingRequests().max());
  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.high.max_requests", 3));
  EXPECT_EQ(3U, cluster->info()->resourceManager(ResourcePriority::High).requests().max());
  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.high.max_retries", 4));
  EXPECT_EQ(4U, cluster->info()->resourceManager(ResourcePriority::High).retries().max());
  EXPECT_EQ(3U, cluster->info()->maxRequestsPerConnection());
  EXPECT_EQ(0U, cluster->info()->httpProtocolOptions().http2Options().hpack_table_size().value());
  EXPECT_EQ(Http::Http1Settings::HeaderKeyFormat::ProperCase,
            cluster->info()->httpProtocolOptions().http1Settings().header_key_format_);
  EXPECT_EQ(1U,
            cluster->info()->resourceManager(ResourcePriority::Default).maxConnectionsPerHost());
  EXPECT_EQ(990U, cluster->info()->resourceManager(ResourcePriority::High).maxConnectionsPerHost());

  cluster->info()->trafficStats()->upstream_rq_total_.inc();
  EXPECT_EQ(1UL, stats_.counter("cluster.name.upstream_rq_total").value());

  EXPECT_CALL(runtime_.snapshot_, featureEnabled("upstream.maintenance_mode.name", 0));
  EXPECT_FALSE(cluster->info()->maintenanceMode());

  MockPriorityUpdateCallback priority_update_cb;
  auto priority_update_handle =
      cluster->prioritySet().addPriorityUpdateCb(priority_update_cb.AsStdFunction());

  cluster->initialize([] { return absl::OkStatus(); });

  resolver1.expectResolve(*dns_resolver_);
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"127.0.0.1", "127.0.0.2"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.1:11001", "127.0.0.2:11001"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));
  EXPECT_EQ("localhost1", cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->hostname());
  EXPECT_EQ("localhost1", cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->hostname());

  resolver1.expectResolve(*dns_resolver_);
  resolver1.timer_->invokeCallback();
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"127.0.0.2", "127.0.0.1"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.1:11001", "127.0.0.2:11001"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));

  resolver1.expectResolve(*dns_resolver_);
  resolver1.timer_->invokeCallback();
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"127.0.0.2", "127.0.0.1"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.1:11001", "127.0.0.2:11001"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));

  resolver1.timer_->invokeCallback();
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"127.0.0.3"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.3:11001"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));

  // Make sure we de-dup the same address.
  EXPECT_CALL(*resolver2.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver2.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"10.0.0.1", "10.0.0.1"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.3:11001", "10.0.0.1:11002"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));
  EXPECT_EQ("localhost1", cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->hostname());
  EXPECT_EQ("foo", cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->hostname());

  EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());

  for (const HostSharedPtr& host : cluster->prioritySet().hostSetsPerPriority()[0]->hosts()) {
    EXPECT_EQ(cluster->info().get(), &host->cluster());
  }

  // Empty response. With successful but empty response the host list deletes the address.
  resolver1.expectResolve(*dns_resolver_);
  resolver1.timer_->invokeCallback();
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({}));
  EXPECT_THAT(
      std::list<std::string>({"10.0.0.1:11002"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));

  // Empty response. With failing but empty response the host list does not delete the address.
  ON_CALL(random_, random()).WillByDefault(Return(8000));
  resolver2.expectResolve(*dns_resolver_);
  resolver2.timer_->invokeCallback();
  EXPECT_CALL(*resolver2.timer_, enableTimer(std::chrono::milliseconds(1000), _));
  resolver2.dns_callback_(Network::DnsResolver::ResolutionStatus::Failure, "",
                          TestUtility::makeDnsResponse({}));
  EXPECT_THAT(
      std::list<std::string>({"10.0.0.1:11002"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));

  // Make sure we cancel.
  resolver1.expectResolve(*dns_resolver_);
  resolver1.timer_->invokeCallback();
  resolver2.expectResolve(*dns_resolver_);
  resolver2.timer_->invokeCallback();

  EXPECT_CALL(resolver1.active_dns_query_,
              cancel(Network::ActiveDnsQuery::CancelReason::QueryAbandoned));
  EXPECT_CALL(resolver2.active_dns_query_,
              cancel(Network::ActiveDnsQuery::CancelReason::QueryAbandoned));

  // Test per host connection limits: as it's set to 1, the host can create connections initially.
  auto& host = cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0];
  EXPECT_TRUE(host->canCreateConnection(ResourcePriority::Default));
  // If one connection exists to that host, canCreateConnection will fail.
  host->stats().cx_active_.inc();
  EXPECT_FALSE(host->canCreateConnection(ResourcePriority::Default));
}

// Verifies that host removal works correctly when hosts are being health checked
// but the cluster is configured to always remove hosts
TEST_P(StrictDnsClusterImplParamTest, HostRemovalActiveHealthSkipped) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    ignore_health_on_host_removal: true
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF";

  ResolverData resolver(*dns_resolver_, server_context_.dispatcher_);
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);

  std::shared_ptr<MockHealthChecker> health_checker(new MockHealthChecker());
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_));
  cluster->setHealthChecker(health_checker);
  cluster->initialize([&]() -> absl::Status { return absl::OkStatus(); });

  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_));
  EXPECT_CALL(*resolver.timer_, enableTimer(_, _)).Times(2);
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                         TestUtility::makeDnsResponse({"127.0.0.1", "127.0.0.2"}));

  // Verify that both endpoints are initially marked with FAILED_ACTIVE_HC, then
  // clear the flag to simulate that these endpoints have been successfully health
  // checked.
  {
    const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(2UL, hosts.size());

    for (const auto& host : hosts) {
      EXPECT_TRUE(host->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
      host->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
      host->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
    }
  }

  // Re-resolve the DNS name with only one record
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                         TestUtility::makeDnsResponse({"127.0.0.1"}));

  const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(1UL, hosts.size());
}

// Verify that a host is not removed if it is removed from DNS but still passing active health
// checking.
TEST_P(StrictDnsClusterImplParamTest, HostRemovalAfterHcFail) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF";

  ResolverData resolver(*dns_resolver_, server_context_.dispatcher_);
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);

  std::shared_ptr<MockHealthChecker> health_checker(new MockHealthChecker());
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_));
  cluster->setHealthChecker(health_checker);

  MockInitializeCallback initialize_cb;
  cluster->initialize(initialize_cb.AsStdFunction());

  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_));
  EXPECT_CALL(*resolver.timer_, enableTimer(_, _)).Times(2);
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                         TestUtility::makeDnsResponse({"127.0.0.1", "127.0.0.2"}));

  // Verify that both endpoints are initially marked with FAILED_ACTIVE_HC, then
  // clear the flag to simulate that these endpoints have been successfully health
  // checked.
  {
    const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(2UL, hosts.size());

    for (size_t i = 0; i < 2; ++i) {
      EXPECT_TRUE(hosts[i]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
      hosts[i]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
      hosts[i]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
      if (i == 1) {
        // We only expect initialize_cb to be called on the second time around this loop.
        EXPECT_CALL(initialize_cb, Call).WillOnce(Return(absl::OkStatus()));
      }
      health_checker->runCallbacks(hosts[i], HealthTransition::Changed, HealthState::Healthy);
    }
  }

  // Re-resolve the DNS name with only one record, we should still have 2 hosts.
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                         TestUtility::makeDnsResponse({"127.0.0.1"}));

  {
    const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(2UL, hosts.size());
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
    EXPECT_TRUE(hosts[1]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));

    hosts[1]->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
    health_checker->runCallbacks(hosts[1], HealthTransition::Changed, HealthState::Unhealthy);
  }

  // Unlike EDS we will not remove if HC is failing but will wait until the next polling interval.
  // This may change in the future.
  {
    const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(2UL, hosts.size());
  }
}

TEST_P(StrictDnsClusterImplParamTest, HostUpdateWithDisabledACEndpoint) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
                health_check_config:
                  disable_active_health_check: true
  )EOF";

  ResolverData resolver(*dns_resolver_, server_context_.dispatcher_);
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);

  std::shared_ptr<MockHealthChecker> health_checker(new MockHealthChecker());
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_));
  cluster->setHealthChecker(health_checker);
  MockInitializeCallback initialize_cb;
  cluster->initialize(initialize_cb.AsStdFunction());
  // initialize_cb should only be called during dns_callback_;
  EXPECT_CALL(initialize_cb, Call).WillOnce(Return(absl::OkStatus()));

  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_));
  EXPECT_CALL(*resolver.timer_, enableTimer(_, _)).Times(2);
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                         TestUtility::makeDnsResponse({"127.0.0.1", "127.0.0.2"}));

  {
    const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(2UL, hosts.size());
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[1]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));

    EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
    EXPECT_EQ(2UL, cluster->info()->endpointStats().membership_healthy_.value());
    EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_degraded_.value());
  }

  // Re-resolve the DNS name with only one record, we should have 1 host.
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                         TestUtility::makeDnsResponse({"127.0.0.1"}));

  {
    const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(1UL, hosts.size());
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
    EXPECT_EQ(1UL, cluster->info()->endpointStats().membership_healthy_.value());
    EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_degraded_.value());
  }
}

TEST_P(StrictDnsClusterImplParamTest, LoadAssignmentBasic) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  // gmock matches in LIFO order which is why these are swapped.
  ResolverData resolver3(*dns_resolver_, server_context_.dispatcher_);
  ResolverData resolver2(*dns_resolver_, server_context_.dispatcher_);
  ResolverData resolver1(*dns_resolver_, server_context_.dispatcher_);

  const std::string yaml = R"EOF(
    name: name
    type: STRICT_DNS

    dns_lookup_family: V4_ONLY
    connect_timeout: 0.25s
    dns_refresh_rate: 4s
    dns_failure_refresh_rate:
      base_interval: 7s
      max_interval: 10s

    lb_policy: ROUND_ROBIN

    circuit_breakers:
      thresholds:
      - priority: DEFAULT
        max_connections: 43
        max_pending_requests: 57
        max_requests: 50
        max_retries: 10
      - priority: HIGH
        max_connections: 1
        max_pending_requests: 2
        max_requests: 3
        max_retries: 4

    max_requests_per_connection: 3

    http2_protocol_options:
      hpack_table_size: 0

    load_assignment:
      policy:
        weighted_priority_health: true
        overprovisioning_factor: 100
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: localhost1
                port_value: 11001
            health_check_config:
              port_value: 8000
          health_status: DEGRADED
        - endpoint:
            address:
              socket_address:
                address: localhost2
                port_value: 11002
            health_check_config:
              port_value: 8000
        - endpoint:
            address:
              socket_address:
                address: localhost3
                port_value: 11002
            health_check_config:
              port_value: 8000
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);

  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.default.max_connections", 43));
  EXPECT_EQ(43U, cluster->info()->resourceManager(ResourcePriority::Default).connections().max());
  EXPECT_CALL(runtime_.snapshot_,
              getInteger("circuit_breakers.name.default.max_pending_requests", 57));
  EXPECT_EQ(57U,
            cluster->info()->resourceManager(ResourcePriority::Default).pendingRequests().max());
  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.default.max_requests", 50));
  EXPECT_EQ(50U, cluster->info()->resourceManager(ResourcePriority::Default).requests().max());
  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.default.max_retries", 10));
  EXPECT_EQ(10U, cluster->info()->resourceManager(ResourcePriority::Default).retries().max());
  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.high.max_connections", 1));
  EXPECT_EQ(1U, cluster->info()->resourceManager(ResourcePriority::High).connections().max());
  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.high.max_pending_requests", 2));
  EXPECT_EQ(2U, cluster->info()->resourceManager(ResourcePriority::High).pendingRequests().max());
  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.high.max_requests", 3));
  EXPECT_EQ(3U, cluster->info()->resourceManager(ResourcePriority::High).requests().max());
  EXPECT_CALL(runtime_.snapshot_, getInteger("circuit_breakers.name.high.max_retries", 4));
  EXPECT_EQ(4U, cluster->info()->resourceManager(ResourcePriority::High).retries().max());
  EXPECT_EQ(3U, cluster->info()->maxRequestsPerConnection());
  EXPECT_EQ(0U, cluster->info()->httpProtocolOptions().http2Options().hpack_table_size().value());

  cluster->info()->trafficStats()->upstream_rq_total_.inc();
  EXPECT_EQ(1UL, stats_.counter("cluster.name.upstream_rq_total").value());

  EXPECT_CALL(runtime_.snapshot_, featureEnabled("upstream.maintenance_mode.name", 0));
  EXPECT_FALSE(cluster->info()->maintenanceMode());

  MockPriorityUpdateCallback priority_update_cb;
  auto priority_update_handle =
      cluster->prioritySet().addPriorityUpdateCb(priority_update_cb.AsStdFunction());

  cluster->initialize([] { return absl::OkStatus(); });

  resolver1.expectResolve(*dns_resolver_);
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"127.0.0.1", "127.0.0.2"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.1:11001", "127.0.0.2:11001"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));
  EXPECT_EQ("localhost1", cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->hostname());
  EXPECT_EQ("localhost1", cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->hostname());
  EXPECT_TRUE(cluster->prioritySet().hostSetsPerPriority()[0]->weightedPriorityHealth());
  EXPECT_EQ(100, cluster->prioritySet().hostSetsPerPriority()[0]->overprovisioningFactor());
  EXPECT_EQ(Host::Health::Degraded,
            cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->coarseHealth());
  EXPECT_EQ(Host::Health::Degraded,
            cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->coarseHealth());

  // This is the first time we received an update for localhost1, we expect to rebuild.
  EXPECT_EQ(0UL, stats_.counter("cluster.name.update_no_rebuild").value());

  resolver1.expectResolve(*dns_resolver_);
  resolver1.timer_->invokeCallback();
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"127.0.0.2", "127.0.0.1"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.1:11001", "127.0.0.2:11001"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));
  EXPECT_TRUE(cluster->prioritySet().hostSetsPerPriority()[0]->weightedPriorityHealth());
  EXPECT_EQ(100, cluster->prioritySet().hostSetsPerPriority()[0]->overprovisioningFactor());

  // Since no change for localhost1, we expect no rebuild.
  EXPECT_EQ(1UL, stats_.counter("cluster.name.update_no_rebuild").value());

  resolver1.expectResolve(*dns_resolver_);
  resolver1.timer_->invokeCallback();
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"127.0.0.2", "127.0.0.1"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.1:11001", "127.0.0.2:11001"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));
  EXPECT_TRUE(cluster->prioritySet().hostSetsPerPriority()[0]->weightedPriorityHealth());
  EXPECT_EQ(100, cluster->prioritySet().hostSetsPerPriority()[0]->overprovisioningFactor());

  // Since no change for localhost1, we expect no rebuild.
  EXPECT_EQ(2UL, stats_.counter("cluster.name.update_no_rebuild").value());

  EXPECT_CALL(*resolver2.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver2.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"10.0.0.1", "10.0.0.1"}));

  // We received a new set of hosts for localhost2. Should rebuild the cluster->
  EXPECT_EQ(2UL, stats_.counter("cluster.name.update_no_rebuild").value());

  resolver1.expectResolve(*dns_resolver_);
  resolver1.timer_->invokeCallback();
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"127.0.0.2", "127.0.0.1"}));

  // We again received the same set as before for localhost1. No rebuild this time.
  EXPECT_EQ(3UL, stats_.counter("cluster.name.update_no_rebuild").value());

  resolver1.timer_->invokeCallback();
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"127.0.0.3"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.3:11001", "10.0.0.1:11002"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));

  // Make sure we de-dup the same address.
  EXPECT_CALL(*resolver2.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  resolver2.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"10.0.0.1", "10.0.0.1"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.3:11001", "10.0.0.1:11002"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));

  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->degradedHosts().size());
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());

  // Make sure that we *don't* de-dup between resolve targets.
  EXPECT_CALL(*resolver3.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver3.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"10.0.0.1"}));

  const auto hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_THAT(std::list<std::string>({"127.0.0.3:11001", "10.0.0.1:11002", "10.0.0.1:11002"}),
              ContainerEq(hostListToAddresses(hosts)));

  EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->degradedHosts().size());
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());

  // Ensure that all host objects in the host list are unique.
  for (const auto& host : hosts) {
    EXPECT_EQ(1, std::count(hosts.begin(), hosts.end(), host));
  }

  for (const HostSharedPtr& host : cluster->prioritySet().hostSetsPerPriority()[0]->hosts()) {
    EXPECT_EQ(cluster->info().get(), &host->cluster());
  }

  // Remove the duplicated hosts from both resolve targets and ensure that we don't see the same
  // host multiple times.
  absl::node_hash_set<HostSharedPtr> removed_hosts;
  auto priority_update_cb2 = cluster->prioritySet().addPriorityUpdateCb(
      [&](uint32_t, const HostVector&, const HostVector& hosts_removed) {
        for (const auto& host : hosts_removed) {
          EXPECT_EQ(removed_hosts.end(), removed_hosts.find(host));
          removed_hosts.insert(host);
          return absl::OkStatus();
        }
        return absl::OkStatus();
      });

  EXPECT_CALL(*resolver2.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver2.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({}));

  EXPECT_CALL(*resolver3.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver3.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({}));

  // Ensure that we called the update membership callback.
  EXPECT_EQ(2, removed_hosts.size());

  // Make sure we cancel.
  resolver1.expectResolve(*dns_resolver_);
  resolver1.timer_->invokeCallback();
  resolver2.expectResolve(*dns_resolver_);
  resolver2.timer_->invokeCallback();
  resolver3.expectResolve(*dns_resolver_);
  resolver3.timer_->invokeCallback();

  EXPECT_CALL(resolver1.active_dns_query_,
              cancel(Network::ActiveDnsQuery::CancelReason::QueryAbandoned));
  EXPECT_CALL(resolver2.active_dns_query_,
              cancel(Network::ActiveDnsQuery::CancelReason::QueryAbandoned));
  EXPECT_CALL(resolver3.active_dns_query_,
              cancel(Network::ActiveDnsQuery::CancelReason::QueryAbandoned));
}

TEST_P(StrictDnsClusterImplParamTest, LoadAssignmentBasicMultiplePriorities) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  ResolverData resolver3(*dns_resolver_, server_context_.dispatcher_);
  ResolverData resolver2(*dns_resolver_, server_context_.dispatcher_);
  ResolverData resolver1(*dns_resolver_, server_context_.dispatcher_);

  const std::string yaml = R"EOF(
    name: name
    type: STRICT_DNS

    dns_lookup_family: V4_ONLY
    connect_timeout: 0.25s
    dns_refresh_rate: 4s

    lb_policy: ROUND_ROBIN

    load_assignment:
      endpoints:
      - priority: 0
        lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: localhost1
                port_value: 11001
            health_check_config:
              port_value: 8000
        - endpoint:
            address:
              socket_address:
                address: localhost2
                port_value: 11002
            health_check_config:
              port_value: 8000

      - priority: 1
        lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: localhost3
                port_value: 11003
            health_check_config:
              port_value: 8000
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);

  MockPriorityUpdateCallback priority_update_cb;
  auto priority_update_handle =
      cluster->prioritySet().addPriorityUpdateCb(priority_update_cb.AsStdFunction());

  cluster->initialize([] { return absl::OkStatus(); });

  resolver1.expectResolve(*dns_resolver_);
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"127.0.0.1", "127.0.0.2"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.1:11001", "127.0.0.2:11001"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));
  EXPECT_EQ("localhost1", cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->hostname());
  EXPECT_EQ("localhost1", cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->hostname());

  resolver1.expectResolve(*dns_resolver_);
  resolver1.timer_->invokeCallback();
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"127.0.0.2", "127.0.0.1"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.1:11001", "127.0.0.2:11001"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));

  resolver1.expectResolve(*dns_resolver_);
  resolver1.timer_->invokeCallback();
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"127.0.0.2", "127.0.0.1"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.1:11001", "127.0.0.2:11001"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));

  resolver1.timer_->invokeCallback();
  EXPECT_CALL(*resolver1.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver1.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"127.0.0.3"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.3:11001"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));

  // Make sure we de-dup the same address.
  EXPECT_CALL(*resolver2.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver2.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"10.0.0.1", "10.0.0.1"}));
  EXPECT_THAT(
      std::list<std::string>({"127.0.0.3:11001", "10.0.0.1:11002"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));

  EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());

  for (const HostSharedPtr& host : cluster->prioritySet().hostSetsPerPriority()[0]->hosts()) {
    EXPECT_EQ(cluster->info().get(), &host->cluster());
  }

  EXPECT_CALL(*resolver3.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  resolver3.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                          TestUtility::makeDnsResponse({"192.168.1.1", "192.168.1.2"}));

  // Make sure we have multiple priorities.
  EXPECT_THAT(
      std::list<std::string>({"192.168.1.1:11003", "192.168.1.2:11003"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[1]->hosts())));

  // Make sure we cancel.
  resolver1.expectResolve(*dns_resolver_);
  resolver1.timer_->invokeCallback();
  resolver2.expectResolve(*dns_resolver_);
  resolver2.timer_->invokeCallback();
  resolver3.expectResolve(*dns_resolver_);
  resolver3.timer_->invokeCallback();

  EXPECT_CALL(resolver1.active_dns_query_,
              cancel(Network::ActiveDnsQuery::CancelReason::QueryAbandoned));
  EXPECT_CALL(resolver2.active_dns_query_,
              cancel(Network::ActiveDnsQuery::CancelReason::QueryAbandoned));
  EXPECT_CALL(resolver3.active_dns_query_,
              cancel(Network::ActiveDnsQuery::CancelReason::QueryAbandoned));
}

// Verifies that specifying a custom resolver when using STRICT_DNS fails
TEST_P(StrictDnsClusterImplParamTest, CustomResolverFails) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    ignore_health_on_host_removal: true
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
                    resolver_name: customresolver
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.enable_new_dns_implementation")) {
    auto cluster_or_error = createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);
    EXPECT_THAT(
        cluster_or_error,
        HasStatus(absl::StatusCode::kInvalidArgument,
                  testing::Eq("STRICT_DNS clusters must NOT have a custom resolver name set")));
  } else {
    EXPECT_THROW_WITH_MESSAGE(
        auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_),
        EnvoyException, "STRICT_DNS clusters must NOT have a custom resolver name set");
  }
}

TEST_P(StrictDnsClusterImplParamTest, FailureRefreshRateBackoffResetsWhenSuccessHappens) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  ResolverData resolver(*dns_resolver_, server_context_.dispatcher_);

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    dns_refresh_rate: 4s
    dns_failure_refresh_rate:
      base_interval: 7s
      max_interval: 10s
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: localhost1
                    port_value: 11001
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);

  cluster->initialize([] { return absl::OkStatus(); });

  // Failing response kicks the failure refresh backoff strategy.
  ON_CALL(random_, random()).WillByDefault(Return(8000));
  EXPECT_CALL(*resolver.timer_, enableTimer(std::chrono::milliseconds(1000), _));
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Failure, "",
                         TestUtility::makeDnsResponse({}));

  // Successful call should reset the failure backoff strategy.
  EXPECT_CALL(*resolver.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                         TestUtility::makeDnsResponse({}));

  // Therefore, a subsequent failure should get a [0,base * 1] refresh.
  ON_CALL(random_, random()).WillByDefault(Return(8000));
  EXPECT_CALL(*resolver.timer_, enableTimer(std::chrono::milliseconds(1000), _));
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Failure, "",
                         TestUtility::makeDnsResponse({}));
}

TEST_P(StrictDnsClusterImplParamTest, ClusterTypeConfig) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  ResolverData resolver(*dns_resolver_, server_context_.dispatcher_);

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    cluster_type:
      name: envoy.cluster.strict_dns
    dns_refresh_rate: 4s
    dns_jitter: 0s
    respect_dns_ttl: true
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: localhost1
                    port_value: 11001
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(
      server_context_, [dns_resolver = this->dns_resolver_]() { return dns_resolver; }, nullptr,
      false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_CALL(*resolver.timer_, enableTimer(_, _));
  ON_CALL(random_, random()).WillByDefault(Return(8000));
  resolver.dns_callback_(
      Network::DnsResolver::ResolutionStatus::Completed, "",
      TestUtility::makeDnsResponse({"192.168.1.1", "192.168.1.2"}, std::chrono::seconds(30)));
}

TEST_P(StrictDnsClusterImplParamTest, ClusterTypeConfig2) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  ResolverData resolver(*dns_resolver_, server_context_.dispatcher_);

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    cluster_type:
      name: envoy.cluster.dns
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.dns.v3.DnsCluster
        dns_refresh_rate: 4s
        dns_jitter: 0s
        respect_dns_ttl: true
        all_addresses_in_single_endpoint: false
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: localhost1
                    port_value: 11001
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(
      server_context_, [dns_resolver = this->dns_resolver_]() { return dns_resolver; }, nullptr,
      false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_CALL(*resolver.timer_, enableTimer(_, _));
  ON_CALL(random_, random()).WillByDefault(Return(8000));
  resolver.dns_callback_(
      Network::DnsResolver::ResolutionStatus::Completed, "",
      TestUtility::makeDnsResponse({"192.168.1.1", "192.168.1.2"}, std::chrono::seconds(30)));
}

TEST_P(StrictDnsClusterImplParamTest, ClusterTypeConfigTypedDnsResolverConfig) {
  NiceMock<Network::MockDnsResolverFactory> dns_resolver_factory;
  Registry::InjectFactory<Network::DnsResolverFactory> registered_dns_factory(dns_resolver_factory);
  EXPECT_CALL(dns_resolver_factory, createDnsResolver(_, _, _)).WillOnce(Return(dns_resolver_));
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    cluster_type:
      name: envoy.cluster.dns
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.dns.v3.DnsCluster
        dns_refresh_rate: 4s
        dns_jitter: 0s
        respect_dns_ttl: true
        all_addresses_in_single_endpoint: false
        typed_dns_resolver_config:
          name: envoy.network.dns_resolver.cares
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.network.dns_resolver.cares.v3.CaresDnsResolverConfig
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: localhost1
                    port_value: 11001
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  // No `dns_resolver_fn` so test segfaults if trying to use default Dns resolver rather than
  // creating one from the function>
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, nullptr);
}

TEST_P(StrictDnsClusterImplParamTest, TtlAsDnsRefreshRateNoJitter) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  ResolverData resolver(*dns_resolver_, server_context_.dispatcher_);

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    dns_refresh_rate: 4s
    respect_dns_ttl: true
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: localhost1
                    port_value: 11001
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);

  MockPriorityUpdateCallback priority_update_cb;
  auto priority_update_handle =
      cluster->prioritySet().addPriorityUpdateCb(priority_update_cb.AsStdFunction());

  cluster->initialize([] { return absl::OkStatus(); });

  // TTL is recorded when the DNS response is successful and not empty
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(*resolver.timer_, enableTimer(std::chrono::milliseconds(5000), _));
  resolver.dns_callback_(
      Network::DnsResolver::ResolutionStatus::Completed, "",
      TestUtility::makeDnsResponse({"192.168.1.1", "192.168.1.2"}, std::chrono::seconds(5)));

  // If the response is successful but empty, the cluster uses the cluster configured refresh rate.
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(*resolver.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                         TestUtility::makeDnsResponse({}, std::chrono::seconds(5)));

  // On failure, the cluster uses the cluster configured refresh rate.
  EXPECT_CALL(*resolver.timer_, enableTimer(std::chrono::milliseconds(4000), _));
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Failure, "",
                         TestUtility::makeDnsResponse({}, std::chrono::seconds(5)));
}

TEST_P(StrictDnsClusterImplParamTest, TtlAsDnsRefreshRateWithMinRefreshRate) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  ResolverData resolver(*dns_resolver_, server_context_.dispatcher_);

  // dns_min_refresh_rate: 10s, dns_refresh_rate: 4s, respect_dns_ttl: true
  // TTL < min → use min; TTL > min → use TTL
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    cluster_type:
      name: envoy.cluster.dns
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.dns.v3.DnsCluster
        dns_refresh_rate: 4s
        respect_dns_ttl: true
        dns_min_refresh_rate: 10s
        all_addresses_in_single_endpoint: false
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: localhost1
                    port_value: 11001
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(
      server_context_, [dns_resolver = this->dns_resolver_]() { return dns_resolver; }, nullptr,
      false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);

  MockPriorityUpdateCallback priority_update_cb;
  auto priority_update_handle =
      cluster->prioritySet().addPriorityUpdateCb(priority_update_cb.AsStdFunction());

  cluster->initialize([] { return absl::OkStatus(); });

  // TTL (5s) < dns_min_refresh_rate (10s) → refresh rate floored to 10s
  EXPECT_CALL(priority_update_cb, Call).WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(*resolver.timer_, enableTimer(std::chrono::milliseconds(10000), _));
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                         TestUtility::makeDnsResponse({"192.168.1.1"}, std::chrono::seconds(5)));

  // TTL (30s) > dns_min_refresh_rate (10s) → refresh rate uses TTL (30s); same IP, no rebuild
  EXPECT_CALL(*resolver.timer_, enableTimer(std::chrono::milliseconds(30000), _));
  resolver.dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                         TestUtility::makeDnsResponse({"192.168.1.1"}, std::chrono::seconds(30)));
}

TEST_P(StrictDnsClusterImplParamTest, NegativeDnsJitter) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  const std::string yaml = R"EOF(
    name: name
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    dns_refresh_rate: 4s
    dns_jitter: -1s
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: localhost1
                    port_value: 11001
  )EOF";
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  EXPECT_THROW_WITH_REGEX(
      auto x = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_),
      EnvoyException, "(?s)Invalid duration: Expected positive duration:.*seconds: -1\n");
}

TEST_P(StrictDnsClusterImplParamTest, TtlAsDnsRefreshRateYesJitter) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  ResolverData resolver(*dns_resolver_, server_context_.dispatcher_);

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    dns_refresh_rate: 4s
    dns_jitter: 1s
    respect_dns_ttl: true
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: localhost1
                    port_value: 11001
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);

  cluster->initialize([] { return absl::OkStatus(); });

  uint64_t random_return = 8500;
  uint64_t jitter_ms = random_return % 1000;
  uint64_t ttl_s = 6;

  EXPECT_CALL(*resolver.timer_,
              enableTimer(std::chrono::milliseconds(ttl_s * 1000 + jitter_ms), _));
  ON_CALL(random_, random()).WillByDefault(Return(random_return));
  resolver.dns_callback_(
      Network::DnsResolver::ResolutionStatus::Completed, "",
      TestUtility::makeDnsResponse({"192.168.1.1", "192.168.1.2"}, std::chrono::seconds(ttl_s)));
}

TEST_P(StrictDnsClusterImplParamTest, ExtremeJitter) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  ResolverData resolver(*dns_resolver_, server_context_.dispatcher_);

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    dns_refresh_rate: 1s
    dns_jitter: 1000s
    respect_dns_ttl: true
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: localhost1
                    port_value: 11001
  )EOF";
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_);
  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_CALL(*resolver.timer_, enableTimer(testing::Ge(std::chrono::milliseconds(1000)), _));
  ON_CALL(random_, random()).WillByDefault(Return(std::numeric_limits<int64_t>::min()));
  resolver.dns_callback_(
      Network::DnsResolver::ResolutionStatus::Completed, "",
      TestUtility::makeDnsResponse({"192.168.1.1", "192.168.1.2"}, std::chrono::seconds(1)));
}

// Ensures that HTTP/2 user defined SETTINGS parameter validation is enforced on clusters.
TEST_P(StrictDnsClusterImplParamTest, Http2UserDefinedSettingsParametersValidation) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: strict_dns
    dns_refresh_rate: 4s
    dns_failure_refresh_rate:
      base_interval: 7s
      max_interval: 10s
    lb_policy: round_robin
    circuit_breakers:
      thresholds:
      - priority: DEFAULT
        max_connections: 43
        max_pending_requests: 57
        max_requests: 50
        max_retries: 10
      - priority: HIGH
        max_connections: 1
        max_pending_requests: 2
        max_requests: 3
        max_retries: 4
    max_requests_per_connection: 3
    protocol_selection: USE_DOWNSTREAM_PROTOCOL
    http2_protocol_options:
      hpack_table_size: 2048
      custom_settings_parameters: { identifier: 1, value: 1024 }
    http_protocol_options:
      header_key_format:
        proper_case_words: {}
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: localhost1
                    port_value: 11001
            - endpoint:
                address:
                  socket_address:
                    address: localhost2
                    port_value: 11002
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  EXPECT_THROW_WITH_REGEX(
      auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver_),
      EnvoyException,
      R"(the \{hpack_table_size\} HTTP/2 SETTINGS parameter\(s\) can not be configured through)"
      " both");
}

class HostImplTest : public Event::TestUsingSimulatedTime, public testing::Test {
protected:
  using AddressVector = HostDescription::AddressVector;
};

TEST_F(HostImplTest, HostCluster) {
  MockClusterMockPrioritySet cluster;
  HostSharedPtr host = makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", 1);
  EXPECT_EQ(cluster.info_.get(), &host->cluster());
  EXPECT_EQ("", host->hostname());
  EXPECT_FALSE(host->canary());
  EXPECT_EQ("", host->locality().zone());
}

// The test below runs with envoy.restart_features.lrs_skip_idle_clusters enabled and disabled.
class HostImplHostLoadUpdatesTest : public HostImplTest, public testing::WithParamInterface<bool> {
protected:
  HostImplHostLoadUpdatesTest() {
    scoped_runtime_.mergeValues(
        {{"envoy.restart_features.lrs_skip_idle_clusters", GetParam() ? "true" : "false"}});
  }

  TestScopedRuntime scoped_runtime_;
};

INSTANTIATE_TEST_SUITE_P(SkipIdleClusters, HostImplHostLoadUpdatesTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "SkipIdleClusters" : "VisitAllClusters";
                         });

// Recording a custom load metric on a host marks the host load updates of its cluster if
// envoy.restart_features.lrs_skip_idle_clusters is enabled, which is how the load stats reporter
// then detects clusters with load to report. The metric is recorded on the host either way.
TEST_P(HostImplHostLoadUpdatesTest, LoadMetricStatsMarkClusterHostLoadUpdates) {
  const bool mark_host_load_updates = GetParam();
  MockClusterMockPrioritySet cluster;
  HostSharedPtr host = makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", 1);
  HostLoadUpdates& host_load_updates = cluster.info_->host_load_updates_;
  EXPECT_FALSE(host_load_updates.take());

  host->loadMetricStats().add("metric_a", 1.0);
  EXPECT_EQ(mark_host_load_updates, host_load_updates.take());
  // Taking the host load updates resets them until the next metric is recorded.
  EXPECT_FALSE(host_load_updates.take());
  host->loadMetricStats().add("metric_a", 2.0);
  host->loadMetricStats().add("metric_b", 3.0);

  // Latching the host metrics does not affect the host load updates of the cluster, which are
  // taken by the load stats reporter.
  LoadMetricStats::StatMapPtr latched = host->loadMetricStats().latch();
  ASSERT_NE(nullptr, latched);
  EXPECT_EQ(2U, latched->size());
  EXPECT_EQ(2U, (*latched)["metric_a"].num_requests_with_metric);
  EXPECT_EQ(3.0, (*latched)["metric_a"].total_metric_value);
  EXPECT_EQ(mark_host_load_updates, host_load_updates.take());
  EXPECT_FALSE(host_load_updates.take());
  EXPECT_EQ(nullptr, host->loadMetricStats().latch());
}

// A LoadMetricStatsImpl that is not attached to the host load updates of a cluster works
// standalone, also when host load updates are marked
// (envoy.restart_features.lrs_skip_idle_clusters).
TEST(LoadMetricStatsImplTest, WithoutHostLoadUpdates) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.restart_features.lrs_skip_idle_clusters", "true"}});
  LoadMetricStatsImpl stats;
  EXPECT_EQ(nullptr, stats.latch());
  stats.add("metric_a", 1.5);
  stats.add("metric_a", 2.5);
  LoadMetricStats::StatMapPtr latched = stats.latch();
  ASSERT_NE(nullptr, latched);
  EXPECT_EQ(2U, (*latched)["metric_a"].num_requests_with_metric);
  EXPECT_EQ(4.0, (*latched)["metric_a"].total_metric_value);
  EXPECT_EQ(nullptr, stats.latch());
}

// The host load updates of a cluster are a per-reporter bitmask rather than a count: however often
// they were marked, they are taken once per reporter, and marking is a no-op when disabled.
TEST(HostLoadUpdatesTest, MarkAndTake) {
  HostLoadUpdates disabled_updates(/*enabled=*/false);
  EXPECT_FALSE(disabled_updates.enabled());
  disabled_updates.mark();
  EXPECT_FALSE(disabled_updates.take());

  HostLoadUpdates host_load_updates(/*enabled=*/true);
  EXPECT_TRUE(host_load_updates.enabled());
  EXPECT_FALSE(host_load_updates.take());
  host_load_updates.mark();
  host_load_updates.mark();
  EXPECT_TRUE(host_load_updates.take());
  EXPECT_FALSE(host_load_updates.take());
}

// Multiple reporters each get an independent bit via ReporterSlot, slots are recycled on
// destruction, and slots beyond 64 fall back to bit 0 (always returning true from take() without
// clearing other reporters' bits).
TEST(HostLoadUpdatesTest, MultipleReporterSlotsAndOverflow) {
  HostLoadUpdates host_load_updates(/*enabled=*/true);
  {
    HostLoadUpdates::ReporterSlot slot1;
    HostLoadUpdates::ReporterSlot slot2;
    EXPECT_NE(0U, slot1.bit());
    EXPECT_NE(0U, slot2.bit());
    EXPECT_NE(slot1.bit(), slot2.bit());

    host_load_updates.mark();
    EXPECT_TRUE(host_load_updates.take(slot1.bit()));
    EXPECT_FALSE(host_load_updates.take(slot1.bit()));
    // Taking slot1 must not clear slot2's bit.
    EXPECT_TRUE(host_load_updates.take(slot2.bit()));
    EXPECT_FALSE(host_load_updates.take(slot2.bit()));
  }

  // Allocate all 64 slots and verify a 65th falls back to bit 0 without disturbing active slots.
  std::vector<std::unique_ptr<HostLoadUpdates::ReporterSlot>> slots;
  uint64_t combined_bits = 0;
  for (int i = 0; i < 64; ++i) {
    slots.push_back(std::make_unique<HostLoadUpdates::ReporterSlot>());
    const uint64_t bit = slots.back()->bit();
    EXPECT_NE(0U, bit);
    EXPECT_EQ(0U, combined_bits & bit);
    combined_bits |= bit;
  }
  EXPECT_EQ(HostLoadUpdates::AllBits, combined_bits);

  HostLoadUpdates::ReporterSlot overflow_slot;
  EXPECT_EQ(0U, overflow_slot.bit());

  // take(0) always returns true even when nothing was marked, and leaves other bits intact.
  EXPECT_TRUE(host_load_updates.take(overflow_slot.bit()));
  host_load_updates.mark();
  EXPECT_TRUE(host_load_updates.take(overflow_slot.bit()));
  EXPECT_TRUE(host_load_updates.take(slots[0]->bit()));
  EXPECT_FALSE(host_load_updates.take(slots[0]->bit()));

  // Releasing a slot makes its bit available for reuse.
  const uint64_t released_bit = slots.back()->bit();
  slots.pop_back();
  HostLoadUpdates::ReporterSlot recycled_slot;
  EXPECT_EQ(released_bit, recycled_slot.bit());
}

TEST_F(HostImplTest, Weight) {
  MockClusterMockPrioritySet cluster;

  EXPECT_EQ(1U, makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", 0)->weight());
  EXPECT_EQ(128U, makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", 128)->weight());
  EXPECT_EQ(std::numeric_limits<uint32_t>::max(),
            makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", std::numeric_limits<uint32_t>::max())
                ->weight());

  HostSharedPtr host = makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", 50);
  EXPECT_EQ(50U, host->weight());
  host->weight(51);
  EXPECT_EQ(51U, host->weight());
  host->weight(0);
  EXPECT_EQ(1U, host->weight());
  host->weight(std::numeric_limits<uint32_t>::max());
  EXPECT_EQ(std::numeric_limits<uint32_t>::max(), host->weight());
}

TEST_F(HostImplTest, HostLbPolicyData) {
  MockClusterMockPrioritySet cluster;
  HostSharedPtr host = makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", 1);
  EXPECT_EQ(0, host->lbPolicyDataCount());

  class TestLbPolicyData : public Upstream::HostLbPolicyData {
  public:
    bool receivesOrcaLoadReport() const override { return false; }
    int foo = 42;
  };
  class AnotherTestLbPolicyData : public Upstream::HostLbPolicyData {
  public:
    bool receivesOrcaLoadReport() const override { return false; }
    int bar = 7;
  };

  host->addLbPolicyData(std::make_unique<TestLbPolicyData>());
  EXPECT_EQ(1, host->lbPolicyDataCount());
  auto test_policy_data = host->typedLbPolicyData<TestLbPolicyData>();
  EXPECT_TRUE(test_policy_data.has_value());
  EXPECT_EQ(test_policy_data->foo, 42);

  host->addLbPolicyData(std::make_unique<AnotherTestLbPolicyData>());
  EXPECT_EQ(2, host->lbPolicyDataCount());
  auto another_test_policy_data = host->typedLbPolicyData<AnotherTestLbPolicyData>();
  EXPECT_TRUE(another_test_policy_data.has_value());
  EXPECT_EQ(another_test_policy_data->bar, 7);

  // First type is still retrievable after adding second.
  auto first_again = host->typedLbPolicyData<TestLbPolicyData>();
  EXPECT_TRUE(first_again.has_value());
  EXPECT_EQ(first_again->foo, 42);

  // Absent type returns empty.
  class UnregisteredLbPolicyData : public Upstream::HostLbPolicyData {
  public:
    bool receivesOrcaLoadReport() const override { return false; }
  };
  EXPECT_FALSE(host->typedLbPolicyData<UnregisteredLbPolicyData>().has_value());
}

TEST_F(HostImplTest, HostnameCanaryAndLocality) {
  MockClusterMockPrioritySet cluster;
  envoy::config::core::v3::Metadata metadata;
  Config::Metadata::mutableMetadataValue(metadata, Config::MetadataFilters::get().ENVOY_LB,
                                         Config::MetadataEnvoyLbKeys::get().CANARY)
      .set_bool_value(true);
  envoy::config::core::v3::Locality locality;
  locality.set_region("oceania");
  locality.set_zone("hello");
  locality.set_sub_zone("world");
  std::unique_ptr<HostImpl> host = *HostImpl::create(
      cluster.info_, "lyft.com", *Network::Utility::resolveUrl("tcp://10.0.0.1:1234"),
      std::make_shared<const envoy::config::core::v3::Metadata>(metadata), nullptr, 1,
      std::make_shared<const envoy::config::core::v3::Locality>(locality),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 1,
      envoy::config::core::v3::UNKNOWN);
  EXPECT_EQ(cluster.info_.get(), &host->cluster());
  EXPECT_EQ("lyft.com", host->hostname());
  EXPECT_TRUE(host->canary());
  EXPECT_EQ("oceania", host->locality().region());
  EXPECT_EQ("hello", host->locality().zone());
  EXPECT_EQ("world", host->locality().sub_zone());
  EXPECT_EQ(1, host->priority());
}

TEST_F(HostImplTest, MetadataHashFollowsMetadataUpdates) {
  MockClusterMockPrioritySet cluster;
  envoy::config::core::v3::Metadata metadata;
  Config::Metadata::mutableMetadataValue(metadata, "custom_namespace", "key")
      .set_string_value("value");
  HostSharedPtr host = makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", metadata);
  EXPECT_EQ(MessageUtil::hash(metadata), host->metadataHash());
  // The second call returns the cached hash, which must match.
  EXPECT_EQ(MessageUtil::hash(metadata), host->metadataHash());

  Config::Metadata::mutableMetadataValue(metadata, "custom_namespace", "key")
      .set_string_value("new_value");
  host->metadata(std::make_shared<const envoy::config::core::v3::Metadata>(metadata));
  EXPECT_EQ(MessageUtil::hash(metadata), host->metadataHash());

  host->metadata(nullptr);
  EXPECT_EQ(0, host->metadataHash());
}

TEST_F(HostImplTest, EmptyLocalityZoneStatName) {
  MockClusterMockPrioritySet cluster;
  std::unique_ptr<HostImpl> host = *HostImpl::create(
      cluster.info_, "", *Network::Utility::resolveUrl("tcp://10.0.0.1:1234"), nullptr, nullptr, 1,
      std::make_shared<const envoy::config::core::v3::Locality>(),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 0,
      envoy::config::core::v3::UNKNOWN);
  EXPECT_TRUE(host->localityZoneStatName().empty());
}

TEST_F(HostImplTest, CreateConnection) {
  MockClusterMockPrioritySet cluster;
  envoy::config::core::v3::Metadata metadata;
  Config::Metadata::mutableMetadataValue(metadata, Config::MetadataFilters::get().ENVOY_LB,
                                         Config::MetadataEnvoyLbKeys::get().CANARY)
      .set_bool_value(true);
  envoy::config::core::v3::Locality locality;
  locality.set_region("oceania");
  locality.set_zone("hello");
  locality.set_sub_zone("world");
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1234");
  auto host = std::shared_ptr<Upstream::HostImpl>(*HostImpl::create(
      cluster.info_, "lyft.com", address,
      std::make_shared<const envoy::config::core::v3::Metadata>(metadata), nullptr, 1,
      std::make_shared<const envoy::config::core::v3::Locality>(locality),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 1,
      envoy::config::core::v3::UNKNOWN));

  testing::StrictMock<Event::MockDispatcher> dispatcher;
  Network::TransportSocketOptionsConstSharedPtr transport_socket_options;
  Network::ConnectionSocket::OptionsSharedPtr options;
  Network::MockTransportSocketFactory socket_factory;

  auto connection = new testing::StrictMock<Network::MockClientConnection>();
  EXPECT_CALL(*connection, setBufferLimits(0));
  EXPECT_CALL(dispatcher, createClientConnection_(_, _, _, _)).WillOnce(Return(connection));
  EXPECT_CALL(*connection, connectionInfoSetter());
  EXPECT_CALL(*connection, streamInfo());
  Envoy::Upstream::Host::CreateConnectionData connection_data =
      host->createConnection(dispatcher, options, transport_socket_options);
  EXPECT_EQ(connection, connection_data.connection_.get());
  EXPECT_EQ(host, connection->stream_info_.upstreamInfo()->upstreamHost());
}

// The dispatcher can fail to create a client connection (e.g. when binding the upstream socket to
// a configured network namespace fails at runtime). createConnection must surface the null
// connection to the caller rather than crash on a null dereference.
TEST_F(HostImplTest, CreateConnectionFailure) {
  MockClusterMockPrioritySet cluster;
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1234");
  auto host = std::shared_ptr<Upstream::HostImpl>(*HostImpl::create(
      cluster.info_, "lyft.com", address, nullptr, nullptr, 1,
      std::make_shared<const envoy::config::core::v3::Locality>(),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 1,
      envoy::config::core::v3::UNKNOWN));

  testing::StrictMock<Event::MockDispatcher> dispatcher;
  Network::TransportSocketOptionsConstSharedPtr transport_socket_options;
  Network::ConnectionSocket::OptionsSharedPtr options;

  EXPECT_CALL(dispatcher, createClientConnection_(_, _, _, _)).WillOnce(Return(nullptr));
  Envoy::Upstream::Host::CreateConnectionData connection_data =
      host->createConnection(dispatcher, options, transport_socket_options);
  EXPECT_EQ(nullptr, connection_data.connection_);
  EXPECT_EQ(host.get(), connection_data.host_description_.get());
}

TEST_F(HostImplTest, OrcaReportingAddressDefaultsToDataAddress) {
  MockClusterMockPrioritySet cluster;
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1234");
  auto host = std::shared_ptr<Upstream::HostImpl>(*HostImpl::create(
      cluster.info_, "", address, nullptr, nullptr, 1,
      std::make_shared<const envoy::config::core::v3::Locality>(),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 0,
      envoy::config::core::v3::UNKNOWN));
  EXPECT_EQ(host->orcaReportingAddress(), host->address());
}

TEST_F(HostImplTest, CreateOrcaReportingConnectionDialsDataAddress) {
  MockClusterMockPrioritySet cluster;
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1234");
  auto host = std::shared_ptr<Upstream::HostImpl>(*HostImpl::create(
      cluster.info_, "", address, nullptr, nullptr, 1,
      std::make_shared<const envoy::config::core::v3::Locality>(),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 0,
      envoy::config::core::v3::UNKNOWN));

  testing::StrictMock<Event::MockDispatcher> dispatcher;
  auto* connection = new testing::StrictMock<Network::MockClientConnection>();
  EXPECT_CALL(dispatcher, createClientConnection_(address, _, _, _)).WillOnce(Return(connection));
  EXPECT_CALL(*connection, setBufferLimits(0));
  EXPECT_CALL(*connection, connectionInfoSetter()).Times(testing::AnyNumber());
  EXPECT_CALL(*connection, streamInfo()).Times(testing::AnyNumber());
  Host::CreateConnectionData data = host->createOrcaReportingConnection(
      dispatcher, /*transport_socket_options=*/nullptr, host->transportSocketFactory(),
      host->orcaReportingAddress());
  EXPECT_EQ(data.host_description_.get(), host.get());
}

TEST_F(HostImplTest, CreateOrcaReportingConnectionDoesNotResolveTransportSocket) {
  MockClusterMockPrioritySet cluster;
  auto* matcher = new NiceMock<MockTransportSocketMatcher>();
  cluster.info_->transport_socket_matcher_.reset(matcher);
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1234");
  // Construction resolves the default factory once; the connection call must not resolve again.
  EXPECT_CALL(*matcher, resolve(_, _, _))
      .WillOnce(Return(TransportSocketMatcher::MatchData(*matcher->socket_factory_, matcher->stats_,
                                                         "orca-test")));
  auto host = std::shared_ptr<Upstream::HostImpl>(*HostImpl::create(
      cluster.info_, "", address, nullptr, nullptr, 1,
      std::make_shared<const envoy::config::core::v3::Locality>(),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 0,
      envoy::config::core::v3::UNKNOWN));
  testing::StrictMock<Event::MockDispatcher> dispatcher;
  auto* connection = new testing::StrictMock<Network::MockClientConnection>();
  EXPECT_CALL(dispatcher, createClientConnection_(address, _, _, _)).WillOnce(Return(connection));
  EXPECT_CALL(*connection, setBufferLimits(0));
  EXPECT_CALL(*connection, connectionInfoSetter()).Times(testing::AnyNumber());
  EXPECT_CALL(*connection, streamInfo()).Times(testing::AnyNumber());
  host->createOrcaReportingConnection(dispatcher, /*transport_socket_options=*/nullptr,
                                      host->transportSocketFactory(), host->orcaReportingAddress());
}

TEST_F(HostImplTest, CreateOrcaReportingConnectionUsesHappyEyeballsForHostAddress) {
  MockClusterMockPrioritySet cluster;
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1234");
  AddressVector address_list = {
      address,
      *Network::Utility::resolveUrl("tcp://10.0.0.2:1234"),
  };
  auto host = std::shared_ptr<Upstream::HostImpl>(*HostImpl::create(
      cluster.info_, "", address, nullptr, nullptr, 1,
      std::make_shared<const envoy::config::core::v3::Locality>(),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 0,
      envoy::config::core::v3::UNKNOWN, address_list));

  testing::StrictMock<Event::MockDispatcher> dispatcher;
  auto* connection = new testing::StrictMock<Network::MockClientConnection>();
  EXPECT_CALL(*connection, setBufferLimits(0));
  EXPECT_CALL(*connection, addConnectionCallbacks(_));
  EXPECT_CALL(*connection, connectionInfoSetter());
  EXPECT_CALL(dispatcher, createClientConnection_(address_list[0], _, _, _))
      .WillOnce(Return(connection));
  EXPECT_CALL(dispatcher, createTimer_(_));
  EXPECT_CALL(*connection, streamInfo());

  // Dialing the host's own address keeps the data path's happy-eyeballs fallback. A distinct
  // but value-equal instance must behave the same: addresses are compared by value, not pointer.
  Host::CreateConnectionData data = host->createOrcaReportingConnection(
      dispatcher, /*transport_socket_options=*/nullptr, host->transportSocketFactory(),
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1234"));
  EXPECT_NE(connection, data.connection_.get());
}

TEST_F(HostImplTest, CreateOrcaReportingConnectionSkipsAddressListForOverriddenAddress) {
  MockClusterMockPrioritySet cluster;
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1234");
  AddressVector address_list = {
      address,
      *Network::Utility::resolveUrl("tcp://10.0.0.2:1234"),
  };
  auto host = std::shared_ptr<Upstream::HostImpl>(*HostImpl::create(
      cluster.info_, "", address, nullptr, nullptr, 1,
      std::make_shared<const envoy::config::core::v3::Locality>(),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 0,
      envoy::config::core::v3::UNKNOWN, address_list));

  Network::Address::InstanceConstSharedPtr overridden =
      *Network::Utility::resolveUrl("tcp://10.0.0.1:9001");
  testing::StrictMock<Event::MockDispatcher> dispatcher;
  auto* connection = new testing::StrictMock<Network::MockClientConnection>();
  EXPECT_CALL(*connection, setBufferLimits(0));
  EXPECT_CALL(*connection, connectionInfoSetter());
  EXPECT_CALL(dispatcher, createClientConnection_(overridden, _, _, _))
      .WillOnce(Return(connection));
  EXPECT_CALL(*connection, streamInfo());

  // A port-overridden dial must not fall back to the original-port address list.
  Host::CreateConnectionData data = host->createOrcaReportingConnection(
      dispatcher, /*transport_socket_options=*/nullptr, host->transportSocketFactory(), overridden);
  EXPECT_EQ(connection, data.connection_.get());
}

TEST_F(HostImplTest, CreateConnectionHappyEyeballs) {
  MockClusterMockPrioritySet cluster;
  envoy::config::core::v3::Metadata metadata;
  Config::Metadata::mutableMetadataValue(metadata, Config::MetadataFilters::get().ENVOY_LB,
                                         Config::MetadataEnvoyLbKeys::get().CANARY)
      .set_bool_value(true);
  envoy::config::core::v3::Locality locality;
  locality.set_region("oceania");
  locality.set_zone("hello");
  locality.set_sub_zone("world");
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1234");
  AddressVector address_list = {
      address,
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1235"),
  };
  auto host = std::shared_ptr<Upstream::HostImpl>(*HostImpl::create(
      cluster.info_, "lyft.com", address,
      std::make_shared<const envoy::config::core::v3::Metadata>(metadata), nullptr, 1,
      std::make_shared<const envoy::config::core::v3::Locality>(locality),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 1,
      envoy::config::core::v3::UNKNOWN, address_list));

  testing::StrictMock<Event::MockDispatcher> dispatcher;
  Network::TransportSocketOptionsConstSharedPtr transport_socket_options;
  Network::ConnectionSocket::OptionsSharedPtr options;
  Network::MockTransportSocketFactory socket_factory;

  auto connection = new testing::StrictMock<Network::MockClientConnection>();
  EXPECT_CALL(*connection, setBufferLimits(0));
  EXPECT_CALL(*connection, addConnectionCallbacks(_));
  EXPECT_CALL(*connection, connectionInfoSetter());
  // The underlying connection should be created with the first address in the list.
  EXPECT_CALL(dispatcher, createClientConnection_(address_list[0], _, _, _))
      .WillOnce(Return(connection));
  EXPECT_CALL(dispatcher, createTimer_(_));
  EXPECT_CALL(*connection, streamInfo());

  Envoy::Upstream::Host::CreateConnectionData connection_data =
      host->createConnection(dispatcher, options, transport_socket_options);
  // The created connection will be wrapped in a HappyEyeballsConnectionImpl.
  EXPECT_NE(connection, connection_data.connection_.get());
  EXPECT_EQ(host, connection->stream_info_.upstreamInfo()->upstreamHost());
}

TEST_F(HostImplTest, ProxyOverridesHappyEyeballs) {
  MockClusterMockPrioritySet cluster;
  envoy::config::core::v3::Metadata metadata;
  Config::Metadata::mutableMetadataValue(metadata, Config::MetadataFilters::get().ENVOY_LB,
                                         Config::MetadataEnvoyLbKeys::get().CANARY)
      .set_bool_value(true);
  envoy::config::core::v3::Locality locality;
  locality.set_region("oceania");
  locality.set_zone("hello");
  locality.set_sub_zone("world");
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1234");
  Network::Address::InstanceConstSharedPtr proxy_address =
      *Network::Utility::resolveUrl("tcp://10.0.0.1:9999");

  AddressVector address_list = {
      address,
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1235"),
  };
  auto host = std::shared_ptr<Upstream::HostImpl>(*HostImpl::create(
      cluster.info_, "lyft.com", address,
      std::make_shared<const envoy::config::core::v3::Metadata>(metadata), nullptr, 1,
      std::make_shared<const envoy::config::core::v3::Locality>(locality),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 1,
      envoy::config::core::v3::UNKNOWN, address_list));

  testing::StrictMock<Event::MockDispatcher> dispatcher;
  auto proxy_info = std::make_unique<Network::TransportSocketOptions::Http11ProxyInfo>(
      "www.google.com", proxy_address);
  Network::TransportSocketOptionsConstSharedPtr transport_socket_options =
      std::make_shared<Network::TransportSocketOptionsImpl>(
          "name", std::vector<std::string>(), std::vector<std::string>(),
          std::vector<std::string>(), std::nullopt, nullptr, std::move(proxy_info));
  Network::ConnectionSocket::OptionsSharedPtr options;
  Network::MockTransportSocketFactory socket_factory;

  auto connection = new testing::StrictMock<Network::MockClientConnection>();
  EXPECT_CALL(*connection, setBufferLimits(0));
  EXPECT_CALL(*connection, connectionInfoSetter());
  // The underlying connection should be created to the proxy address.
  EXPECT_CALL(dispatcher, createClientConnection_(proxy_address, _, _, _))
      .WillOnce(Return(connection));
  EXPECT_CALL(*connection, streamInfo());

  Envoy::Upstream::Host::CreateConnectionData connection_data =
      host->createConnection(dispatcher, options, transport_socket_options);
  // The created connection will be a raw connection to the proxy address rather
  // than a happy eyeballs connection.
  EXPECT_EQ(connection, connection_data.connection_.get());
  EXPECT_EQ(host, connection->stream_info_.upstreamInfo()->upstreamHost());
}

TEST_F(HostImplTest, CreateConnectionHappyEyeballsWithConfig) {
  MockClusterMockPrioritySet cluster;

  // pass in custom happy_eyeballs_config
  envoy::config::cluster::v3::UpstreamConnectionOptions::HappyEyeballsConfig config;
  config.set_first_address_family_version(
      envoy::config::cluster::v3::UpstreamConnectionOptions::V4);
  config.mutable_first_address_family_count()->set_value(2);
  EXPECT_CALL(*(cluster.info_), happyEyeballsConfig()).WillRepeatedly(Return(config));

  envoy::config::core::v3::Metadata metadata;
  Config::Metadata::mutableMetadataValue(metadata, Config::MetadataFilters::get().ENVOY_LB,
                                         Config::MetadataEnvoyLbKeys::get().CANARY)
      .set_bool_value(true);
  envoy::config::core::v3::Locality locality;
  locality.set_region("oceania");
  locality.set_zone("hello");
  locality.set_sub_zone("world");
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://[1:2:3::4]:8");
  AddressVector address_list = {
      address,
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1235"),
  };
  auto host = std::shared_ptr<Upstream::HostImpl>(*HostImpl::create(
      cluster.info_, "lyft.com", address,
      std::make_shared<const envoy::config::core::v3::Metadata>(metadata), nullptr, 1,
      std::make_shared<const envoy::config::core::v3::Locality>(locality),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 1,
      envoy::config::core::v3::UNKNOWN, address_list));

  testing::StrictMock<Event::MockDispatcher> dispatcher;
  Network::TransportSocketOptionsConstSharedPtr transport_socket_options;
  Network::ConnectionSocket::OptionsSharedPtr options;
  Network::MockTransportSocketFactory socket_factory;

  auto connection = new testing::StrictMock<Network::MockClientConnection>();
  EXPECT_CALL(*connection, setBufferLimits(0));
  EXPECT_CALL(*connection, addConnectionCallbacks(_));
  EXPECT_CALL(*connection, connectionInfoSetter());
  // Happy eyeballs config specifies the first address family is V4
  // The underlying connection should be created with the second address(V4) in the
  // list.
  EXPECT_CALL(dispatcher, createClientConnection_(address_list[1], _, _, _))
      .WillOnce(Return(connection));
  EXPECT_CALL(dispatcher, createTimer_(_));
  EXPECT_CALL(*connection, streamInfo());

  Envoy::Upstream::Host::CreateConnectionData connection_data =
      host->createConnection(dispatcher, options, transport_socket_options);
  // The created connection will be wrapped in a HappyEyeballsConnectionImpl.
  EXPECT_NE(connection, connection_data.connection_.get());
  EXPECT_EQ(host, connection->stream_info_.upstreamInfo()->upstreamHost());
}

TEST_F(HostImplTest, CreateConnectionHappyEyeballsWithEmptyConfig) {
  MockClusterMockPrioritySet cluster;

  // pass in empty happy_eyeballs_config
  // a default config will be created
  EXPECT_CALL(*(cluster.info_), happyEyeballsConfig()).WillRepeatedly(Return(std::nullopt));

  envoy::config::core::v3::Metadata metadata;
  Config::Metadata::mutableMetadataValue(metadata, Config::MetadataFilters::get().ENVOY_LB,
                                         Config::MetadataEnvoyLbKeys::get().CANARY)
      .set_bool_value(true);
  envoy::config::core::v3::Locality locality;
  locality.set_region("oceania");
  locality.set_zone("hello");
  locality.set_sub_zone("world");
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://[1:2:3::4]:8");
  AddressVector address_list = {
      address,
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1235"),
  };
  auto host = std::shared_ptr<Upstream::HostImpl>(*HostImpl::create(
      cluster.info_, "lyft.com", address,
      std::make_shared<const envoy::config::core::v3::Metadata>(metadata), nullptr, 1,
      std::make_shared<const envoy::config::core::v3::Locality>(locality),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 1,
      envoy::config::core::v3::UNKNOWN, address_list));

  testing::StrictMock<Event::MockDispatcher> dispatcher;
  Network::TransportSocketOptionsConstSharedPtr transport_socket_options;
  Network::ConnectionSocket::OptionsSharedPtr options;
  Network::MockTransportSocketFactory socket_factory;

  auto connection = new testing::StrictMock<Network::MockClientConnection>();
  EXPECT_CALL(*connection, setBufferLimits(0));
  EXPECT_CALL(*connection, addConnectionCallbacks(_));
  EXPECT_CALL(*connection, connectionInfoSetter());
  // Happy eyeballs config is empty, the default behavior is respecting the
  // native order of returned destination addresses.
  // The underlying connection should be created with the first address in the
  // list.
  EXPECT_CALL(dispatcher, createClientConnection_(address_list[0], _, _, _))
      .WillOnce(Return(connection));
  EXPECT_CALL(dispatcher, createTimer_(_));
  EXPECT_CALL(*connection, streamInfo());

  Envoy::Upstream::Host::CreateConnectionData connection_data =
      host->createConnection(dispatcher, options, transport_socket_options);
  // The created connection will be wrapped in a HappyEyeballsConnectionImpl.
  EXPECT_NE(connection, connection_data.connection_.get());
  EXPECT_EQ(host, connection->stream_info_.upstreamInfo()->upstreamHost());
}

// Verifies that the happy eyeballs sort of the address list runs once when the host is
// created, and not again on each connection attempt.
TEST_F(HostImplTest, HappyEyeballsSortsAddressListOncePerHost) {
  MockClusterMockPrioritySet cluster;
  envoy::config::core::v3::Metadata metadata;
  Config::Metadata::mutableMetadataValue(metadata, Config::MetadataFilters::get().ENVOY_LB,
                                         Config::MetadataEnvoyLbKeys::get().CANARY)
      .set_bool_value(true);
  envoy::config::core::v3::Locality locality;
  locality.set_region("oceania");
  locality.set_zone("hello");
  locality.set_sub_zone("world");
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://[1:2:3::4]:8");
  AddressVector address_list = {
      address,
      *Network::Utility::resolveUrl("tcp://10.0.0.1:1235"),
  };

  // Creating the host sorts the address list exactly once.
  std::shared_ptr<Upstream::HostImpl> host;
  EXPECT_LOG_CONTAINS_N_TIMES("trace", "sort address with happy_eyeballs config", 1, {
    host = std::shared_ptr<Upstream::HostImpl>(*HostImpl::create(
        cluster.info_, "lyft.com", address,
        std::make_shared<const envoy::config::core::v3::Metadata>(metadata), nullptr, 1,
        std::make_shared<const envoy::config::core::v3::Locality>(locality),
        envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 1,
        envoy::config::core::v3::UNKNOWN, address_list));
  });

  testing::StrictMock<Event::MockDispatcher> dispatcher;
  Network::TransportSocketOptionsConstSharedPtr transport_socket_options;
  Network::ConnectionSocket::OptionsSharedPtr options;

  auto connection1 = new testing::StrictMock<Network::MockClientConnection>();
  EXPECT_CALL(*connection1, setBufferLimits(0));
  EXPECT_CALL(*connection1, addConnectionCallbacks(_));
  EXPECT_CALL(*connection1, connectionInfoSetter());
  EXPECT_CALL(*connection1, streamInfo());
  auto connection2 = new testing::StrictMock<Network::MockClientConnection>();
  EXPECT_CALL(*connection2, setBufferLimits(0));
  EXPECT_CALL(*connection2, addConnectionCallbacks(_));
  EXPECT_CALL(*connection2, connectionInfoSetter());
  EXPECT_CALL(*connection2, streamInfo());
  // Both connections should be created with the first address in the list.
  EXPECT_CALL(dispatcher, createClientConnection_(address_list[0], _, _, _))
      .WillOnce(Return(connection1))
      .WillOnce(Return(connection2));
  EXPECT_CALL(dispatcher, createTimer_(_)).Times(2);

  // Creating connections reuses the sorted list and does not sort again.
  Envoy::Upstream::Host::CreateConnectionData connection_data1;
  Envoy::Upstream::Host::CreateConnectionData connection_data2;
  EXPECT_LOG_CONTAINS_N_TIMES("trace", "sort address with happy_eyeballs config", 0, {
    connection_data1 = host->createConnection(dispatcher, options, transport_socket_options);
    connection_data2 = host->createConnection(dispatcher, options, transport_socket_options);
  });
  // The created connections will be wrapped in HappyEyeballsConnectionImpls.
  EXPECT_NE(connection1, connection_data1.connection_.get());
  EXPECT_NE(connection2, connection_data2.connection_.get());
}

TEST_F(HostImplTest, HealthFlags) {
  MockClusterMockPrioritySet cluster;
  HostSharedPtr host = makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", 1);

  // To begin with, no flags are set so we're healthy.
  EXPECT_EQ(Host::Health::Healthy, host->coarseHealth());

  // Setting an unhealthy flag make the host unhealthy.
  host->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  EXPECT_EQ(Host::Health::Unhealthy, host->coarseHealth());

  // Setting a degraded flag on an unhealthy host has no effect.
  host->healthFlagSet(Host::HealthFlag::DEGRADED_ACTIVE_HC);
  EXPECT_EQ(Host::Health::Unhealthy, host->coarseHealth());

  // If the degraded flag is the only thing set, host is degraded.
  host->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
  EXPECT_EQ(Host::Health::Degraded, host->coarseHealth());

  // If the EDS and active degraded flag is set, host is degraded.
  host->healthFlagSet(Host::HealthFlag::DEGRADED_EDS_HEALTH);
  EXPECT_EQ(Host::Health::Degraded, host->coarseHealth());

  // If only the EDS degraded is set, host is degraded.
  host->healthFlagClear(Host::HealthFlag::DEGRADED_ACTIVE_HC);
  EXPECT_EQ(Host::Health::Degraded, host->coarseHealth());

  // If EDS and failed active hc is set, host is unhealthy.
  host->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  EXPECT_EQ(Host::Health::Unhealthy, host->coarseHealth());
}

TEST_F(HostImplTest, HealthStatus) {
  MockClusterMockPrioritySet cluster;
  HostSharedPtr host =
      makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", 1, 0, Host::HealthStatus::DEGRADED);

  // To begin with, no active flags are set so EDS status is used.
  EXPECT_EQ(Host::HealthStatus::DEGRADED, host->healthStatus());
  EXPECT_EQ(Host::HealthStatus::DEGRADED, host->edsHealthStatus());
  EXPECT_EQ(Host::Health::Degraded, host->coarseHealth());
  EXPECT_TRUE(host->healthFlagGet(Host::HealthFlag::DEGRADED_EDS_HEALTH));

  // Update EDS status to healthy, host should be healthy.
  host->setEdsHealthStatus(Host::HealthStatus::HEALTHY);
  EXPECT_EQ(Host::HealthStatus::HEALTHY, host->healthStatus());
  EXPECT_EQ(Host::HealthStatus::HEALTHY, host->edsHealthStatus());
  EXPECT_EQ(Host::Health::Healthy, host->coarseHealth());
  // Old EDS flags should be cleared.
  EXPECT_FALSE(host->healthFlagGet(Host::HealthFlag::DEGRADED_EDS_HEALTH));

  // Update EDS status to draining.
  host->setEdsHealthStatus(Host::HealthStatus::DRAINING);
  EXPECT_EQ(Host::HealthStatus::DRAINING, host->healthStatus());
  EXPECT_EQ(Host::HealthStatus::DRAINING, host->edsHealthStatus());
  EXPECT_EQ(Host::Health::Unhealthy, host->coarseHealth());
  // Old EDS flags should be cleared and new flag will be set.
  EXPECT_TRUE(host->healthFlagGet(Host::HealthFlag::EDS_STATUS_DRAINING));

  // Setting an active unhealthy flag make the host unhealthy.
  host->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  EXPECT_EQ(Host::HealthStatus::UNHEALTHY, host->healthStatus());
  EXPECT_EQ(Host::HealthStatus::DRAINING, host->edsHealthStatus());
  EXPECT_EQ(Host::Health::Unhealthy, host->coarseHealth());
  host->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);

  // Setting another active unhealthy flag make the host unhealthy.
  host->healthFlagSet(Host::HealthFlag::FAILED_OUTLIER_CHECK);
  EXPECT_EQ(Host::HealthStatus::UNHEALTHY, host->healthStatus());
  EXPECT_EQ(Host::HealthStatus::DRAINING, host->edsHealthStatus());
  EXPECT_EQ(Host::Health::Unhealthy, host->coarseHealth());

  // Setting a active degraded flag on an unhealthy host has no effect.
  host->healthFlagSet(Host::HealthFlag::DEGRADED_ACTIVE_HC);
  EXPECT_EQ(Host::HealthStatus::UNHEALTHY, host->healthStatus());
  EXPECT_EQ(Host::HealthStatus::DRAINING, host->edsHealthStatus());
  EXPECT_EQ(Host::Health::Unhealthy, host->coarseHealth());

  // If the active degraded flag is the only thing set, the unhealthy EDS status is used.
  host->healthFlagClear(Host::HealthFlag::FAILED_OUTLIER_CHECK);
  EXPECT_EQ(Host::HealthStatus::DRAINING, host->healthStatus());
  EXPECT_EQ(Host::HealthStatus::DRAINING, host->edsHealthStatus());
  EXPECT_EQ(Host::Health::Unhealthy, host->coarseHealth());

  // If the unhealthy EDS is removed, the active degraded flag is used.
  host->setEdsHealthStatus(Host::HealthStatus::HEALTHY);
  EXPECT_EQ(Host::HealthStatus::DEGRADED, host->healthStatus());
  EXPECT_EQ(Host::HealthStatus::HEALTHY, host->edsHealthStatus());
  EXPECT_EQ(Host::Health::Degraded, host->coarseHealth());

  // Remove the active degraded flag, host should be healthy.
  host->healthFlagClear(Host::HealthFlag::DEGRADED_ACTIVE_HC);
  EXPECT_EQ(Host::HealthStatus::HEALTHY, host->healthStatus());
  EXPECT_EQ(Host::HealthStatus::HEALTHY, host->edsHealthStatus());
  EXPECT_EQ(Host::Health::Healthy, host->coarseHealth());
}

TEST_F(HostImplTest, SkipActiveHealthCheckFlag) {
  MockClusterMockPrioritySet cluster;
  HostSharedPtr host = makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", 1);

  // To begin with, the default setting is false.
  EXPECT_EQ(false, host->disableActiveHealthCheck());
  host->setDisableActiveHealthCheck(true);
  EXPECT_EQ(true, host->disableActiveHealthCheck());
}

// Test that it's not possible to do a HostDescriptionImpl with a unix
// domain socket host and a health check config with non-zero port.
// This is a regression test for oss-fuzz issue
// https://bugs.chromium.org/p/oss-fuzz/issues/detail?id=11095
TEST_F(HostImplTest, HealthPipeAddress) {
  std::shared_ptr<MockClusterInfo> info{new NiceMock<MockClusterInfo>()};
  envoy::config::endpoint::v3::Endpoint::HealthCheckConfig config;
  config.set_port_value(8000);
  EXPECT_EQ(HostDescriptionImpl::create(info, "", *Network::Utility::resolveUrl("unix://foo"),
                                        nullptr, nullptr,
                                        std::make_shared<const envoy::config::core::v3::Locality>(
                                            envoy::config::core::v3::Locality().default_instance()),
                                        config, 1)
                .status()
                .message(),
            "Invalid host configuration: non-zero port for non-IP address");
}

// Test that a network namespace specified for a host is invalid.
TEST_F(HostImplTest, NetnsInvalid) {
  std::shared_ptr<MockClusterInfo> info{new NiceMock<MockClusterInfo>()};
  envoy::config::endpoint::v3::Endpoint::HealthCheckConfig config;
  config.set_port_value(8000);
  auto dest_addr =
      Network::Utility::parseInternetAddressAndPortNoThrow("1.2.3.4:9999", true, "/netns/filepath");
  EXPECT_EQ(
      HostDescriptionImpl::create(info, "", dest_addr, nullptr, nullptr,
                                  std::make_shared<const envoy::config::core::v3::Locality>(
                                      envoy::config::core::v3::Locality().default_instance()),
                                  config, 1)
          .status()
          .message(),
      "Invalid host configuration: hosts cannot specify network namespaces with their address");
}

TEST_F(HostImplTest, HostAddressList) {
  MockClusterMockPrioritySet cluster;
  HostSharedPtr host = makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", 1);
  const AddressVector address_list = {};
  EXPECT_TRUE(host->addressListOrNull() == nullptr);
}

// Test that hostname flag from the health check config propagates.
TEST_F(HostImplTest, HealthcheckHostname) {
  std::shared_ptr<MockClusterInfo> info{new NiceMock<MockClusterInfo>()};
  envoy::config::endpoint::v3::Endpoint::HealthCheckConfig config;
  config.set_hostname("foo");
  std::unique_ptr<HostDescriptionImpl> descr = *HostDescriptionImpl::create(
      info, "", *Network::Utility::resolveUrl("tcp://1.2.3.4:80"), nullptr, nullptr,
      std::make_shared<const envoy::config::core::v3::Locality>(
          envoy::config::core::v3::Locality().default_instance()),
      config, 1);
  EXPECT_EQ("foo", descr->hostnameForHealthChecks());
}

std::optional<Network::Socket::Option::Details>
findOptionDetails(const Network::Socket::Options& options, Network::SocketOptionName name,
                  envoy::config::core::v3::SocketOption::SocketState state,
                  Network::Socket& socket) {
  for (const auto& option : options) {
    const auto details = option->getOptionDetails(socket, state);
    if (details.has_value() && details->name_ == name) {
      return details;
    }
  }
  return std::nullopt;
}

class StaticClusterImplTest : public testing::Test, public UpstreamImplTestBase {};

TEST_F(StaticClusterImplTest, InitialHosts) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 443
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
  EXPECT_EQ("", cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->hostname());
  EXPECT_FALSE(cluster->info()->addedViaApi());
}

TEST_F(StaticClusterImplTest, LoadAssignmentEmptyHostname) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      policy:
        weighted_priority_health: true
        overprovisioning_factor: 100
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 10.0.0.1
                port_value: 443
            health_check_config:
              port_value: 8000
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ("", cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->hostname());
  EXPECT_TRUE(cluster->prioritySet().hostSetsPerPriority()[0]->weightedPriorityHealth());
  EXPECT_EQ(100, cluster->prioritySet().hostSetsPerPriority()[0]->overprovisioningFactor());
  EXPECT_FALSE(cluster->info()->addedViaApi());
}

TEST_F(StaticClusterImplTest, UpstreamBindConfigWithNetns) {
  const std::string yaml_base = R"EOF(
    name: staticcluster_with_ns_bind
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 443
    upstream_bind_config:
      source_address:
        address: 1.2.3.4
        port_value: 5678
        network_namespace_filepath: "/var/run/netns/test_ns"
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml_base);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

#if defined(__linux__)
  constexpr bool is_linux = true;
#else
  constexpr bool is_linux = false;
#endif

  if (is_linux) {
    // On Linux, this configuration should be valid.
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);
    EXPECT_NE(nullptr, cluster);
  } else {
    // On non-Linux, this should fail validation.
    EXPECT_THAT_THROWS_MESSAGE(
        createCluster(cluster_config, factory_context), EnvoyException,
        testing::HasSubstr("network namespace filepaths, but the OS is not Linux"));
  }
}

TEST_F(StaticClusterImplTest, LoadAssignmentNonEmptyHostname) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      endpoints:
      - lb_endpoints:
        - endpoint:
            hostname: foo
            address:
              socket_address:
                address: 10.0.0.1
                port_value: 443
            health_check_config:
              port_value: 8000
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ("foo", cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->hostname());
  EXPECT_FALSE(cluster->info()->addedViaApi());
}

TEST_F(StaticClusterImplTest, LoadAssignmentNonEmptyHostnameWithHealthChecks) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      endpoints:
      - lb_endpoints:
        - endpoint:
            hostname: foo
            address:
              socket_address:
                address: 10.0.0.1
                port_value: 443
            health_check_config:
              port_value: 8000
              hostname: "foo2"
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ("foo", cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->hostname());
  EXPECT_EQ("foo2",
            cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->hostnameForHealthChecks());
  EXPECT_FALSE(cluster->info()->addedViaApi());
}

TEST_F(StaticClusterImplTest, LoadAssignmentEndpointStatName) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      endpoints:
      - lb_endpoints:
        - endpoint:
            observability_name: shared.backend/a
            address:
              socket_address:
                address: 10.0.0.1
                port_value: 443
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  ASSERT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ("shared.backend/a",
            cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->observabilityName());
}

TEST_F(StaticClusterImplTest, LoadAssignmentMultiplePriorities) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      endpoints:
      - priority: 0
        lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 10.0.0.1
                port_value: 443
            health_check_config:
              port_value: 8000
        - endpoint:
            address:
              socket_address:
                address: 10.0.0.2
                port_value: 443
            health_check_config:
              port_value: 8000

      - priority: 1
        lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 10.0.0.3
                port_value: 443
            health_check_config:
              port_value: 8000
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[1]->healthyHosts().size());
  EXPECT_EQ("", cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->hostname());
  EXPECT_FALSE(cluster->info()->addedViaApi());
}

TEST_F(StaticClusterImplTest, LoadAssignmentLocality) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      endpoints:
      - locality:
          region: oceania
          zone: hello
          sub_zone: world
        lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 10.0.0.1
                port_value: 443
            health_check_config:
              port_value: 8000
        - endpoint:
            address:
              socket_address:
                address: 10.0.0.2
                port_value: 443
            health_check_config:
              port_value: 8000
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 2);
  for (int i = 0; i < 2; ++i) {
    const auto& locality = hosts[i]->locality();
    EXPECT_EQ("oceania", locality.region());
    EXPECT_EQ("hello", locality.zone());
    EXPECT_EQ("world", locality.sub_zone());
  }
  EXPECT_NE(nullptr, cluster->prioritySet().hostSetsPerPriority()[0]->localityWeights());
  EXPECT_FALSE(cluster->info()->addedViaApi());
}

// Validates that setting an EDS health value through LoadAssignment is honored for static
// clusters.
TEST_F(StaticClusterImplTest, LoadAssignmentEdsHealth) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      policy:
        overprovisioning_factor: 100
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 10.0.0.1
                port_value: 443
            health_check_config:
              port_value: 8000
          health_status: DEGRADED
  )EOF";

  NiceMock<MockClusterManager> cm;
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->degradedHosts().size());
  EXPECT_EQ(Host::Health::Degraded,
            cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->coarseHealth());
}

TEST_F(StaticClusterImplTest, AltStatName) {
  const std::string yaml = R"EOF(
    name: staticcluster
    alt_stat_name: staticcluster_stats
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 443
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });
  // Increment a stat and verify it is emitted with alt_stat_name
  cluster->info()->trafficStats()->upstream_rq_total_.inc();
  EXPECT_EQ(1UL, stats_.counter("cluster.staticcluster_stats.upstream_rq_total").value());
}

TEST_F(StaticClusterImplTest, RingHash) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: static
    lb_policy: ring_hash
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 11001
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             true);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ("envoy.load_balancing_policies.ring_hash",
            cluster->info()->loadBalancerFactory().name());
  EXPECT_TRUE(cluster->info()->addedViaApi());
}

TEST_F(StaticClusterImplTest, RoundRobinWithSlowStart) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: static
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 11001
    round_robin_lb_config:
      slow_start_config:
        slow_start_window: 60s
        aggression:
          default_value: 2.0
          runtime_key: a_key
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             true);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ("envoy.load_balancing_policies.round_robin",
            cluster->info()->loadBalancerFactory().name());
  auto slow_start_config = dynamic_cast<const Upstream::TypedRoundRobinLbConfig*>(
                               cluster->info()->loadBalancerConfig().ptr())
                               ->lb_config_.slow_start_config();
  EXPECT_EQ(std::chrono::milliseconds(60000),
            std::chrono::milliseconds(
                DurationUtil::durationToMilliseconds(slow_start_config.slow_start_window())));
  EXPECT_EQ(2.0, slow_start_config.aggression().default_value());
  EXPECT_TRUE(cluster->info()->addedViaApi());
}

TEST_F(StaticClusterImplTest, LeastRequestWithSlowStart) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: static
    lb_policy: least_request
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 11001
    least_request_lb_config:
      slow_start_config:
        slow_start_window: 60s
        aggression:
          default_value: 2.0
          runtime_key: a_key
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             true);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ("envoy.load_balancing_policies.least_request",
            cluster->info()->loadBalancerFactory().name());
  auto slow_start_config =
      dynamic_cast<
          const Extensions::LoadBalancingPolicies::LeastRequest::TypedLeastRequestLbConfig*>(
          cluster->info()->loadBalancerConfig().ptr())
          ->lb_config_.slow_start_config();
  EXPECT_EQ(std::chrono::milliseconds(60000),
            std::chrono::milliseconds(
                DurationUtil::durationToMilliseconds(slow_start_config.slow_start_window())));
  EXPECT_EQ(2.0, slow_start_config.aggression().default_value());
  EXPECT_TRUE(cluster->info()->addedViaApi());
}

TEST_F(StaticClusterImplTest, OutlierDetector) {
  const std::string yaml = R"EOF(
    name: addressportconfig
    connect_timeout: 0.25s
    type: static
    lb_policy: random
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 11001
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 11002
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  Outlier::MockDetector* detector = new Outlier::MockDetector();
  EXPECT_CALL(*detector, addChangedStateCb(_));
  cluster->setOutlierDetector(Outlier::DetectorSharedPtr{detector});
  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(2UL, cluster->info()->endpointStats().membership_healthy_.value());

  // Set a single host as having failed and fire outlier detector callbacks. This should result
  // in only a single healthy host.
  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->outlierDetector().putResult(
      Outlier::Result::ExtOriginRequestFailed, std::optional<uint64_t>(503));
  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->healthFlagSet(
      Host::HealthFlag::FAILED_OUTLIER_CHECK);
  detector->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->info()->endpointStats().membership_healthy_.value());
  EXPECT_NE(cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts()[0],
            cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);

  // Bring the host back online.
  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->healthFlagClear(
      Host::HealthFlag::FAILED_OUTLIER_CHECK);
  detector->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
  EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(2UL, cluster->info()->endpointStats().membership_healthy_.value());
}

// A health change re-partitions only the host's priority, or every priority with the guard off.
TEST_F(StaticClusterImplTest, HealthChangeRepartitionsOnlyHostPriority) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      endpoints:
      - priority: 0
        lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 10.0.0.1
                port_value: 443
      - priority: 1
        lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 10.0.0.2
                port_value: 443
  )EOF";

  for (const bool guard : {true, false}) {
    SCOPED_TRACE(guard);
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues(
        {{"envoy.reloadable_features.incremental_health_transition", guard ? "true" : "false"}});

    envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

    Outlier::MockDetector* detector = new Outlier::MockDetector();
    EXPECT_CALL(*detector, addChangedStateCb(_));
    cluster->setOutlierDetector(Outlier::DetectorSharedPtr{detector});
    cluster->initialize([] { return absl::OkStatus(); });

    const auto& host_sets = cluster->prioritySet().hostSetsPerPriority();
    ASSERT_EQ(2UL, host_sets.size());
    const auto p0_healthy = host_sets[0]->healthyHostsPtr();
    const HostSharedPtr p1_host = host_sets[1]->hosts()[0];

    std::vector<uint32_t> updated_priorities;
    MockPriorityUpdateCallback priority_update_cb;
    EXPECT_CALL(priority_update_cb, Call)
        .WillRepeatedly([&](uint32_t priority, const HostVector&, const HostVector&) {
          updated_priorities.push_back(priority);
          return absl::OkStatus();
        });
    auto priority_update_handle =
        cluster->prioritySet().addPriorityUpdateCb(priority_update_cb.AsStdFunction());

    p1_host->healthFlagSet(Host::HealthFlag::FAILED_OUTLIER_CHECK);
    detector->runCallbacks(p1_host);

    EXPECT_TRUE(host_sets[1]->healthyHosts().empty());
    if (guard) {
      EXPECT_EQ(std::vector<uint32_t>{1}, updated_priorities);
      EXPECT_EQ(p0_healthy, host_sets[0]->healthyHostsPtr());
    } else {
      EXPECT_EQ((std::vector<uint32_t>{0, 1}), updated_priorities);
      EXPECT_NE(p0_healthy, host_sets[0]->healthyHostsPtr());
    }
  }
}

// A health change for a host whose priority has no host set re-partitions every priority.
TEST_F(StaticClusterImplTest, HealthChangeForUnknownPriorityRepartitionsAll) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 10.0.0.1
                port_value: 443
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  Outlier::MockDetector* detector = new Outlier::MockDetector();
  EXPECT_CALL(*detector, addChangedStateCb(_));
  cluster->setOutlierDetector(Outlier::DetectorSharedPtr{detector});
  cluster->initialize([] { return absl::OkStatus(); });

  const HostSharedPtr host = cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0];
  host->healthFlagSet(Host::HealthFlag::FAILED_OUTLIER_CHECK);
  host->priority(5);
  EXPECT_ENVOY_BUG(detector->runCallbacks(host), "health change for host at priority 5");
}

TEST_F(StaticClusterImplTest, HealthyStat) {
  const std::string yaml = R"EOF(
    name: addressportconfig
    connect_timeout: 0.25s
    type: static
    lb_policy: random
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 11001
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 11002
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  Outlier::MockDetector* outlier_detector = new NiceMock<Outlier::MockDetector>();
  cluster->setOutlierDetector(Outlier::DetectorSharedPtr{outlier_detector});

  std::shared_ptr<MockHealthChecker> health_checker(new NiceMock<MockHealthChecker>());
  cluster->setHealthChecker(health_checker);

  MockInitializeCallback initialize_cb;
  cluster->initialize(initialize_cb.AsStdFunction());

  EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_degraded_.value());

  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->healthFlagClear(
      Host::HealthFlag::FAILED_ACTIVE_HC);
  health_checker->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0],
                               HealthTransition::Changed, HealthState::Healthy);
  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->healthFlagClear(
      Host::HealthFlag::FAILED_ACTIVE_HC);
  EXPECT_CALL(initialize_cb, Call).WillOnce(Return(absl::OkStatus()));
  health_checker->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1],
                               HealthTransition::Changed, HealthState::Healthy);

  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->healthFlagSet(
      Host::HealthFlag::FAILED_OUTLIER_CHECK);
  outlier_detector->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_degraded_.value());

  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->healthFlagSet(
      Host::HealthFlag::FAILED_ACTIVE_HC);
  health_checker->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0],
                               HealthTransition::Changed, HealthState::Unhealthy);
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_degraded_.value());

  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->healthFlagClear(
      Host::HealthFlag::FAILED_OUTLIER_CHECK);
  outlier_detector->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_degraded_.value());

  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->healthFlagClear(
      Host::HealthFlag::FAILED_ACTIVE_HC);
  health_checker->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0],
                               HealthTransition::Changed, HealthState::Healthy);
  EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(2UL, cluster->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_degraded_.value());

  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->healthFlagSet(
      Host::HealthFlag::FAILED_OUTLIER_CHECK);
  outlier_detector->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_degraded_.value());

  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->healthFlagSet(
      Host::HealthFlag::FAILED_ACTIVE_HC);
  health_checker->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1],
                               HealthTransition::Changed, HealthState::Unhealthy);
  EXPECT_EQ(0UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_degraded_.value());

  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->healthFlagSet(
      Host::HealthFlag::DEGRADED_ACTIVE_HC);
  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->healthFlagClear(
      Host::HealthFlag::FAILED_ACTIVE_HC);
  health_checker->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1],
                               HealthTransition::Changed, HealthState::Healthy);
  EXPECT_EQ(0UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->degradedHosts().size());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(1UL, cluster->info()->endpointStats().membership_degraded_.value());

  // Mark the endpoint as unhealthy. This should decrement the degraded stat.
  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->healthFlagSet(
      Host::HealthFlag::FAILED_ACTIVE_HC);
  health_checker->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1],
                               HealthTransition::Changed, HealthState::Unhealthy);
  EXPECT_EQ(0UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(0UL, cluster->prioritySet().hostSetsPerPriority()[0]->degradedHosts().size());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_degraded_.value());

  // Go back to degraded.
  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->healthFlagClear(
      Host::HealthFlag::FAILED_ACTIVE_HC);
  health_checker->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1],
                               HealthTransition::Changed, HealthState::Healthy);
  EXPECT_EQ(0UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->degradedHosts().size());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(1UL, cluster->info()->endpointStats().membership_degraded_.value());

  // Then go healthy.
  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->healthFlagClear(
      Host::HealthFlag::DEGRADED_ACTIVE_HC);
  health_checker->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1],
                               HealthTransition::Changed, HealthState::Healthy);
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(0UL, cluster->prioritySet().hostSetsPerPriority()[0]->degradedHosts().size());
  EXPECT_EQ(1UL, cluster->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_degraded_.value());
}

TEST_F(StaticClusterImplTest, InitialHostsDisableHC) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 11001
                health_check_config:
                  disable_active_health_check: true
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 11002
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  Outlier::MockDetector* outlier_detector = new NiceMock<Outlier::MockDetector>();
  cluster->setOutlierDetector(Outlier::DetectorSharedPtr{outlier_detector});

  std::shared_ptr<MockHealthChecker> health_checker(new NiceMock<MockHealthChecker>());
  cluster->setHealthChecker(health_checker);

  MockInitializeCallback initialize_cb;
  cluster->initialize(initialize_cb.AsStdFunction());

  // The endpoint with disabled active health check should not be set FAILED_ACTIVE_HC
  // at beginning.
  const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(2UL, hosts.size());
  EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
  EXPECT_TRUE(hosts[1]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));

  // The endpoint with disabled active health check is considered healthy.
  EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(0UL, cluster->info()->endpointStats().membership_degraded_.value());

  // Perform a health check for the second host, and then the initialization is finished.
  EXPECT_CALL(initialize_cb, Call).WillOnce(Return(absl::OkStatus()));
  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->healthFlagClear(
      Host::HealthFlag::FAILED_ACTIVE_HC);
  health_checker->runCallbacks(cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0],
                               HealthTransition::Changed, HealthState::Healthy);
  EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
}

TEST_F(StaticClusterImplTest, UrlConfig) {
  const std::string yaml = R"EOF(
    name: addressportconfig
    connect_timeout: 0.25s
    type: static
    lb_policy: random
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 11001
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.2
                    port_value: 11002
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ(1024U, cluster->info()->resourceManager(ResourcePriority::Default).connections().max());
  EXPECT_EQ(1024U,
            cluster->info()->resourceManager(ResourcePriority::Default).pendingRequests().max());
  EXPECT_EQ(1024U, cluster->info()->resourceManager(ResourcePriority::Default).requests().max());
  EXPECT_EQ(3U, cluster->info()->resourceManager(ResourcePriority::Default).retries().max());
  EXPECT_EQ(1024U, cluster->info()->resourceManager(ResourcePriority::High).connections().max());
  EXPECT_EQ(1024U,
            cluster->info()->resourceManager(ResourcePriority::High).pendingRequests().max());
  EXPECT_EQ(1024U, cluster->info()->resourceManager(ResourcePriority::High).requests().max());
  EXPECT_EQ(3U, cluster->info()->resourceManager(ResourcePriority::High).retries().max());
  EXPECT_EQ(0U, cluster->info()->maxRequestsPerConnection());
  EXPECT_EQ(::Envoy::Http2::Utility::OptionsLimits::DEFAULT_HPACK_TABLE_SIZE,
            cluster->info()->httpProtocolOptions().http2Options().hpack_table_size().value());
  EXPECT_EQ("envoy.load_balancing_policies.random", cluster->info()->loadBalancerFactory().name());
  EXPECT_THAT(
      std::list<std::string>({"10.0.0.1:11001", "10.0.0.2:11002"}),
      ContainerEq(hostListToAddresses(cluster->prioritySet().hostSetsPerPriority()[0]->hosts())));
  EXPECT_EQ(2UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());
  cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->healthChecker().setUnhealthy(
      HealthCheckHostMonitor::UnhealthyType::ImmediateHealthCheckFail);
}

TEST_F(StaticClusterImplTest, UnsupportedLBType) {
  const std::string yaml = R"EOF(
    name: addressportconfig
    connect_timeout: 0.25s
    type: static
    lb_policy: fakelbtype
    load_assignment:
      cluster_name: addressportconfig
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address: { address: 192.168.1.1, port_value: 22 }
              socket_address: { address: 192.168.1.2, port_value: 44 }
  )EOF";

  EXPECT_THROW(
      {
        envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

        Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr,
                                                                   nullptr, false);
        std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);
      },
      EnvoyException);
}

// load_balancing_policy should be used when lb_policy is set to LOAD_BALANCING_POLICY_CONFIG.
TEST_F(StaticClusterImplTest, LoadBalancingPolicyWithLbPolicy) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: static
    lb_policy: LOAD_BALANCING_POLICY_CONFIG
    load_balancing_policy:
      policies:
        - typed_extension_config:
            name: custom_lb
            typed_config:
              "@type": type.googleapis.com/google.protobuf.Struct
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 11001
  )EOF";

  NiceMock<MockTypedLoadBalancerFactory> factory;
  EXPECT_CALL(factory, name()).WillRepeatedly(Return("custom_lb"));
  Registry::InjectFactory<TypedLoadBalancerFactory> registered_factory(factory);

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             true);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_TRUE(cluster->info()->addedViaApi());
  EXPECT_TRUE(cluster->info()->loadBalancerConfig().has_value());
}

// lb_policy is set to LOAD_BALANCING_POLICY_CONFIG and has no load_balancing_policy.
TEST_F(StaticClusterImplTest, LoadBalancingPolicyWithoutConfiguration) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: static
    lb_policy: LOAD_BALANCING_POLICY_CONFIG
    load_assignment:
      endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 10.0.0.1
                  port_value: 11001
  )EOF";

  NiceMock<MockTypedLoadBalancerFactory> factory;
  EXPECT_CALL(factory, name()).WillRepeatedly(Return("custom_lb"));
  Registry::InjectFactory<TypedLoadBalancerFactory> registered_factory(factory);

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             true);

  EXPECT_THROW_WITH_MESSAGE(
      {
        std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);
      },
      EnvoyException, "cluster: field load_balancing_policy need to be set");
}

// load_balancing_policy is set and common_lb_config is set.
TEST_F(StaticClusterImplTest, LoadBalancingPolicyWithCommonLbConfig) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: static
    load_balancing_policy:
      policies:
        - typed_extension_config:
            name: custom_lb
            typed_config:
              "@type": type.googleapis.com/google.protobuf.Struct
    common_lb_config:
      update_merge_window: 1s
    load_assignment:
      endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 10.0.0.1
                  port_value: 11001
  )EOF";

  NiceMock<MockTypedLoadBalancerFactory> factory;
  EXPECT_CALL(factory, name()).WillRepeatedly(Return("custom_lb"));
  Registry::InjectFactory<TypedLoadBalancerFactory> registered_factory(factory);

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             true);

  EXPECT_NO_THROW({
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);
  });
}

// load_balancing_policy is set and some fields in common_lb_config are set.
TEST_F(StaticClusterImplTest, LoadBalancingPolicyWithCommonLbConfigAndSpecificFields) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: static
    load_balancing_policy:
      policies:
        - typed_extension_config:
            name: custom_lb
            typed_config:
              "@type": type.googleapis.com/google.protobuf.Struct
    common_lb_config:
      locality_weighted_lb_config: {}
    load_assignment:
      endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 10.0.0.1
                  port_value: 11001
  )EOF";

  NiceMock<MockTypedLoadBalancerFactory> factory;
  EXPECT_CALL(factory, name()).WillRepeatedly(Return("custom_lb"));
  Registry::InjectFactory<TypedLoadBalancerFactory> registered_factory(factory);

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             true);

  EXPECT_THROW_WITH_MESSAGE(
      {
        std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);
      },
      EnvoyException,
      "cluster: load_balancing_policy cannot be combined with partial fields "
      "(zone_aware_lb_config, "
      "locality_weighted_lb_config, consistent_hashing_lb_config) of common_lb_config");
}

// load_balancing_policy is set and lb_subset_config is set.
TEST_F(StaticClusterImplTest, LoadBalancingPolicyWithLbSubsetConfig) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: static
    load_balancing_policy:
      policies:
        - typed_extension_config:
            name: custom_lb
            typed_config:
              "@type": type.googleapis.com/google.protobuf.Struct
    lb_subset_config:
      fallback_policy: ANY_ENDPOINT
      subset_selectors:
        - keys: [ "x" ]
    load_assignment:
      endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 10.0.0.1
                  port_value: 11001
  )EOF";

  NiceMock<MockTypedLoadBalancerFactory> factory;
  EXPECT_CALL(factory, name()).WillRepeatedly(Return("custom_lb"));
  Registry::InjectFactory<TypedLoadBalancerFactory> registered_factory(factory);

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             true);

  EXPECT_THROW_WITH_MESSAGE(
      {
        std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);
      },
      EnvoyException, "cluster: load_balancing_policy cannot be combined with lb_subset_config");
}

// Empty lb_subset_config is set and it should be ignored.
TEST_F(StaticClusterImplTest, EmptyLbSubsetConfig) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: static
    lb_policy: ROUND_ROBIN
    lb_subset_config: {}
    load_assignment:
      endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 10.0.0.1
                  port_value: 11001
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             true);

  auto cluster = createCluster(cluster_config, factory_context);

  EXPECT_EQ(cluster->info()->loadBalancerFactory().name(),
            "envoy.load_balancing_policies.round_robin");
}

// Verify that if Envoy does not have a factory for any of the load balancing policies specified in
// the load balancing policy config, it is an error.
TEST_F(StaticClusterImplTest, LbPolicyConfigThrowsExceptionIfNoLbPoliciesFound) {
  const std::string yaml = fmt::format(R"EOF(
    name: cluster_1
    connect_timeout: 0.250s
    type: STATIC
    load_balancing_policy:
      policies:
      - typed_extension_config:
          name: envoy.load_balancers.unknown_lb_1
      - typed_extension_config:
          name: envoy.load_balancers.unknown_lb_2
    load_assignment:
      cluster_name: cluster_1
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 8000
  )EOF");

  NiceMock<MockTypedLoadBalancerFactory> factory;
  EXPECT_CALL(factory, name()).WillRepeatedly(Return("custom_lb"));
  Registry::InjectFactory<TypedLoadBalancerFactory> registered_factory(factory);

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             true);

  EXPECT_THROW_WITH_MESSAGE(
      {
        std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);
      },
      EnvoyException,
      "cluster: didn't find a registered load balancer factory implementation for cluster: "
      "'cluster_1' with names from [envoy.load_balancers.unknown_lb_1, "
      "envoy.load_balancers.unknown_lb_2]");
}

// load_balancing_policy should also be used when lb_policy is set to something else besides
// LOAD_BALANCING_POLICY_CONFIG.
TEST_F(StaticClusterImplTest, LoadBalancingPolicyWithOtherLbPolicy) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: static
    lb_policy: ROUND_ROBIN
    load_balancing_policy:
      policies:
        - typed_extension_config:
            name: custom_lb
            typed_config:
              "@type": type.googleapis.com/google.protobuf.Struct
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 11001
  )EOF";

  NiceMock<MockTypedLoadBalancerFactory> factory;
  EXPECT_CALL(factory, name()).WillRepeatedly(Return("custom_lb"));
  Registry::InjectFactory<TypedLoadBalancerFactory> registered_factory(factory);

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             true);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_TRUE(cluster->info()->addedViaApi());
}

// load_balancing_policy should also be used when lb_policy is omitted.
TEST_F(StaticClusterImplTest, LoadBalancingPolicyWithoutLbPolicy) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: static
    load_balancing_policy:
      policies:
        - typed_extension_config:
            name: custom_lb
            typed_config:
              "@type": type.googleapis.com/google.protobuf.Struct
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 10.0.0.1
                    port_value: 11001
  )EOF";

  NiceMock<MockTypedLoadBalancerFactory> factory;
  EXPECT_CALL(factory, name()).WillRepeatedly(Return("custom_lb"));
  Registry::InjectFactory<TypedLoadBalancerFactory> registered_factory(factory);

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             true);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);
  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_TRUE(cluster->info()->addedViaApi());
}

TEST_F(StaticClusterImplTest, MalformedHostIP) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  EXPECT_THROW_WITH_MESSAGE(std::shared_ptr<StaticClusterImpl> cluster =
                                createCluster(cluster_config, factory_context);
                            , EnvoyException,
                            "malformed IP address: foo.bar.com. Consider setting resolver_name or "
                            "setting cluster type to 'STRICT_DNS' or 'LOGICAL_DNS'");
}

// Test for oss-fuzz issue #11329
// (https://bugs.chromium.org/p/oss-fuzz/issues/detail?id=11329). If no
// hosts were specified in endpoints but a priority value > 0 there, a
// crash would happen.
TEST_F(StaticClusterImplTest, NoHostsTest) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    load_assignment:
      cluster_name: foo
      endpoints:
      - priority: 1
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);

  cluster->initialize([] { return absl::OkStatus(); });

  EXPECT_EQ(0UL, cluster->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
}

TEST_F(StaticClusterImplTest, SourceAddressPriorityWitExtraSourceAddress) {
  envoy::config::cluster::v3::Cluster config;
  config.set_name("staticcluster");
  config.mutable_connect_timeout();

  {
    // If the cluster manager gets a source address from the bootstrap proto, use it.
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);

    std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);

    Network::Address::InstanceConstSharedPtr remote_address =
        std::make_shared<Network::Address::Ipv4Instance>("3.4.5.6", 80, nullptr);
    EXPECT_EQ("1.2.3.5:0", cluster->info()
                               ->getUpstreamLocalAddressSelector()
                               ->getUpstreamLocalAddress(remote_address, nullptr, {})
                               .address_->asString());
  }

  {
    // Test extra_source_addresses from bootstrap.
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");
    server_context_.cluster_manager_.mutableBindConfig()
        .add_extra_source_addresses()
        ->mutable_address()
        ->set_address("2001::1");

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);

    Network::Address::InstanceConstSharedPtr remote_address =
        std::make_shared<Network::Address::Ipv4Instance>("3.4.5.6", 80, nullptr);
    EXPECT_EQ("1.2.3.5:0", cluster->info()
                               ->getUpstreamLocalAddressSelector()
                               ->getUpstreamLocalAddress(remote_address, nullptr, {})
                               .address_->asString());
    Network::Address::InstanceConstSharedPtr v6_remote_address =
        std::make_shared<Network::Address::Ipv6Instance>("2001::3", 80, nullptr);
    EXPECT_EQ("[2001::1]:0", cluster->info()
                                 ->getUpstreamLocalAddressSelector()
                                 ->getUpstreamLocalAddress(v6_remote_address, nullptr, {})
                                 .address_->asString());
  }

  {
    // Test no same IP version in multiple source addresses.
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");
    server_context_.cluster_manager_.mutableBindConfig().clear_extra_source_addresses();

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);

    Network::Address::InstanceConstSharedPtr v6_remote_address =
        std::make_shared<Network::Address::Ipv6Instance>("2001::3", 80, nullptr);
    EXPECT_EQ("1.2.3.5:0", cluster->info()
                               ->getUpstreamLocalAddressSelector()
                               ->getUpstreamLocalAddress(v6_remote_address, nullptr, {})
                               .address_->asString());
  }

  {
    // Test two same IP version addresses.
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");
    server_context_.cluster_manager_.mutableBindConfig().clear_extra_source_addresses();
    server_context_.cluster_manager_.mutableBindConfig()
        .add_extra_source_addresses()
        ->mutable_address()
        ->set_address("1.2.3.6");

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);

    EXPECT_THROW_WITH_MESSAGE(
        std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context),
        EnvoyException,
        "Bootstrap's upstream binding config has two same IP version source addresses. Only two "
        "different IP version source addresses can be supported in BindConfig's source_address and "
        "extra_source_addresses/additional_source_addresses fields");
  }

  {
    // Test more than two multiple source addresses
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");
    server_context_.cluster_manager_.mutableBindConfig().clear_extra_source_addresses();
    server_context_.cluster_manager_.mutableBindConfig()
        .add_extra_source_addresses()
        ->mutable_address()
        ->set_address("2001::1");
    server_context_.cluster_manager_.mutableBindConfig()
        .add_extra_source_addresses()
        ->mutable_address()
        ->set_address("2001::2");

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);

    EXPECT_THROW_WITH_MESSAGE(
        std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context),
        EnvoyException,
        "Bootstrap's upstream binding config has more than one extra/additional source addresses. "
        "Only one extra/additional source can be supported in BindConfig's "
        "extra_source_addresses/additional_source_addresses field");
  }

  {
    // Test missing bootstrap source_address with extra source address.
    server_context_.cluster_manager_.mutableBindConfig().clear_source_address();
    server_context_.cluster_manager_.mutableBindConfig().clear_extra_source_addresses();
    server_context_.cluster_manager_.mutableBindConfig()
        .add_extra_source_addresses()
        ->mutable_address()
        ->set_address("1.2.3.6");

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);

    EXPECT_THROW_WITH_MESSAGE(std::shared_ptr<StaticClusterImpl> cluster =
                                  createCluster(config, factory_context),
                              EnvoyException,
                              "Bootstrap's upstream binding config has extra/additional source "
                              "addresses but no source_address. Extra/additional addresses cannot "
                              "be specified if source_address is not set.");
  }

  {
    // Test non IP address case.
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");
    server_context_.cluster_manager_.mutableBindConfig().clear_extra_source_addresses();
    server_context_.cluster_manager_.mutableBindConfig()
        .add_extra_source_addresses()
        ->mutable_address()
        ->set_address("2001::1");

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);

    Network::Address::InstanceConstSharedPtr v6_remote_address =
        *Network::Address::PipeInstance::create("/test");
    EXPECT_EQ("1.2.3.5:0", cluster->info()
                               ->getUpstreamLocalAddressSelector()
                               ->getUpstreamLocalAddress(v6_remote_address, nullptr, {})
                               .address_->asString());
  }

  const std::string cluster_address = "5.6.7.8";
  config.mutable_upstream_bind_config()->mutable_source_address()->set_address(cluster_address);
  {
    // Verify source address from cluster config is used when present.
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);

    Network::Address::InstanceConstSharedPtr remote_address =
        std::make_shared<Network::Address::Ipv4Instance>("3.4.5.6", 80, nullptr);
    EXPECT_EQ(cluster_address, cluster->info()
                                   ->getUpstreamLocalAddressSelector()
                                   ->getUpstreamLocalAddress(remote_address, nullptr, {})
                                   .address_->ip()
                                   ->addressAsString());
  }

  {
    // Test cluster config has more than two multiple source addresses
    config.mutable_upstream_bind_config()->mutable_source_address()->set_address(cluster_address);
    config.mutable_upstream_bind_config()
        ->add_extra_source_addresses()
        ->mutable_address()
        ->set_address("2001::1");
    config.mutable_upstream_bind_config()
        ->add_extra_source_addresses()
        ->mutable_address()
        ->set_address("2001::2");
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);

    EXPECT_THROW_WITH_MESSAGE(
        std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context),
        EnvoyException,
        "Cluster staticcluster's upstream binding config has more than one "
        "extra/additional source addresses. Only one extra/additional source can be "
        "supported in BindConfig's extra_source_addresses/additional_source_addresses field");
  }

  {
    // Test missing cluster config source_address with extra source address.
    config.mutable_upstream_bind_config()->clear_source_address();
    config.mutable_upstream_bind_config()->clear_extra_source_addresses();
    config.mutable_upstream_bind_config()
        ->add_extra_source_addresses()
        ->mutable_address()
        ->set_address("2001::1");

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);

    EXPECT_THROW_WITH_MESSAGE(
        std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context),
        EnvoyException,
        "Cluster staticcluster's upstream binding config has extra/additional source "
        "addresses but no source_address. Extra/additional addresses cannot "
        "be specified if source_address is not set.");
  }

  {
    // The source address from cluster config takes precedence over one from the bootstrap proto.
    config.mutable_upstream_bind_config()->mutable_source_address()->set_address(cluster_address);
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");
    config.mutable_upstream_bind_config()->clear_extra_source_addresses();

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);

    Network::Address::InstanceConstSharedPtr remote_address =
        std::make_shared<Network::Address::Ipv4Instance>("3.4.5.6", 80, nullptr);
    EXPECT_EQ(cluster_address, cluster->info()
                                   ->getUpstreamLocalAddressSelector()
                                   ->getUpstreamLocalAddress(remote_address, nullptr, {})
                                   .address_->ip()
                                   ->addressAsString());
  }

  {
    // The bootstrap config using IPv6 address and the cluster config using IPv4 address, ensure
    // the bootstrap config will be ignored.
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "2001::1");
    config.mutable_upstream_bind_config()->clear_extra_source_addresses();
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    ;
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);
    Network::Address::InstanceConstSharedPtr v6_remote_address =
        std::make_shared<Network::Address::Ipv6Instance>("2001::3", 80, nullptr);
    EXPECT_EQ(cluster_address, cluster->info()
                                   ->getUpstreamLocalAddressSelector()
                                   ->getUpstreamLocalAddress(v6_remote_address, nullptr, {})
                                   .address_->ip()
                                   ->addressAsString());
  }
}

#if defined(__linux__)
// With validate_network_namespaces set, a cluster whose upstream bind config references a
// non-existent network namespace is rejected at config load time.
TEST_F(StaticClusterImplTest, UpstreamBindConfigInvalidNetworkNamespace) {
  envoy::config::cluster::v3::Cluster config;
  config.set_name("staticcluster");
  config.mutable_connect_timeout();
  config.mutable_upstream_bind_config()->set_validate_network_namespaces(true);
  auto* source_address = config.mutable_upstream_bind_config()->mutable_source_address();
  source_address->set_address("1.2.3.4");
  source_address->set_port_value(0);
  source_address->set_network_namespace_filepath("/run/netns/envoy_does_not_exist_test_ns");

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  EXPECT_THROW_WITH_REGEX(std::shared_ptr<StaticClusterImpl> cluster =
                              createCluster(config, factory_context),
                          EnvoyException, "failed to open network namespace file");
}

// Without validate_network_namespaces, the invalid network namespace is not validated at config
// load time, so cluster creation succeeds (preserving the pre-existing behavior).
TEST_F(StaticClusterImplTest, UpstreamBindConfigInvalidNetworkNamespaceNotValidated) {
  envoy::config::cluster::v3::Cluster config;
  config.set_name("staticcluster");
  config.mutable_connect_timeout();
  auto* source_address = config.mutable_upstream_bind_config()->mutable_source_address();
  source_address->set_address("1.2.3.4");
  source_address->set_port_value(0);
  source_address->set_network_namespace_filepath("/run/netns/envoy_does_not_exist_test_ns");

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  EXPECT_NO_THROW(createCluster(config, factory_context));
}

// With validate_network_namespaces set, extra source addresses are validated as well.
TEST_F(StaticClusterImplTest, UpstreamBindConfigInvalidNetworkNamespaceExtraSourceAddress) {
  envoy::config::cluster::v3::Cluster config;
  config.set_name("staticcluster");
  config.mutable_connect_timeout();
  config.mutable_upstream_bind_config()->set_validate_network_namespaces(true);
  auto* source_address = config.mutable_upstream_bind_config()->mutable_source_address();
  source_address->set_address("1.2.3.4");
  source_address->set_port_value(0);
  auto* extra_source_address =
      config.mutable_upstream_bind_config()->add_extra_source_addresses()->mutable_address();
  extra_source_address->set_address("2001::1");
  extra_source_address->set_port_value(0);
  extra_source_address->set_network_namespace_filepath("/run/netns/envoy_does_not_exist_test_ns");

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  EXPECT_THROW_WITH_REGEX(std::shared_ptr<StaticClusterImpl> cluster =
                              createCluster(config, factory_context),
                          EnvoyException, "failed to open network namespace file");
}
#endif

TEST_F(StaticClusterImplTest, SourceAddressPriorityWithDeprecatedAdditionalSourceAddress) {
  envoy::config::cluster::v3::Cluster config;
  config.set_name("staticcluster");
  config.mutable_connect_timeout();

  {
    // Test more than two multiple source addresses
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");
    server_context_.cluster_manager_.mutableBindConfig()
        .add_additional_source_addresses()
        ->set_address("2001::1");
    server_context_.cluster_manager_.mutableBindConfig()
        .add_extra_source_addresses()
        ->mutable_address()
        ->set_address("2001::1");
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    ;
    EXPECT_THROW_WITH_MESSAGE(
        std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context),
        EnvoyException,
        "Can't specify both `extra_source_addresses` and `additional_source_addresses` in the "
        "Bootstrap's upstream binding config");
    server_context_.cluster_manager_.mutableBindConfig().clear_extra_source_addresses();
    server_context_.cluster_manager_.mutableBindConfig().clear_additional_source_addresses();
  }

  {
    // Test additional_source_addresses from bootstrap.
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");
    server_context_.cluster_manager_.mutableBindConfig()
        .add_additional_source_addresses()
        ->set_address("2001::1");
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    ;
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);
    Network::Address::InstanceConstSharedPtr remote_address =
        std::make_shared<Network::Address::Ipv4Instance>("3.4.5.6", 80, nullptr);
    EXPECT_EQ("1.2.3.5:0", cluster->info()
                               ->getUpstreamLocalAddressSelector()
                               ->getUpstreamLocalAddress(remote_address, nullptr, {})
                               .address_->asString());
    Network::Address::InstanceConstSharedPtr v6_remote_address =
        std::make_shared<Network::Address::Ipv6Instance>("2001::3", 80, nullptr);
    EXPECT_EQ("[2001::1]:0", cluster->info()
                                 ->getUpstreamLocalAddressSelector()
                                 ->getUpstreamLocalAddress(v6_remote_address, nullptr, {})
                                 .address_->asString());
  }

  {
    // Test no same IP version in multiple source addresses.
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");
    server_context_.cluster_manager_.mutableBindConfig().clear_additional_source_addresses();
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    ;
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);
    Network::Address::InstanceConstSharedPtr v6_remote_address =
        std::make_shared<Network::Address::Ipv6Instance>("2001::3", 80, nullptr);
    EXPECT_EQ("1.2.3.5:0", cluster->info()
                               ->getUpstreamLocalAddressSelector()
                               ->getUpstreamLocalAddress(v6_remote_address, nullptr, {})
                               .address_->asString());
  }

  {
    // Test two same IP version addresses.
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");
    server_context_.cluster_manager_.mutableBindConfig().clear_additional_source_addresses();
    server_context_.cluster_manager_.mutableBindConfig()
        .add_additional_source_addresses()
        ->set_address("1.2.3.6");
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    ;
    EXPECT_THROW_WITH_MESSAGE(
        std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context),
        EnvoyException,
        "Bootstrap's upstream binding config has two same IP version source addresses. Only two "
        "different IP version source addresses can be supported in BindConfig's source_address and "
        "extra_source_addresses/additional_source_addresses fields");
  }

  {
    // Test more than two multiple source addresses
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");
    server_context_.cluster_manager_.mutableBindConfig().clear_additional_source_addresses();
    server_context_.cluster_manager_.mutableBindConfig()
        .add_additional_source_addresses()
        ->set_address("2001::1");
    server_context_.cluster_manager_.mutableBindConfig()
        .add_additional_source_addresses()
        ->set_address("2001::2");
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    ;
    EXPECT_THROW_WITH_MESSAGE(std::shared_ptr<StaticClusterImpl> cluster =
                                  createCluster(config, factory_context),
                              EnvoyException,
                              "Bootstrap's upstream binding config has more than one "
                              "extra/additional source addresses. Only "
                              "one extra/additional source can be supported in BindConfig's "
                              "extra_source_addresses/additional_source_addresses field");
  }

  {
    // Test non IP address case.
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");
    server_context_.cluster_manager_.mutableBindConfig().clear_additional_source_addresses();
    server_context_.cluster_manager_.mutableBindConfig()
        .add_additional_source_addresses()
        ->set_address("2001::1");
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    ;
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);
    Network::Address::InstanceConstSharedPtr v6_remote_address =
        *Network::Address::PipeInstance::create("/test");
    EXPECT_EQ("1.2.3.5:0", cluster->info()
                               ->getUpstreamLocalAddressSelector()
                               ->getUpstreamLocalAddress(v6_remote_address, nullptr, {})
                               .address_->asString());
  }

  const std::string cluster_address = "5.6.7.8";
  config.mutable_upstream_bind_config()->mutable_source_address()->set_address(cluster_address);
  {
    // Test cluster config has more than two multiple source addresses
    config.mutable_upstream_bind_config()->mutable_source_address()->set_address(cluster_address);
    config.mutable_upstream_bind_config()->add_additional_source_addresses()->set_address(
        "2001::1");
    config.mutable_upstream_bind_config()->add_additional_source_addresses()->set_address(
        "2001::2");
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    ;
    EXPECT_THROW_WITH_MESSAGE(
        std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context),
        EnvoyException,
        "Cluster staticcluster's upstream binding config has more than one "
        "extra/additional source addresses. Only one extra/additional source can be "
        "supported in BindConfig's extra_source_addresses/additional_source_addresses field");
  }

  {
    // The source address from cluster config takes precedence over one from the bootstrap proto.
    server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
        "1.2.3.5");
    config.mutable_upstream_bind_config()->clear_additional_source_addresses();
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    ;
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);
    Network::Address::InstanceConstSharedPtr remote_address =
        std::make_shared<Network::Address::Ipv4Instance>("3.4.5.6", 80, nullptr);
    EXPECT_EQ(cluster_address, cluster->info()
                                   ->getUpstreamLocalAddressSelector()
                                   ->getUpstreamLocalAddress(remote_address, nullptr, {})
                                   .address_->ip()
                                   ->addressAsString());
  }
}

// LEDS is not supported with a static cluster at the moment.
TEST_F(StaticClusterImplTest, LedsUnsupported) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          leds_cluster_locality_config:
            leds_collection_name: xdstp://foo/leds_collection_name
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  EXPECT_THROW_WITH_MESSAGE(
      std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context),
      EnvoyException,
      "LEDS is only supported when EDS is used. Static cluster staticcluster cannot use LEDS.");
}

// Test ability to register custom local address selector.
TEST_F(StaticClusterImplTest, CustomUpstreamLocalAddressSelector) {

  TestUpstreamLocalAddressSelectorFactory factory;
  Registry::InjectFactory<UpstreamLocalAddressSelectorFactory> registration(factory);
  envoy::config::cluster::v3::Cluster config;
  config.set_name("staticcluster");
  config.mutable_connect_timeout();
  Protobuf::Empty empty;
  auto address_selector_config =
      server_context_.cluster_manager_.mutableBindConfig().mutable_local_address_selector();
  std::ignore = address_selector_config->mutable_typed_config()->PackFrom(empty);
  address_selector_config->set_name("test.upstream.local.address.selector");
  server_context_.cluster_manager_.mutableBindConfig().mutable_source_address()->set_address(
      "1.2.3.5");
  server_context_.cluster_manager_.mutableBindConfig()
      .add_extra_source_addresses()
      ->mutable_address()
      ->set_address("2001::1");
  server_context_.cluster_manager_.mutableBindConfig()
      .add_extra_source_addresses()
      ->mutable_address()
      ->set_address("1.2.3.6");

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);

  Network::Address::InstanceConstSharedPtr v6_remote_address =
      std::make_shared<Network::Address::Ipv6Instance>("2001::3", 80, nullptr);
  EXPECT_EQ("[2001::1]:0", cluster->info()
                               ->getUpstreamLocalAddressSelector()
                               ->getUpstreamLocalAddress(v6_remote_address, nullptr, {})
                               .address_->asString());
  Network::Address::InstanceConstSharedPtr remote_address =
      std::make_shared<Network::Address::Ipv4Instance>("3.4.5.6", 80, nullptr);
  EXPECT_EQ("1.2.3.6:0", cluster->info()
                             ->getUpstreamLocalAddressSelector()
                             ->getUpstreamLocalAddress(remote_address, nullptr, {})
                             .address_->asString());
  EXPECT_EQ("1.2.3.5:0", cluster->info()
                             ->getUpstreamLocalAddressSelector()
                             ->getUpstreamLocalAddress(remote_address, nullptr, {})
                             .address_->asString());
}

// Records what createLocalAddressSelectorWithConfig() receives.
class ConfigRecordingLocalAddressSelectorFactory : public UpstreamLocalAddressSelectorFactory {
public:
  absl::StatusOr<UpstreamLocalAddressSelectorConstSharedPtr> createLocalAddressSelectorWithConfig(
      const Protobuf::Message& config, Server::Configuration::ServerFactoryContext& context,
      Stats::Scope& stats_scope, std::vector<UpstreamLocalAddress> upstream_local_addresses,
      absl::string_view cluster_name, bool uses_bootstrap_bind_config) const override {
    config_value_ = Protobuf::DynamicCastMessage<Protobuf::StringValue>(config).value();
    context_ = &context;
    stats_scope_ = &stats_scope;
    cluster_name_ = std::string(cluster_name);
    uses_bootstrap_bind_config_ = uses_bootstrap_bind_config;
    return TestUpstreamLocalAddressSelectorFactory().createLocalAddressSelector(
        std::move(upstream_local_addresses), cluster_name_);
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::StringValue>();
  }

  std::string name() const override { return "test.config.recording.local.address.selector"; }

  mutable std::string config_value_;
  mutable Server::Configuration::ServerFactoryContext* context_{};
  mutable Stats::Scope* stats_scope_{};
  mutable std::string cluster_name_;
  mutable std::optional<bool> uses_bootstrap_bind_config_;
};

void setRecordingLocalAddressSelector(envoy::config::core::v3::BindConfig& bind_config) {
  bind_config.mutable_source_address()->set_address("1.2.3.5");
  auto* selector_config = bind_config.mutable_local_address_selector();
  selector_config->set_name("test.config.recording.local.address.selector");
  Protobuf::StringValue value;
  value.set_value("selector-config");
  std::ignore = selector_config->mutable_typed_config()->PackFrom(value);
}

// A selector factory that overrides createLocalAddressSelectorWithConfig() gets its unpacked
// typed_config, the server context, the cluster's stats scope, and the cluster name.
TEST_F(StaticClusterImplTest, LocalAddressSelectorReceivesConfig) {
  ConfigRecordingLocalAddressSelectorFactory factory;
  Registry::InjectFactory<UpstreamLocalAddressSelectorFactory> registration(factory);
  envoy::config::cluster::v3::Cluster config;
  config.set_name("staticcluster");
  config.mutable_connect_timeout();
  setRecordingLocalAddressSelector(*config.mutable_upstream_bind_config());

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);

  EXPECT_EQ("selector-config", factory.config_value_);
  EXPECT_EQ(&server_context_, factory.context_);
  EXPECT_EQ(&cluster->info()->statsScope(), factory.stats_scope_);
  EXPECT_EQ("staticcluster", factory.cluster_name_);
  EXPECT_EQ(false, factory.uses_bootstrap_bind_config_);
  Network::Address::InstanceConstSharedPtr remote_address =
      std::make_shared<Network::Address::Ipv4Instance>("3.4.5.6", 80, nullptr);
  EXPECT_EQ("1.2.3.5:0", cluster->info()
                             ->getUpstreamLocalAddressSelector()
                             ->getUpstreamLocalAddress(remote_address, nullptr, {})
                             .address_->asString());
}

// A cluster without its own bind config gets a selector from the bootstrap's bind config, which
// still receives the name of the cluster.
TEST_F(StaticClusterImplTest, BootstrapLocalAddressSelectorReceivesClusterName) {
  ConfigRecordingLocalAddressSelectorFactory factory;
  Registry::InjectFactory<UpstreamLocalAddressSelectorFactory> registration(factory);
  setRecordingLocalAddressSelector(server_context_.cluster_manager_.mutableBindConfig());
  envoy::config::cluster::v3::Cluster config;
  config.set_name("staticcluster");
  config.mutable_connect_timeout();

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);

  EXPECT_EQ("selector-config", factory.config_value_);
  EXPECT_EQ("staticcluster", factory.cluster_name_);
  EXPECT_EQ(true, factory.uses_bootstrap_bind_config_);
}

// A factory that overrides neither creation method fails the cluster instead of crashing.
TEST_F(StaticClusterImplTest, LocalAddressSelectorWithoutCreateMethodIsRejected) {
  class NoCreateLocalAddressSelectorFactory : public UpstreamLocalAddressSelectorFactory {
  public:
    ProtobufTypes::MessagePtr createEmptyConfigProto() override {
      return std::make_unique<Protobuf::StringValue>();
    }
    std::string name() const override { return "test.no.create.local.address.selector"; }
  };
  NoCreateLocalAddressSelectorFactory factory;
  Registry::InjectFactory<UpstreamLocalAddressSelectorFactory> registration(factory);
  envoy::config::cluster::v3::Cluster config;
  config.set_name("staticcluster");
  config.mutable_connect_timeout();
  auto* selector_config = config.mutable_upstream_bind_config()->mutable_local_address_selector();
  selector_config->set_name("test.no.create.local.address.selector");
  std::ignore = selector_config->mutable_typed_config()->PackFrom(Protobuf::StringValue());

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  EXPECT_THAT_THROWS_MESSAGE(
      createCluster(config, factory_context), EnvoyException,
      testing::HasSubstr("must override createLocalAddressSelectorWithConfig()"));
}

TEST_F(StaticClusterImplTest, HappyEyeballsConfig) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    upstream_connection_options:
      happy_eyeballs_config:
        first_address_family_version: V4
        first_address_family_count: 1
  )EOF";
  auto cluster_config = parseClusterFromV3Yaml(yaml);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);
  cluster->initialize([] { return absl::OkStatus(); });
  envoy::config::cluster::v3::UpstreamConnectionOptions::HappyEyeballsConfig expected_config;
  expected_config.set_first_address_family_version(
      envoy::config::cluster::v3::UpstreamConnectionOptions::V4);
  uint32_t expected_count(1);
  expected_config.mutable_first_address_family_count()->set_value(expected_count);
  EXPECT_TRUE(cluster->info()->happyEyeballsConfig().has_value());
  EXPECT_EQ(cluster->info()->happyEyeballsConfig()->first_address_family_version(),
            envoy::config::cluster::v3::UpstreamConnectionOptions::V4);
  EXPECT_EQ(cluster->info()->happyEyeballsConfig()->first_address_family_count().value(),
            expected_count);
}

class ClusterImplTest : public testing::Test, public UpstreamImplTestBase {};

// Test that the correct feature() is set when close_connections_on_host_health_failure is
// configured.
TEST_F(ClusterImplTest, CloseConnectionsOnHostHealthFailure) {
  auto dns_resolver = std::make_shared<Network::MockDnsResolver>();

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    close_connections_on_host_health_failure: true
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF";
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  auto cluster = *createStrictDnsCluster(cluster_config, factory_context, dns_resolver);

  EXPECT_TRUE(cluster->info()->features() &
              ClusterInfo::Features::CLOSE_CONNECTIONS_ON_HOST_HEALTH_FAILURE);
}

class TestBatchUpdateCb : public PrioritySet::BatchUpdateCb {
public:
  TestBatchUpdateCb(HostVectorSharedPtr hosts, HostsPerLocalitySharedPtr hosts_per_locality)
      : hosts_(hosts), hosts_per_locality_(hosts_per_locality) {}

  void batchUpdate(PrioritySet::HostUpdateCb& host_update_cb) override {
    // Add the host from P1 to P0.
    {
      HostVector hosts_added{hosts_->front()};
      HostVector hosts_removed{};
      host_update_cb.updateHosts(
          0,
          updateHostsParams(hosts_, hosts_per_locality_,
                            std::make_shared<const HealthyHostVector>(*hosts_),
                            hosts_per_locality_),
          {}, hosts_added, hosts_removed, std::nullopt, std::nullopt);
    }

    // Remove the host from P1.
    {
      HostVectorSharedPtr empty_hosts = std::make_shared<HostVector>();
      HostVector hosts_added{};
      HostVector hosts_removed{hosts_->front()};
      host_update_cb.updateHosts(
          1,
          updateHostsParams(empty_hosts, HostsPerLocalityImpl::empty(),
                            std::make_shared<const HealthyHostVector>(*empty_hosts),
                            HostsPerLocalityImpl::empty()),
          {}, hosts_added, hosts_removed, std::nullopt, std::nullopt);
    }
  }

  HostVectorSharedPtr hosts_;
  HostsPerLocalitySharedPtr hosts_per_locality_;
  TestRandomGenerator random_;
};

TEST_F(StaticClusterImplTest, AppendBindAddressNoPortOption) {
  NiceMock<Network::MockSocket> socket;

  if (!ENVOY_SOCKET_IP_BIND_ADDRESS_NO_PORT.hasValue()) {
    GTEST_SKIP() << "IP_BIND_ADDRESS_NO_PORT is not supported on this platform";
  }

  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: static
    upstream_bind_config:
      source_address:
        address: 127.0.0.6
        port_value: 0
    load_assignment:
      cluster_name: staticcluster
      endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 80
  )EOF";

  envoy::config::cluster::v3::Cluster config;
  TestUtility::loadFromYaml(yaml, config);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  Network::Address::InstanceConstSharedPtr remote_address =
      std::make_shared<Network::Address::Ipv4Instance>("3.4.5.6", 80, nullptr);

  {
    // port 0, guard ON -> option present.
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);
    auto upstream_local_address =
        cluster->info()->getUpstreamLocalAddressSelector()->getUpstreamLocalAddress(remote_address,
                                                                                    nullptr, {});
    auto option = findOptionDetails(*upstream_local_address.socket_options_,
                                    ENVOY_SOCKET_IP_BIND_ADDRESS_NO_PORT,
                                    envoy::config::core::v3::SocketOption::STATE_PREBIND, socket);
    EXPECT_TRUE(option.has_value());
  }

  {
    // port 0, guard OFF -> option absent.
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues(
        {{"envoy.reloadable_features.upstream_bind_config_fix_port_exhaustion", "false"}});
    std::shared_ptr<StaticClusterImpl> cluster = createCluster(config, factory_context);
    auto upstream_local_address =
        cluster->info()->getUpstreamLocalAddressSelector()->getUpstreamLocalAddress(remote_address,
                                                                                    nullptr, {});
    auto option = findOptionDetails(*upstream_local_address.socket_options_,
                                    ENVOY_SOCKET_IP_BIND_ADDRESS_NO_PORT,
                                    envoy::config::core::v3::SocketOption::STATE_PREBIND, socket);
    EXPECT_FALSE(option.has_value());
  }

  {
    // non-zero port -> option absent regardless of guard.
    const std::string yaml_nonzero_port = R"EOF(
      name: staticcluster
      connect_timeout: 0.25s
      type: static
      upstream_bind_config:
        source_address:
          address: 127.0.0.6
          port_value: 5000
      load_assignment:
        cluster_name: staticcluster
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 127.0.0.1
                    port_value: 80
    )EOF";
    envoy::config::cluster::v3::Cluster config_nonzero_port;
    TestUtility::loadFromYaml(yaml_nonzero_port, config_nonzero_port);
    std::shared_ptr<StaticClusterImpl> cluster =
        createCluster(config_nonzero_port, factory_context);
    auto upstream_local_address =
        cluster->info()->getUpstreamLocalAddressSelector()->getUpstreamLocalAddress(remote_address,
                                                                                    nullptr, {});
    auto option = findOptionDetails(*upstream_local_address.socket_options_,
                                    ENVOY_SOCKET_IP_BIND_ADDRESS_NO_PORT,
                                    envoy::config::core::v3::SocketOption::STATE_PREBIND, socket);
    EXPECT_FALSE(option.has_value());
  }
}

// Test creating and extending a priority set.
TEST(PrioritySet, Extend) {
  PrioritySetImpl priority_set;
  priority_set.getOrCreateHostSet(0);

  uint32_t priority_changes = 0;
  uint32_t membership_changes = 0;
  uint32_t last_priority = 0;
  auto priority_update_cb = priority_set.addPriorityUpdateCb(
      [&](uint32_t priority, const HostVector&, const HostVector&) {
        last_priority = priority;
        ++priority_changes;
        return absl::OkStatus();
      });
  auto member_update_cb = priority_set.addMemberUpdateCb([&](const HostVector&, const HostVector&) {
    ++membership_changes;
    return absl::OkStatus();
  });

  // The initial priority set starts with priority level 0.
  EXPECT_EQ(1, priority_set.hostSetsPerPriority().size());
  EXPECT_EQ(0, priority_set.hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0, priority_set.hostSetsPerPriority()[0]->priority());

  // Add priorities 1 and 2, ensure the callback is called, and that the new
  // host sets are created with the correct priority.
  EXPECT_EQ(0, priority_changes);
  EXPECT_EQ(0, membership_changes);
  EXPECT_EQ(0, priority_set.getOrCreateHostSet(2).hosts().size());
  EXPECT_EQ(3, priority_set.hostSetsPerPriority().size());
  // No-op host set creation does not trigger callbacks.
  EXPECT_EQ(0, priority_changes);
  EXPECT_EQ(0, membership_changes);
  EXPECT_EQ(last_priority, 0);
  EXPECT_EQ(1, priority_set.hostSetsPerPriority()[1]->priority());
  EXPECT_EQ(2, priority_set.hostSetsPerPriority()[2]->priority());

  // Now add hosts for priority 1, and ensure they're added and subscribers are notified.
  std::shared_ptr<MockClusterInfo> info{new NiceMock<MockClusterInfo>()};
  auto time_source = std::make_unique<NiceMock<MockTimeSystem>>();
  HostVectorSharedPtr hosts(new HostVector({makeTestHost(info, "tcp://127.0.0.1:80")}));
  HostsPerLocalitySharedPtr hosts_per_locality = std::make_shared<HostsPerLocalityImpl>();
  HostLookupMapConstSharedPtr fake_cross_priority_host_map =
      std::make_shared<FlatHostLookupMap>(std::make_shared<HostMap>());
  {
    HostVector hosts_added{hosts->front()};
    HostVector hosts_removed{};

    priority_set.updateHosts(
        1,
        updateHostsParams(hosts, hosts_per_locality,
                          std::make_shared<const HealthyHostVector>(*hosts), hosts_per_locality),
        {}, hosts_added, hosts_removed, std::nullopt, std::nullopt, fake_cross_priority_host_map);
  }
  EXPECT_EQ(1, priority_changes);
  EXPECT_EQ(1, membership_changes);
  EXPECT_EQ(last_priority, 1);
  EXPECT_EQ(1, priority_set.hostSetsPerPriority()[1]->hosts().size());

  // Simply verify the set and get the cross-priority host map is working properly in the priority
  // set.
  EXPECT_EQ(fake_cross_priority_host_map.get(), priority_set.crossPriorityHostMap().get());

  // Test iteration.
  int i = 0;
  for (auto& host_set : priority_set.hostSetsPerPriority()) {
    EXPECT_EQ(host_set.get(), priority_set.hostSetsPerPriority()[i++].get());
  }

  // Test batch host updates. Verify that we can move a host without triggering intermediate host
  // updates.

  // We're going to do a noop host change, so add a callback to assert that we're not announcing
  // any host changes.
  auto member_update_cb2 =
      priority_set.addMemberUpdateCb([&](const HostVector& added, const HostVector& removed) {
        EXPECT_TRUE(added.empty() && removed.empty());
        return absl::OkStatus();
      });

  TestBatchUpdateCb batch_update(hosts, hosts_per_locality);
  priority_set.batchHostUpdate(batch_update);

  // We expect to see two priority changes, but only one membership change.
  EXPECT_EQ(3, priority_changes);
  EXPECT_EQ(2, membership_changes);
}

// A host set factory and the snapshot hooks, exercised with SnapshotHostSet.
class HostSetHooksTest : public testing::Test {
protected:
  // Gives `priority_set`'s priority 0 the flat hosts `hosts`, with no localities.
  static void setHosts(PrioritySetImpl& priority_set, const HostVector& hosts,
                       const HostVector& hosts_added, const HostVector& hosts_removed) {
    priority_set.updateHosts(0,
                             HostSetImpl::partitionHosts(std::make_shared<HostVector>(hosts),
                                                         HostsPerLocalityImpl::empty()),
                             nullptr, hosts_added, hosts_removed, std::nullopt, std::nullopt);
  }

  HostSharedPtr makeHost(uint32_t index) {
    return makeTestHost(info_, fmt::format("tcp://10.0.0.{}:80", index));
  }

  static std::vector<std::string> addresses(const HostVector& hosts) {
    std::vector<std::string> out;
    for (const auto& host : hosts) {
      out.push_back(host->address()->asString());
    }
    std::sort(out.begin(), out.end());
    return out;
  }

  std::shared_ptr<MockClusterInfo> info_{new NiceMock<MockClusterInfo>()};
};

// Setting a factory replaces the existing empty host sets and creates later priorities with it.
TEST_F(HostSetHooksTest, FactoryCreatesHostSets) {
  MainPrioritySetImpl priority_set;
  priority_set.setHostSetFactory(&SnapshotHostSet::create);
  EXPECT_EQ(&SnapshotHostSet::create, priority_set.hostSetFactory());
  priority_set.getOrCreateHostSet(1);
  for (const auto& host_set : priority_set.hostSetsPerPriority()) {
    EXPECT_NE(nullptr, dynamic_cast<const SnapshotHostSet*>(host_set.get()));
  }
}

// Other components may hold references to existing host sets, so a factory set after one exists is
// a bug and does not replace them.
TEST_F(HostSetHooksTest, FactoryAfterHostSetsIsABug) {
  PrioritySetImpl priority_set;
  const HostSet* host_set = &priority_set.getOrCreateHostSet(0);
  EXPECT_ENVOY_BUG(priority_set.setHostSetFactory(&SnapshotHostSet::create),
                   "host set factory set after host sets were created");
  EXPECT_EQ(host_set, priority_set.hostSetsPerPriority()[0].get());
  EXPECT_EQ(nullptr, priority_set.hostSetFactory());
}

// On the main thread, a snapshot passed to updateHosts() is adopted by the host set, and the delta
// still runs the callbacks and keeps the cross-priority host map in step.
TEST_F(HostSetHooksTest, MainThreadAdoptsSnapshot) {
  MainPrioritySetImpl priority_set;
  priority_set.setHostSetFactory(&SnapshotHostSet::create);
  priority_set.getOrCreateHostSet(0);
  HostVector member_added;
  HostVector member_removed;
  auto member_cb =
      priority_set.addMemberUpdateCb([&](const HostVector& added, const HostVector& removed) {
        member_added = added;
        member_removed = removed;
      });
  uint32_t priority_cb_calls = 0;
  auto priority_cb = priority_set.addPriorityUpdateCb(
      [&](uint32_t, const HostVector&, const HostVector&) { ++priority_cb_calls; });

  const HostSharedPtr h1 = makeHost(1);
  const HostSharedPtr h2 = makeHost(2);
  const auto adopt = [&](const HostVector& hosts, const HostVector& added,
                         const HostVector& removed) {
    auto snapshot = SnapshotHostSet::makeSnapshot(HostSetImpl::partitionHosts(
        std::make_shared<HostVector>(hosts), HostsPerLocalityImpl::empty()));
    priority_set.updateHosts(0, HostSetImpl::snapshotUpdateHostsParams(snapshot), nullptr, added,
                             removed, std::nullopt, std::nullopt);
    EXPECT_EQ(snapshot, priority_set.hostSetsPerPriority()[0]->snapshot());
  };

  adopt({h1, h2}, {h1, h2}, {});
  EXPECT_EQ(addresses({h1, h2}), addresses(member_added));
  EXPECT_TRUE(member_removed.empty());
  EXPECT_EQ(1, priority_cb_calls);
  EXPECT_NE(nullptr, priority_set.crossPriorityHostMap()->findHost(h1->address()->asString()));

  adopt({h2}, {}, {h1});
  EXPECT_TRUE(member_added.empty());
  EXPECT_EQ(addresses({h1}), addresses(member_removed));
  EXPECT_EQ(addresses({h2}), addresses(priority_set.hostSetsPerPriority()[0]->hosts()));
  EXPECT_EQ(nullptr, priority_set.crossPriorityHostMap()->findHost(h1->address()->asString()));
  EXPECT_EQ(1, priority_set.hostSetsPerPriority()[0]->hostCounts().hosts);
}

// A worker priority set with the main thread's factory adopts its snapshot in place.
TEST_F(HostSetHooksTest, WorkerAdoptsSnapshot) {
  MainPrioritySetImpl main;
  main.setHostSetFactory(&SnapshotHostSet::create);
  main.getOrCreateHostSet(0);
  const HostVector added{makeHost(1), makeHost(2)};
  setHosts(main, added, added, {});
  const auto snapshot = main.hostSetsPerPriority()[0]->snapshot();
  ASSERT_NE(nullptr, snapshot);

  PrioritySetImpl worker;
  worker.setHostSetFactory(main.hostSetFactory());
  worker.updateHosts(0, HostSetImpl::snapshotUpdateHostsParams(snapshot), nullptr, added, {},
                     std::nullopt, std::nullopt);
  const HostSet& worker_set = *worker.hostSetsPerPriority()[0];
  EXPECT_NE(nullptr, dynamic_cast<const SnapshotHostSet*>(&worker_set));
  EXPECT_EQ(snapshot, worker_set.snapshot());
  EXPECT_EQ(addresses(added), addresses(worker_set.hosts()));
  EXPECT_EQ(addresses(added), addresses(worker_set.healthyHosts()));
}

// The snapshot params carry only the snapshot; the flat views are null.
TEST_F(HostSetHooksTest, SnapshotUpdateHostsParams) {
  const auto snapshot = SnapshotHostSet::makeSnapshot({});
  const auto params = HostSetImpl::snapshotUpdateHostsParams(snapshot);
  EXPECT_EQ(snapshot, params.snapshot);
  EXPECT_EQ(nullptr, params.hosts);
  EXPECT_EQ(nullptr, params.healthy_hosts);
  EXPECT_EQ(nullptr, params.degraded_hosts);
  EXPECT_EQ(nullptr, params.excluded_hosts);
  EXPECT_EQ(nullptr, params.hosts_per_locality);
}

// A plain host set given a snapshot keeps its flat views, which the snapshot leaves null.
TEST_F(HostSetHooksTest, SnapshotDoesNotInstallFlatViews) {
  PrioritySetImpl priority_set;
  const HostVector added{makeHost(1)};
  setHosts(priority_set, added, added, {});
  priority_set.updateHosts(
      0, HostSetImpl::snapshotUpdateHostsParams(SnapshotHostSet::makeSnapshot({})), nullptr, {}, {},
      std::nullopt, std::nullopt);
  EXPECT_EQ(addresses(added), addresses(priority_set.hostSetsPerPriority()[0]->hosts()));
}

// The count getters match the vector sizes, and the excluded check follows partitionHosts().
TEST_F(HostSetHooksTest, CountsAndExclusion) {
  const HostSharedPtr healthy = makeHost(1);
  const HostSharedPtr degraded = makeHost(2);
  degraded->healthFlagSet(Host::HealthFlag::DEGRADED_ACTIVE_HC);
  const HostSharedPtr excluded = makeHost(3);
  excluded->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  excluded->healthFlagSet(Host::HealthFlag::PENDING_ACTIVE_HC);
  auto hosts = std::make_shared<HostVector>(HostVector{healthy, degraded, excluded});

  PrioritySetImpl priority_set;
  priority_set.updateHosts(0, HostSetImpl::partitionHosts(hosts, HostsPerLocalityImpl::empty()),
                           nullptr, *hosts, {}, std::nullopt, std::nullopt);
  const HostSet& host_set = *priority_set.hostSetsPerPriority()[0];
  const HostCounts counts = host_set.hostCounts();
  EXPECT_EQ(host_set.hosts().size(), counts.hosts);
  EXPECT_EQ(host_set.healthyHosts().size(), counts.healthy);
  EXPECT_EQ(host_set.degradedHosts().size(), counts.degraded);
  EXPECT_EQ(host_set.excludedHosts().size(), counts.excluded);
  EXPECT_EQ(1, counts.excluded);
  EXPECT_FALSE(HostSetImpl::excludedByHealthFlags(*healthy));
  EXPECT_TRUE(HostSetImpl::excludedByHealthFlags(*excluded));
}

// Adds 100 hosts to P0 and 50 hosts to P1.
class TestMultiPriorityBatchUpdateCb : public PrioritySet::BatchUpdateCb {
public:
  TestMultiPriorityBatchUpdateCb(std::shared_ptr<MockClusterInfo> info) : info_(info) {}

  void batchUpdate(PrioritySet::HostUpdateCb& host_update_cb) override {
    HostVectorSharedPtr hosts_p0 = std::make_shared<HostVector>();
    for (int i = 0; i < 100; i++) {
      hosts_p0->push_back(makeTestHost(info_, fmt::format("tcp://127.0.0.{}:80", i)));
    }
    HostsPerLocalitySharedPtr hosts_per_locality_p0 = std::make_shared<HostsPerLocalityImpl>();
    host_update_cb.updateHosts(
        0,
        updateHostsParams(hosts_p0, hosts_per_locality_p0,
                          std::make_shared<const HealthyHostVector>(*hosts_p0),
                          hosts_per_locality_p0),
        {}, *hosts_p0, {}, std::nullopt, std::nullopt);

    HostVectorSharedPtr hosts_p1 = std::make_shared<HostVector>();
    for (int i = 0; i < 50; i++) {
      hosts_p1->push_back(makeTestHost(info_, fmt::format("tcp://127.1.0.{}:80", i)));
    }
    HostsPerLocalitySharedPtr hosts_per_locality_p1 = std::make_shared<HostsPerLocalityImpl>();
    host_update_cb.updateHosts(
        1,
        updateHostsParams(hosts_p1, hosts_per_locality_p1,
                          std::make_shared<const HealthyHostVector>(*hosts_p1),
                          hosts_per_locality_p1),
        {}, *hosts_p1, {}, std::nullopt, std::nullopt);
  }

  std::shared_ptr<MockClusterInfo> info_;
};

// Verify MemberUpdateCb fires once per batch while PriorityUpdateCb fires per priority.
// This is important for consumers like load balancers that can coalesce work
// by tracking dirty priorities in PriorityUpdateCb and refreshing in MemberUpdateCb.
TEST(PrioritySet, BatchUpdateMemberCallbackFiresOnce) {
  PrioritySetImpl priority_set;
  priority_set.getOrCreateHostSet(0);

  std::shared_ptr<MockClusterInfo> info{new NiceMock<MockClusterInfo>()};

  uint32_t priority_cb_count = 0;
  uint32_t member_cb_count = 0;
  absl::flat_hash_set<uint32_t> dirty_priorities;

  auto priority_update_cb = priority_set.addPriorityUpdateCb(
      [&](uint32_t priority, const HostVector&, const HostVector&) {
        priority_cb_count++;
        dirty_priorities.insert(priority);
        return absl::OkStatus();
      });

  auto member_update_cb = priority_set.addMemberUpdateCb([&](const HostVector&, const HostVector&) {
    member_cb_count++;
    EXPECT_THAT(dirty_priorities, UnorderedElementsAre(0, 1));
    dirty_priorities.clear();
  });

  TestMultiPriorityBatchUpdateCb batch_update(info);
  priority_set.batchHostUpdate(batch_update);

  // PriorityUpdateCb fires once per priority (2 priorities updated).
  EXPECT_EQ(2, priority_cb_count);
  // MemberUpdateCb fires once for the entire batch.
  EXPECT_EQ(1, member_cb_count);
  // Dirty set was cleared inside MemberUpdateCb.
  EXPECT_TRUE(dirty_priorities.empty());

  // Final state should have all hosts.
  EXPECT_EQ(100, priority_set.hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(50, priority_set.hostSetsPerPriority()[1]->hosts().size());
}

// Verify that batchHostUpdate() skips member update callbacks when no priorities were updated,
// and restores legacy unconditional callbacks when the runtime guard is disabled.
TEST(PrioritySet, NoOpBatchUpdateRuntimeGuard) {
  PrioritySetImpl priority_set;
  int priority_cb_count = 0;
  int member_cb_count = 0;

  auto priority_update_cb =
      priority_set.addPriorityUpdateCb([&](uint32_t, const HostVector&, const HostVector&) {
        priority_cb_count++;
        return absl::OkStatus();
      });
  auto member_update_cb = priority_set.addMemberUpdateCb(
      [&](const HostVector&, const HostVector&) { member_cb_count++; });

  class NoOpBatchUpdateCb : public PrioritySet::BatchUpdateCb {
  public:
    void batchUpdate(PrioritySet::HostUpdateCb&) override {}
  };

  NoOpBatchUpdateCb noop_batch;

  // With the guard enabled (default), an empty batch does not fire member update callbacks.
  priority_set.batchHostUpdate(noop_batch);
  EXPECT_EQ(0, priority_cb_count);
  EXPECT_EQ(0, member_cb_count);

  // With the guard disabled, legacy behavior fires member update callbacks unconditionally.
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.skip_empty_batch_host_update_callbacks", "false"}});
  priority_set.batchHostUpdate(noop_batch);
  EXPECT_EQ(0, priority_cb_count);
  EXPECT_EQ(1, member_cb_count);
}

// Helper class used to test MainPrioritySetImpl.
class TestMainPrioritySetImpl : public MainPrioritySetImpl {
public:
  HostMapConstSharedPtr constHostMapForTest() { return const_cross_priority_host_map_; }
  HostMapSharedPtr mutableHostMapForTest() { return mutable_cross_priority_host_map_; }
};

// Test that the priority set in the main thread can work correctly.
TEST(PrioritySet, MainPrioritySetTest) {
  TestMainPrioritySetImpl priority_set;
  priority_set.getOrCreateHostSet(0);

  std::shared_ptr<MockClusterInfo> info{new NiceMock<MockClusterInfo>()};
  auto time_source = std::make_unique<NiceMock<MockTimeSystem>>();
  HostVectorSharedPtr hosts(new HostVector({makeTestHost(info, "tcp://127.0.0.1:80")}));
  HostsPerLocalitySharedPtr hosts_per_locality = std::make_shared<HostsPerLocalityImpl>();

  // The host map is initially empty or null.
  EXPECT_TRUE(priority_set.constHostMapForTest()->empty());
  EXPECT_EQ(nullptr, priority_set.mutableHostMapForTest().get());

  {
    HostVector hosts_added{hosts->front()};
    HostVector hosts_removed{};

    priority_set.updateHosts(1,
                             updateHostsParams(hosts, hosts_per_locality,
                                               std::make_shared<const HealthyHostVector>(*hosts),
                                               hosts_per_locality),
                             {}, hosts_added, hosts_removed, std::nullopt);
  }

  // Only mutable host map can be updated directly. Read only host map will not be updated before
  // `crossPriorityHostMap` is called.
  EXPECT_TRUE(priority_set.constHostMapForTest()->empty());
  EXPECT_FALSE(priority_set.mutableHostMapForTest()->empty());

  // Mutable host map will be moved to read only host map after `crossPriorityHostMap` is called.
  HostMapSharedPtr host_map = priority_set.mutableHostMapForTest();
  priority_set.crossPriorityHostMap();
  EXPECT_EQ(host_map.get(), priority_set.constHostMapForTest().get());
  EXPECT_EQ(nullptr, priority_set.mutableHostMapForTest().get());

  {
    HostVector hosts_added{};
    HostVector hosts_removed{hosts->front()};

    priority_set.updateHosts(1,
                             updateHostsParams(hosts, hosts_per_locality,
                                               std::make_shared<const HealthyHostVector>(*hosts),
                                               hosts_per_locality),
                             {}, hosts_added, hosts_removed, std::nullopt);
  }

  // New mutable host map will be created and all update will be applied to new mutable host map.
  // Read only host map will not be updated before `crossPriorityHostMap` is called.
  EXPECT_EQ(host_map.get(), priority_set.constHostMapForTest().get());
  EXPECT_TRUE((priority_set.mutableHostMapForTest().get() != nullptr &&
               priority_set.mutableHostMapForTest().get() != host_map.get()));

  // Again, mutable host map will be moved to read only host map after `crossPriorityHostMap` is
  // called.
  host_map = priority_set.mutableHostMapForTest();
  priority_set.crossPriorityHostMap();
  EXPECT_EQ(host_map.get(), priority_set.constHostMapForTest().get());
  EXPECT_EQ(nullptr, priority_set.mutableHostMapForTest().get());
}

// Test the cross priority host map of the main thread priority set with both the flat and the
// persistent backing.
class MainPrioritySetCrossPriorityHostMapTest : public testing::TestWithParam<bool> {
protected:
  MainPrioritySetCrossPriorityHostMapTest() {
    if (GetParam()) {
      priority_set_.usePersistentCrossPriorityHostMap();
    }
    priority_set_.getOrCreateHostSet(0);
  }

  HostSharedPtr makeHost(const std::string& url, uint32_t priority = 0) {
    return makeTestHost(info_, url, 1, priority);
  }

  void updateHosts(uint32_t priority, const HostVector& hosts, const HostVector& hosts_added,
                   const HostVector& hosts_removed) {
    auto hosts_ptr = std::make_shared<const HostVector>(hosts);
    priority_set_.updateHosts(priority,
                              updateHostsParams(hosts_ptr, hosts_per_locality_,
                                                std::make_shared<const HealthyHostVector>(hosts),
                                                hosts_per_locality_),
                              {}, hosts_added, hosts_removed, std::nullopt);
  }

  MainPrioritySetImpl priority_set_;
  std::shared_ptr<MockClusterInfo> info_{new NiceMock<MockClusterInfo>()};
  HostsPerLocalitySharedPtr hosts_per_locality_{std::make_shared<HostsPerLocalityImpl>()};
};

INSTANTIATE_TEST_SUITE_P(PersistentBacking, MainPrioritySetCrossPriorityHostMapTest,
                         testing::Bool());

TEST_P(MainPrioritySetCrossPriorityHostMapTest, AddRemoveAndSnapshotIsolation) {
  EXPECT_TRUE(priority_set_.crossPriorityHostMap()->empty());

  HostSharedPtr host_a = makeHost("tcp://127.0.0.1:80");
  HostSharedPtr host_b = makeHost("tcp://127.0.0.1:81");
  updateHosts(0, {host_a, host_b}, {host_a, host_b}, {});
  HostLookupMapConstSharedPtr snapshot = priority_set_.crossPriorityHostMap();
  EXPECT_EQ(GetParam(), dynamic_cast<const PersistentHostLookupMap*>(snapshot.get()) != nullptr);
  EXPECT_FALSE(snapshot->empty());
  EXPECT_EQ(2, snapshot->size());
  EXPECT_EQ(host_a, snapshot->findHost("127.0.0.1:80"));
  EXPECT_EQ(host_b, snapshot->findHost("127.0.0.1:81"));
  EXPECT_EQ(nullptr, snapshot->findHost("127.0.0.1:82"));
  HostMap visited;
  snapshot->forEach([&visited](absl::string_view address, const HostSharedPtr& host) {
    visited.emplace(address, host);
  });
  EXPECT_EQ((HostMap{{"127.0.0.1:80", host_a}, {"127.0.0.1:81", host_b}}), visited);

  // A snapshot taken before a removal keeps the removed host.
  updateHosts(0, {host_b}, {}, {host_a});
  HostLookupMapConstSharedPtr after_remove = priority_set_.crossPriorityHostMap();
  EXPECT_EQ(1, after_remove->size());
  EXPECT_EQ(nullptr, after_remove->findHost("127.0.0.1:80"));
  EXPECT_EQ(host_b, after_remove->findHost("127.0.0.1:81"));
  EXPECT_EQ(2, snapshot->size());
  EXPECT_EQ(host_a, snapshot->findHost("127.0.0.1:80"));

  updateHosts(0, {}, {}, {host_b});
  EXPECT_TRUE(priority_set_.crossPriorityHostMap()->empty());
  EXPECT_EQ(1, after_remove->size());
}

TEST_P(MainPrioritySetCrossPriorityHostMapTest, RemoveAbsentAddressIsNoOp) {
  HostSharedPtr host_a = makeHost("tcp://127.0.0.1:80");
  HostSharedPtr host_absent = makeHost("tcp://127.0.0.1:81");
  updateHosts(0, {host_a}, {host_a}, {});
  updateHosts(0, {host_a}, {}, {host_absent});

  HostLookupMapConstSharedPtr lookup_map = priority_set_.crossPriorityHostMap();
  EXPECT_EQ(1, lookup_map->size());
  EXPECT_EQ(host_a, lookup_map->findHost("127.0.0.1:80"));
  EXPECT_EQ(nullptr, lookup_map->findHost("127.0.0.1:81"));
}

// Hosts at different priorities can share an address. The first host added keeps the entry and a
// removal at another priority must not evict it.
TEST_P(MainPrioritySetCrossPriorityHostMapTest, FirstHostWinsAndRemovalIsPriorityGuarded) {
  HostSharedPtr host_p0 = makeHost("tcp://127.0.0.1:80", 0);
  HostSharedPtr host_p1 = makeHost("tcp://127.0.0.1:80", 1);
  updateHosts(0, {host_p0}, {host_p0}, {});
  updateHosts(1, {host_p1}, {host_p1}, {});
  EXPECT_EQ(1, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(host_p0, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));

  updateHosts(1, {}, {}, {host_p1});
  EXPECT_EQ(1, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(host_p0, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));

  updateHosts(0, {}, {}, {host_p0});
  EXPECT_TRUE(priority_set_.crossPriorityHostMap()->empty());
}

// The guard protects the real path where a single host object moves to a lower priority. The add
// at the new priority runs first and updates the host's priority, so the later removal from the
// old priority must not evict the entry the host now owns.
TEST_P(MainPrioritySetCrossPriorityHostMapTest, SameHostMovedToLowerPriorityIsNotEvicted) {
  HostSharedPtr host = makeHost("tcp://127.0.0.1:80", 1);
  updateHosts(1, {host}, {host}, {});
  EXPECT_EQ(1, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(host, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));

  // updateDynamicHostList moves the same host object to the new priority and re-adds it there
  // before removing it from the old priority, so mirror that order here.
  host->priority(0);
  updateHosts(0, {host}, {host}, {});
  updateHosts(1, {}, {}, {host});
  EXPECT_EQ(1, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(host, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));

  // Removing the host from the priority it now owns clears the entry.
  updateHosts(0, {}, {}, {host});
  EXPECT_TRUE(priority_set_.crossPriorityHostMap()->empty());
}

// Two hosts at one priority can share an address. Removing the one that does not hold the entry
// must not evict the one that does.
TEST_P(MainPrioritySetCrossPriorityHostMapTest, RemovalOfHostWithoutEntryKeepsHolder) {
  HostSharedPtr holder = makeHost("tcp://127.0.0.1:80");
  HostSharedPtr other = makeHost("tcp://127.0.0.1:80");
  updateHosts(0, {holder, other}, {holder, other}, {});
  EXPECT_EQ(holder, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));

  updateHosts(0, {holder}, {}, {other});
  EXPECT_EQ(1, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(holder, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));
}

// A host whose address changes in place, as a logical host's does, reads its address from
// `address`, which must outlive every call to the host's address().
std::shared_ptr<NiceMock<MockHost>>
makeHostWithMovableAddress(const Network::Address::InstanceConstSharedPtr& address) {
  auto host = std::make_shared<NiceMock<MockHost>>();
  ON_CALL(*host, address()).WillByDefault(ReturnPointee(&address));
  return host;
}

// An in-place change that keeps a host's address, as a change of only its address list does, keeps
// its entry.
TEST_P(MainPrioritySetCrossPriorityHostMapTest, InPlaceChangeToSameAddressKeepsEntry) {
  const Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://127.0.0.1:80");
  auto host = makeHostWithMovableAddress(address);
  updateHosts(0, {host}, {host}, {});

  priority_set_.updateCrossPriorityHostAddress(host,
                                               *Network::Utility::resolveUrl("tcp://127.0.0.1:80"));
  EXPECT_EQ(1, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(host, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));
}

// A host whose address changes in place moves its entry to the new address, so removing it frees
// the old address for a new host. The move leaves the map already published to workers as it was.
TEST_P(MainPrioritySetCrossPriorityHostMapTest, InPlaceAddressChangeMovesEntry) {
  const Network::Address::InstanceConstSharedPtr first =
      *Network::Utility::resolveUrl("tcp://127.0.0.1:80");
  Network::Address::InstanceConstSharedPtr address = first;
  auto host = makeHostWithMovableAddress(address);
  updateHosts(0, {host}, {host}, {});
  const HostLookupMapConstSharedPtr published = priority_set_.crossPriorityHostMap();

  address = *Network::Utility::resolveUrl("tcp://127.0.0.1:81");
  priority_set_.updateCrossPriorityHostAddress(host, first);
  EXPECT_EQ(1, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(nullptr, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));
  EXPECT_EQ(host, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:81"));
  EXPECT_EQ(host, published->findHost("127.0.0.1:80"));
  EXPECT_EQ(nullptr, published->findHost("127.0.0.1:81"));

  // The host no longer holds the old address and already holds the new one, so a second call
  // changes nothing.
  priority_set_.updateCrossPriorityHostAddress(host, first);
  EXPECT_EQ(1, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(host, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:81"));

  updateHosts(0, {}, {}, {host});
  EXPECT_TRUE(priority_set_.crossPriorityHostMap()->empty());
  HostSharedPtr next = makeHost("tcp://127.0.0.1:80");
  updateHosts(0, {next}, {next}, {});
  EXPECT_EQ(next, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));
}

// A host whose address changes in place onto an address another host holds leaves that entry with
// its holder, and removing the changed host later does not evict it.
TEST_P(MainPrioritySetCrossPriorityHostMapTest, InPlaceAddressChangeKeepsHolderOfNewAddress) {
  HostSharedPtr holder = makeHost("tcp://127.0.0.1:81");
  const Network::Address::InstanceConstSharedPtr first =
      *Network::Utility::resolveUrl("tcp://127.0.0.1:80");
  Network::Address::InstanceConstSharedPtr address = first;
  auto host = makeHostWithMovableAddress(address);
  updateHosts(0, {holder, host}, {holder, host}, {});

  address = *Network::Utility::resolveUrl("tcp://127.0.0.1:81");
  priority_set_.updateCrossPriorityHostAddress(host, first);
  EXPECT_EQ(1, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(nullptr, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));
  EXPECT_EQ(holder, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:81"));

  updateHosts(0, {holder}, {}, {host});
  EXPECT_EQ(1, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(holder, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:81"));
}

// A host whose address changes in place onto an address another host holds does not take the entry
// when that holder is removed later, since outside a batch update a removal promotes no other host
// to the address it frees.
TEST_P(MainPrioritySetCrossPriorityHostMapTest, InPlaceAddressChangeOntoHeldAddressIsNotPromoted) {
  HostSharedPtr holder = makeHost("tcp://127.0.0.1:81");
  const Network::Address::InstanceConstSharedPtr first =
      *Network::Utility::resolveUrl("tcp://127.0.0.1:80");
  Network::Address::InstanceConstSharedPtr address = first;
  auto host = makeHostWithMovableAddress(address);
  updateHosts(0, {holder, host}, {holder, host}, {});

  address = *Network::Utility::resolveUrl("tcp://127.0.0.1:81");
  priority_set_.updateCrossPriorityHostAddress(host, first);
  updateHosts(0, {host}, {}, {holder});
  EXPECT_TRUE(priority_set_.crossPriorityHostMap()->empty());
}

// A host without an entry, such as one that shares its address with the host holding that entry,
// takes the entry of an address no other host holds when its address changes in place there.
TEST_P(MainPrioritySetCrossPriorityHostMapTest,
       InPlaceAddressChangeOfHostWithoutEntryTakesFreeAddress) {
  HostSharedPtr holder = makeHost("tcp://127.0.0.1:80");
  HostSharedPtr other = makeHost("tcp://127.0.0.1:83");
  const Network::Address::InstanceConstSharedPtr first =
      *Network::Utility::resolveUrl("tcp://127.0.0.1:80");
  Network::Address::InstanceConstSharedPtr address = first;
  auto host = makeHostWithMovableAddress(address);
  updateHosts(0, {holder, host, other}, {holder, host, other}, {});
  ASSERT_EQ(holder, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));

  address = *Network::Utility::resolveUrl("tcp://127.0.0.1:81");
  priority_set_.updateCrossPriorityHostAddress(host, first);
  EXPECT_EQ(3, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(holder, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));
  EXPECT_EQ(host, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:81"));

  // Two moves before the map is read again apply in order.
  const Network::Address::InstanceConstSharedPtr second = address;
  address = *Network::Utility::resolveUrl("tcp://127.0.0.1:82");
  priority_set_.updateCrossPriorityHostAddress(host, second);
  const Network::Address::InstanceConstSharedPtr third = address;
  address = *Network::Utility::resolveUrl("tcp://127.0.0.1:83");
  priority_set_.updateCrossPriorityHostAddress(host, third);
  EXPECT_EQ(2, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(holder, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));
  EXPECT_EQ(nullptr, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:81"));
  EXPECT_EQ(nullptr, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:82"));
  EXPECT_EQ(other, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:83"));

  // A host without an entry that moves onto an address another host holds changes nothing.
  const Network::Address::InstanceConstSharedPtr fourth = address;
  address = first;
  priority_set_.updateCrossPriorityHostAddress(host, fourth);
  EXPECT_EQ(2, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(holder, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));
  EXPECT_EQ(other, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:83"));
}

// findCrossPriorityHost() sees changes not yet published to a snapshot, and reading it publishes
// none.
TEST_P(MainPrioritySetCrossPriorityHostMapTest, FindCrossPriorityHostDoesNotPublish) {
  HostSharedPtr holder = makeHost("tcp://127.0.0.1:80");
  updateHosts(0, {holder}, {holder}, {});
  const HostLookupMapConstSharedPtr published = priority_set_.crossPriorityHostMap();
  const long published_refs = published.use_count();

  HostSharedPtr added = makeHost("tcp://127.0.0.1:81");
  updateHosts(0, {added}, {added}, {holder});
  EXPECT_EQ(nullptr, priority_set_.findCrossPriorityHost("127.0.0.1:80"));
  EXPECT_EQ(added, priority_set_.findCrossPriorityHost("127.0.0.1:81"));
  EXPECT_EQ(nullptr, priority_set_.findCrossPriorityHost("127.0.0.1:82"));
  if (!GetParam()) {
    // The flat backing publishes the add and the removal on the next crossPriorityHostMap() call,
    // so the priority set still holds the earlier snapshot, which is unchanged.
    EXPECT_EQ(published_refs, published.use_count());
    EXPECT_EQ(holder, published->findHost("127.0.0.1:80"));
    EXPECT_EQ(nullptr, published->findHost("127.0.0.1:81"));
  }
  EXPECT_EQ(nullptr, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));
  EXPECT_EQ(added, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:81"));
}

// Batch update that updates the hosts of the given priorities in order, with all the hosts healthy.
class UpdateHostsInOrderBatch : public PrioritySet::BatchUpdateCb {
public:
  struct PriorityUpdate {
    uint32_t priority;
    HostVector hosts;
    HostVector hosts_added;
    HostVector hosts_removed;
  };

  UpdateHostsInOrderBatch(std::vector<PriorityUpdate> updates,
                          HostsPerLocalitySharedPtr hosts_per_locality)
      : updates_(std::move(updates)), hosts_per_locality_(std::move(hosts_per_locality)) {}

  // PrioritySet::BatchUpdateCb
  void batchUpdate(PrioritySet::HostUpdateCb& cb) override {
    for (const PriorityUpdate& update : updates_) {
      auto hosts = std::make_shared<const HostVector>(update.hosts);
      cb.updateHosts(update.priority,
                     updateHostsParams(hosts, hosts_per_locality_,
                                       std::make_shared<const HealthyHostVector>(*hosts),
                                       hosts_per_locality_),
                     {}, update.hosts_added, update.hosts_removed, std::nullopt, std::nullopt);
    }
  }

private:
  const std::vector<PriorityUpdate> updates_;
  const HostsPerLocalitySharedPtr hosts_per_locality_;
};

// Replacing a host with a new host instance at the same address in another priority during a batch
// update preserves the new host regardless of priority update order.
TEST_P(MainPrioritySetCrossPriorityHostMapTest,
       ReplacedHostMovedAcrossPrioritiesInBatchIsNotEvicted) {
  HostSharedPtr old_p1 = makeHost("tcp://127.0.0.1:80", 1);
  updateHosts(1, {old_p1}, {old_p1}, {});
  EXPECT_EQ(old_p1, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));

  // Move 127.0.0.1:80 from priority 1 to priority 0 with a new Host instance, updating priority 0
  // before priority 1.
  HostSharedPtr new_p0 = makeHost("tcp://127.0.0.1:80", 0);
  UpdateHostsInOrderBatch move_to_p0({{0, {new_p0}, {new_p0}, {}}, {1, {}, {}, {old_p1}}},
                                     hosts_per_locality_);
  priority_set_.batchHostUpdate(move_to_p0);
  EXPECT_EQ(1, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(new_p0, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));

  // Move 127.0.0.1:80 back from priority 0 to priority 1 with a new Host instance, updating
  // priority 1 before priority 0 (as when healthy priorities update first).
  HostSharedPtr new_p1 = makeHost("tcp://127.0.0.1:80", 1);
  UpdateHostsInOrderBatch move_to_p1({{1, {new_p1}, {new_p1}, {}}, {0, {}, {}, {new_p0}}},
                                     hosts_per_locality_);
  priority_set_.batchHostUpdate(move_to_p1);
  EXPECT_EQ(1, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(new_p1, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));
}

// A host added during a batch update at an address owned by a host of another priority that is not
// removed in the same batch is not deferred beyond the batch: a later removal of the owning host
// outside of a batch update erases the address, as without batch updates (see
// FirstHostWinsAndRemovalIsPriorityGuarded).
TEST_P(MainPrioritySetCrossPriorityHostMapTest, HostAddedAtOwnedAddressInBatchIsNotDeferred) {
  HostSharedPtr host_p0 = makeHost("tcp://127.0.0.1:80", 0);
  updateHosts(0, {host_p0}, {host_p0}, {});

  // Add a new Host instance at the same address to priority 1, while priority 0 keeps its host.
  HostSharedPtr host_p1 = makeHost("tcp://127.0.0.1:80", 1);
  UpdateHostsInOrderBatch add_to_p1({{1, {host_p1}, {host_p1}, {}}}, hosts_per_locality_);
  priority_set_.batchHostUpdate(add_to_p1);
  EXPECT_EQ(1, priority_set_.crossPriorityHostMap()->size());
  EXPECT_EQ(host_p0, priority_set_.crossPriorityHostMap()->findHost("127.0.0.1:80"));

  updateHosts(0, {}, {}, {host_p0});
  EXPECT_TRUE(priority_set_.crossPriorityHostMap()->empty());
}

// Selecting the persistent backing after a host was added is reported as a bug for both backings
// and leaves the backing in use unchanged.
TEST_P(MainPrioritySetCrossPriorityHostMapTest, SelectPersistentBackingAfterHostsAdded) {
  HostSharedPtr host_a = makeHost("tcp://127.0.0.1:80");
  updateHosts(0, {host_a}, {host_a}, {});
  HostLookupMapConstSharedPtr lookup_map = priority_set_.crossPriorityHostMap();
  EXPECT_ENVOY_BUG(priority_set_.usePersistentCrossPriorityHostMap(),
                   "persistent cross priority host map selected after hosts were added");

  HostSharedPtr host_b = makeHost("tcp://127.0.0.1:81");
  updateHosts(0, {host_a, host_b}, {host_b}, {});
  lookup_map = priority_set_.crossPriorityHostMap();
  EXPECT_EQ(GetParam(), dynamic_cast<const PersistentHostLookupMap*>(lookup_map.get()) != nullptr);
  EXPECT_EQ(host_a, lookup_map->findHost("127.0.0.1:80"));
  EXPECT_EQ(host_b, lookup_map->findHost("127.0.0.1:81"));
}

// Selecting the persistent backing after a host was added is ignored and the flat backing keeps
// serving the hosts.
TEST(PrioritySet, UsePersistentCrossPriorityHostMapAfterHostsAdded) {
  TestMainPrioritySetImpl priority_set;
  priority_set.getOrCreateHostSet(0);
  std::shared_ptr<MockClusterInfo> info{new NiceMock<MockClusterInfo>()};
  HostVectorSharedPtr hosts(new HostVector({makeTestHost(info, "tcp://127.0.0.1:80")}));
  HostsPerLocalitySharedPtr hosts_per_locality = std::make_shared<HostsPerLocalityImpl>();
  HostVector hosts_removed;
  priority_set.updateHosts(0,
                           updateHostsParams(hosts, hosts_per_locality,
                                             std::make_shared<const HealthyHostVector>(*hosts),
                                             hosts_per_locality),
                           {}, *hosts, hosts_removed, std::nullopt);

  // Rejected while the update is still pending in the mutable host map.
  EXPECT_ENVOY_BUG(priority_set.usePersistentCrossPriorityHostMap(),
                   "persistent cross priority host map selected after hosts were added");
  EXPECT_EQ(hosts->front(), priority_set.crossPriorityHostMap()->findHost("127.0.0.1:80"));

  // Rejected after the update was published to the read only host map.
  EXPECT_ENVOY_BUG(priority_set.usePersistentCrossPriorityHostMap(),
                   "persistent cross priority host map selected after hosts were added");
  priority_set.updateHosts(0,
                           updateHostsParams(hosts, hosts_per_locality,
                                             std::make_shared<const HealthyHostVector>(*hosts),
                                             hosts_per_locality),
                           {}, {}, *hosts, std::nullopt);
  EXPECT_NE(nullptr, priority_set.mutableHostMapForTest());
  EXPECT_TRUE(priority_set.crossPriorityHostMap()->empty());
}

class ClusterInfoImplTest : public testing::Test, public UpstreamImplTestBase {
public:
  ClusterInfoImplTest() { ON_CALL(server_context_, api()).WillByDefault(ReturnRef(*api_)); }

  std::shared_ptr<ClusterImplBase> makeCluster(const std::string& yaml) {
    cluster_config_ = parseClusterFromV3Yaml(yaml);

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(
        server_context_, [this]() { return dns_resolver_; }, nullptr, false);

    DnsClusterFactory factory{};
    auto status_or_cluster = factory.create(cluster_config_, factory_context);
    THROW_IF_NOT_OK_REF(status_or_cluster.status());
    return std::dynamic_pointer_cast<ClusterImplBase>(status_or_cluster->first);
  }

  class RetryBudgetTestClusterInfo : public ClusterInfoImpl {
  public:
    static std::tuple<std::optional<double>, std::optional<uint64_t>, std::optional<uint32_t>>
    getRetryBudgetParams(
        const envoy::config::cluster::v3::CircuitBreakers::Thresholds& thresholds) {
      return ClusterInfoImpl::getRetryBudgetParams(thresholds);
    }
  };

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  Stats::TestUtil::TestStore& stats_ = server_context_.store_;
  NiceMock<Random::MockRandomGenerator> random_;
  Api::ApiPtr api_ = Api::createApiForTest(stats_, random_);
  NiceMock<Runtime::MockLoader>& runtime_ = server_context_.runtime_loader_;
  TestScopedRuntime scoped_runtime_;

  std::shared_ptr<Network::MockDnsResolver> dns_resolver_{new NiceMock<Network::MockDnsResolver>()};

  envoy::config::cluster::v3::Cluster cluster_config_;
};

class ParametrizedClusterInfoImplTest : public ClusterInfoImplTest,
                                        public testing::WithParamInterface<const char*> {};

INSTANTIATE_TEST_SUITE_P(DnsImplementations, ParametrizedClusterInfoImplTest,
                         testing::ValuesIn({"true", "false"}));

struct Foo : public Envoy::Config::TypedMetadata::Object {};

struct Baz : public Envoy::Config::TypedMetadata::Object {
  Baz(std::string n) : name(n) {}
  std::string name;
};

class BazFactory : public ClusterTypedMetadataFactory {
public:
  std::string name() const override { return "baz"; }
  // Returns nullptr (conversion failure) if d is empty.
  std::unique_ptr<const Envoy::Config::TypedMetadata::Object>
  parse(const Protobuf::Struct& d) const override {
    if (d.fields().contains("name")) {
      return std::make_unique<Baz>(d.fields().at("name").string_value());
    }
    throw EnvoyException("Cannot create a Baz when metadata is empty.");
  }

  std::unique_ptr<const Envoy::Config::TypedMetadata::Object>
  parse(const Protobuf::Any&) const override {
    return nullptr;
  }
};

TEST_F(ClusterInfoImplTest, BufferHighWatermarkTimeoutConfigured) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      endpoints:
        - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 127.0.0.1
                    port_value: 1234
    per_connection_buffer_high_watermark_timeout: 7s
  )EOF";

  auto cluster = makeCluster(yaml);
  EXPECT_EQ(std::chrono::seconds(7), cluster->info()->perConnectionBufferHighWatermarkTimeout());
}

TEST_F(ClusterInfoImplTest, ZeroBufferHighWatermarkTimeout) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      endpoints:
        - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 127.0.0.1
                    port_value: 1234
    per_connection_buffer_high_watermark_timeout: 0s
  )EOF";

  auto cluster = makeCluster(yaml);
  EXPECT_EQ(std::chrono::milliseconds(0),
            cluster->info()->perConnectionBufferHighWatermarkTimeout());
}

// Cluster metadata and common config retrieval.
TEST_P(ParametrizedClusterInfoImplTest, Metadata) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    metadata: { filter_metadata: { com.bar.foo: { baz: test_value },
                                   baz: {name: meh } } }
    common_lb_config:
      healthy_panic_threshold:
        value: 0.3
  )EOF";

  BazFactory baz_factory;
  Registry::InjectFactory<ClusterTypedMetadataFactory> registered_factory(baz_factory);
  auto cluster = makeCluster(yaml);

  EXPECT_EQ("meh", cluster->info()->typedMetadata().get<Baz>(baz_factory.name())->name);
  EXPECT_EQ(nullptr, cluster->info()->typedMetadata().get<Foo>(baz_factory.name()));
  EXPECT_EQ("test_value",
            Config::Metadata::metadataValue(&cluster->info()->metadata(), "com.bar.foo", "baz")
                .string_value());
  EXPECT_EQ(0.3, cluster->info()->lbConfig().healthy_panic_threshold().value());
  EXPECT_EQ("envoy.load_balancing_policies.maglev", cluster->info()->loadBalancerFactory().name());
}

// Verify retry budget default values are honored.
TEST_P(ParametrizedClusterInfoImplTest, RetryBudgetDefaultPopulation) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
    metadata: { filter_metadata: { com.bar.foo: { baz: test_value },
                                   baz: {name: meh } } }
    circuit_breakers:
      thresholds:
      # 0 - No budget config.
      - priority: DEFAULT
        max_retries: 123
      # 1 - Empty budget config, should have defaults.
      - priority: DEFAULT
        retry_budget: {}
      # 2 - Empty budget config with max retries, should have budget defaults.
      - priority: DEFAULT
        max_retries: 123
        retry_budget: {}
      # 3 - Budget percent set, expect retry concurrency default.
      - priority: DEFAULT
        retry_budget:
          budget_percent:
            value: 42.0
      # 4 - Retry concurrency set, expect budget default.
      - priority: DEFAULT
        retry_budget:
          min_retry_concurrency: 123
      # 5 - Budget interval set, expect budget default.
      - priority: DEFAULT
        retry_budget:
          budget_interval: 0.2s
  )EOF";

  makeCluster(yaml);
  std::optional<double> budget_percent;
  std::optional<uint64_t> budget_interval;
  std::optional<uint32_t> min_retry_concurrency;
  auto threshold = cluster_config_.circuit_breakers().thresholds();

  std::tie(budget_percent, budget_interval, min_retry_concurrency) =
      RetryBudgetTestClusterInfo::getRetryBudgetParams(threshold[0]);
  EXPECT_EQ(budget_percent, std::nullopt);
  EXPECT_EQ(budget_interval, std::nullopt);
  EXPECT_EQ(min_retry_concurrency, std::nullopt);

  std::tie(budget_percent, budget_interval, min_retry_concurrency) =
      RetryBudgetTestClusterInfo::getRetryBudgetParams(threshold[1]);
  EXPECT_EQ(budget_percent, 20.0);
  EXPECT_EQ(budget_interval, 0UL);
  EXPECT_EQ(min_retry_concurrency, 3UL);

  std::tie(budget_percent, budget_interval, min_retry_concurrency) =
      RetryBudgetTestClusterInfo::getRetryBudgetParams(threshold[2]);
  EXPECT_EQ(budget_percent, 20.0);
  EXPECT_EQ(budget_interval, 0UL);
  EXPECT_EQ(min_retry_concurrency, 3UL);

  std::tie(budget_percent, budget_interval, min_retry_concurrency) =
      RetryBudgetTestClusterInfo::getRetryBudgetParams(threshold[3]);
  EXPECT_EQ(budget_percent, 42.0);
  EXPECT_EQ(budget_interval, 0UL);
  EXPECT_EQ(min_retry_concurrency, 3UL);

  std::tie(budget_percent, budget_interval, min_retry_concurrency) =
      RetryBudgetTestClusterInfo::getRetryBudgetParams(threshold[4]);
  EXPECT_EQ(budget_percent, 20.0);
  EXPECT_EQ(budget_interval, 0UL);
  EXPECT_EQ(min_retry_concurrency, 123UL);

  std::tie(budget_percent, budget_interval, min_retry_concurrency) =
      RetryBudgetTestClusterInfo::getRetryBudgetParams(threshold[5]);
  EXPECT_EQ(budget_percent, 20.0);
  EXPECT_EQ(budget_interval, 200UL);
  EXPECT_EQ(min_retry_concurrency, 3UL);
}

TEST_P(ParametrizedClusterInfoImplTest, LoadStatsConflictWithPerEndpointStats) {
  std::string yaml = R"EOF(
    name: name
    type: STRICT_DNS
    lb_policy: RANDOM
    track_cluster_stats:
      per_endpoint_stats: true
  )EOF";

  server_context_.bootstrap_.mutable_cluster_manager()->mutable_load_stats_config();

  EXPECT_THROW_WITH_MESSAGE(makeCluster(yaml), EnvoyException,
                            "Only one of cluster per_endpoint_stats and cluster manager "
                            "load_stats_config can be specified");
}

TEST_P(ParametrizedClusterInfoImplTest, UnsupportedPerHostFields) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
    metadata: { filter_metadata: { com.bar.foo: { baz: test_value },
                                   baz: {name: meh } } }
    circuit_breakers:
      per_host_thresholds:
      - priority: DEFAULT
        max_retries: 123
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(makeCluster(yaml), EnvoyException,
                            "Unsupported field in per_host_thresholds");
}

// Eds service_name is populated.
TEST_P(ParametrizedClusterInfoImplTest, EdsServiceNamePopulation) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: EDS
    lb_policy: MAGLEV
    eds_cluster_config:
      service_name: service_foo
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    common_lb_config:
      healthy_panic_threshold:
        value: 0.3
  )EOF";
  auto cluster = makeCluster(yaml);
  EXPECT_EQ(cluster->info()->edsServiceName(), "service_foo");

  const std::string unexpected_eds_config_yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    eds_cluster_config:
      service_name: service_foo
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    common_lb_config:
      healthy_panic_threshold:
        value: 0.3
  )EOF";
  EXPECT_THROW_WITH_MESSAGE(makeCluster(unexpected_eds_config_yaml), EnvoyException,
                            "eds_cluster_config set in a non-EDS cluster");

  const std::string conflicting_graceful_removal_yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: EDS
    lb_policy: ROUND_ROBIN
    eds_cluster_config:
      service_name: service_foo
      graceful_host_removal: true
    common_lb_config:
      close_connections_on_host_set_change: true
  )EOF";
  EXPECT_THROW_WITH_MESSAGE(
      makeCluster(conflicting_graceful_removal_yaml), EnvoyException,
      "graceful_host_removal cannot be combined with close_connections_on_host_set_change");
}

// Typed metadata loading throws exception.
TEST_P(ParametrizedClusterInfoImplTest, BrokenTypedMetadata) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    metadata: { filter_metadata: { com.bar.foo: { baz: test_value },
                                   baz: {boom: meh} } }
    common_lb_config:
      healthy_panic_threshold:
        value: 0.3
  )EOF";

  BazFactory baz_factory;
  Registry::InjectFactory<ClusterTypedMetadataFactory> registered_factory(baz_factory);
  EXPECT_THROW_WITH_MESSAGE(makeCluster(yaml), EnvoyException,
                            "Cannot create a Baz when metadata is empty.");
}

// Cluster without stats matcher metadata: all stats are created normally.
TEST_P(ParametrizedClusterInfoImplTest, StatsMatcherNoMetadata) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF";

  auto cluster = makeCluster(yaml);
  cluster->info()->trafficStats();
  ASSERT_NE(nullptr, cluster);

  // Without a stats matcher, both connection and request stats are created.
  EXPECT_NE("", cluster->info()->statsScope().counterFromString("upstream_cx_total").name());
  EXPECT_NE("", cluster->info()->statsScope().counterFromString("upstream_rq_total").name());
}

// Cluster with reject_all stats matcher: no stats are instantiated.
TEST_P(ParametrizedClusterInfoImplTest, StatsMatcherRejectAll) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    stats_matcher:
      reject_all: true
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF";

  auto cluster = makeCluster(yaml);
  cluster->info()->trafficStats();
  ASSERT_NE(nullptr, cluster);

  // With reject_all, no stats are created for this cluster.
  EXPECT_EQ("", cluster->info()->statsScope().counterFromString("upstream_cx_total").name());
  EXPECT_EQ("", cluster->info()->statsScope().counterFromString("upstream_rq_total").name());
}

// Cluster with stats matcher inclusion list: only stats matching the prefix are created.
TEST_P(ParametrizedClusterInfoImplTest, StatsMatcherInclusionList) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    stats_matcher:
      inclusion_list:
        patterns:
          - prefix: "cluster.name.upstream_cx"
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF";

  auto cluster = makeCluster(yaml);
  cluster->info()->trafficStats();
  ASSERT_NE(nullptr, cluster);

  // "upstream_cx_total" matches the inclusion prefix — accepted.
  EXPECT_NE("", cluster->info()->statsScope().counterFromString("upstream_cx_total").name());
  // "upstream_rq_total" does not match the inclusion prefix — rejected.
  EXPECT_EQ("", cluster->info()->statsScope().counterFromString("upstream_rq_total").name());
}

// Cluster with stats matcher exclusion list: stats matching the prefix are not created.
TEST_P(ParametrizedClusterInfoImplTest, StatsMatcherExclusionList) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    stats_matcher:
      exclusion_list:
        patterns:
          - prefix: "cluster.name.upstream_rq"
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF";

  auto cluster = makeCluster(yaml);
  cluster->info()->trafficStats();
  ASSERT_NE(nullptr, cluster);

  // "upstream_cx_total" does not match the exclusion prefix — accepted.
  EXPECT_NE("", cluster->info()->statsScope().counterFromString("upstream_cx_total").name());
  // "upstream_rq_total" matches the exclusion prefix — rejected.
  EXPECT_EQ("", cluster->info()->statsScope().counterFromString("upstream_rq_total").name());
}

// Cluster extension protocol options fails validation when configured for an unregistered filter.
TEST_P(ParametrizedClusterInfoImplTest, ExtensionProtocolOptionsForUnknownFilter) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    typed_extension_protocol_options:
      no_such_filter:
        "@type": type.googleapis.com/google.protobuf.Struct
        value:
          option: "value"
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(makeCluster(yaml), EnvoyException,
                            "Didn't find a registered network or http filter or "
                            "protocol options implementation for name: 'no_such_filter'");
}

TEST_P(ParametrizedClusterInfoImplTest, TypedExtensionProtocolOptionsForUnknownFilter) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    typed_extension_protocol_options:
      no_such_filter:
        "@type": type.googleapis.com/google.protobuf.Struct
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(makeCluster(yaml), EnvoyException,
                            "Didn't find a registered network or http filter or "
                            "protocol options implementation for name: 'no_such_filter'");
}

class TestClusterOptions : public ProtocolOptionsConfig {};

// Creates the cluster options of an upstream config whose value is "create", leaves them to the
// default for "default", and rejects the cluster for "reject".
class TestClusterOptionsConnPoolFactory : public Router::GenericConnPoolFactory {
public:
  std::string name() const override { return "envoy.test.upstreams.cluster_options"; }
  std::string category() const override { return "envoy.upstreams"; }
  Router::GenericConnPoolPtr createGenericConnPool(HostConstSharedPtr, ThreadLocalCluster&,
                                                   Router::GenericConnPoolFactory::UpstreamProtocol,
                                                   ResourcePriority, std::optional<Http::Protocol>,
                                                   LoadBalancerContext*,
                                                   const Protobuf::Message&) const override {
    return nullptr;
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::StringValue>();
  }
  absl::StatusOr<ProtocolOptionsConfigConstSharedPtr>
  createClusterOptions(const Protobuf::Any& typed_config,
                       Server::Configuration::ServerFactoryContext& context) const override {
    Protobuf::StringValue response;
    RETURN_IF_NOT_OK(MessageUtil::unpackTo(typed_config, response));
    if (response.value() == "reject") {
      return absl::InvalidArgumentError("cluster options rejected");
    }
    if (response.value() == "default") {
      return Router::GenericConnPoolFactory::createClusterOptions(typed_config, context);
    }
    return std::make_shared<TestClusterOptions>();
  }
};

// A protocol options factory with the name of TestClusterOptionsConnPoolFactory.
class TestClusterOptionsProtocolOptionsFactory
    : public Server::Configuration::ProtocolOptionsFactory {
public:
  std::string name() const override { return "envoy.test.upstreams.cluster_options"; }
  std::string category() const override { return "envoy.upstream_options"; }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
  ProtobufTypes::MessagePtr createEmptyProtocolOptionsProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
  absl::StatusOr<ProtocolOptionsConfigConstSharedPtr>
  createProtocolOptionsConfig(const Protobuf::Message&,
                              Server::Configuration::ProtocolOptionsFactoryContext&) override {
    return std::make_shared<TestClusterOptions>();
  }
};

std::string clusterWithUpstreamConfig(absl::string_view response) {
  return fmt::format(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    upstream_config:
      name: envoy.test.upstreams.cluster_options
      typed_config:
        "@type": type.googleapis.com/google.protobuf.StringValue
        value: {}
  )EOF",
                     response);
}

TEST_P(ParametrizedClusterInfoImplTest, UpstreamConfigCreatesClusterOptions) {
  TestClusterOptionsConnPoolFactory factory;
  Registry::InjectFactory<Router::GenericConnPoolFactory> registered_factory(factory);
  auto cluster = makeCluster(clusterWithUpstreamConfig("create"));
  EXPECT_NE(nullptr, cluster->info()->extensionProtocolOptionsTyped<TestClusterOptions>(
                         "envoy.test.upstreams.cluster_options"));
}

TEST_P(ParametrizedClusterInfoImplTest, UpstreamConfigWithoutClusterOptions) {
  TestClusterOptionsConnPoolFactory factory;
  Registry::InjectFactory<Router::GenericConnPoolFactory> registered_factory(factory);
  auto cluster = makeCluster(clusterWithUpstreamConfig("default"));
  EXPECT_EQ(nullptr, cluster->info()->extensionProtocolOptionsTyped<TestClusterOptions>(
                         "envoy.test.upstreams.cluster_options"));
}

TEST_P(ParametrizedClusterInfoImplTest, UpstreamConfigOfAnUnknownFactoryHasNoClusterOptions) {
  auto cluster = makeCluster(clusterWithUpstreamConfig("create"));
  EXPECT_EQ(nullptr, cluster->info()->extensionProtocolOptionsTyped<TestClusterOptions>(
                         "envoy.test.upstreams.cluster_options"));
}

TEST_P(ParametrizedClusterInfoImplTest, UpstreamConfigRejectsTheCluster) {
  TestClusterOptionsConnPoolFactory factory;
  Registry::InjectFactory<Router::GenericConnPoolFactory> registered_factory(factory);
  EXPECT_THROW_WITH_MESSAGE(makeCluster(clusterWithUpstreamConfig("reject")), EnvoyException,
                            "cluster options rejected");
}

TEST_P(ParametrizedClusterInfoImplTest, UpstreamConfigClusterOptionsAlreadyConfigured) {
  TestClusterOptionsConnPoolFactory factory;
  Registry::InjectFactory<Router::GenericConnPoolFactory> registered_factory(factory);
  TestClusterOptionsProtocolOptionsFactory options_factory;
  Registry::InjectFactory<Server::Configuration::ProtocolOptionsFactory> registered_options_factory(
      options_factory);
  const std::string yaml = clusterWithUpstreamConfig("create") + R"EOF(
    typed_extension_protocol_options:
      envoy.test.upstreams.cluster_options:
        "@type": type.googleapis.com/google.protobuf.Struct
  )EOF";
  EXPECT_THROW_WITH_MESSAGE(
      makeCluster(yaml), EnvoyException,
      "protocol options for 'envoy.test.upstreams.cluster_options' are already configured");
}

TEST_P(ParametrizedClusterInfoImplTest, TestTrackRequestResponseSizesNotSetInConfig) {
  const std::string yaml_disabled = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
  )EOF";

  auto cluster = makeCluster(yaml_disabled);
  // By default, histograms tracking request/response sizes are not published.
  EXPECT_FALSE(cluster->info()->requestResponseSizeStats().has_value());

  const std::string yaml_disabled2 = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    track_cluster_stats: { timeout_budgets : true }
  )EOF";

  cluster = makeCluster(yaml_disabled2);
  EXPECT_FALSE(cluster->info()->requestResponseSizeStats().has_value());

  const std::string yaml_disabled3 = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    track_cluster_stats: { request_response_sizes : false }
  )EOF";

  cluster = makeCluster(yaml_disabled3);
  EXPECT_FALSE(cluster->info()->requestResponseSizeStats().has_value());
}

TEST_P(ParametrizedClusterInfoImplTest, TestTrackRequestResponseSizes) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    track_cluster_stats: { request_response_sizes : true }
  )EOF";

  auto cluster = makeCluster(yaml);
  // The stats should be created.
  ASSERT_TRUE(cluster->info()->requestResponseSizeStats().has_value());

  Upstream::ClusterRequestResponseSizeStats& req_resp_stats =
      cluster->info()->requestResponseSizeStats().ref();

  EXPECT_EQ(Stats::Histogram::Unit::Bytes, req_resp_stats.upstream_rq_headers_size_.unit());
  EXPECT_EQ(Stats::Histogram::Unit::Bytes, req_resp_stats.upstream_rq_body_size_.unit());
  EXPECT_EQ(Stats::Histogram::Unit::Bytes, req_resp_stats.upstream_rs_body_size_.unit());
}

TEST_P(ParametrizedClusterInfoImplTest, TestTrackRemainingResourcesGauges) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN

    circuit_breakers:
      thresholds:
      - priority: DEFAULT
        max_connections: 1
        max_pending_requests: 2
        max_requests: 3
        max_retries: 4
        track_remaining: false
      - priority: HIGH
        max_connections: 1
        max_pending_requests: 2
        max_requests: 3
        max_retries: 4
        track_remaining: true
  )EOF";

  auto cluster = makeCluster(yaml);

  // The value of a remaining resource gauge will always be 0 for the default
  // priority circuit breaker since track_remaining is false
  Stats::Gauge& default_remaining_retries =
      stats_.gauge("cluster.name.circuit_breakers.default.remaining_retries",
                   Stats::Gauge::ImportMode::Accumulate);
  EXPECT_EQ(0U, default_remaining_retries.value());
  cluster->info()->resourceManager(ResourcePriority::Default).retries().inc();
  EXPECT_EQ(0U, default_remaining_retries.value());
  cluster->info()->resourceManager(ResourcePriority::Default).retries().dec();
  EXPECT_EQ(0U, default_remaining_retries.value());

  // This gauge will be correctly set since we have opted in to tracking remaining
  // resource gauges in the high priority circuit breaker.
  Stats::Gauge& high_remaining_retries = stats_.gauge(
      "cluster.name.circuit_breakers.high.remaining_retries", Stats::Gauge::ImportMode::Accumulate);
  EXPECT_EQ(4U, high_remaining_retries.value());
  cluster->info()->resourceManager(ResourcePriority::High).retries().inc();
  EXPECT_EQ(3U, high_remaining_retries.value());
  cluster->info()->resourceManager(ResourcePriority::High).retries().dec();
  EXPECT_EQ(4U, high_remaining_retries.value());
}

TEST_P(ParametrizedClusterInfoImplTest, DefaultConnectTimeout) {
  const std::string yaml = R"EOF(
  name: cluster1
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
)EOF";

  auto cluster = makeCluster(yaml);
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);

  EXPECT_FALSE(cluster_config.has_connect_timeout());
  EXPECT_EQ(std::chrono::seconds(5), cluster->info()->connectTimeout());
}

TEST_P(ParametrizedClusterInfoImplTest, MaxConnectionDurationTest) {
  constexpr absl::string_view yaml_base = R"EOF(
  name: {}
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
  )EOF";

  constexpr absl::string_view yaml_set_max_connection_duration = R"EOF(
  typed_extension_protocol_options:
    envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
      "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
      explicit_http_config:
        http_protocol_options: {{}}
      common_http_protocol_options:
        max_connection_duration: {}
  )EOF";

  auto cluster1 = makeCluster(fmt::format(yaml_base, "cluster1"));
  EXPECT_EQ(std::nullopt, cluster1->info()->maxConnectionDuration());

  auto cluster2 = makeCluster(fmt::format(yaml_base, "cluster2") +
                              fmt::format(yaml_set_max_connection_duration, "9s"));
  EXPECT_EQ(std::chrono::seconds(9), cluster2->info()->maxConnectionDuration());

  auto cluster3 = makeCluster(fmt::format(yaml_base, "cluster3") +
                              fmt::format(yaml_set_max_connection_duration, "0s"));
  EXPECT_EQ(std::nullopt, cluster3->info()->maxConnectionDuration());
}

TEST_P(ParametrizedClusterInfoImplTest, Timeouts) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    metadata: { filter_metadata: { com.bar.foo: { baz: test_value },
                                   baz: {name: meh } } }
    common_lb_config:
      healthy_panic_threshold:
        value: 0.3
  )EOF";

  BazFactory baz_factory;
  Registry::InjectFactory<ClusterTypedMetadataFactory> registered_factory(baz_factory);
  auto cluster1 = makeCluster(yaml);
  ASSERT_TRUE(cluster1->info()->idleTimeout().has_value());
  EXPECT_EQ(std::chrono::hours(1), cluster1->info()->idleTimeout().value());

  const std::string explicit_timeout = R"EOF(
    common_http_protocol_options:
      idle_timeout: 1s
  )EOF";

  const std::string explicit_timeout_new = R"EOF(
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        explicit_http_config:
          http_protocol_options: {}
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF";

  const std::string explicit_timeout_bad = R"EOF(
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF";

  {
    auto cluster2 = makeCluster(yaml + explicit_timeout);
    ASSERT_TRUE(cluster2->info()->idleTimeout().has_value());
    EXPECT_EQ(std::chrono::seconds(1), cluster2->info()->idleTimeout().value());
  }
  {
    auto cluster2 = makeCluster(yaml + explicit_timeout_new);
    ASSERT_TRUE(cluster2->info()->idleTimeout().has_value());
    EXPECT_EQ(std::chrono::seconds(1), cluster2->info()->idleTimeout().value());
  }
  {
    auto cluster2 = makeCluster(yaml + explicit_timeout_new);
    EXPECT_THROW_WITH_REGEX(makeCluster(yaml + explicit_timeout_bad), EnvoyException,
                            ".*Proto constraint validation failed.*");
  }
  const std::string no_timeout = R"EOF(
    common_http_protocol_options:
      idle_timeout: 0s
  )EOF";

  const std::string no_timeout_new = R"EOF(
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        explicit_http_config:
          http_protocol_options: {}
        common_http_protocol_options:
          idle_timeout: 0s
  )EOF";

  {
    auto cluster3 = makeCluster(yaml + no_timeout);
    EXPECT_FALSE(cluster3->info()->idleTimeout().has_value());
  }

  {
    auto cluster3 = makeCluster(yaml + no_timeout_new);
    EXPECT_FALSE(cluster3->info()->idleTimeout().has_value());
  }
}

TEST_P(ParametrizedClusterInfoImplTest, TcpPoolIdleTimeout) {
  constexpr absl::string_view yaml_base = R"EOF(
  name: {}
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
  )EOF";

  constexpr absl::string_view yaml_set_tcp_pool_idle_timeout = R"EOF(
  typed_extension_protocol_options:
    envoy.extensions.upstreams.tcp.v3.TcpProtocolOptions:
      "@type": type.googleapis.com/envoy.extensions.upstreams.tcp.v3.TcpProtocolOptions
      idle_timeout: {}
  )EOF";

  auto cluster1 = makeCluster(fmt::format(yaml_base, "cluster1"));
  EXPECT_EQ(std::chrono::minutes(10), cluster1->info()->tcpPoolIdleTimeout());

  auto cluster2 = makeCluster(fmt::format(yaml_base, "cluster2") +
                              fmt::format(yaml_set_tcp_pool_idle_timeout, "9s"));
  EXPECT_EQ(std::chrono::seconds(9), cluster2->info()->tcpPoolIdleTimeout());

  auto cluster3 = makeCluster(fmt::format(yaml_base, "cluster3") +
                              fmt::format(yaml_set_tcp_pool_idle_timeout, "0s"));
  EXPECT_EQ(std::nullopt, cluster3->info()->tcpPoolIdleTimeout());
}

TEST_P(ParametrizedClusterInfoImplTest, TestTrackTimeoutBudgetsNotSetInConfig) {
  // Check that without the flag specified, the histogram is null.
  const std::string yaml_disabled = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
  )EOF";

  auto cluster = makeCluster(yaml_disabled);
  // The stats will be null if they have not been explicitly turned on.
  EXPECT_FALSE(cluster->info()->timeoutBudgetStats().has_value());

  const std::string yaml_disabled2 = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    track_cluster_stats: { request_response_sizes : true }
  )EOF";

  cluster = makeCluster(yaml_disabled2);
  EXPECT_FALSE(cluster->info()->timeoutBudgetStats().has_value());

  const std::string yaml_disabled3 = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    track_cluster_stats: { timeout_budgets : false }
  )EOF";

  cluster = makeCluster(yaml_disabled3);
  EXPECT_FALSE(cluster->info()->timeoutBudgetStats().has_value());
}

TEST_P(ParametrizedClusterInfoImplTest, TestTrackTimeoutBudgets) {
  // Check that with the flag, the histogram is created.
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    track_cluster_stats: { timeout_budgets : true }
  )EOF";

  auto cluster = makeCluster(yaml);
  // The stats should be created.
  ASSERT_TRUE(cluster->info()->timeoutBudgetStats().has_value());

  Upstream::ClusterTimeoutBudgetStats& tb_stats = cluster->info()->timeoutBudgetStats().ref();
  EXPECT_EQ(Stats::Histogram::Unit::Unspecified,
            tb_stats.upstream_rq_timeout_budget_percent_used_.unit());
  EXPECT_EQ(Stats::Histogram::Unit::Unspecified,
            tb_stats.upstream_rq_timeout_budget_per_try_percent_used_.unit());
}

TEST_P(ParametrizedClusterInfoImplTest, DEPRECATED_FEATURE_TEST(TestTrackTimeoutBudgetsOld)) {
  // Check that without the flag specified, the histogram is null.
  const std::string yaml_disabled = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
  )EOF";

  auto cluster = makeCluster(yaml_disabled);
  // The stats will be null if they have not been explicitly turned on.
  EXPECT_FALSE(cluster->info()->timeoutBudgetStats().has_value());

  // Check that with the flag, the histogram is created.
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    track_timeout_budgets: true
  )EOF";

  cluster = makeCluster(yaml);
  // The stats should be created.
  ASSERT_TRUE(cluster->info()->timeoutBudgetStats().has_value());

  Upstream::ClusterTimeoutBudgetStats& tb_stats = cluster->info()->timeoutBudgetStats().ref();
  EXPECT_EQ(Stats::Histogram::Unit::Unspecified,
            tb_stats.upstream_rq_timeout_budget_percent_used_.unit());
  EXPECT_EQ(Stats::Histogram::Unit::Unspecified,
            tb_stats.upstream_rq_timeout_budget_per_try_percent_used_.unit());
}

// Validates HTTP2 SETTINGS config.
TEST_P(ParametrizedClusterInfoImplTest, Http2ProtocolOptions) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    http2_protocol_options:
      hpack_table_size: 2048
      initial_stream_window_size: 65536
      custom_settings_parameters:
        - identifier: 0x10
          value: 10
        - identifier: 0x12
          value: 12
  )EOF";

  auto cluster = makeCluster(yaml);
  EXPECT_EQ(cluster->info()->httpProtocolOptions().http2Options().hpack_table_size().value(), 2048);
  EXPECT_EQ(
      cluster->info()->httpProtocolOptions().http2Options().initial_stream_window_size().value(),
      65536);
  EXPECT_EQ(cluster->info()
                ->httpProtocolOptions()
                .http2Options()
                .custom_settings_parameters()[0]
                .identifier()
                .value(),
            0x10);
  EXPECT_EQ(cluster->info()
                ->httpProtocolOptions()
                .http2Options()
                .custom_settings_parameters()[0]
                .value()
                .value(),
            10);
  EXPECT_EQ(cluster->info()
                ->httpProtocolOptions()
                .http2Options()
                .custom_settings_parameters()[1]
                .identifier()
                .value(),
            0x12);
  EXPECT_EQ(cluster->info()
                ->httpProtocolOptions()
                .http2Options()
                .custom_settings_parameters()[1]
                .value()
                .value(),
            12);
}

class TestFilterConfigFactoryBase {
public:
  TestFilterConfigFactoryBase(
      std::function<ProtobufTypes::MessagePtr()> empty_proto,
      std::function<Upstream::ProtocolOptionsConfigConstSharedPtr(const Protobuf::Message&)> config)
      : empty_proto_(empty_proto), config_(config) {}

  ProtobufTypes::MessagePtr createEmptyProtocolOptionsProto() { return empty_proto_(); }
  absl::StatusOr<Upstream::ProtocolOptionsConfigConstSharedPtr>
  createProtocolOptionsConfig(const Protobuf::Message& msg) {
    return config_(msg);
  }

  std::function<ProtobufTypes::MessagePtr()> empty_proto_;
  std::function<Upstream::ProtocolOptionsConfigConstSharedPtr(const Protobuf::Message&)> config_;
};

class TestNetworkFilterConfigFactory
    : public Server::Configuration::NamedNetworkFilterConfigFactory {
public:
  TestNetworkFilterConfigFactory(TestFilterConfigFactoryBase& parent) : parent_(parent) {}

  // NamedNetworkFilterConfigFactory
  absl::StatusOr<Network::FilterFactoryCb>
  createFilterFactoryFromProto(const Protobuf::Message&,
                               Server::Configuration::FactoryContext&) override {
    PANIC("not implemented");
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override { PANIC("not implemented"); }
  ProtobufTypes::MessagePtr createEmptyProtocolOptionsProto() override {
    return parent_.createEmptyProtocolOptionsProto();
  }
  absl::StatusOr<Upstream::ProtocolOptionsConfigConstSharedPtr>
  createProtocolOptionsConfig(const Protobuf::Message& msg,
                              Server::Configuration::ProtocolOptionsFactoryContext&) override {
    return parent_.createProtocolOptionsConfig(msg);
  }
  std::string name() const override { CONSTRUCT_ON_FIRST_USE(std::string, "envoy.test.filter"); }
  std::set<std::string> configTypes() override { return {}; };

  TestFilterConfigFactoryBase& parent_;
};

class TestHttpFilterConfigFactory : public Server::Configuration::NamedHttpFilterConfigFactory {
public:
  TestHttpFilterConfigFactory(TestFilterConfigFactoryBase& parent) : parent_(parent) {}

  // NamedNetworkFilterConfigFactory
  absl::StatusOr<Http::FilterFactoryCb>
  createFilterFactoryFromProto(const Protobuf::Message&, const std::string&,
                               Server::Configuration::FactoryContext&) override {
    PANIC("not implemented");
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override { PANIC("not implemented"); }
  ProtobufTypes::MessagePtr createEmptyRouteConfigProto() override { PANIC("not implemented"); }
  absl::StatusOr<Router::RouteSpecificFilterConfigConstSharedPtr>
  createRouteSpecificFilterConfig(const Protobuf::Message&,
                                  Server::Configuration::ServerFactoryContext&,
                                  ProtobufMessage::ValidationVisitor&) override {
    PANIC("not implemented");
  }

  ProtobufTypes::MessagePtr createEmptyProtocolOptionsProto() override {
    return parent_.createEmptyProtocolOptionsProto();
  }
  absl::StatusOr<Upstream::ProtocolOptionsConfigConstSharedPtr>
  createProtocolOptionsConfig(const Protobuf::Message& msg,
                              Server::Configuration::ProtocolOptionsFactoryContext&) override {
    return parent_.createProtocolOptionsConfig(msg);
  }
  std::string name() const override { CONSTRUCT_ON_FIRST_USE(std::string, "envoy.test.filter"); }
  std::set<std::string> configTypes() override { return {}; };

  TestFilterConfigFactoryBase& parent_;
};
struct TestFilterProtocolOptionsConfig : public Upstream::ProtocolOptionsConfig {};

// A protocol options object that also exposes an upstream client codec factory via the
// ProtocolOptionsConfig hook. Used to verify that configuring more than one such factory on a
// single cluster is rejected.
struct TestCodecFactoryProtocolOptions : public Upstream::ProtocolOptionsConfig,
                                         public Http::ClientCodecFactory {
  OptRef<const Http::ClientCodecFactory> upstreamHttpClientCodecFactory() const override {
    return *this;
  }
  Http::ClientConnectionPtr createClientCodec(const Context&) const override { return nullptr; }
};

// A network filter config factory (registered under a configurable name) whose protocol options
// object implements ClientCodecFactory.
class TestCodecFactoryConfigFactory
    : public Server::Configuration::NamedNetworkFilterConfigFactory {
public:
  explicit TestCodecFactoryConfigFactory(std::string name) : name_(std::move(name)) {}

  absl::StatusOr<Network::FilterFactoryCb>
  createFilterFactoryFromProto(const Protobuf::Message&,
                               Server::Configuration::FactoryContext&) override {
    PANIC("not implemented");
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override { PANIC("not implemented"); }
  ProtobufTypes::MessagePtr createEmptyProtocolOptionsProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
  absl::StatusOr<Upstream::ProtocolOptionsConfigConstSharedPtr>
  createProtocolOptionsConfig(const Protobuf::Message&,
                              Server::Configuration::ProtocolOptionsFactoryContext&) override {
    return std::make_shared<TestCodecFactoryProtocolOptions>();
  }
  std::string name() const override { return name_; }
  std::set<std::string> configTypes() override { return {}; };

  const std::string name_;
};

// Configuring two protocol options objects that both expose a ClientCodecFactory on the same
// cluster is a misconfiguration and must be rejected deterministically.
TEST_F(ClusterInfoImplTest, MultipleUpstreamClientCodecFactoriesRejected) {
  TestCodecFactoryConfigFactory factory_a("envoy.test.codec_a");
  TestCodecFactoryConfigFactory factory_b("envoy.test.codec_b");
  Registry::InjectFactory<Server::Configuration::NamedNetworkFilterConfigFactory> registry_a(
      factory_a);
  Registry::InjectFactory<Server::Configuration::NamedNetworkFilterConfigFactory> registry_b(
      factory_b);

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    typed_extension_protocol_options:
      envoy.test.codec_a: { "@type": type.googleapis.com/google.protobuf.Struct }
      envoy.test.codec_b: { "@type": type.googleapis.com/google.protobuf.Struct }
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      makeCluster(yaml), EnvoyException,
      "multiple upstream HTTP client codec factories configured on a single cluster via "
      "typed_extension_protocol_options; at most one is allowed");
}

// Cluster extension protocol options fails validation when configured for filter that does not
// support options.
TEST_F(ClusterInfoImplTest, ExtensionProtocolOptionsForFilterWithoutOptions) {
  TestFilterConfigFactoryBase factoryBase(
      []() -> ProtobufTypes::MessagePtr { return nullptr; },
      [](const Protobuf::Message&) -> Upstream::ProtocolOptionsConfigConstSharedPtr {
        return nullptr;
      });
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    typed_extension_protocol_options:
      envoy.test.filter:
        "@type": type.googleapis.com/google.protobuf.Struct
        value:
          option: "value"
  )EOF";

  {
    TestNetworkFilterConfigFactory factory(factoryBase);
    Registry::InjectFactory<Server::Configuration::NamedNetworkFilterConfigFactory> registry(
        factory);
    EXPECT_THROW_WITH_MESSAGE(makeCluster(yaml), EnvoyException,
                              "filter envoy.test.filter does not support protocol options");
  }
  {
    TestHttpFilterConfigFactory factory(factoryBase);
    Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> registry(factory);
    EXPECT_THROW_WITH_MESSAGE(makeCluster(yaml), EnvoyException,
                              "filter envoy.test.filter does not support protocol options");
  }
}

TEST_F(ClusterInfoImplTest, TypedExtensionProtocolOptionsForFilterWithoutOptions) {
  TestFilterConfigFactoryBase factoryBase(
      []() -> ProtobufTypes::MessagePtr { return nullptr; },
      [](const Protobuf::Message&) -> Upstream::ProtocolOptionsConfigConstSharedPtr {
        return nullptr;
      });
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    typed_extension_protocol_options:
      envoy.test.filter: { "@type": type.googleapis.com/google.protobuf.Struct }
  )EOF";

  {
    TestNetworkFilterConfigFactory factory(factoryBase);
    Registry::InjectFactory<Server::Configuration::NamedNetworkFilterConfigFactory> registry(
        factory);
    EXPECT_THROW_WITH_MESSAGE(makeCluster(yaml), EnvoyException,
                              "filter envoy.test.filter does not support protocol options");
  }
  {
    TestHttpFilterConfigFactory factory(factoryBase);
    Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> registry(factory);
    EXPECT_THROW_WITH_MESSAGE(makeCluster(yaml), EnvoyException,
                              "filter envoy.test.filter does not support protocol options");
  }
}

// Cluster retrieval of typed extension protocol options.
TEST_F(ClusterInfoImplTest, ExtensionProtocolOptionsForFilterWithOptions) {
  auto protocol_options = std::make_shared<TestFilterProtocolOptionsConfig>();

  TestFilterConfigFactoryBase factoryBase(
      []() -> ProtobufTypes::MessagePtr { return std::make_unique<Protobuf::Struct>(); },
      [&](const Protobuf::Message& msg) -> Upstream::ProtocolOptionsConfigConstSharedPtr {
        const auto& msg_struct = Envoy::Protobuf::DynamicCastMessage<Protobuf::Struct>(msg);
        EXPECT_THAT(msg_struct.fields(), Contains(Key("option")));

        return protocol_options;
      });

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    typed_extension_protocol_options:
      envoy.test.filter:
        "@type": type.googleapis.com/google.protobuf.Struct
        value:
          option: "value"
  )EOF";

  const std::string typed_yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    typed_extension_protocol_options:
      envoy.test.filter:
        "@type": type.googleapis.com/google.protobuf.Struct
        value:
          option: "value"
  )EOF";

  // This vector is used to gather clusters with extension_protocol_options from the different
  // types of extension factories (network, http).
  std::vector<std::shared_ptr<ClusterImplBase>> clusters;

  {
    // Get the cluster with extension_protocol_options for a network filter factory.
    TestNetworkFilterConfigFactory factory(factoryBase);
    Registry::InjectFactory<Server::Configuration::NamedNetworkFilterConfigFactory> registry(
        factory);
    clusters.push_back(makeCluster(yaml));
  }
  {
    // Get the cluster with extension_protocol_options for an http filter factory.
    TestHttpFilterConfigFactory factory(factoryBase);
    Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> registry(factory);
    clusters.push_back(makeCluster(yaml));
  }
  {
    // Get the cluster with extension_protocol_options for a network filter factory.
    TestNetworkFilterConfigFactory factory(factoryBase);
    Registry::InjectFactory<Server::Configuration::NamedNetworkFilterConfigFactory> registry(
        factory);
    clusters.push_back(makeCluster(typed_yaml));
  }
  {
    // Get the cluster with extension_protocol_options for an http filter factory.
    TestHttpFilterConfigFactory factory(factoryBase);
    Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> registry(factory);
    clusters.push_back(makeCluster(typed_yaml));
  }

  // Make sure that the clusters created from both factories are as expected.
  for (auto&& cluster : clusters) {
    std::shared_ptr<const TestFilterProtocolOptionsConfig> stored_options =
        cluster->info()->extensionProtocolOptionsTyped<TestFilterProtocolOptionsConfig>(
            "envoy.test.filter");
    EXPECT_NE(nullptr, protocol_options);
    // Same pointer
    EXPECT_EQ(stored_options.get(), protocol_options.get());
  }
}

TEST_F(ClusterInfoImplTest, UseDownstreamHttpProtocolWithDowngrade) {
  const std::string yaml = R"EOF(
  name: name
  connect_timeout: 0.25s
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
  protocol_selection: USE_DOWNSTREAM_PROTOCOL
)EOF";

  auto cluster = makeCluster(yaml);

  // use HTTP11 since HTTP10 upstream is not supported yet.
  EXPECT_EQ(Http::Protocol::Http11,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http10})[0]);
  EXPECT_EQ(Http::Protocol::Http11,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http11})[0]);
  EXPECT_EQ(Http::Protocol::Http2,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http2})[0]);
  // This will get downgraded because the cluster does not support HTTP/3
  EXPECT_EQ(Http::Protocol::Http2,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http3})[0]);
}

TEST_F(ClusterInfoImplTest, UpstreamHttp2Protocol) {
  const std::string yaml = R"EOF(
  name: name
  connect_timeout: 0.25s
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
  http2_protocol_options: {}
)EOF";

  auto cluster = makeCluster(yaml);

  EXPECT_EQ(Http::Protocol::Http2, cluster->info()->upstreamHttpProtocol(std::nullopt)[0]);
  EXPECT_EQ(Http::Protocol::Http2,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http10})[0]);
  EXPECT_EQ(Http::Protocol::Http2,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http11})[0]);
  EXPECT_EQ(Http::Protocol::Http2,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http2})[0]);
}

TEST_F(ClusterInfoImplTest, UpstreamHttp11Protocol) {
  const std::string yaml = R"EOF(
  name: name
  connect_timeout: 0.25s
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
)EOF";

  auto cluster = makeCluster(yaml);

  EXPECT_EQ(Http::Protocol::Http11, cluster->info()->upstreamHttpProtocol(std::nullopt)[0]);
  EXPECT_EQ(Http::Protocol::Http11,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http10})[0]);
  EXPECT_EQ(Http::Protocol::Http11,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http11})[0]);
  EXPECT_EQ(Http::Protocol::Http11,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http2})[0]);
}

#ifdef ENVOY_ENABLE_QUIC
TEST_F(ClusterInfoImplTest, Http3) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    transport_socket:
      name: envoy.transport_sockets.quic
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.transport_sockets.quic.v3.QuicUpstreamTransport
        upstream_tls_context:
          common_tls_context:
            tls_certificates:
            - certificate_chain:
                filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
              private_key:
                filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
            validation_context:
              trusted_ca:
                filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
              match_typed_subject_alt_names:
              - matcher:
                  exact: localhost
                san_type: URI
              - matcher:
                  exact: 127.0.0.1
                san_type: IP_ADDRESS
  )EOF",
                                                       Network::Address::IpVersion::v4);
  auto cluster1 = makeCluster(yaml);
  ASSERT_TRUE(cluster1->info()->idleTimeout().has_value());
  EXPECT_EQ(std::chrono::hours(1), cluster1->info()->idleTimeout().value());

  const std::string explicit_http3 = R"EOF(
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        explicit_http_config:
          http3_protocol_options:
            quic_protocol_options:
              max_concurrent_streams: 2
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF";

  const std::string downstream_http3 = R"EOF(
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        use_downstream_protocol_config:
          http3_protocol_options: {}
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF";

  auto explicit_h3 = makeCluster(yaml + explicit_http3);
  EXPECT_EQ(Http::Protocol::Http3,
            explicit_h3->info()->upstreamHttpProtocol({Http::Protocol::Http10})[0]);
  EXPECT_EQ(explicit_h3->info()
                ->httpProtocolOptions()
                .http3Options()
                .quic_protocol_options()
                .max_concurrent_streams()
                .value(),
            2);

  auto downstream_h3 = makeCluster(yaml + downstream_http3);
  EXPECT_EQ(Http::Protocol::Http3,
            downstream_h3->info()->upstreamHttpProtocol({Http::Protocol::Http3})[0]);
  EXPECT_FALSE(downstream_h3->info()
                   ->httpProtocolOptions()
                   .http3Options()
                   .quic_protocol_options()
                   .has_max_concurrent_streams());
}

TEST_F(ClusterInfoImplTest, Http3WithHttp11WrappedSocket) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    transport_socket:
      name: envoy.transport_sockets.http_11_proxy
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.transport_sockets.http_11_proxy.v3.Http11ProxyUpstreamTransport
        transport_socket:
          name: envoy.transport_sockets.quic
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.transport_sockets.quic.v3.QuicUpstreamTransport
            upstream_tls_context:
              common_tls_context:
                tls_certificates:
                - certificate_chain:
                    filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
                  private_key:
                    filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
                validation_context:
                  trusted_ca:
                    filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
                  match_typed_subject_alt_names:
                  - matcher:
                      exact: localhost
                    san_type: URI
                  - matcher:
                      exact: 127.0.0.1
                    san_type: IP_ADDRESS
  )EOF",
                                                       Network::Address::IpVersion::v4);

  auto cluster1 = makeCluster(yaml);
  ASSERT_TRUE(cluster1->info()->idleTimeout().has_value());
  EXPECT_EQ(std::chrono::hours(1), cluster1->info()->idleTimeout().value());

  const std::string explicit_http3 = R"EOF(
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        explicit_http_config:
          http3_protocol_options:
            quic_protocol_options:
              max_concurrent_streams: 2
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF";

  const std::string downstream_http3 = R"EOF(
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        use_downstream_protocol_config:
          http3_protocol_options: {}
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF";

  auto explicit_h3 = makeCluster(yaml + explicit_http3);
  EXPECT_EQ(Http::Protocol::Http3,
            explicit_h3->info()->upstreamHttpProtocol({Http::Protocol::Http10})[0]);
  EXPECT_EQ(explicit_h3->info()
                ->httpProtocolOptions()
                .http3Options()
                .quic_protocol_options()
                .max_concurrent_streams()
                .value(),
            2);

  auto downstream_h3 = makeCluster(yaml + downstream_http3);
  EXPECT_EQ(Http::Protocol::Http3,
            downstream_h3->info()->upstreamHttpProtocol({Http::Protocol::Http3})[0]);
  EXPECT_FALSE(downstream_h3->info()
                   ->httpProtocolOptions()
                   .http3Options()
                   .quic_protocol_options()
                   .has_max_concurrent_streams());
}

TEST_F(ClusterInfoImplTest, Http3BadConfig) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    transport_socket:
      name: envoy.transport_sockets.not_quic
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.transport_sockets.quic.v3.QuicUpstreamTransport
        upstream_tls_context:
          common_tls_context:
            tls_certificates:
            - certificate_chain:
                filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
              private_key:
                filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
            validation_context:
              trusted_ca:
                filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
              match_typed_subject_alt_names:
              - matcher:
                  exact: localhost
                san_type: URI
              - matcher:
                  exact: 127.0.0.1
                san_type: IP_ADDRESS
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        use_downstream_protocol_config:
          http3_protocol_options: {}
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_REGEX(makeCluster(yaml), EnvoyException,
                          "HTTP3 requires a QuicUpstreamTransport transport socket: name.*");
}

TEST_F(ClusterInfoImplTest, Http3Auto) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    transport_socket:
      name: envoy.transport_sockets.quic
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.transport_sockets.quic.v3.QuicUpstreamTransport
        upstream_tls_context:
          common_tls_context:
            tls_certificates:
            - certificate_chain:
                filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
              private_key:
                filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
            validation_context:
              trusted_ca:
                filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
              match_typed_subject_alt_names:
              - matcher:
                  exact: localhost
                san_type: URI
              - matcher:
                  exact: 127.0.0.1
                san_type: IP_ADDRESS
  )EOF",
                                                       Network::Address::IpVersion::v4);

  auto cluster1 = makeCluster(yaml);
  ASSERT_TRUE(cluster1->info()->idleTimeout().has_value());
  EXPECT_EQ(std::chrono::hours(1), cluster1->info()->idleTimeout().value());

  const std::string auto_http3 = R"EOF(
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        auto_config:
          http3_protocol_options:
            quic_protocol_options:
              max_concurrent_streams: 2
          alternate_protocols_cache_options:
            name: default
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF";

  auto auto_h3 = makeCluster(yaml + auto_http3);
  EXPECT_EQ(Http::Protocol::Http3,
            auto_h3->info()->upstreamHttpProtocol({Http::Protocol::Http10})[0]);
  EXPECT_EQ(auto_h3->info()
                ->httpProtocolOptions()
                .http3Options()
                .quic_protocol_options()
                .max_concurrent_streams()
                .value(),
            2);
}

TEST_F(ClusterInfoImplTest, UseDownstreamHttpProtocolWithoutDowngrade) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    transport_socket:
      name: envoy.transport_sockets.quic
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.transport_sockets.quic.v3.QuicUpstreamTransport
        upstream_tls_context:
          common_tls_context:
            tls_certificates:
            - certificate_chain:
                filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
              private_key:
                filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
            validation_context:
              trusted_ca:
                filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
              match_typed_subject_alt_names:
              - matcher:
                  exact: localhost
                san_type: URI
              - matcher:
                  exact: 127.0.0.1
                san_type: IP_ADDRESS
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        use_downstream_protocol_config:
          http3_protocol_options: {}
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF",
                                                       Network::Address::IpVersion::v4);
  auto cluster = makeCluster(yaml);

  // use HTTP11 since HTTP10 upstream is not supported yet.
  EXPECT_EQ(Http::Protocol::Http11,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http10})[0]);
  EXPECT_EQ(Http::Protocol::Http11,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http11})[0]);
  EXPECT_EQ(Http::Protocol::Http2,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http2})[0]);
  EXPECT_EQ(Http::Protocol::Http3,
            cluster->info()->upstreamHttpProtocol({Http::Protocol::Http3})[0]);
}

#else
TEST_F(ClusterInfoImplTest, Http3BadConfig) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        use_downstream_protocol_config:
          http3_protocol_options: {}
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_REGEX(makeCluster(yaml), EnvoyException,
                          "HTTP3 configured but not enabled in the build.");
}
#endif // ENVOY_ENABLE_QUIC

TEST_F(ClusterInfoImplTest, Http2Auto) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    transport_socket:
      name: envoy.transport_sockets.tls
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.UpstreamTlsContext
        common_tls_context:
          tls_certificates:
          - certificate_chain:
              filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
            private_key:
              filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
          validation_context:
            trusted_ca:
              filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
            match_typed_subject_alt_names:
            - matcher:
                exact: localhost
              san_type: URI
            - matcher:
                exact: 127.0.0.1
              san_type: IP_ADDRESS
  )EOF",
                                                       Network::Address::IpVersion::v4);

  auto cluster1 = makeCluster(yaml);
  ASSERT_TRUE(cluster1->info()->idleTimeout().has_value());
  EXPECT_EQ(std::chrono::hours(1), cluster1->info()->idleTimeout().value());

  const std::string auto_http2 = R"EOF(
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        auto_config:
          http2_protocol_options: {}
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF";

  auto auto_h2 = makeCluster(yaml + auto_http2);
  EXPECT_EQ(Http::Protocol::Http2,
            auto_h2->info()->upstreamHttpProtocol({Http::Protocol::Http10})[0]);
}

TEST_F(ClusterInfoImplTest, Http2AutoNoAlpn) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF",
                                                       Network::Address::IpVersion::v4);

  auto cluster1 = makeCluster(yaml);
  ASSERT_TRUE(cluster1->info()->idleTimeout().has_value());
  EXPECT_EQ(std::chrono::hours(1), cluster1->info()->idleTimeout().value());

  const std::string auto_http2 = R"EOF(
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        auto_config:
          http2_protocol_options: {}
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF";

  EXPECT_THROW_WITH_REGEX(makeCluster(yaml + auto_http2), EnvoyException,
                          ".*which has a non-ALPN transport socket:.*");
}

TEST_F(ClusterInfoImplTest, Http2AutoWithNonAlpnMatcher) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    transport_socket_matches:
    - match:
      name: insecure-mode
      transport_socket:
        name: envoy.transport_sockets.raw_buffer
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.raw_buffer.v3.RawBuffer
    transport_socket:
      name: envoy.transport_sockets.tls
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.UpstreamTlsContext
        common_tls_context:
          tls_certificates:
          - certificate_chain:
              filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
            private_key:
              filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
          validation_context:
            trusted_ca:
              filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
            match_typed_subject_alt_names:
            - matcher:
                exact: localhost
              san_type: URI
            - matcher:
                exact: 127.0.0.1
              san_type: IP_ADDRESS
  )EOF",
                                                       Network::Address::IpVersion::v4);

  auto cluster1 = makeCluster(yaml);
  ASSERT_TRUE(cluster1->info()->idleTimeout().has_value());
  EXPECT_EQ(std::chrono::hours(1), cluster1->info()->idleTimeout().value());

  const std::string auto_http2 = R"EOF(
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        auto_config:
          http2_protocol_options: {}
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF";

  EXPECT_THROW_WITH_REGEX(makeCluster(yaml + auto_http2), EnvoyException,
                          ".*which has a non-ALPN transport socket matcher:.*");
}

TEST_F(ClusterInfoImplTest, Http2AutoWithNonAlpnMatcherAndValidationOff) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: MAGLEV
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    transport_socket_matches:
    - match:
      name: insecure-mode
      transport_socket:
        name: envoy.transport_sockets.raw_buffer
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.raw_buffer.v3.RawBuffer
    transport_socket:
      name: envoy.transport_sockets.tls
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.UpstreamTlsContext
        common_tls_context:
          tls_certificates:
          - certificate_chain:
              filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
            private_key:
              filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
          validation_context:
            trusted_ca:
              filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
            match_typed_subject_alt_names:
            - matcher:
                exact: localhost
              san_type: URI
            - matcher:
                exact: 127.0.0.1
              san_type: IP_ADDRESS
  )EOF",
                                                       Network::Address::IpVersion::v4);

  auto cluster1 = makeCluster(yaml);
  ASSERT_TRUE(cluster1->info()->idleTimeout().has_value());
  EXPECT_EQ(std::chrono::hours(1), cluster1->info()->idleTimeout().value());

  const std::string auto_http2 = R"EOF(
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        auto_config:
          http2_protocol_options: {}
        common_http_protocol_options:
          idle_timeout: 1s
  )EOF";

  EXPECT_CALL(runtime_.snapshot_, featureEnabled("config.do_not_validate_alpn_support", 0))
      .WillRepeatedly(Return(true));
  EXPECT_NO_THROW(makeCluster(yaml + auto_http2));
}

TEST_F(ClusterInfoImplTest, MaxResponseHeadersDefault) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
  )EOF",
                                                       Network::Address::IpVersion::v4);

  auto cluster = makeCluster(yaml);
  EXPECT_FALSE(cluster->info()->maxResponseHeadersKb().has_value());
  EXPECT_EQ(100, cluster->info()->maxResponseHeadersCount());
}

// Test that the runtime override for the defaults is used when specified.
TEST_F(ClusterInfoImplTest, MaxResponseHeadersRuntimeOverride) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(runtime_.snapshot_,
              getInteger("envoy.reloadable_features.max_response_headers_size_kb", _))
      .WillRepeatedly(Return(123));
  EXPECT_CALL(runtime_.snapshot_,
              getInteger("envoy.reloadable_features.max_response_headers_count", _))
      .WillRepeatedly(Return(456));

  auto cluster = makeCluster(yaml);
  EXPECT_EQ(std::make_optional(uint16_t(123)), cluster->info()->maxResponseHeadersKb());
  EXPECT_EQ(456, cluster->info()->maxResponseHeadersCount());
}

// Test that the runtime override is ignored if there is a configured value.
TEST_F(ClusterInfoImplTest, MaxResponseHeadersRuntimeOverrideIgnored) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        common_http_protocol_options:
          max_response_headers_kb: 1
          max_headers_count: 2
        explicit_http_config:
          http2_protocol_options: {}
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(runtime_.snapshot_,
              getDouble("envoy.reloadable_features.max_response_headers_size_kb", _))
      .WillRepeatedly(Return(123));
  EXPECT_CALL(runtime_.snapshot_,
              getDouble("envoy.reloadable_features.max_response_headers_count", _))
      .WillRepeatedly(Return(456));

  auto cluster = makeCluster(yaml);
  EXPECT_EQ(std::make_optional(uint16_t(1)), cluster->info()->maxResponseHeadersKb());
  EXPECT_EQ(2, cluster->info()->maxResponseHeadersCount());
}

TEST_F(ClusterInfoImplTest, UpstreamFilterTypedAndDynamicConfigThrows) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    protocol_selection: USE_DOWNSTREAM_PROTOCOL
    filters:
    - name: foo
      config_discovery:
        type_urls:
        - type.googleapis.com/google.protobuf.Struct
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(makeCluster(yaml), EnvoyException,
                            "Only one of typed_config or config_discovery can be used");
}

// Validate empty singleton for HostsPerLocalityImpl.
TEST(HostsPerLocalityImpl, Empty) {
  EXPECT_FALSE(HostsPerLocalityImpl::empty()->hasLocalLocality());
  EXPECT_EQ(0, HostsPerLocalityImpl::empty()->get().size());
}

class HostsWithLocalityImpl : public Event::TestUsingSimulatedTime, public testing::Test {};

// Validate HostsPerLocalityImpl constructors.
TEST_F(HostsWithLocalityImpl, Cons) {

  {
    const HostsPerLocalityImpl hosts_per_locality;
    EXPECT_FALSE(hosts_per_locality.hasLocalLocality());
    EXPECT_EQ(0, hosts_per_locality.get().size());
  }

  MockClusterMockPrioritySet cluster;
  envoy::config::core::v3::Locality zone_a;
  zone_a.set_zone("A");
  envoy::config::core::v3::Locality zone_b;
  zone_b.set_zone("B");
  HostSharedPtr host_0 = makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", zone_a, 1);
  HostSharedPtr host_1 = makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", zone_b, 1);

  {
    std::vector<HostVector> locality_hosts = {{host_0}, {host_1}};
    const auto locality_hosts_copy = locality_hosts;
    const HostsPerLocalityImpl hosts_per_locality(std::move(locality_hosts), true);
    EXPECT_TRUE(hosts_per_locality.hasLocalLocality());
    EXPECT_EQ(locality_hosts_copy, hosts_per_locality.get());
  }

  {
    std::vector<HostVector> locality_hosts = {{host_0}, {host_1}};
    const auto locality_hosts_copy = locality_hosts;
    const HostsPerLocalityImpl hosts_per_locality(std::move(locality_hosts), false);
    EXPECT_FALSE(hosts_per_locality.hasLocalLocality());
    EXPECT_EQ(locality_hosts_copy, hosts_per_locality.get());
  }
}

TEST_F(HostsWithLocalityImpl, Filter) {
  MockClusterMockPrioritySet cluster;
  envoy::config::core::v3::Locality zone_a;
  zone_a.set_zone("A");
  envoy::config::core::v3::Locality zone_b;
  zone_b.set_zone("B");
  HostSharedPtr host_0 = makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", zone_a, 1);
  HostSharedPtr host_1 = makeTestHost(cluster.info_, "tcp://10.0.0.1:1234", zone_b, 1);

  {
    std::vector<HostVector> locality_hosts = {{host_0}, {host_1}};
    const auto filtered =
        HostsPerLocalityImpl(std::move(locality_hosts), false).filter({[&host_0](const Host& host) {
          return &host == host_0.get();
        }})[0];
    EXPECT_FALSE(filtered->hasLocalLocality());
    const std::vector<HostVector> expected_locality_hosts = {{host_0}, {}};
    EXPECT_EQ(expected_locality_hosts, filtered->get());
  }

  {
    std::vector<HostVector> locality_hosts = {{host_0}, {host_1}};
    auto filtered =
        HostsPerLocalityImpl(std::move(locality_hosts), true).filter({[&host_1](const Host& host) {
          return &host == host_1.get();
        }})[0];
    EXPECT_TRUE(filtered->hasLocalLocality());
    const std::vector<HostVector> expected_locality_hosts = {{}, {host_1}};
    EXPECT_EQ(expected_locality_hosts, filtered->get());
  }
}

// Verifies that partitionHosts correctly splits hosts based on their health flags.
TEST(HostPartitionTest, PartitionHosts) {
  std::shared_ptr<MockClusterInfo> info{new NiceMock<MockClusterInfo>()};
  auto time_source = std::make_unique<NiceMock<MockTimeSystem>>();
  envoy::config::core::v3::Locality zone_a;
  zone_a.set_zone("A");
  envoy::config::core::v3::Locality zone_b;
  zone_b.set_zone("B");
  HostVector hosts{makeTestHost(info, "tcp://127.0.0.1:80", zone_a),
                   makeTestHost(info, "tcp://127.0.0.1:81", zone_a),
                   makeTestHost(info, "tcp://127.0.0.1:82", zone_b),
                   makeTestHost(info, "tcp://127.0.0.1:83", zone_b),
                   makeTestHost(info, "tcp://127.0.0.1:84", zone_b),
                   makeTestHost(info, "tcp://127.0.0.1:84", zone_b)};

  hosts[0]->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  hosts[1]->healthFlagSet(Host::HealthFlag::DEGRADED_ACTIVE_HC);
  hosts[2]->healthFlagSet(Host::HealthFlag::PENDING_ACTIVE_HC);
  hosts[2]->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  hosts[4]->healthFlagSet(Host::HealthFlag::EXCLUDED_VIA_IMMEDIATE_HC_FAIL);
  hosts[4]->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  hosts[5]->healthFlagSet(Host::HealthFlag::EDS_STATUS_DRAINING);

  auto hosts_per_locality =
      makeHostsPerLocality({{hosts[0], hosts[1]}, {hosts[2], hosts[3], hosts[4], hosts[5]}});

  auto update_hosts_params =
      HostSetImpl::partitionHosts(std::make_shared<const HostVector>(hosts), hosts_per_locality);

  EXPECT_EQ(6, update_hosts_params.hosts->size());
  EXPECT_EQ(1, update_hosts_params.healthy_hosts->get().size());
  EXPECT_EQ(hosts[3], update_hosts_params.healthy_hosts->get()[0]);
  EXPECT_EQ(1, update_hosts_params.degraded_hosts->get().size());
  EXPECT_EQ(hosts[1], update_hosts_params.degraded_hosts->get()[0]);
  EXPECT_EQ(3, update_hosts_params.excluded_hosts->get().size());
  EXPECT_EQ(hosts[2], update_hosts_params.excluded_hosts->get()[0]);
  EXPECT_EQ(hosts[4], update_hosts_params.excluded_hosts->get()[1]);
  EXPECT_EQ(hosts[5], update_hosts_params.excluded_hosts->get()[2]);

  EXPECT_EQ(2, update_hosts_params.hosts_per_locality->get()[0].size());
  EXPECT_EQ(4, update_hosts_params.hosts_per_locality->get()[1].size());

  EXPECT_EQ(0, update_hosts_params.healthy_hosts_per_locality->get()[0].size());
  EXPECT_EQ(1, update_hosts_params.healthy_hosts_per_locality->get()[1].size());
  EXPECT_EQ(hosts[3], update_hosts_params.healthy_hosts_per_locality->get()[1][0]);

  EXPECT_EQ(1, update_hosts_params.degraded_hosts_per_locality->get()[0].size());
  EXPECT_EQ(0, update_hosts_params.degraded_hosts_per_locality->get()[1].size());
  EXPECT_EQ(hosts[1], update_hosts_params.degraded_hosts_per_locality->get()[0][0]);

  EXPECT_EQ(0, update_hosts_params.excluded_hosts_per_locality->get()[0].size());
  EXPECT_EQ(3, update_hosts_params.excluded_hosts_per_locality->get()[1].size());
  EXPECT_EQ(hosts[2], update_hosts_params.excluded_hosts_per_locality->get()[1][0]);
  EXPECT_EQ(hosts[4], update_hosts_params.excluded_hosts_per_locality->get()[1][1]);
  EXPECT_EQ(hosts[5], update_hosts_params.excluded_hosts_per_locality->get()[1][2]);
}

TEST_F(ClusterInfoImplTest, MaxRequestsPerConnectionValidation) {
  const std::string yaml = R"EOF(
  name: cluster1
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
  max_requests_per_connection: 3
  typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        common_http_protocol_options:
          max_requests_per_connection: 3
        use_downstream_protocol_config: {}
)EOF";

  EXPECT_THROW_WITH_MESSAGE(makeCluster(yaml), EnvoyException,
                            "Only one of max_requests_per_connection from Cluster or "
                            "HttpProtocolOptions can be specified");
}

using PendingStreamQueueFactory =
    Extensions::QueuePolicy::QueuePolicyFactory<ConnectionPool::PendingStream>;

class RejectingQueuePolicyFactory : public PendingStreamQueueFactory {
public:
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }

  absl::StatusOr<Extensions::QueuePolicy::QueuePolicyUniquePtr<ConnectionPool::PendingStream>>
  createQueuePolicy(const Protobuf::Message&, const std::string& stat_prefix,
                    ProtobufMessage::ValidationVisitor&) override {
    stat_prefix_ = stat_prefix;
    return absl::InvalidArgumentError("queue policy creation failed");
  }

  std::string name() const override { return "envoy.queue_policy.rejecting"; }
  std::string stat_prefix_;
};

class SuccessfulQueuePolicyFactory : public PendingStreamQueueFactory {
public:
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }

  absl::StatusOr<Extensions::QueuePolicy::QueuePolicyUniquePtr<ConnectionPool::PendingStream>>
  createQueuePolicy(const Protobuf::Message&, const std::string& stat_prefix,
                    ProtobufMessage::ValidationVisitor&) override {
    stat_prefix_ = stat_prefix;
    return std::make_unique<Extensions::QueuePolicy::FifoQueue<ConnectionPool::PendingStream>>();
  }

  std::string name() const override { return "envoy.queue_policy.successful"; }
  std::string stat_prefix_;
};

TEST_F(ClusterInfoImplTest, InvalidQueuePolicyConfig) {
  const std::string yaml = R"EOF(
  name: cluster1
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
  queuing_policies:
    pending_rq_policy:
      name: envoy.queue_policy.invalid
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
)EOF";

  EXPECT_THROW_WITH_MESSAGE(makeCluster(yaml), EnvoyException,
                            "Didn't find a registered queue policy implementation for name: "
                            "'envoy.queue_policy.invalid'");
}

TEST_F(ClusterInfoImplTest, QueuePolicyCreationFailure) {
  RejectingQueuePolicyFactory factory;
  Registry::InjectFactory<PendingStreamQueueFactory> registered_factory(factory);

  const std::string yaml = R"EOF(
  name: cluster1
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
  queuing_policies:
    pending_rq_policy:
      name: envoy.queue_policy.rejecting
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
)EOF";

  EXPECT_THROW_WITH_MESSAGE(makeCluster(yaml), EnvoyException, "queue policy creation failed");
  EXPECT_EQ("cluster.cluster1.envoy.queue_policy.rejecting", factory.stat_prefix_);
}

TEST_F(ClusterInfoImplTest, QueuePolicyCreationSuccess) {
  SuccessfulQueuePolicyFactory factory;
  Registry::InjectFactory<PendingStreamQueueFactory> registered_factory(factory);

  const std::string yaml = R"EOF(
  name: cluster1
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
  queuing_policies:
    pending_rq_policy:
      name: envoy.queue_policy.successful
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
)EOF";

  auto cluster = makeCluster(yaml);
  const auto policy = cluster->info()->pendingRqQueuePolicy();
  ASSERT_TRUE(policy.has_value());
  EXPECT_EQ(&factory, policy->factory_);
  ASSERT_NE(nullptr, policy->config_);
  EXPECT_EQ("google.protobuf.Struct", policy->config_->GetTypeName());
  EXPECT_EQ("cluster.cluster1.envoy.queue_policy.successful", policy->stat_prefix_);
  EXPECT_EQ(policy->stat_prefix_, factory.stat_prefix_);
}

TEST_F(ClusterInfoImplTest, PendingRqTimeout) {
  const std::string yaml = R"EOF(
  name: cluster1
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
  connect_timeout: 0.1s
)EOF";

  const std::string with_timeout = R"EOF(
  queuing_policies:
    pending_rq_timeout: 0.25s
)EOF";

  EXPECT_EQ(std::nullopt, makeCluster(yaml)->info()->pendingRqTimeout());
  auto cluster = makeCluster(yaml + with_timeout);
  EXPECT_EQ(std::chrono::milliseconds(250), cluster->info()->pendingRqTimeout());
}

// A pending request timeout may be at or below the connect timeout, so that it can bound the wait
// for a stream on an established connection well below the time a new connection may take.
TEST_F(ClusterInfoImplTest, PendingRqTimeoutAtOrBelowConnectTimeout) {
  const std::string yaml = R"EOF(
  name: cluster1
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
  connect_timeout: 0.25s
  queuing_policies:
    pending_rq_timeout: )EOF";

  EXPECT_EQ(std::chrono::milliseconds(250),
            makeCluster(yaml + "0.25s")->info()->pendingRqTimeout());
  EXPECT_EQ(std::chrono::milliseconds(100), makeCluster(yaml + "0.1s")->info()->pendingRqTimeout());
  EXPECT_EQ(std::chrono::milliseconds(1), makeCluster(yaml + "0.001s")->info()->pendingRqTimeout());
}

// The pending request timeout must be at least one millisecond.
TEST(ClusterPendingRqTimeoutValidationTest, AtLeastOneMillisecond) {
  const std::string yaml = R"EOF(
  name: cluster1
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
  queuing_policies:
    pending_rq_timeout: )EOF";

  EXPECT_THROW_WITH_REGEX(TestUtility::validate(parseClusterFromV3Yaml(yaml + "0.000999s")),
                          EnvoyException, "Proto constraint validation failed.*PendingRqTimeout");
  EXPECT_NO_THROW(TestUtility::validate(parseClusterFromV3Yaml(yaml + "0.001s")));
}

TEST_F(ClusterInfoImplTest, DeprecatedMaxRequestsPerConnection) {
  const std::string yaml = R"EOF(
  name: cluster1
  type: STRICT_DNS
  lb_policy: ROUND_ROBIN
  max_requests_per_connection: 3
)EOF";

  auto cluster = makeCluster(yaml);

  EXPECT_EQ(3U, cluster->info()->maxRequestsPerConnection());
}

TEST_F(ClusterInfoImplTest, FilterChain) {
  {
    const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        explicit_http_config:
          http2_protocol_options: {}
  )EOF",
                                                         Network::Address::IpVersion::v4);

    auto cluster = makeCluster(yaml);
    NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
    EXPECT_FALSE(cluster->info()->createUpgradeFilterChain("foo", nullptr, callbacks));

    EXPECT_CALL(callbacks, setFilterConfigName(_)).Times(0);
    EXPECT_FALSE(cluster->info()->createFilterChain(callbacks));
  }

  {
    const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        explicit_http_config:
          http2_protocol_options: {}
        http_filters:
        - name: envoy.filters.http.upstream_codec
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.filters.http.upstream_codec.v3.UpstreamCodec
  )EOF",
                                                         Network::Address::IpVersion::v4);

    auto cluster = makeCluster(yaml);
    NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
    EXPECT_FALSE(cluster->info()->createUpgradeFilterChain("foo", nullptr, callbacks));

    EXPECT_CALL(callbacks, setFilterConfigName(_));
    EXPECT_TRUE(cluster->info()->createFilterChain(callbacks));
  }
}

class PriorityStateManagerTest : public Event::TestUsingSimulatedTime,
                                 public testing::Test,
                                 public UpstreamImplTestBase {};

TEST_F(PriorityStateManagerTest, LocalityClusterUpdate) {
  envoy::config::core::v3::Locality zone_a;
  zone_a.set_zone("A");
  envoy::config::core::v3::Locality zone_b;
  zone_b.set_zone("B");

  server_context_.local_info_.node_.mutable_locality()->CopyFrom(zone_a);

  // Construct cluster to use for updates
  const std::string cluster_yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - locality:
              zone: B
            lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: 127.0.0.1
                    port_value: 80
  )EOF";
  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(cluster_yaml);

  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);
  cluster->initialize([] { return absl::OkStatus(); });
  EXPECT_EQ(1UL, cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());

  // Make priority state manager and fill it with the initial state of the cluster and the added
  // hosts
  PriorityStateManager priority_state_manager(*cluster, server_context_.local_info_, nullptr);

  auto current_hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  HostVector hosts_added{makeTestHost(cluster->info(), "tcp://127.0.0.1:81", zone_b),
                         makeTestHost(cluster->info(), "tcp://127.0.0.1:82", zone_a)};

  envoy::config::endpoint::v3::LocalityLbEndpoints zone_a_endpoints;
  zone_a_endpoints.mutable_locality()->CopyFrom(zone_a);
  envoy::config::endpoint::v3::LocalityLbEndpoints zone_b_endpoints =
      cluster_config.load_assignment().endpoints()[0];

  priority_state_manager.initializePriorityFor(zone_b_endpoints);
  priority_state_manager.registerHostForPriority(hosts_added[0], zone_b_endpoints);
  priority_state_manager.registerHostForPriority(
      cluster->prioritySet().hostSetsPerPriority()[0]->hosts()[0], zone_b_endpoints);

  priority_state_manager.initializePriorityFor(zone_a_endpoints);
  priority_state_manager.registerHostForPriority(hosts_added[1], zone_a_endpoints);

  // Update the cluster's priority set with the added hosts
  priority_state_manager.updateClusterPrioritySet(
      0, std::move(priority_state_manager.priorityState()[0].first), hosts_added, std::nullopt,
      std::nullopt);

  // Check that the P=0 host set has the added hosts, and the expected HostsPerLocality state
  const HostVector& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  const HostsPerLocality& hosts_per_locality =
      cluster->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality();

  EXPECT_EQ(3UL, hosts.size());
  EXPECT_EQ(true, hosts_per_locality.hasLocalLocality());
  EXPECT_EQ(2UL, hosts_per_locality.get().size());

  EXPECT_EQ(1UL, hosts_per_locality.get()[0].size());
  EXPECT_EQ(zone_a, hosts_per_locality.get()[0][0]->locality());

  EXPECT_EQ(2UL, hosts_per_locality.get()[1].size());
  EXPECT_EQ(zone_b, hosts_per_locality.get()[1][0]->locality());
  EXPECT_EQ(zone_b, hosts_per_locality.get()[1][1]->locality());
}

// Test cluster-level retry policy with basic retry_on configuration.
TEST_P(ParametrizedClusterInfoImplTest, ClusterRetryPolicyBasic) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        explicit_http_config:
          http2_protocol_options: {}
        retry_policy:
          retry_on: "5xx,reset,connect-failure"
          num_retries: 3
          per_try_timeout: 2s
  )EOF";

  auto cluster = makeCluster(yaml);
  ASSERT_NE(cluster, nullptr);
  ASSERT_NE(cluster->info(), nullptr);

  const auto* retry_policy = cluster->info()->httpProtocolOptions().retryPolicy();
  ASSERT_NE(nullptr, retry_policy);
  EXPECT_EQ(3, retry_policy->numRetries());
  EXPECT_EQ(std::chrono::milliseconds(2000), retry_policy->perTryTimeout());
}

// Test cluster-level retry policy with retry back-off configuration.
TEST_P(ParametrizedClusterInfoImplTest, ClusterRetryPolicyWithBackoff) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        explicit_http_config:
          http2_protocol_options: {}
        retry_policy:
          retry_on: "gateway-error,connect-failure,refused-stream"
          num_retries: 5
          retry_back_off:
            base_interval: 0.1s
            max_interval: 1s
  )EOF";

  auto cluster = makeCluster(yaml);
  ASSERT_NE(cluster, nullptr);
  ASSERT_NE(cluster->info(), nullptr);

  const auto* retry_policy = cluster->info()->httpProtocolOptions().retryPolicy();
  ASSERT_NE(nullptr, retry_policy);
  EXPECT_EQ(5, retry_policy->numRetries());
}

// Test cluster-level retry policy with retriable status codes.
TEST_P(ParametrizedClusterInfoImplTest, ClusterRetryPolicyWithRetriableStatusCodes) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        explicit_http_config:
          http2_protocol_options: {}
        retry_policy:
          retry_on: "retriable-status-codes"
          num_retries: 2
          retriable_status_codes: [503, 429]
  )EOF";

  auto cluster = makeCluster(yaml);
  ASSERT_NE(cluster, nullptr);
  ASSERT_NE(cluster->info(), nullptr);

  const auto* retry_policy = cluster->info()->httpProtocolOptions().retryPolicy();
  ASSERT_NE(nullptr, retry_policy);
  EXPECT_EQ(2, retry_policy->numRetries());
}

// Test cluster-level retry policy with per try idle timeout.
TEST_P(ParametrizedClusterInfoImplTest, ClusterRetryPolicyWithPerTryIdleTimeout) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        explicit_http_config:
          http2_protocol_options: {}
        retry_policy:
          retry_on: "5xx"
          num_retries: 3
          per_try_timeout: 5s
          per_try_idle_timeout: 1s
  )EOF";

  auto cluster = makeCluster(yaml);
  ASSERT_NE(cluster, nullptr);
  ASSERT_NE(cluster->info(), nullptr);

  const auto* retry_policy = cluster->info()->httpProtocolOptions().retryPolicy();
  ASSERT_NE(nullptr, retry_policy);
  EXPECT_EQ(3, retry_policy->numRetries());
  EXPECT_EQ(std::chrono::milliseconds(5000), retry_policy->perTryTimeout());
  EXPECT_EQ(std::chrono::milliseconds(1000), retry_policy->perTryIdleTimeout());
}

// Test cluster with no retry policy.
TEST_P(ParametrizedClusterInfoImplTest, ClusterNoRetryPolicy) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF";

  auto cluster = makeCluster(yaml);
  ASSERT_NE(cluster, nullptr);
  ASSERT_NE(cluster->info(), nullptr);

  const auto* retry_policy = cluster->info()->httpProtocolOptions().retryPolicy();
  EXPECT_EQ(nullptr, retry_policy);
}

// Test cluster-level retry policy with rate limited retry back-off.
TEST_P(ParametrizedClusterInfoImplTest, ClusterRetryPolicyWithRateLimitedBackoff) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: STRICT_DNS
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        explicit_http_config:
          http2_protocol_options: {}
        retry_policy:
          retry_on: "retriable-status-codes"
          num_retries: 3
          retriable_status_codes: [429]
          rate_limited_retry_back_off:
            reset_headers:
              - name: "Retry-After"
                format: SECONDS
            max_interval: 300s
  )EOF";

  auto cluster = makeCluster(yaml);
  ASSERT_NE(cluster, nullptr);
  ASSERT_NE(cluster->info(), nullptr);

  const auto* retry_policy = cluster->info()->httpProtocolOptions().retryPolicy();
  ASSERT_NE(nullptr, retry_policy);
  EXPECT_EQ(3, retry_policy->numRetries());
}

TEST_F(StaticClusterImplTest, RingHashUsesEndpointHostnameForHashing) {
  const std::string yaml = R"EOF(
    name: staticcluster
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: RING_HASH
    common_lb_config:
      consistent_hashing_lb_config:
        use_hostname_for_hashing: true
    load_assignment:
      endpoints:
      - lb_endpoints:
        - endpoint:
            hostname: foo.example.com
            address:
              socket_address:
                address: 10.0.0.1
                port_value: 443
        - endpoint:
            address:
              socket_address:
                address: 10.0.0.2
                port_value: 443
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = parseClusterFromV3Yaml(yaml);
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  std::shared_ptr<StaticClusterImpl> cluster = createCluster(cluster_config, factory_context);
  cluster->initialize([] { return absl::OkStatus(); });

  const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(2UL, hosts.size());
  EXPECT_EQ("foo.example.com", hosts[0]->hostname());
  EXPECT_EQ("", hosts[1]->hostname());

  ThreadAwareLoadBalancerPtr thread_aware_lb = cluster->info()->loadBalancerFactory().create(
      cluster->info()->loadBalancerConfig(), *cluster->info(), cluster->prioritySet(), runtime_,
      random_, api_->timeSource());
  ASSERT_OK(thread_aware_lb->initialize());
  LoadBalancerPtr lb = thread_aware_lb->factory()->create({cluster->prioritySet(), nullptr});

  {
    // Ring entries of the first host are keyed by the endpoint hostname.
    NiceMock<MockLoadBalancerContext> context;
    EXPECT_CALL(context, computeHashKey())
        .WillRepeatedly(Return(HashUtil::xxHash64("foo.example.com_0")));
    EXPECT_EQ(hosts[0], lb->chooseHost(&context).host);
  }
  {
    // The second host has no hostname and falls back to its resolved address.
    NiceMock<MockLoadBalancerContext> context;
    EXPECT_CALL(context, computeHashKey())
        .WillRepeatedly(Return(HashUtil::xxHash64("10.0.0.2:443_0")));
    EXPECT_EQ(hosts[1], lb->chooseHost(&context).host);
  }
}

TEST_P(StrictDnsClusterImplParamTest, WarnEmptyResponseHoldTimeWhereIgnored) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  constexpr absl::string_view yaml_template = R"EOF(
    name: name
    connect_timeout: 0.25s
    cluster_type:
      name: envoy.cluster.dns
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.dns.v3.DnsCluster
        all_addresses_in_single_endpoint: {}
        {}
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF";
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  // Strict DNS takes the field with the new implementation. Logical DNS ignores it, the older
  // implementation ignores it for both, and the warning names the reason.
  for (const bool logical : {false, true}) {
    const std::string yaml = fmt::format(yaml_template, logical, "empty_response_hold_time: 30s");
    if (std::string(GetParam()) == "true" && !logical) {
      EXPECT_LOG_NOT_CONTAINS("warn", "empty_response_hold_time is ignored", {
        auto cluster =
            *createStrictDnsCluster(parseClusterFromV3Yaml(yaml), factory_context, dns_resolver_);
      });
    } else {
      EXPECT_LOG_CONTAINS("warn",
                          logical ? "takes effect only for strict DNS and this is logical DNS"
                                  : "takes effect only with "
                                    "envoy.reloadable_features.enable_new_dns_implementation",
                          {
                            auto cluster = *createStrictDnsCluster(parseClusterFromV3Yaml(yaml),
                                                                   factory_context, dns_resolver_);
                          });
    }
    // Without the field there is nothing to warn about.
    EXPECT_LOG_NOT_CONTAINS("warn", "empty_response_hold_time is ignored", {
      auto cluster =
          *createStrictDnsCluster(parseClusterFromV3Yaml(fmt::format(yaml_template, logical, "")),
                                  factory_context, dns_resolver_);
    });
  }
}

TEST_P(StrictDnsClusterImplParamTest, WarnSkipDrainingOnResolutionWithoutSingleEndpoint) {
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_new_dns_implementation", GetParam()}});

  constexpr absl::string_view yaml_template = R"EOF(
    name: name
    connect_timeout: 0.25s
    cluster_type:
      name: envoy.cluster.dns
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.dns.v3.DnsCluster
        all_addresses_in_single_endpoint: {}
        {}
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:
            - endpoint:
                address:
                  socket_address:
                    address: foo.bar.com
                    port_value: 443
  )EOF";
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);

  // Explicitly enabled on a strict DNS cluster: misconfiguration.
  EXPECT_LOG_CONTAINS("warn", "skip_draining_on_resolution is set to true but only takes effect", {
    auto cluster =
        *createStrictDnsCluster(parseClusterFromV3Yaml(fmt::format(
                                    yaml_template, false, "skip_draining_on_resolution: true")),
                                factory_context, dns_resolver_);
  });
  // Unset defaults to true but is not a misconfiguration.
  EXPECT_LOG_NOT_CONTAINS(
      "warn", "skip_draining_on_resolution is set to true but only takes effect", {
        auto cluster =
            *createStrictDnsCluster(parseClusterFromV3Yaml(fmt::format(yaml_template, false, "")),
                                    factory_context, dns_resolver_);
      });
  // Explicitly disabled on a strict DNS cluster.
  EXPECT_LOG_NOT_CONTAINS(
      "warn", "skip_draining_on_resolution is set to true but only takes effect", {
        auto cluster = *createStrictDnsCluster(
            parseClusterFromV3Yaml(
                fmt::format(yaml_template, false, "skip_draining_on_resolution: false")),
            factory_context, dns_resolver_);
      });
  // Explicitly enabled on a logical DNS cluster.
  EXPECT_LOG_NOT_CONTAINS(
      "warn", "skip_draining_on_resolution is set to true but only takes effect", {
        auto cluster =
            *createStrictDnsCluster(parseClusterFromV3Yaml(fmt::format(
                                        yaml_template, true, "skip_draining_on_resolution: true")),
                                    factory_context, dns_resolver_);
      });
}

// The server context's mock dispatcher reads the global time system, which
// Event::TestUsingSimulatedTime makes simulated, so simTime() moves the clock the cluster reads.
class DnsEmptyResponseHoldTest : public Event::TestUsingSimulatedTime,
                                 public StrictDnsClusterImplTest {
protected:
  // `hold` goes into the DnsCluster config and `cluster_fields` into the Cluster, one field per
  // line at the indentation each sits at.
  std::string clusterYaml(absl::string_view hold, const std::vector<std::string>& names,
                          absl::string_view cluster_fields = "") {
    std::string endpoints;
    for (const std::string& name : names) {
      absl::StrAppend(&endpoints, fmt::format(R"EOF(
            - endpoint:
                address:
                  socket_address:
                    address: {}
                    port_value: 443)EOF",
                                              name));
    }
    return fmt::format(R"EOF(
    name: name
    connect_timeout: 0.25s
    {}
    cluster_type:
      name: envoy.cluster.dns
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.dns.v3.DnsCluster
        all_addresses_in_single_endpoint: {}
        dns_refresh_rate: 5s
        dns_failure_refresh_rate:
          base_interval: 1s
        {}
    lb_policy: ROUND_ROBIN
    load_assignment:
        endpoints:
          - lb_endpoints:{}
  )EOF",
                       cluster_fields, logical_, hold, endpoints);
  }

  // Sets up one resolver per name. The mock matches the newest expectation first, so the resolvers
  // are stored in reverse order of creation to line up with the targets.
  void setUpCluster(absl::string_view hold, const std::vector<std::string>& names = {"foo.bar.com"},
                    absl::string_view cluster_fields = "",
                    std::shared_ptr<MockHealthChecker> health_checker = nullptr) {
    scoped_runtime_.mergeValues(
        {{"envoy.reloadable_features.enable_new_dns_implementation", "true"}});
    for (size_t i = 0; i < names.size(); ++i) {
      resolvers_.push_back(
          std::make_unique<ResolverData>(*dns_resolver_, server_context_.dispatcher_));
    }
    std::reverse(resolvers_.begin(), resolvers_.end());
    factory_context_ = std::make_unique<Envoy::Upstream::ClusterFactoryContextImpl>(
        server_context_, nullptr, nullptr, false);
    cluster_ =
        *createStrictDnsCluster(parseClusterFromV3Yaml(clusterYaml(hold, names, cluster_fields)),
                                *factory_context_, dns_resolver_);
    if (health_checker != nullptr) {
      cluster_->setHealthChecker(health_checker);
    }
    cluster_->initialize([] { return absl::OkStatus(); });
    member_update_cb_ = cluster_->prioritySet().addMemberUpdateCb(
        [this](const HostVector& added, const HostVector& removed) {
          ++member_updates_;
          hosts_removed_ += removed.size();
          hosts_added_ += added.size();
        });
  }

  void respond(const std::list<std::string>& addresses, size_t target = 0) {
    // Every completed resolution, a held one included, keeps the 5s refresh rate rather than the
    // 1s failure refresh rate.
    EXPECT_CALL(*resolvers_[target]->timer_, enableTimer(std::chrono::milliseconds(5000), _));
    resolvers_[target]->dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                                      TestUtility::makeDnsResponse(addresses));
  }

  // Sends a failed resolution. The first failure after a success reschedules below the 1s failure
  // refresh rate, rather than at the 5s refresh rate.
  void fail() {
    EXPECT_CALL(*resolvers_[0]->timer_,
                enableTimer(testing::Lt(std::chrono::milliseconds(1000)), _));
    resolvers_[0]->dns_callback_(Network::DnsResolver::ResolutionStatus::Failure, "",
                                 TestUtility::makeDnsResponse({}));
  }

  const HostVector& hosts() { return cluster_->prioritySet().hostSetsPerPriority()[0]->hosts(); }
  size_t hostCount() { return hosts().size(); }
  const ClusterConfigUpdateStats& stats() { return cluster_->info()->configUpdateStats(); }
  uint64_t emptyUpdates() { return stats().update_empty_.value(); }

  // Sets all_addresses_in_single_endpoint, which makes the cluster logical DNS.
  bool logical_{};
  TestScopedRuntime scoped_runtime_;
  std::vector<std::unique_ptr<ResolverData>> resolvers_;
  std::unique_ptr<Envoy::Upstream::ClusterFactoryContextImpl> factory_context_;
  std::shared_ptr<ClusterImplBase> cluster_;
  Common::CallbackHandlePtr member_update_cb_;
  size_t member_updates_{};
  size_t hosts_added_{};
  size_t hosts_removed_{};
};

// Responses with no addresses keep the hosts and publish no update until the hold has passed since
// the first of them, and the first one after that removes them.
TEST_F(DnsEmptyResponseHoldTest, KeepsHostsUntilHoldEnds) {
  setUpCluster("empty_response_hold_time: 30s");
  respond({"127.0.0.1", "127.0.0.2"});
  EXPECT_EQ(2, hostCount());
  const size_t updates_before_hold = member_updates_;

  simTime().advanceTimeWait(std::chrono::seconds(10));
  EXPECT_EQ(0, emptyUpdates());
  respond({});
  EXPECT_EQ(2, hostCount());
  EXPECT_EQ(1, emptyUpdates());

  // The hold counts from the first response with no addresses, not from the last one with them.
  simTime().advanceTimeWait(std::chrono::seconds(29));
  respond({});
  EXPECT_EQ(2, hostCount());
  EXPECT_EQ(2, emptyUpdates());
  EXPECT_EQ(3, stats().update_success_.value());
  EXPECT_EQ(updates_before_hold, member_updates_);

  simTime().advanceTimeWait(std::chrono::seconds(1));
  respond({});
  EXPECT_EQ(0, hostCount());
  // The removal is published, which is what drains the removed hosts' connection pools.
  EXPECT_EQ(updates_before_hold + 1, member_updates_);
  EXPECT_EQ(2, hosts_removed_);
  EXPECT_EQ(2, emptyUpdates());
  EXPECT_EQ(0, stats().update_failure_.value());

  // A later response with no addresses removes nothing more and publishes nothing, and the same
  // addresses come back as new hosts.
  const uint64_t no_rebuild_before = stats().update_no_rebuild_.value();
  respond({});
  EXPECT_EQ(0, hostCount());
  EXPECT_EQ(updates_before_hold + 1, member_updates_);
  EXPECT_EQ(no_rebuild_before + 1, stats().update_no_rebuild_.value());
  respond({"127.0.0.1", "127.0.0.2"});
  EXPECT_EQ(2, hostCount());
  EXPECT_EQ(4, hosts_added_);
  EXPECT_EQ(2, emptyUpdates());
  EXPECT_EQ(0, stats().update_failure_.value());
}

// A response with addresses ends the hold, so the next response with no addresses starts a new one.
TEST_F(DnsEmptyResponseHoldTest, ResponseWithAddressesEndsHold) {
  setUpCluster("empty_response_hold_time: 30s");
  respond({"127.0.0.1"});
  simTime().advanceTimeWait(std::chrono::seconds(20));
  respond({});
  EXPECT_EQ(1, hostCount());

  simTime().advanceTimeWait(std::chrono::seconds(5));
  respond({"127.0.0.1", "127.0.0.2"});
  EXPECT_EQ(2, hostCount());

  simTime().advanceTimeWait(std::chrono::seconds(25));
  respond({});
  EXPECT_EQ(2, hostCount());

  simTime().advanceTimeWait(std::chrono::seconds(29));
  respond({});
  EXPECT_EQ(2, hostCount());

  simTime().advanceTimeWait(std::chrono::seconds(1));
  respond({});
  EXPECT_EQ(0, hostCount());
}

// A repeated answer with the same addresses ends the hold, as a changed one does.
TEST_F(DnsEmptyResponseHoldTest, UnchangedResponseEndsHold) {
  setUpCluster("empty_response_hold_time: 30s");
  respond({"127.0.0.1"});
  respond({});
  simTime().advanceTimeWait(std::chrono::seconds(20));
  respond({"127.0.0.1"});
  simTime().advanceTimeWait(std::chrono::seconds(20));
  respond({});
  simTime().advanceTimeWait(std::chrono::seconds(29));
  respond({});
  EXPECT_EQ(1, hostCount());
  simTime().advanceTimeWait(std::chrono::seconds(1));
  respond({});
  EXPECT_EQ(0, hostCount());
}

// A first answer with no addresses has nothing to hold.
TEST_F(DnsEmptyResponseHoldTest, FirstEmptyResponseHoldsNothing) {
  setUpCluster("empty_response_hold_time: 30s");
  respond({});
  EXPECT_EQ(0, hostCount());
  EXPECT_EQ(0, member_updates_);
  EXPECT_EQ(1, stats().update_no_rebuild_.value());
  EXPECT_EQ(0, emptyUpdates());
  EXPECT_EQ(0, stats().update_failure_.value());
  respond({"127.0.0.1"});
  EXPECT_EQ(1, hostCount());
}

// A failed resolution keeps the hosts and neither starts, ends nor restarts the hold.
TEST_F(DnsEmptyResponseHoldTest, FailureKeepsHostsAndHoldClock) {
  setUpCluster("empty_response_hold_time: 30s");
  respond({"127.0.0.1", "127.0.0.2"});
  simTime().advanceTimeWait(std::chrono::seconds(20));
  fail();
  EXPECT_EQ(2, hostCount());
  EXPECT_EQ(1, stats().update_failure_.value());

  simTime().advanceTimeWait(std::chrono::seconds(20));
  respond({});
  EXPECT_EQ(2, hostCount());
  simTime().advanceTimeWait(std::chrono::seconds(5));
  fail();
  simTime().advanceTimeWait(std::chrono::seconds(20));
  respond({});
  EXPECT_EQ(2, hostCount());
  simTime().advanceTimeWait(std::chrono::seconds(5));
  respond({});
  EXPECT_EQ(0, hostCount());
}

// Each endpoint keeps its own hold, so an endpoint that keeps answering does not hold another
// endpoint's hosts.
TEST_F(DnsEmptyResponseHoldTest, HoldIsPerEndpoint) {
  setUpCluster("empty_response_hold_time: 30s", {"foo.bar.com", "bar.baz.com"});
  respond({"127.0.0.1"}, 0);
  respond({"127.0.0.2"}, 1);
  EXPECT_EQ(2, hostCount());

  respond({}, 0);
  simTime().advanceTimeWait(std::chrono::seconds(20));
  respond({}, 1);
  EXPECT_EQ(2, hostCount());

  simTime().advanceTimeWait(std::chrono::seconds(10));
  respond({}, 1);
  respond({}, 0);
  ASSERT_EQ(1, hostCount());
  EXPECT_EQ("127.0.0.2:443",
            cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->address()->asString());
}

// A hold below 1ms would round down to none, so the config rejects it.
TEST_F(DnsEmptyResponseHoldTest, RejectsHoldBelowOneMillisecond) {
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  EXPECT_THROW_WITH_REGEX(
      createStrictDnsCluster(
          parseClusterFromV3Yaml(clusterYaml("empty_response_hold_time: 0.0005s", {"foo.bar.com"})),
          factory_context, dns_resolver_)
          .IgnoreError(),
      EnvoyException, "Proto constraint validation failed.*EmptyResponseHoldTime");
}

// A TTL longer than the hold still has its first response with no addresses held, since the hold
// starts with that response. Such a response carries no TTL, so with respect_dns_ttl it schedules
// the next resolution at the refresh rate, whether it is held or ends the hold.
TEST_F(DnsEmptyResponseHoldTest, HoldsEmptyResponseAfterTtlLongerThanHold) {
  setUpCluster("empty_response_hold_time: 30s\n        respect_dns_ttl: true");
  EXPECT_CALL(*resolvers_[0]->timer_, enableTimer(std::chrono::milliseconds(300000), _));
  resolvers_[0]->dns_callback_(
      Network::DnsResolver::ResolutionStatus::Completed, "",
      TestUtility::makeDnsResponse({"127.0.0.1"}, std::chrono::seconds(300)));
  ASSERT_EQ(1, hostCount());

  simTime().advanceTimeWait(std::chrono::seconds(300));
  respond({});
  EXPECT_EQ(1, hostCount());
  EXPECT_EQ(1, emptyUpdates());

  simTime().advanceTimeWait(std::chrono::seconds(29));
  respond({});
  EXPECT_EQ(1, hostCount());
  EXPECT_EQ(2, emptyUpdates());

  simTime().advanceTimeWait(std::chrono::seconds(1));
  respond({});
  EXPECT_EQ(0, hostCount());
}

// The smallest hold the config accepts is 1ms.
TEST_F(DnsEmptyResponseHoldTest, AcceptsOneMillisecondHold) {
  setUpCluster("empty_response_hold_time: 0.001s");
  respond({"127.0.0.1"});
  respond({});
  EXPECT_EQ(1, hostCount());
  simTime().advanceTimeWait(std::chrono::milliseconds(1));
  respond({});
  EXPECT_EQ(0, hostCount());
}

// After the hold, strict DNS removes hosts as it removes any host that leaves DNS, so with active
// health checking a host that passes its checks stays until it fails them.
TEST_F(DnsEmptyResponseHoldTest, HoldExpiryFollowsHostRemovalRules) {
  auto health_checker = std::make_shared<NiceMock<MockHealthChecker>>();
  setUpCluster("empty_response_hold_time: 30s", {"foo.bar.com"}, "", health_checker);
  respond({"127.0.0.1", "127.0.0.2"});
  ASSERT_EQ(2, hostCount());
  for (const HostSharedPtr& host : hosts()) {
    host->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    host->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
  }

  // Within the hold nothing is marked for removal or published.
  const size_t updates_before_hold = member_updates_;
  respond({});
  EXPECT_EQ(updates_before_hold, member_updates_);
  for (const HostSharedPtr& host : hosts()) {
    EXPECT_FALSE(host->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }
  simTime().advanceTimeWait(std::chrono::seconds(30));
  respond({});
  ASSERT_EQ(2, hostCount());
  for (const HostSharedPtr& host : hosts()) {
    EXPECT_TRUE(host->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }

  // A host that fails its checks goes on the next resolution.
  const std::string failing = hosts()[0]->address()->asString();
  hosts()[0]->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  respond({});
  ASSERT_EQ(1, hostCount());
  EXPECT_NE(failing, hosts()[0]->address()->asString());
}

// With ignore_health_on_host_removal, the end of the hold removes strict DNS hosts that pass their
// checks.
TEST_F(DnsEmptyResponseHoldTest, IgnoreHealthOnHostRemovalEndsHoldForHealthyHosts) {
  auto health_checker = std::make_shared<NiceMock<MockHealthChecker>>();
  setUpCluster("empty_response_hold_time: 30s", {"foo.bar.com"},
               "ignore_health_on_host_removal: true", health_checker);
  respond({"127.0.0.1", "127.0.0.2"});
  ASSERT_EQ(2, hostCount());
  for (const HostSharedPtr& host : hosts()) {
    host->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    host->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
  }

  respond({});
  simTime().advanceTimeWait(std::chrono::seconds(29));
  respond({});
  EXPECT_EQ(2, hostCount());

  simTime().advanceTimeWait(std::chrono::seconds(1));
  respond({});
  EXPECT_EQ(0, hostCount());
  EXPECT_EQ(2, hosts_removed_);
}

// Without the field, strict DNS removes the hosts on the first response with no addresses.
TEST_F(DnsEmptyResponseHoldTest, NoHoldRemovesHostsAtOnce) {
  setUpCluster("");
  respond({"127.0.0.1", "127.0.0.2"});
  EXPECT_EQ(2, hostCount());
  simTime().advanceTimeWait(std::chrono::seconds(1));
  respond({});
  EXPECT_EQ(0, hostCount());
  EXPECT_EQ(0, emptyUpdates());
}

// Logical DNS ignores the field, so it keeps its host through responses with no addresses past the
// hold and counts each as a failure, as it does without the field.
TEST_F(DnsEmptyResponseHoldTest, LogicalDnsIgnoresHold) {
  logical_ = true;
  setUpCluster("empty_response_hold_time: 30s");
  respond({"127.0.0.1", "127.0.0.2"});
  ASSERT_EQ(1, hostCount());
  const size_t updates_before = member_updates_;

  for (int i = 0; i < 2; ++i) {
    simTime().advanceTimeWait(std::chrono::seconds(31));
    // A failure reschedules by the failure backoff rather than at the 5s refresh rate.
    EXPECT_CALL(*resolvers_[0]->timer_,
                enableTimer(testing::Lt(std::chrono::milliseconds(1000 << i)), _));
    resolvers_[0]->dns_callback_(Network::DnsResolver::ResolutionStatus::Completed, "",
                                 TestUtility::makeDnsResponse({}));
  }
  EXPECT_EQ(1, hostCount());
  EXPECT_EQ(updates_before, member_updates_);
  EXPECT_EQ(2, stats().update_failure_.value());
  EXPECT_EQ(0, emptyUpdates());
}

} // namespace
} // namespace Upstream
} // namespace Envoy

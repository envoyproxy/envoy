#include <memory>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/health_check.pb.h"
#include "envoy/config/endpoint/v3/endpoint.pb.h"
#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/service/discovery/v3/discovery.pb.h"
#include "envoy/stats/scope.h"

#include "source/common/common/base64.h"
#include "source/common/config/utility.h"
#include "source/common/network/address_impl.h"
#include "source/common/singleton/manager_impl.h"
#include "source/extensions/clusters/eds/eds.h"
#include "source/server/transport_socket_config_impl.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/common/upstream/utility.h"
#include "test/mocks/config/eds_resources_cache.h"
#include "test/mocks/protobuf/mocks.h"
#include "test/mocks/server/admin.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/health_checker.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::Envoy::StatusHelpers::IsOk;
using testing::_;
using testing::DoAll;
using ::testing::Not;
using testing::Return;
using testing::SaveArg;

namespace Envoy {
namespace Upstream {
namespace {

class EdsTest : public testing::Test, public Event::TestUsingSimulatedTime {
public:
  EdsTest() { resetCluster(); }

  void resetCluster() {
    resetCluster(R"EOF(
      name: name
      connect_timeout: 0.25s
      type: EDS
      lb_policy: ROUND_ROBIN
      eds_cluster_config:
        service_name: fare
        eds_config:
          api_config_source:
            api_type: REST
            cluster_names:
            - eds
            refresh_delay: 1s
    )EOF",
                 Cluster::InitializePhase::Secondary);
  }

  //  Define a cluster with secure and unsecure (default) transport
  //  sockets.
  void resetClusterWithTransportSockets(bool repeated_names = false, bool fallback = false) {
    std::string config = R"EOF(
      name: name
      connect_timeout: 0.25s
      type: EDS
      lb_policy: ROUND_ROBIN
      eds_cluster_config:
        service_name: fare
        eds_config:
          api_config_source:
            api_type: REST
            cluster_names:
            - eds
            refresh_delay: 1s
      transport_socket_matches:
      - match:
          secure: enabled
        name: secure-mode
        transport_socket:
          name: envoy.transport_sockets.tls
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.UpstreamTlsContext
      - match: {}
        name: default-mode
        transport_socket:
          name: envoy.transport_sockets.raw_buffer
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.transport_sockets.raw_buffer.v3.RawBuffer
 )EOF";
    if (repeated_names) {
      config.replace(config.find("secure-mode"), std::string("secure-mode").size(), "default");
      config.replace(config.find("default-mode"), std::string("default-mode").size(), "default");
    }
    if (fallback) {
      config.erase(config.find("      - match: {}"));
    }
    resetCluster(config, Cluster::InitializePhase::Secondary);
  }

  void resetClusterDrainOnHostRemoval() {
    resetCluster(R"EOF(
        name: name
        connect_timeout: 0.25s
        type: EDS
        lb_policy: ROUND_ROBIN
        ignore_health_on_host_removal: true
        eds_cluster_config:
          service_name: fare
          eds_config:
            api_config_source:
              api_type: REST
              cluster_names:
              - eds
              refresh_delay: 1s
    )EOF",
                 Cluster::InitializePhase::Secondary);
  }

  void resetClusterLoadedFromFile() {
    resetCluster(R"EOF(
      name: name
      connect_timeout: 0.25s
      type: EDS
      lb_policy: ROUND_ROBIN
      eds_cluster_config:
        eds_config:
          path: "eds path"
    )EOF",
                 Cluster::InitializePhase::Primary);
  }

  void resetCluster(const std::string& yaml_config, Cluster::InitializePhase initialize_phase) {
    server_context_.local_info_.node_.mutable_locality()->set_zone("us-east-1a");
    eds_cluster_ = parseClusterFromV3Yaml(yaml_config);
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               true);
    cluster_ = *EdsClusterImpl::create(eds_cluster_, factory_context);
    EXPECT_EQ(initialize_phase, cluster_->initializePhase());
    eds_callbacks_ = server_context_.cluster_manager_.subscription_factory_.callbacks_;
  }

  void initialize() {
    EXPECT_CALL(server_context_, timeSource()).WillRepeatedly(testing::ReturnRef(simTime()));
    EXPECT_CALL(*server_context_.cluster_manager_.subscription_factory_.subscription_, start(_));
    cluster_->initialize([this] {
      initialized_ = true;
      return absl::OkStatus();
    });
  }

  void doOnConfigUpdateVerifyNoThrow(
      const envoy::config::endpoint::v3::ClusterLoadAssignment& cluster_load_assignment) {
    const auto decoded_resources =
        TestUtility::decodeResources({cluster_load_assignment}, "cluster_name");
    EXPECT_OK(eds_callbacks_->onConfigUpdate(decoded_resources.refvec_, ""));
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  bool initialized_{};
  Stats::TestUtil::TestStore& stats_ = server_context_.store_;

  envoy::config::cluster::v3::Cluster eds_cluster_;
  EdsClusterImplSharedPtr cluster_;
  Config::SubscriptionCallbacks* eds_callbacks_{};
};

class EdsWithHealthCheckUpdateTest : public EdsTest {
protected:
  EdsWithHealthCheckUpdateTest() = default;

  // Build the initial cluster with some endpoints.
  void initializeCluster(const std::vector<uint32_t> endpoint_ports,
                         const bool ignore_health_on_host_removal) {
    resetCluster(ignore_health_on_host_removal);

    auto health_checker = std::make_shared<MockHealthChecker>();
    EXPECT_CALL(*health_checker, start());
    EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
    cluster_->setHealthChecker(health_checker);

    cluster_load_assignment_.set_cluster_name("fare");

    for (const auto& port : endpoint_ports) {
      addEndpoint(port);
    }

    doOnConfigUpdateVerifyNoThrow(cluster_load_assignment_);

    // Make sure the cluster is rebuilt.
    EXPECT_EQ(0UL,
              stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());
    {
      auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
      EXPECT_EQ(hosts.size(), 2);

      EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
      EXPECT_TRUE(hosts[1]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));

      // Remove the pending HC flag. This is normally done by the health checker.
      hosts[0]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
      hosts[1]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);

      // Mark the hosts as healthy
      hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
      hosts[1]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    }
  }

  void resetCluster(const bool ignore_health_on_host_removal) {
    constexpr absl::string_view config = R"EOF(
      name: name
      connect_timeout: 0.25s
      type: EDS
      lb_policy: ROUND_ROBIN
      ignore_health_on_host_removal: {}
      eds_cluster_config:
        service_name: fare
        eds_config:
          api_config_source:
            api_type: REST
            cluster_names:
            - eds
            refresh_delay: 1s
      )EOF";
    EdsTest::resetCluster(fmt::format(config, ignore_health_on_host_removal),
                          Cluster::InitializePhase::Secondary);
  }

  void addEndpoint(const uint32_t port) {
    auto* endpoints = cluster_load_assignment_.add_endpoints();
    auto* socket_address = endpoints->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port);
  }

  void updateEndpointHealthCheckPortAtIndex(const uint32_t index, const uint32_t port) {
    cluster_load_assignment_.mutable_endpoints(index)
        ->mutable_lb_endpoints(0)
        ->mutable_endpoint()
        ->mutable_health_check_config()
        ->set_port_value(port);

    doOnConfigUpdateVerifyNoThrow(cluster_load_assignment_);

    // Always rebuild if health check config is changed.
    EXPECT_EQ(0UL,
              stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());
  }

  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment_;
};

// Validate that onConfigUpdate() with unexpected cluster names rejects config.
TEST_F(EdsTest, OnConfigUpdateWrongName) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("wrong name");
  const auto decoded_resources =
      TestUtility::decodeResources({cluster_load_assignment}, "cluster_name");
  initialize();
  try {
    THROW_IF_NOT_OK(eds_callbacks_->onConfigUpdate(decoded_resources.refvec_, ""));
  } catch (const EnvoyException& e) {
    eds_callbacks_->onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::UpdateRejected,
                                         &e);
  }
  EXPECT_TRUE(initialized_);
}

// Validate that onConfigUpdate() with empty cluster vector size ignores config.
TEST_F(EdsTest, OnConfigUpdateEmpty) {
  initialize();
  EXPECT_OK(eds_callbacks_->onConfigUpdate({}, ""));
  Protobuf::RepeatedPtrField<std::string> removed_resources;
  EXPECT_OK(eds_callbacks_->onConfigUpdate({}, removed_resources, ""));
  EXPECT_EQ(2UL, stats_.findCounterByString("cluster.name.update_empty").value().get().value());
  EXPECT_TRUE(initialized_);
}

// Validate that onConfigUpdate() with unexpected cluster vector size rejects config.
TEST_F(EdsTest, OnConfigUpdateWrongSize) {
  initialize();
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  const auto decoded_resources = TestUtility::decodeResources(
      {cluster_load_assignment, cluster_load_assignment}, "cluster_name");
  try {
    THROW_IF_NOT_OK(eds_callbacks_->onConfigUpdate(decoded_resources.refvec_, ""));
  } catch (const EnvoyException& e) {
    eds_callbacks_->onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::UpdateRejected,
                                         &e);
  }
  EXPECT_TRUE(initialized_);
}

// Validate that onConfigUpdate() with the expected cluster accepts config.
TEST_F(EdsTest, OnConfigUpdateSuccess) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
  EXPECT_EQ(1UL,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());
}

// Validate that delta-style onConfigUpdate() with the expected cluster accepts config.
TEST_F(EdsTest, DeltaOnConfigUpdateSuccess) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  initialize();

  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> resources;
  auto* resource = resources.Add();
  std::ignore = resource->mutable_resource()->PackFrom(cluster_load_assignment);
  resource->set_version("v1");
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::endpoint::v3::ClusterLoadAssignment>(
          resources, "cluster_name");
  EXPECT_OK(eds_callbacks_->onConfigUpdate(decoded_resources.refvec_, {}, "v1"));

  EXPECT_TRUE(initialized_);
  EXPECT_EQ(1UL,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());
}

// Validate that onConfigUpdate() with no service name accepts config.
TEST_F(EdsTest, NoServiceNameOnSuccessConfigUpdate) {
  resetCluster(R"EOF(
      name: name
      connect_timeout: 0.25s
      type: EDS
      lb_policy: ROUND_ROBIN
      eds_cluster_config:
        eds_config:
          api_config_source:
            api_type: REST
            cluster_names:
            - eds
            refresh_delay: 1s
    )EOF",
               Cluster::InitializePhase::Secondary);
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("name");
  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
}

// Validate that EDS cluster loaded from file as primary cluster
TEST_F(EdsTest, EdsClusterFromFileIsPrimaryCluster) {
  resetClusterLoadedFromFile();
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("name");
  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
}

// Verify that host weight changes cause a full rebuild.
TEST_F(EdsTest, EndpointWeightChangeCausesRebuild) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* endpoint = endpoints->add_lb_endpoints();
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address("1.2.3.4");
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);
  endpoint->mutable_load_balancing_weight()->set_value(30);

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
  EXPECT_EQ(0UL,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());
  EXPECT_EQ(30UL, stats_.findGaugeByString("cluster.name.max_host_weight").value().get().value());
  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 1);
  EXPECT_EQ(hosts[0]->weight(), 30);

  endpoint->mutable_load_balancing_weight()->set_value(31);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_EQ(0UL,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());
  EXPECT_EQ(31UL, stats_.findGaugeByString("cluster.name.max_host_weight").value().get().value());
  auto& new_hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(new_hosts.size(), 1);
  EXPECT_EQ(new_hosts[0]->weight(), 31);
}

// Verify that an unchanged endpoint keeps its host, and that changes still apply, with host reuse
// on and off.
class EdsHostReuseTest : public EdsTest, public testing::WithParamInterface<bool> {};

INSTANTIATE_TEST_SUITE_P(ReuseUnchangedHosts, EdsHostReuseTest, testing::Bool());

TEST_P(EdsHostReuseTest, UnchangedEndpointKeepsHost) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.eds_reuse_unchanged_hosts", GetParam() ? "true" : "false"}});
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoints = cluster_load_assignment.add_endpoints();
  endpoints->mutable_locality()->set_zone("z1");
  auto* endpoint = endpoints->add_lb_endpoints();
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address("1.2.3.4");
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);
  endpoint->mutable_endpoint()->set_hostname("foo");
  endpoint->mutable_load_balancing_weight()->set_value(30);
  (*endpoint->mutable_metadata()->mutable_filter_metadata())["x"] =
      MessageUtil::keyValueStruct("k", "v");

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  const HostSharedPtr host = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];

  // Building a host resolves its transport socket, so the default match count shows whether
  // the unchanged push built a new host.
  const uint64_t matches =
      stats_.findCounterByString("cluster.name.default.total_match_count").value().get().value();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_EQ(
      matches + (GetParam() ? 0 : 1),
      stats_.findCounterByString("cluster.name.default.total_match_count").value().get().value());
  EXPECT_EQ(1UL,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());
  ASSERT_EQ(1, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(host, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);

  endpoint->mutable_load_balancing_weight()->set_value(31);
  endpoint->set_health_status(envoy::config::core::v3::DEGRADED);
  (*endpoint->mutable_metadata()->mutable_filter_metadata())["x"] =
      MessageUtil::keyValueStruct("k", "w");
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  const HostSharedPtr updated = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];
  EXPECT_EQ(31, updated->weight());
  EXPECT_EQ(Host::HealthStatus::DEGRADED, updated->edsHealthStatus());
  EXPECT_EQ("w",
            Config::Metadata::metadataValue(updated->metadata().get(), "x", "k").string_value());

  endpoint->mutable_endpoint()->set_hostname("bar");
  endpoints->mutable_locality()->set_zone("z2");
  endpoints->set_priority(1);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().empty());
  const HostSharedPtr moved = cluster_->prioritySet().hostSetsPerPriority()[1]->hosts()[0];
  EXPECT_EQ("bar", moved->hostname());
  EXPECT_EQ("z2", moved->locality().zone());
  EXPECT_EQ(1, moved->priority());
}

// Every endpoint field a host is built from must either be compared or force a new host.
TEST_F(EdsTest, EndpointMatchesHostComparesEveryField) {
  using LbEndpoint = envoy::config::endpoint::v3::LbEndpoint;
  using Locality = envoy::config::endpoint::v3::LocalityLbEndpoints;

  // Each host is built from its own endpoint: first the ones a host can be reused for, then the
  // ones that always get a new host.
  struct HostCase {
    std::function<void(LbEndpoint&)> setup;
    bool reusable;
  };
  const std::vector<HostCase> host_cases = {
      {[](LbEndpoint&) {}, true},
      {[](LbEndpoint& e) {
         (*e.mutable_metadata()->mutable_filter_metadata())["x"] =
             MessageUtil::keyValueStruct("k", "v");
       },
       true},
      {[](LbEndpoint& e) {
         e.mutable_endpoint()->set_observability_name("obs0");
         e.set_health_status(envoy::config::core::v3::DEGRADED);
         e.mutable_load_balancing_weight()->set_value(40);
       },
       true},
      {[](LbEndpoint& e) {
         e.mutable_endpoint()->mutable_health_check_config()->set_port_value(81);
       },
       false},
      {[](LbEndpoint& e) {
         e.mutable_endpoint()->mutable_health_check_config()->set_hostname("hc");
       },
       false},
      {[](LbEndpoint& e) {
         e.mutable_endpoint()->mutable_health_check_config()->set_disable_active_health_check(true);
       },
       false},
      {[](LbEndpoint& e) {
         auto* address = e.mutable_endpoint()
                             ->add_additional_addresses()
                             ->mutable_address()
                             ->mutable_socket_address();
         address->set_address("10.0.0.1");
         address->set_port_value(80);
       },
       false},
  };

  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoints = cluster_load_assignment.add_endpoints();
  endpoints->mutable_locality()->set_zone("z1");
  for (size_t i = 0; i < host_cases.size(); ++i) {
    auto* endpoint = endpoints->add_lb_endpoints();
    auto* address = endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address();
    address->set_address(absl::StrCat("1.2.3.", i + 1));
    address->set_port_value(80);
    endpoint->mutable_endpoint()->set_hostname("foo");
    endpoint->mutable_load_balancing_weight()->set_value(30);
    host_cases[i].setup(*endpoint);
  }
  // A second locality with a non-default priority.
  auto* other_endpoints = cluster_load_assignment.add_endpoints();
  other_endpoints->set_priority(1);
  other_endpoints->mutable_locality()->set_region("r1");
  other_endpoints->mutable_locality()->set_zone("z2");
  other_endpoints->mutable_locality()->set_sub_zone("s1");
  auto* other_endpoint = other_endpoints->add_lb_endpoints();
  other_endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address(
      "1.2.4.1");
  other_endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(
      80);

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  const auto host_map = cluster_->prioritySet().crossPriorityHostMap();
  const auto metadata_pool = cluster_->constMetadataSharedPool();

  const std::vector<std::function<void(LbEndpoint&)>> endpoint_changes = {
      [](LbEndpoint& e) { e.mutable_endpoint()->set_hostname("bar"); },
      [](LbEndpoint& e) { e.mutable_endpoint()->set_observability_name("changed"); },
      [](LbEndpoint& e) { e.mutable_load_balancing_weight()->set_value(77); },
      [](LbEndpoint& e) { e.set_health_status(envoy::config::core::v3::UNHEALTHY); },
      [](LbEndpoint& e) {
        (*e.mutable_metadata()->mutable_filter_metadata())["x"] =
            MessageUtil::keyValueStruct("k", "changed");
      },
  };
  const std::vector<std::function<void(Locality&)>> locality_changes = {
      [](Locality& l) { l.set_priority(7); },
      [](Locality& l) { l.mutable_locality()->set_region("changed"); },
      [](Locality& l) { l.mutable_locality()->set_zone("changed"); },
      [](Locality& l) { l.mutable_locality()->set_sub_zone("changed"); },
  };
  const auto check_case = [&](const LbEndpoint& lb_endpoint, const Locality& locality,
                              bool reusable) {
    const std::string address = lb_endpoint.endpoint().address().socket_address().address();
    const HostSharedPtr host = host_map->findHost(absl::StrCat(address, ":80"));
    ASSERT_NE(nullptr, host);
    EXPECT_EQ(reusable, EdsClusterImpl::endpointMatchesHost(lb_endpoint, locality, *host->address(),
                                                            *host, metadata_pool))
        << lb_endpoint.DebugString();
    if (!reusable) {
      // Only the host side can reject an endpoint with neither health check config nor
      // additional addresses.
      LbEndpoint plain = lb_endpoint;
      plain.mutable_endpoint()->clear_health_check_config();
      plain.mutable_endpoint()->clear_additional_addresses();
      EXPECT_FALSE(EdsClusterImpl::endpointMatchesHost(plain, locality, *host->address(), *host,
                                                       metadata_pool))
          << lb_endpoint.DebugString();
      return;
    }
    for (const auto& change : endpoint_changes) {
      LbEndpoint changed = lb_endpoint;
      change(changed);
      EXPECT_FALSE(EdsClusterImpl::endpointMatchesHost(changed, locality, *host->address(), *host,
                                                       metadata_pool))
          << changed.DebugString();
    }
    for (const auto& change : locality_changes) {
      Locality changed = locality;
      change(changed);
      EXPECT_FALSE(EdsClusterImpl::endpointMatchesHost(lb_endpoint, changed, *host->address(),
                                                       *host, metadata_pool))
          << changed.DebugString();
    }
    // Removing metadata, or adding it to an endpoint that has none, must not match either.
    LbEndpoint toggled_metadata = lb_endpoint;
    if (lb_endpoint.has_metadata()) {
      toggled_metadata.clear_metadata();
    } else {
      (*toggled_metadata.mutable_metadata()->mutable_filter_metadata())["x"] =
          MessageUtil::keyValueStruct("k", "v");
    }
    EXPECT_FALSE(EdsClusterImpl::endpointMatchesHost(toggled_metadata, locality, *host->address(),
                                                     *host, metadata_pool));
    // Same address string, different network namespace.
    const Network::Address::Ipv4Instance other_namespace(address, 80, nullptr,
                                                         std::string("/var/run/netns/other"));
    EXPECT_FALSE(EdsClusterImpl::endpointMatchesHost(lb_endpoint, locality, other_namespace, *host,
                                                     metadata_pool));
  };

  for (size_t i = 0; i < host_cases.size(); ++i) {
    check_case(endpoints->lb_endpoints(i), *endpoints, host_cases[i].reusable);
  }
  check_case(other_endpoints->lb_endpoints(0), *other_endpoints, true);
}

// A new field in these messages may need a check in endpointMatchesHost() or a rule in
// updateDynamicHostList(). Update both, then the count here.
TEST(EdsEndpointFieldsTest, EndpointMatchesHostCoversEveryField) {
  EXPECT_EQ(5, envoy::config::endpoint::v3::Endpoint::descriptor()->field_count());
  EXPECT_EQ(4,
            envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::descriptor()->field_count());
  EXPECT_EQ(5, envoy::config::endpoint::v3::LbEndpoint::descriptor()->field_count());
  EXPECT_EQ(8, envoy::config::endpoint::v3::LocalityLbEndpoints::descriptor()->field_count());
}

// An address repeated in one push registers one host for it, whether or not the host is reused.
TEST_P(EdsHostReuseTest, RepeatedAddressRegistersOneHost) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.eds_reuse_unchanged_hosts", GetParam() ? "true" : "false"}});
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoints = cluster_load_assignment.add_endpoints();
  const auto add_endpoint = [endpoints](const std::string& address) {
    auto* socket_address = endpoints->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
    socket_address->set_address(address);
    socket_address->set_port_value(80);
  };
  add_endpoint("1.2.3.4");

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  add_endpoint("1.2.3.4");
  add_endpoint("1.2.3.5");
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_EQ(2, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

// A namespace added to an existing endpoint is rejected as at creation, whether or not the host
// could otherwise be reused.
TEST_P(EdsHostReuseTest, NamespaceAddedToExistingEndpointIsRejected) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.eds_reuse_unchanged_hosts", GetParam() ? "true" : "false"}});
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* socket_address = cluster_load_assignment.add_endpoints()
                             ->add_lb_endpoints()
                             ->mutable_endpoint()
                             ->mutable_address()
                             ->mutable_socket_address();
  socket_address->set_address("1.2.3.4");
  socket_address->set_port_value(80);

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  const HostSharedPtr host = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];

  socket_address->set_network_namespace_filepath("/var/run/netns/blue");
  const auto decoded_resources =
      TestUtility::decodeResources({cluster_load_assignment}, "cluster_name");
  EXPECT_THROW_WITH_MESSAGE(
      EXPECT_TRUE(eds_callbacks_->onConfigUpdate(decoded_resources.refvec_, "").ok()),
      EnvoyException,
      "Invalid host configuration: hosts cannot specify network namespaces with their address");
  ASSERT_EQ(1, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(host, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
}

// Verify that host weight changes cause a full rebuild.
TEST_F(EdsTest, DualStackEndpoint) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");

  // Add dual stack endpoint
  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* endpoint = endpoints->add_lb_endpoints();
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address("::1");
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);
  auto* socket_address = endpoint->mutable_endpoint()
                             ->mutable_additional_addresses()
                             ->Add()
                             ->mutable_address()
                             ->mutable_socket_address();
  socket_address->set_address("1.2.3.5");
  socket_address->set_port_value(80);

  endpoint->mutable_load_balancing_weight()->set_value(30);

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
  EXPECT_EQ(0UL,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());
  EXPECT_EQ(30UL, stats_.findGaugeByString("cluster.name.max_host_weight").value().get().value());
  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 1);
  EXPECT_EQ(hosts[0]->weight(), 30);

  testing::StrictMock<Event::MockDispatcher> dispatcher;
  Network::TransportSocketOptionsConstSharedPtr transport_socket_options;
  Network::ConnectionSocket::OptionsSharedPtr options;

  auto connection = new testing::StrictMock<Network::MockClientConnection>();
  EXPECT_CALL(*connection, setBufferLimits(1048576));
  EXPECT_CALL(*connection, addConnectionCallbacks(_));
  EXPECT_CALL(*connection, connectionInfoSetter());
  // The underlying connection should be created with the first address in the list.
  EXPECT_CALL(dispatcher, createClientConnection_(hosts[0]->address(), _, _, _))
      .WillOnce(Return(connection));
  EXPECT_CALL(dispatcher, createTimer_(_));
  EXPECT_CALL(*connection, streamInfo());

  Envoy::Upstream::Host::CreateConnectionData connection_data =
      hosts[0]->createConnection(dispatcher, options, transport_socket_options);
  // The created connection will be wrapped in a HappyEyeballsConnectionImpl.
  EXPECT_NE(connection, connection_data.connection_.get());
}

// Verify that non-IP additional addresses are rejected.
TEST_F(EdsTest, RejectNonIpAdditionalAddresses) {
  TestScopedRuntime scoped_runtime;
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");

  // Add dual stack endpoint
  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* endpoint = endpoints->add_lb_endpoints();
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address("::1");
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);
  endpoint->mutable_endpoint()
      ->mutable_additional_addresses()
      ->Add()
      ->mutable_address()
      ->mutable_envoy_internal_address()
      ->set_server_listener_name("internal_address");

  endpoint->mutable_load_balancing_weight()->set_value(30);

  initialize();
  const auto decoded_resources =
      TestUtility::decodeResources({cluster_load_assignment}, "cluster_name");
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.happy_eyeballs_sort_non_ip_addresses", "false"}});
  try {
    (void)eds_callbacks_->onConfigUpdate(decoded_resources.refvec_, "");
    FAIL() << "Invalid address was not rejected";
  } catch (const EnvoyException& e) {
    EXPECT_STREQ("additional_addresses must be IP addresses.", e.what());
  }
}

TEST_F(EdsTest, AllowNonIpAdditionalAddresses) {
  TestScopedRuntime scoped_runtime;
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");

  // Add dual stack endpoint
  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* endpoint = endpoints->add_lb_endpoints();
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address("::1");
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);
  endpoint->mutable_endpoint()
      ->mutable_additional_addresses()
      ->Add()
      ->mutable_address()
      ->mutable_envoy_internal_address()
      ->set_server_listener_name("internal_address");

  endpoint->mutable_load_balancing_weight()->set_value(30);

  initialize();
  const auto decoded_resources =
      TestUtility::decodeResources({cluster_load_assignment}, "cluster_name");
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.happy_eyeballs_sort_non_ip_addresses", "true"}});
  (void)eds_callbacks_->onConfigUpdate(decoded_resources.refvec_, "");

  const auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts[0]->addressListOrNull()->size(), 2);
  EXPECT_EQ((*hosts[0]->addressListOrNull())[0]->asString(), "[::1]:80");
  EXPECT_EQ((*hosts[0]->addressListOrNull())[1]->asString(), "envoy://internal_address/");
}

// Verify that failure to initialize the base class results in an error not a crash.
// Note that this test is depending on the current implementation of how EDS inherits from
// `BaseDynamicClusterImpl` and how `BaseDynamicClusterImpl` does error handling to have a
// failure occur in the base class constructor.
// This is a regression https://github.com/envoyproxy/envoy/pull/39083.
TEST_F(EdsTest, RejectBaseClassConstructorFailure) {
  // Configure an invalid transport socket.
  eds_cluster_ = parseClusterFromV3Yaml(R"EOF(
      name: name
      connect_timeout: 0.25s
      type: EDS
      lb_policy: ROUND_ROBIN
      eds_cluster_config:
        service_name: fare
        eds_config:
          api_config_source:
            api_type: REST
            cluster_names:
            - eds
            refresh_delay: 1s
      transport_socket:
        name: envoy.transport_sockets.tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.UpstreamTlsContext
          common_tls_context:
            tls_certificates:
            # Multiple certs are not allowed in a client context.
            - certificate_chain: { filename: "invalid-path" }
              private_key: { filename: "invalid-path" }
            - certificate_chain: { filename: "invalid-path2" }
              private_key: { filename: "invalid-path2" }
 )EOF");
  Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                             false);
  auto cluster_or_status = EdsClusterImpl::create(eds_cluster_, factory_context);

  // The most important passing criteria is that the above didn't crash.

  EXPECT_THAT(cluster_or_status, Not(IsOk()));
}

// Validate that onConfigUpdate() updates the endpoint metadata.
TEST_F(EdsTest, EndpointMetadata) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* endpoint = endpoints->add_lb_endpoints();
  auto* canary = endpoints->add_lb_endpoints();

  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address("1.2.3.4");
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);
  Config::Metadata::mutableMetadataValue(*endpoint->mutable_metadata(),
                                         Config::MetadataFilters::get().ENVOY_LB, "string_key")
      .set_string_value("string_value");
  Config::Metadata::mutableMetadataValue(*endpoint->mutable_metadata(), "custom_namespace",
                                         "num_key")
      .set_number_value(1.1);

  canary->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address("2.3.4.5");
  canary->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);
  Config::Metadata::mutableMetadataValue(*canary->mutable_metadata(),
                                         Config::MetadataFilters::get().ENVOY_LB,
                                         Config::MetadataEnvoyLbKeys::get().CANARY)
      .set_bool_value(true);
  Config::Metadata::mutableMetadataValue(*canary->mutable_metadata(),
                                         Config::MetadataFilters::get().ENVOY_LB, "version")
      .set_string_value("v1");

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
  EXPECT_EQ(0UL,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());

  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 2);
  EXPECT_EQ(hosts[0]->metadata()->filter_metadata_size(), 2);
  EXPECT_EQ(Config::Metadata::metadataValue(hosts[0]->metadata().get(),
                                            Config::MetadataFilters::get().ENVOY_LB, "string_key")
                .string_value(),
            std::string("string_value"));
  EXPECT_EQ(
      Config::Metadata::metadataValue(hosts[0]->metadata().get(), "custom_namespace", "num_key")
          .number_value(),
      1.1);
  EXPECT_FALSE(Config::Metadata::metadataValue(hosts[0]->metadata().get(),
                                               Config::MetadataFilters::get().ENVOY_LB,
                                               Config::MetadataEnvoyLbKeys::get().CANARY)
                   .bool_value());
  EXPECT_FALSE(hosts[0]->canary());

  EXPECT_EQ(hosts[1]->metadata()->filter_metadata_size(), 1);
  EXPECT_TRUE(Config::Metadata::metadataValue(hosts[1]->metadata().get(),
                                              Config::MetadataFilters::get().ENVOY_LB,
                                              Config::MetadataEnvoyLbKeys::get().CANARY)
                  .bool_value());
  EXPECT_TRUE(hosts[1]->canary());
  EXPECT_EQ(Config::Metadata::metadataValue(hosts[1]->metadata().get(),
                                            Config::MetadataFilters::get().ENVOY_LB, "version")
                .string_value(),
            "v1");

  // We don't rebuild with the exact same config.
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_EQ(1UL,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());

  // New resources with Metadata updated.
  Config::Metadata::mutableMetadataValue(*canary->mutable_metadata(),
                                         Config::MetadataFilters::get().ENVOY_LB, "version")
      .set_string_value("v3");
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  auto& nhosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(nhosts.size(), 2);
  EXPECT_EQ(Config::Metadata::metadataValue(nhosts[1]->metadata().get(),
                                            Config::MetadataFilters::get().ENVOY_LB, "version")
                .string_value(),
            "v3");
}

// Validate that onConfigUpdate() keeps the endpoint metadata when only the serialization of its Any
// payload changes.
TEST_F(EdsTest, EndpointMetadataWithReserializedAnyIsKept) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoint = cluster_load_assignment.add_endpoints()->add_lb_endpoints();
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address("1.2.3.4");
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);
  // The same struct with its two fields serialized in two orders.
  Protobuf::Any& any =
      (*endpoint->mutable_metadata()->mutable_typed_filter_metadata())["custom_namespace"];
  any.set_type_url("type.googleapis.com/google.protobuf.Struct");
  any.set_value(Base64::decode("CgsKA2NkZRIEGgJpagoLCgJhYhIFGgNmZ2g="));

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_EQ(0UL,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());
  const MetadataConstSharedPtr metadata =
      cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->metadata();

  any.set_value(Base64::decode("CgsKAmFiEgUaA2ZnaAoLCgNjZGUSBBoCaWo="));
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_EQ(1UL,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());
  EXPECT_EQ(metadata, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->metadata());
}

// Test verifies that updating metadata updates
// data members dependent on metadata values.
// Specifically, it transport socket matcher has changed,
// the transport socket factory should also be updated.
TEST_F(EdsTest, EndpointMetadataWithTransportSocket) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  resetClusterWithTransportSockets();

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  // Add single endpoint to the cluster.
  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* endpoint = endpoints->add_lb_endpoints();

  auto* socket_address = endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address();
  socket_address->set_address("1.2.3.4");
  socket_address->set_port_value(80);

  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(hosts.size(), 1);
  auto* upstream_host = hosts[0].get();

  // Verify that default transport socket is raw (does not implement secure transport).
  EXPECT_FALSE(upstream_host->transportSocketFactory().implementsSecureTransport());

  // Create metadata with transport socket match pointing to secure mode.
  auto metadata = new envoy::config::core::v3::Metadata();
  MetadataConstSharedPtr metadata_sharedptr(metadata);
  Config::Metadata::mutableMetadataValue(
      *metadata, Config::MetadataFilters::get().ENVOY_TRANSPORT_SOCKET_MATCH, "secure")
      .set_string_value("enabled");

  // Update metadata.
  upstream_host->metadata(metadata_sharedptr);

  // Transport socket factory should point to tls, which implements secure transport.
  EXPECT_TRUE(upstream_host->transportSocketFactory().implementsSecureTransport());
}

// Validate that onConfigUpdate() updates endpoint health status.
TEST_F(EdsTest, EndpointHealthStatus) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoints = cluster_load_assignment.add_endpoints();

  // First check that EDS is correctly mapping
  // HealthStatus values to the expected coarseHealth() status.
  const std::vector<std::pair<envoy::config::core::v3::HealthStatus, Host::Health>>
      health_status_expected = {
          {envoy::config::core::v3::UNKNOWN, Host::Health::Healthy},
          {envoy::config::core::v3::HEALTHY, Host::Health::Healthy},
          {envoy::config::core::v3::UNHEALTHY, Host::Health::Unhealthy},
          {envoy::config::core::v3::DRAINING, Host::Health::Unhealthy},
          {envoy::config::core::v3::TIMEOUT, Host::Health::Unhealthy},
          {envoy::config::core::v3::DEGRADED, Host::Health::Degraded},
      };

  int port = 80;
  for (auto hs : health_status_expected) {
    auto* endpoint = endpoints->add_lb_endpoints();
    auto* socket_address =
        endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port++);
    endpoint->set_health_status(hs.first);
  }

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), health_status_expected.size());

    for (uint32_t i = 0; i < hosts.size(); ++i) {
      EXPECT_EQ(health_status_expected[i].second, hosts[i]->coarseHealth());
      EXPECT_EQ(health_status_expected[i].first, hosts[i]->edsHealthStatus());
    }
  }

  // Perform an update in which we don't change the host set, but flip some host
  // to unhealthy, check we have the expected change in status.
  endpoints->mutable_lb_endpoints(0)->set_health_status(envoy::config::core::v3::UNHEALTHY);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), health_status_expected.size());
    EXPECT_EQ(Host::Health::Unhealthy, hosts[0]->coarseHealth());
    EXPECT_EQ(envoy::config::core::v3::UNHEALTHY, hosts[0]->edsHealthStatus());

    for (uint32_t i = 1; i < hosts.size(); ++i) {
      EXPECT_EQ(health_status_expected[i].second, hosts[i]->coarseHealth());
      EXPECT_EQ(health_status_expected[i].first, hosts[i]->edsHealthStatus());
    }
  }

  // Perform an update in which we don't change the host set, but flip some host
  // to healthy, check we have the expected change in status.
  endpoints->mutable_lb_endpoints(health_status_expected.size() - 1)
      ->set_health_status(envoy::config::core::v3::HEALTHY);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), health_status_expected.size());
    EXPECT_EQ(Host::Health::Healthy, hosts[hosts.size() - 1]->coarseHealth());
    EXPECT_EQ(envoy::config::core::v3::HEALTHY, hosts[hosts.size() - 1]->edsHealthStatus());

    for (uint32_t i = 1; i < hosts.size() - 1; ++i) {
      EXPECT_EQ(health_status_expected[i].second, hosts[i]->coarseHealth());
      EXPECT_EQ(health_status_expected[i].first, hosts[i]->edsHealthStatus());
    }
  }

  // Mark host 0 unhealthy from active health checking as well, we should have
  // the same situation as above.
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    hosts[0]->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  }
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(Host::Health::Unhealthy, hosts[0]->coarseHealth());
  }

  // Now mark host 0 healthy via EDS, it should still be unhealthy due to the
  // active health check failure.
  endpoints->mutable_lb_endpoints(0)->set_health_status(envoy::config::core::v3::HEALTHY);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(Host::Health::Unhealthy, hosts[0]->coarseHealth());
  }

  // Finally, mark host 0 healthy again via active health check. It should be
  // immediately healthy again.
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    EXPECT_EQ(Host::Health::Healthy, hosts[0]->coarseHealth());
  }

  const auto rebuild_container =
      stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value();
  // Now mark host 0 degraded via EDS, it should be degraded.
  endpoints->mutable_lb_endpoints(0)->set_health_status(envoy::config::core::v3::DEGRADED);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(Host::Health::Degraded, hosts[0]->coarseHealth());
  }

  // We should rebuild the cluster since we went from healthy -> degraded.
  EXPECT_EQ(rebuild_container,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());

  // Now mark the host as having been degraded through active hc.
  cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->healthFlagSet(
      Host::HealthFlag::DEGRADED_ACTIVE_HC);

  // Now mark host 0 healthy via EDS, it should still be degraded.
  endpoints->mutable_lb_endpoints(0)->set_health_status(envoy::config::core::v3::HEALTHY);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(Host::Health::Degraded, hosts[0]->coarseHealth());
  }

  // Since the host health didn't change, expect no rebuild.
  EXPECT_EQ(rebuild_container + 1,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());
}

// Validate that onConfigUpdate() updates the hostname.
TEST_F(EdsTest, Hostname) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  auto* endpoint = cluster_load_assignment.add_endpoints()->add_lb_endpoints()->mutable_endpoint();
  auto* socket_address = endpoint->mutable_address()->mutable_socket_address();
  socket_address->set_address("1.2.3.4");
  socket_address->set_port_value(1234);
  endpoint->set_hostname("foo");
  cluster_load_assignment.set_cluster_name("fare");
  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 1);
  EXPECT_EQ(hosts[0]->hostname(), "foo");
}

TEST_F(EdsTest, UseHostnameForHealthChecks) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  auto* endpoint = cluster_load_assignment.add_endpoints()->add_lb_endpoints()->mutable_endpoint();
  auto* socket_address = endpoint->mutable_address()->mutable_socket_address();
  socket_address->set_address("1.2.3.4");
  socket_address->set_port_value(1234);
  endpoint->mutable_health_check_config()->set_hostname("foo");
  cluster_load_assignment.set_cluster_name("fare");
  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 1);
  EXPECT_EQ(hosts[0]->hostnameForHealthChecks(), "foo");
}

// Validate that a subsequent onConfigUpdate() that only changes the hostname for an endpoint with
// an unchanged address recreates the host so the new hostname takes effect. The hostname is
// immutable on a host, so it cannot be updated in place.
TEST_F(EdsTest, HostnameUpdate) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  auto* endpoint = cluster_load_assignment.add_endpoints()->add_lb_endpoints()->mutable_endpoint();
  auto* socket_address = endpoint->mutable_address()->mutable_socket_address();
  socket_address->set_address("1.2.3.4");
  socket_address->set_port_value(1234);
  endpoint->set_hostname("foo");
  cluster_load_assignment.set_cluster_name("fare");
  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  const HostConstSharedPtr original_host =
      cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];
  EXPECT_EQ(original_host->hostname(), "foo");

  endpoint->set_hostname("bar");
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 1);
  EXPECT_EQ(hosts[0]->hostname(), "bar");
  // The host must have been recreated, not updated in place.
  EXPECT_NE(original_host.get(), hosts[0].get());
}

// Validate that a change to the health check hostname override is applied on a subsequent
// onConfigUpdate() by recreating the host. The cluster has an active health checker, so the health
// check hostname is meaningful and a change to it must take effect.
TEST_F(EdsTest, HealthCheckConfigHostnameUpdate) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  auto* endpoint = cluster_load_assignment.add_endpoints()->add_lb_endpoints()->mutable_endpoint();
  auto* socket_address = endpoint->mutable_address()->mutable_socket_address();
  socket_address->set_address("1.2.3.4");
  socket_address->set_port_value(1234);
  endpoint->mutable_health_check_config()->set_hostname("foo");
  cluster_load_assignment.set_cluster_name("fare");
  initialize();

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  const HostConstSharedPtr original_host =
      cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];
  EXPECT_EQ(original_host->hostnameForHealthChecks(), "foo");

  endpoint->mutable_health_check_config()->set_hostname("bar");
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 1);
  EXPECT_EQ(hosts[0]->hostnameForHealthChecks(), "bar");
  EXPECT_NE(original_host.get(), hosts[0].get());
}

// Validate that re-pushing an identical assignment (unchanged hostname) reuses the existing host in
// place, i.e. the hostname comparison does not over-trigger host recreation.
TEST_F(EdsTest, HostnameUnchangedReusesHost) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  auto* endpoint = cluster_load_assignment.add_endpoints()->add_lb_endpoints()->mutable_endpoint();
  auto* socket_address = endpoint->mutable_address()->mutable_socket_address();
  socket_address->set_address("1.2.3.4");
  socket_address->set_port_value(1234);
  endpoint->set_hostname("foo");
  cluster_load_assignment.set_cluster_name("fare");
  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  const HostConstSharedPtr original_host =
      cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];

  // Re-push the same assignment; the host should be reused, not recreated.
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 1);
  EXPECT_EQ(original_host.get(), hosts[0].get());
}

// Validate that when the cluster has no active health checker, a change to the health check
// hostname override does NOT recreate the host.
TEST_F(EdsTest, HealthCheckConfigHostnameUpdateWithoutHealthCheckerReusesHost) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  auto* endpoint = cluster_load_assignment.add_endpoints()->add_lb_endpoints()->mutable_endpoint();
  auto* socket_address = endpoint->mutable_address()->mutable_socket_address();
  socket_address->set_address("1.2.3.4");
  socket_address->set_port_value(1234);
  endpoint->mutable_health_check_config()->set_hostname("foo");
  cluster_load_assignment.set_cluster_name("fare");
  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  const HostConstSharedPtr original_host =
      cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];
  EXPECT_EQ(original_host->hostnameForHealthChecks(), "foo");

  endpoint->mutable_health_check_config()->set_hostname("bar");
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 1);
  // No health checker is configured, so the host should be reused, not recreated.
  EXPECT_EQ(original_host.get(), hosts[0].get());
}

TEST_F(EdsTest, UseAddressForHealthChecks) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  auto* endpoint = cluster_load_assignment.add_endpoints()->add_lb_endpoints()->mutable_endpoint();
  auto* socket_address = endpoint->mutable_address()->mutable_socket_address();
  socket_address->set_address("1.2.3.4");
  socket_address->set_port_value(1234);
  auto* health_check_config_address =
      endpoint->mutable_health_check_config()->mutable_address()->mutable_socket_address();
  health_check_config_address->set_address("4.3.2.1");
  health_check_config_address->set_port_value(4321);
  cluster_load_assignment.set_cluster_name("fare");
  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 1);
  EXPECT_EQ(hosts[0]->healthCheckAddress()->asString(), "4.3.2.1:4321");
}

TEST_F(EdsTest, MalformedIPForHealthChecks) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  auto* endpoint = cluster_load_assignment.add_endpoints()->add_lb_endpoints()->mutable_endpoint();
  auto* socket_address = endpoint->mutable_address()->mutable_socket_address();
  socket_address->set_address("1.2.3.4");
  socket_address->set_port_value(1234);
  auto* health_check_config_address =
      endpoint->mutable_health_check_config()->mutable_address()->mutable_socket_address();
  health_check_config_address->set_address("foo.bar.com");
  health_check_config_address->set_port_value(4321);
  cluster_load_assignment.set_cluster_name("fare");
  initialize();
  const auto decoded_resources =
      TestUtility::decodeResources({cluster_load_assignment}, "cluster_name");
  EXPECT_THROW_WITH_MESSAGE(
      EXPECT_OK(eds_callbacks_->onConfigUpdate(decoded_resources.refvec_, "")), EnvoyException,
      "malformed IP address: foo.bar.com");
}

// Verify that a host is removed if it is removed from discovery, stabilized, and then later
// fails active HC.
TEST_F(EdsTest, EndpointRemovalAfterHcFail) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto add_endpoint = [&cluster_load_assignment](int port) {
    auto* endpoints = cluster_load_assignment.add_endpoints();

    auto* socket_address = endpoints->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port);
  };

  add_endpoint(80);
  add_endpoint(81);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);

    // Remove the pending HC flag. This is normally done by the health checker.
    hosts[0]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
    hosts[1]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);

    // Mark the hosts as healthy
    hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[1]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
  }

  // Remove endpoints and add back the port 80 one. Both hosts should be present due to
  // being stabilized, but one of them should be marked pending removal.
  cluster_load_assignment.clear_endpoints();
  add_endpoint(80);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
    EXPECT_TRUE(hosts[1]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }

  // Add both hosts back, make sure pending removal is gone.
  cluster_load_assignment.clear_endpoints();
  add_endpoint(80);
  add_endpoint(81);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
    EXPECT_FALSE(hosts[1]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }

  // Remove endpoints and add back the port 80 one. Both hosts should be present due to
  // being stabilized, but one of them should be marked pending removal.
  cluster_load_assignment.clear_endpoints();
  add_endpoint(80);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  HostSharedPtr not_removed_host;
  HostSharedPtr removed_host;
  {
    EXPECT_EQ(2,
              cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get()[0].size());
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
    EXPECT_TRUE(hosts[1]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));

    // Mark the host is failing active HC and then run callbacks.
    not_removed_host = hosts[0];
    removed_host = hosts[1];
    hosts[1]->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
    health_checker->runCallbacks(hosts[1], HealthTransition::Changed, HealthState::Unhealthy);
  }

  {
    EXPECT_EQ(1,
              cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get()[0].size());
    EXPECT_EQ(1, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  }

  // Add back 81. Verify that we have a new host. This will show that the all_hosts_ was updated
  // correctly.
  cluster_load_assignment.clear_endpoints();
  add_endpoint(80);
  add_endpoint(81);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);
    EXPECT_EQ(not_removed_host, hosts[0]);
    EXPECT_EQ(removed_host->address()->asString(), hosts[1]->address()->asString());
    EXPECT_NE(removed_host, hosts[1]);
  }
}

// Verify that a host is removed when it is still passing active HC, but has been previously
// told by the EDS server to fail health check.
TEST_F(EdsTest, EndpointRemovalEdsFailButActiveHcSuccess) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoints = cluster_load_assignment.add_endpoints();

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto add_endpoint = [endpoints](int port) {
    auto* socket_address = endpoints->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port);
  };

  add_endpoint(80);
  add_endpoint(81);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);

    // Remove the pending HC flag. This is normally done by the health checker.
    hosts[0]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
    hosts[1]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);

    // Mark the hosts as healthy
    hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[1]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
  }

  // Mark the first endpoint as unhealthy from EDS.
  endpoints->mutable_lb_endpoints(0)->set_health_status(envoy::config::core::v3::UNHEALTHY);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);

    EXPECT_EQ(hosts[0]->coarseHealth(), Host::Health::Unhealthy);
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_EDS_HEALTH));
    EXPECT_EQ(hosts[1]->coarseHealth(), Host::Health::Healthy);
  }

  // Now remove the first host. Even though it is still passing active HC, since EDS has
  // previously explicitly failed it, we won't stabilize it anymore.
  endpoints->mutable_lb_endpoints()->erase(endpoints->mutable_lb_endpoints()->begin());
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
  }
}

// Verify the add and removal of hosts with disable active hc flag during eds update.
TEST_F(EdsTest, DisableActiveHCEndpoints) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  resetCluster();
  initialize();

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto add_endpoint = [&cluster_load_assignment](int port, bool disable_hc, bool healthy) {
    auto* lb_endpoint = cluster_load_assignment.add_endpoints()->add_lb_endpoints();
    auto* endpoint = lb_endpoint->mutable_endpoint();
    auto* socket_address = endpoint->mutable_address()->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port);
    endpoint->mutable_health_check_config()->set_disable_active_health_check(disable_hc);
    if (disable_hc) {
      if (healthy) {
        lb_endpoint->set_health_status(envoy::config::core::v3::HEALTHY);
      } else {
        lb_endpoint->set_health_status(envoy::config::core::v3::TIMEOUT);
      }
    }
  };

  // First endpoint with disabled active HC.
  add_endpoint(80, true, false);
  // Second endpoint with enabled active HC.
  add_endpoint(81, false, false);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);

    // The endpoint with disabled active health check should not be set FAILED_ACTIVE_HC
    // and PENDING_ACTIVE_HC at beginning.
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_EDS_HEALTH));
    EXPECT_TRUE(hosts[1]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));

    EXPECT_EQ(Host::Health::Unhealthy, hosts[0]->coarseHealth());
    EXPECT_EQ(Host::Health::Unhealthy, hosts[1]->coarseHealth());

    // Remove the pending HC & mark the second host as healthy.
    // This is normally done by the health checker.
    hosts[1]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
    hosts[1]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);

    // After the active health check status is changed, run the callbacks to reload hosts.
    health_checker->runCallbacks(hosts[1], HealthTransition::Changed, HealthState::Healthy);

    auto& hosts_reload = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts_reload.size(), 2);
    EXPECT_EQ(Host::Health::Healthy, hosts_reload[1]->coarseHealth());
    EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  }

  // Now mark the port 80 endpoint as healthy through EDS, no change for the other one.
  cluster_load_assignment.clear_endpoints();
  add_endpoint(80, true, true);
  add_endpoint(81, false, false);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  HostSharedPtr removed_host;
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_EDS_HEALTH));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));

    removed_host = hosts[1];
    EXPECT_FALSE(hosts[1]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
    EXPECT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  }

  // Disable active health check for both endpoints.
  cluster_load_assignment.clear_endpoints();
  add_endpoint(80, true, true);
  add_endpoint(81, true, true);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    // Both hosts should be present, and both should not be PENDING_DYNAMIC_REMOVAL.
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_EDS_HEALTH));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));

    // Verify that we have a new host. The host is removed even it is active
    // healthy when the active hc flag is changed.
    EXPECT_EQ(removed_host->address()->asString(), hosts[1]->address()->asString());
    EXPECT_NE(removed_host, hosts[1]);
    EXPECT_FALSE(hosts[1]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
    EXPECT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  }

  // Enable the active health check for the port 80 endpoint.
  cluster_load_assignment.clear_endpoints();
  add_endpoint(80, false, true);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  }
}

// Validate that onConfigUpdate() removes endpoints that are marked as healthy
// when configured to drain on host removal.
TEST_F(EdsTest, EndpointRemovalClusterDrainOnHostRemoval) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  resetClusterDrainOnHostRemoval();

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto add_endpoint = [&cluster_load_assignment](int port) {
    auto* endpoints = cluster_load_assignment.add_endpoints();

    auto* socket_address = endpoints->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port);
  };

  add_endpoint(80);
  add_endpoint(81);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);

    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_TRUE(hosts[1]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));

    // Remove the pending HC flag. This is normally done by the health checker.
    hosts[0]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
    hosts[1]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);

    // Mark the hosts as healthy
    hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[1]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
  }

  // Remove endpoints and add back the port 80 one
  cluster_load_assignment.clear_endpoints();
  add_endpoint(80);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
  }
}

// Verifies that if an endpoint is moved to a new priority, the active hc status is preserved.
TEST_F(EdsTest, EndpointMovedToNewPriorityWithDrain) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  resetClusterDrainOnHostRemoval();

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto add_endpoint = [&cluster_load_assignment](int port, int priority) {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    endpoints->set_priority(priority);

    auto* socket_address = endpoints->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port);
  };

  add_endpoint(80, 0);
  add_endpoint(81, 0);

  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);

    // Mark the hosts as healthy
    for (auto& host : hosts) {
      EXPECT_TRUE(host->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
      host->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
      host->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
    }
  }

  // Moves the endpoints between priorities
  cluster_load_assignment.clear_endpoints();
  add_endpoint(81, 0);
  add_endpoint(80, 1);

  // Verify that no hosts gets added or removed to/from the PrioritySet.
  auto member_update_cb =
      cluster_->prioritySet().addMemberUpdateCb([&](const auto& added, const auto& removed) {
        EXPECT_TRUE(added.empty());
        EXPECT_TRUE(removed.empty());
        return absl::OkStatus();
      });

  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    // assert that it didn't move
    EXPECT_EQ(hosts[0]->address()->asString(), "1.2.3.4:81");

    // The endpoint was healthy in the original priority, so moving it
    // around should preserve that.
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[1]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    // assert that it moved
    EXPECT_EQ(hosts[0]->address()->asString(), "1.2.3.4:80");

    // The endpoint was healthy in the original priority, so moving it
    // around should preserve that.
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }

  // Moves all the endpoints to priority 1.
  cluster_load_assignment.clear_endpoints();
  add_endpoint(80, 1);
  add_endpoint(81, 1);

  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    // Priority 0 should now be empty.
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 0);
  }

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[1]->hosts();
    EXPECT_EQ(hosts.size(), 2);

    // The endpoints were healthy, so moving them around should preserve that.
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
    EXPECT_FALSE(hosts[1]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[1]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }
}

// Verifies that if an endpoint is moved between priorities, the health check value
// of the host is preserved
TEST_F(EdsTest, EndpointMovedWithDrain) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  resetClusterDrainOnHostRemoval();

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto add_endpoint = [&cluster_load_assignment](int port, int priority) {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    endpoints->set_priority(priority);

    auto* socket_address = endpoints->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port);
  };

  add_endpoint(80, 0);
  add_endpoint(81, 1);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_EQ(0, hosts[0]->priority());
    // Mark the host as healthy and remove the pending active hc flag.
    hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[0]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
  }

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[1]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_EQ(1, hosts[0]->priority());
    // Mark the host as healthy and remove the pending active hc flag.
    hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[0]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
  }

  // Moves the endpoints between priorities
  cluster_load_assignment.clear_endpoints();
  add_endpoint(81, 0);
  add_endpoint(80, 1);
  // Verify that no hosts gets added or removed to/from the PrioritySet.
  auto member_update_cb =
      cluster_->prioritySet().addMemberUpdateCb([&](const auto& added, const auto& removed) {
        EXPECT_TRUE(added.empty());
        EXPECT_TRUE(removed.empty());
        return absl::OkStatus();
      });
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    // assert that it moved
    EXPECT_EQ(hosts[0]->address()->asString(), "1.2.3.4:81");
    EXPECT_EQ(0, hosts[0]->priority());

    // The endpoint was healthy in the original priority, so moving it
    // around should preserve that.
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[1]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    // assert that it moved
    EXPECT_EQ(hosts[0]->address()->asString(), "1.2.3.4:80");
    EXPECT_EQ(1, hosts[0]->priority());

    // The endpoint was healthy in the original priority, so moving it
    // around should preserve that.
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }
}

// Verifies that if an endpoint is moved to a new priority, the active hc status is preserved.
TEST_F(EdsTest, EndpointMovedToNewPriority) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  resetCluster();

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto add_endpoint = [&cluster_load_assignment](int port, int priority) {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    endpoints->set_priority(priority);

    auto* socket_address = endpoints->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port);
  };

  add_endpoint(80, 0);
  add_endpoint(81, 0);

  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);

    // Mark the hosts as healthy
    for (auto& host : hosts) {
      EXPECT_TRUE(host->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
      host->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
      host->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
    }
  }

  // Moves the endpoints between priorities
  cluster_load_assignment.clear_endpoints();
  add_endpoint(81, 0);
  add_endpoint(80, 1);

  // Verify that no hosts gets added or removed to/from the PrioritySet.
  auto member_update_cb =
      cluster_->prioritySet().addMemberUpdateCb([&](const auto& added, const auto& removed) {
        EXPECT_TRUE(added.empty());
        EXPECT_TRUE(removed.empty());
        return absl::OkStatus();
      });

  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    // assert that it didn't move
    EXPECT_EQ(hosts[0]->address()->asString(), "1.2.3.4:81");

    // The endpoint was healthy in the original priority, so moving it
    // around should preserve that.
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[1]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    // assert that it moved
    EXPECT_EQ(hosts[0]->address()->asString(), "1.2.3.4:80");

    // The endpoint was healthy in the original priority, so moving it
    // around should preserve that.
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }

  // Moves all the endpoints to priority 1.
  cluster_load_assignment.clear_endpoints();
  add_endpoint(80, 1);
  add_endpoint(81, 1);

  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    // Priority 0 should now be empty.
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 0);
  }

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[1]->hosts();
    EXPECT_EQ(hosts.size(), 2);

    // The endpoints were healthy, so moving them around should preserve that.
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
    EXPECT_FALSE(hosts[1]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[1]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }
}

// Verifies that if a endpoint is moved to a new priority multiple times, the health
// check value is preserved.
TEST_F(EdsTest, EndpointMovedToNewPriorityRepeated) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  resetCluster();

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto add_endpoint = [&cluster_load_assignment](int port, int priority) {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    endpoints->set_priority(priority);

    auto* socket_address = endpoints->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port);
  };

  add_endpoint(80, 0);
  add_endpoint(81, 0);

  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);

    // Mark the hosts as healthy
    for (auto& host : hosts) {
      EXPECT_TRUE(host->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
      host->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
      host->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
    }
  }

  std::vector<uint32_t> priority_levels = {1, 2, 3, 2, 1};
  for (uint32_t priority : priority_levels) {
    cluster_load_assignment.clear_endpoints();
    add_endpoint(80, priority);
    add_endpoint(81, priority);

    doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

    {
      for (uint32_t i = 0; i < cluster_->prioritySet().hostSetsPerPriority().size(); i++) {
        auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[i]->hosts();
        if (i == priority) {
          // Priorities equal to this one should have the endpoints with port 80 and 81
          EXPECT_EQ(hosts.size(), 2);
        } else {
          // Priorities not equal to this one should now be empty.
          EXPECT_EQ(hosts.size(), 0);
        }
      }
    }

    {
      auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[priority]->hosts();

      // The endpoints were healthy, so moving them around should preserve that.
      EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
      EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
      EXPECT_FALSE(hosts[1]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
      EXPECT_FALSE(hosts[1]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
    }
  }
}

// Verifies that if an endpoint is moved between priorities, the health check value
// of the host is preserved
TEST_F(EdsTest, EndpointMoved) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  resetCluster();

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto add_endpoint = [&cluster_load_assignment](int port, int priority) {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    endpoints->set_priority(priority);

    auto* socket_address = endpoints->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port);
  };

  add_endpoint(80, 0);
  add_endpoint(81, 1);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_EQ(0, hosts[0]->priority());
    // Mark the host as healthy and remove the pending active hc flag.
    hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[0]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
  }

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[1]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_EQ(1, hosts[0]->priority());
    // Mark the host as healthy and remove the pending active hc flag.
    hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[0]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
  }

  // Moves the endpoints between priorities
  cluster_load_assignment.clear_endpoints();
  add_endpoint(81, 0);
  add_endpoint(80, 1);
  // Verify that no hosts gets added or removed to/from the PrioritySet.
  auto member_update_cb =
      cluster_->prioritySet().addMemberUpdateCb([&](const auto& added, const auto& removed) {
        EXPECT_TRUE(added.empty());
        EXPECT_TRUE(removed.empty());
        return absl::OkStatus();
      });
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    // assert that it moved
    EXPECT_EQ(hosts[0]->address()->asString(), "1.2.3.4:81");
    EXPECT_EQ(0, hosts[0]->priority());

    // The endpoint was healthy in the original priority, so moving it
    // around should preserve that.
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[1]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    // assert that it moved
    EXPECT_EQ(hosts[0]->address()->asString(), "1.2.3.4:80");
    EXPECT_EQ(1, hosts[0]->priority());

    // The endpoint was healthy in the original priority, so moving it
    // around should preserve that.
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  }
}

// Verifies that if an endpoint is moved to a new priority and has its health check address altered
// then nothing bad happens
TEST_F(EdsTest, EndpointMovedToNewPriorityWithHealthAddressChange) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  resetCluster();

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto add_endpoint = [&cluster_load_assignment](int port, int priority, int health_port) {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    endpoints->set_priority(priority);
    auto* endpoint = endpoints->add_lb_endpoints()->mutable_endpoint();

    auto* socket_address = endpoint->mutable_address()->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port);

    endpoint->mutable_health_check_config()->set_port_value(health_port);
  };

  add_endpoint(80, 0, 80);
  add_endpoint(81, 1, 81);

  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[0]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
  }

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[1]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[0]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
  }

  cluster_load_assignment.clear_endpoints();
  add_endpoint(80, 0, 80);
  add_endpoint(81, 0, 82);

  // Changing a health check endpoint at the same time as priority is an add and immediate remove
  auto member_update_cb =
      cluster_->prioritySet().addMemberUpdateCb([&](const auto& added, const auto& removed) {
        EXPECT_EQ(added.size(), 1);
        EXPECT_EQ(removed.size(), 1);
        return absl::OkStatus();
      });

  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);

    EXPECT_EQ(hosts[1]->address()->asString(), "1.2.3.4:81");
    EXPECT_TRUE(hosts[1]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    hosts[1]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[1]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
  }

  cluster_load_assignment.clear_endpoints();
  add_endpoint(80, 0, 80);
  add_endpoint(81, 1, 83);

  // Changing a health check endpoint at the same time as priority is an add and immediate remove
  auto member_update_cb2 =
      cluster_->prioritySet().addMemberUpdateCb([&](const auto& added, const auto& removed) {
        EXPECT_EQ(added.size(), 1);
        EXPECT_EQ(removed.size(), 1);
        return absl::OkStatus();
      });

  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
  }

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[1]->hosts();
    EXPECT_EQ(hosts.size(), 1);

    EXPECT_EQ(hosts[0]->address()->asString(), "1.2.3.4:81");
    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
  }
}

// Verifies that if an endpoint's locality is updated, the active hc flags are preserved,
// unless the health checker is updated.
TEST_F(EdsTest, ActiveHealthCheckFlagsEndpointMovedToNewLocality) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  resetCluster();

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* endpoint = endpoints->add_lb_endpoints()->mutable_endpoint();
  auto* socket_address = endpoint->mutable_address()->mutable_socket_address();
  socket_address->set_address("1.2.3.4");
  socket_address->set_port_value(80);

  // Start with an endpoint in locality zone1, it should be marked FAILED_ACTIVE_HC.
  endpoints->mutable_locality()->set_zone("zone1");
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->locality().zone(), "zone1");

    // When active-HC is used, the state is initialized to FAILED_ACTIVE_HC.
    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
  }

  // Verify that the host is added (to a new locality) and removed (from its
  // current locality) as part of an update.
  auto member_update_cb =
      cluster_->prioritySet().addMemberUpdateCb([&](const auto& added, const auto& removed) {
        EXPECT_EQ(1, added.size());
        EXPECT_EQ(1, removed.size());
        return absl::OkStatus();
      });

  // Validate that moving an healthy endpoint to another locality keeps
  // it as healthy.
  {
    // Set the endpoint in healthy status, and update its zone.
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    // Mark the host as healthy.
    hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
  }
  endpoints->mutable_locality()->set_zone("zone2");
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts[0]->locality().zone(), "zone2");

    // The endpoint was healthy in the previous locality, so moving it
    // to another locality should preserve that.
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
  }

  // Validate that moving an unhealthy endpoint to another locality keeps
  // it as unhealthy.
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    hosts[0]->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  }
  endpoints->mutable_locality()->set_zone("zone3");
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->locality().zone(), "zone3");

    // The endpoint was in failed status in the previous priority, so moving it
    // to another locality should preserve that.
    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
  }

  // Validate that moving a degraded endpoint to another locality keeps
  // it as degraded.
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[0]->healthFlagSet(Host::HealthFlag::DEGRADED_ACTIVE_HC);
  }
  endpoints->mutable_locality()->set_zone("zone4");
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->locality().zone(), "zone4");

    // The endpoint was in degraded status in the original locality, so moving it
    // to another locality should preserve that.
    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::DEGRADED_ACTIVE_HC));
  }

  // Validate that moving a endpoint marked as timeout active health check to
  // another locality keeps that flag.
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    // The code requires that ACTIVE_HC_TIMEOUT is set only if FAILED_ACTIVE_HC
    // is also set.
    hosts[0]->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[0]->healthFlagSet(Host::HealthFlag::ACTIVE_HC_TIMEOUT);
  }
  endpoints->mutable_locality()->set_zone("zone5");
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->locality().zone(), "zone5");

    // The endpoint was in timeout status in the original locality, so moving it
    // to another locality keeps the flag..
    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::ACTIVE_HC_TIMEOUT));
    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
  }

  // Validate that moving a endpoint marked as pending active health check to
  // another locality keeps that flag.
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    // The code requires that PENDING_ACTIVE_HC is set only if FAILED_ACTIVE_HC
    // is also set.
    hosts[0]->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[0]->healthFlagSet(Host::HealthFlag::PENDING_ACTIVE_HC);
    hosts[0]->healthFlagClear(Host::HealthFlag::ACTIVE_HC_TIMEOUT);
  }
  endpoints->mutable_locality()->set_zone("zone6");
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->locality().zone(), "zone6");

    // The endpoint was in timeout status in the original priority, but its
    // health checker host changes, so now it is initialized to unhealthy.
    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::PENDING_ACTIVE_HC));
    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
  }

  // Validate that updating the locality and the health checker of a healthy
  // endpoint, marks it as failing active HC.
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    hosts[0]->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    hosts[0]->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
  }
  endpoints->mutable_locality()->set_zone("zone7");
  endpoint->mutable_health_check_config()->set_port_value(90);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->locality().zone(), "zone7");

    // The endpoint was in healthy status in the original priority, but its
    // health checker host changes, so now it is initialized to unhealthy.
    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
  }
}

// Validates that we correctly update the host list when a new overprovisioning factor is set.
TEST_F(EdsTest, EndpointAddedWithNewOverprovisioningFactor) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  cluster_load_assignment.mutable_policy()->mutable_overprovisioning_factor()->set_value(1000);

  {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    auto* locality = endpoints->mutable_locality();
    locality->set_region("oceania");
    locality->set_zone("hello");
    locality->set_sub_zone("world");
    endpoints->mutable_load_balancing_weight()->set_value(42);

    auto* endpoint_address = endpoints->add_lb_endpoints()
                                 ->mutable_endpoint()
                                 ->mutable_address()
                                 ->mutable_socket_address();
    endpoint_address->set_address("1.2.3.4");
    endpoint_address->set_port_value(80);
  }

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);

  EXPECT_EQ(1, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ("1.2.3.4:80",
            cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->address()->asString());
}

// Validate that onConfigUpdate() updates the endpoint locality.
TEST_F(EdsTest, EndpointLocality) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* locality = endpoints->mutable_locality();
  locality->set_region("oceania");
  locality->set_zone("hello");
  locality->set_sub_zone("world");

  {
    auto* endpoint_address = endpoints->add_lb_endpoints()
                                 ->mutable_endpoint()
                                 ->mutable_address()
                                 ->mutable_socket_address();
    endpoint_address->set_address("1.2.3.4");
    endpoint_address->set_port_value(80);
  }
  {
    auto* endpoint_address = endpoints->add_lb_endpoints()
                                 ->mutable_endpoint()
                                 ->mutable_address()
                                 ->mutable_socket_address();
    endpoint_address->set_address("2.3.4.5");
    endpoint_address->set_port_value(80);
  }

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);

  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 2);
  for (int i = 0; i < 2; ++i) {
    EXPECT_EQ(0, hosts[i]->priority());
    const auto& locality = hosts[i]->locality();
    EXPECT_EQ("oceania", locality.region());
    EXPECT_EQ("hello", locality.zone());
    EXPECT_EQ("world", locality.sub_zone());
  }
}

TEST_F(EdsTest, EndpointCombineDuplicateLocalities) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");

  auto* endpoints1 = cluster_load_assignment.add_endpoints();
  auto* locality1 = endpoints1->mutable_locality();
  locality1->set_region("oceania");
  locality1->set_zone("hello");
  locality1->set_sub_zone("world");

  auto* endpoints2 = cluster_load_assignment.add_endpoints();
  auto* locality2 = endpoints2->mutable_locality();
  locality2->set_region("oceania");
  locality2->set_zone("hello");
  locality2->set_sub_zone("world");

  {
    auto* endpoint_address = endpoints1->add_lb_endpoints()
                                 ->mutable_endpoint()
                                 ->mutable_address()
                                 ->mutable_socket_address();
    endpoint_address->set_address("1.2.3.4");
    endpoint_address->set_port_value(80);
  }
  {
    auto* endpoint_address = endpoints2->add_lb_endpoints()
                                 ->mutable_endpoint()
                                 ->mutable_address()
                                 ->mutable_socket_address();
    endpoint_address->set_address("2.3.4.5");
    endpoint_address->set_port_value(80);
  }

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);

  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 2);
  for (int i = 0; i < 2; ++i) {
    EXPECT_EQ(0, hosts[i]->priority());
    const auto& locality = hosts[i]->locality();
    EXPECT_EQ("oceania", locality.region());
    EXPECT_EQ("hello", locality.zone());
    EXPECT_EQ("world", locality.sub_zone());
  }
}

class EdsDuplicateHostTest : public EdsTest, public testing::WithParamInterface<bool> {
protected:
  void SetUp() override {
    scoped_runtime_.mergeValues(
        {{"envoy.reloadable_features.eds_distinct_hosts_per_transport_socket",
          GetParam() ? "true" : "false"}});
  }

  // Adds an endpoint at <address>:80 in its own locality. If secure is set, the endpoint selects
  // the "secure-mode" transport socket match of resetClusterWithTransportSockets().
  void addEndpoint(envoy::config::endpoint::v3::ClusterLoadAssignment& cluster_load_assignment,
                   const std::string& region, const std::string& address, bool secure,
                   bool pipe = false) {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    endpoints->mutable_locality()->set_region(region);
    auto* lb_endpoint = endpoints->add_lb_endpoints();
    if (pipe) {
      lb_endpoint->mutable_endpoint()->mutable_address()->mutable_pipe()->set_path(address);
    } else {
      auto* socket_address =
          lb_endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address();
      socket_address->set_address(address);
      socket_address->set_port_value(80);
    }
    if (secure) {
      Config::Metadata::mutableMetadataValue(*lb_endpoint->mutable_metadata(),
                                             "envoy.transport_socket_match", "secure")
          .set_string_value("enabled");
    }
  }

  uint64_t duplicateHostCount() {
    return stats_.findCounterByString("cluster.name.update_duplicate_host").value().get().value();
  }

  TestScopedRuntime scoped_runtime_;
};

INSTANTIATE_TEST_SUITE_P(DistinctHostsPerTransportSocket, EdsDuplicateHostTest, testing::Bool());

// Validate that endpoints sharing an address with an earlier endpoint are dropped when the cluster
// has no transport socket matches, and that each dropped endpoint is counted.
TEST_P(EdsDuplicateHostTest, EndpointDuplicateAddressDropped) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");

  const auto add_endpoint = [&cluster_load_assignment](const std::string& region,
                                                       const std::string& address,
                                                       const std::string& match_name) {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    endpoints->mutable_locality()->set_region(region);
    auto* lb_endpoint = endpoints->add_lb_endpoints();
    auto* socket_address =
        lb_endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address();
    socket_address->set_address(address);
    socket_address->set_port_value(80);
    Config::Metadata::mutableMetadataValue(*lb_endpoint->mutable_metadata(),
                                           "envoy.transport_socket_match", "name")
        .set_string_value(match_name);
  };
  add_endpoint("backend-0", "1.2.3.4", "tls-0");
  add_endpoint("backend-1", "1.2.3.4", "tls-1");
  add_endpoint("backend-2", "2.3.4.5", "tls-2");

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
  EXPECT_EQ(1UL, duplicateHostCount());

  const auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(2UL, hosts.size());
  EXPECT_EQ("1.2.3.4:80", hosts[0]->address()->asString());
  EXPECT_EQ("backend-0", hosts[0]->locality().region());
  EXPECT_EQ("tls-0", Config::Metadata::metadataValue(hosts[0]->metadata().get(),
                                                     "envoy.transport_socket_match", "name")
                         .string_value());
  EXPECT_EQ("2.3.4.5:80", hosts[1]->address()->asString());

  // Each update that contains a duplicate is counted again.
  cluster_load_assignment.mutable_endpoints(2)->mutable_lb_endpoints(0)->set_health_status(
      envoy::config::core::v3::DRAINING);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_EQ(2UL, duplicateHostCount());
}

// Validate that endpoints sharing an address but selecting different transport sockets are kept as
// separate hosts when envoy.reloadable_features.eds_distinct_hosts_per_transport_socket is
// enabled. The first one is keyed by its address and the others by their address and transport
// socket factory identity. Endpoints that select the same transport socket as an earlier one are
// still dropped.
TEST_P(EdsDuplicateHostTest, EndpointsWithDifferentTransportSocketsKept) {
  const bool distinct = GetParam();
  resetClusterWithTransportSockets();
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  addEndpoint(cluster_load_assignment, "backend-0", "1.2.3.4", true);
  addEndpoint(cluster_load_assignment, "backend-1", "1.2.3.4", false);
  addEndpoint(cluster_load_assignment, "backend-2", "1.2.3.4", true);

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);

  const auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  const auto host_map = cluster_->prioritySet().crossPriorityHostMap();
  if (!distinct) {
    // Without the runtime feature both later endpoints are dropped.
    ASSERT_EQ(1UL, hosts.size());
    EXPECT_EQ(2UL, duplicateHostCount());
    EXPECT_EQ(1UL, host_map->size());
    return;
  }

  ASSERT_EQ(2UL, hosts.size());
  EXPECT_EQ(1UL, duplicateHostCount());
  const HostSharedPtr secure_host = hosts[0];
  const HostSharedPtr default_host = hosts[1];
  EXPECT_EQ("1.2.3.4:80", secure_host->address()->asString());
  EXPECT_EQ("backend-0", secure_host->locality().region());
  EXPECT_EQ("", secure_host->hostMapKeyOverride());
  EXPECT_EQ("1.2.3.4:80", default_host->address()->asString());
  EXPECT_EQ("backend-1", default_host->locality().region());
  EXPECT_FALSE(default_host->hostMapKeyOverride().empty());
  EXPECT_NE(&secure_host->transportSocketFactory(), &default_host->transportSocketFactory());
  EXPECT_EQ(2UL, host_map->size());
  EXPECT_EQ(secure_host, host_map->findHost("1.2.3.4:80"));
  EXPECT_EQ(default_host, host_map->findHost(default_host->hostMapKeyOverride()));

  // An unchanged update keeps both hosts.
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_EQ(2UL, duplicateHostCount());
  {
    const auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    ASSERT_EQ(2UL, hosts.size());
    EXPECT_EQ(secure_host, hosts[0]);
    EXPECT_EQ(default_host, hosts[1]);
  }

  // Remove the secure endpoints, as when rotating to new transport socket settings. The remaining
  // endpoint is now the first one at its address, so it is keyed by its address. The host that
  // had that key selects another transport socket, so it is not updated in place: that would keep
  // its pooled connections, which use the secure transport socket. It is replaced by a new host,
  // and both old hosts are removed, which drains their connection pools.
  envoy::config::endpoint::v3::ClusterLoadAssignment rotated;
  rotated.set_cluster_name("fare");
  addEndpoint(rotated, "backend-0", "1.2.3.4", false);
  HostVector removed_hosts;
  auto member_update_cb =
      cluster_->prioritySet().addMemberUpdateCb([&](const auto&, const HostVector& removed) {
        removed_hosts.insert(removed_hosts.end(), removed.begin(), removed.end());
        return absl::OkStatus();
      });
  doOnConfigUpdateVerifyNoThrow(rotated);
  EXPECT_EQ(2UL, duplicateHostCount());
  EXPECT_THAT(removed_hosts, testing::UnorderedElementsAre(secure_host, default_host));
  {
    const auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    ASSERT_EQ(1UL, hosts.size());
    EXPECT_NE(secure_host, hosts[0]);
    EXPECT_NE(default_host, hosts[0]);
    EXPECT_EQ("", hosts[0]->hostMapKeyOverride());
    EXPECT_EQ(&default_host->transportSocketFactory(), &hosts[0]->transportSocketFactory());
    const auto host_map = cluster_->prioritySet().crossPriorityHostMap();
    EXPECT_EQ(1UL, host_map->size());
    EXPECT_EQ(hosts[0], host_map->findHost("1.2.3.4:80"));
  }
}

// Validate that a host whose endpoint metadata changes to select another transport socket is
// replaced rather than updated in place, so that its pooled connections are drained. Without
// envoy.reloadable_features.eds_distinct_hosts_per_transport_socket the host is updated in place.
TEST_P(EdsDuplicateHostTest, TransportSocketChangeReplacesHost) {
  resetClusterWithTransportSockets();
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  addEndpoint(cluster_load_assignment, "backend-0", "1.2.3.4", true);
  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  const HostSharedPtr secure_host = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];

  envoy::config::endpoint::v3::ClusterLoadAssignment rotated;
  rotated.set_cluster_name("fare");
  addEndpoint(rotated, "backend-0", "1.2.3.4", false);
  doOnConfigUpdateVerifyNoThrow(rotated);
  const auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(1UL, hosts.size());
  EXPECT_EQ(GetParam(), secure_host != hosts[0]);
  EXPECT_EQ(&cluster_->info()->transportSocketMatcher().resolve(nullptr, nullptr).factory_,
            &hosts[0]->transportSocketFactory());
}

TEST_P(EdsDuplicateHostTest, LocalityMetadataTransportSocketChange) {
  resetClusterWithTransportSockets(false, true);
  initialize();
  envoy::config::endpoint::v3::ClusterLoadAssignment assignment;
  assignment.set_cluster_name("fare");
  addEndpoint(assignment, "backend-0", "1.2.3.4", false);
  addEndpoint(assignment, "backend-1", "1.2.3.4", true);
  doOnConfigUpdateVerifyNoThrow(assignment);
  const auto old_hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();

  // Locality metadata changes must replace the first host even though endpointMatchesHost
  // ignores locality metadata.
  Config::Metadata::mutableMetadataValue(*assignment.mutable_endpoints(0)->mutable_metadata(),
                                         "envoy.transport_socket_match", "secure")
      .set_string_value("enabled");
  assignment.mutable_endpoints(1)->mutable_lb_endpoints(0)->clear_metadata();
  doOnConfigUpdateVerifyNoThrow(assignment);
  const auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(GetParam() ? 2UL : 1UL, hosts.size());
  if (GetParam()) {
    EXPECT_NE(old_hosts[0], hosts[0]);
    EXPECT_EQ(&old_hosts[1]->transportSocketFactory(), &hosts[0]->transportSocketFactory());
    EXPECT_EQ(&old_hosts[0]->transportSocketFactory(), &hosts[1]->transportSocketFactory());
    const auto replacements = hosts;
    doOnConfigUpdateVerifyNoThrow(assignment);
    EXPECT_EQ(replacements, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts());
  } else {
    EXPECT_EQ(old_hosts[0], hosts[0]);
  }
}

TEST_P(EdsDuplicateHostTest, DisableGuardRemovesHealthySyntheticHosts) {
  if (!GetParam()) {
    return;
  }
  resetClusterWithTransportSockets();
  initialize();
  ASSERT_FALSE(cluster_->info()->drainConnectionsOnHostRemoval());
  auto health_checker = std::make_shared<testing::StrictMock<MockHealthChecker>>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);
  envoy::config::endpoint::v3::ClusterLoadAssignment assignment;
  assignment.set_cluster_name("fare");
  addEndpoint(assignment, "backend-0", "1.2.3.4", true);
  addEndpoint(assignment, "backend-1", "1.2.3.4", false);
  addEndpoint(assignment, "backend-2", "1.2.3.5", false);
  doOnConfigUpdateVerifyNoThrow(assignment);
  const auto old_hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(3UL, old_hosts.size());
  for (const auto& host : old_hosts) {
    host->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
    host->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
  }
  HostVector removed_hosts;
  auto cb = cluster_->prioritySet().addMemberUpdateCb([&](const auto&, const HostVector& removed) {
    removed_hosts.insert(removed_hosts.end(), removed.begin(), removed.end());
    return absl::OkStatus();
  });
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.eds_distinct_hosts_per_transport_socket", "false"}});
  assignment.mutable_endpoints()->RemoveLast();
  doOnConfigUpdateVerifyNoThrow(assignment);
  EXPECT_THAT(removed_hosts, testing::ElementsAre(old_hosts[1]));
  EXPECT_FALSE(old_hosts[1]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  EXPECT_TRUE(old_hosts[2]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
  for (int i = 0; i < 2; ++i) {
    EXPECT_THAT(cluster_->prioritySet().hostSetsPerPriority()[0]->hosts(),
                testing::UnorderedElementsAre(old_hosts[0], old_hosts[2]));
    EXPECT_EQ(2UL, cluster_->prioritySet().crossPriorityHostMap()->size());
    doOnConfigUpdateVerifyNoThrow(assignment);
  }
}

// Healthy hosts must not retain obsolete transport sockets while waiting for health check failure.
TEST_P(EdsDuplicateHostTest, TransportSocketChangeRemovesHealthyHost) {
  resetClusterWithTransportSockets();
  initialize();
  ASSERT_FALSE(cluster_->info()->drainConnectionsOnHostRemoval());
  auto health_checker = std::make_shared<testing::StrictMock<MockHealthChecker>>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  envoy::config::endpoint::v3::ClusterLoadAssignment assignment;
  assignment.set_cluster_name("fare");
  addEndpoint(assignment, "backend-0", "1.2.3.4", true);
  doOnConfigUpdateVerifyNoThrow(assignment);
  auto previous_host = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];
  previous_host->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
  previous_host->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);

  HostVector removed_hosts;
  auto member_update_cb =
      cluster_->prioritySet().addMemberUpdateCb([&](const auto&, const HostVector& removed) {
        removed_hosts.insert(removed_hosts.end(), removed.begin(), removed.end());
        return absl::OkStatus();
      });
  for (bool secure : {false, true, false}) {
    removed_hosts.clear();
    assignment.clear_endpoints();
    addEndpoint(assignment, "backend-0", "1.2.3.4", secure);
    doOnConfigUpdateVerifyNoThrow(assignment);
    const auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    ASSERT_EQ(1UL, hosts.size());
    EXPECT_EQ(GetParam(), previous_host != hosts[0]);
    if (GetParam()) {
      EXPECT_THAT(removed_hosts, testing::ElementsAre(previous_host));
    } else {
      EXPECT_TRUE(removed_hosts.empty());
    }
    EXPECT_FALSE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(previous_host->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
    previous_host = hosts[0];

    // An identical update must reuse the replacement from the host lookup map.
    doOnConfigUpdateVerifyNoThrow(assignment);
    ASSERT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
    EXPECT_EQ(previous_host, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
  }
}

TEST_P(EdsDuplicateHostTest, HealthySharedAddressRotation) {
  if (!GetParam()) {
    return;
  }
  for (uint32_t priority : {0, 1}) {
    resetClusterWithTransportSockets();
    initialize();
    auto health_checker = std::make_shared<testing::StrictMock<MockHealthChecker>>();
    EXPECT_CALL(*health_checker, start());
    EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
    cluster_->setHealthChecker(health_checker);
    ASSERT_FALSE(cluster_->info()->drainConnectionsOnHostRemoval());

    envoy::config::endpoint::v3::ClusterLoadAssignment assignment;
    assignment.set_cluster_name("fare");
    addEndpoint(assignment, "backend-0", "1.2.3.4", true);
    addEndpoint(assignment, "backend-0", "1.2.3.4", false);
    // An unrelated removed healthy endpoint must still be retained.
    addEndpoint(assignment, "backend-0", "1.2.3.5", false);
    doOnConfigUpdateVerifyNoThrow(assignment);
    const auto old_hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    ASSERT_EQ(3UL, old_hosts.size());
    for (const auto& host : old_hosts) {
      host->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
      host->healthFlagClear(Host::HealthFlag::PENDING_ACTIVE_HC);
    }
    HostVector removed_hosts;
    auto cb =
        cluster_->prioritySet().addMemberUpdateCb([&](const auto&, const HostVector& removed) {
          removed_hosts.insert(removed_hosts.end(), removed.begin(), removed.end());
          return absl::OkStatus();
        });
    assignment.clear_endpoints();
    addEndpoint(assignment, "backend-0", "1.2.3.4", false);
    assignment.mutable_endpoints(0)->set_priority(priority);
    doOnConfigUpdateVerifyNoThrow(assignment);
    EXPECT_THAT(removed_hosts, testing::UnorderedElementsAre(old_hosts[0], old_hosts[1]));
    const auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[priority]->hosts();
    ASSERT_EQ(priority == 0 ? 2UL : 1UL, hosts.size());
    const auto replacement = hosts[0];
    EXPECT_EQ("", replacement->hostMapKeyOverride());
    EXPECT_FALSE(replacement->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_TRUE(old_hosts[2]->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL));
    doOnConfigUpdateVerifyNoThrow(assignment);
    EXPECT_EQ(replacement, cluster_->prioritySet().hostSetsPerPriority()[priority]->hosts()[0]);
    EXPECT_EQ(2UL, cluster_->prioritySet().crossPriorityHostMap()->size());
  }
}

// Validate the host map keys of endpoints that share an address: they are built from the
// transport socket match name, so they are the same on every Envoy instance, and a counter
// separates matches with repeated names.
TEST_P(EdsDuplicateHostTest, HostMapKeysUseMatchNames) {
  resetCluster(R"EOF(
      name: name
      connect_timeout: 0.25s
      type: EDS
      lb_policy: ROUND_ROBIN
      eds_cluster_config:
        service_name: fare
        eds_config:
          api_config_source:
            api_type: REST
            cluster_names:
            - eds
            refresh_delay: 1s
      transport_socket_matches:
      - match:
          mode: a
        name: same
        transport_socket:
          name: envoy.transport_sockets.raw_buffer
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.transport_sockets.raw_buffer.v3.RawBuffer
      - match:
          mode: b
        name: same
        transport_socket:
          name: envoy.transport_sockets.raw_buffer
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.transport_sockets.raw_buffer.v3.RawBuffer
      - match:
          mode: c
        name: same
        transport_socket:
          name: envoy.transport_sockets.raw_buffer
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.transport_sockets.raw_buffer.v3.RawBuffer
 )EOF",
               Cluster::InitializePhase::Secondary);
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  for (const char* mode : {"a", "b", "c"}) {
    addEndpoint(cluster_load_assignment, absl::StrCat("backend-", mode), "1.2.3.4", false);
    auto* lb_endpoint =
        cluster_load_assignment.mutable_endpoints(cluster_load_assignment.endpoints_size() - 1)
            ->mutable_lb_endpoints(0);
    Config::Metadata::mutableMetadataValue(*lb_endpoint->mutable_metadata(),
                                           "envoy.transport_socket_match", "mode")
        .set_string_value(mode);
  }
  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  const auto hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  if (!GetParam()) {
    ASSERT_EQ(1UL, hosts.size());
    return;
  }
  ASSERT_EQ(3UL, hosts.size());
  EXPECT_EQ("", hosts[0]->hostMapKeyOverride());
  EXPECT_EQ(std::string("\0004:same0/1.2.3.4:80", 19), hosts[1]->hostMapKeyOverride());
  EXPECT_EQ(std::string("\0004:same1/1.2.3.4:80", 19), hosts[2]->hostMapKeyOverride());
  EXPECT_NE(&hosts[1]->transportSocketFactory(), &hosts[2]->transportSocketFactory());

  // The keys are stable across updates.
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_EQ(hosts, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts());
}

// Internal addresses can contain NUL bytes, but no address starts with one, so they never collide
// with the host map keys of endpoints that share an address.
TEST_P(EdsDuplicateHostTest, InternalAddressesDoNotCollideWithHostMapKeys) {
  resetClusterWithTransportSockets();
  initialize();
  const std::string synthetic_key = std::string("\00012:default-mode0/envoy://listener/id", 37);
  const auto add_internal_endpoint = [](envoy::config::endpoint::v3::ClusterLoadAssignment& cla,
                                        const std::string& region, const std::string& endpoint_id,
                                        bool secure) {
    auto* endpoints = cla.add_endpoints();
    endpoints->mutable_locality()->set_region(region);
    auto* lb_endpoint = endpoints->add_lb_endpoints();
    auto* internal_address =
        lb_endpoint->mutable_endpoint()->mutable_address()->mutable_envoy_internal_address();
    internal_address->set_server_listener_name("listener");
    internal_address->set_endpoint_id(endpoint_id);
    if (secure) {
      Config::Metadata::mutableMetadataValue(*lb_endpoint->mutable_metadata(),
                                             "envoy.transport_socket_match", "secure")
          .set_string_value("enabled");
    }
  };
  for (const bool nul_first : {false, true}) {
    envoy::config::endpoint::v3::ClusterLoadAssignment assignment;
    assignment.set_cluster_name("fare");
    // An endpoint ID that contains the synthetic key of the second endpoint below after a NUL.
    const std::string nul_id = absl::StrCat("id", synthetic_key);
    if (nul_first) {
      add_internal_endpoint(assignment, "backend-0", nul_id, false);
    }
    add_internal_endpoint(assignment, "backend-1", "id", true);
    add_internal_endpoint(assignment, "backend-2", "id", false);
    if (!nul_first) {
      add_internal_endpoint(assignment, "backend-0", nul_id, false);
    }
    doOnConfigUpdateVerifyNoThrow(assignment);
    const auto hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    ASSERT_EQ(GetParam() ? 3UL : 2UL, hosts.size());
    EXPECT_EQ(hosts.size(), cluster_->prioritySet().crossPriorityHostMap()->size());
    if (GetParam()) {
      EXPECT_NE(nullptr, cluster_->prioritySet().crossPriorityHostMap()->findHost(synthetic_key));
    }
    doOnConfigUpdateVerifyNoThrow(assignment);
    EXPECT_EQ(hosts, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts());
  }
  EXPECT_EQ(GetParam() ? 0UL : 4UL, duplicateHostCount());
}

// Real pipe addresses cannot collide with synthetic host keys in either endpoint order or
// across successive updates.
TEST_P(EdsDuplicateHostTest, EndpointHostMapKeysDoNotCollide) {
  resetClusterWithTransportSockets();
  initialize();
  for (const bool pipe_first : {false, true}) {
    envoy::config::endpoint::v3::ClusterLoadAssignment assignment;
    assignment.set_cluster_name("fare");
    if (pipe_first) {
      addEndpoint(assignment, "backend-0", "/tmp/eds#default-mode", false, true);
    }
    addEndpoint(assignment, "backend-1", "/tmp/eds", true, true);
    addEndpoint(assignment, "backend-2", "/tmp/eds", false, true);
    if (!pipe_first) {
      addEndpoint(assignment, "backend-0", "/tmp/eds#default-mode", false, true);
    }
    doOnConfigUpdateVerifyNoThrow(assignment);
    const auto hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    ASSERT_EQ(GetParam() ? 3UL : 2UL, hosts.size());
    EXPECT_EQ(hosts.size(), cluster_->prioritySet().crossPriorityHostMap()->size());
    doOnConfigUpdateVerifyNoThrow(assignment);
    EXPECT_EQ(hosts, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts());
  }
  EXPECT_EQ(GetParam() ? 0UL : 4UL, duplicateHostCount());
}

TEST_P(EdsDuplicateHostTest, RepeatedMatchNamesKeepDistinctFactories) {
  resetClusterWithTransportSockets(true);
  envoy::config::endpoint::v3::ClusterLoadAssignment assignment;
  assignment.set_cluster_name("fare");
  addEndpoint(assignment, "backend-0", "1.2.3.4", true);
  addEndpoint(assignment, "backend-1", "1.2.3.4", false);
  addEndpoint(assignment, "backend-2", "1.2.3.4", false);
  initialize();
  doOnConfigUpdateVerifyNoThrow(assignment);
  const auto hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(GetParam() ? 2UL : 1UL, hosts.size());
  EXPECT_EQ(GetParam() ? 1UL : 2UL, duplicateHostCount());
  if (GetParam()) {
    EXPECT_NE(&hosts[0]->transportSocketFactory(), &hosts[1]->transportSocketFactory());
  }
  doOnConfigUpdateVerifyNoThrow(assignment);
  EXPECT_EQ(hosts, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts());
}

TEST_P(EdsDuplicateHostTest, MatchNamedDefaultDoesNotCollideWithFallback) {
  resetClusterWithTransportSockets(true, true);
  envoy::config::endpoint::v3::ClusterLoadAssignment assignment;
  assignment.set_cluster_name("fare");
  addEndpoint(assignment, "backend-0", "1.2.3.4", true);
  addEndpoint(assignment, "backend-1", "1.2.3.4", false);
  initialize();
  doOnConfigUpdateVerifyNoThrow(assignment);
  const auto hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(GetParam() ? 2UL : 1UL, hosts.size());
  EXPECT_EQ(GetParam() ? 0UL : 1UL, duplicateHostCount());
  if (GetParam()) {
    EXPECT_NE(&hosts[0]->transportSocketFactory(), &hosts[1]->transportSocketFactory());
  }
  doOnConfigUpdateVerifyNoThrow(assignment);
  EXPECT_EQ(hosts, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts());
}

// Validate that onConfigUpdate() updates the endpoint locality of an existing endpoint.
TEST_F(EdsTest, EndpointLocalityUpdated) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* locality = endpoints->mutable_locality();
  locality->set_region("oceania");
  locality->set_zone("hello");
  locality->set_sub_zone("world");

  {
    auto* endpoint_address = endpoints->add_lb_endpoints()
                                 ->mutable_endpoint()
                                 ->mutable_address()
                                 ->mutable_socket_address();
    endpoint_address->set_address("1.2.3.4");
    endpoint_address->set_port_value(80);
  }
  {
    auto* endpoint_address = endpoints->add_lb_endpoints()
                                 ->mutable_endpoint()
                                 ->mutable_address()
                                 ->mutable_socket_address();
    endpoint_address->set_address("2.3.4.5");
    endpoint_address->set_port_value(80);
  }

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);

  auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts.size(), 2);
  for (int i = 0; i < 2; ++i) {
    EXPECT_EQ(0, hosts[i]->priority());
    const auto& locality = hosts[i]->locality();
    EXPECT_EQ("oceania", locality.region());
    EXPECT_EQ("hello", locality.zone());
    EXPECT_EQ("world", locality.sub_zone());
  }

  // Update locality now
  locality->set_region("space");
  locality->set_zone("station");
  locality->set_sub_zone("mars");
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  auto& updatedHosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(updatedHosts.size(), 2);
  for (int i = 0; i < 2; ++i) {
    EXPECT_EQ(0, updatedHosts[i]->priority());
    const auto& locality = updatedHosts[i]->locality();
    EXPECT_EQ("space", locality.region());
    EXPECT_EQ("station", locality.zone());
    EXPECT_EQ("mars", locality.sub_zone());
  }
}

class EdsLocalityWeightsTest : public EdsTest {
public:
  void expectLocalityWeightsPresentForClusterConfig(const std::string& config) {
    envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
    cluster_load_assignment.set_cluster_name("fare");
    resetCluster(config, Cluster::InitializePhase::Secondary);

    {
      auto* endpoints = cluster_load_assignment.add_endpoints();
      auto* locality = endpoints->mutable_locality();
      locality->set_region("oceania");
      locality->set_zone("hello");
      locality->set_sub_zone("world");
      endpoints->mutable_load_balancing_weight()->set_value(42);

      auto* endpoint_address = endpoints->add_lb_endpoints()
                                   ->mutable_endpoint()
                                   ->mutable_address()
                                   ->mutable_socket_address();
      endpoint_address->set_address("1.2.3.4");
      endpoint_address->set_port_value(80);
    }

    {
      auto* endpoints = cluster_load_assignment.add_endpoints();
      auto* locality = endpoints->mutable_locality();
      locality->set_region("space");
      locality->set_zone("station");
      locality->set_sub_zone("international");

      auto* endpoint_address = endpoints->add_lb_endpoints()
                                   ->mutable_endpoint()
                                   ->mutable_address()
                                   ->mutable_socket_address();
      endpoint_address->set_address("1.2.3.5");
      endpoint_address->set_port_value(80);
    }

    {
      auto* endpoints = cluster_load_assignment.add_endpoints();
      auto* locality = endpoints->mutable_locality();
      locality->set_region("sugar");
      locality->set_zone("candy");
      locality->set_sub_zone("mountain");
      endpoints->mutable_load_balancing_weight()->set_value(37);

      auto* endpoint_address = endpoints->add_lb_endpoints()
                                   ->mutable_endpoint()
                                   ->mutable_address()
                                   ->mutable_socket_address();
      endpoint_address->set_address("1.2.3.6");
      endpoint_address->set_port_value(80);
    }

    initialize();
    doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
    EXPECT_TRUE(initialized_);

    const auto& locality_weights =
        *cluster_->prioritySet().hostSetsPerPriority()[0]->localityWeights();
    EXPECT_EQ(3, locality_weights.size());
    EXPECT_EQ(42, locality_weights[0]);
    EXPECT_EQ(0, locality_weights[1]);
    EXPECT_EQ(37, locality_weights[2]);
  }
};

// Validate that onConfigUpdate() propagates locality weights to the host set when locality
// weighted balancing is configured.
TEST_F(EdsLocalityWeightsTest, WeightsPresentWithLocalityWeightedConfig) {
  expectLocalityWeightsPresentForClusterConfig(R"EOF(
      name: name
      connect_timeout: 0.25s
      type: EDS
      lb_policy: ROUND_ROBIN
      common_lb_config:
        locality_weighted_lb_config: {}
      eds_cluster_config:
        service_name: fare
        eds_config:
          api_config_source:
            api_type: REST
            cluster_names:
            - eds
            refresh_delay: 1s
    )EOF");
}

// Validate that onConfigUpdate() propagates locality weights to the host set when the cluster uses
// load balancing policy extensions.
TEST_F(EdsLocalityWeightsTest, WeightsPresentWithLoadBalancingPolicyConfig) {
  // envoy.load_balancers.custom_lb is registered by linking in
  // //test/integration/load_balancers:custom_lb_policy.
  expectLocalityWeightsPresentForClusterConfig(R"EOF(
      name: name
      connect_timeout: 0.25s
      type: EDS
      lb_policy: LOAD_BALANCING_POLICY_CONFIG
      load_balancing_policy:
        policies:
        - typed_extension_config:
            name: envoy.load_balancers.custom_lb
            typed_config:
              "@type": type.googleapis.com/test.integration.custom_lb.CustomLbConfig
      eds_cluster_config:
        service_name: fare
        eds_config:
          api_config_source:
            api_type: REST
            cluster_names:
            - eds
            refresh_delay: 1s
    )EOF");
}

// Validate that onConfigUpdate() removes any locality not referenced in the
// config update in each priority.
TEST_F(EdsTest, RemoveUnreferencedLocalities) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  uint32_t port = 1000;
  auto add_hosts_to_locality = [&cluster_load_assignment,
                                &port](const std::string& region, const std::string& zone,
                                       const std::string& sub_zone, uint32_t n, uint32_t priority) {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    endpoints->set_priority(priority);
    auto* locality = endpoints->mutable_locality();
    locality->set_region(region);
    locality->set_zone(zone);
    locality->set_sub_zone(sub_zone);

    for (uint32_t i = 0; i < n; ++i) {
      auto* socket_address = endpoints->add_lb_endpoints()
                                 ->mutable_endpoint()
                                 ->mutable_address()
                                 ->mutable_socket_address();
      socket_address->set_address("1.2.3.4");
      socket_address->set_port_value(port++);
    }
  };

  // Add two localities to each of priority 0 and 1
  add_hosts_to_locality("oceania", "koala", "ingsoc", 2, 0);
  add_hosts_to_locality("", "us-east-1a", "", 1, 0);

  add_hosts_to_locality("oceania", "bear", "best", 4, 1);
  add_hosts_to_locality("", "us-west-1a", "", 2, 1);

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);

  {
    auto& hosts_per_locality =
        cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get();
    EXPECT_EQ(2, hosts_per_locality.size());
  }

  {
    auto& hosts_per_locality =
        cluster_->prioritySet().hostSetsPerPriority()[1]->hostsPerLocality().get();
    EXPECT_EQ(2, hosts_per_locality.size());
  }

  // Reset the ClusterLoadAssignment to only contain one of the locality per priority.
  // This should leave us with only one locality.
  cluster_load_assignment.clear_endpoints();
  add_hosts_to_locality("oceania", "koala", "ingsoc", 4, 0);
  add_hosts_to_locality("oceania", "bear", "best", 2, 1);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts_per_locality =
        cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get();
    EXPECT_EQ(1, hosts_per_locality.size());
  }

  {
    auto& hosts_per_locality =
        cluster_->prioritySet().hostSetsPerPriority()[1]->hostsPerLocality().get();
    EXPECT_EQ(1, hosts_per_locality.size());
  }

  // Clear out the new ClusterLoadAssignment. This should leave us with 0 localities per priority.
  cluster_load_assignment.clear_endpoints();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts_per_locality =
        cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get();
    EXPECT_EQ(0, hosts_per_locality.size());
  }

  {
    auto& hosts_per_locality =
        cluster_->prioritySet().hostSetsPerPriority()[1]->hostsPerLocality().get();
    EXPECT_EQ(0, hosts_per_locality.size());
  }
}

// Validate that onConfigUpdate() updates bins hosts per locality as expected.
TEST_F(EdsTest, EndpointHostsPerLocality) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  uint32_t port = 1000;
  auto add_hosts_to_locality = [&cluster_load_assignment,
                                &port](const std::string& region, const std::string& zone,
                                       const std::string& sub_zone, uint32_t n) {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    auto* locality = endpoints->mutable_locality();
    locality->set_region(region);
    locality->set_zone(zone);
    locality->set_sub_zone(sub_zone);

    for (uint32_t i = 0; i < n; ++i) {
      auto* socket_address = endpoints->add_lb_endpoints()
                                 ->mutable_endpoint()
                                 ->mutable_address()
                                 ->mutable_socket_address();
      socket_address->set_address("1.2.3.4");
      socket_address->set_port_value(port++);
    }
  };

  add_hosts_to_locality("oceania", "koala", "ingsoc", 2);
  add_hosts_to_locality("", "us-east-1a", "", 1);

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);

  {
    auto& hosts_per_locality = cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality();
    EXPECT_EQ(2, hosts_per_locality.get().size());
    EXPECT_EQ(1, hosts_per_locality.get()[0].size());
    EXPECT_THAT(Locality("", "us-east-1a", ""),
                ProtoEq(hosts_per_locality.get()[0][0]->locality()));
    EXPECT_EQ(2, hosts_per_locality.get()[1].size());
    EXPECT_THAT(Locality("oceania", "koala", "ingsoc"),
                ProtoEq(hosts_per_locality.get()[1][0]->locality()));
    EXPECT_THAT(Locality("oceania", "koala", "ingsoc"),
                ProtoEq(hosts_per_locality.get()[1][1]->locality()));
  }

  add_hosts_to_locality("oceania", "koala", "eucalyptus", 3);
  add_hosts_to_locality("general", "koala", "ingsoc", 5);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts_per_locality = cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality();
    EXPECT_EQ(4, hosts_per_locality.get().size());
    EXPECT_EQ(1, hosts_per_locality.get()[0].size());
    EXPECT_THAT(Locality("", "us-east-1a", ""),
                ProtoEq(hosts_per_locality.get()[0][0]->locality()));
    EXPECT_EQ(5, hosts_per_locality.get()[1].size());
    EXPECT_THAT(Locality("general", "koala", "ingsoc"),
                ProtoEq(hosts_per_locality.get()[1][0]->locality()));
    EXPECT_EQ(3, hosts_per_locality.get()[2].size());
    EXPECT_THAT(Locality("oceania", "koala", "eucalyptus"),
                ProtoEq(hosts_per_locality.get()[2][0]->locality()));
    EXPECT_EQ(2, hosts_per_locality.get()[3].size());
    EXPECT_THAT(Locality("oceania", "koala", "ingsoc"),
                ProtoEq(hosts_per_locality.get()[3][0]->locality()));
  }
}

// Validate that onConfigUpdate() updates all priorities in the prioritySet
TEST_F(EdsTest, EndpointHostPerPriority) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  uint32_t port = 1000;
  auto add_hosts_to_locality = [&cluster_load_assignment,
                                &port](const std::string& region, const std::string& zone,
                                       const std::string& sub_zone, uint32_t n, uint32_t priority) {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    endpoints->set_priority(priority);
    auto* locality = endpoints->mutable_locality();
    locality->set_region(region);
    locality->set_zone(zone);
    locality->set_sub_zone(sub_zone);

    for (uint32_t i = 0; i < n; ++i) {
      auto* socket_address = endpoints->add_lb_endpoints()
                                 ->mutable_endpoint()
                                 ->mutable_address()
                                 ->mutable_socket_address();
      socket_address->set_address("1.2.3.4");
      socket_address->set_port_value(port++);
    }
  };

  add_hosts_to_locality("oceania", "koala", "ingsoc", 2, 0);
  add_hosts_to_locality("", "us-east-1a", "", 1, 1);

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(2, hosts.size());
  }

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[1]->hosts();
    EXPECT_EQ(1, hosts.size());
  }

  cluster_load_assignment.clear_endpoints();

  add_hosts_to_locality("oceania", "koala", "ingsoc", 4, 0);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(4, hosts.size());
  }

  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[1]->hosts();
    EXPECT_EQ(0, hosts.size());
  }
}

// Validate that onConfigUpdate() updates bins hosts per priority as expected.
TEST_F(EdsTest, EndpointHostsPerPriority) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  uint32_t port = 1000;
  auto add_hosts_to_priority = [&cluster_load_assignment, &port](uint32_t priority, uint32_t n) {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    endpoints->set_priority(priority);

    for (uint32_t i = 0; i < n; ++i) {
      auto* socket_address = endpoints->add_lb_endpoints()
                                 ->mutable_endpoint()
                                 ->mutable_address()
                                 ->mutable_socket_address();
      socket_address->set_address("1.2.3.4");
      socket_address->set_port_value(port++);
    }
  };

  // Set up the priority levels so 0 has two hosts and 1 has one host.
  add_hosts_to_priority(0, 2);
  add_hosts_to_priority(1, 1);

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);

  ASSERT_EQ(2, cluster_->prioritySet().hostSetsPerPriority().size());
  EXPECT_EQ(2, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(1, cluster_->prioritySet().hostSetsPerPriority()[1]->hosts().size());

  // Add 2 more hosts to priority 0, and add five hosts to priority 3.
  // Note the (illegal) gap (no priority 2.)  Until we have config validation,
  // make sure bad config does no harm.
  add_hosts_to_priority(0, 2);
  add_hosts_to_priority(3, 5);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  ASSERT_EQ(4, cluster_->prioritySet().hostSetsPerPriority().size());
  EXPECT_EQ(4, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(1, cluster_->prioritySet().hostSetsPerPriority()[1]->hosts().size());
  EXPECT_EQ(0, cluster_->prioritySet().hostSetsPerPriority()[2]->hosts().size());
  EXPECT_EQ(5, cluster_->prioritySet().hostSetsPerPriority()[3]->hosts().size());

  // Update the number of hosts in priority 3. Make sure we clear out the priorities previously
  // occupied by hosts.
  cluster_load_assignment.clear_endpoints();
  add_hosts_to_priority(3, 4);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  ASSERT_EQ(4, cluster_->prioritySet().hostSetsPerPriority().size());
  EXPECT_EQ(0, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0, cluster_->prioritySet().hostSetsPerPriority()[1]->hosts().size());
  EXPECT_EQ(0, cluster_->prioritySet().hostSetsPerPriority()[2]->hosts().size());
  EXPECT_EQ(4, cluster_->prioritySet().hostSetsPerPriority()[3]->hosts().size());
}

// Make sure config updates with P!=0 are rejected for the local cluster.
TEST_F(EdsTest, NoPriorityForLocalCluster) {
  server_context_.cluster_manager_.local_cluster_name_ = "name";
  resetCluster();

  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  uint32_t port = 1000;
  auto add_hosts_to_priority = [&cluster_load_assignment, &port](uint32_t priority, uint32_t n) {
    auto* endpoints = cluster_load_assignment.add_endpoints();
    endpoints->set_priority(priority);

    for (uint32_t i = 0; i < n; ++i) {
      auto* socket_address = endpoints->add_lb_endpoints()
                                 ->mutable_endpoint()
                                 ->mutable_address()
                                 ->mutable_socket_address();
      socket_address->set_address("1.2.3.4");
      socket_address->set_port_value(port++);
    }
  };

  // Set up the priority levels so 0 has two hosts and 1 has one host. Update
  // should fail.
  add_hosts_to_priority(0, 2);
  add_hosts_to_priority(1, 1);
  initialize();
  const auto decoded_resources =
      TestUtility::decodeResources({cluster_load_assignment}, "cluster_name");
  EXPECT_THROW_WITH_MESSAGE(
      EXPECT_OK(eds_callbacks_->onConfigUpdate(decoded_resources.refvec_, "")), EnvoyException,
      "Unexpected non-zero priority for local cluster 'name'.");

  // Try an update which only has endpoints with P=0. This should go through.
  cluster_load_assignment.clear_endpoints();
  add_hosts_to_priority(0, 2);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
}

// Set up an EDS config with multiple priorities and localities and make sure
// they are loaded and reloaded as expected.
TEST_F(EdsTest, PriorityAndLocality) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  uint32_t port = 1000;
  auto add_hosts_to_locality_and_priority =
      [&cluster_load_assignment, &port](const std::string& region, const std::string& zone,
                                        const std::string& sub_zone, uint32_t priority,
                                        uint32_t n) {
        auto* endpoints = cluster_load_assignment.add_endpoints();
        endpoints->set_priority(priority);
        auto* locality = endpoints->mutable_locality();
        locality->set_region(region);
        locality->set_zone(zone);
        locality->set_sub_zone(sub_zone);

        for (uint32_t i = 0; i < n; ++i) {
          auto* socket_address = endpoints->add_lb_endpoints()
                                     ->mutable_endpoint()
                                     ->mutable_address()
                                     ->mutable_socket_address();
          socket_address->set_address("1.2.3.4");
          socket_address->set_port_value(port++);
        }
      };

  // Set up both priority 0 and priority 1 with 2 localities.
  add_hosts_to_locality_and_priority("oceania", "koala", "ingsoc", 0, 2);
  add_hosts_to_locality_and_priority("", "us-east-1a", "", 0, 1);
  add_hosts_to_locality_and_priority("", "us-east-1a", "", 1, 8);
  add_hosts_to_locality_and_priority("foo", "bar", "eep", 1, 2);

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);

  {
    auto& first_hosts_per_locality =
        cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality();
    EXPECT_EQ(2, first_hosts_per_locality.get().size());
    EXPECT_EQ(1, first_hosts_per_locality.get()[0].size());
    EXPECT_THAT(Locality("", "us-east-1a", ""),
                ProtoEq(first_hosts_per_locality.get()[0][0]->locality()));
    EXPECT_EQ(2, first_hosts_per_locality.get()[1].size());
    EXPECT_THAT(Locality("oceania", "koala", "ingsoc"),
                ProtoEq(first_hosts_per_locality.get()[1][0]->locality()));
    EXPECT_THAT(Locality("oceania", "koala", "ingsoc"),
                ProtoEq(first_hosts_per_locality.get()[1][1]->locality()));

    auto& second_hosts_per_locality =
        cluster_->prioritySet().hostSetsPerPriority()[1]->hostsPerLocality();
    ASSERT_EQ(2, second_hosts_per_locality.get().size());
    EXPECT_EQ(8, second_hosts_per_locality.get()[0].size());
    EXPECT_EQ(2, second_hosts_per_locality.get()[1].size());
  }

  // Add one more locality to both priority 0 and priority 1.
  add_hosts_to_locality_and_priority("oceania", "koala", "eucalyptus", 0, 3);
  add_hosts_to_locality_and_priority("general", "koala", "ingsoc", 1, 5);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);

  {
    auto& first_hosts_per_locality =
        cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality();
    EXPECT_EQ(3, first_hosts_per_locality.get().size());
    EXPECT_EQ(1, first_hosts_per_locality.get()[0].size());
    EXPECT_THAT(Locality("", "us-east-1a", ""),
                ProtoEq(first_hosts_per_locality.get()[0][0]->locality()));
    EXPECT_EQ(3, first_hosts_per_locality.get()[1].size());
    EXPECT_THAT(Locality("oceania", "koala", "eucalyptus"),
                ProtoEq(first_hosts_per_locality.get()[1][0]->locality()));
    EXPECT_EQ(2, first_hosts_per_locality.get()[2].size());
    EXPECT_THAT(Locality("oceania", "koala", "ingsoc"),
                ProtoEq(first_hosts_per_locality.get()[2][0]->locality()));

    auto& second_hosts_per_locality =
        cluster_->prioritySet().hostSetsPerPriority()[1]->hostsPerLocality();
    EXPECT_EQ(3, second_hosts_per_locality.get().size());
    EXPECT_EQ(8, second_hosts_per_locality.get()[0].size());
    EXPECT_THAT(Locality("", "us-east-1a", ""),
                ProtoEq(second_hosts_per_locality.get()[0][0]->locality()));
    EXPECT_EQ(2, second_hosts_per_locality.get()[1].size());
    EXPECT_THAT(Locality("foo", "bar", "eep"),
                ProtoEq(second_hosts_per_locality.get()[1][0]->locality()));
    EXPECT_EQ(5, second_hosts_per_locality.get()[2].size());
    EXPECT_THAT(Locality("general", "koala", "ingsoc"),
                ProtoEq(second_hosts_per_locality.get()[2][0]->locality()));
  }
}

// Set up an EDS config with multiple priorities, localities, weights and make sure
// they are loaded and reloaded as expected.
TEST_F(EdsTest, PriorityAndLocalityWeighted) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  resetCluster(R"EOF(
      name: name
      connect_timeout: 0.25s
      type: EDS
      lb_policy: ROUND_ROBIN
      common_lb_config:
        locality_weighted_lb_config: {}
      eds_cluster_config:
        service_name: fare
        eds_config:
          api_config_source:
            api_type: REST
            cluster_names:
            - eds
            refresh_delay: 1s
    )EOF",
               Cluster::InitializePhase::Secondary);

  uint32_t port = 1000;
  auto add_hosts_to_locality_and_priority =
      [&cluster_load_assignment, &port](const std::string& region, const std::string& zone,
                                        const std::string& sub_zone, uint32_t priority, uint32_t n,
                                        uint32_t weight) {
        auto* endpoints = cluster_load_assignment.add_endpoints();
        endpoints->set_priority(priority);
        auto* locality = endpoints->mutable_locality();
        locality->set_region(region);
        locality->set_zone(zone);
        locality->set_sub_zone(sub_zone);
        endpoints->mutable_load_balancing_weight()->set_value(weight);

        for (uint32_t i = 0; i < n; ++i) {
          auto* socket_address = endpoints->add_lb_endpoints()
                                     ->mutable_endpoint()
                                     ->mutable_address()
                                     ->mutable_socket_address();
          socket_address->set_address("1.2.3.4");
          socket_address->set_port_value(port++);
        }
      };

  // Set up both priority 0 and priority 1 with 2 localities.
  add_hosts_to_locality_and_priority("oceania", "koala", "ingsoc", 0, 2, 25);
  add_hosts_to_locality_and_priority("", "us-east-1a", "", 0, 1, 75);
  add_hosts_to_locality_and_priority("", "us-east-1a", "", 1, 8, 60);
  add_hosts_to_locality_and_priority("foo", "bar", "eep", 1, 2, 40);

  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
  EXPECT_EQ(0UL,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());

  {
    auto& first_hosts_per_locality =
        cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality();
    auto& first_locality_weights =
        *cluster_->prioritySet().hostSetsPerPriority()[0]->localityWeights();
    EXPECT_EQ(2, first_hosts_per_locality.get().size());
    EXPECT_EQ(1, first_hosts_per_locality.get()[0].size());
    EXPECT_THAT(Locality("", "us-east-1a", ""),
                ProtoEq(first_hosts_per_locality.get()[0][0]->locality()));
    EXPECT_EQ(75, first_locality_weights[0]);
    EXPECT_EQ(2, first_hosts_per_locality.get()[1].size());
    EXPECT_THAT(Locality("oceania", "koala", "ingsoc"),
                ProtoEq(first_hosts_per_locality.get()[1][0]->locality()));
    EXPECT_THAT(Locality("oceania", "koala", "ingsoc"),
                ProtoEq(first_hosts_per_locality.get()[1][1]->locality()));
    EXPECT_EQ(25, first_locality_weights[1]);

    auto& second_hosts_per_locality =
        cluster_->prioritySet().hostSetsPerPriority()[1]->hostsPerLocality();
    auto& second_locality_weights =
        *cluster_->prioritySet().hostSetsPerPriority()[1]->localityWeights();
    ASSERT_EQ(2, second_hosts_per_locality.get().size());
    EXPECT_EQ(8, second_hosts_per_locality.get()[0].size());
    EXPECT_EQ(60, second_locality_weights[0]);
    EXPECT_EQ(2, second_hosts_per_locality.get()[1].size());
    EXPECT_EQ(40, second_locality_weights[1]);
  }

  // This should noop (regression test for earlier bug where we would still
  // rebuild).
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_EQ(1UL,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());

  // Adjust locality weights, validate that we observe an update.
  cluster_load_assignment.mutable_endpoints(0)->mutable_load_balancing_weight()->set_value(60);
  cluster_load_assignment.mutable_endpoints(1)->mutable_load_balancing_weight()->set_value(40);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_EQ(1UL,
            stats_.findCounterByString("cluster.name.update_no_rebuild").value().get().value());
}

TEST_F(EdsWithHealthCheckUpdateTest, EndpointUpdateHealthCheckConfig) {
  const std::vector<uint32_t> endpoint_ports = {80, 81};
  const uint32_t new_health_check_port = 8000;

  // Initialize the cluster with two endpoints without draining connections on host removal.
  initializeCluster(endpoint_ports, false);

  updateEndpointHealthCheckPortAtIndex(0, new_health_check_port);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 3);
    // Make sure the first endpoint health check port is updated.
    EXPECT_EQ(new_health_check_port, hosts[0]->healthCheckAddress()->ip()->port());

    EXPECT_NE(new_health_check_port, hosts[1]->healthCheckAddress()->ip()->port());
    EXPECT_NE(new_health_check_port, hosts[2]->healthCheckAddress()->ip()->port());
    EXPECT_EQ(endpoint_ports[1], hosts[1]->healthCheckAddress()->ip()->port());
    EXPECT_EQ(endpoint_ports[0], hosts[2]->healthCheckAddress()->ip()->port());

    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));

    // The old hosts are still active. The health checker continues to do health checking to these
    // hosts, until they are removed.
    EXPECT_FALSE(hosts[1]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[2]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
  }

  updateEndpointHealthCheckPortAtIndex(1, new_health_check_port);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 4);
    EXPECT_EQ(new_health_check_port, hosts[0]->healthCheckAddress()->ip()->port());

    // Make sure the second endpoint health check port is updated.
    EXPECT_EQ(new_health_check_port, hosts[1]->healthCheckAddress()->ip()->port());

    EXPECT_EQ(endpoint_ports[1], hosts[2]->healthCheckAddress()->ip()->port());
    EXPECT_EQ(endpoint_ports[0], hosts[3]->healthCheckAddress()->ip()->port());

    EXPECT_TRUE(hosts[0]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_TRUE(hosts[1]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));

    // The old hosts are still active.
    EXPECT_FALSE(hosts[2]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
    EXPECT_FALSE(hosts[3]->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
  }
}

TEST_F(EdsWithHealthCheckUpdateTest, EndpointUpdateHealthCheckConfigWithDrainConnectionsOnRemoval) {
  const std::vector<uint32_t> endpoint_ports = {80, 81};
  const uint32_t new_health_check_port = 8000;

  // Initialize the cluster with two endpoints with draining connections on host removal.
  initializeCluster(endpoint_ports, true);

  updateEndpointHealthCheckPortAtIndex(0, new_health_check_port);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    // Since drain_connections_on_host_removal is set to true, the old hosts are removed
    // immediately.
    EXPECT_EQ(hosts.size(), 2);
    // Make sure the first endpoint health check port is updated.
    EXPECT_EQ(new_health_check_port, hosts[0]->healthCheckAddress()->ip()->port());

    EXPECT_NE(new_health_check_port, hosts[1]->healthCheckAddress()->ip()->port());
  }

  updateEndpointHealthCheckPortAtIndex(1, new_health_check_port);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);
    EXPECT_EQ(new_health_check_port, hosts[0]->healthCheckAddress()->ip()->port());

    // Make sure the second endpoint health check port is updated.
    EXPECT_EQ(new_health_check_port, hosts[1]->healthCheckAddress()->ip()->port());
  }
}

// Throw on adding a new resource with an invalid endpoint (since the given address is invalid).
TEST_F(EdsTest, MalformedIP) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoints = cluster_load_assignment.add_endpoints();

  auto* endpoint = endpoints->add_lb_endpoints();
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address(
      "foo.bar.com");
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);

  initialize();
  const auto decoded_resources =
      TestUtility::decodeResources({cluster_load_assignment}, "cluster_name");
  EXPECT_THROW_WITH_MESSAGE(
      EXPECT_OK(eds_callbacks_->onConfigUpdate(decoded_resources.refvec_, "")), EnvoyException,
      "malformed IP address: foo.bar.com. Consider setting resolver_name or "
      "setting cluster type to 'STRICT_DNS' or 'LOGICAL_DNS'");
}

class EdsAssignmentTimeoutTest : public EdsTest {
public:
  EdsAssignmentTimeoutTest() {
    EXPECT_CALL(server_context_.dispatcher_, createTimer_(_))
        .WillOnce([this](Event::TimerCb cb) {
          timer_cb_ = cb;
          EXPECT_EQ(nullptr, interval_timer_);
          interval_timer_ = new Event::MockTimer();
          return interval_timer_;
        })
        .WillRepeatedly([](Event::TimerCb) { return new Event::MockTimer(); });

    resetCluster();
  }

  Event::MockTimer* interval_timer_{nullptr};
  Event::TimerCb timer_cb_;
};

// Test that assignment timeout is enabled and disabled correctly.
TEST_F(EdsAssignmentTimeoutTest, AssignmentTimeoutEnableDisable) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoints = cluster_load_assignment.add_endpoints();

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto* socket_address = endpoints->add_lb_endpoints()
                             ->mutable_endpoint()
                             ->mutable_address()
                             ->mutable_socket_address();
  socket_address->set_address("1.2.3.4");
  socket_address->set_port_value(80);

  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment_lease =
      cluster_load_assignment;
  cluster_load_assignment_lease.mutable_policy()->mutable_endpoint_stale_after()->MergeFrom(
      Protobuf::util::TimeUtil::SecondsToDuration(1));

  EXPECT_CALL(*interval_timer_, enableTimer(_, _)).Times(2); // Timer enabled twice.
  EXPECT_CALL(*interval_timer_, disableTimer());             // Timer disabled once.
  EXPECT_CALL(*interval_timer_, enabled()).Times(6);         // Includes calls by test.
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment_lease);
  // Check that the timer is enabled.
  EXPECT_EQ(interval_timer_->enabled(), true);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  // Check that the timer is disabled.
  EXPECT_EQ(interval_timer_->enabled(), false);
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment_lease);
  // Check that the timer is enabled.
  EXPECT_EQ(interval_timer_->enabled(), true);
}

// Test that assignment timeout is called and removes all the endpoints.
TEST_F(EdsAssignmentTimeoutTest, AssignmentLeaseExpired) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  cluster_load_assignment.mutable_policy()->mutable_endpoint_stale_after()->MergeFrom(
      Protobuf::util::TimeUtil::SecondsToDuration(1));

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto add_endpoint = [&cluster_load_assignment](int port) {
    auto* endpoints = cluster_load_assignment.add_endpoints();

    auto* socket_address = endpoints->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port);
  };

  // Add two endpoints to the cluster assignment.
  add_endpoint(80);
  add_endpoint(81);

  // Expect the timer to be enabled once.
  EXPECT_CALL(*interval_timer_, enableTimer(std::chrono::milliseconds(1000), _));
  EXPECT_CALL(*interval_timer_, enabled());
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);
  }
  // Call the timer callback to indicate timeout.
  timer_cb_();
  // Test that stale endpoints are removed.
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 0);
  }
}

// Validates that assignment timeout is disabled when an update arrives.
TEST_F(EdsAssignmentTimeoutTest, AssignmentLeaseUpdateDisablesTimer) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  cluster_load_assignment.mutable_policy()->mutable_endpoint_stale_after()->MergeFrom(
      Protobuf::util::TimeUtil::SecondsToDuration(1));

  auto health_checker = std::make_shared<MockHealthChecker>();
  EXPECT_CALL(*health_checker, start());
  EXPECT_CALL(*health_checker, addHostCheckCompleteCb(_)).Times(2);
  cluster_->setHealthChecker(health_checker);

  auto add_endpoint = [&cluster_load_assignment](int port) {
    auto* endpoints = cluster_load_assignment.add_endpoints();

    auto* socket_address = endpoints->add_lb_endpoints()
                               ->mutable_endpoint()
                               ->mutable_address()
                               ->mutable_socket_address();
    socket_address->set_address("1.2.3.4");
    socket_address->set_port_value(port);
  };

  // Add two endpoints to the cluster assignment.
  add_endpoint(80);
  add_endpoint(81);

  // Expect the timer to be enabled once.
  EXPECT_CALL(*interval_timer_, enabled());
  EXPECT_CALL(*interval_timer_, enableTimer(std::chrono::milliseconds(1000), _));
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  {
    auto& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 2);
  }

  // Update the assignment, expect the old timer to be disabled.
  cluster_load_assignment.mutable_endpoints(0)->mutable_load_balancing_weight()->set_value(31);
  EXPECT_CALL(*interval_timer_, enabled());
  EXPECT_CALL(*interval_timer_, disableTimer());
  EXPECT_CALL(*interval_timer_, enableTimer(std::chrono::milliseconds(1000), _));
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
}

// Validate that onConfigUpdate() with a config that contains both LEDS config
// source and explicit list of endpoints is rejected.
TEST_F(EdsTest, OnConfigUpdateLedsAndEndpoints) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  // Add an endpoint.
  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* endpoint = endpoints->add_lb_endpoints();
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address("1.2.3.4");
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);
  // Configure an LEDS data source.
  auto* leds_conf = endpoints->mutable_leds_cluster_locality_config();
  leds_conf->set_leds_collection_name("xdstp://foo/leds/collection");
  initialize();

  const auto decoded_resources =
      TestUtility::decodeResources({cluster_load_assignment}, "cluster_name");
  EXPECT_EQ(eds_callbacks_->onConfigUpdate(decoded_resources.refvec_, "").message(),
            "A ClusterLoadAssignment for cluster fare cannot include both LEDS "
            "(resource: xdstp://foo/leds/collection) and a list of endpoints.");
}

class EdsWithLedsTest : public EdsTest {
public:
  EdsWithLedsTest() {
    ON_CALL(server_context_.cluster_manager_.subscription_factory_,
            collectionSubscriptionFromUrl(_, _, _, _, _, _))
        .WillByDefault(
            [this](const xds::core::v3::ResourceLocator&,
                   const envoy::config::core::v3::ConfigSource&, absl::string_view, Stats::Scope&,
                   Envoy::Config::SubscriptionCallbacks& callbacks,
                   Envoy::Config::OpaqueResourceDecoderSharedPtr) -> Config::SubscriptionPtr {
              auto ret = std::make_unique<NiceMock<Config::MockSubscription>>();
              leds_callbacks_ = &callbacks;
              return ret;
            });
  }

  envoy::config::endpoint::v3::ClusterLoadAssignment
  makeLedsClusterLoadAssignment(const std::string& cluster_name) {
    envoy::config::endpoint::v3::ClusterLoadAssignment cla;
    cla.set_cluster_name(cluster_name);
    auto* endpoints = cla.add_endpoints();
    auto* locality = endpoints->mutable_locality();
    locality->set_region("us-east-1");
    locality->set_zone("us-east-1a");
    auto* leds_conf = endpoints->mutable_leds_cluster_locality_config();
    leds_conf->set_leds_collection_name(
        "xdstp://test/envoy.config.endpoint.v3.LbEndpoint/foo-endpoints/*");
    auto* leds_config_source = leds_conf->mutable_leds_config()->mutable_api_config_source();
    leds_config_source->set_api_type(envoy::config::core::v3::ApiConfigSource::DELTA_GRPC);
    leds_config_source->add_grpc_services()->mutable_envoy_grpc()->set_cluster_name("xds_cluster");
    return cla;
  }

  Config::SubscriptionCallbacks* leds_callbacks_{};
};

TEST_F(EdsWithLedsTest, SharedAddressKeysFollowResourceNameOrder) {
  resetClusterWithTransportSockets();
  initialize();
  doOnConfigUpdateVerifyNoThrow(makeLedsClusterLoadAssignment("fare"));
  ASSERT_NE(nullptr, leds_callbacks_);

  const auto update = [&](bool reverse, bool extra) {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> resources;
    for (int i : (reverse ? std::vector<int>{1, 0} : std::vector<int>{0, 1})) {
      envoy::config::endpoint::v3::LbEndpoint endpoint;
      auto* address = endpoint.mutable_endpoint()->mutable_address()->mutable_socket_address();
      address->set_address("1.2.3.4");
      address->set_port_value(80);
      if (i == 0) {
        Config::Metadata::mutableMetadataValue(*endpoint.mutable_metadata(),
                                               "envoy.transport_socket_match", "secure")
            .set_string_value("enabled");
      }
      auto* resource = resources.Add();
      resource->set_name(
          absl::StrCat("xdstp://test/envoy.config.endpoint.v3.LbEndpoint/foo-endpoints/", i));
      resource->set_version("1");
      EXPECT_TRUE(resource->mutable_resource()->PackFrom(endpoint));
    }
    if (extra) {
      auto* resource = resources.Add();
      resource->set_name("xdstp://test/envoy.config.endpoint.v3.LbEndpoint/foo-endpoints/extra");
      resource->set_version("1");
      envoy::config::endpoint::v3::LbEndpoint endpoint;
      auto* address = endpoint.mutable_endpoint()->mutable_address()->mutable_socket_address();
      address->set_address("1.2.3.5");
      address->set_port_value(80);
      EXPECT_TRUE(resource->mutable_resource()->PackFrom(endpoint));
    }
    const auto decoded =
        TestUtility::decodeResources<envoy::config::endpoint::v3::LbEndpoint>(resources);
    EXPECT_OK(leds_callbacks_->onConfigUpdate(decoded.refvec_, {}, ""));
  };
  update(true, false);
  const auto original = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(2UL, original.size());
  EXPECT_EQ("", original[0]->hostMapKeyOverride());
  EXPECT_NE("", original[1]->hostMapKeyOverride());
  EXPECT_EQ(&cluster_->info()->transportSocketMatcher().resolve(nullptr, nullptr).factory_,
            &original[1]->transportSocketFactory());

  update(false, true);
  const auto& updated = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(3UL, updated.size());
  EXPECT_EQ(original[0], updated[0]);
  EXPECT_EQ(original[1], updated[1]);
}

// Regression test: a LEDS callback firing after a subsequent EDS update must
// not dereference the stale cluster_load_assignment_ pointer.
TEST_F(EdsWithLedsTest, LedsCallbackAfterSubsequentEdsUpdateNoCrash) {
  initialize();

  auto cla = makeLedsClusterLoadAssignment("fare");

  // First EDS update creates the LEDS subscription (not yet updated).
  doOnConfigUpdateVerifyNoThrow(cla);
  ASSERT_NE(nullptr, leds_callbacks_);

  // Second EDS update destroys the old cluster_load_assignment_ but keeps
  // the existing LEDS subscription.
  doOnConfigUpdateVerifyNoThrow(cla);

  // LEDS failure triggers the callback; would segfault on the dangling pointer
  // without the fix.
  leds_callbacks_->onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::FetchTimedout,
                                        nullptr);

  EXPECT_TRUE(initialized_);
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

class EdsCachedAssignmentTest : public testing::Test {
public:
  EdsCachedAssignmentTest() { resetCluster(); }

  void resetCluster() {
    resetCluster(R"EOF(
      name: name
      connect_timeout: 0.25s
      type: EDS
      lb_policy: ROUND_ROBIN
      eds_cluster_config:
        service_name: fare
        eds_config:
          api_config_source:
            api_type: REST
            cluster_names:
            - eds
            refresh_delay: 1s
    )EOF",
                 Cluster::InitializePhase::Secondary);
  }

  void resetCluster(const std::string& yaml_config, Cluster::InitializePhase initialize_phase) {
    server_context_.local_info_.node_.mutable_locality()->set_zone("us-east-1a");
    EXPECT_CALL(server_context_.dispatcher_, createTimer_(_))
        .WillOnce([this](Event::TimerCb cb) {
          timer_cb_pre_ = cb;
          EXPECT_EQ(nullptr, interval_timer_pre_);
          interval_timer_pre_ = new Event::MockTimer();
          return interval_timer_pre_;
        })
        .WillRepeatedly([](Event::TimerCb) { return new Event::MockTimer(); });

    eds_cluster_ = parseClusterFromV3Yaml(yaml_config);
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               true);
    ON_CALL(server_context_.cluster_manager_, edsResourcesCache())
        .WillByDefault(
            [this]() -> Config::EdsResourcesCacheOptRef { return eds_resources_cache_; });
    cluster_pre_ = *EdsClusterImpl::create(eds_cluster_, factory_context);
    EXPECT_EQ(initialize_phase, cluster_pre_->initializePhase());
    eds_callbacks_pre_ = server_context_.cluster_manager_.subscription_factory_.callbacks_;
  }

  void initialize() {
    EXPECT_CALL(*server_context_.cluster_manager_.subscription_factory_.subscription_, start(_));
    cluster_pre_->initialize([this] {
      initialized_ = true;
      return absl::OkStatus();
    });
  }

  void doOnConfigUpdateVerifyNoThrowPre(
      const envoy::config::endpoint::v3::ClusterLoadAssignment& cluster_load_assignment) {
    const auto decoded_resources =
        TestUtility::decodeResources({cluster_load_assignment}, "cluster_name");
    EXPECT_OK(eds_callbacks_pre_->onConfigUpdate(decoded_resources.refvec_, ""));
  }

  void doOnConfigUpdateVerifyNoThrowPost(
      const envoy::config::endpoint::v3::ClusterLoadAssignment& cluster_load_assignment) {
    const auto decoded_resources =
        TestUtility::decodeResources({cluster_load_assignment}, "cluster_name");
    EXPECT_OK(eds_callbacks_post_->onConfigUpdate(decoded_resources.refvec_, ""));
  }
  // Emulates a CDS update that creates a new cluster object with the same name,
  // that waits for EDS response.
  void updateCluster() {
    EXPECT_CALL(server_context_.dispatcher_, createTimer_(_))
        .WillOnce([this](Event::TimerCb cb) {
          timer_cb_post_ = cb;
          EXPECT_EQ(nullptr, interval_timer_post_);
          interval_timer_post_ = new Event::MockTimer();
          return interval_timer_post_;
        })
        .WillRepeatedly([](Event::TimerCb) { return new Event::MockTimer(); });

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               true);
    cluster_post_ = *EdsClusterImpl::create(eds_cluster_, factory_context);
    // EXPECT_EQ(initialize_phase, cluster_post_->initializePhase());
    eds_callbacks_post_ = server_context_.cluster_manager_.subscription_factory_.callbacks_;

    EXPECT_CALL(*server_context_.cluster_manager_.subscription_factory_.subscription_, start(_));
    cluster_post_->initialize([this] {
      initialized_post_ = true;
      return absl::OkStatus();
    });
  }

  // Used for timeout emulation.
  Event::MockTimer* interval_timer_pre_{nullptr};
  Event::TimerCb timer_cb_pre_;
  Event::MockTimer* interval_timer_post_{nullptr};
  Event::TimerCb timer_cb_post_;

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  bool initialized_{};
  bool initialized_post_{};
  Stats::TestUtil::TestStore& stats_ = server_context_.store_;
  envoy::config::cluster::v3::Cluster eds_cluster_;
  NiceMock<Random::MockRandomGenerator> random_;
  // TestScopedRuntime runtime_;
  NiceMock<ProtobufMessage::MockValidationVisitor> validation_visitor_;
  Config::MockEdsResourcesCache eds_resources_cache_;
  TestScopedRuntime runtime_;

  // EDS caching works when a cluster update occurs (a CDS update arrives, a new
  // cluster with the same name is created, but the EDS response doesn't
  // arrive). We emulate this by having 2 EdsCluster instance cluster_pre_ for
  // the initial cluster, and cluster_post_ for the one created after the cluster update.
  EdsClusterImplSharedPtr cluster_pre_;
  EdsClusterImplSharedPtr cluster_post_;
  Config::SubscriptionCallbacks* eds_callbacks_pre_{};
  Config::SubscriptionCallbacks* eds_callbacks_post_{};
};

// Validates that cached assignments are not used if an EDS update for a cluster arrives.
TEST_F(EdsCachedAssignmentTest, ClusterUpdateNotUsingCacheOnEdsUpdate) {
  // Set an initial assignment.
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* endpoint = endpoints->add_lb_endpoints();
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address("1.2.3.4");
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);
  endpoint->mutable_load_balancing_weight()->set_value(10);

  initialize();
  // No call to the cache to fetch the assignment, as it is being delivered as expected.
  EXPECT_CALL(eds_resources_cache_, getResource("fare", _)).Times(0);
  EXPECT_CALL(*interval_timer_pre_, enabled());
  doOnConfigUpdateVerifyNoThrowPre(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
  {
    const auto& hosts = cluster_pre_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->weight(), 10);
  }

  // Update the cluster, and send an updated assignment back.
  // Still no call to the cache to fetch the assignment, as it is being delivered as expected.
  EXPECT_CALL(eds_resources_cache_, getResource("fare", _)).Times(0);
  updateCluster();
  {
    endpoint->mutable_load_balancing_weight()->set_value(11);
    EXPECT_CALL(*interval_timer_post_, enabled());
    doOnConfigUpdateVerifyNoThrowPost(cluster_load_assignment);

    const auto& hosts = cluster_post_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->weight(), 11);
  }
}

// Validates that cached assignments are used if no EDS update for a cluster arrives
// (i.e., EDS-Timeout).
TEST_F(EdsCachedAssignmentTest, UseCachedAssignmentOnWarmingFailure) {
  // Set an initial assignment.
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* endpoint = endpoints->add_lb_endpoints();
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address("1.2.3.4");
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);
  endpoint->mutable_load_balancing_weight()->set_value(10);

  // Store in the cache an assignment with a different weight.
  envoy::config::endpoint::v3::ClusterLoadAssignment cached_cluster_load_assignment;
  cached_cluster_load_assignment.CopyFrom(cluster_load_assignment);
  cached_cluster_load_assignment.mutable_endpoints(0)
      ->mutable_lb_endpoints(0)
      ->mutable_load_balancing_weight()
      ->set_value(22);

  initialize();
  // No call to the cache to fetch the assignment, as it is being delivered as expected.
  EXPECT_CALL(eds_resources_cache_, getResource("fare", _)).Times(0);
  EXPECT_CALL(*interval_timer_pre_, enabled());
  doOnConfigUpdateVerifyNoThrowPre(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
  {
    const auto& hosts = cluster_pre_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->weight(), 10);
  }

  // Update the cluster and emulate a warming failure, and validate
  // that the resource is fetched from the cache.
  updateCluster();
  {
    EnvoyException dummy_ex("dummy exception");
    EXPECT_CALL(eds_resources_cache_, getResource("fare", _))
        .WillOnce(Return(cached_cluster_load_assignment));
    eds_callbacks_post_->onConfigUpdateFailed(
        Envoy::Config::ConfigUpdateFailureReason::FetchTimedout, &dummy_ex);
    const auto& hosts = cluster_post_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->weight(), 22);
  }
  // Removing the cluster on test d'tor will trigger removeCallback.
  EXPECT_CALL(eds_resources_cache_, removeCallback("fare", _));
}

// Validates that after using a cached assignment, and receiving an update for it, the
// updated assignment is used.
TEST_F(EdsCachedAssignmentTest, CachedAssignmentUpdate) {
  // Set an initial assignment.
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  cluster_load_assignment.mutable_policy()->mutable_endpoint_stale_after()->MergeFrom(
      Protobuf::util::TimeUtil::SecondsToDuration(1));
  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* endpoint = endpoints->add_lb_endpoints();
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address("1.2.3.4");
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);
  endpoint->mutable_load_balancing_weight()->set_value(10);

  // Store in the cache an assignment with a different weight.
  envoy::config::endpoint::v3::ClusterLoadAssignment cached_cluster_load_assignment;
  cached_cluster_load_assignment.CopyFrom(cluster_load_assignment);
  cached_cluster_load_assignment.mutable_endpoints(0)
      ->mutable_lb_endpoints(0)
      ->mutable_load_balancing_weight()
      ->set_value(22);

  initialize();
  // Expect the timer to be enabled once.
  EXPECT_CALL(*interval_timer_pre_, enableTimer(std::chrono::milliseconds(1000), _));
  EXPECT_CALL(*interval_timer_pre_, enabled());
  EXPECT_CALL(eds_resources_cache_, setExpiryTimer("fare", std::chrono::milliseconds(1000)));
  doOnConfigUpdateVerifyNoThrowPre(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
  {
    const auto& hosts = cluster_pre_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->weight(), 10);
  }

  Config::EdsResourceRemovalCallback* removal_cb = nullptr;
  // Update the cluster and emulate a warming failure, and validate
  // that the resource is fetched from the cache.
  updateCluster();
  {
    EnvoyException dummy_ex("dummy exception");
    EXPECT_CALL(eds_resources_cache_, getResource("fare", _))
        .WillOnce(DoAll(SaveArg<1>(&removal_cb), Return(cached_cluster_load_assignment)));
    eds_callbacks_post_->onConfigUpdateFailed(
        Envoy::Config::ConfigUpdateFailureReason::FetchTimedout, &dummy_ex);
    const auto& hosts = cluster_post_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->weight(), 22);
  }

  // Send a successful update to the cluster.
  // No call for fetching the resource from the cache.
  EXPECT_CALL(eds_resources_cache_, getResource("fare", _)).Times(0);
  {
    endpoint->mutable_load_balancing_weight()->set_value(11);
    EXPECT_CALL(eds_resources_cache_, removeCallback("fare", removal_cb));
    // Expect the timer to be enabled once.
    EXPECT_CALL(*interval_timer_post_, enableTimer(std::chrono::milliseconds(1000), _));
    // Expect the timer to be disabled when stale assignments are removed.
    // EXPECT_CALL(*interval_timer_, disableTimer());
    EXPECT_CALL(*interval_timer_post_, enabled());
    EXPECT_CALL(eds_resources_cache_, setExpiryTimer("fare", std::chrono::milliseconds(1000)));
    doOnConfigUpdateVerifyNoThrowPost(cluster_load_assignment);

    const auto& hosts = cluster_post_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->weight(), 11);
  }
}

// Validates that a used cached assignment that times out invokes the remove callback.
TEST_F(EdsCachedAssignmentTest, CachedAssignmentRemovedOnTimeout) {
  // Set an initial assignment.
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name("fare");
  cluster_load_assignment.mutable_policy()->mutable_endpoint_stale_after()->MergeFrom(
      Protobuf::util::TimeUtil::SecondsToDuration(1));
  auto* endpoints = cluster_load_assignment.add_endpoints();
  auto* endpoint = endpoints->add_lb_endpoints();
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address("1.2.3.4");
  endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(80);
  endpoint->mutable_load_balancing_weight()->set_value(10);

  // Store in the cache an assignment with a different weight.
  envoy::config::endpoint::v3::ClusterLoadAssignment cached_cluster_load_assignment;
  cached_cluster_load_assignment.CopyFrom(cluster_load_assignment);
  cached_cluster_load_assignment.mutable_endpoints(0)
      ->mutable_lb_endpoints(0)
      ->mutable_load_balancing_weight()
      ->set_value(22);

  initialize();
  // Expect the timer to be enabled once.
  EXPECT_CALL(*interval_timer_pre_, enableTimer(std::chrono::milliseconds(1000), _));
  // Expect the timer to be disabled when stale assignments are removed.
  // EXPECT_CALL(*interval_timer_, disableTimer());
  EXPECT_CALL(*interval_timer_pre_, enabled());
  // No call to the cache to fetch the assignment, as it is being delivered as expected.
  EXPECT_CALL(eds_resources_cache_, getResource("fare", _)).Times(0);
  EXPECT_CALL(eds_resources_cache_, setExpiryTimer("fare", std::chrono::milliseconds(1000)));
  doOnConfigUpdateVerifyNoThrowPre(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
  {
    const auto& hosts = cluster_pre_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->weight(), 10);
  }

  Config::EdsResourceRemovalCallback* removal_cb = nullptr;
  // Update the cluster and emulate a warming failure, and validate
  // that the resource is fetched from the cache.
  updateCluster();
  {
    EnvoyException dummy_ex("dummy exception");
    EXPECT_CALL(eds_resources_cache_, getResource("fare", _))
        .WillOnce(DoAll(SaveArg<1>(&removal_cb), Return(cached_cluster_load_assignment)));
    EXPECT_CALL(*interval_timer_post_, enabled());
    eds_callbacks_post_->onConfigUpdateFailed(
        Envoy::Config::ConfigUpdateFailureReason::FetchTimedout, &dummy_ex);
    const auto& hosts = cluster_post_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 1);
    EXPECT_EQ(hosts[0]->weight(), 22);
  }

  // Emulate a timeout.
  EXPECT_CALL(eds_resources_cache_, removeResource("fare"));
  timer_cb_pre_();
  // Emulate a timer expiration call to removal_cb->onCachedResourceRemoved().
  removal_cb->onCachedResourceRemoved("fare");
  // Test that stale endpoints on the updated cluster are removed.
  {
    auto& hosts = cluster_post_->prioritySet().hostSetsPerPriority()[0]->hosts();
    EXPECT_EQ(hosts.size(), 0);
  }
  // Removing the cluster on test d'tor will trigger removeCallback.
  EXPECT_CALL(eds_resources_cache_, removeCallback("fare", _));
}

// Tests related to xDS-TP based configs EDS subscriptions.
class XdstpConfigsEdsTest : public testing::Test, public Event::TestUsingSimulatedTime {
public:
  XdstpConfigsEdsTest() {
    // Once envoy.reloadable_features.xdstp_based_config_singleton_subscriptions
    // is set to true by default, this should be removed.
    scoped_runtime_.mergeValues(
        {{"envoy.reloadable_features.xdstp_based_config_singleton_subscriptions", "true"}});
    ON_CALL(server_context_.xds_manager_,
            subscribeToSingletonResource(_, _, _, _, testing::An<Config::SubscriptionCallbacks&>(),
                                         _, _))
        .WillByDefault(
            [this](absl::string_view, OptRef<const envoy::config::core::v3::ConfigSource>,
                   absl::string_view, Stats::Scope&, Config::SubscriptionCallbacks& callbacks,
                   Config::OpaqueResourceDecoderSharedPtr,
                   const Config::SubscriptionOptions&) -> absl::StatusOr<Config::SubscriptionPtr> {
              auto ret = std::make_unique<NiceMock<Config::MockSubscription>>();
              subscription_ = ret.get();
              eds_callbacks_ = &callbacks;
              return ret;
            });
    ON_CALL(server_context_.xds_manager_, subscriptionFactory())
        .WillByDefault(ReturnRef(server_context_.cluster_manager_.subscription_factory_));
    resetCluster();
  }

  void resetCluster() {
    resetCluster(R"EOF(
      name: xdstp://test/envoy.config.endpoint.v3.ClusterLoadAssignment/foo-cluster/baz
      connect_timeout: 0.25s
      type: EDS
      lb_policy: ROUND_ROBIN
      eds_cluster_config:
        service_name: xdstp://test/envoy.config.endpoint.v3.ClusterLoadAssignment/foo-cluster/baz
    )EOF",
                 Cluster::InitializePhase::Secondary);
  }

  void resetCluster(const std::string& yaml_config, Cluster::InitializePhase initialize_phase) {
    server_context_.local_info_.node_.mutable_locality()->set_zone("us-east-1a");
    eds_cluster_ = parseClusterFromV3Yaml(yaml_config);
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    cluster_ = *EdsClusterImpl::create(eds_cluster_, factory_context);
    EXPECT_EQ(initialize_phase, cluster_->initializePhase());
  }

  void initialize() {
    EXPECT_CALL(server_context_, timeSource()).WillRepeatedly(testing::ReturnRef(simTime()));
    EXPECT_CALL(*subscription_, start(_));
    cluster_->initialize([this] {
      initialized_ = true;
      return absl::OkStatus();
    });
  }

  void doOnConfigUpdateVerifyNoThrow(
      const envoy::config::endpoint::v3::ClusterLoadAssignment& cluster_load_assignment) {
    const auto decoded_resources =
        TestUtility::decodeResources({cluster_load_assignment}, "cluster_name");
    EXPECT_OK(eds_callbacks_->onConfigUpdate(decoded_resources.refvec_, ""));
  }

  TestScopedRuntime scoped_runtime_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  bool initialized_{};
  Stats::TestUtil::TestStore& stats_ = server_context_.store_;
  NiceMock<Ssl::MockContextManager> ssl_context_manager_;

  envoy::config::cluster::v3::Cluster eds_cluster_;
  EdsClusterImplSharedPtr cluster_;
  Config::SubscriptionCallbacks* eds_callbacks_{};
  Config::MockSubscription* subscription_;
};

// Validate that xDS-TP based config invokes the xds-manager using SotW.
TEST_F(XdstpConfigsEdsTest, OnConfigUpdateSuccess) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name(
      "xdstp://test/envoy.config.endpoint.v3.ClusterLoadAssignment/foo-cluster/baz");
  initialize();
  doOnConfigUpdateVerifyNoThrow(cluster_load_assignment);
  EXPECT_TRUE(initialized_);
  EXPECT_EQ(1UL, stats_
                     .findCounterByString(
                         "cluster.xdstp_test/envoy.config.endpoint.v3.ClusterLoadAssignment/"
                         "foo-cluster/baz.update_no_rebuild")
                     .value()
                     .get()
                     .value());
}

// Validate that xDS-TP based config invokes the xds-manager using delta-xDS.
TEST_F(XdstpConfigsEdsTest, DeltaOnConfigUpdateSuccess) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
  cluster_load_assignment.set_cluster_name(
      "xdstp://test/envoy.config.endpoint.v3.ClusterLoadAssignment/foo-cluster/baz");
  initialize();

  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> resources;
  auto* resource = resources.Add();
  std::ignore = resource->mutable_resource()->PackFrom(cluster_load_assignment);
  resource->set_version("v1");
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::endpoint::v3::ClusterLoadAssignment>(
          resources, "cluster_name");
  EXPECT_OK(eds_callbacks_->onConfigUpdate(decoded_resources.refvec_, {}, "v1"));

  EXPECT_TRUE(initialized_);
  EXPECT_EQ(1UL, stats_
                     .findCounterByString(
                         "cluster.xdstp_test/envoy.config.endpoint.v3.ClusterLoadAssignment/"
                         "foo-cluster/baz.update_no_rebuild")
                     .value()
                     .get()
                     .value());
}
} // namespace
} // namespace Upstream
} // namespace Envoy

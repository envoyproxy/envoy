#include <algorithm>
#include <atomic>
#include <map>
#include <random>
#include <set>
#include <thread>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/extensions/clusters/dynamic_modules/v3/cluster.pb.h"
#include "envoy/registry/registry.h"

#include "source/common/config/metadata.h"
#include "source/common/http/message_impl.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/common/upstream/host_lookup_map.h"
#include "source/common/upstream/host_utility.h"
#include "source/extensions/clusters/dynamic_modules/cluster.h"
#include "source/extensions/clusters/dynamic_modules/persistent_host_set.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"

#include "test/common/upstream/utility.h"
#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/common.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/connection.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/health_checker.h"
#include "test/mocks/upstream/load_balancer_context.h"
#include "test/mocks/upstream/priority_set.h"
#include "test/mocks/upstream/thread_local_cluster.h"
#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/struct_matchers.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Clusters {
namespace DynamicModules {

using ::Envoy::StatusHelpers::HasStatusMessage;
using ::Envoy::StatusHelpers::IsOk;
using ::testing::_;
using ::testing::An;
using ::testing::Contains;
using ::testing::HasSubstr;
using ::testing::IsSupersetOf;
using ::testing::Not;
using ::testing::Return;
using ::testing::UnorderedElementsAre;

// Test peer class to access private members of DynamicModuleCluster.
// This must be outside the anonymous namespace to match the friend declaration.
class DynamicModuleClusterTestPeer {
public:
  static envoy_dynamic_module_type_cluster_module_ptr
  getInModuleCluster(const DynamicModuleCluster& cluster) {
    return cluster.in_module_cluster_;
  }

  static size_t getHostMapSize(DynamicModuleCluster& cluster) {
    absl::ReaderMutexLock lock(cluster.host_map_lock_);
    return cluster.host_map_.size();
  }

  static void clearInModuleCluster(DynamicModuleCluster& cluster) {
    cluster.in_module_cluster_ = nullptr;
  }

  // Injects a pre-populated HttpCalloutCallback into the cluster's pending-callouts map under the
  // given id, so the destructor's cancellation loop sees a pending entry.
  static void injectPendingHttpCallout(DynamicModuleCluster& cluster, uint64_t callout_id,
                                       Http::AsyncClient::Request* request) {
    auto callback =
        std::make_unique<DynamicModuleCluster::HttpCalloutCallback>(cluster, callout_id);
    callback->request_ = request;
    cluster.http_callouts_.emplace(callout_id, std::move(callback));
  }

  // Simulates the module's on_cluster_lb_new returning nullptr after the LB has already been
  // constructed: clears in_module_lb_ so chooseHost exercises the early-return path.
  static void clearInModuleLb(DynamicModuleLoadBalancer& lb) { lb.in_module_lb_ = nullptr; }

  // Returns whether the load balancer registered the host membership update callback.
  static bool hasMemberUpdateCb(const DynamicModuleLoadBalancer& lb) {
    return lb.member_update_cb_ != nullptr;
  }

  // Returns how many hosts hold a per-host data value.
  static size_t perHostDataSize(const DynamicModuleLoadBalancer& lb) {
    return lb.per_host_data_.size();
  }

  // Sets the borrowed host vectors that back the member update host accessors. These are only
  // populated by Envoy during an on_host_membership_update callback, so this lets the accessors
  // be exercised deterministically from a unit test.
  static void setMemberUpdateHosts(DynamicModuleLoadBalancer& lb, const Upstream::HostVector* added,
                                   const Upstream::HostVector* removed) {
    lb.hosts_added_ = added;
    lb.hosts_removed_ = removed;
  }

  // Sets the priorities the current membership update touched, which the priority update callback
  // records during a real update, and drops the health-changed hosts built for an earlier one.
  static void setUpdatedPriorities(DynamicModuleLoadBalancer& lb,
                                   std::vector<uint32_t> priorities) {
    lb.updated_priorities_ = std::move(priorities);
    lb.health_changed_hosts_.reset();
    lb.health_changed_hosts_known_ = false;
  }
};

namespace {

class DynamicModuleClusterTest : public testing::Test {
public:
  DynamicModuleClusterTest() {
    TestEnvironment::setEnvVar("ENVOY_DYNAMIC_MODULES_SEARCH_PATH",
                               TestEnvironment::substitute(
                                   "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/c"),
                               1);
  }

  absl::StatusOr<std::pair<Upstream::ClusterSharedPtr, Upstream::ThreadAwareLoadBalancerPtr>>
  createCluster(const std::string& yaml_config) {
    envoy::config::cluster::v3::Cluster cluster_config =
        Upstream::parseClusterFromV3Yaml(yaml_config);
    Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr, false);
    DynamicModuleClusterFactory factory;
    return factory.create(cluster_config, factory_context);
  }

  // Re-opens stat creation so tests can call `define_*` from the test thread.
  static void unfreezeStatCreation(DynamicModuleClusterConfig& config) {
    config.stat_creation_frozen_ = false;
  }

  std::string makeYamlConfig(const std::string& module_name,
                             const std::string& cluster_name = "test") {
    return fmt::format(R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: CLUSTER_PROVIDED
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      name: {}
    cluster_name: {}
)EOF",
                       module_name, cluster_name);
  }

  std::string makeYamlConfigWithClusterConfig(const std::string& module_name,
                                              const std::string& cluster_name,
                                              const std::string& cluster_config) {
    return fmt::format(R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: CLUSTER_PROVIDED
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      name: {}
    cluster_name: {}
    cluster_config:
      "@type": type.googleapis.com/google.protobuf.StringValue
      value: {}
)EOF",
                       module_name, cluster_name, cluster_config);
  }

  // Expects one post to the load balancer's thread and keeps it in `posted` instead of running it,
  // so the test decides when the async host selection result is delivered.
  void expectPostCaptured(Event::PostCb& posted) {
    EXPECT_CALL(server_context_.thread_local_.dispatcher_, post(_))
        .WillOnce([&posted](Event::PostCb cb) { posted = std::move(cb); });
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
};

// Convenience wrapper to add hosts without locality (passes empty locality and metadata vectors).
bool addSimpleHosts(DynamicModuleCluster& cluster, const std::vector<std::string>& addresses,
                    const std::vector<uint32_t>& weights,
                    std::vector<Upstream::HostSharedPtr>& result_hosts, uint32_t priority = 0) {
  std::vector<std::string> empty_strings(addresses.size());
  return cluster.addHosts(addresses, weights, empty_strings, empty_strings, empty_strings, {},
                          result_hosts, priority);
}

// Test that creating a cluster with a valid no-op module succeeds.
// Pull the shared dynamic-modules test helper into scope.
using ::Envoy::Extensions::DynamicModules::failureCounter;

TEST_F(DynamicModuleClusterTest, BasicCreation) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  EXPECT_NE(nullptr, result->first);
  EXPECT_NE(nullptr, result->second);

  // The happy path emits no load-failure counters.
  EXPECT_EQ(0U, failureCounter(server_context_.serverScope(), "module_load_error", "test"));
  EXPECT_EQ(0U, failureCounter(server_context_.serverScope(), "config_init_error", "test"));
}

// Test that creating a cluster by loading the module via ``module.local.filename`` succeeds.
TEST_F(DynamicModuleClusterTest, BasicCreationWithLocalFile) {
  const std::string yaml =
      fmt::format(R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: CLUSTER_PROVIDED
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      module:
        local:
          filename: {}
    cluster_name: test
)EOF",
                  Extensions::DynamicModules::testSharedObjectPath("cluster_no_op", "c"));
  auto result = createCluster(yaml);
  ASSERT_OK(result);
  EXPECT_NE(nullptr, result->first);
  EXPECT_NE(nullptr, result->second);
}

// Test that creating a cluster with cluster_config succeeds.
TEST_F(DynamicModuleClusterTest, CreationWithClusterConfig) {
  auto result =
      createCluster(makeYamlConfigWithClusterConfig("cluster_no_op", "test", "some_config"));
  ASSERT_OK(result);
  EXPECT_NE(nullptr, result->first);
  EXPECT_NE(nullptr, result->second);
}

// Test that CLUSTER_PROVIDED lb_policy returns a non-null thread-aware LB.
TEST_F(DynamicModuleClusterTest, ClusterProvidedLbPolicy) {
  const std::string yaml = R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: CLUSTER_PROVIDED
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      name: cluster_no_op
    cluster_name: test
)EOF";

  auto result = createCluster(yaml);
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_NE(nullptr, result->first);
  // CLUSTER_PROVIDED should return a non-null thread-aware LB (module LB).
  EXPECT_NE(nullptr, result->second);
}

// A module that provides a load balancer and the membership hook registers the callback.
TEST_F(DynamicModuleClusterTest, ValidLoadBalancerRegistersMembershipCallback) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  EXPECT_TRUE(DynamicModuleClusterTestPeer::hasMemberUpdateCb(*lb_instance));
}

// A module returning a null load balancer must not register the host membership update callback,
// so a later membership change cannot invoke the module hook against a null load balancer.
TEST_F(DynamicModuleClusterTest, NullLoadBalancerSkipsMembershipCallback) {
  auto result = createCluster(makeYamlConfig("cluster_null_lb"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  EXPECT_FALSE(DynamicModuleClusterTestPeer::hasMemberUpdateCb(*lb_instance));
}

// Test that LEAST_REQUEST lb_policy is accepted and returns nullptr thread-aware LB.
TEST_F(DynamicModuleClusterTest, LeastRequestLbPolicy) {
  const std::string yaml = R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: LEAST_REQUEST
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      name: cluster_no_op
    cluster_name: test
)EOF";

  auto result = createCluster(yaml);
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_NE(nullptr, result->first);
  // Native LB policies should return nullptr thread-aware LB.
  EXPECT_EQ(nullptr, result->second);
}

// Test that ROUND_ROBIN lb_policy is accepted and returns nullptr thread-aware LB.
TEST_F(DynamicModuleClusterTest, RoundRobinLbPolicy) {
  const std::string yaml = R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: ROUND_ROBIN
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      name: cluster_no_op
    cluster_name: test
)EOF";

  auto result = createCluster(yaml);
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_NE(nullptr, result->first);
  // Native LB policies should return nullptr thread-aware LB.
  EXPECT_EQ(nullptr, result->second);
}

// Test that RANDOM lb_policy is accepted and returns nullptr thread-aware LB.
TEST_F(DynamicModuleClusterTest, RandomLbPolicy) {
  const std::string yaml = R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: RANDOM
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      name: cluster_no_op
    cluster_name: test
)EOF";

  auto result = createCluster(yaml);
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_NE(nullptr, result->first);
  // Native LB policies should return nullptr thread-aware LB.
  EXPECT_EQ(nullptr, result->second);
}

// Test that RING_HASH lb_policy is accepted and returns nullptr thread-aware LB.
TEST_F(DynamicModuleClusterTest, RingHashLbPolicy) {
  const std::string yaml = R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: RING_HASH
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      name: cluster_no_op
    cluster_name: test
)EOF";

  auto result = createCluster(yaml);
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_NE(nullptr, result->first);
  // Native LB policies should return nullptr thread-aware LB.
  EXPECT_EQ(nullptr, result->second);
}

// Test that MAGLEV lb_policy is accepted and returns nullptr thread-aware LB.
TEST_F(DynamicModuleClusterTest, MaglevLbPolicy) {
  const std::string yaml = R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: MAGLEV
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      name: cluster_no_op
    cluster_name: test
)EOF";

  auto result = createCluster(yaml);
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_NE(nullptr, result->first);
  // Native LB policies should return nullptr thread-aware LB.
  EXPECT_EQ(nullptr, result->second);
}

// Test that a missing module fails gracefully.
TEST_F(DynamicModuleClusterTest, MissingModule) {
  auto result = createCluster(makeYamlConfig("nonexistent_module"));
  ASSERT_THAT(result, HasStatusMessage(HasSubstr("Failed to load dynamic module")));

  EXPECT_EQ(1U, failureCounter(server_context_.serverScope(), "module_load_error", "test"));
}

// Test that on_cluster_config_new returning nullptr fails.
TEST_F(DynamicModuleClusterTest, ConfigNewFail) {
  auto result = createCluster(makeYamlConfig("cluster_config_new_fail"));
  ASSERT_THAT(result,
              HasStatusMessage(HasSubstr("Failed to create in-module cluster configuration")));

  // The module loads fine but its config creation fails, counted as config_init_error.
  EXPECT_EQ(1U, failureCounter(server_context_.serverScope(), "config_init_error", "test"));
  EXPECT_EQ(0U, failureCounter(server_context_.serverScope(), "module_load_error", "test"));
}

// Test that on_cluster_new returning nullptr fails.
TEST_F(DynamicModuleClusterTest, ClusterNewFail) {
  auto result = createCluster(makeYamlConfig("cluster_new_fail"));
  ASSERT_THAT(result, HasStatusMessage(HasSubstr("Failed to create in-module cluster instance")));
}

absl::StatusOr<Envoy::Extensions::DynamicModules::DynamicModulePtr> loadGoClusterTestModule() {
  TestEnvironment::setEnvVar(
      "ENVOY_DYNAMIC_MODULES_SEARCH_PATH",
      TestEnvironment::runfilesPath("test/extensions/dynamic_modules/test_data/go"), 1);
  // Pin the Go runtime across configurations and tests.
  return Envoy::Extensions::DynamicModules::newDynamicModule(
      Envoy::Extensions::DynamicModules::testSharedObjectPath("cluster_integration_test", "go"),
      /*do_not_close=*/true);
}

TEST_F(DynamicModuleClusterTest, GoConstructionFailures) {
  auto module = loadGoClusterTestModule();
  ASSERT_OK(module);
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
  for (const std::string mode :
       {"create_error", "create_nil", "create_panic", "new_nil", "new_panic"}) {
    SCOPED_TRACE(mode);
    auto result =
        createCluster(makeYamlConfigWithClusterConfig("cluster_integration_test", "test", mode));
    const std::string expected = mode.rfind("create_", 0) == 0
                                     ? "Failed to create in-module cluster configuration"
                                     : "Failed to create in-module cluster instance";
    ASSERT_THAT(result, HasStatusMessage(HasSubstr(expected)));
  }
}

TEST_F(DynamicModuleClusterTest, GoSchedulerAfterDestructionIsNoOp) {
  auto module = loadGoClusterTestModule();
  ASSERT_OK(module);
  auto schedule =
      module.value()->getFunctionPointer<void (*)()>("go_cluster_test_schedule_after_destroy");
  ASSERT_OK(schedule);
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
  {
    auto result = createCluster(
        makeYamlConfigWithClusterConfig("cluster_integration_test", "test", "init_sync"));
    ASSERT_OK(result);
    bool initialized = false;
    result->first->initialize([&initialized]() {
      initialized = true;
      return absl::OkStatus();
    });
    EXPECT_TRUE(initialized);
  }
  (*schedule.value())();
}

// The cluster_config Any cannot be unpacked. This is parsed before the module is loaded, so it is
// counted as config_init_error and module_load_error stays zero. A malformed Any must be built
// programmatically because a cluster_config parsed from YAML is always valid.
TEST_F(DynamicModuleClusterTest, MalformedClusterConfig) {
  auto cluster = Upstream::parseClusterFromV3Yaml(makeYamlConfig("cluster_no_op"));
  envoy::extensions::clusters::dynamic_modules::v3::ClusterConfig cluster_config;
  ASSERT_TRUE(cluster.cluster_type().typed_config().UnpackTo(&cluster_config));
  auto* any = cluster_config.mutable_cluster_config();
  any->set_type_url("type.googleapis.com/google.protobuf.StringValue");
  any->set_value("invalid_binary_data_that_cannot_be_unpacked_as_string_value");
  std::ignore = cluster.mutable_cluster_type()->mutable_typed_config()->PackFrom(cluster_config);

  Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr, false);
  DynamicModuleClusterFactory factory;
  auto result = factory.create(cluster, factory_context);
  ASSERT_THAT(result, Not(IsOk()));

  EXPECT_EQ(1U, failureCounter(server_context_.serverScope(), "config_init_error", "test"));
  EXPECT_EQ(0U, failureCounter(server_context_.serverScope(), "module_load_error", "test"));
}

// Test batch host addition and removal via the public API.
TEST_F(DynamicModuleClusterTest, HostManagement) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Initially no hosts in the map.
  EXPECT_EQ(0, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));

  // Add two hosts in a single batch.
  std::vector<std::string> addresses = {"127.0.0.1:10001", "127.0.0.1:10002"};
  std::vector<uint32_t> weights = {1, 2};
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, addresses, weights, hosts));
  EXPECT_EQ(2, hosts.size());
  EXPECT_EQ(2, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));

  // Find hosts by raw pointer.
  EXPECT_EQ(hosts[0], cluster->findHost(hosts[0].get()));
  EXPECT_EQ(hosts[1], cluster->findHost(hosts[1].get()));
  EXPECT_EQ(nullptr, cluster->findHost(reinterpret_cast<void*>(0xDEAD)));

  // Remove the first host.
  EXPECT_EQ(1, cluster->removeHosts({hosts[0]}));
  EXPECT_EQ(1, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));

  // Removing an already-removed host returns 0.
  EXPECT_EQ(0, cluster->removeHosts({hosts[0]}));

  // Removing a nullptr returns 0.
  EXPECT_EQ(0, cluster->removeHosts({nullptr}));

  // Remove the second host.
  EXPECT_EQ(1, cluster->removeHosts({hosts[1]}));
  EXPECT_EQ(0, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));
}

// Test batch addition with a single host.
TEST_F(DynamicModuleClusterTest, HostManagementSingleHost) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  std::vector<std::string> addresses = {"127.0.0.1:10001"};
  std::vector<uint32_t> weights = {1};
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, addresses, weights, hosts));
  EXPECT_EQ(1, hosts.size());
  EXPECT_EQ(1, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));

  EXPECT_EQ(1, cluster->removeHosts({hosts[0]}));
  EXPECT_EQ(0, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));
}

// Test that batch remove of multiple hosts works correctly.
TEST_F(DynamicModuleClusterTest, BatchRemoveMultipleHosts) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  std::vector<std::string> addresses = {"127.0.0.1:10001", "127.0.0.1:10002", "127.0.0.1:10003"};
  std::vector<uint32_t> weights = {1, 2, 3};
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, addresses, weights, hosts));
  EXPECT_EQ(3, hosts.size());

  // Remove all three at once.
  EXPECT_EQ(3, cluster->removeHosts(hosts));
  EXPECT_EQ(0, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));
}

// Removing a host that was added at a higher priority must republish that priority so the worker
// load balancers drop the stale endpoint. Republishing only priority 0 would leave it in place.
TEST_F(DynamicModuleClusterTest, RemoveHostsRepublishesHigherPriority) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  std::vector<Upstream::HostSharedPtr> p0_hosts;
  ASSERT_TRUE(
      addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 1}, p0_hosts, 0));
  std::vector<Upstream::HostSharedPtr> p1_hosts;
  ASSERT_TRUE(
      addSimpleHosts(*cluster, {"127.0.0.1:10003", "127.0.0.1:10004"}, {1, 1}, p1_hosts, 1));

  EXPECT_EQ(2, cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(2, cluster->prioritySet().hostSetsPerPriority()[1]->hosts().size());

  // Capture priority 0's partition identity. An unaffected priority must not be rebuilt, and a
  // rebuild would allocate new partition vectors and change this pointer.
  const auto* p0_hosts_ptr_before =
      cluster->prioritySet().hostSetsPerPriority()[0]->hostsPtr().get();

  // Remove one host from priority 1.
  EXPECT_EQ(1, cluster->removeHosts({p1_hosts[0]}));

  // Priority 1 is republished without the removed host and priority 0 is untouched.
  EXPECT_EQ(2, cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(1, cluster->prioritySet().hostSetsPerPriority()[1]->hosts().size());
  EXPECT_EQ(p1_hosts[1].get(), cluster->prioritySet().hostSetsPerPriority()[1]->hosts()[0].get());
  EXPECT_EQ(3, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));
  EXPECT_EQ(p0_hosts_ptr_before, cluster->prioritySet().hostSetsPerPriority()[0]->hostsPtr().get());

  // The removed host is gone from the cross-priority map and the remaining one still resolves.
  EXPECT_EQ(nullptr, cluster->findHostByAddress("127.0.0.1:10003"));
  EXPECT_NE(nullptr, cluster->findHostByAddress("127.0.0.1:10004"));

  // A single removal spanning priorities updates both host sets, including draining priority 1.
  EXPECT_EQ(2, cluster->removeHosts({p0_hosts[0], p1_hosts[1]}));
  EXPECT_EQ(1, cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0, cluster->prioritySet().hostSetsPerPriority()[1]->hosts().size());
  EXPECT_EQ(1, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));
}

// Test that addresses already present in the host set are skipped on a subsequent batch.
TEST_F(DynamicModuleClusterTest, DuplicateHostDetection) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Add two hosts.
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 1}, hosts));
  EXPECT_EQ(2, hosts.size());
  EXPECT_EQ(2, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));
  EXPECT_EQ(2, cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());

  // Add a batch with one existing address and one new address. Only the new one is created.
  std::vector<Upstream::HostSharedPtr> hosts2;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10002", "127.0.0.1:10003"}, {1, 1}, hosts2));
  EXPECT_EQ(1, hosts2.size());
  EXPECT_EQ("127.0.0.1:10003", hosts2[0]->address()->asString());
  EXPECT_EQ(3, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));
  EXPECT_EQ(3, cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());

  // Capture the host-set partition identity before a no-op push. A rebuild would replace these
  // shared_ptrs (partitionHosts allocates new vectors), so identity is a precise "did we rebuild"
  // signal. Also subscribe a membership callback: a republish fires it even with a (0,0) diff.
  const auto* hosts_ptr_before = cluster->prioritySet().hostSetsPerPriority()[0]->hostsPtr().get();
  const auto* healthy_ptr_before =
      cluster->prioritySet().hostSetsPerPriority()[0]->healthyHostsPtr().get();
  int membership_updates = 0;
  auto cb_handle = cluster->prioritySet().addMemberUpdateCb(
      [&](const Upstream::HostVector&, const Upstream::HostVector&) { ++membership_updates; });

  // A batch of only existing addresses adds nothing but still succeeds, and must not rebuild or
  // republish the host set.
  std::vector<Upstream::HostSharedPtr> hosts3;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10003"}, {1, 1}, hosts3));
  EXPECT_EQ(0, hosts3.size());
  EXPECT_EQ(3, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));
  EXPECT_EQ(3, cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  // No rebuild: the partition shared_ptrs are unchanged and no membership callback fired.
  EXPECT_EQ(hosts_ptr_before, cluster->prioritySet().hostSetsPerPriority()[0]->hostsPtr().get());
  EXPECT_EQ(healthy_ptr_before,
            cluster->prioritySet().hostSetsPerPriority()[0]->healthyHostsPtr().get());
  EXPECT_EQ(0, membership_updates);
}

// Test that invalid addresses cause the entire batch to fail.
TEST_F(DynamicModuleClusterTest, InvalidAddress) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  std::vector<Upstream::HostSharedPtr> hosts;

  // Single invalid address.
  EXPECT_FALSE(addSimpleHosts(*cluster, {"invalid_address"}, {1}, hosts));
  EXPECT_FALSE(addSimpleHosts(*cluster, {""}, {1}, hosts));

  // Mixed valid and invalid addresses: the entire batch should fail.
  EXPECT_FALSE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "invalid_address"}, {1, 1}, hosts));
  EXPECT_EQ(0, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));
}

// Test that invalid weights cause the entire batch to fail.
TEST_F(DynamicModuleClusterTest, InvalidWeight) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  std::vector<Upstream::HostSharedPtr> hosts;

  EXPECT_FALSE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {0}, hosts));
  EXPECT_FALSE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {129}, hosts));

  // Mixed valid and invalid weights: the entire batch should fail.
  EXPECT_FALSE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 0}, hosts));
  EXPECT_EQ(0, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));
}

// Test the load balancer lifecycle.
TEST_F(DynamicModuleClusterTest, LoadBalancerLifecycle) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  auto& talb = result->second;
  ASSERT_NE(nullptr, talb);
  EXPECT_OK(talb->initialize());

  auto lb_factory = talb->factory();
  ASSERT_NE(nullptr, lb_factory);

  NiceMock<Upstream::MockPrioritySet> mock_ps;
  auto lb = lb_factory->create({mock_ps});
  ASSERT_NE(nullptr, lb);

  // No host added, so chooseHost returns nullptr.
  auto host_response = lb->chooseHost(nullptr);
  EXPECT_EQ(nullptr, host_response.host);

  // peekAnotherHost should return nullptr (not supported).
  EXPECT_EQ(nullptr, lb->peekAnotherHost(nullptr));

  // selectExistingConnection should return nullopt (not supported).
  std::vector<uint8_t> hash_key;
  std::vector<Upstream::HostSharedPtr> dummy_hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10099"}, {1}, dummy_hosts));
  ASSERT_EQ(1, dummy_hosts.size());
  auto existing = lb->selectExistingConnection(nullptr, *dummy_hosts[0], hash_key);
  EXPECT_FALSE(existing.has_value());

  // lifetimeCallbacks should return empty (not supported).
  EXPECT_FALSE(lb->lifetimeCallbacks().has_value());

  // Clean up.
  cluster->removeHosts(dummy_hosts);
}

// Test the load balancer with hosts and the priority set access.
TEST_F(DynamicModuleClusterTest, LoadBalancerWithHosts) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Add hosts before creating the LB.
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 2}, hosts));
  ASSERT_EQ(2, hosts.size());

  // Create the LB.
  auto& talb = result->second;
  ASSERT_NE(nullptr, talb);
  EXPECT_OK(talb->initialize());

  auto lb_factory = talb->factory();
  ASSERT_NE(nullptr, lb_factory);
  auto lb = lb_factory->create({cluster->prioritySet()});
  ASSERT_NE(nullptr, lb);

  // Verify priority set access via the LB.
  auto* dm_lb = dynamic_cast<DynamicModuleLoadBalancer*>(lb.get());
  ASSERT_NE(nullptr, dm_lb);
  const auto& ps = dm_lb->prioritySet();
  EXPECT_EQ(1, ps.hostSetsPerPriority().size());
  EXPECT_EQ(2, ps.hostSetsPerPriority()[0]->healthyHosts().size());
}

// prioritySet() answers host queries from the worker local set supplied at construction.
TEST_F(DynamicModuleClusterTest, PrioritySetUsesWorkerLocalSet) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  NiceMock<Upstream::MockPrioritySet> worker_ps;
  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, worker_ps);

  EXPECT_EQ(static_cast<const Upstream::PrioritySet*>(&worker_ps), &lb_instance->prioritySet());
  EXPECT_NE(&cluster->prioritySet(), &lb_instance->prioritySet());
}

// Test that the cluster initializes with the Primary phase.
TEST_F(DynamicModuleClusterTest, InitializePhase) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);
  EXPECT_EQ(Upstream::Cluster::InitializePhase::Primary, cluster->initializePhase());
}

// Test that the cluster can be initialized and the in-module cluster is set.
TEST_F(DynamicModuleClusterTest, InModuleClusterIsSet) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // The in-module cluster pointer should be set by the factory.
  EXPECT_NE(nullptr, DynamicModuleClusterTestPeer::getInModuleCluster(*cluster));
}

// Test the ABI callback implementations for batch host management directly.
TEST_F(DynamicModuleClusterTest, AbiCallbacksHostManagement) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Test add_hosts callback with two hosts.
  std::string addr1 = "127.0.0.1:10001";
  std::string addr2 = "127.0.0.1:10002";
  envoy_dynamic_module_type_module_buffer addr_bufs[] = {{addr1.data(), addr1.size()},
                                                         {addr2.data(), addr2.size()}};
  uint32_t weights[] = {1, 2};
  envoy_dynamic_module_type_module_buffer empty_loc[] = {{"", 0}, {"", 0}};
  envoy_dynamic_module_type_cluster_host_envoy_ptr host_ptrs[2] = {nullptr, nullptr};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_add_hosts(cluster.get(), 0, addr_bufs, weights,
                                                              empty_loc, empty_loc, empty_loc,
                                                              nullptr, 0, 2, host_ptrs));
  EXPECT_NE(nullptr, host_ptrs[0]);
  EXPECT_NE(nullptr, host_ptrs[1]);
  EXPECT_EQ(cluster->info()->name() + addr1,
            static_cast<Upstream::Host*>(host_ptrs[0])->hostname());
  EXPECT_EQ(cluster->info()->name() + addr2,
            static_cast<Upstream::Host*>(host_ptrs[1])->hostname());

  // Test add_hosts with invalid address causes entire batch to fail.
  std::string bad_addr = "invalid";
  envoy_dynamic_module_type_module_buffer bad_bufs[] = {{bad_addr.data(), bad_addr.size()}};
  uint32_t bad_weights[] = {1};
  envoy_dynamic_module_type_module_buffer empty_loc1[] = {{"", 0}};
  envoy_dynamic_module_type_cluster_host_envoy_ptr bad_host_ptrs[1] = {nullptr};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_add_hosts(
      cluster.get(), 0, bad_bufs, bad_weights, empty_loc1, empty_loc1, empty_loc1, nullptr, 0, 1,
      bad_host_ptrs));

  // Test add_hosts with invalid weight causes entire batch to fail.
  std::string addr3 = "127.0.0.1:10003";
  envoy_dynamic_module_type_module_buffer addr_buf3[] = {{addr3.data(), addr3.size()}};
  uint32_t zero_weight[] = {0};
  envoy_dynamic_module_type_cluster_host_envoy_ptr zero_host_ptrs[1] = {nullptr};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_add_hosts(
      cluster.get(), 0, addr_buf3, zero_weight, empty_loc1, empty_loc1, empty_loc1, nullptr, 0, 1,
      zero_host_ptrs));

  // Test remove_hosts callback.
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_remove_hosts(cluster.get(), host_ptrs, 2));
  // Removing again should return 0.
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_remove_hosts(cluster.get(), host_ptrs, 2));
}

TEST_F(DynamicModuleClusterTest, AddHostsWithHostnamesABI) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  envoy_dynamic_module_type_module_buffer addresses[] = {{"127.0.0.1:10001", 15},
                                                         {"127.0.0.1:10002", 15}};
  envoy_dynamic_module_type_module_buffer hostnames[] = {{"api.example.com", 15}, {nullptr, 0}};
  uint32_t weights[] = {1, 1};
  envoy_dynamic_module_type_module_buffer empty_localities[] = {{nullptr, 0}, {nullptr, 0}};
  envoy_dynamic_module_type_cluster_host_envoy_ptr host_ptrs[2] = {nullptr, nullptr};

  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_add_hosts_with_hostnames(
      cluster.get(), 0, addresses, hostnames, weights, empty_localities, empty_localities,
      empty_localities, nullptr, 0, 2, host_ptrs));
  ASSERT_NE(nullptr, host_ptrs[0]);
  ASSERT_NE(nullptr, host_ptrs[1]);

  const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(2, hosts.size());
  EXPECT_EQ("api.example.com", hosts[0]->hostname());
  EXPECT_EQ("test_cluster127.0.0.1:10002", hosts[1]->hostname());
}

TEST_F(DynamicModuleClusterTest, AddHostsWithHostnamesDeduplicatesIncrementalSharedAddress) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  envoy_dynamic_module_type_module_buffer address = {"127.0.0.1:10001", 15};
  envoy_dynamic_module_type_module_buffer hostnames[] = {{"service-a.test", 14},
                                                         {"service-b.test", 14}};
  uint32_t weight = 1;
  envoy_dynamic_module_type_module_buffer empty_locality = {nullptr, 0};
  envoy_dynamic_module_type_cluster_host_envoy_ptr host_ptrs[] = {nullptr, nullptr};

  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_add_hosts_with_hostnames(
      cluster.get(), 0, &address, &hostnames[0], &weight, &empty_locality, &empty_locality,
      &empty_locality, nullptr, 0, 1, &host_ptrs[0]));
  ASSERT_NE(nullptr, host_ptrs[0]);

  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_add_hosts_with_hostnames(
      cluster.get(), 0, &address, &hostnames[1], &weight, &empty_locality, &empty_locality,
      &empty_locality, nullptr, 0, 1, &host_ptrs[1]));
  EXPECT_EQ(nullptr, host_ptrs[1]);

  const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(1, hosts.size());
  EXPECT_EQ("service-a.test", hosts[0]->hostname());
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_remove_hosts(cluster.get(), &host_ptrs[0], 1));
}

TEST_F(DynamicModuleClusterTest, AddHostsWithNullHostnamesABIUsesExistingSynthesizedHostname) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  envoy_dynamic_module_type_module_buffer address = {"127.0.0.1:10001", 15};
  uint32_t weight = 1;
  envoy_dynamic_module_type_module_buffer empty_locality = {nullptr, 0};
  envoy_dynamic_module_type_cluster_host_envoy_ptr host_ptr = nullptr;

  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_add_hosts_with_hostnames(
      cluster.get(), 0, &address, nullptr, &weight, &empty_locality, &empty_locality,
      &empty_locality, nullptr, 0, 1, &host_ptr));
  ASSERT_NE(nullptr, host_ptr);

  const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(1, hosts.size());
  EXPECT_EQ("test_cluster127.0.0.1:10001", hosts[0]->hostname());
}

// Test the LB ABI callback implementations directly.
TEST_F(DynamicModuleClusterTest, LbAbiCallbacks) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Add some hosts.
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 2}, hosts));
  ASSERT_EQ(2, hosts.size());

  // Create the LB.
  auto& talb = result->second;
  EXPECT_OK(talb->initialize());
  auto lb_factory = talb->factory();
  auto lb = lb_factory->create({cluster->prioritySet()});
  auto* dm_lb = dynamic_cast<DynamicModuleLoadBalancer*>(lb.get());
  ASSERT_NE(nullptr, dm_lb);

  // Test get_healthy_host_count.
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(dm_lb, 0));
  // Invalid priority returns 0.
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(dm_lb, 99));

  // Test get_healthy_host.
  auto* returned_host0 = envoy_dynamic_module_callback_cluster_lb_get_healthy_host(dm_lb, 0, 0);
  EXPECT_EQ(hosts[0].get(), returned_host0);
  auto* returned_host1 = envoy_dynamic_module_callback_cluster_lb_get_healthy_host(dm_lb, 0, 1);
  EXPECT_EQ(hosts[1].get(), returned_host1);

  // Out of bounds index.
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_lb_get_healthy_host(dm_lb, 0, 2));
  // Invalid priority.
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_lb_get_healthy_host(dm_lb, 99, 0));

  // The bulk getter reports the size for a zero-capacity probe and writes nothing.
  size_t healthy_size = 12345;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(dm_lb, 0, nullptr, 0,
                                                                          &healthy_size));
  EXPECT_EQ(2, healthy_size);

  // A buffer that is one short writes nothing, so a caller cannot act on a partial healthy set.
  envoy_dynamic_module_type_cluster_host_envoy_ptr too_small[1] = {nullptr};
  healthy_size = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(dm_lb, 0, too_small, 1,
                                                                          &healthy_size));
  EXPECT_EQ(2, healthy_size);
  EXPECT_EQ(nullptr, too_small[0]);

  // A large enough buffer is filled in the indexed accessor's order.
  envoy_dynamic_module_type_cluster_host_envoy_ptr filled[4] = {nullptr, nullptr, nullptr, nullptr};
  healthy_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(dm_lb, 0, filled, 4,
                                                                         &healthy_size));
  EXPECT_EQ(2, healthy_size);
  EXPECT_EQ(hosts[0].get(), filled[0]);
  EXPECT_EQ(hosts[1].get(), filled[1]);
  EXPECT_EQ(nullptr, filled[2]);

  // A buffer sized exactly to the partition is filled completely.
  envoy_dynamic_module_type_cluster_host_envoy_ptr exact[2] = {nullptr, nullptr};
  healthy_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(dm_lb, 0, exact, 2,
                                                                         &healthy_size));
  EXPECT_EQ(2, healthy_size);
  EXPECT_EQ(hosts[0].get(), exact[0]);
  EXPECT_EQ(hosts[1].get(), exact[1]);

  // An unknown priority level reports zero and fails, distinguishing it from an empty partition.
  healthy_size = 12345;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(dm_lb, 99, filled, 4,
                                                                          &healthy_size));
  EXPECT_EQ(0, healthy_size);

  // A null load balancer pointer is rejected rather than dereferenced.
  healthy_size = 12345;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(nullptr, 0, filled, 4,
                                                                          &healthy_size));
  EXPECT_EQ(0, healthy_size);

  // A null size output pointer is rejected rather than dereferenced.
  EXPECT_FALSE(
      envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(dm_lb, 0, filled, 4, nullptr));

  // A null buffer that claims capacity is rejected rather than written through.
  healthy_size = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(dm_lb, 0, nullptr, 4,
                                                                          &healthy_size));
  EXPECT_EQ(2, healthy_size);

  // Draining every host leaves priority 0 in the set but empty, so the getter reports success with
  // size zero, which a caller must not confuse with an unknown priority.
  EXPECT_EQ(2, cluster->removeHosts(hosts));
  healthy_size = 12345;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(dm_lb, 0, filled, 4,
                                                                         &healthy_size));
  EXPECT_EQ(0, healthy_size);

  // A zero-capacity probe on the same empty partition also succeeds and writes nothing.
  healthy_size = 12345;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(dm_lb, 0, nullptr, 0,
                                                                         &healthy_size));
  EXPECT_EQ(0, healthy_size);
}

// Test the LB host information ABI callbacks.
TEST_F(DynamicModuleClusterTest, LbHostInformationCallbacks) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Add hosts with different weights.
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002", "127.0.0.1:10003"},
                             {10, 20, 30}, hosts));
  ASSERT_EQ(3, hosts.size());

  // Create the LB.
  auto& talb = result->second;
  EXPECT_OK(talb->initialize());
  auto lb_factory = talb->factory();
  auto lb = lb_factory->create({cluster->prioritySet()});
  auto* dm_lb = dynamic_cast<DynamicModuleLoadBalancer*>(lb.get());
  ASSERT_NE(nullptr, dm_lb);

  // Test get_cluster_name.
  envoy_dynamic_module_type_envoy_buffer name_buf = {};
  envoy_dynamic_module_callback_cluster_lb_get_cluster_name(dm_lb, &name_buf);
  EXPECT_GT(name_buf.length, 0);

  // Test get_hosts_count.
  EXPECT_EQ(3, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(dm_lb, 0));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(dm_lb, 99));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(nullptr, 0));

  // Test get_healthy_host_count (existing).
  EXPECT_EQ(3, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(dm_lb, 0));

  // Test get_degraded_hosts_count.
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_degraded_hosts_count(dm_lb, 0));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_degraded_hosts_count(dm_lb, 99));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_degraded_hosts_count(nullptr, 0));

  // Test get_priority_set_size.
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_priority_set_size(dm_lb));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_priority_set_size(nullptr));

  // Test get_healthy_host_address.
  envoy_dynamic_module_type_envoy_buffer addr_buf = {};
  EXPECT_TRUE(
      envoy_dynamic_module_callback_cluster_lb_get_healthy_host_address(dm_lb, 0, 0, &addr_buf));
  EXPECT_EQ("127.0.0.1:10001", std::string(addr_buf.ptr, addr_buf.length));
  // Out of bounds.
  EXPECT_FALSE(
      envoy_dynamic_module_callback_cluster_lb_get_healthy_host_address(dm_lb, 0, 99, &addr_buf));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_cluster_lb_get_healthy_host_address(dm_lb, 99, 0, &addr_buf));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_cluster_lb_get_healthy_host_address(nullptr, 0, 0, &addr_buf));

  // Test get_healthy_host_weight.
  EXPECT_EQ(10, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_weight(dm_lb, 0, 0));
  EXPECT_EQ(20, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_weight(dm_lb, 0, 1));
  EXPECT_EQ(30, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_weight(dm_lb, 0, 2));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_weight(dm_lb, 0, 99));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_weight(nullptr, 0, 0));

  // Test get_host_address.
  envoy_dynamic_module_type_envoy_buffer host_addr_buf = {};
  EXPECT_TRUE(
      envoy_dynamic_module_callback_cluster_lb_get_host_address(dm_lb, 0, 1, &host_addr_buf));
  EXPECT_EQ("127.0.0.1:10002", std::string(host_addr_buf.ptr, host_addr_buf.length));
  // Out of bounds.
  EXPECT_FALSE(
      envoy_dynamic_module_callback_cluster_lb_get_host_address(dm_lb, 0, 99, &host_addr_buf));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_cluster_lb_get_host_address(nullptr, 0, 0, &host_addr_buf));

  // Test get_host_weight.
  EXPECT_EQ(10, envoy_dynamic_module_callback_cluster_lb_get_host_weight(dm_lb, 0, 0));
  EXPECT_EQ(20, envoy_dynamic_module_callback_cluster_lb_get_host_weight(dm_lb, 0, 1));
  EXPECT_EQ(30, envoy_dynamic_module_callback_cluster_lb_get_host_weight(dm_lb, 0, 2));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_weight(dm_lb, 0, 99));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_weight(nullptr, 0, 0));

  // Test get_host_health.
  EXPECT_EQ(envoy_dynamic_module_type_host_health_Healthy,
            envoy_dynamic_module_callback_cluster_lb_get_host_health(dm_lb, 0, 0));
  EXPECT_EQ(envoy_dynamic_module_type_host_health_Unhealthy,
            envoy_dynamic_module_callback_cluster_lb_get_host_health(dm_lb, 0, 99));
  EXPECT_EQ(envoy_dynamic_module_type_host_health_Unhealthy,
            envoy_dynamic_module_callback_cluster_lb_get_host_health(nullptr, 0, 0));

  // Test get_host_health_by_address.
  envoy_dynamic_module_type_host_health health_result;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_health_by_address(
      nullptr, {nullptr, 0}, &health_result));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_health_by_address(
      dm_lb, {nullptr, 0}, &health_result));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_health_by_address(
      nullptr, {nullptr, 0}, nullptr));

  // Test get_host_stat with all enum values (counters and gauges).
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   dm_lb, 0, 0, envoy_dynamic_module_type_host_stat_CxConnectFail));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   dm_lb, 0, 0, envoy_dynamic_module_type_host_stat_CxTotal));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   dm_lb, 0, 0, envoy_dynamic_module_type_host_stat_RqError));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   dm_lb, 0, 0, envoy_dynamic_module_type_host_stat_RqSuccess));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   dm_lb, 0, 0, envoy_dynamic_module_type_host_stat_RqTimeout));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   dm_lb, 0, 0, envoy_dynamic_module_type_host_stat_RqTotal));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   dm_lb, 0, 0, envoy_dynamic_module_type_host_stat_CxActive));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   dm_lb, 0, 0, envoy_dynamic_module_type_host_stat_RqActive));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   dm_lb, 0, 99, envoy_dynamic_module_type_host_stat_RqTotal));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   nullptr, 0, 0, envoy_dynamic_module_type_host_stat_RqTotal));

  // Test get_host_locality.
  envoy_dynamic_module_type_envoy_buffer region = {}, zone = {}, sub_zone = {};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_locality(dm_lb, 0, 0, &region,
                                                                         &zone, &sub_zone));
  // Default locality is empty.
  EXPECT_EQ(0, region.length);
  // Out of bounds.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_locality(dm_lb, 0, 99, &region,
                                                                          &zone, &sub_zone));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_locality(nullptr, 0, 0, &region,
                                                                          &zone, &sub_zone));
  // Null output parameters are allowed.
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_locality(dm_lb, 0, 0, nullptr,
                                                                         nullptr, nullptr));

  // Test set_host_data and get_host_data.
  uintptr_t data = 0;
  // Initially no data.
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_data(dm_lb, 0, 0, &data));
  EXPECT_EQ(0, data);
  // Set data.
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_set_host_data(dm_lb, 0, 0, 12345));
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_data(dm_lb, 0, 0, &data));
  EXPECT_EQ(12345, data);
  // Clear data by setting to 0.
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_set_host_data(dm_lb, 0, 0, 0));
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_data(dm_lb, 0, 0, &data));
  EXPECT_EQ(0, data);
  // Out of bounds.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_set_host_data(dm_lb, 0, 99, 1));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_data(dm_lb, 0, 99, &data));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_set_host_data(nullptr, 0, 0, 1));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_data(nullptr, 0, 0, &data));

  // Test get_host_metadata_string (no metadata set, should return false).
  envoy_dynamic_module_type_module_buffer filter_name = {"envoy.lb", 8};
  envoy_dynamic_module_type_module_buffer key = {"shard", 5};
  envoy_dynamic_module_type_envoy_buffer meta_result = {};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_string(
      dm_lb, 0, 0, filter_name, key, &meta_result));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_string(
      nullptr, 0, 0, filter_name, key, &meta_result));

  // Test get_host_metadata_number.
  double num_result = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_number(
      dm_lb, 0, 0, filter_name, key, &num_result));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_number(
      nullptr, 0, 0, filter_name, key, &num_result));

  // Test get_host_metadata_bool.
  bool bool_result = false;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_bool(
      dm_lb, 0, 0, filter_name, key, &bool_result));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_bool(
      nullptr, 0, 0, filter_name, key, &bool_result));

  // Test get_locality_count.
  EXPECT_GE(envoy_dynamic_module_callback_cluster_lb_get_locality_count(dm_lb, 0), 0);
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_locality_count(dm_lb, 99));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_locality_count(nullptr, 0));

  // Test get_locality_host_count.
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_locality_host_count(dm_lb, 0, 99));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_locality_host_count(nullptr, 0, 0));

  // Test get_locality_host_address.
  envoy_dynamic_module_type_envoy_buffer locality_addr = {};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_locality_host_address(dm_lb, 0, 99, 0,
                                                                                  &locality_addr));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_locality_host_address(nullptr, 0, 0, 0,
                                                                                  &locality_addr));

  // Test get_locality_weight.
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_locality_weight(dm_lb, 0, 99));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_locality_weight(nullptr, 0, 0));
}

// A value set on a host stays with that host when an add or a removal moves it to another index,
// and a removal drops the removed host's value, with flat and persistent host partitions and
// whether or not the module implements the membership hook.
TEST_F(DynamicModuleClusterTest, LbHostDataFollowsHostAcrossMembershipUpdates) {
  for (const bool persistent : {false, true}) {
    for (const bool with_hook : {true, false}) {
      SCOPED_TRACE(absl::StrCat(persistent ? "persistent" : "flat", " partitions, ",
                                with_hook ? "with" : "without", " the membership hook"));
      std::string yaml = makeYamlConfig("cluster_no_op");
      if (persistent) {
        yaml += "    use_persistent_host_partitions: true\n";
      }
      auto result = createCluster(yaml);
      ASSERT_OK(result);
      auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
      ASSERT_NE(nullptr, cluster);
      if (!with_hook) {
        cluster->config()->on_cluster_lb_on_host_membership_update_ = nullptr;
      }

      // The hosts sit at priority 1, so the store is checked away from priority 0.
      constexpr uint32_t priority = 1;
      std::vector<Upstream::HostSharedPtr> hosts;
      ASSERT_TRUE(addSimpleHosts(*cluster,
                                 {"127.0.0.1:10001", "127.0.0.1:10002", "127.0.0.1:10003"},
                                 {1, 1, 1}, hosts, priority));
      EXPECT_EQ(persistent,
                dynamic_cast<const PersistentHostSet*>(
                    cluster->prioritySet().hostSetsPerPriority()[priority].get()) != nullptr);
      auto& talb = result->second;
      EXPECT_OK(talb->initialize());
      auto lb = talb->factory()->create({cluster->prioritySet()});
      auto* dm_lb = dynamic_cast<DynamicModuleLoadBalancer*>(lb.get());
      ASSERT_NE(nullptr, dm_lb);
      EXPECT_TRUE(DynamicModuleClusterTestPeer::hasMemberUpdateCb(*dm_lb));

      const auto host_set = [&]() -> const Upstream::HostVector& {
        return cluster->prioritySet().hostSetsPerPriority()[priority]->hosts();
      };
      // Returns the index of the host within all hosts of the priority.
      const auto index_of = [&](const Upstream::HostSharedPtr& host) -> size_t {
        const auto& all = host_set();
        const auto it = std::find(all.begin(), all.end(), host);
        EXPECT_NE(it, all.end());
        return it - all.begin();
      };
      // Returns the value the module reads for the host at its current index.
      const auto value_of = [&](const Upstream::HostSharedPtr& host) -> uintptr_t {
        uintptr_t data = 99;
        EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_data(dm_lb, priority,
                                                                           index_of(host), &data));
        return data;
      };
      const Upstream::HostVector initial = host_set();
      ASSERT_EQ(3, initial.size());
      const Upstream::HostSharedPtr first = initial[0];
      const Upstream::HostSharedPtr second = initial[1];
      const Upstream::HostSharedPtr third = initial[2];
      EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_set_host_data(dm_lb, priority, 0, 7));
      EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_set_host_data(dm_lb, priority, 1, 42));

      // An added host starts with no value, and the others keep theirs wherever they sit.
      std::vector<Upstream::HostSharedPtr> added;
      ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10004"}, {1}, added, priority));
      ASSERT_EQ(1, added.size());
      ASSERT_EQ(4, host_set().size());
      EXPECT_EQ(7, value_of(first));
      EXPECT_EQ(42, value_of(second));
      EXPECT_EQ(0, value_of(third));
      EXPECT_EQ(0, value_of(added[0]));

      // Removing the first host moves another host into its index, which reads its own value.
      EXPECT_EQ(1, cluster->removeHosts({first}));
      ASSERT_EQ(3, host_set().size());
      EXPECT_EQ(42, value_of(second));
      EXPECT_EQ(0, value_of(third));
      EXPECT_EQ(0, value_of(added[0]));
      EXPECT_EQ(1, DynamicModuleClusterTestPeer::perHostDataSize(*dm_lb));

      // One update that removes two hosts drops the values of both.
      EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_set_host_data(dm_lb, priority,
                                                                         index_of(third), 9));
      EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_set_host_data(dm_lb, priority,
                                                                         index_of(added[0]), 5));
      EXPECT_EQ(3, DynamicModuleClusterTestPeer::perHostDataSize(*dm_lb));
      EXPECT_EQ(2, cluster->removeHosts({third, added[0]}));
      ASSERT_EQ(1, host_set().size());
      EXPECT_EQ(42, value_of(second));
      EXPECT_EQ(1, DynamicModuleClusterTestPeer::perHostDataSize(*dm_lb));
    }
  }
}

// Test the LB host information callbacks with hosts that have metadata and locality data.
// This exercises code paths not reachable via addHosts() which creates hosts without metadata
// and with empty locality.
TEST_F(DynamicModuleClusterTest, LbHostInformationWithMetadataAndLocality) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Build metadata with string, number, and bool fields under filter "envoy.lb".
  envoy::config::core::v3::Metadata metadata;
  Config::Metadata::mutableMetadataValue(metadata, "envoy.lb", "region_tag")
      .set_string_value("us-east-1");
  Config::Metadata::mutableMetadataValue(metadata, "envoy.lb", "shard_weight")
      .set_number_value(42.5);
  Config::Metadata::mutableMetadataValue(metadata, "envoy.lb", "is_canary").set_bool_value(true);

  // Build locality data.
  envoy::config::core::v3::Locality zone_a;
  zone_a.set_region("us-east");
  zone_a.set_zone("us-east-1a");
  zone_a.set_sub_zone("rack-1");

  envoy::config::core::v3::Locality zone_b;
  zone_b.set_region("us-west");
  zone_b.set_zone("us-west-2b");
  zone_b.set_sub_zone("rack-2");

  // Create hosts with metadata and locality using the test helper.
  auto host_a1 =
      Upstream::makeTestHost(cluster->info(), "tcp://10.0.0.1:8080", metadata, zone_a, 10);
  auto host_a2 =
      Upstream::makeTestHost(cluster->info(), "tcp://10.0.0.2:8080", metadata, zone_a, 20);
  auto host_b1 =
      Upstream::makeTestHost(cluster->info(), "tcp://10.0.0.3:8080", metadata, zone_b, 30);

  // Group hosts by locality.
  Upstream::HostVector zone_a_hosts = {host_a1, host_a2};
  Upstream::HostVector zone_b_hosts = {host_b1};
  std::vector<Upstream::HostVector> locality_hosts = {zone_a_hosts, zone_b_hosts};
  auto hosts_per_locality =
      std::make_shared<Upstream::HostsPerLocalityImpl>(std::move(locality_hosts), false);

  // Build all-hosts vector.
  auto all_hosts =
      std::make_shared<Upstream::HostVector>(Upstream::HostVector{host_a1, host_a2, host_b1});

  // Set up locality weights.
  auto locality_weights =
      std::make_shared<const Upstream::LocalityWeights>(Upstream::LocalityWeights{50, 50});

  // Update the cluster's priority set directly with locality data.
  cluster->prioritySet().updateHosts(
      0, Upstream::HostSetImpl::partitionHosts(all_hosts, hosts_per_locality), locality_weights,
      {host_a1, host_a2, host_b1}, {}, std::nullopt, std::nullopt);

  // Create the LB.
  auto& talb = result->second;
  EXPECT_OK(talb->initialize());
  auto lb_factory = talb->factory();
  auto lb = lb_factory->create({cluster->prioritySet()});
  auto* dm_lb = dynamic_cast<DynamicModuleLoadBalancer*>(lb.get());
  ASSERT_NE(nullptr, dm_lb);

  // ---- Test get_cluster_name with nullptr lb. ----
  envoy_dynamic_module_type_envoy_buffer name_buf = {};
  envoy_dynamic_module_callback_cluster_lb_get_cluster_name(nullptr, &name_buf);
  EXPECT_EQ(nullptr, name_buf.ptr);
  EXPECT_EQ(0, name_buf.length);

  // ---- Test metadata string lookup (success path). ----
  envoy_dynamic_module_type_module_buffer filter_name = {"envoy.lb", 8};
  envoy_dynamic_module_type_module_buffer str_key = {"region_tag", 10};
  envoy_dynamic_module_type_envoy_buffer meta_result = {};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_string(
      dm_lb, 0, 0, filter_name, str_key, &meta_result));
  EXPECT_EQ("us-east-1", std::string(meta_result.ptr, meta_result.length));

  // Test metadata string with wrong key (key not found).
  envoy_dynamic_module_type_module_buffer bad_key = {"nonexistent", 11};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_string(
      dm_lb, 0, 0, filter_name, bad_key, &meta_result));

  // Test metadata string with wrong filter name (filter not found).
  envoy_dynamic_module_type_module_buffer bad_filter = {"wrong.filter", 12};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_string(
      dm_lb, 0, 0, bad_filter, str_key, &meta_result));

  // ---- Test metadata number lookup (success path). ----
  envoy_dynamic_module_type_module_buffer num_key = {"shard_weight", 12};
  double num_result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_number(
      dm_lb, 0, 0, filter_name, num_key, &num_result));
  EXPECT_DOUBLE_EQ(42.5, num_result);

  // Test metadata number with a key that has a string value (type mismatch).
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_number(
      dm_lb, 0, 0, filter_name, str_key, &num_result));

  // ---- Test metadata bool lookup (success path). ----
  envoy_dynamic_module_type_module_buffer bool_key = {"is_canary", 9};
  bool bool_result = false;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_bool(
      dm_lb, 0, 0, filter_name, bool_key, &bool_result));
  EXPECT_TRUE(bool_result);

  // Test metadata bool with a key that has a string value (type mismatch).
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_bool(
      dm_lb, 0, 0, filter_name, str_key, &bool_result));

  // ---- Test metadata with out-of-bounds priority and index. ----
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_string(
      dm_lb, 99, 0, filter_name, str_key, &meta_result));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_string(
      dm_lb, 0, 99, filter_name, str_key, &meta_result));

  // ---- Test locality count. ----
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_locality_count(dm_lb, 0));

  // ---- Test locality host count. ----
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_locality_host_count(dm_lb, 0, 0));
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_locality_host_count(dm_lb, 0, 1));
  // Out of bounds locality index.
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_locality_host_count(dm_lb, 0, 99));
  // Out of bounds priority.
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_locality_host_count(dm_lb, 99, 0));

  // ---- Test locality host address (success path). ----
  envoy_dynamic_module_type_envoy_buffer locality_addr = {};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_locality_host_address(dm_lb, 0, 0, 0,
                                                                                 &locality_addr));
  EXPECT_EQ("10.0.0.1:8080", std::string(locality_addr.ptr, locality_addr.length));

  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_locality_host_address(dm_lb, 0, 1, 0,
                                                                                 &locality_addr));
  EXPECT_EQ("10.0.0.3:8080", std::string(locality_addr.ptr, locality_addr.length));

  // Out of bounds host_index within a locality.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_locality_host_address(dm_lb, 0, 1, 99,
                                                                                  &locality_addr));
  // Out of bounds priority.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_locality_host_address(dm_lb, 99, 0, 0,
                                                                                  &locality_addr));

  // ---- Test locality weight (success path). ----
  EXPECT_EQ(50, envoy_dynamic_module_callback_cluster_lb_get_locality_weight(dm_lb, 0, 0));
  EXPECT_EQ(50, envoy_dynamic_module_callback_cluster_lb_get_locality_weight(dm_lb, 0, 1));
  // Out of bounds priority.
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_locality_weight(dm_lb, 99, 0));

  // ---- Test host locality (verify region/zone/sub_zone data). ----
  envoy_dynamic_module_type_envoy_buffer region = {}, zone = {}, sub_zone = {};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_locality(dm_lb, 0, 0, &region,
                                                                         &zone, &sub_zone));
  EXPECT_EQ("us-east", std::string(region.ptr, region.length));
  EXPECT_EQ("us-east-1a", std::string(zone.ptr, zone.length));
  EXPECT_EQ("rack-1", std::string(sub_zone.ptr, sub_zone.length));
  // Out of bounds priority.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_locality(dm_lb, 99, 0, &region,
                                                                          &zone, &sub_zone));

  // ---- Test host weight with out-of-bounds priority. ----
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_weight(dm_lb, 99, 0));

  // ---- Test healthy host weight with out-of-bounds priority. ----
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_weight(dm_lb, 99, 0));

  // ---- Test host address with out-of-bounds priority. ----
  envoy_dynamic_module_type_envoy_buffer addr_buf = {};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_address(dm_lb, 99, 0, &addr_buf));

  // ---- Test host health with out-of-bounds priority. ----
  EXPECT_EQ(envoy_dynamic_module_type_host_health_Unhealthy,
            envoy_dynamic_module_callback_cluster_lb_get_host_health(dm_lb, 99, 0));

  // ---- Test host stat with out-of-bounds priority. ----
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   dm_lb, 99, 0, envoy_dynamic_module_type_host_stat_RqTotal));

  // ---- Test get_host_health_by_address using crossPriorityHostMap. ----
  // The MainPrioritySetImpl populates the cross-priority host map when updateHosts is called.
  envoy_dynamic_module_type_host_health health_result;
  envoy_dynamic_module_type_module_buffer host_addr = {"10.0.0.1:8080", 13};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_health_by_address(dm_lb, host_addr,
                                                                                  &health_result));
  EXPECT_EQ(envoy_dynamic_module_type_host_health_Healthy, health_result);

  // Test with an address that does not exist in the host map.
  envoy_dynamic_module_type_module_buffer unknown_addr = {"10.0.0.99:8080", 14};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_host_health_by_address(
      dm_lb, unknown_addr, &health_result));

  // ---- Test get_host_health with degraded and unhealthy hosts. ----
  auto degraded_host = Upstream::makeTestHost(cluster->info(), "tcp://10.0.0.4:8080", zone_a, 1, 0,
                                              envoy::config::core::v3::DEGRADED);
  auto unhealthy_host = Upstream::makeTestHost(cluster->info(), "tcp://10.0.0.5:8080", zone_b, 1, 0,
                                               envoy::config::core::v3::UNHEALTHY);

  // Add degraded and unhealthy hosts to priority 1.
  auto p1_hosts =
      std::make_shared<Upstream::HostVector>(Upstream::HostVector{degraded_host, unhealthy_host});
  auto p1_hosts_per_locality = std::make_shared<Upstream::HostsPerLocalityImpl>(
      Upstream::HostVector{degraded_host, unhealthy_host});
  cluster->prioritySet().updateHosts(
      1, Upstream::HostSetImpl::partitionHosts(p1_hosts, p1_hosts_per_locality), nullptr,
      {degraded_host, unhealthy_host}, {}, std::nullopt, std::nullopt);

  EXPECT_EQ(envoy_dynamic_module_type_host_health_Degraded,
            envoy_dynamic_module_callback_cluster_lb_get_host_health(dm_lb, 1, 0));
  EXPECT_EQ(envoy_dynamic_module_type_host_health_Unhealthy,
            envoy_dynamic_module_callback_cluster_lb_get_host_health(dm_lb, 1, 1));

  // Also verify get_host_health_by_address for degraded and unhealthy hosts.
  envoy_dynamic_module_type_module_buffer degraded_addr = {"10.0.0.4:8080", 13};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_health_by_address(
      dm_lb, degraded_addr, &health_result));
  EXPECT_EQ(envoy_dynamic_module_type_host_health_Degraded, health_result);

  envoy_dynamic_module_type_module_buffer unhealthy_addr = {"10.0.0.5:8080", 13};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_health_by_address(
      dm_lb, unhealthy_addr, &health_result));
  EXPECT_EQ(envoy_dynamic_module_type_host_health_Unhealthy, health_result);
}

// Test that a module missing cluster symbols fails with an error.
TEST_F(DynamicModuleClusterTest, MissingClusterSymbol) {
  // The "no_op" module exports on_program_init but not cluster symbols.
  auto result = createCluster(makeYamlConfig("no_op"));
  ASSERT_THAT(result, HasStatusMessage(HasSubstr("envoy_dynamic_module_on_cluster_config_new")));
}

// Test that creating a cluster with BytesValue config type works.
TEST_F(DynamicModuleClusterTest, CreationWithBytesValueConfig) {
  const std::string yaml = R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: CLUSTER_PROVIDED
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      name: cluster_no_op
    cluster_name: test
    cluster_config:
      "@type": type.googleapis.com/google.protobuf.BytesValue
      value: "c29tZV9ieXRlcw=="
)EOF";

  auto result = createCluster(yaml);
  ASSERT_OK(result);
  EXPECT_NE(nullptr, result->first);
}

// Test that creating a cluster with Struct config type works.
TEST_F(DynamicModuleClusterTest, CreationWithStructConfig) {
  const std::string yaml = R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: CLUSTER_PROVIDED
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      name: cluster_no_op
    cluster_name: test
    cluster_config:
      "@type": type.googleapis.com/google.protobuf.Struct
      value:
        key1: value1
        key2: value2
)EOF";

  auto result = createCluster(yaml);
  ASSERT_OK(result);
  EXPECT_NE(nullptr, result->first);
}

// Test that creating a cluster with an unknown Any type uses raw serialized bytes.
TEST_F(DynamicModuleClusterTest, CreationWithUnknownAnyConfig) {
  const std::string yaml = R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: CLUSTER_PROVIDED
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      name: cluster_no_op
    cluster_name: test
    cluster_config:
      "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
      dynamic_module_config:
        name: nested
      cluster_name: inner
)EOF";

  auto result = createCluster(yaml);
  ASSERT_OK(result);
  EXPECT_NE(nullptr, result->first);
}

// Test that initialize() triggers startPreInit which calls on_cluster_init, and
// preInitComplete triggers onPreInitComplete which invokes the completion callback.
TEST_F(DynamicModuleClusterTest, PreInitFlow) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Add a host before initialization.
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts));

  // Call initialize() which sets initialization_complete_callback_ and calls startPreInit().
  // The no-op module's on_cluster_init does nothing, so we can then call preInitComplete.
  bool initialized = false;
  cluster->initialize([&initialized] {
    initialized = true;
    return absl::OkStatus();
  });

  // Now call preInitComplete via the ABI callback to complete the initialization flow.
  envoy_dynamic_module_callback_cluster_pre_init_complete(cluster.get());
  EXPECT_TRUE(initialized);
}

// Test that the scheduler can be created and deleted via ABI callbacks.
TEST_F(DynamicModuleClusterTest, SchedulerLifecycle) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Create a scheduler via the ABI callback.
  auto* scheduler_ptr = envoy_dynamic_module_callback_cluster_scheduler_new(cluster.get());
  EXPECT_NE(scheduler_ptr, nullptr);

  // Delete the scheduler via the ABI callback.
  envoy_dynamic_module_callback_cluster_scheduler_delete(scheduler_ptr);
}

// Test that the scheduler commit posts to the dispatcher.
TEST_F(DynamicModuleClusterTest, SchedulerCommit) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Create a scheduler via the ABI callback.
  auto* scheduler_ptr = envoy_dynamic_module_callback_cluster_scheduler_new(cluster.get());
  EXPECT_NE(scheduler_ptr, nullptr);

  // Capture the posted callback from commit.
  Event::PostCb captured_cb;
  bool first_captured = false;
  ON_CALL(server_context_.dispatcher_, post(_)).WillByDefault([&](Event::PostCb cb) {
    if (!first_captured) {
      captured_cb = std::move(cb);
      first_captured = true;
    }
  });

  // Commit an event via the ABI callback.
  envoy_dynamic_module_callback_cluster_scheduler_commit(scheduler_ptr, 42);
  ASSERT_TRUE(first_captured);

  // Execute the callback to complete the flow.
  captured_cb();

  // Clean up the scheduler and destroy the result before ON_CALL locals go out of scope.
  // The result destruction triggers DynamicModuleClusterHandle::~DynamicModuleClusterHandle which
  // posts to the dispatcher, so the ON_CALL lambda's captured references must still be alive.
  envoy_dynamic_module_callback_cluster_scheduler_delete(scheduler_ptr);
  cluster.reset();
  result = absl::InternalError("cleanup");
}

// Test that onScheduled is called when the posted callback executes.
TEST_F(DynamicModuleClusterTest, OnScheduledCallback) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Create a scheduler via the ABI callback.
  auto* scheduler_ptr = envoy_dynamic_module_callback_cluster_scheduler_new(cluster.get());
  EXPECT_NE(scheduler_ptr, nullptr);

  // Capture the posted callback from commit.
  Event::PostCb captured_cb;
  bool first_captured = false;
  ON_CALL(server_context_.dispatcher_, post(_)).WillByDefault([&](Event::PostCb cb) {
    if (!first_captured) {
      captured_cb = std::move(cb);
      first_captured = true;
    }
  });

  // Commit an event via the ABI callback.
  envoy_dynamic_module_callback_cluster_scheduler_commit(scheduler_ptr, 123);
  ASSERT_TRUE(first_captured);

  // Execute the captured callback to trigger onScheduled.
  captured_cb();

  // Clean up the scheduler and destroy the result before ON_CALL locals go out of scope.
  envoy_dynamic_module_callback_cluster_scheduler_delete(scheduler_ptr);
  cluster.reset();
  result = absl::InternalError("cleanup");
}

// Worker timer creation returns null before any chooseHost has captured a worker dispatcher.
TEST_F(DynamicModuleClusterTest, WorkerTimerNewReturnsNullWithoutDispatcher) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  NiceMock<Upstream::MockPrioritySet> worker_ps;
  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb = std::make_unique<DynamicModuleLoadBalancer>(handle, worker_ps);

  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_worker_timer_new(lb.get()));
}

// Deleting a worker timer off a worker thread (here, the test thread) trips an Envoy bug and skips
// the deletion, since the underlying timer may only be destroyed on its worker dispatcher thread.
TEST_F(DynamicModuleClusterTest, WorkerTimerDeleteOffWorkerThreadIsEnvoyBug) {
  auto* timer = new DynamicModuleClusterWorkerTimer();
  EXPECT_ENVOY_BUG(envoy_dynamic_module_callback_cluster_worker_timer_delete(timer),
                   "must be called on a worker thread");
  // The callback skipped deletion on the test thread, so free it directly.
  delete timer;
}

// Test that onScheduled handles the case when cluster is already destroyed.
TEST_F(DynamicModuleClusterTest, OnScheduledAfterClusterDestroyed) {
  Event::PostCb captured_cb;
  bool first_captured = false;

  {
    auto result = createCluster(makeYamlConfig("cluster_no_op"));
    ASSERT_OK(result);

    auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
    ASSERT_NE(nullptr, cluster);

    // Create a scheduler via the ABI callback.
    auto* scheduler_ptr = envoy_dynamic_module_callback_cluster_scheduler_new(cluster.get());
    EXPECT_NE(scheduler_ptr, nullptr);

    // Capture the posted callback from commit.
    ON_CALL(server_context_.dispatcher_, post(_)).WillByDefault([&](Event::PostCb cb) {
      if (!first_captured) {
        captured_cb = std::move(cb);
        first_captured = true;
      }
    });

    // Commit an event via the ABI callback.
    envoy_dynamic_module_callback_cluster_scheduler_commit(scheduler_ptr, 456);
    ASSERT_TRUE(first_captured);

    // Delete the scheduler before the callback is executed.
    envoy_dynamic_module_callback_cluster_scheduler_delete(scheduler_ptr);

    // Explicitly destroy the result while ON_CALL locals are still alive.
    // The destruction triggers DynamicModuleClusterHandle::~DynamicModuleClusterHandle which
    // posts to the dispatcher.
    cluster.reset();
    result = absl::InternalError("cleanup");
  }

  // Execute the captured callback after cluster is destroyed.
  // This should not crash - the weak_ptr should be expired.
  captured_cb();
}

// `commit` must not touch the dispatcher once the owning cluster has been destroyed.
TEST_F(DynamicModuleClusterTest, CommitAfterClusterDestroyedDoesNotTouchDispatcher) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  auto* scheduler_ptr = envoy_dynamic_module_callback_cluster_scheduler_new(cluster.get());
  EXPECT_NE(scheduler_ptr, nullptr);

  cluster.reset();
  result = absl::InternalError("cleanup");

  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);

  envoy_dynamic_module_callback_cluster_scheduler_commit(scheduler_ptr, 42);

  envoy_dynamic_module_callback_cluster_scheduler_delete(scheduler_ptr);
}

// Test calling onScheduled directly.
TEST_F(DynamicModuleClusterTest, OnScheduledDirect) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Call onScheduled directly - this should call the in-module hook.
  cluster->onScheduled(789);
}

// Loads the cluster_init_in_hooks module. The handle keeps the module loaded, so its accessors stay
// valid after the clusters that use it are destroyed.
Envoy::Extensions::DynamicModules::DynamicModulePtr initInHooksModule() {
  auto module = Envoy::Extensions::DynamicModules::newDynamicModule(
      Envoy::Extensions::DynamicModules::testSharedObjectPath("cluster_init_in_hooks", "c"),
      /*do_not_close=*/false);
  EXPECT_OK(module);
  return std::move(module.value());
}

// Returns a test accessor exported by the cluster_init_in_hooks module.
template <class FunctionType>
FunctionType initInHooksFunction(Envoy::Extensions::DynamicModules::DynamicModule& module,
                                 const std::string& function_name) {
  auto function = module.getFunctionPointer<FunctionType>(function_name);
  EXPECT_OK(function);
  return function.value();
}

// A lifecycle registration handle that counts its releases and checks that they run on the main
// thread.
class MainThreadReleasedHandle : public Server::ServerLifecycleNotifier::Handle,
                                 public Envoy::Common::CallbackHandle {
public:
  explicit MainThreadReleasedHandle(std::atomic<int>& releases) : releases_(releases) {}
  ~MainThreadReleasedHandle() override {
    EXPECT_TRUE(Thread::MainThread::isMainOrTestThread());
    ++releases_;
  }

private:
  std::atomic<int>& releases_;
};

// Test that a scheduler created in on_cluster_new delivers its events, since a shared_ptr already
// owns the cluster when the hook runs.
TEST_F(DynamicModuleClusterTest, SchedulerCreatedInOnClusterNewDeliversEvents) {
  auto module = initInHooksModule();
  Event::PostCb captured_cb;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });
  auto result = createCluster(
      makeYamlConfigWithClusterConfig("cluster_init_in_hooks", "test", "scheduler_in_new"));
  ASSERT_OK(result);
  ASSERT_NE(nullptr, captured_cb);

  captured_cb();
  EXPECT_EQ(42, initInHooksFunction<uint64_t (*)()>(
                    *module, "cluster_init_in_hooks_test_last_scheduled_event_id")());
  result = absl::InternalError("cleanup");
}

// Test that an HTTP callout started in on_cluster_new is sent.
TEST_F(DynamicModuleClusterTest, HttpCalloutStartedInOnClusterNewIsSent) {
  auto module = initInHooksModule();
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("callout_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce(testing::Return(&request));
  auto result = createCluster(
      makeYamlConfigWithClusterConfig("cluster_init_in_hooks", "test", "callout_in_new"));
  ASSERT_OK(result);
  EXPECT_EQ(
      envoy_dynamic_module_type_http_callout_init_result_Success,
      initInHooksFunction<int (*)()>(*module, "cluster_init_in_hooks_test_callout_init_result")());
  EXPECT_CALL(request, cancel());
  result = absl::InternalError("cleanup");
}

// Test that an HTTP callout started in on_cluster_destroy is cancelled with the cluster.
TEST_F(DynamicModuleClusterTest, HttpCalloutStartedInOnClusterDestroyIsCancelled) {
  auto module = initInHooksModule();
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("callout_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce(testing::Return(&request));
  auto result = createCluster(
      makeYamlConfigWithClusterConfig("cluster_init_in_hooks", "test", "callout_in_destroy"));
  ASSERT_OK(result);

  EXPECT_CALL(request, cancel());
  result = absl::InternalError("destroyed");
  EXPECT_EQ(
      envoy_dynamic_module_type_http_callout_init_result_Success,
      initInHooksFunction<int (*)()>(*module, "cluster_init_in_hooks_test_callout_init_result")());
}

// Test that pre_init_complete called inside on_cluster_init takes effect once the hook returns.
TEST_F(DynamicModuleClusterTest, PreInitCompleteInsideOnClusterInitTakesEffectAfterTheHook) {
  auto module = initInHooksModule();
  auto result = createCluster(
      makeYamlConfigWithClusterConfig("cluster_init_in_hooks", "test", "pre_init_in_init"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  const auto returned_from_pre_init_complete = initInHooksFunction<int (*)()>(
      *module, "cluster_init_in_hooks_test_returned_from_pre_init_complete");

  bool initialized = false;
  cluster->initialize([&]() {
    initialized = true;
    EXPECT_EQ(1, returned_from_pre_init_complete());
    return absl::OkStatus();
  });
  EXPECT_TRUE(initialized);
}

// Test that pre_init_complete called inside on_cluster_http_callout_done takes effect from a posted
// callback, for a callout that succeeds and for one whose failure is reported from a posted
// callback.
TEST_F(DynamicModuleClusterTest, PreInitCompleteInsideOnClusterHttpCalloutDoneIsPosted) {
  auto module = initInHooksModule();
  const auto returned_from_pre_init_complete = initInHooksFunction<int (*)()>(
      *module, "cluster_init_in_hooks_test_returned_from_pre_init_complete");
  for (const bool succeed : {true, false}) {
    NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
    EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("callout_cluster"))
        .WillOnce(testing::Return(&thread_local_cluster));
    Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
    Http::AsyncClient::Callbacks* callbacks = nullptr;
    EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
        .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                      const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
          callbacks = &cb;
          return &request;
        });
    auto result = createCluster(makeYamlConfigWithClusterConfig("cluster_init_in_hooks", "test",
                                                                "pre_init_in_callout_done"));
    ASSERT_OK(result);
    auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

    bool initialized = false;
    cluster->initialize([&]() {
      initialized = true;
      EXPECT_EQ(1, returned_from_pre_init_complete());
      return absl::OkStatus();
    });
    ASSERT_NE(nullptr, callbacks);
    EXPECT_FALSE(initialized);
    Event::PostCb posted_cb;
    EXPECT_CALL(server_context_.dispatcher_, post(_))
        .Times(succeed ? 1 : 2)
        .WillRepeatedly([&](Event::PostCb cb) { posted_cb = std::move(cb); });
    if (succeed) {
      Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(
          Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl{{":status", "200"}}}));
      callbacks->onSuccess(request, std::move(response));
    } else {
      callbacks->onFailure(request, Http::AsyncClient::FailureReason::Reset);
      Event::PostCb report_failure_cb = std::move(posted_cb);
      report_failure_cb();
    }
    EXPECT_FALSE(initialized) << succeed;
    ASSERT_NE(nullptr, posted_cb);
    posted_cb();
    EXPECT_TRUE(initialized) << succeed;
  }
}

// Test that pre_init_complete called inside the scheduled and lifecycle hooks takes effect from a
// posted callback, since the cluster that it replaces could otherwise be freed while Envoy runs a
// callback list.
TEST_F(DynamicModuleClusterTest, PreInitCompleteInsideHooksIsPosted) {
  auto module = initInHooksModule();
  const auto returned_from_pre_init_complete = initInHooksFunction<int (*)()>(
      *module, "cluster_init_in_hooks_test_returned_from_pre_init_complete");
  for (const absl::string_view hook :
       {"scheduled", "server_initialized", "drain_started", "shutdown"}) {
    Server::ServerLifecycleNotifier::StageCallback server_initialized_cb;
    Server::DrainManager::DrainCloseCb drain_cb;
    Server::ServerLifecycleNotifier::StageCallbackWithCompletion shutdown_cb;
    EXPECT_CALL(server_context_.lifecycle_notifier_,
                registerCallback(Server::ServerLifecycleNotifier::Stage::PostInit,
                                 An<Server::ServerLifecycleNotifier::StageCallback>()))
        .WillOnce(
            testing::DoAll(testing::SaveArg<1>(&server_initialized_cb), testing::Return(nullptr)));
    EXPECT_CALL(server_context_.drain_manager_, addOnDrainCloseCb(Network::DrainDirection::All, _))
        .WillOnce(testing::DoAll(testing::SaveArg<1>(&drain_cb), testing::Return(nullptr)));
    EXPECT_CALL(
        server_context_.lifecycle_notifier_,
        registerCallback(Server::ServerLifecycleNotifier::Stage::ShutdownExit,
                         An<Server::ServerLifecycleNotifier::StageCallbackWithCompletion>()))
        .WillOnce(testing::DoAll(testing::SaveArg<1>(&shutdown_cb), testing::Return(nullptr)));
    auto result = createCluster(makeYamlConfigWithClusterConfig(
        "cluster_init_in_hooks", "test", absl::StrCat("pre_init_in_", hook)));
    ASSERT_OK(result);
    auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

    bool initialized = false;
    cluster->initialize([&]() {
      initialized = true;
      EXPECT_EQ(1, returned_from_pre_init_complete());
      return absl::OkStatus();
    });
    EXPECT_FALSE(initialized) << hook;
    Event::PostCb posted_cb;
    EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
      posted_cb = std::move(cb);
    });
    if (hook == "scheduled") {
      cluster->onScheduled(1);
    } else if (hook == "server_initialized") {
      server_initialized_cb();
    } else if (hook == "drain_started") {
      EXPECT_OK(drain_cb(std::chrono::milliseconds(0)));
    } else {
      bool completed = false;
      shutdown_cb([&completed]() { completed = true; });
      EXPECT_TRUE(completed);
    }
    EXPECT_FALSE(initialized) << hook;
    ASSERT_NE(nullptr, posted_cb) << hook;
    posted_cb();
    EXPECT_TRUE(initialized) << hook;
  }
}

// Test that pre_init_complete called before on_cluster_init takes effect once on_cluster_init
// returns.
TEST_F(DynamicModuleClusterTest, PreInitCompleteBeforeOnClusterInitIsHeld) {
  auto result = createCluster(
      makeYamlConfigWithClusterConfig("cluster_init_in_hooks", "test", "pre_init_in_new"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  bool initialized = false;
  cluster->initialize([&]() {
    initialized = true;
    return absl::OkStatus();
  });
  EXPECT_TRUE(initialized);
}

// Test that run_on_all_workers called inside on_cluster_new starts once the hook returns, since the
// workers read the in-module cluster that the hook returns.
TEST_F(DynamicModuleClusterTest, RunOnAllWorkersInsideOnClusterNewStartsOnceTheHookReturns) {
  auto module = initInHooksModule();
  // The thread local mock runs callbacks on the test thread. Run them on a worker first.
  EXPECT_CALL(server_context_.thread_local_, runOnAllThreads(_))
      .WillOnce([](std::function<void()> cb) {
        std::thread worker(cb);
        worker.join();
        cb();
      });
  auto result = createCluster(makeYamlConfigWithClusterConfig("cluster_init_in_hooks", "test",
                                                              "run_on_all_workers_in_new"));
  ASSERT_OK(result);
  EXPECT_EQ(7, initInHooksFunction<uint64_t (*)()>(
                   *module, "cluster_init_in_hooks_test_last_worker_event_id")());
}

// Test that a cluster neither finishes initializing nor starts its health checks once the cluster
// manager released it.
TEST_F(DynamicModuleClusterTest, ReleasedClusterDoesNotFinishInitializing) {
  for (const absl::string_view lb_policy : {"CLUSTER_PROVIDED", "ROUND_ROBIN"}) {
    auto result = createCluster(absl::StrReplaceAll(
        makeYamlConfigWithClusterConfig("cluster_init_in_hooks", "test", "pre_init_in_scheduled"),
        {{"CLUSTER_PROVIDED", lb_policy}}));
    ASSERT_OK(result);
    auto* cluster = dynamic_cast<DynamicModuleCluster*>(result->first.get());
    ASSERT_NE(nullptr, cluster);
    auto health_checker = std::make_shared<NiceMock<Upstream::MockHealthChecker>>();
    EXPECT_CALL(*health_checker, start()).Times(0);
    cluster->setHealthChecker(health_checker);

    bool initialized = false;
    cluster->initialize([&]() {
      initialized = true;
      return absl::OkStatus();
    });
    // Keep the released cluster alive, as a hook that runs on it would.
    std::shared_ptr<DynamicModuleCluster> alive = cluster->shared_from_this();
    result = absl::InternalError("released");
    cluster->onScheduled(1);
    envoy_dynamic_module_callback_cluster_pre_init_complete(cluster);
    EXPECT_FALSE(initialized) << lb_policy;
  }
}

// Test that health checks do not finish the initialization of a cluster that the cluster manager
// released.
TEST_F(DynamicModuleClusterTest, HealthChecksDoNotFinishTheInitializationOfAReleasedCluster) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto* cluster = dynamic_cast<DynamicModuleCluster*>(result->first.get());
  ASSERT_NE(nullptr, cluster);
  auto health_checker = std::make_shared<NiceMock<Upstream::MockHealthChecker>>();
  cluster->setHealthChecker(health_checker);
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts));

  // The initialization waits for the first health check of the host.
  bool initialized = false;
  cluster->initialize([&initialized] {
    initialized = true;
    return absl::OkStatus();
  });
  envoy_dynamic_module_callback_cluster_pre_init_complete(cluster);
  ASSERT_FALSE(initialized);

  // Keep the released cluster alive, as its load balancer would.
  std::shared_ptr<DynamicModuleCluster> alive = cluster->shared_from_this();
  result = absl::InternalError("released");
  health_checker->runCallbacks(hosts[0], Upstream::HealthTransition::Changed,
                               Upstream::HealthState::Healthy);
  EXPECT_FALSE(initialized);
}

// Test that a cluster with a native load balancer is destroyed as soon as the cluster manager
// releases it.
TEST_F(DynamicModuleClusterTest, NativeLbClusterIsDestroyedWhenReleased) {
  auto result = createCluster(
      absl::StrReplaceAll(makeYamlConfig("cluster_no_op"), {{"CLUSTER_PROVIDED", "ROUND_ROBIN"}}));
  ASSERT_OK(result);
  ASSERT_EQ(nullptr, result->second);
  // The cluster destructor cancels this callout, which shows when the cluster is destroyed.
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  DynamicModuleClusterTestPeer::injectPendingHttpCallout(
      dynamic_cast<DynamicModuleCluster&>(*result->first), /*callout_id=*/1, &request);
  bool cancelled = false;
  EXPECT_CALL(request, cancel()).WillOnce([&cancelled]() { cancelled = true; });
  // Hold what is handed to the main thread, so that a deferred destruction would not run yet.
  std::vector<Event::DispatcherThreadDeletableConstPtr> deletables;
  EXPECT_CALL(server_context_.dispatcher_, deleteInDispatcherThread(_))
      .WillRepeatedly([&deletables](Event::DispatcherThreadDeletableConstPtr deletable) {
        deletables.push_back(std::move(deletable));
      });
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
  result = absl::InternalError("released");
  EXPECT_TRUE(cancelled);
  // Destroying a deletable can hand over another one.
  while (!deletables.empty()) {
    Event::DispatcherThreadDeletableConstPtr deletable = std::move(deletables.back());
    deletables.pop_back();
  }
}

// Test that an HTTP callout in flight does not keep a released cluster alive.
TEST_F(DynamicModuleClusterTest, HttpCalloutInFlightDoesNotKeepTheClusterAlive) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce(testing::Return(&request));
  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };
  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success,
            envoy_dynamic_module_callback_cluster_http_callout(cluster.get(), &callout_id,
                                                               {"test_cluster", 12}, headers.data(),
                                                               headers.size(), {nullptr, 0}, 5000));

  std::weak_ptr<DynamicModuleCluster> weak_cluster = cluster->weak_from_this();
  EXPECT_CALL(request, cancel());
  cluster.reset();
  result = absl::InternalError("cleanup");
  EXPECT_TRUE(weak_cluster.expired());
}

// Test run_on_all_workers is safe to call with no payload published and allocates the slot
// lazily.
TEST_F(DynamicModuleClusterTest, RunOnAllWorkersIsSafeOnUnpopulatedSlot) {
  auto result = createCluster(makeYamlConfig("cluster_run_on_all_workers"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  envoy_dynamic_module_callback_cluster_run_on_all_workers(cluster.get(), /*event_id=*/42);
  envoy_dynamic_module_callback_cluster_run_on_all_workers(cluster.get(), /*event_id=*/7);

  cluster.reset();
  result = absl::InternalError("cleanup");
}

// Test worker_slot_set / worker_slot_get round-trip and destroy on overwrite and teardown.
TEST_F(DynamicModuleClusterTest, WorkerSlotSetGetAndDestroy) {
  auto result = createCluster(makeYamlConfig("cluster_run_on_all_workers"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  auto module_handle = Envoy::Extensions::DynamicModules::newDynamicModule(
      Envoy::Extensions::DynamicModules::testSharedObjectPath("cluster_run_on_all_workers", "c"),
      /*do_not_close=*/true);
  ASSERT_OK(module_handle);
  using GetCountFn = size_t (*)();
  auto get_destroy_count = module_handle.value()->getFunctionPointer<GetCountFn>(
      "cluster_run_on_all_workers_test_get_destroy_count");
  ASSERT_OK(get_destroy_count);

  // Publish payload1; the module's destroy hook will free() it.
  uint64_t* payload1 = static_cast<uint64_t*>(std::malloc(sizeof(uint64_t)));
  *payload1 = 0xABCD;
  envoy_dynamic_module_callback_cluster_worker_slot_set(cluster.get(), payload1);
  EXPECT_EQ(0u, (*get_destroy_count.value())());

  void* observed = envoy_dynamic_module_callback_cluster_worker_slot_get(cluster.get());
  ASSERT_NE(nullptr, observed);
  EXPECT_EQ(0xABCDu, *static_cast<uint64_t*>(observed));

  // Overwrite fires the destroy hook for payload1.
  uint64_t* payload2 = static_cast<uint64_t*>(std::malloc(sizeof(uint64_t)));
  *payload2 = 0xBEEF;
  envoy_dynamic_module_callback_cluster_worker_slot_set(cluster.get(), payload2);
  EXPECT_EQ(1u, (*get_destroy_count.value())());

  observed = envoy_dynamic_module_callback_cluster_worker_slot_get(cluster.get());
  ASSERT_NE(nullptr, observed);
  EXPECT_EQ(0xBEEFu, *static_cast<uint64_t*>(observed));

  // Teardown fires the destroy hook for payload2.
  cluster.reset();
  result = absl::InternalError("cleanup");
  EXPECT_EQ(2u, (*get_destroy_count.value())());
}

// Test run_on_all_workers is a no-op when the module does not implement the worker event hook.
// The cluster_no_op fixture intentionally omits envoy_dynamic_module_on_cluster_worker_event, so
// on_cluster_worker_event_ is nullptr and the fan-out must early-return without allocating the
// slot or scheduling any work.
TEST_F(DynamicModuleClusterTest, RunOnAllWorkersIsNoOpWithoutWorkerEventHook) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  envoy_dynamic_module_callback_cluster_run_on_all_workers(cluster.get(), /*event_id=*/42);

  // Slot must remain unallocated when no worker event hook was registered.
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_worker_slot_get(cluster.get()));
}

// Test that the worker event runs on worker threads and not on the main thread, whether or not the
// main dispatcher runs yet.
TEST_F(DynamicModuleClusterTest, RunOnAllWorkersRunsOnWorkerThreads) {
  auto module_handle = Envoy::Extensions::DynamicModules::newDynamicModule(
      Envoy::Extensions::DynamicModules::testSharedObjectPath("cluster_run_on_all_workers", "c"),
      /*do_not_close=*/true);
  ASSERT_OK(module_handle);
  auto result = createCluster(makeYamlConfig("cluster_run_on_all_workers"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Before the main loop runs, the main dispatcher reports every thread as thread safe.
  ON_CALL(server_context_.dispatcher_, isThreadSafe()).WillByDefault(testing::Return(true));
  // The thread local mock runs callbacks on the test thread. Run them on a worker first.
  EXPECT_CALL(server_context_.thread_local_, runOnAllThreads(_))
      .WillOnce([](std::function<void()> cb) {
        std::thread worker(cb);
        worker.join();
        cb();
      });
  envoy_dynamic_module_callback_cluster_run_on_all_workers(cluster.get(), /*event_id=*/42);

  using GetCountFn = size_t (*)();
  using GetEventIdFn = uint64_t (*)();
  EXPECT_EQ(1, (*module_handle.value()->getFunctionPointer<GetCountFn>(
                   "cluster_run_on_all_workers_test_get_count"))());
  EXPECT_EQ(42, (*module_handle.value()->getFunctionPointer<GetEventIdFn>(
                    "cluster_run_on_all_workers_test_get_last_event_id"))());
}

// Test that run_on_all_workers and worker_slot_set do not reach the workers once thread local
// storage shut down, and that worker_slot_set then releases the data right away.
TEST_F(DynamicModuleClusterTest, WorkerCallbacksDoNotReachTheWorkersAfterThreadLocalShutdown) {
  auto module_handle = Envoy::Extensions::DynamicModules::newDynamicModule(
      Envoy::Extensions::DynamicModules::testSharedObjectPath("cluster_run_on_all_workers", "c"),
      /*do_not_close=*/true);
  ASSERT_OK(module_handle);
  auto get_destroy_count = module_handle.value()->getFunctionPointer<size_t (*)()>(
      "cluster_run_on_all_workers_test_get_destroy_count");
  ASSERT_OK(get_destroy_count);
  auto result = createCluster(makeYamlConfig("cluster_run_on_all_workers"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);
  const size_t destroy_count = (*get_destroy_count.value())();

  server_context_.thread_local_.shutdownGlobalThreading();
  EXPECT_CALL(server_context_.thread_local_, runOnAllThreads(_)).Times(0);
  envoy_dynamic_module_callback_cluster_run_on_all_workers(cluster.get(), /*event_id=*/1);
  uint64_t* payload = static_cast<uint64_t*>(std::malloc(sizeof(uint64_t)));
  envoy_dynamic_module_callback_cluster_worker_slot_set(cluster.get(), payload);
  EXPECT_EQ(destroy_count + 1, (*get_destroy_count.value())());
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_worker_slot_get(cluster.get()));
}

// Test worker_slot_get returns nullptr when the slot has never been allocated (no prior
// worker_slot_set or run_on_all_workers call).
TEST_F(DynamicModuleClusterTest, WorkerSlotGetReturnsNullptrBeforeAllocation) {
  auto result = createCluster(makeYamlConfig("cluster_run_on_all_workers"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_worker_slot_get(cluster.get()));
}

// Test worker_slot_get returns nullptr when the slot has been allocated (by run_on_all_workers)
// but no payload has been published via worker_slot_set.
TEST_F(DynamicModuleClusterTest, WorkerSlotGetReturnsNullptrWhenSlotAllocatedButEmpty) {
  auto result = createCluster(makeYamlConfig("cluster_run_on_all_workers"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Allocates the slot via ensureWorkerSlot() but seeds it with a null-payload factory.
  envoy_dynamic_module_callback_cluster_run_on_all_workers(cluster.get(), /*event_id=*/1);

  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_worker_slot_get(cluster.get()));
}

// Test cluster_get_name returns the cluster's CDS name from the cluster-side context.
TEST_F(DynamicModuleClusterTest, ClusterGetNameReturnsCdsName) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  envoy_dynamic_module_type_envoy_buffer buffer{nullptr, 0};
  envoy_dynamic_module_callback_cluster_get_name(cluster.get(), &buffer);
  EXPECT_EQ("test_cluster", absl::string_view(buffer.ptr, buffer.length));
}

// Test that the DynamicModuleClusterHandle destructor releases the cluster through
// deleteInDispatcherThread instead of a posted callback.
TEST_F(DynamicModuleClusterTest, HandleDestructorDispatchesToMainThread) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  std::shared_ptr<DynamicModuleCluster> cluster =
      dynamic_cast<DynamicModuleCluster&>(*result->first).shared_from_this();

  // The internal handle held by the thread-aware load balancer also hands the cluster over when
  // `result` is torn down, so capture only the first handover.
  Event::DispatcherThreadDeletableConstPtr release;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
  EXPECT_CALL(server_context_.dispatcher_, deleteInDispatcherThread(_))
      .WillOnce([&](Event::DispatcherThreadDeletableConstPtr deletable) {
        release = std::move(deletable);
      })
      .WillRepeatedly([](Event::DispatcherThreadDeletableConstPtr) {});
  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  const long use_count = cluster.use_count();
  handle.reset();
  ASSERT_NE(nullptr, release);
  EXPECT_EQ(use_count, cluster.use_count());
  release.reset();
  EXPECT_EQ(use_count - 1, cluster.use_count());
}

// Covers that a worker-thread handle destruction defers the full teardown to the main dispatcher.
TEST_F(DynamicModuleClusterTest, HandleDestructorFromWorkerThreadDefersAllTeardownToMainThread) {
  std::atomic<int> lifecycle_releases = 0;
  auto lifecycle_handle = [&lifecycle_releases](auto, auto) {
    return std::make_unique<MainThreadReleasedHandle>(lifecycle_releases);
  };
  ON_CALL(server_context_.lifecycle_notifier_,
          registerCallback(_, An<Server::ServerLifecycleNotifier::StageCallback>()))
      .WillByDefault(lifecycle_handle);
  ON_CALL(server_context_.lifecycle_notifier_,
          registerCallback(_, An<Server::ServerLifecycleNotifier::StageCallbackWithCompletion>()))
      .WillByDefault(lifecycle_handle);
  ON_CALL(server_context_.drain_manager_, addOnDrainCloseCb(_, _)).WillByDefault(lifecycle_handle);
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  std::shared_ptr<DynamicModuleCluster> cluster =
      dynamic_cast<DynamicModuleCluster&>(*result->first).shared_from_this();

  // The internal handle held by the thread-aware load balancer also hands the cluster over when
  // `result` is torn down, so capture only the first handover, from the worker-thread handle
  // destruction.
  Event::DispatcherThreadDeletableConstPtr release;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
  EXPECT_CALL(server_context_.dispatcher_, deleteInDispatcherThread(_))
      .WillOnce([&](Event::DispatcherThreadDeletableConstPtr deletable) {
        release = std::move(deletable);
      })
      .WillRepeatedly([](Event::DispatcherThreadDeletableConstPtr) {});

  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto& thread_factory = Thread::threadFactoryForTest();
  auto thread = thread_factory.createThread([&]() { handle.reset(); });
  thread->join();

  ASSERT_NE(nullptr, release);
  EXPECT_NE(cluster.use_count(), 1);
  // The server initialized, shutdown and drain registrations are released on the main thread.
  EXPECT_EQ(0, lifecycle_releases.load());
  release.reset();
  EXPECT_EQ(3, lifecycle_releases.load());
  cluster.reset();
  result = absl::InternalError("cleanup");
}

// Test that a worker that drops the last reference to a cluster hands the cluster to the main
// thread, which destroys it.
TEST_F(DynamicModuleClusterTest, LastReferenceDroppedOnAWorkerDestroysTheClusterOnTheMainThread) {
  auto result = createCluster(
      absl::StrReplaceAll(makeYamlConfig("cluster_no_op"), {{"CLUSTER_PROVIDED", "ROUND_ROBIN"}}));
  ASSERT_OK(result);
  std::shared_ptr<DynamicModuleCluster> worker_reference =
      dynamic_cast<DynamicModuleCluster&>(*result->first).shared_from_this();
  result = absl::InternalError("released");

  // The cluster destructor cancels this callout, which shows the thread that destroys the cluster.
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  DynamicModuleClusterTestPeer::injectPendingHttpCallout(*worker_reference, /*callout_id=*/1,
                                                         &request);
  EXPECT_CALL(request, cancel()).WillOnce([]() {
    EXPECT_TRUE(Thread::MainThread::isMainOrTestThread());
  });

  // The cluster info that the cluster destroys is handed to the main thread too.
  Event::DispatcherThreadDeletableConstPtr release;
  EXPECT_CALL(server_context_.dispatcher_, deleteInDispatcherThread(_))
      .WillOnce([&](Event::DispatcherThreadDeletableConstPtr deletable) {
        release = std::move(deletable);
      })
      .WillRepeatedly([](Event::DispatcherThreadDeletableConstPtr) {});
  auto thread = Thread::threadFactoryForTest().createThread([&]() { worker_reference.reset(); });
  thread->join();
  ASSERT_NE(nullptr, release);
  release.reset();
}

// Test that a callout that completes while the cluster waits for the main thread to destroy it is
// dropped, since nothing owns the cluster anymore.
TEST_F(DynamicModuleClusterTest, CalloutCompletingWhileTheClusterAwaitsDestructionIsDropped) {
  auto module = initInHooksModule();
  const auto callout_done_count = initInHooksFunction<size_t (*)()>(
      *module, "cluster_init_in_hooks_test_http_callout_done_count");
  for (const bool succeed : {true, false}) {
    auto result = createCluster(absl::StrReplaceAll(
        makeYamlConfigWithClusterConfig("cluster_init_in_hooks", "test", "pre_init_in_new"),
        {{"CLUSTER_PROVIDED", "ROUND_ROBIN"}}));
    ASSERT_OK(result);
    std::shared_ptr<DynamicModuleCluster> worker_reference =
        dynamic_cast<DynamicModuleCluster&>(*result->first).shared_from_this();

    NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
    EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
        .WillOnce(testing::Return(&thread_local_cluster));
    Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
    Http::AsyncClient::Callbacks* callbacks = nullptr;
    EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
        .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                      const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
          callbacks = &cb;
          return &request;
        });
    uint64_t callout_id = 0;
    std::vector<envoy_dynamic_module_type_module_http_header> headers = {
        {":method", 7, "GET", 3}, {":path", 5, "/test", 5}, {"host", 4, "example.com", 11}};
    EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success,
              envoy_dynamic_module_callback_cluster_http_callout(
                  worker_reference.get(), &callout_id, {"test_cluster", 12}, headers.data(),
                  headers.size(), {nullptr, 0}, 5000));
    ASSERT_NE(nullptr, callbacks);

    // The cluster manager releases the cluster, and then a worker drops the last reference.
    result = absl::InternalError("released");
    Event::DispatcherThreadDeletableConstPtr release;
    EXPECT_CALL(server_context_.dispatcher_, deleteInDispatcherThread(_))
        .WillOnce([&](Event::DispatcherThreadDeletableConstPtr deletable) {
          release = std::move(deletable);
        })
        .WillRepeatedly([](Event::DispatcherThreadDeletableConstPtr) {});
    auto thread = Thread::threadFactoryForTest().createThread([&]() { worker_reference.reset(); });
    thread->join();
    ASSERT_NE(nullptr, release);

    EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
    EXPECT_CALL(request, cancel()).Times(0);
    if (succeed) {
      callbacks->onSuccess(request,
                           std::make_unique<Http::ResponseMessageImpl>(Http::ResponseHeaderMapPtr{
                               new Http::TestResponseHeaderMapImpl{{":status", "200"}}}));
    } else {
      callbacks->onFailure(request, Http::AsyncClient::FailureReason::Reset);
    }
    EXPECT_EQ(0, callout_done_count()) << succeed;
    release.reset();
    testing::Mock::VerifyAndClearExpectations(&server_context_.dispatcher_);
  }
}

// Test that the server_initialized lifecycle callback is invoked.
TEST_F(DynamicModuleClusterTest, ServerInitializedCallback) {
  // Capture the PostInit callback registered during cluster construction.
  Server::ServerLifecycleNotifier::StageCallback captured_cb;
  EXPECT_CALL(server_context_.lifecycle_notifier_,
              registerCallback(Server::ServerLifecycleNotifier::Stage::PostInit,
                               An<Server::ServerLifecycleNotifier::StageCallback>()))
      .WillOnce(testing::DoAll(testing::SaveArg<1>(&captured_cb), testing::Return(nullptr)));

  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  // Invoke the captured callback to exercise the server initialized path.
  captured_cb();
}

// Test that the drain_started lifecycle callback is invoked.
TEST_F(DynamicModuleClusterTest, DrainStartedCallback) {
  // Capture the drain callback registered during cluster construction.
  Server::DrainManager::DrainCloseCb captured_drain_cb;
  EXPECT_CALL(server_context_.drain_manager_, addOnDrainCloseCb(Network::DrainDirection::All, _))
      .WillOnce(testing::DoAll(testing::SaveArg<1>(&captured_drain_cb), testing::Return(nullptr)));

  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  // Invoke the captured drain callback to exercise the drain notification path.
  EXPECT_OK(captured_drain_cb(std::chrono::milliseconds(0)));
}

// Test that the shutdown lifecycle callback is invoked with completion.
TEST_F(DynamicModuleClusterTest, ShutdownCallbackWithCompletion) {
  // Capture the shutdown callback registered during cluster construction.
  Server::ServerLifecycleNotifier::StageCallbackWithCompletion captured_shutdown_cb;
  EXPECT_CALL(server_context_.lifecycle_notifier_,
              registerCallback(Server::ServerLifecycleNotifier::Stage::ShutdownExit,
                               An<Server::ServerLifecycleNotifier::StageCallbackWithCompletion>()))
      .WillOnce(
          testing::DoAll(testing::SaveArg<1>(&captured_shutdown_cb), testing::Return(nullptr)));

  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  // Invoke the captured shutdown callback with a completion callback.
  bool completion_called = false;
  captured_shutdown_cb([&completion_called]() { completion_called = true; });
  EXPECT_TRUE(completion_called);
}

TEST_F(DynamicModuleClusterTest, GoDrainAndRetainedShutdown) {
  Server::DrainManager::DrainCloseCb drain;
  EXPECT_CALL(server_context_.drain_manager_, addOnDrainCloseCb(Network::DrainDirection::All, _))
      .WillOnce(testing::DoAll(testing::SaveArg<1>(&drain), Return(nullptr)));
  Server::ServerLifecycleNotifier::StageCallbackWithCompletion shutdown;
  EXPECT_CALL(server_context_.lifecycle_notifier_,
              registerCallback(Server::ServerLifecycleNotifier::Stage::ShutdownExit,
                               An<Server::ServerLifecycleNotifier::StageCallbackWithCompletion>()))
      .WillOnce(testing::DoAll(testing::SaveArg<1>(&shutdown), Return(nullptr)));
  auto module = loadGoClusterTestModule();
  ASSERT_OK(module);
  auto finish = module.value()->getFunctionPointer<void (*)()>("go_cluster_test_finish_shutdown");
  ASSERT_OK(finish);
  auto result = createCluster(
      makeYamlConfigWithClusterConfig("cluster_integration_test", "test", "retain_shutdown"));
  ASSERT_OK(result);

  ASSERT_TRUE(drain);
  EXPECT_LOG_CONTAINS("info", "Go cluster drain started",
                      EXPECT_OK(drain(std::chrono::milliseconds(0))));
  ASSERT_TRUE(shutdown);
  uint32_t completions = 0;
  shutdown([&completions]() { ++completions; });
  EXPECT_EQ(0, completions);
  finish.value()();
  EXPECT_EQ(1, completions);
}

// Test that shutdown completion is still called when the in-module cluster is null.
TEST_F(DynamicModuleClusterTest, ShutdownCallbackAfterClusterDestroy) {
  // Capture the shutdown callback registered during cluster construction.
  Server::ServerLifecycleNotifier::StageCallbackWithCompletion captured_shutdown_cb;
  EXPECT_CALL(server_context_.lifecycle_notifier_,
              registerCallback(Server::ServerLifecycleNotifier::Stage::ShutdownExit,
                               An<Server::ServerLifecycleNotifier::StageCallbackWithCompletion>()))
      .WillOnce(
          testing::DoAll(testing::SaveArg<1>(&captured_shutdown_cb), testing::Return(nullptr)));

  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Destroy the cluster to null out the in-module pointer.
  result->first.reset();

  // Invoke the captured shutdown callback. Since the cluster is destroyed, the completion
  // callback should still be invoked (the else branch).
  bool completion_called = false;
  captured_shutdown_cb([&completion_called]() { completion_called = true; });
  EXPECT_TRUE(completion_called);
}

// Test that all lifecycle callbacks are registered during cluster creation.
TEST_F(DynamicModuleClusterTest, AllLifecycleCallbacksRegistered) {
  // Verify that all three lifecycle callbacks are registered.
  Server::ServerLifecycleNotifier::StageCallback captured_init_cb;
  Server::DrainManager::DrainCloseCb captured_drain_cb;
  Server::ServerLifecycleNotifier::StageCallbackWithCompletion captured_shutdown_cb;

  EXPECT_CALL(server_context_.lifecycle_notifier_,
              registerCallback(Server::ServerLifecycleNotifier::Stage::PostInit,
                               An<Server::ServerLifecycleNotifier::StageCallback>()))
      .WillOnce(testing::DoAll(testing::SaveArg<1>(&captured_init_cb), testing::Return(nullptr)));
  EXPECT_CALL(server_context_.drain_manager_, addOnDrainCloseCb(Network::DrainDirection::All, _))
      .WillOnce(testing::DoAll(testing::SaveArg<1>(&captured_drain_cb), testing::Return(nullptr)));
  EXPECT_CALL(server_context_.lifecycle_notifier_,
              registerCallback(Server::ServerLifecycleNotifier::Stage::ShutdownExit,
                               An<Server::ServerLifecycleNotifier::StageCallbackWithCompletion>()))
      .WillOnce(
          testing::DoAll(testing::SaveArg<1>(&captured_shutdown_cb), testing::Return(nullptr)));

  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  // Invoke all lifecycle callbacks to verify the full lifecycle flow.
  captured_init_cb();
  EXPECT_OK(captured_drain_cb(std::chrono::milliseconds(0)));
  bool completion_called = false;
  captured_shutdown_cb([&completion_called]() { completion_called = true; });
  EXPECT_TRUE(completion_called);
}

// =============================================================================
// Metrics Tests
// =============================================================================

// Test defining and incrementing a scalar counter via the ABI callbacks.
TEST_F(DynamicModuleClusterTest, MetricsDefineAndIncrementCounter) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  unfreezeStatCreation(*config);

  // Define a scalar counter.
  size_t counter_id = 0;
  envoy_dynamic_module_type_module_buffer name = {const_cast<char*>("test_counter"),
                                                  strlen("test_counter")};
  auto define_result = envoy_dynamic_module_callback_cluster_config_define_counter(
      config, name, nullptr, 0, &counter_id);
  EXPECT_EQ(define_result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_GT(counter_id, 0);

  // Increment the counter.
  auto inc_result = envoy_dynamic_module_callback_cluster_config_increment_counter(
      config, counter_id, nullptr, 0, 5);
  EXPECT_EQ(inc_result, envoy_dynamic_module_type_metrics_result_Success);
}

// A resolved handle records against the same stat the id-plus-labels path writes, and records
// without resolving the label tuple again.
TEST_F(DynamicModuleClusterTest, MetricsResolveAndRecordByHandle) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  unfreezeStatCreation(*config);

  envoy_dynamic_module_type_module_buffer label_name = {const_cast<char*>("outcome"),
                                                        strlen("outcome")};
  envoy_dynamic_module_type_module_buffer label_value = {const_cast<char*>("resolved"),
                                                         strlen("resolved")};

  // Counter vec.
  size_t counter_id = 0;
  envoy_dynamic_module_type_module_buffer counter_name = {const_cast<char*>("handle_counter"),
                                                          strlen("handle_counter")};
  ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_cluster_config_define_counter(
                config, counter_name, &label_name, 1, &counter_id));
  envoy_dynamic_module_type_cluster_metric_counter_envoy_ptr counter = nullptr;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_cluster_config_resolve_counter_vec(
                config, counter_id, &label_value, 1, &counter));
  ASSERT_NE(nullptr, counter);
  envoy_dynamic_module_callback_cluster_metric_counter_add(counter, 5);
  // The id path writes the same child, so the two add up on one stat.
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_cluster_config_increment_counter(config, counter_id,
                                                                           &label_value, 1, 3));
  auto counter_stat = server_context_.store_.findCounterByString(
      "dynamicmodulescustom.handle_counter.outcome.resolved");
  ASSERT_TRUE(counter_stat.has_value());
  EXPECT_EQ(8, counter_stat->value());

  // Resolving the same tuple again yields the same child, which is what makes a cached handle
  // equivalent to the id path rather than a second stat.
  envoy_dynamic_module_type_cluster_metric_counter_envoy_ptr counter_again = nullptr;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_cluster_config_resolve_counter_vec(
                config, counter_id, &label_value, 1, &counter_again));
  EXPECT_EQ(counter, counter_again);

  // Gauge vec.
  size_t gauge_id = 0;
  envoy_dynamic_module_type_module_buffer gauge_name = {const_cast<char*>("handle_gauge"),
                                                        strlen("handle_gauge")};
  ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_cluster_config_define_gauge(config, gauge_name,
                                                                      &label_name, 1, &gauge_id));
  envoy_dynamic_module_type_cluster_metric_gauge_envoy_ptr gauge = nullptr;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_cluster_config_resolve_gauge_vec(
                config, gauge_id, &label_value, 1, &gauge));
  ASSERT_NE(nullptr, gauge);
  envoy_dynamic_module_callback_cluster_metric_gauge_set(gauge, 10);
  envoy_dynamic_module_callback_cluster_metric_gauge_add(gauge, 5);
  envoy_dynamic_module_callback_cluster_metric_gauge_sub(gauge, 3);
  auto gauge_stat = server_context_.store_.findGaugeByString(
      "dynamicmodulescustom.handle_gauge.outcome.resolved");
  ASSERT_TRUE(gauge_stat.has_value());
  EXPECT_EQ(12, gauge_stat->value());

  // Histogram vec. The record forwards the value to the resolved child, which the isolated store
  // delivers to sinks, so intercept that to assert the tagged child receives the value.
  size_t histogram_id = 0;
  envoy_dynamic_module_type_module_buffer histogram_name = {const_cast<char*>("handle_histogram"),
                                                            strlen("handle_histogram")};
  ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_cluster_config_define_histogram(
                config, histogram_name, &label_name, 1, &histogram_id));
  envoy_dynamic_module_type_cluster_metric_histogram_envoy_ptr histogram = nullptr;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_cluster_config_resolve_histogram_vec(
                config, histogram_id, &label_value, 1, &histogram));
  ASSERT_NE(nullptr, histogram);
  EXPECT_CALL(server_context_.store_,
              deliverHistogramToSinks(
                  testing::Property(&Stats::Metric::name,
                                    "dynamicmodulescustom.handle_histogram.outcome.resolved"),
                  42));
  envoy_dynamic_module_callback_cluster_metric_histogram_record(histogram, 42);
}

// Resolution rejects an unknown id and a label count that does not match the definition, and the
// record callbacks ignore a null handle rather than dereferencing it.
TEST_F(DynamicModuleClusterTest, MetricsResolveRejectsBadInputAndIgnoresNullHandles) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  unfreezeStatCreation(*config);

  envoy_dynamic_module_type_module_buffer label_name = {const_cast<char*>("outcome"),
                                                        strlen("outcome")};
  envoy_dynamic_module_type_module_buffer label_value = {const_cast<char*>("resolved"),
                                                         strlen("resolved")};
  size_t counter_id = 0;
  envoy_dynamic_module_type_module_buffer counter_name = {const_cast<char*>("arity_counter"),
                                                          strlen("arity_counter")};
  ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_cluster_config_define_counter(
                config, counter_name, &label_name, 1, &counter_id));

  envoy_dynamic_module_type_cluster_metric_counter_envoy_ptr counter = nullptr;
  // Unknown id.
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_cluster_config_resolve_counter_vec(
                config, 999, &label_value, 1, &counter));
  EXPECT_EQ(nullptr, counter);
  // Wrong label count for a counter that declares one label.
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_InvalidLabels,
            envoy_dynamic_module_callback_cluster_config_resolve_counter_vec(config, counter_id,
                                                                             nullptr, 0, &counter));
  EXPECT_EQ(nullptr, counter);

  // A null handle is ignored on every record path.
  envoy_dynamic_module_callback_cluster_metric_counter_add(nullptr, 1);
  envoy_dynamic_module_callback_cluster_metric_gauge_set(nullptr, 1);
  envoy_dynamic_module_callback_cluster_metric_gauge_add(nullptr, 1);
  envoy_dynamic_module_callback_cluster_metric_gauge_sub(nullptr, 1);
  envoy_dynamic_module_callback_cluster_metric_histogram_record(nullptr, 1);
}

// Test defining and using a scalar gauge via the ABI callbacks.
TEST_F(DynamicModuleClusterTest, MetricsDefineAndUseGauge) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  unfreezeStatCreation(*config);

  // Define a scalar gauge.
  size_t gauge_id = 0;
  envoy_dynamic_module_type_module_buffer name = {const_cast<char*>("test_gauge"),
                                                  strlen("test_gauge")};
  auto define_result = envoy_dynamic_module_callback_cluster_config_define_gauge(
      config, name, nullptr, 0, &gauge_id);
  EXPECT_EQ(define_result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_GT(gauge_id, 0);

  // Set, increment, and decrement the gauge.
  EXPECT_EQ(
      envoy_dynamic_module_callback_cluster_config_set_gauge(config, gauge_id, nullptr, 0, 42),
      envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_increment_gauge(config, gauge_id, nullptr,
                                                                         0, 10),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(
      envoy_dynamic_module_callback_cluster_config_decrement_gauge(config, gauge_id, nullptr, 0, 5),
      envoy_dynamic_module_type_metrics_result_Success);
}

// Test defining and recording a scalar histogram via the ABI callbacks.
TEST_F(DynamicModuleClusterTest, MetricsDefineAndRecordHistogram) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  unfreezeStatCreation(*config);

  // Define a scalar histogram.
  size_t histogram_id = 0;
  envoy_dynamic_module_type_module_buffer name = {const_cast<char*>("test_histogram"),
                                                  strlen("test_histogram")};
  auto define_result = envoy_dynamic_module_callback_cluster_config_define_histogram(
      config, name, nullptr, 0, &histogram_id);
  EXPECT_EQ(define_result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_GT(histogram_id, 0);

  // Record a value.
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_record_histogram_value(
                config, histogram_id, nullptr, 0, 100),
            envoy_dynamic_module_type_metrics_result_Success);
}

// Test metric not found errors for invalid IDs.
TEST_F(DynamicModuleClusterTest, MetricsNotFoundForInvalidId) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  unfreezeStatCreation(*config);

  // Increment a counter that was never defined.
  EXPECT_EQ(
      envoy_dynamic_module_callback_cluster_config_increment_counter(config, 999, nullptr, 0, 1),
      envoy_dynamic_module_type_metrics_result_MetricNotFound);

  // Set a gauge that was never defined.
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_set_gauge(config, 999, nullptr, 0, 1),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);

  // Increment a gauge that was never defined.
  EXPECT_EQ(
      envoy_dynamic_module_callback_cluster_config_increment_gauge(config, 999, nullptr, 0, 1),
      envoy_dynamic_module_type_metrics_result_MetricNotFound);

  // Decrement a gauge that was never defined.
  EXPECT_EQ(
      envoy_dynamic_module_callback_cluster_config_decrement_gauge(config, 999, nullptr, 0, 1),
      envoy_dynamic_module_type_metrics_result_MetricNotFound);

  // Record a histogram that was never defined.
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_record_histogram_value(config, 999,
                                                                                nullptr, 0, 1),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
}

// Test defining and using a counter vec with labels.
TEST_F(DynamicModuleClusterTest, MetricsCounterVecWithLabels) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  unfreezeStatCreation(*config);

  // Define a counter vec with two labels.
  size_t counter_id = 0;
  envoy_dynamic_module_type_module_buffer name = {const_cast<char*>("request_count"),
                                                  strlen("request_count")};
  envoy_dynamic_module_type_module_buffer label_names[2] = {
      {const_cast<char*>("region"), strlen("region")},
      {const_cast<char*>("status"), strlen("status")},
  };
  auto define_result = envoy_dynamic_module_callback_cluster_config_define_counter(
      config, name, label_names, 2, &counter_id);
  EXPECT_EQ(define_result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_GT(counter_id, 0);

  // Increment with correct label count.
  envoy_dynamic_module_type_module_buffer label_values[2] = {
      {const_cast<char*>("us-east-1"), strlen("us-east-1")},
      {const_cast<char*>("200"), strlen("200")},
  };
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_increment_counter(config, counter_id,
                                                                           label_values, 2, 1),
            envoy_dynamic_module_type_metrics_result_Success);

  // Increment with wrong label count should fail.
  envoy_dynamic_module_type_module_buffer wrong_label_values[1] = {
      {const_cast<char*>("us-east-1"), strlen("us-east-1")},
  };
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_increment_counter(
                config, counter_id, wrong_label_values, 1, 1),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);

  // Increment with zero labels on a vec metric should fail.
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_increment_counter(config, counter_id,
                                                                           nullptr, 0, 1),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);
}

// Test defining and using a gauge vec with labels.
TEST_F(DynamicModuleClusterTest, MetricsGaugeVecWithLabels) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  unfreezeStatCreation(*config);

  // Define a gauge vec.
  size_t gauge_id = 0;
  envoy_dynamic_module_type_module_buffer name = {const_cast<char*>("active_connections"),
                                                  strlen("active_connections")};
  envoy_dynamic_module_type_module_buffer label_names[1] = {
      {const_cast<char*>("endpoint"), strlen("endpoint")},
  };
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_define_gauge(config, name, label_names, 1,
                                                                      &gauge_id),
            envoy_dynamic_module_type_metrics_result_Success);

  envoy_dynamic_module_type_module_buffer label_values[1] = {
      {const_cast<char*>("10.0.0.1:80"), strlen("10.0.0.1:80")},
  };

  // Set, increment, and decrement the gauge vec.
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_set_gauge(config, gauge_id, label_values,
                                                                   1, 100),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_increment_gauge(config, gauge_id,
                                                                         label_values, 1, 10),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_decrement_gauge(config, gauge_id,
                                                                         label_values, 1, 5),
            envoy_dynamic_module_type_metrics_result_Success);
}

// Test defining and using a histogram vec with labels.
TEST_F(DynamicModuleClusterTest, MetricsHistogramVecWithLabels) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  unfreezeStatCreation(*config);

  // Define a histogram vec.
  size_t histogram_id = 0;
  envoy_dynamic_module_type_module_buffer name = {const_cast<char*>("latency"), strlen("latency")};
  envoy_dynamic_module_type_module_buffer label_names[1] = {
      {const_cast<char*>("method"), strlen("method")},
  };
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_define_histogram(config, name, label_names,
                                                                          1, &histogram_id),
            envoy_dynamic_module_type_metrics_result_Success);

  envoy_dynamic_module_type_module_buffer label_values[1] = {
      {const_cast<char*>("GET"), strlen("GET")},
  };
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_record_histogram_value(
                config, histogram_id, label_values, 1, 42),
            envoy_dynamic_module_type_metrics_result_Success);

  // Wrong label count should fail.
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_record_histogram_value(
                config, histogram_id, nullptr, 0, 42),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);
}

// Test that using a vec metric ID with zero labels returns InvalidLabels.
TEST_F(DynamicModuleClusterTest, MetricsVecScalarIdConflictErrors) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  unfreezeStatCreation(*config);

  envoy_dynamic_module_type_module_buffer label_name = {const_cast<char*>("lbl"), strlen("lbl")};

  // Define a counter vec.
  size_t counter_vec_id = 0;
  envoy_dynamic_module_type_module_buffer counter_name = {const_cast<char*>("cv"), strlen("cv")};
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_define_counter(
                config, counter_name, &label_name, 1, &counter_vec_id),
            envoy_dynamic_module_type_metrics_result_Success);

  // Calling increment_counter with 0 labels on a vec ID returns InvalidLabels.
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_increment_counter(config, counter_vec_id,
                                                                           nullptr, 0, 1),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);

  // Define a gauge vec.
  size_t gauge_vec_id = 0;
  envoy_dynamic_module_type_module_buffer gauge_name = {const_cast<char*>("gv"), strlen("gv")};
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_define_gauge(
                config, gauge_name, &label_name, 1, &gauge_vec_id),
            envoy_dynamic_module_type_metrics_result_Success);

  // Calling set_gauge, increment_gauge, decrement_gauge with 0 labels on a vec ID returns
  // InvalidLabels.
  EXPECT_EQ(
      envoy_dynamic_module_callback_cluster_config_set_gauge(config, gauge_vec_id, nullptr, 0, 1),
      envoy_dynamic_module_type_metrics_result_InvalidLabels);
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_increment_gauge(config, gauge_vec_id,
                                                                         nullptr, 0, 1),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_decrement_gauge(config, gauge_vec_id,
                                                                         nullptr, 0, 1),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);

  // Define a histogram vec.
  size_t hist_vec_id = 0;
  envoy_dynamic_module_type_module_buffer hist_name = {const_cast<char*>("hv"), strlen("hv")};
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_define_histogram(
                config, hist_name, &label_name, 1, &hist_vec_id),
            envoy_dynamic_module_type_metrics_result_Success);

  // Calling record_histogram_value with 0 labels on a vec ID returns InvalidLabels.
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_record_histogram_value(config, hist_vec_id,
                                                                                nullptr, 0, 1),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);
}

// Test that providing wrong number of label values returns InvalidLabels.
TEST_F(DynamicModuleClusterTest, MetricsVecWrongLabelCount) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  unfreezeStatCreation(*config);

  // Define a gauge vec with one label.
  envoy_dynamic_module_type_module_buffer gauge_name = {const_cast<char*>("gwl"), strlen("gwl")};
  envoy_dynamic_module_type_module_buffer label_name = {const_cast<char*>("lbl"), strlen("lbl")};
  size_t gauge_vec_id = 0;
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_define_gauge(
                config, gauge_name, &label_name, 1, &gauge_vec_id),
            envoy_dynamic_module_type_metrics_result_Success);

  // Providing wrong number of label values (2 instead of 1).
  envoy_dynamic_module_type_module_buffer extra_vals[2] = {
      {const_cast<char*>("a"), strlen("a")},
      {const_cast<char*>("b"), strlen("b")},
  };
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_set_gauge(config, gauge_vec_id, extra_vals,
                                                                   2, 50),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_increment_gauge(config, gauge_vec_id,
                                                                         extra_vals, 2, 10),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_decrement_gauge(config, gauge_vec_id,
                                                                         extra_vals, 2, 5),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);

  // Define a histogram vec with one label.
  envoy_dynamic_module_type_module_buffer hist_name = {const_cast<char*>("hwl"), strlen("hwl")};
  size_t hist_vec_id = 0;
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_define_histogram(
                config, hist_name, &label_name, 1, &hist_vec_id),
            envoy_dynamic_module_type_metrics_result_Success);

  // Providing wrong number of label values (2 instead of 1).
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_record_histogram_value(config, hist_vec_id,
                                                                                extra_vals, 2, 42),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);
}

// Test that using non-existent vec IDs with labels returns MetricNotFound.
TEST_F(DynamicModuleClusterTest, MetricsVecNotFoundWithLabels) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  unfreezeStatCreation(*config);

  envoy_dynamic_module_type_module_buffer label_val = {const_cast<char*>("val"), strlen("val")};

  // Using non-existent vec IDs with labels should return MetricNotFound.
  EXPECT_EQ(
      envoy_dynamic_module_callback_cluster_config_increment_counter(config, 999, &label_val, 1, 1),
      envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_set_gauge(config, 999, &label_val, 1, 10),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(
      envoy_dynamic_module_callback_cluster_config_increment_gauge(config, 999, &label_val, 1, 10),
      envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(
      envoy_dynamic_module_callback_cluster_config_decrement_gauge(config, 999, &label_val, 1, 5),
      envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_cluster_config_record_histogram_value(config, 999,
                                                                                &label_val, 1, 42),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
}

// =============================================================================
// Cluster LB Context ABI Callback Tests
// =============================================================================

// Test compute_hash_key with a valid hash.
TEST_F(DynamicModuleClusterTest, LbContextComputeHashKey) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, computeHashKey()).WillByDefault(Return(std::optional<uint64_t>(12345)));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  uint64_t hash = 0;
  EXPECT_TRUE(
      envoy_dynamic_module_callback_cluster_lb_context_compute_hash_key(context_ptr, &hash));
  EXPECT_EQ(12345, hash);
}

// Test compute_hash_key when no hash is available.
TEST_F(DynamicModuleClusterTest, LbContextComputeHashKeyNoHash) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, computeHashKey()).WillByDefault(Return(std::nullopt));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  uint64_t hash = 0;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_cluster_lb_context_compute_hash_key(context_ptr, &hash));
}

// Test compute_hash_key with nullptr context.
TEST_F(DynamicModuleClusterTest, LbContextComputeHashKeyNullContext) {
  uint64_t hash = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_compute_hash_key(nullptr, &hash));
}

// Test compute_hash_key with nullptr output.
TEST_F(DynamicModuleClusterTest, LbContextComputeHashKeyNullOutput) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  EXPECT_FALSE(
      envoy_dynamic_module_callback_cluster_lb_context_compute_hash_key(context_ptr, nullptr));
}

// Test get_downstream_headers_size with headers.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamHeadersSize) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  Http::TestRequestHeaderMapImpl headers{{":method", "GET"}, {"x-test", "value"}};
  ON_CALL(context, downstreamHeaders()).WillByDefault(Return(&headers));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  EXPECT_EQ(
      2, envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers_size(context_ptr));
}

// Test get_downstream_headers_size with no headers.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamHeadersSizeNoHeaders) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, downstreamHeaders()).WillByDefault(Return(nullptr));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  EXPECT_EQ(
      0, envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers_size(context_ptr));
}

// Test get_downstream_headers_size with nullptr context.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamHeadersSizeNullContext) {
  EXPECT_EQ(0,
            envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers_size(nullptr));
}

// Test get_downstream_headers retrieves all headers.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamHeaders) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  Http::TestRequestHeaderMapImpl headers{{":method", "GET"}, {"x-test", "value"}};
  ON_CALL(context, downstreamHeaders()).WillByDefault(Return(&headers));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  size_t size =
      envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers_size(context_ptr);
  ASSERT_EQ(2, size);

  std::vector<envoy_dynamic_module_type_envoy_http_header> result(size);
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers(
      context_ptr, result.data()));

  EXPECT_EQ(":method", absl::string_view(result[0].key_ptr, result[0].key_length));
  EXPECT_EQ("GET", absl::string_view(result[0].value_ptr, result[0].value_length));
  EXPECT_EQ("x-test", absl::string_view(result[1].key_ptr, result[1].key_length));
  EXPECT_EQ("value", absl::string_view(result[1].value_ptr, result[1].value_length));
}

// Test get_downstream_headers with no headers available.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamHeadersNoHeaders) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, downstreamHeaders()).WillByDefault(Return(nullptr));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  envoy_dynamic_module_type_envoy_http_header result;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers(context_ptr,
                                                                                       &result));
}

// Test get_downstream_headers with nullptr context.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamHeadersNullContext) {
  envoy_dynamic_module_type_envoy_http_header result;
  EXPECT_FALSE(
      envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers(nullptr, &result));
}

// Test get_downstream_headers with nullptr result.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamHeadersNullResult) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers(context_ptr,
                                                                                       nullptr));
}

// Test get_downstream_header by key.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamHeader) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  Http::TestRequestHeaderMapImpl headers{{"x-custom", "val1"}};
  ON_CALL(context, downstreamHeaders()).WillByDefault(Return(&headers));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "x-custom";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result_buf;
  size_t total_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_downstream_header(
      context_ptr, key_buf, &result_buf, 0, &total_size));
  EXPECT_EQ("val1", absl::string_view(result_buf.ptr, result_buf.length));
  EXPECT_EQ(1, total_size);
}

// Test get_downstream_header with index out of bounds.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamHeaderOutOfBounds) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  Http::TestRequestHeaderMapImpl headers{{"x-custom", "val1"}};
  ON_CALL(context, downstreamHeaders()).WillByDefault(Return(&headers));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "x-custom";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result_buf;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_downstream_header(
      context_ptr, key_buf, &result_buf, 1, nullptr));
}

// Test get_downstream_header with nonexistent key.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamHeaderNotFound) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  Http::TestRequestHeaderMapImpl headers{{"x-custom", "val1"}};
  ON_CALL(context, downstreamHeaders()).WillByDefault(Return(&headers));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "x-missing";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result_buf;
  size_t total_size = 999;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_downstream_header(
      context_ptr, key_buf, &result_buf, 0, &total_size));
  EXPECT_EQ(0, total_size);
}

// Test get_downstream_header with nullptr context.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamHeaderNullContext) {
  std::string key = "x-custom";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result_buf;
  size_t total_size = 999;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_downstream_header(
      nullptr, key_buf, &result_buf, 0, &total_size));
  EXPECT_EQ(0, total_size);
  EXPECT_EQ(nullptr, result_buf.ptr);
}

// Test get_downstream_header with no headers.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamHeaderNoHeaders) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, downstreamHeaders()).WillByDefault(Return(nullptr));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "x-custom";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result_buf;
  size_t total_size = 999;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_downstream_header(
      context_ptr, key_buf, &result_buf, 0, &total_size));
  EXPECT_EQ(0, total_size);
}

// Test get_host_selection_retry_count.
TEST_F(DynamicModuleClusterTest, LbContextGetHostSelectionRetryCount) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, hostSelectionRetryCount()).WillByDefault(Return(3));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  EXPECT_EQ(3, envoy_dynamic_module_callback_cluster_lb_context_get_host_selection_retry_count(
                   context_ptr));
}

// Test get_host_selection_retry_count with nullptr context.
TEST_F(DynamicModuleClusterTest, LbContextGetHostSelectionRetryCountNullContext) {
  EXPECT_EQ(
      0, envoy_dynamic_module_callback_cluster_lb_context_get_host_selection_retry_count(nullptr));
}

// Test should_select_another_host.
TEST_F(DynamicModuleClusterTest, LbContextShouldSelectAnotherHost) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 2}, hosts));

  auto& talb = result->second;
  EXPECT_OK(talb->initialize());
  auto lb_factory = talb->factory();
  auto lb = lb_factory->create({cluster->prioritySet()});
  auto* dm_lb = dynamic_cast<DynamicModuleLoadBalancer*>(lb.get());
  ASSERT_NE(nullptr, dm_lb);

  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, shouldSelectAnotherHost(_)).WillByDefault(Return(true));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);

  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_should_select_another_host(
      dm_lb, context_ptr, 0, 0));
}

// Test should_select_another_host returns false.
TEST_F(DynamicModuleClusterTest, LbContextShouldSelectAnotherHostReturnsFalse) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts));

  auto& talb = result->second;
  EXPECT_OK(talb->initialize());
  auto lb_factory = talb->factory();
  auto lb = lb_factory->create({cluster->prioritySet()});
  auto* dm_lb = dynamic_cast<DynamicModuleLoadBalancer*>(lb.get());
  ASSERT_NE(nullptr, dm_lb);

  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, shouldSelectAnotherHost(_)).WillByDefault(Return(false));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);

  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_should_select_another_host(
      dm_lb, context_ptr, 0, 0));
}

// Test should_select_another_host with invalid priority and index.
TEST_F(DynamicModuleClusterTest, LbContextShouldSelectAnotherHostInvalidArgs) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts));

  auto& talb = result->second;
  EXPECT_OK(talb->initialize());
  auto lb_factory = talb->factory();
  auto lb = lb_factory->create({cluster->prioritySet()});
  auto* dm_lb = dynamic_cast<DynamicModuleLoadBalancer*>(lb.get());
  ASSERT_NE(nullptr, dm_lb);

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);

  // Invalid priority.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_should_select_another_host(
      dm_lb, context_ptr, 99, 0));
  // Invalid index.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_should_select_another_host(
      dm_lb, context_ptr, 0, 99));
}

// Test should_select_another_host with nullptr context.
TEST_F(DynamicModuleClusterTest, LbContextShouldSelectAnotherHostNullContext) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto& talb = result->second;
  EXPECT_OK(talb->initialize());
  auto lb_factory = talb->factory();
  NiceMock<Upstream::MockPrioritySet> mock_ps;
  auto lb = lb_factory->create({mock_ps});
  auto* dm_lb = dynamic_cast<DynamicModuleLoadBalancer*>(lb.get());
  ASSERT_NE(nullptr, dm_lb);

  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_should_select_another_host(
      dm_lb, nullptr, 0, 0));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_should_select_another_host(
      nullptr, nullptr, 0, 0));
}

// Test get_override_host with an override set.
TEST_F(DynamicModuleClusterTest, LbContextGetOverrideHostPresent) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  Upstream::LoadBalancerContext::OverrideHost override_host{"10.0.0.1:8080", true};
  ON_CALL(context, overrideHostToSelect())
      .WillByDefault(
          Return(OptRef<const Upstream::LoadBalancerContext::OverrideHost>(override_host)));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  envoy_dynamic_module_type_envoy_buffer address;
  bool strict = false;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_override_host(
      context_ptr, &address, &strict));
  EXPECT_EQ("10.0.0.1:8080", absl::string_view(address.ptr, address.length));
  EXPECT_TRUE(strict);
}

// Test get_override_host non-strict.
TEST_F(DynamicModuleClusterTest, LbContextGetOverrideHostNonStrict) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  Upstream::LoadBalancerContext::OverrideHost override_host{"10.0.0.2:9090", false};
  ON_CALL(context, overrideHostToSelect())
      .WillByDefault(
          Return(OptRef<const Upstream::LoadBalancerContext::OverrideHost>(override_host)));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  envoy_dynamic_module_type_envoy_buffer address;
  bool strict = true;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_override_host(
      context_ptr, &address, &strict));
  EXPECT_EQ("10.0.0.2:9090", absl::string_view(address.ptr, address.length));
  EXPECT_FALSE(strict);
}

// Test get_override_host when not set.
TEST_F(DynamicModuleClusterTest, LbContextGetOverrideHostNotSet) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, overrideHostToSelect())
      .WillByDefault(Return(OptRef<const Upstream::LoadBalancerContext::OverrideHost>()));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  envoy_dynamic_module_type_envoy_buffer address;
  bool strict = false;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_override_host(
      context_ptr, &address, &strict));
}

// Test get_override_host with nullptr context.
TEST_F(DynamicModuleClusterTest, LbContextGetOverrideHostNullContext) {
  envoy_dynamic_module_type_envoy_buffer address;
  bool strict = false;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_override_host(nullptr, &address,
                                                                                  &strict));
}

// Test get_override_host with nullptr outputs.
TEST_F(DynamicModuleClusterTest, LbContextGetOverrideHostNullOutputs) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  // Null address.
  bool strict = false;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_override_host(
      context_ptr, nullptr, &strict));
  // Null strict.
  envoy_dynamic_module_type_envoy_buffer address;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_override_host(
      context_ptr, &address, nullptr));
}

// Test get_downstream_connection_sni with SNI available.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamConnectionSni) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<Network::MockConnection> connection;
  ON_CALL(context, downstreamConnection()).WillByDefault(Return(&connection));
  ON_CALL(connection, requestedServerName()).WillByDefault(Return("example.com"));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_downstream_connection_sni(
      context_ptr, &result));
  EXPECT_EQ("example.com", absl::string_view(result.ptr, result.length));
}

// Test get_downstream_connection_sni with empty SNI.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamConnectionSniEmpty) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<Network::MockConnection> connection;
  ON_CALL(context, downstreamConnection()).WillByDefault(Return(&connection));
  ON_CALL(connection, requestedServerName()).WillByDefault(Return(""));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_downstream_connection_sni(
      context_ptr, &result));
}

// Test get_downstream_connection_sni with no downstream connection.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamConnectionSniNoConnection) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, downstreamConnection()).WillByDefault(Return(nullptr));

  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_downstream_connection_sni(
      context_ptr, &result));
}

// Test get_downstream_connection_sni with nullptr context.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamConnectionSniNullContext) {
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_downstream_connection_sni(
      nullptr, &result));
}

// Test get_downstream_connection_sni with nullptr result buffer.
TEST_F(DynamicModuleClusterTest, LbContextGetDownstreamConnectionSniNullResult) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_downstream_connection_sni(
      context_ptr, nullptr));
}

namespace {

// A filter state object that does not support serializeAsString — used to exercise the typed-get
// "object does not support serialization" failure branch.
class UnserializableFilterStateObject : public StreamInfo::FilterState::Object {};

} // namespace

// ObjectFactory used by the typed set_filter_state tests: the cluster writes through this factory
// via envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_typed. It returns nullptr
// for "BAD_VALUE" to exercise the factory-failure branch.
class ClusterTestTypedObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return "envoy.test.cluster_set_typed_object"; }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    if (data == "BAD_VALUE") {
      return nullptr;
    }
    return std::make_unique<Router::StringAccessorImpl>(data);
  }
};

REGISTER_FACTORY(ClusterTestTypedObjectFactory, StreamInfo::FilterState::ObjectFactory);

// Test get_filter_state_bytes with nullptr context.
TEST_F(DynamicModuleClusterTest, LbContextGetFilterStateBytesNullContext) {
  std::string key = "k";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes(
      nullptr, key_buf, &result));
}

// Test get_filter_state_bytes with nullptr result.
TEST_F(DynamicModuleClusterTest, LbContextGetFilterStateBytesNullResult) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "k";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes(
      context_ptr, key_buf, nullptr));
}

// Test get_filter_state_bytes when the request has no stream info.
TEST_F(DynamicModuleClusterTest, LbContextGetFilterStateBytesNoStreamInfo) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(nullptr));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "k";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes(
      context_ptr, key_buf, &result));
}

// Test get_filter_state_bytes when the key is not present.
TEST_F(DynamicModuleClusterTest, LbContextGetFilterStateBytesNotFound) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "missing";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes(
      context_ptr, key_buf, &result));
}

// Test get_filter_state_bytes happy path: producer stored a StringAccessor; cluster reads it.
TEST_F(DynamicModuleClusterTest, LbContextGetFilterStateBytesFound) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.filter_state_->setData("k", std::make_unique<Router::StringAccessorImpl>("v"));
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "k";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes(
      context_ptr, key_buf, &result));
  EXPECT_EQ("v", absl::string_view(result.ptr, result.length));
}

// Test get_filter_state_typed with nullptr context.
TEST_F(DynamicModuleClusterTest, LbContextGetFilterStateTypedNullContext) {
  std::string key = "k";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
      nullptr, key_buf, &result));
}

// Test get_filter_state_typed with nullptr result.
TEST_F(DynamicModuleClusterTest, LbContextGetFilterStateTypedNullResult) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "k";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
      context_ptr, key_buf, nullptr));
}

// Test get_filter_state_typed when the request has no stream info.
TEST_F(DynamicModuleClusterTest, LbContextGetFilterStateTypedNoStreamInfo) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(nullptr));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "k";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
      context_ptr, key_buf, &result));
}

// Test get_filter_state_typed when the key is not present.
TEST_F(DynamicModuleClusterTest, LbContextGetFilterStateTypedNotFound) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "missing";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
      context_ptr, key_buf, &result));
}

// Test get_filter_state_typed when the stored object does not support serialization.
TEST_F(DynamicModuleClusterTest, LbContextGetFilterStateTypedNotSerializable) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.filter_state_->setData("k", std::make_unique<UnserializableFilterStateObject>());
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "k";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
      context_ptr, key_buf, &result));
}

// Test get_filter_state_typed happy path: producer stored a serializable object; cluster reads it.
TEST_F(DynamicModuleClusterTest, LbContextGetFilterStateTypedFound) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.filter_state_->setData("k", std::make_unique<Router::StringAccessorImpl>("typed-v"));
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "k";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
      context_ptr, key_buf, &result));
  EXPECT_EQ("typed-v", absl::string_view(result.ptr, result.length));
}

// The typed getter keeps every serialized value alive for the whole host selection callback so a
// module can hold several views at once, and the scope guard clears them when the outermost
// callback returns.
TEST_F(DynamicModuleClusterTest, LbContextGetFilterStateTypedConsecutiveGettersStayValid) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.filter_state_->setData("k1",
                                     std::make_unique<Router::StringAccessorImpl>("value-one"));
  stream_info.filter_state_->setData("k2",
                                     std::make_unique<Router::StringAccessorImpl>("value-two"));
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);

  std::string key1 = "k1";
  std::string key2 = "k2";
  envoy_dynamic_module_type_module_buffer key1_buf = {key1.data(), key1.size()};
  envoy_dynamic_module_type_module_buffer key2_buf = {key2.data(), key2.size()};
  envoy_dynamic_module_type_envoy_buffer result1;
  envoy_dynamic_module_type_envoy_buffer result2;
  {
    ClusterLbFilterStateScratchGuard guard;
    EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
        context_ptr, key1_buf, &result1));
    EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
        context_ptr, key2_buf, &result2));
    // The first view is not clobbered by the second call.
    EXPECT_EQ("value-one", absl::string_view(result1.ptr, result1.length));
    EXPECT_EQ("value-two", absl::string_view(result2.ptr, result2.length));
    EXPECT_EQ(2U, clusterLbFilterStateScratchSizeForTest());
  }
  EXPECT_EQ(0U, clusterLbFilterStateScratchSizeForTest());
}

// A nested guard keeps the outer scratch, and only the outermost guard clears it.
TEST_F(DynamicModuleClusterTest, LbContextGetFilterStateTypedNestedGuardClearsAtOutermost) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.filter_state_->setData("k1",
                                     std::make_unique<Router::StringAccessorImpl>("value-one"));
  stream_info.filter_state_->setData("k2",
                                     std::make_unique<Router::StringAccessorImpl>("value-two"));
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);

  std::string key1 = "k1";
  std::string key2 = "k2";
  envoy_dynamic_module_type_module_buffer key1_buf = {key1.data(), key1.size()};
  envoy_dynamic_module_type_module_buffer key2_buf = {key2.data(), key2.size()};
  envoy_dynamic_module_type_envoy_buffer result;
  {
    ClusterLbFilterStateScratchGuard outer;
    EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
        context_ptr, key1_buf, &result));
    {
      ClusterLbFilterStateScratchGuard inner;
      EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
          context_ptr, key2_buf, &result));
      EXPECT_EQ(2U, clusterLbFilterStateScratchSizeForTest());
    }
    // A nested guard does not clear the scratch.
    EXPECT_EQ(2U, clusterLbFilterStateScratchSizeForTest());
  }
  // The outermost guard clears the scratch.
  EXPECT_EQ(0U, clusterLbFilterStateScratchSizeForTest());
}

// Test set_filter_state_bytes with nullptr context.
TEST_F(DynamicModuleClusterTest, LbContextSetFilterStateBytesNullContext) {
  std::string key = "k";
  std::string value = "v";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_bytes(
      nullptr, key_buf, value_buf));
}

// Test set_filter_state_bytes when the request has no stream info.
TEST_F(DynamicModuleClusterTest, LbContextSetFilterStateBytesNoStreamInfo) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(nullptr));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "k";
  std::string value = "v";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_bytes(
      context_ptr, key_buf, value_buf));
}

// Test set_filter_state_bytes happy path: the value is stored and readable via the bytes getter.
TEST_F(DynamicModuleClusterTest, LbContextSetFilterStateBytes) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "k";
  std::string value = "v";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_bytes(
      context_ptr, key_buf, value_buf));

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes(
      context_ptr, key_buf, &result));
  EXPECT_EQ("v", absl::string_view(result.ptr, result.length));
}

// Test set_filter_state_typed with nullptr context.
TEST_F(DynamicModuleClusterTest, LbContextSetFilterStateTypedNullContext) {
  std::string key = "envoy.test.cluster_set_typed_object";
  std::string value = "v";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_typed(
      nullptr, key_buf, value_buf));
}

// Test set_filter_state_typed when the request has no stream info.
TEST_F(DynamicModuleClusterTest, LbContextSetFilterStateTypedNoStreamInfo) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(nullptr));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "envoy.test.cluster_set_typed_object";
  std::string value = "v";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_typed(
      context_ptr, key_buf, value_buf));
}

// Test set_filter_state_typed when no ObjectFactory is registered for the key.
TEST_F(DynamicModuleClusterTest, LbContextSetFilterStateTypedNoFactory) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "nonexistent.factory.key";
  std::string value = "v";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_typed(
      context_ptr, key_buf, value_buf));
}

// Test set_filter_state_typed when the factory rejects the value.
TEST_F(DynamicModuleClusterTest, LbContextSetFilterStateTypedBadValue) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "envoy.test.cluster_set_typed_object";
  std::string value = "BAD_VALUE";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_typed(
      context_ptr, key_buf, value_buf));
}

// Test set_filter_state_typed happy path: the value is stored via the factory and readable via
// the typed getter.
TEST_F(DynamicModuleClusterTest, LbContextSetFilterStateTyped) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string key = "envoy.test.cluster_set_typed_object";
  std::string value = "typed-v";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_typed(
      context_ptr, key_buf, value_buf));

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
      context_ptr, key_buf, &result));
  EXPECT_EQ("typed-v", absl::string_view(result.ptr, result.length));
}

// Test get_host_stat reads counters and gauges from the host's HostStats.
TEST_F(DynamicModuleClusterTest, LbContextGetHostStat) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);

  NiceMock<Upstream::MockHost> host;
  ON_CALL(host, stats()).WillByDefault(testing::ReturnRef(host.stats_));
  for (int i = 0; i < 42; ++i) {
    Upstream::HostUtility::chargeRequestIssued(host);
  }
  host.stats_.rq_active_.set(7);
  host.stats_.cx_active_.add(3);
  auto* host_ptr = static_cast<envoy_dynamic_module_type_cluster_host_envoy_ptr>(&host);

  EXPECT_EQ(7, envoy_dynamic_module_callback_cluster_lb_context_get_host_stat(
                   context_ptr, host_ptr, envoy_dynamic_module_type_host_stat_RqActive));
  EXPECT_EQ(3, envoy_dynamic_module_callback_cluster_lb_context_get_host_stat(
                   context_ptr, host_ptr, envoy_dynamic_module_type_host_stat_CxActive));
  EXPECT_EQ(42, envoy_dynamic_module_callback_cluster_lb_context_get_host_stat(
                    context_ptr, host_ptr, envoy_dynamic_module_type_host_stat_RqTotal));

  // Other counters/gauges weren't touched; they should read as 0.
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_context_get_host_stat(
                   context_ptr, host_ptr, envoy_dynamic_module_type_host_stat_RqError));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_context_get_host_stat(
                   context_ptr, host_ptr, envoy_dynamic_module_type_host_stat_CxConnectFail));
}

// Test get_host_stat with nullptr context or host returns 0.
TEST_F(DynamicModuleClusterTest, LbContextGetHostStatNullPointers) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);

  NiceMock<Upstream::MockHost> host;
  auto* host_ptr = static_cast<envoy_dynamic_module_type_cluster_host_envoy_ptr>(&host);

  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_context_get_host_stat(
                   nullptr, host_ptr, envoy_dynamic_module_type_host_stat_RqActive));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_context_get_host_stat(
                   context_ptr, nullptr, envoy_dynamic_module_type_host_stat_RqActive));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_context_get_host_stat(
                   nullptr, nullptr, envoy_dynamic_module_type_host_stat_RqActive));
}

// Test that the index-based `get_host_stat` maps each stat enum to the matching `HostStats` field.
TEST_F(DynamicModuleClusterTest, LbGetHostStatReadsValues) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts));
  ASSERT_EQ(1, hosts.size());

  // Distinct values per field so a mismatched enum mapping is caught.
  auto& stats = hosts[0]->stats();
  stats.cx_connect_fail_.add(1);
  stats.cx_total_.add(2);
  for (int i = 0; i < 3; ++i) {
    Upstream::HostUtility::chargeRequestError(*hosts[0]);
  }
  for (int i = 0; i < 4; ++i) {
    Upstream::HostUtility::chargeRequestSuccess(*hosts[0]);
  }
  stats.rq_timeout_.add(5);
  for (int i = 0; i < 6; ++i) {
    Upstream::HostUtility::chargeRequestIssued(*hosts[0]);
  }
  stats.cx_active_.add(7);
  stats.rq_active_.set(8);

  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   lb_ptr, 0, 0, envoy_dynamic_module_type_host_stat_CxConnectFail));
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   lb_ptr, 0, 0, envoy_dynamic_module_type_host_stat_CxTotal));
  EXPECT_EQ(3, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   lb_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqError));
  EXPECT_EQ(4, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   lb_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqSuccess));
  EXPECT_EQ(5, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   lb_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqTimeout));
  EXPECT_EQ(6, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   lb_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqTotal));
  EXPECT_EQ(7, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   lb_ptr, 0, 0, envoy_dynamic_module_type_host_stat_CxActive));
  EXPECT_EQ(8, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                   lb_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqActive));
}

// Test set_dynamic_metadata_number with nullptr context returns false.
TEST_F(DynamicModuleClusterTest, LbContextSetDynamicMetadataNumberNullContext) {
  std::string ns = "n";
  std::string key = "k";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns.data(), ns.size()};
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_number(
      nullptr, ns_buf, key_buf, 1.0));
}

// Test set_dynamic_metadata_number when the request has no stream info.
TEST_F(DynamicModuleClusterTest, LbContextSetDynamicMetadataNumberNoStreamInfo) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(nullptr));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string ns = "n";
  std::string key = "k";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns.data(), ns.size()};
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_number(
      context_ptr, ns_buf, key_buf, 1.0));
}

// Test set_dynamic_metadata_number happy path: the number lands on the request's stream info.
TEST_F(DynamicModuleClusterTest, LbContextSetDynamicMetadataNumber) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  ON_CALL(stream_info, setDynamicMetadata(_, _))
      .WillByDefault([&](const std::string& name, const Protobuf::Struct& value) {
        (*stream_info.metadata_.mutable_filter_metadata())[name].MergeFrom(value);
      });
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string ns = "dynamic_modules.test";
  std::string key = "number_key";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns.data(), ns.size()};
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_number(
      context_ptr, ns_buf, key_buf, 42.0));
  const auto& fields = stream_info.metadata_.filter_metadata().at(ns).fields();
  EXPECT_THAT(fields, Contains(IsStructNumber(key, 42.0)));
}

// Test set_dynamic_metadata_string with nullptr context returns false.
TEST_F(DynamicModuleClusterTest, LbContextSetDynamicMetadataStringNullContext) {
  std::string ns = "n";
  std::string key = "k";
  std::string value = "v";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns.data(), ns.size()};
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string(
      nullptr, ns_buf, key_buf, value_buf));
}

// Test set_dynamic_metadata_string when the request has no stream info.
TEST_F(DynamicModuleClusterTest, LbContextSetDynamicMetadataStringNoStreamInfo) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(nullptr));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string ns = "n";
  std::string key = "k";
  std::string value = "v";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns.data(), ns.size()};
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string(
      context_ptr, ns_buf, key_buf, value_buf));
}

// Test set_dynamic_metadata_string happy path: the string lands on the request's stream info.
TEST_F(DynamicModuleClusterTest, LbContextSetDynamicMetadataString) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  ON_CALL(stream_info, setDynamicMetadata(_, _))
      .WillByDefault([&](const std::string& name, const Protobuf::Struct& value) {
        (*stream_info.metadata_.mutable_filter_metadata())[name].MergeFrom(value);
      });
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string ns = "dynamic_modules.test";
  std::string key = "string_key";
  std::string value = "test_value";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns.data(), ns.size()};
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string(
      context_ptr, ns_buf, key_buf, value_buf));
  const auto& fields = stream_info.metadata_.filter_metadata().at(ns).fields();
  EXPECT_THAT(fields, Contains(IsStructString(key, "test_value")));
}

// The batch setter resolves the namespace and merges once for many keys.
TEST_F(DynamicModuleClusterTest, LbContextSetDynamicMetadataStringBatch) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  size_t set_calls = 0;
  ON_CALL(stream_info, setDynamicMetadata(_, _))
      .WillByDefault([&](const std::string& name, const Protobuf::Struct& value) {
        set_calls++;
        (*stream_info.metadata_.mutable_filter_metadata())[name].MergeFrom(value);
      });
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);

  std::string ns = "dynamic_modules.test";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns.data(), ns.size()};
  std::string k1 = "l1_decision";
  std::string v1 = "resolved";
  std::string k2 = "l2_selector";
  std::string v2 = "dicer";
  const envoy_dynamic_module_type_module_key_value_pair entries[2] = {
      {k1.data(), k1.size(), v1.data(), v1.size()},
      {k2.data(), k2.size(), v2.data(), v2.size()},
  };
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string_batch(
      context_ptr, ns_buf, entries, 2));

  // One merge for both keys, not one per key.
  EXPECT_EQ(1, set_calls);
  const auto& fields = stream_info.metadata_.filter_metadata().at(ns).fields();
  EXPECT_THAT(fields, Contains(IsStructString(k1, "resolved")));
  EXPECT_THAT(fields, Contains(IsStructString(k2, "dicer")));

  // A later entry in the same call wins.
  std::string v1b = "park";
  const envoy_dynamic_module_type_module_key_value_pair dupes[2] = {
      {k1.data(), k1.size(), v1.data(), v1.size()},
      {k1.data(), k1.size(), v1b.data(), v1b.size()},
  };
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string_batch(
      context_ptr, ns_buf, dupes, 2));
  EXPECT_THAT(stream_info.metadata_.filter_metadata().at(ns).fields(),
              Contains(IsStructString(k1, "park")));

  // The merge leaves keys the second batch did not mention intact.
  EXPECT_THAT(stream_info.metadata_.filter_metadata().at(ns).fields(),
              Contains(IsStructString(k2, "dicer")));
}

// An empty batch must not create the namespace, and a missing context or stream info fails.
TEST_F(DynamicModuleClusterTest, LbContextSetDynamicMetadataStringBatchEdgeCases) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  size_t set_calls = 0;
  ON_CALL(stream_info, setDynamicMetadata(_, _))
      .WillByDefault([&](const std::string&, const Protobuf::Struct&) { set_calls++; });
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);

  std::string ns = "dynamic_modules.test";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns.data(), ns.size()};

  // An empty batch reports success and touches nothing, so the namespace stays absent.
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string_batch(
      context_ptr, ns_buf, nullptr, 0));
  EXPECT_EQ(0, set_calls);
  EXPECT_EQ(0, stream_info.metadata_.filter_metadata().count(ns));

  // A null context is rejected rather than dereferenced.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string_batch(
      nullptr, ns_buf, nullptr, 0));

  // A request with no stream info fails instead of writing nowhere.
  NiceMock<Upstream::MockLoadBalancerContext> no_info_context;
  ON_CALL(no_info_context, requestStreamInfo()).WillByDefault(Return(nullptr));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string_batch(
      static_cast<Upstream::LoadBalancerContext*>(&no_info_context), ns_buf, nullptr, 0));
}

// The struct setter merges a serialized google.protobuf.Struct into the namespace and treats an
// empty struct as a no-op. A buffer that does not parse and a missing context or stream info fail.
TEST_F(DynamicModuleClusterTest, LbContextSetDynamicMetadataStruct) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string ns = "dynamic_modules.test";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns.data(), ns.size()};
  // Only the non-empty struct that parses reaches the stream info.
  EXPECT_CALL(stream_info, setDynamicMetadata(ns, _));

  Protobuf::Struct value;
  (*value.mutable_fields())["key"].set_string_value("value");
  std::string serialized;
  ASSERT_TRUE(value.SerializeToString(&serialized));
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_struct(
      context_ptr, ns_buf, {serialized.data(), serialized.size()}));
  EXPECT_THAT(stream_info.metadata_.filter_metadata().at(ns).fields(),
              Contains(IsStructString("key", "value")));

  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_struct(
      context_ptr, {"empty.ns", 8}, {nullptr, 0}));
  EXPECT_FALSE(stream_info.metadata_.filter_metadata().contains("empty.ns"));

  const std::string invalid = serialized + '\x0f';
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_struct(
      context_ptr, ns_buf, {invalid.data(), invalid.size()}));

  // A null pointer with a non-zero length violates the ABI contract and is rejected.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_struct(
      context_ptr, ns_buf, {nullptr, 8}));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_struct(
      context_ptr, {nullptr, 8}, {serialized.data(), serialized.size()}));

  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_struct(
      nullptr, ns_buf, {serialized.data(), serialized.size()}));
  NiceMock<Upstream::MockLoadBalancerContext> no_info_context;
  ON_CALL(no_info_context, requestStreamInfo()).WillByDefault(Return(nullptr));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_struct(
      static_cast<Upstream::LoadBalancerContext*>(&no_info_context), ns_buf,
      {serialized.data(), serialized.size()}));
}

// The typed setter sets the typed metadata of the namespace from a serialized
// google.protobuf.Any. An Any without a type URL, a buffer that does not parse and a missing
// context or stream info fail.
TEST_F(DynamicModuleClusterTest, LbContextSetDynamicTypedMetadata) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::string ns = "dynamic_modules.test";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns.data(), ns.size()};

  Protobuf::StringValue payload;
  payload.set_value("hello");
  Protobuf::Any any;
  ASSERT_TRUE(any.PackFrom(payload));
  std::string serialized;
  ASSERT_TRUE(any.SerializeToString(&serialized));
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_typed_metadata(
      context_ptr, ns_buf, {serialized.data(), serialized.size()}));
  Protobuf::StringValue unpacked;
  ASSERT_TRUE(stream_info.metadata_.typed_filter_metadata().at(ns).UnpackTo(&unpacked));
  EXPECT_EQ("hello", unpacked.value());

  const std::string invalid = serialized + '\x0f';
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_typed_metadata(
      context_ptr, ns_buf, {nullptr, 0}));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_typed_metadata(
      context_ptr, ns_buf, {invalid.data(), invalid.size()}));

  // A null pointer with a non-zero length violates the ABI contract and is rejected.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_typed_metadata(
      context_ptr, ns_buf, {nullptr, 8}));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_typed_metadata(
      context_ptr, {nullptr, 8}, {serialized.data(), serialized.size()}));

  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_typed_metadata(
      nullptr, ns_buf, {serialized.data(), serialized.size()}));
  NiceMock<Upstream::MockLoadBalancerContext> no_info_context;
  ON_CALL(no_info_context, requestStreamInfo()).WillByDefault(Return(nullptr));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_typed_metadata(
      static_cast<Upstream::LoadBalancerContext*>(&no_info_context), ns_buf,
      {serialized.data(), serialized.size()}));
}

// =================================================================================================
// Async Host Selection Tests
// =================================================================================================

// Test DynamicModuleAsyncHostSelectionHandle cancel sets the selection's cancellation flag.
TEST_F(DynamicModuleClusterTest, AsyncHostSelectionHandleCancel) {
  auto* dummy_async_handle =
      reinterpret_cast<envoy_dynamic_module_type_cluster_lb_async_handle_module_ptr>(0xCAFE);
  auto* dummy_lb = reinterpret_cast<envoy_dynamic_module_type_cluster_lb_module_ptr>(0xBEEF);

  auto cancelled = std::make_shared<std::atomic<bool>>(false);
  DynamicModuleAsyncHostSelectionHandle handle(dummy_async_handle, dummy_lb, nullptr, cancelled);
  handle.cancel();
  EXPECT_TRUE(cancelled->load());
}

// Test async host selection complete callback with a valid host.
TEST_F(DynamicModuleClusterTest, AsyncHostSelectionCompleteWithHost) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto& module_cluster = dynamic_cast<DynamicModuleCluster&>(*cluster);

  // Add a host so we can find it later.
  std::vector<Upstream::HostSharedPtr> result_hosts;
  ASSERT_TRUE(addSimpleHosts(module_cluster, {"127.0.0.1:8080"}, {1}, result_hosts));
  ASSERT_EQ(result_hosts.size(), 1);
  auto* raw_host_ptr = const_cast<Upstream::Host*>(result_hosts[0].get());

  // Create a mock LB context that expects onAsyncHostSelection.
  NiceMock<Upstream::MockLoadBalancerContext> context;
  EXPECT_CALL(context, onAsyncHostSelection(_, _))
      .WillOnce([&raw_host_ptr](Upstream::HostConstSharedPtr&& host, std::string&&) {
        EXPECT_EQ(host.get(), raw_host_ptr);
      });

  // Create a handle for the async completion callback.
  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  auto* lb_envoy_ptr = static_cast<void*>(lb_instance.get());
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);

  // chooseHost registers the selection on the async path. Register it directly here so the
  // completion has the in-flight entry it looks itself up by.
  lb_instance->asyncSelections()->add(context_ptr, std::make_shared<std::atomic<bool>>(false));

  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      lb_envoy_ptr, context_ptr, raw_host_ptr, {"resolved", 8});
}

// Test async host selection complete callback with null host.
TEST_F(DynamicModuleClusterTest, AsyncHostSelectionCompleteNullHost) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  NiceMock<Upstream::MockLoadBalancerContext> context;
  EXPECT_CALL(context, onAsyncHostSelection(_, _))
      .WillOnce([](Upstream::HostConstSharedPtr&& host, std::string&& details) {
        EXPECT_EQ(host, nullptr);
        EXPECT_EQ(details, "dns_failure");
      });

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  auto* lb_envoy_ptr = static_cast<void*>(lb_instance.get());
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  lb_instance->asyncSelections()->add(context_ptr, std::make_shared<std::atomic<bool>>(false));

  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      lb_envoy_ptr, context_ptr, nullptr, {"dns_failure", 11});
}

// Test async host selection complete callback with empty details.
TEST_F(DynamicModuleClusterTest, AsyncHostSelectionCompleteEmptyDetails) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  NiceMock<Upstream::MockLoadBalancerContext> context;
  EXPECT_CALL(context, onAsyncHostSelection(_, _))
      .WillOnce([](Upstream::HostConstSharedPtr&& host, std::string&& details) {
        EXPECT_EQ(host, nullptr);
        EXPECT_TRUE(details.empty());
      });

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  auto* lb_envoy_ptr = static_cast<void*>(lb_instance.get());
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  lb_instance->asyncSelections()->add(context_ptr, std::make_shared<std::atomic<bool>>(false));

  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(lb_envoy_ptr, context_ptr,
                                                                         nullptr, {nullptr, 0});
}

// Two concurrent async host selections on one load balancer must not share cancellation state. With
// the old single cancellation slot the second chooseHost overwrote the first selection's flag, so
// the first selection's completion read a cancelled flag and was dropped while its stream waited
// for the route deadline.
TEST_F(DynamicModuleClusterTest, ConcurrentAsyncSelectionsDoNotShareCancellation) {
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto& module_cluster = dynamic_cast<DynamicModuleCluster&>(*cluster);
  std::vector<Upstream::HostSharedPtr> result_hosts;
  ASSERT_TRUE(addSimpleHosts(module_cluster, {"127.0.0.1:8080"}, {1}, result_hosts));
  ASSERT_EQ(result_hosts.size(), 1);
  auto* raw_host_ptr = const_cast<Upstream::Host*>(result_hosts[0].get());

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  // The completion posts to the load balancer's dispatcher, whose mock runs posted callbacks inline
  // to keep the test deterministic.
  NiceMock<Upstream::MockLoadBalancerContext> first;
  NiceMock<Upstream::MockLoadBalancerContext> second;

  // Both selections park, so both get a `cancelable` and both stay in flight.
  auto first_response = lb_instance->chooseHost(&first);
  auto second_response = lb_instance->chooseHost(&second);
  ASSERT_NE(first_response.cancelable, nullptr);
  ASSERT_NE(second_response.cancelable, nullptr);
  EXPECT_EQ(2, lb_instance->asyncSelections()->sizeForTest());

  // The router cancels the second selection, for example on a stream timeout.
  second_response.cancelable->cancel();

  // The first selection resolves. It must still complete.
  bool first_completed = false;
  EXPECT_CALL(first, onAsyncHostSelection(_, _))
      .WillOnce([&](Upstream::HostConstSharedPtr&& host, std::string&&) {
        EXPECT_EQ(host.get(), raw_host_ptr);
        first_completed = true;
      });
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()), static_cast<Upstream::LoadBalancerContext*>(&first),
      raw_host_ptr, {"resolved", 8});
  EXPECT_TRUE(first_completed);

  // The cancelled selection must not complete.
  EXPECT_CALL(second, onAsyncHostSelection(_, _)).Times(0);
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()), static_cast<Upstream::LoadBalancerContext*>(&second),
      raw_host_ptr, {"resolved", 8});
}

// A selection without a downstream connection, as on an async client stream, still completes
// through the load balancer's dispatcher, and the post drops a selection cancelled before it runs.
TEST_F(DynamicModuleClusterTest, AsyncSelectionCompletionWithoutConnectionHonorsCancel) {
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  auto response = lb_instance->chooseHost(context_ptr);
  ASSERT_NE(response.cancelable, nullptr);

  EXPECT_CALL(context, onAsyncHostSelection(_, _)).Times(0);
  Event::PostCb posted;
  expectPostCaptured(posted);
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()), context_ptr, nullptr, {"resolved", 8});
  ASSERT_NE(posted, nullptr);

  response.cancelable->cancel();
  posted();
}

// A module that completes from its own thread, for a context with no downstream connection as on an
// async client stream or the main thread's load balancer, must not run the router on that thread.
// The result reaches the context only when the load balancer's dispatcher runs the post.
TEST_F(DynamicModuleClusterTest, AsyncSelectionCompletedOnAnotherThreadIsPosted) {
  NiceMock<Event::MockDispatcher> other_dispatcher;
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto& module_cluster = dynamic_cast<DynamicModuleCluster&>(*cluster);
  std::vector<Upstream::HostSharedPtr> result_hosts;
  ASSERT_TRUE(addSimpleHosts(module_cluster, {"127.0.0.1:8080"}, {1}, result_hosts));
  ASSERT_EQ(result_hosts.size(), 1);
  auto* raw_host_ptr = const_cast<Upstream::Host*>(result_hosts[0].get());

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  // The post must go to the dispatcher the load balancer was built with, not to whichever one the
  // thread-local instance reports when the module completes.
  ON_CALL(server_context_.thread_local_, dispatcher())
      .WillByDefault(testing::ReturnRef(other_dispatcher));
  EXPECT_CALL(other_dispatcher, post(_)).Times(0);

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  auto response = lb_instance->chooseHost(context_ptr);
  ASSERT_NE(response.cancelable, nullptr);

  EXPECT_CALL(context, onAsyncHostSelection(_, _)).Times(0);
  Event::PostCb posted;
  expectPostCaptured(posted);
  auto module_thread = Thread::threadFactoryForTest().createThread([&]() {
    envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
        static_cast<void*>(lb_instance.get()), context_ptr, raw_host_ptr, {"resolved", 8});
  });
  module_thread->join();
  ASSERT_NE(posted, nullptr);
  testing::Mock::VerifyAndClearExpectations(&context);

  EXPECT_CALL(context, onAsyncHostSelection(_, _))
      .WillOnce([&](Upstream::HostConstSharedPtr&& host, std::string&& details) {
        EXPECT_EQ(host.get(), raw_host_ptr);
        EXPECT_EQ(details, "resolved");
      });
  posted();
}

// A module may complete inside choose_host. The result must not reach the router before chooseHost
// returns its `cancelable`, so it waits for the load balancer's dispatcher to run the post.
TEST_F(DynamicModuleClusterTest, AsyncSelectionCompletedInsideChooseHostIsPosted) {
  // A lambda with no captures is required to match the C function pointer type, so the load
  // balancer the hook completes through is reached through a static.
  static DynamicModuleLoadBalancer* completing_lb = nullptr;

  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();
  auto module_cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(cluster);
  module_cluster->config()->on_cluster_lb_choose_host_ =
      [](envoy_dynamic_module_type_cluster_lb_module_ptr,
         envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
         envoy_dynamic_module_type_cluster_host_envoy_ptr* host_out,
         envoy_dynamic_module_type_cluster_lb_async_handle_module_ptr* async_handle_out) {
        envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
            completing_lb, context_envoy_ptr, nullptr, {"inline", 6});
        *host_out = nullptr;
        *async_handle_out = context_envoy_ptr;
      };

  auto handle = std::make_shared<DynamicModuleClusterHandle>(module_cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  completing_lb = lb_instance.get();

  NiceMock<Upstream::MockLoadBalancerContext> context;
  EXPECT_CALL(context, onAsyncHostSelection(_, _)).Times(0);
  Event::PostCb posted;
  expectPostCaptured(posted);
  auto response = lb_instance->chooseHost(&context);
  ASSERT_NE(response.cancelable, nullptr);
  ASSERT_NE(posted, nullptr);
  testing::Mock::VerifyAndClearExpectations(&context);

  EXPECT_CALL(context, onAsyncHostSelection(_, _))
      .WillOnce([](Upstream::HostConstSharedPtr&& host, std::string&& details) {
        EXPECT_EQ(host, nullptr);
        EXPECT_EQ(details, "inline");
      });
  posted();
}

// A module that completes inside choose_host and then returns a host synchronously leaves nothing
// waiting for the completion. The posted completion is dropped instead of reaching a router that
// never parked, where it would call a host selected callback the router never set.
TEST_F(DynamicModuleClusterTest, CompletionInsideSynchronousChooseHostIsDropped) {
  // A lambda with no captures is required to match the C function pointer type, so the load
  // balancer and the host the hook uses are reached through statics.
  static DynamicModuleLoadBalancer* completing_lb = nullptr;
  static envoy_dynamic_module_type_cluster_host_envoy_ptr selected_host = nullptr;

  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();
  auto module_cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(cluster);
  std::vector<Upstream::HostSharedPtr> result_hosts;
  ASSERT_TRUE(addSimpleHosts(*module_cluster, {"127.0.0.1:8080"}, {1}, result_hosts));
  ASSERT_EQ(result_hosts.size(), 1);
  selected_host = const_cast<Upstream::Host*>(result_hosts[0].get());
  module_cluster->config()->on_cluster_lb_choose_host_ =
      [](envoy_dynamic_module_type_cluster_lb_module_ptr,
         envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
         envoy_dynamic_module_type_cluster_host_envoy_ptr* host_out,
         envoy_dynamic_module_type_cluster_lb_async_handle_module_ptr* async_handle_out) {
        envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
            completing_lb, context_envoy_ptr, selected_host, {"inline", 6});
        *host_out = selected_host;
        *async_handle_out = nullptr;
      };

  auto handle = std::make_shared<DynamicModuleClusterHandle>(module_cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  completing_lb = lb_instance.get();

  NiceMock<Upstream::MockLoadBalancerContext> context;
  EXPECT_CALL(context, onAsyncHostSelection(_, _)).Times(0);
  Event::PostCb posted;
  expectPostCaptured(posted);
  auto response = lb_instance->chooseHost(&context);
  EXPECT_EQ(response.cancelable, nullptr);
  EXPECT_EQ(response.host, result_hosts[0]);
  ASSERT_NE(posted, nullptr);
  posted();
}

// Envoy calls the module's cancel hook once for every async handle, when the `cancelable` is
// destroyed, after a delivered result as well as after a cancellation, and never from cancel().
TEST_F(DynamicModuleClusterTest, AsyncSelectionCancelHookRunsOnceForEveryHandle) {
  // A lambda with no captures is required to match the C function pointer type, so the count is
  // reached through a static.
  static int cancel_hook_calls = 0;
  cancel_hook_calls = 0;

  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();
  auto module_cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(cluster);
  module_cluster->config()->on_cluster_lb_cancel_host_selection_ =
      [](envoy_dynamic_module_type_cluster_lb_module_ptr,
         envoy_dynamic_module_type_cluster_lb_async_handle_module_ptr) { ++cancel_hook_calls; };
  auto handle = std::make_shared<DynamicModuleClusterHandle>(module_cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  NiceMock<Upstream::MockLoadBalancerContext> delivered;
  auto* delivered_ptr = static_cast<Upstream::LoadBalancerContext*>(&delivered);
  auto delivered_response = lb_instance->chooseHost(delivered_ptr);
  ASSERT_NE(delivered_response.cancelable, nullptr);
  EXPECT_CALL(delivered, onAsyncHostSelection(_, _));
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()), delivered_ptr, nullptr, {"resolved", 8});
  EXPECT_EQ(0, cancel_hook_calls);
  delivered_response.cancelable.reset();
  EXPECT_EQ(1, cancel_hook_calls);

  NiceMock<Upstream::MockLoadBalancerContext> cancelled;
  auto cancelled_response = lb_instance->chooseHost(&cancelled);
  ASSERT_NE(cancelled_response.cancelable, nullptr);
  cancelled_response.cancelable->cancel();
  EXPECT_EQ(1, cancel_hook_calls);
  cancelled_response.cancelable.reset();
  EXPECT_EQ(2, cancel_hook_calls);
}

// A module that completes one selection twice before the first result is delivered gets one
// delivery. The router destroys the `cancelable` inside the first delivery, and that drops the
// second completion, which was already posted.
TEST_F(DynamicModuleClusterTest, SecondCompletionPostedBeforeDeliveryIsDropped) {
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  auto response = lb_instance->chooseHost(context_ptr);
  ASSERT_NE(response.cancelable, nullptr);

  std::vector<Event::PostCb> posted;
  EXPECT_CALL(server_context_.thread_local_.dispatcher_, post(_))
      .Times(2)
      .WillRepeatedly([&posted](Event::PostCb cb) { posted.push_back(std::move(cb)); });
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()), context_ptr, nullptr, {"first", 5});
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()), context_ptr, nullptr, {"second", 6});
  ASSERT_EQ(2, posted.size());

  // The router destroys the `cancelable` inside the delivery, as onAsyncHostSelection does.
  EXPECT_CALL(context, onAsyncHostSelection(_, _))
      .WillOnce([&response](Upstream::HostConstSharedPtr&&, std::string&& details) {
        EXPECT_EQ(details, "first");
        response.cancelable.reset();
      });
  posted[0]();
  posted[1]();
}

// A context that keeps its `cancelable` after a delivery still gets one result for a selection the
// module completes twice, since the post claims the selection when it runs.
TEST_F(DynamicModuleClusterTest, SecondCompletionIsDroppedWhenTheContextKeepsItsCancelable) {
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  auto response = lb_instance->chooseHost(context_ptr);
  ASSERT_NE(response.cancelable, nullptr);

  std::vector<Event::PostCb> posted;
  EXPECT_CALL(server_context_.thread_local_.dispatcher_, post(_))
      .Times(2)
      .WillRepeatedly([&posted](Event::PostCb cb) { posted.push_back(std::move(cb)); });
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()), context_ptr, nullptr, {"first", 5});
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()), context_ptr, nullptr, {"second", 6});
  ASSERT_EQ(2, posted.size());

  EXPECT_CALL(context, onAsyncHostSelection(_, _))
      .WillOnce([](Upstream::HostConstSharedPtr&&, std::string&& details) {
        EXPECT_EQ(details, "first");
      });
  posted[0]();
  posted[1]();
}

// A module thread can complete a selection while the load balancer's thread destroys the load
// balancer. Nothing reaches the load balancer's dispatcher once the destructor has returned, which
// a TSan run of this test also checks for the registry's dispatcher pointer.
TEST_F(DynamicModuleClusterTest, AsyncSelectionCompletionRacesLoadBalancerDestruction) {
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  void* lb_raw = lb_instance.get();
  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  lb_instance->asyncSelections()->add(context_ptr, std::make_shared<std::atomic<bool>>(false));

  std::atomic<bool> destroyed{false};
  EXPECT_CALL(server_context_.thread_local_.dispatcher_, post(_))
      .WillRepeatedly([&destroyed](Event::PostCb) { EXPECT_FALSE(destroyed.load()); });
  std::atomic<int> attempts{0};
  std::atomic<bool> stop{false};
  auto module_thread = Thread::threadFactoryForTest().createThread([&]() {
    while (!stop.load()) {
      envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(lb_raw, context_ptr,
                                                                             nullptr, {"late", 4});
      attempts.fetch_add(1);
    }
  });
  while (attempts.load() == 0) {
    std::this_thread::yield();
  }
  lb_instance.reset();
  destroyed.store(true);
  const int attempts_at_destroy = attempts.load();
  while (attempts.load() <= attempts_at_destroy) {
    std::this_thread::yield();
  }
  stop.store(true);
  module_thread->join();
}

// Destroying a `cancelable` drops its selection, so a late completion for that context is dropped
// instead of reaching a LoadBalancerContext the router has reclaimed.
TEST_F(DynamicModuleClusterTest, AsyncSelectionCompleteAfterCancelableDestroyedDropsEvent) {
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto response = lb_instance->chooseHost(&context);
  ASSERT_NE(response.cancelable, nullptr);
  EXPECT_EQ(1, lb_instance->asyncSelections()->sizeForTest());

  response.cancelable.reset();
  EXPECT_EQ(0, lb_instance->asyncSelections()->sizeForTest());

  EXPECT_CALL(context, onAsyncHostSelection(_, _)).Times(0);
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()), static_cast<Upstream::LoadBalancerContext*>(&context),
      nullptr, {"late", 4});
}

// A `cancelable` may outlive its load balancer. Its destructor must still be able to drop its
// entry, which is why the registry is shared rather than owned by the load balancer. Destroying it
// before the posted failure runs means the failure is not delivered.
TEST_F(DynamicModuleClusterTest, AsyncSelectionCancelableOutlivesLoadBalancer) {
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto response = lb_instance->chooseHost(&context);
  ASSERT_NE(response.cancelable, nullptr);

  std::vector<Event::PostCb> posted;
  EXPECT_CALL(server_context_.thread_local_.dispatcher_, post(_))
      .WillRepeatedly([&posted](Event::PostCb cb) { posted.push_back(std::move(cb)); });
  EXPECT_CALL(context, onAsyncHostSelection(_, _)).Times(0);
  lb_instance.reset();
  ASSERT_EQ(posted.size(), 1);
  // Destroying after the load balancer is gone must not touch freed memory.
  response.cancelable.reset();
  posted[0]();
}

// Destroying the load balancer fails each selection still in flight with no host on its thread, so
// the stream does not wait for its timeout. A cancelled selection is not touched, and a late module
// result is dropped.
TEST_F(DynamicModuleClusterTest, LoadBalancerDestroyFailsInFlightSelections) {
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  void* raw_lb_ptr = lb_instance.get();

  NiceMock<Upstream::MockLoadBalancerContext> in_flight;
  NiceMock<Upstream::MockLoadBalancerContext> cancelled;
  auto in_flight_response = lb_instance->chooseHost(&in_flight);
  auto cancelled_response = lb_instance->chooseHost(&cancelled);
  ASSERT_NE(in_flight_response.cancelable, nullptr);
  ASSERT_NE(cancelled_response.cancelable, nullptr);
  cancelled_response.cancelable->cancel();

  std::vector<Event::PostCb> posted;
  EXPECT_CALL(server_context_.thread_local_.dispatcher_, post(_))
      .WillRepeatedly([&posted](Event::PostCb cb) { posted.push_back(std::move(cb)); });
  EXPECT_CALL(in_flight, onAsyncHostSelection(_, _)).Times(0);
  EXPECT_CALL(cancelled, onAsyncHostSelection(_, _)).Times(0);
  lb_instance.reset();
  // Nothing reaches the router inside the destructor.
  testing::Mock::VerifyAndClearExpectations(&in_flight);
  ASSERT_EQ(posted.size(), 2);

  // Like the router, drop the `cancelable` when the selection completes.
  EXPECT_CALL(in_flight, onAsyncHostSelection(_, _))
      .WillOnce([&](Upstream::HostConstSharedPtr&& host, std::string&& details) {
        EXPECT_EQ(host, nullptr);
        EXPECT_EQ(details, "load_balancer_destroyed");
        in_flight_response.cancelable.reset();
      });
  EXPECT_CALL(cancelled, onAsyncHostSelection(_, _)).Times(0);
  for (auto& cb : posted) {
    cb();
  }
  EXPECT_EQ(in_flight_response.cancelable, nullptr);

  posted.clear();
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      raw_lb_ptr, static_cast<Upstream::LoadBalancerContext*>(&in_flight), nullptr, {"late", 4});
  EXPECT_TRUE(posted.empty());
}

// A module result posted before the load balancer is destroyed is delivered once, and the failure
// posted on destruction for the same selection is dropped.
TEST_F(DynamicModuleClusterTest, LoadBalancerDestroyAfterPostedResultDeliversResultOnce) {
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  auto response = lb_instance->chooseHost(context_ptr);
  ASSERT_NE(response.cancelable, nullptr);

  std::vector<Event::PostCb> posted;
  EXPECT_CALL(server_context_.thread_local_.dispatcher_, post(_))
      .WillRepeatedly([&posted](Event::PostCb cb) { posted.push_back(std::move(cb)); });
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()), context_ptr, nullptr, {"resolved", 8});
  lb_instance.reset();
  ASSERT_EQ(posted.size(), 2);

  EXPECT_CALL(context, onAsyncHostSelection(_, _))
      .WillOnce([&](Upstream::HostConstSharedPtr&&, std::string&& details) {
        EXPECT_EQ(details, "resolved");
      });
  for (auto& cb : posted) {
    cb();
  }
}

namespace {

// What the resume hook saw. A function with no captures is required to match the C function
// pointer type, so the hook records through a static.
struct ResumeHookCall {
  void* lb_envoy_ptr;
  const void* lb_module_ptr;
  void* context;
  uint64_t token;
  size_t headers_size;
};
std::vector<ResumeHookCall>& resumeHookCalls() {
  static auto* calls = new std::vector<ResumeHookCall>();
  return *calls;
}
void recordResumeHook(envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr,
                      envoy_dynamic_module_type_cluster_lb_module_ptr lb_module_ptr,
                      envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
                      uint64_t token) {
  // Reading the request proves the context is the live one.
  resumeHookCalls().push_back(
      {lb_envoy_ptr, lb_module_ptr, context_envoy_ptr, token,
       envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers_size(
           context_envoy_ptr)});
}

} // namespace

// A resume runs the module's hook on the load balancer's dispatcher, never inside the call, with
// the selection's live context and the module's token. It does not finish the selection, which the
// module still completes as before.
TEST_F(DynamicModuleClusterTest, AsyncSelectionResumeRunsHookOnPostWithLiveContext) {
  resumeHookCalls().clear();
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();
  auto module_cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(cluster);
  module_cluster->config()->on_cluster_lb_resume_host_selection_ = &recordResumeHook;

  auto handle = std::make_shared<DynamicModuleClusterHandle>(module_cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  Http::TestRequestHeaderMapImpl headers{{"x-a", "1"}, {"x-b", "2"}};
  NiceMock<Upstream::MockLoadBalancerContext> context;
  ON_CALL(context, downstreamHeaders()).WillByDefault(testing::Return(&headers));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  auto response = lb_instance->chooseHost(context_ptr);
  ASSERT_NE(response.cancelable, nullptr);

  EXPECT_CALL(context, onAsyncHostSelection(_, _)).Times(0);
  Event::PostCb posted;
  expectPostCaptured(posted);
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
      static_cast<void*>(lb_instance.get()), context_ptr, 9);
  ASSERT_NE(posted, nullptr);
  EXPECT_TRUE(resumeHookCalls().empty());

  posted();
  ASSERT_EQ(resumeHookCalls().size(), 1);
  EXPECT_EQ(resumeHookCalls()[0].lb_envoy_ptr, lb_instance.get());
  EXPECT_EQ(resumeHookCalls()[0].lb_module_ptr, lb_instance->inModuleLb());
  EXPECT_EQ(resumeHookCalls()[0].context, context_ptr);
  EXPECT_EQ(resumeHookCalls()[0].token, 9);
  EXPECT_EQ(resumeHookCalls()[0].headers_size, 2);
  testing::Mock::VerifyAndClearExpectations(&context);

  // The selection is still in flight, so the module's completion reaches the router.
  EXPECT_CALL(context, onAsyncHostSelection(_, _))
      .WillOnce([](Upstream::HostConstSharedPtr&&, std::string&& details) {
        EXPECT_EQ(details, "resolved");
      });
  Event::PostCb completed;
  expectPostCaptured(completed);
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()), context_ptr, nullptr, {"resolved", 8});
  ASSERT_NE(completed, nullptr);
  completed();
}

// A resume asked for inside choose_host waits for the post, since the router has no `cancelable`
// until chooseHost returns.
TEST_F(DynamicModuleClusterTest, AsyncSelectionResumeInsideChooseHostIsPosted) {
  static DynamicModuleLoadBalancer* resuming_lb = nullptr;
  resumeHookCalls().clear();
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();
  auto module_cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(cluster);
  module_cluster->config()->on_cluster_lb_resume_host_selection_ = &recordResumeHook;
  module_cluster->config()->on_cluster_lb_choose_host_ =
      [](envoy_dynamic_module_type_cluster_lb_module_ptr,
         envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
         envoy_dynamic_module_type_cluster_host_envoy_ptr* host_out,
         envoy_dynamic_module_type_cluster_lb_async_handle_module_ptr* async_handle_out) {
        envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(resuming_lb,
                                                                             context_envoy_ptr, 3);
        EXPECT_TRUE(resumeHookCalls().empty());
        *host_out = nullptr;
        *async_handle_out = context_envoy_ptr;
      };

  auto handle = std::make_shared<DynamicModuleClusterHandle>(module_cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  resuming_lb = lb_instance.get();

  NiceMock<Upstream::MockLoadBalancerContext> context;
  Event::PostCb posted;
  expectPostCaptured(posted);
  auto response = lb_instance->chooseHost(&context);
  ASSERT_NE(response.cancelable, nullptr);
  ASSERT_NE(posted, nullptr);
  EXPECT_TRUE(resumeHookCalls().empty());

  posted();
  ASSERT_EQ(resumeHookCalls().size(), 1);
  EXPECT_EQ(resumeHookCalls()[0].token, 3);
}

// A selection that ends before the post runs is not resumed, whether the router cancelled it or the
// module's completion ran first, so the hook never reads a context the router may free. The
// cancelled case pins the flag check, since its entry stays until its `cancelable` goes. The
// completed case ends with both its flag set and its entry gone.
TEST_F(DynamicModuleClusterTest, AsyncSelectionResumeSkipsEndedSelection) {
  resumeHookCalls().clear();
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();
  auto module_cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(cluster);
  module_cluster->config()->on_cluster_lb_resume_host_selection_ = &recordResumeHook;

  auto handle = std::make_shared<DynamicModuleClusterHandle>(module_cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  std::vector<Event::PostCb> posted;
  EXPECT_CALL(server_context_.thread_local_.dispatcher_, post(_))
      .WillRepeatedly([&posted](Event::PostCb cb) { posted.push_back(std::move(cb)); });

  // Cancelled by the router before the resume runs.
  NiceMock<Upstream::MockLoadBalancerContext> cancelled;
  auto cancelled_response = lb_instance->chooseHost(&cancelled);
  ASSERT_NE(cancelled_response.cancelable, nullptr);
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
      static_cast<void*>(lb_instance.get()),
      static_cast<Upstream::LoadBalancerContext*>(&cancelled), 1);
  cancelled_response.cancelable->cancel();

  // Completed by the module before the resume runs. Like the router, drop the `cancelable` on the
  // result.
  NiceMock<Upstream::MockLoadBalancerContext> completed;
  auto completed_response = lb_instance->chooseHost(&completed);
  ASSERT_NE(completed_response.cancelable, nullptr);
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()),
      static_cast<Upstream::LoadBalancerContext*>(&completed), nullptr, {"resolved", 8});
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
      static_cast<void*>(lb_instance.get()),
      static_cast<Upstream::LoadBalancerContext*>(&completed), 2);
  EXPECT_CALL(completed, onAsyncHostSelection(_, _))
      .WillOnce([&](Upstream::HostConstSharedPtr&&, std::string&&) {
        completed_response.cancelable.reset();
      });

  ASSERT_EQ(posted.size(), 3);
  for (auto& cb : posted) {
    cb();
  }
  EXPECT_TRUE(resumeHookCalls().empty());
}

// A resume asked for one selection is not run against a later selection that started on the same
// context, since the router reuses its context across the attempts of a request. The earlier
// selection is not cancelled here, so only the registry's own flag tells the two apart.
TEST_F(DynamicModuleClusterTest, AsyncSelectionResumeSkipsLaterSelectionOnReusedContext) {
  resumeHookCalls().clear();
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();
  auto module_cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(cluster);
  module_cluster->config()->on_cluster_lb_resume_host_selection_ = &recordResumeHook;

  auto handle = std::make_shared<DynamicModuleClusterHandle>(module_cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto first = lb_instance->chooseHost(&context);
  ASSERT_NE(first.cancelable, nullptr);
  Event::PostCb posted;
  expectPostCaptured(posted);
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
      static_cast<void*>(lb_instance.get()), static_cast<Upstream::LoadBalancerContext*>(&context),
      1);
  ASSERT_NE(posted, nullptr);

  // The next attempt starts a selection on the same context.
  auto second = lb_instance->chooseHost(&context);
  ASSERT_NE(second.cancelable, nullptr);

  posted();
  EXPECT_TRUE(resumeHookCalls().empty());
}

// A resume posted before the load balancer is destroyed does not run the hook against the destroyed
// module load balancer. The failure posted on destruction finishes the selection.
TEST_F(DynamicModuleClusterTest, AsyncSelectionResumeSkipsDestroyedLoadBalancer) {
  resumeHookCalls().clear();
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();
  auto module_cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(cluster);
  module_cluster->config()->on_cluster_lb_resume_host_selection_ = &recordResumeHook;

  auto handle = std::make_shared<DynamicModuleClusterHandle>(module_cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto response = lb_instance->chooseHost(&context);
  ASSERT_NE(response.cancelable, nullptr);

  std::vector<Event::PostCb> posted;
  EXPECT_CALL(server_context_.thread_local_.dispatcher_, post(_))
      .WillRepeatedly([&posted](Event::PostCb cb) { posted.push_back(std::move(cb)); });
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
      static_cast<void*>(lb_instance.get()), static_cast<Upstream::LoadBalancerContext*>(&context),
      1);
  lb_instance.reset();
  ASSERT_EQ(posted.size(), 2);

  EXPECT_CALL(context, onAsyncHostSelection(_, _))
      .WillOnce([](Upstream::HostConstSharedPtr&& host, std::string&& details) {
        EXPECT_EQ(host, nullptr);
        EXPECT_EQ(details, "load_balancer_destroyed");
      });
  for (auto& cb : posted) {
    cb();
  }
  EXPECT_TRUE(resumeHookCalls().empty());
}

// A module that asks for a resume without implementing the hook gets its selection failed, so the
// stream does not wait for its timeout, and a completion after that is dropped.
TEST_F(DynamicModuleClusterTest, AsyncSelectionResumeWithoutHookFailsSelection) {
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();
  auto module_cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(cluster);
  ASSERT_EQ(module_cluster->config()->on_cluster_lb_resume_host_selection_, nullptr);

  auto handle = std::make_shared<DynamicModuleClusterHandle>(module_cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto response = lb_instance->chooseHost(&context);
  ASSERT_NE(response.cancelable, nullptr);

  std::vector<Event::PostCb> posted;
  EXPECT_CALL(server_context_.thread_local_.dispatcher_, post(_))
      .WillRepeatedly([&posted](Event::PostCb cb) { posted.push_back(std::move(cb)); });
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
      static_cast<void*>(lb_instance.get()), static_cast<Upstream::LoadBalancerContext*>(&context),
      1);
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()), static_cast<Upstream::LoadBalancerContext*>(&context),
      nullptr, {"late", 4});
  ASSERT_EQ(posted.size(), 2);

  EXPECT_CALL(context, onAsyncHostSelection(_, _))
      .WillOnce([](Upstream::HostConstSharedPtr&& host, std::string&& details) {
        EXPECT_EQ(host, nullptr);
        EXPECT_EQ(details, "async_host_selection_resume_unhandled");
      });
  for (auto& cb : posted) {
    cb();
  }
}

// A resume for a load balancer that is already gone, or for a context with no selection in flight,
// posts nothing.
TEST_F(DynamicModuleClusterTest, AsyncSelectionResumeWithoutSelectionPostsNothing) {
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();
  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  void* raw_lb_ptr = lb_instance.get();

  EXPECT_CALL(server_context_.thread_local_.dispatcher_, post(_)).Times(0);
  NiceMock<Upstream::MockLoadBalancerContext> context;
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
      raw_lb_ptr, static_cast<Upstream::LoadBalancerContext*>(&context), 1);
  lb_instance.reset();
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
      raw_lb_ptr, static_cast<Upstream::LoadBalancerContext*>(&context), 1);
}

// A resume the module asks for after its selection was cancelled and the request's retry started a
// selection on the same context runs for the retry, with the module's token, as a completion would.
// The module tells the two apart by its token.
TEST_F(DynamicModuleClusterTest, AsyncSelectionResumeAfterRetryRunsForLaterSelection) {
  resumeHookCalls().clear();
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();
  auto module_cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(cluster);
  module_cluster->config()->on_cluster_lb_resume_host_selection_ = &recordResumeHook;

  auto handle = std::make_shared<DynamicModuleClusterHandle>(module_cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  auto first = lb_instance->chooseHost(context_ptr);
  ASSERT_NE(first.cancelable, nullptr);
  // The router cancels the first selection on a retry and starts the next one on the same context.
  first.cancelable->cancel();
  first.cancelable.reset();
  auto second = lb_instance->chooseHost(context_ptr);
  ASSERT_NE(second.cancelable, nullptr);

  Event::PostCb posted;
  expectPostCaptured(posted);
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
      static_cast<void*>(lb_instance.get()), context_ptr, 1);
  ASSERT_NE(posted, nullptr);
  posted();
  ASSERT_EQ(resumeHookCalls().size(), 1);
  EXPECT_EQ(resumeHookCalls()[0].token, 1);
}

// The module can ask for another resume from inside the hook and complete on a later one. Each
// resume runs on its own post.
TEST_F(DynamicModuleClusterTest, AsyncSelectionResumeAgainThenCompleteLater) {
  static DynamicModuleLoadBalancer* resuming_lb = nullptr;
  static std::vector<uint64_t>* tokens = new std::vector<uint64_t>();
  tokens->clear();
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();
  auto module_cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(cluster);
  module_cluster->config()->on_cluster_lb_resume_host_selection_ =
      [](envoy_dynamic_module_type_cluster_lb_envoy_ptr,
         envoy_dynamic_module_type_cluster_lb_module_ptr,
         envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr, uint64_t token) {
        tokens->push_back(token);
        if (token == 1) {
          envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
              resuming_lb, context_envoy_ptr, 2);
        } else {
          envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
              resuming_lb, context_envoy_ptr, nullptr, {"second", 6});
        }
      };

  auto handle = std::make_shared<DynamicModuleClusterHandle>(module_cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  resuming_lb = lb_instance.get();

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  auto response = lb_instance->chooseHost(context_ptr);
  ASSERT_NE(response.cancelable, nullptr);

  std::vector<Event::PostCb> posted;
  EXPECT_CALL(server_context_.thread_local_.dispatcher_, post(_))
      .WillRepeatedly([&posted](Event::PostCb cb) { posted.push_back(std::move(cb)); });
  EXPECT_CALL(context, onAsyncHostSelection(_, _))
      .WillOnce([](Upstream::HostConstSharedPtr&& host, std::string&& details) {
        EXPECT_EQ(host, nullptr);
        EXPECT_EQ(details, "second");
      });
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
      static_cast<void*>(lb_instance.get()), context_ptr, 1);
  // Run each post in turn, as the dispatcher would, including the ones a hook posts.
  for (size_t i = 0; i < posted.size(); ++i) {
    auto cb = std::move(posted[i]);
    cb();
  }
  EXPECT_EQ(posted.size(), 3);
  EXPECT_EQ(*tokens, (std::vector<uint64_t>{1, 2}));
}

// Filter state views the module reads in the hook live only as long as the hook, as in chooseHost.
TEST_F(DynamicModuleClusterTest, AsyncSelectionResumeFilterStateViewsEndWithHook) {
  static size_t scratch_in_hook = 0;
  scratch_in_hook = 0;
  auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();
  auto module_cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(cluster);
  module_cluster->config()->on_cluster_lb_resume_host_selection_ =
      [](envoy_dynamic_module_type_cluster_lb_envoy_ptr,
         envoy_dynamic_module_type_cluster_lb_module_ptr,
         envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr, uint64_t) {
        std::string key = "k1";
        envoy_dynamic_module_type_envoy_buffer value;
        EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
            context_envoy_ptr, {key.data(), key.size()}, &value));
        EXPECT_EQ("value-one", absl::string_view(value.ptr, value.length));
        scratch_in_hook = clusterLbFilterStateScratchSizeForTest();
      };

  auto handle = std::make_shared<DynamicModuleClusterHandle>(module_cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  NiceMock<Upstream::MockLoadBalancerContext> context;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.filter_state_->setData("k1",
                                     std::make_unique<Router::StringAccessorImpl>("value-one"));
  ON_CALL(context, requestStreamInfo()).WillByDefault(Return(&stream_info));
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  auto response = lb_instance->chooseHost(context_ptr);
  ASSERT_NE(response.cancelable, nullptr);

  Event::PostCb posted;
  expectPostCaptured(posted);
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
      static_cast<void*>(lb_instance.get()), context_ptr, 1);
  ASSERT_NE(posted, nullptr);
  posted();
  EXPECT_EQ(scratch_in_hook, 1);
  EXPECT_EQ(clusterLbFilterStateScratchSizeForTest(), 0);
}

// The router can keep a `cancelable` past a CDS removal of its cluster. The `cancelable` holds the
// cluster config, which owns the module, so the module stays loaded until the cancel hook that the
// `cancelable` calls on destruction has run.
TEST_F(DynamicModuleClusterTest, AsyncSelectionCancelableKeepsModuleLoaded) {
  // A lambda with no captures is required to match the C function pointer type, so the config and
  // what the hook saw are reached through statics.
  static auto* config_weak = new std::weak_ptr<DynamicModuleClusterConfig>();
  static int hook_calls = 0;
  static int hook_calls_with_config_alive = 0;
  hook_calls = 0;
  hook_calls_with_config_alive = 0;

  NiceMock<Upstream::MockLoadBalancerContext> context;
  std::unique_ptr<Upstream::AsyncHostSelectionHandle> cancelable;
  {
    auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
    ASSERT_OK(result);
    auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
    ASSERT_NE(cluster, nullptr);
    *config_weak = cluster->config();
    cluster->config()->on_cluster_lb_cancel_host_selection_ =
        [](envoy_dynamic_module_type_cluster_lb_module_ptr,
           envoy_dynamic_module_type_cluster_lb_async_handle_module_ptr) {
          ++hook_calls;
          if (!config_weak->expired()) {
            ++hook_calls_with_config_alive;
          }
        };
    auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
    auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
    cancelable = std::move(lb_instance->chooseHost(&context).cancelable);
    ASSERT_NE(cancelable, nullptr);
  }

  EXPECT_FALSE(config_weak->expired());
  // The test thread counts as the main thread, so the last release destroys the config in place.
  EXPECT_CALL(server_context_.dispatcher_, deleteInDispatcherThread(_)).Times(0);
  cancelable.reset();
  EXPECT_EQ(1, hook_calls);
  EXPECT_EQ(1, hook_calls_with_config_alive);
  EXPECT_TRUE(config_weak->expired());
}

// A completion posted to a dispatcher that never runs it, as the main dispatcher after its loop has
// exited, must not keep the cluster alive, since destroying the post would then tear the cluster
// down during server teardown. A post that runs after the cluster is gone resolves no host.
TEST_F(DynamicModuleClusterTest, PostedAsyncSelectionCompletionHoldsTheClusterWeakly) {
  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto* context_ptr = static_cast<Upstream::LoadBalancerContext*>(&context);
  std::weak_ptr<DynamicModuleCluster> cluster_weak;
  std::unique_ptr<Upstream::AsyncHostSelectionHandle> cancelable;
  // The module's result, then the load balancer's destroy-time failure, which the result claims.
  std::vector<Event::PostCb> posted;
  EXPECT_CALL(server_context_.thread_local_.dispatcher_, post(_))
      .WillRepeatedly([&posted](Event::PostCb cb) { posted.push_back(std::move(cb)); });
  {
    auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
    ASSERT_OK(result);
    auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
    ASSERT_NE(cluster, nullptr);
    std::vector<Upstream::HostSharedPtr> result_hosts;
    ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:8080"}, {1}, result_hosts));
    cluster_weak = cluster->weak_from_this();
    auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
    auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
    cancelable = std::move(lb_instance->chooseHost(context_ptr).cancelable);
    ASSERT_NE(cancelable, nullptr);

    envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
        static_cast<void*>(lb_instance.get()), context_ptr,
        const_cast<Upstream::Host*>(result_hosts[0].get()), {"resolved", 8});
    ASSERT_EQ(posted.size(), 1);
  }
  ASSERT_EQ(posted.size(), 2);

  EXPECT_TRUE(cluster_weak.expired());
  EXPECT_CALL(context, onAsyncHostSelection(_, _))
      .WillOnce([](Upstream::HostConstSharedPtr&& host, std::string&& details) {
        EXPECT_EQ(host, nullptr);
        EXPECT_EQ(details, "resolved");
      });
  for (auto& cb : posted) {
    cb();
  }
}

// A pending selection can hold the last reference to the cluster config after the cluster is gone,
// and the router can release it on a worker. The config's destroy hook then runs on the main
// thread, when the main dispatcher destroys the config it was handed.
TEST_F(DynamicModuleClusterTest, ClusterConfigReleasedOffMainIsDestroyedOnMain) {
  // A lambda with no captures is required to match the C function pointer type, so the count is
  // reached through a static.
  static int config_destroys = 0;
  config_destroys = 0;

  NiceMock<Upstream::MockLoadBalancerContext> context;
  std::unique_ptr<Upstream::AsyncHostSelectionHandle> cancelable;
  {
    auto result = createCluster(makeYamlConfig("cluster_async_host_selection"));
    ASSERT_OK(result);
    auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
    ASSERT_NE(cluster, nullptr);
    cluster->config()->on_cluster_config_destroy_ =
        [](envoy_dynamic_module_type_cluster_config_module_ptr) { ++config_destroys; };
    cluster->config()->on_cluster_lb_cancel_host_selection_ =
        [](envoy_dynamic_module_type_cluster_lb_module_ptr,
           envoy_dynamic_module_type_cluster_lb_async_handle_module_ptr) {};
    auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
    auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
    cancelable = std::move(lb_instance->chooseHost(&context).cancelable);
    ASSERT_NE(cancelable, nullptr);
  }
  EXPECT_EQ(0, config_destroys);

  Event::DispatcherThreadDeletableConstPtr deferred;
  EXPECT_CALL(server_context_.dispatcher_, deleteInDispatcherThread(_))
      .WillOnce([&deferred](Event::DispatcherThreadDeletableConstPtr deletable) {
        deferred = std::move(deletable);
      });
  auto worker = Thread::threadFactoryForTest().createThread([&]() { cancelable.reset(); });
  worker->join();
  ASSERT_NE(deferred, nullptr);
  EXPECT_EQ(0, config_destroys);

  deferred.reset();
  EXPECT_EQ(1, config_destroys);
}

// A synchronous chooseHost result leaves nothing in flight, so a module that later completes that
// context is ignored rather than driving a context Envoy already finished with.
TEST_F(DynamicModuleClusterTest, SynchronousChooseHostLeavesNoInFlightSelection) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  NiceMock<Upstream::MockLoadBalancerContext> context;
  auto response = lb_instance->chooseHost(&context);
  EXPECT_EQ(response.cancelable, nullptr);
  EXPECT_EQ(0, lb_instance->asyncSelections()->sizeForTest());

  EXPECT_CALL(context, onAsyncHostSelection(_, _)).Times(0);
  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      static_cast<void*>(lb_instance.get()), static_cast<Upstream::LoadBalancerContext*>(&context),
      nullptr, {"unsolicited", 11});
}

// Covers that `async_host_selection_complete` drops the event when the owning load balancer has
// already been destroyed.
TEST_F(DynamicModuleClusterTest, AsyncHostSelectionCompleteAfterLbDestroyedDropsEvent) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  void* raw_lb_ptr = lb_instance.get();

  lb_instance.reset();

  NiceMock<Upstream::MockLoadBalancerContext> context;
  EXPECT_CALL(context, onAsyncHostSelection(_, _)).Times(0);

  envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      raw_lb_ptr, static_cast<Upstream::LoadBalancerContext*>(&context), nullptr, {"dropped", 7});
}

// Covers pointer reuse: a new load balancer allocated at the same address as a freed one must
// still be found by the registry.
TEST_F(DynamicModuleClusterTest, AsyncHostSelectionCompleteRegistersFreshInstancePerLb) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto& [cluster, lb] = result.value();

  auto handle = std::make_shared<DynamicModuleClusterHandle>(
      std::dynamic_pointer_cast<DynamicModuleCluster>(cluster));

  auto first = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  first.reset();
  auto second = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  bool found = DynamicModuleLoadBalancer::withActiveInstance(
      second.get(), [](const DynamicModuleLoadBalancer&) {});
  EXPECT_TRUE(found);
}

// =============================================================================
// HTTP Callout Tests
// =============================================================================

// Test HTTP callout with cluster not found.
TEST_F(DynamicModuleClusterTest, HttpCalloutClusterNotFound) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(cluster, nullptr);

  // Initialize and complete pre-init so cluster is ready.
  cluster->initialize([] { return absl::OkStatus(); });
  cluster->preInitComplete();

  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("nonexistent_cluster"))
      .WillOnce(testing::Return(nullptr));

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"nonexistent_cluster", 19};
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};
  auto callout_result = envoy_dynamic_module_callback_cluster_http_callout(
      cluster.get(), &callout_id, cluster_name, headers.data(), headers.size(), body, 5000);
  EXPECT_EQ(callout_result, envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound);
}

// Test HTTP callout with missing required headers.
TEST_F(DynamicModuleClusterTest, HttpCalloutMissingHeaders) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(cluster, nullptr);

  cluster->initialize([] { return absl::OkStatus(); });
  cluster->preInitComplete();

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  // Missing :method, :path, host.
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {"x-custom", 8, "value", 5},
  };
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};
  auto callout_result = envoy_dynamic_module_callback_cluster_http_callout(
      cluster.get(), &callout_id, cluster_name, headers.data(), headers.size(), body, 5000);
  EXPECT_EQ(callout_result,
            envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders);
}

// Test HTTP callout success with response headers and body.
TEST_F(DynamicModuleClusterTest, HttpCalloutSuccess) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(cluster, nullptr);

  cluster->initialize([] { return absl::OkStatus(); });
  cluster->preInitComplete();

  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_captured = &callbacks;
        return &request;
      });

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};
  auto callout_result = envoy_dynamic_module_callback_cluster_http_callout(
      cluster.get(), &callout_id, cluster_name, headers.data(), headers.size(), body, 5000);
  EXPECT_EQ(callout_result, envoy_dynamic_module_type_http_callout_init_result_Success);
  EXPECT_NE(callout_id, 0);
  ASSERT_NE(callbacks_captured, nullptr);

  // Simulate a successful response.
  Http::ResponseHeaderMapPtr resp_headers(new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(std::move(resp_headers)));
  response->body().add("response_body");
  callbacks_captured->onSuccess(request, std::move(response));
}

// Test HTTP callout failure with reset.
TEST_F(DynamicModuleClusterTest, HttpCalloutFailureReset) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(cluster, nullptr);

  cluster->initialize([] { return absl::OkStatus(); });
  cluster->preInitComplete();

  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_captured = &callbacks;
        return &request;
      });

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};
  auto callout_result = envoy_dynamic_module_callback_cluster_http_callout(
      cluster.get(), &callout_id, cluster_name, headers.data(), headers.size(), body, 5000);
  EXPECT_EQ(callout_result, envoy_dynamic_module_type_http_callout_init_result_Success);
  ASSERT_NE(callbacks_captured, nullptr);

  callbacks_captured->onFailure(request, Http::AsyncClient::FailureReason::Reset);
}

// Test HTTP callout failure with exceed response buffer limit.
TEST_F(DynamicModuleClusterTest, HttpCalloutFailureExceedBufferLimit) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(cluster, nullptr);

  cluster->initialize([] { return absl::OkStatus(); });
  cluster->preInitComplete();

  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_captured = &callbacks;
        return &request;
      });

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};
  auto callout_result = envoy_dynamic_module_callback_cluster_http_callout(
      cluster.get(), &callout_id, cluster_name, headers.data(), headers.size(), body, 5000);
  EXPECT_EQ(callout_result, envoy_dynamic_module_type_http_callout_init_result_Success);
  ASSERT_NE(callbacks_captured, nullptr);

  callbacks_captured->onFailure(request,
                                Http::AsyncClient::FailureReason::ExceedResponseBufferLimit);
}

// Test HTTP callout when async client cannot create request.
// Test that a callout that the async client completes inside send does not call back into the
// module, which learns about it from the return value.
TEST_F(DynamicModuleClusterTest, HttpCalloutCompletedInsideSendDoesNotReachTheModule) {
  auto module = initInHooksModule();
  auto result = createCluster(
      makeYamlConfigWithClusterConfig("cluster_init_in_hooks", "test", "pre_init_in_shutdown"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks.onSuccess(request,
                            std::make_unique<Http::ResponseMessageImpl>(Http::ResponseHeaderMapPtr{
                                new Http::TestResponseHeaderMapImpl{{":status", "503"}}}));
        return nullptr;
      });
  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3}, {":path", 5, "/test", 5}, {"host", 4, "example.com", 11}};
  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest,
            envoy_dynamic_module_callback_cluster_http_callout(cluster.get(), &callout_id,
                                                               {"test_cluster", 12}, headers.data(),
                                                               headers.size(), {nullptr, 0}, 5000));
  EXPECT_EQ(0, initInHooksFunction<size_t (*)()>(
                   *module, "cluster_init_in_hooks_test_http_callout_done_count")());
}

TEST_F(DynamicModuleClusterTest, HttpCalloutCannotCreateRequest) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(cluster, nullptr);

  cluster->initialize([] { return absl::OkStatus(); });
  cluster->preInitComplete();

  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce(testing::Return(nullptr));

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};
  auto callout_result = envoy_dynamic_module_callback_cluster_http_callout(
      cluster.get(), &callout_id, cluster_name, headers.data(), headers.size(), body, 5000);
  EXPECT_EQ(callout_result, envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);
}

// Test HTTP callout with request body.
TEST_F(DynamicModuleClusterTest, HttpCalloutWithBody) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(cluster, nullptr);

  cluster->initialize([] { return absl::OkStatus(); });
  cluster->preInitComplete();

  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        // Verify the body was attached.
        EXPECT_EQ(message->body().toString(), "request_body");
        callbacks_captured = &callbacks;
        return &request;
      });

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "POST", 4},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };
  envoy_dynamic_module_type_module_buffer body = {"request_body", 12};
  auto callout_result = envoy_dynamic_module_callback_cluster_http_callout(
      cluster.get(), &callout_id, cluster_name, headers.data(), headers.size(), body, 5000);
  EXPECT_EQ(callout_result, envoy_dynamic_module_type_http_callout_init_result_Success);
  ASSERT_NE(callbacks_captured, nullptr);

  // Simulate a successful response.
  Http::ResponseHeaderMapPtr resp_headers(new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(std::move(resp_headers)));
  callbacks_captured->onSuccess(request, std::move(response));
}

// Test HTTP callout success after in-module cluster is cleared.
TEST_F(DynamicModuleClusterTest, HttpCalloutSuccessAfterInModuleClusterCleared) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(cluster, nullptr);

  cluster->initialize([] { return absl::OkStatus(); });
  cluster->preInitComplete();

  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_captured = &callbacks;
        return &request;
      });

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};
  auto callout_result = envoy_dynamic_module_callback_cluster_http_callout(
      cluster.get(), &callout_id, cluster_name, headers.data(), headers.size(), body, 5000);
  EXPECT_EQ(callout_result, envoy_dynamic_module_type_http_callout_init_result_Success);
  ASSERT_NE(callbacks_captured, nullptr);

  // Clear the in-module cluster pointer to simulate the cluster being destroyed.
  DynamicModuleClusterTestPeer::clearInModuleCluster(*cluster);

  // The callback should not invoke on_cluster_http_callout_done and should just clean up.
  Http::ResponseHeaderMapPtr resp_headers(new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(std::move(resp_headers)));
  callbacks_captured->onSuccess(request, std::move(response));
}

// Test HTTP callout failure after in-module cluster is cleared.
TEST_F(DynamicModuleClusterTest, HttpCalloutFailureAfterInModuleClusterCleared) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(cluster, nullptr);

  cluster->initialize([] { return absl::OkStatus(); });
  cluster->preInitComplete();

  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_captured = &callbacks;
        return &request;
      });

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};
  auto callout_result = envoy_dynamic_module_callback_cluster_http_callout(
      cluster.get(), &callout_id, cluster_name, headers.data(), headers.size(), body, 5000);
  EXPECT_EQ(callout_result, envoy_dynamic_module_type_http_callout_init_result_Success);
  ASSERT_NE(callbacks_captured, nullptr);

  // Clear the in-module cluster pointer to simulate the cluster being destroyed.
  DynamicModuleClusterTestPeer::clearInModuleCluster(*cluster);

  // The callback should not invoke on_cluster_http_callout_done and should just clean up.
  callbacks_captured->onFailure(request, Http::AsyncClient::FailureReason::Reset);
}

// Test that an HTTP callout failure reaches the module from a posted callback, and only while the
// cluster is alive.
TEST_F(DynamicModuleClusterTest, HttpCalloutFailureIsReportedFromAPostedCallback) {
  auto module = initInHooksModule();
  const auto callout_done_count = initInHooksFunction<size_t (*)()>(
      *module, "cluster_init_in_hooks_test_http_callout_done_count");
  for (const bool destroy_cluster : {false, true}) {
    auto result = createCluster(
        makeYamlConfigWithClusterConfig("cluster_init_in_hooks", "test", "pre_init_in_new"));
    ASSERT_OK(result);
    auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

    NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
    EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
        .WillOnce(testing::Return(&thread_local_cluster));
    Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
    Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
    EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
        .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                      const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
          callbacks_captured = &callbacks;
          return &request;
        });
    uint64_t callout_id = 0;
    std::vector<envoy_dynamic_module_type_module_http_header> headers = {
        {":method", 7, "GET", 3},
        {":path", 5, "/test", 5},
        {"host", 4, "example.com", 11},
    };
    EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success,
              envoy_dynamic_module_callback_cluster_http_callout(
                  cluster.get(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(),
                  {nullptr, 0}, 5000));
    ASSERT_NE(callbacks_captured, nullptr);

    Event::PostCb posted_cb;
    EXPECT_CALL(server_context_.dispatcher_, post(_))
        .WillOnce([&](Event::PostCb cb) { posted_cb = std::move(cb); })
        .WillRepeatedly([](Event::PostCb cb) { cb(); });
    callbacks_captured->onFailure(request, Http::AsyncClient::FailureReason::Reset);
    EXPECT_EQ(0, callout_done_count());

    if (destroy_cluster) {
      cluster.reset();
      result = absl::InternalError("cleanup");
    }
    posted_cb();
    EXPECT_EQ(destroy_cluster ? 0 : 1, callout_done_count());
    if (!destroy_cluster) {
      EXPECT_EQ(envoy_dynamic_module_type_http_callout_result_Reset,
                initInHooksFunction<int (*)()>(
                    *module, "cluster_init_in_hooks_test_last_http_callout_result")());
    }
  }
}

// Test adding hosts with locality information.
TEST_F(DynamicModuleClusterTest, AddHostsWithLocality) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  std::vector<std::string> addresses = {"127.0.0.1:10001", "127.0.0.1:10002"};
  std::vector<uint32_t> weights = {1, 2};
  std::vector<std::string> regions = {"us-east-1", "us-west-2"};
  std::vector<std::string> zones = {"us-east-1a", "us-west-2b"};
  std::vector<std::string> sub_zones = {"sub1", "sub2"};
  std::vector<std::vector<std::tuple<std::string, std::string, std::string>>> metadata;

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(cluster->addHosts(addresses, weights, regions, zones, sub_zones, metadata, hosts));
  EXPECT_EQ(2, hosts.size());
  EXPECT_EQ(2, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));

  // Verify localities are set correctly.
  EXPECT_EQ("us-east-1", hosts[0]->locality().region());
  EXPECT_EQ("us-east-1a", hosts[0]->locality().zone());
  EXPECT_EQ("sub1", hosts[0]->locality().sub_zone());
  EXPECT_EQ("us-west-2", hosts[1]->locality().region());
  EXPECT_EQ("us-west-2b", hosts[1]->locality().zone());
  EXPECT_EQ("sub2", hosts[1]->locality().sub_zone());

  // Verify hosts are in the priority set.
  EXPECT_EQ(2, cluster->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

// Hosts in the same locality share one Locality object, within and across addHosts calls.
TEST_F(DynamicModuleClusterTest, AddHostsSharesLocalityObject) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  std::vector<std::vector<std::tuple<std::string, std::string, std::string>>> metadata;
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(cluster->addHosts({"127.0.0.1:10001", "127.0.0.1:10002", "127.0.0.1:10003"},
                                {1, 1, 1}, {"us-east-1", "us-east-1", "us-east-1"},
                                {"us-east-1a", "us-east-1a", "us-east-1b"}, {"", "", ""}, metadata,
                                hosts));
  ASSERT_EQ(3, hosts.size());
  EXPECT_EQ(&hosts[0]->locality(), &hosts[1]->locality());
  EXPECT_NE(&hosts[0]->locality(), &hosts[2]->locality());
  EXPECT_EQ("us-east-1a", hosts[1]->locality().zone());
  EXPECT_EQ("us-east-1b", hosts[2]->locality().zone());

  std::vector<Upstream::HostSharedPtr> more_hosts;
  ASSERT_TRUE(cluster->addHosts({"127.0.0.1:10004"}, {1}, {"us-east-1"}, {"us-east-1a"}, {""},
                                metadata, more_hosts));
  ASSERT_EQ(1, more_hosts.size());
  EXPECT_EQ(&hosts[0]->locality(), &more_hosts[0]->locality());
}

// Test adding hosts with locality and metadata.
TEST_F(DynamicModuleClusterTest, AddHostsWithLocalityAndMetadata) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  std::vector<std::string> addresses = {"127.0.0.1:10001"};
  std::vector<uint32_t> weights = {1};
  std::vector<std::string> regions = {"us-east-1"};
  std::vector<std::string> zones = {"us-east-1a"};
  std::vector<std::string> sub_zones = {""};
  std::vector<std::vector<std::tuple<std::string, std::string, std::string>>> metadata = {
      {{"envoy.lb", "shard", "42"}, {"envoy.lb", "service", "my-service"}}};

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(cluster->addHosts(addresses, weights, regions, zones, sub_zones, metadata, hosts));
  EXPECT_EQ(1, hosts.size());

  // Verify metadata is set correctly.
  EXPECT_NE(nullptr, hosts[0]->metadata());
  const auto& filter_metadata = hosts[0]->metadata()->filter_metadata();
  auto it = filter_metadata.find("envoy.lb");
  ASSERT_NE(it, filter_metadata.end());
  EXPECT_THAT(it->second.fields(), UnorderedElementsAre(IsStructString("shard", "42"),
                                                        IsStructString("service", "my-service")));
}

// Test adding hosts with locality via the ABI callback.
TEST_F(DynamicModuleClusterTest, AddHostsWithLocalityABI) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  auto* cluster_ptr = static_cast<void*>(cluster.get());

  // Build the ABI parameters.
  envoy_dynamic_module_type_module_buffer addr1 = {"127.0.0.1:10001", 15};
  envoy_dynamic_module_type_module_buffer addr2 = {"127.0.0.1:10002", 15};
  envoy_dynamic_module_type_module_buffer addrs[] = {addr1, addr2};
  uint32_t weights[] = {1, 2};

  envoy_dynamic_module_type_module_buffer region1 = {"us-east-1", 9};
  envoy_dynamic_module_type_module_buffer region2 = {"us-west-2", 9};
  envoy_dynamic_module_type_module_buffer regions[] = {region1, region2};

  envoy_dynamic_module_type_module_buffer zone1 = {"zone-a", 6};
  envoy_dynamic_module_type_module_buffer zone2 = {"zone-b", 6};
  envoy_dynamic_module_type_module_buffer zones[] = {zone1, zone2};

  envoy_dynamic_module_type_module_buffer sub1 = {"", 0};
  envoy_dynamic_module_type_module_buffer sub2 = {"", 0};
  envoy_dynamic_module_type_module_buffer sub_zones[] = {sub1, sub2};

  envoy_dynamic_module_type_cluster_host_envoy_ptr result_ptrs[2] = {nullptr, nullptr};

  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_add_hosts(
      cluster_ptr, 0, addrs, weights, regions, zones, sub_zones, nullptr, 0, 2, result_ptrs));

  EXPECT_NE(nullptr, result_ptrs[0]);
  EXPECT_NE(nullptr, result_ptrs[1]);
}

// Test adding hosts with locality and metadata via the ABI callback.
TEST_F(DynamicModuleClusterTest, AddHostsWithLocalityAndMetadataABI) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* cluster_ptr = static_cast<void*>(cluster.get());

  envoy_dynamic_module_type_module_buffer addr1 = {"127.0.0.1:10001", 15};
  envoy_dynamic_module_type_module_buffer addrs[] = {addr1};
  uint32_t weights[] = {1};
  envoy_dynamic_module_type_module_buffer regions[] = {{"us-east-1", 9}};
  envoy_dynamic_module_type_module_buffer zones[] = {{"zone-a", 6}};
  envoy_dynamic_module_type_module_buffer sub_zones[] = {{"", 0}};

  // One metadata triple per host: (filter_name, key, value).
  envoy_dynamic_module_type_module_buffer metadata[] = {{"envoy.lb", 8}, {"shard", 5}, {"42", 2}};

  envoy_dynamic_module_type_cluster_host_envoy_ptr result_ptrs[1] = {nullptr};

  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_add_hosts(
      cluster_ptr, 0, addrs, weights, regions, zones, sub_zones, metadata, 1, 1, result_ptrs));

  EXPECT_NE(nullptr, result_ptrs[0]);

  // Verify metadata through the LB host metadata ABI callbacks.
  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  envoy_dynamic_module_type_envoy_buffer meta_result = {nullptr, 0};
  envoy_dynamic_module_type_module_buffer filter_name = {"envoy.lb", 8};
  envoy_dynamic_module_type_module_buffer key = {"shard", 5};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_metadata_string(
      lb_ptr, 0, 0, filter_name, key, &meta_result));
  EXPECT_EQ(2, meta_result.length);
  EXPECT_EQ("42", std::string(meta_result.ptr, meta_result.length));
}

// Test updating host health status.
TEST_F(DynamicModuleClusterTest, UpdateHostHealth) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  // Add a host first.
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts));
  EXPECT_EQ(1, hosts.size());

  // Host should initially be healthy (UNKNOWN = healthy).
  EXPECT_EQ(Upstream::Host::Health::Healthy, hosts[0]->coarseHealth());

  // Mark as unhealthy.
  EXPECT_TRUE(cluster->updateHostHealth(hosts[0], envoy_dynamic_module_type_host_health_Unhealthy));
  EXPECT_EQ(Upstream::Host::Health::Unhealthy, hosts[0]->coarseHealth());

  // Mark as degraded.
  EXPECT_TRUE(cluster->updateHostHealth(hosts[0], envoy_dynamic_module_type_host_health_Degraded));
  EXPECT_EQ(Upstream::Host::Health::Degraded, hosts[0]->coarseHealth());

  // Mark as healthy again.
  EXPECT_TRUE(cluster->updateHostHealth(hosts[0], envoy_dynamic_module_type_host_health_Healthy));
  EXPECT_EQ(Upstream::Host::Health::Healthy, hosts[0]->coarseHealth());

  // Null host returns false.
  EXPECT_FALSE(cluster->updateHostHealth(nullptr, envoy_dynamic_module_type_host_health_Unhealthy));
}

// Test update_host_health via the ABI callback.
TEST_F(DynamicModuleClusterTest, UpdateHostHealthABI) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* cluster_ptr = static_cast<void*>(cluster.get());

  // Add a host via ABI.
  envoy_dynamic_module_type_module_buffer addr = {"127.0.0.1:10001", 15};
  uint32_t weight = 1;
  envoy_dynamic_module_type_module_buffer empty = {"", 0};
  envoy_dynamic_module_type_cluster_host_envoy_ptr host_ptr = nullptr;
  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_add_hosts(
      cluster_ptr, 0, &addr, &weight, &empty, &empty, &empty, nullptr, 0, 1, &host_ptr));

  // Update to unhealthy via ABI.
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_update_host_health(
      cluster_ptr, host_ptr, envoy_dynamic_module_type_host_health_Unhealthy));

  // Verify via the LB health callback.
  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  EXPECT_EQ(envoy_dynamic_module_type_host_health_Unhealthy,
            envoy_dynamic_module_callback_cluster_lb_get_host_health(lb_ptr, 0, 0));

  // Invalid host pointer returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_update_host_health(
      cluster_ptr, nullptr, envoy_dynamic_module_type_host_health_Healthy));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_update_host_health(
      cluster_ptr, reinterpret_cast<void*>(0xDEAD), envoy_dynamic_module_type_host_health_Healthy));
}

// Test finding a host by address.
TEST_F(DynamicModuleClusterTest, FindHostByAddress) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  // Add hosts.
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 2}, hosts));

  // Find existing host by address.
  auto found = cluster->findHostByAddress("127.0.0.1:10001");
  EXPECT_NE(nullptr, found);
  EXPECT_EQ(hosts[0], found);

  found = cluster->findHostByAddress("127.0.0.1:10002");
  EXPECT_NE(nullptr, found);
  EXPECT_EQ(hosts[1], found);

  // Non-existent address returns nullptr.
  EXPECT_EQ(nullptr, cluster->findHostByAddress("127.0.0.1:99999"));
  EXPECT_EQ(nullptr, cluster->findHostByAddress(""));
}

// Test find_host_by_address via the ABI callback.
TEST_F(DynamicModuleClusterTest, FindHostByAddressABI) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* cluster_ptr = static_cast<void*>(cluster.get());

  // Add a host via ABI.
  envoy_dynamic_module_type_module_buffer addr = {"127.0.0.1:10001", 15};
  uint32_t weight = 1;
  envoy_dynamic_module_type_module_buffer empty = {"", 0};
  envoy_dynamic_module_type_cluster_host_envoy_ptr host_ptr = nullptr;
  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_add_hosts(
      cluster_ptr, 0, &addr, &weight, &empty, &empty, &empty, nullptr, 0, 1, &host_ptr));

  // Find by address via ABI.
  envoy_dynamic_module_type_module_buffer search_addr = {"127.0.0.1:10001", 15};
  auto found = envoy_dynamic_module_callback_cluster_find_host_by_address(cluster_ptr, search_addr);
  EXPECT_EQ(host_ptr, found);

  // Non-existent address returns nullptr.
  envoy_dynamic_module_type_module_buffer bad_addr = {"127.0.0.1:99999", 15};
  EXPECT_EQ(nullptr,
            envoy_dynamic_module_callback_cluster_find_host_by_address(cluster_ptr, bad_addr));
}

// Test that the cluster LB on_host_membership_update callback fires and provides host addresses.
TEST_F(DynamicModuleClusterTest, LbHostMembershipUpdate) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  // Create an LB. The cluster_no_op module implements on_cluster_lb_on_host_membership_update,
  // so the LB should register for membership updates.
  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  // Add hosts - this should trigger the membership update callback on the LB.
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 2}, hosts));

  // Verify the LB can now see the hosts.
  auto* lb_ptr = static_cast<void*>(lb_instance.get());
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(lb_ptr, 0));

  // Remove a host - should also trigger the membership update callback.
  EXPECT_EQ(1, cluster->removeHosts({hosts[0]}));
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(lb_ptr, 0));
}

// Test get_member_update_host_address callback returns correct addresses during update.
TEST_F(DynamicModuleClusterTest, LbMemberUpdateHostAddress) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  // When not in a membership update callback, the function should return false.
  envoy_dynamic_module_type_envoy_buffer addr_result = {nullptr, 0};
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_host_address(
      lb_ptr, 0, true, &addr_result));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_host_address(
      lb_ptr, 0, false, &addr_result));

  // Null parameters.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_host_address(
      nullptr, 0, true, &addr_result));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_host_address(
      lb_ptr, 0, true, nullptr));
}

// Test get_member_update_host returns the host pointers borrowed during a membership update.
TEST_F(DynamicModuleClusterTest, LbMemberUpdateHostPointer) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002", "127.0.0.1:10003"},
                             {1, 1, 1}, hosts));
  ASSERT_EQ(3, hosts.size());

  // Outside a membership update callback the borrowed vectors are null.
  EXPECT_EQ(nullptr,
            envoy_dynamic_module_callback_cluster_lb_get_member_update_host(lb_ptr, 0, true));
  EXPECT_EQ(nullptr,
            envoy_dynamic_module_callback_cluster_lb_get_member_update_host(lb_ptr, 0, false));

  // Simulate the vectors that Envoy borrows for the duration of the callback.
  Upstream::HostVector added{hosts[0], hosts[1]};
  Upstream::HostVector removed{hosts[2]};
  DynamicModuleClusterTestPeer::setMemberUpdateHosts(*lb_instance, &added, &removed);

  EXPECT_EQ(hosts[0].get(),
            envoy_dynamic_module_callback_cluster_lb_get_member_update_host(lb_ptr, 0, true));
  EXPECT_EQ(hosts[1].get(),
            envoy_dynamic_module_callback_cluster_lb_get_member_update_host(lb_ptr, 1, true));
  EXPECT_EQ(hosts[2].get(),
            envoy_dynamic_module_callback_cluster_lb_get_member_update_host(lb_ptr, 0, false));

  // Out-of-bounds index returns nullptr.
  EXPECT_EQ(nullptr,
            envoy_dynamic_module_callback_cluster_lb_get_member_update_host(lb_ptr, 2, true));
  EXPECT_EQ(nullptr,
            envoy_dynamic_module_callback_cluster_lb_get_member_update_host(lb_ptr, 1, false));

  // Null load balancer returns nullptr.
  EXPECT_EQ(nullptr,
            envoy_dynamic_module_callback_cluster_lb_get_member_update_host(nullptr, 0, true));

  // Once the callback ends the borrowed vectors are cleared and lookups return nullptr again.
  DynamicModuleClusterTestPeer::setMemberUpdateHosts(*lb_instance, nullptr, nullptr);
  EXPECT_EQ(nullptr,
            envoy_dynamic_module_callback_cluster_lb_get_member_update_host(lb_ptr, 0, true));
}

// Test get_member_update_host_packed_address returns the packed IP/port during a membership update.
TEST_F(DynamicModuleClusterTest, LbMemberUpdateHostPackedAddress) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  // Distinctive octets so every byte position is pinned, and the upper twelve bytes must stay
  // zeroed (no leftover from a previous v6 read), exercising the memset.
  auto v4_host = Upstream::makeTestHost(cluster->info(), "tcp://1.2.3.4:10001");
  // Distinctive bytes at both ends and the interior so a reversed/byte-swapped copy is caught.
  auto v6_host = Upstream::makeTestHost(cluster->info(), "tcp://[2001:db8:1122:3344::1]:10002");
  auto pipe_host = Upstream::makeTestHost(cluster->info(), "unix:///tmp/dynamic_modules_test");

  envoy_dynamic_module_type_packed_address addr{};

  // Outside a membership update callback the borrowed vectors are null, so the getter fails.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_host_packed_address(
      lb_ptr, 0, true, &addr));

  Upstream::HostVector added{v4_host, v6_host};
  Upstream::HostVector removed{pipe_host};
  DynamicModuleClusterTestPeer::setMemberUpdateHosts(*lb_instance, &added, &removed);

  // IPv6 host first: all sixteen bytes hold the address in network byte order. Reading it before
  // the IPv4 host leaves non-zero bytes in the buffer, so the IPv4 read below must zero them.
  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_member_update_host_packed_address(
      lb_ptr, 1, true, &addr));
  EXPECT_EQ(6, addr.family);
  EXPECT_EQ(10002, addr.port);
  const uint8_t expected_v6[16] = {0x20, 0x01, 0x0d, 0xb8, 0x11, 0x22, 0x33, 0x44,
                                   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
  for (size_t i = 0; i < 16; ++i) {
    EXPECT_EQ(expected_v6[i], addr.address_bytes[i]) << "v6 byte " << i;
  }

  // IPv4 host: address in the first four bytes (network byte order), the upper twelve zeroed by the
  // memset (which must clear the leftover IPv6 bytes above), port in host byte order.
  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_member_update_host_packed_address(
      lb_ptr, 0, true, &addr));
  EXPECT_EQ(4, addr.family);
  EXPECT_EQ(10001, addr.port);
  const uint8_t expected_v4[16] = {1, 2, 3, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  for (size_t i = 0; i < 16; ++i) {
    EXPECT_EQ(expected_v4[i], addr.address_bytes[i]) << "v4 byte " << i;
  }

  // A pipe (non-IP) address returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_host_packed_address(
      lb_ptr, 0, false, &addr));

  // Out-of-bounds index returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_host_packed_address(
      lb_ptr, 2, true, &addr));

  // Null load balancer and null result return false.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_host_packed_address(
      nullptr, 0, true, &addr));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_host_packed_address(
      lb_ptr, 0, true, nullptr));

  // Once the callback ends the borrowed vectors are cleared and the getter fails again.
  DynamicModuleClusterTestPeer::setMemberUpdateHosts(*lb_instance, nullptr, nullptr);
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_host_packed_address(
      lb_ptr, 0, true, &addr));
}

// Test hosts-per-locality is correctly maintained with locality-aware hosts.
TEST_F(DynamicModuleClusterTest, HostsPerLocalityWithLocality) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  // Add hosts with two different localities.
  std::vector<std::string> addresses = {"127.0.0.1:10001", "127.0.0.1:10002", "127.0.0.1:10003"};
  std::vector<uint32_t> weights = {1, 1, 1};
  std::vector<std::string> regions = {"us-east-1", "us-east-1", "us-west-2"};
  std::vector<std::string> zones = {"zone-a", "zone-a", "zone-b"};
  std::vector<std::string> sub_zones = {"", "", ""};
  std::vector<std::vector<std::tuple<std::string, std::string, std::string>>> metadata;

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(cluster->addHosts(addresses, weights, regions, zones, sub_zones, metadata, hosts));

  // Verify through the LB that locality grouping works.
  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  // Should have 2 locality buckets (the healthy hosts per locality).
  size_t locality_count = envoy_dynamic_module_callback_cluster_lb_get_locality_count(lb_ptr, 0);
  EXPECT_EQ(2, locality_count);

  // Verify locality info via host locality callback.
  envoy_dynamic_module_type_envoy_buffer region = {}, zone = {}, sub_zone = {};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_locality(lb_ptr, 0, 0, &region,
                                                                         &zone, &sub_zone));
  EXPECT_EQ("us-east-1", std::string(region.ptr, region.length));
}

// Test that update_host_health affects the healthy host list.
TEST_F(DynamicModuleClusterTest, UpdateHostHealthAffectsHealthyHosts) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 1}, hosts));

  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  // Both hosts should be healthy initially.
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(lb_ptr, 0));

  // Mark one as unhealthy.
  EXPECT_TRUE(cluster->updateHostHealth(hosts[0], envoy_dynamic_module_type_host_health_Unhealthy));

  // Now only one healthy host.
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(lb_ptr, 0));

  // Restore health.
  EXPECT_TRUE(cluster->updateHostHealth(hosts[0], envoy_dynamic_module_type_host_health_Healthy));
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(lb_ptr, 0));
}

// Test find_host_by_address on the cluster LB (worker thread).
TEST_F(DynamicModuleClusterTest, LbFindHostByAddress) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 2}, hosts));

  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  // Find existing host by address via the LB callback.
  envoy_dynamic_module_type_module_buffer addr1 = {"127.0.0.1:10001", 15};
  auto found = envoy_dynamic_module_callback_cluster_lb_find_host_by_address(lb_ptr, addr1);
  EXPECT_NE(nullptr, found);
  EXPECT_EQ(hosts[0].get(), found);

  envoy_dynamic_module_type_module_buffer addr2 = {"127.0.0.1:10002", 15};
  found = envoy_dynamic_module_callback_cluster_lb_find_host_by_address(lb_ptr, addr2);
  EXPECT_NE(nullptr, found);
  EXPECT_EQ(hosts[1].get(), found);

  // Non-existent address returns nullptr.
  envoy_dynamic_module_type_module_buffer bad_addr = {"127.0.0.1:99999", 15};
  EXPECT_EQ(nullptr,
            envoy_dynamic_module_callback_cluster_lb_find_host_by_address(lb_ptr, bad_addr));

  // Null parameters.
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_lb_find_host_by_address(nullptr, addr1));
  envoy_dynamic_module_type_module_buffer null_addr = {nullptr, 0};
  EXPECT_EQ(nullptr,
            envoy_dynamic_module_callback_cluster_lb_find_host_by_address(lb_ptr, null_addr));
}

// Test get_host returns a host pointer by index from all hosts regardless of health.
TEST_F(DynamicModuleClusterTest, LbGetHost) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 2}, hosts));

  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  // Get host by index from all hosts.
  auto host0 = envoy_dynamic_module_callback_cluster_lb_get_host(lb_ptr, 0, 0);
  EXPECT_NE(nullptr, host0);
  EXPECT_EQ(hosts[0].get(), host0);

  auto host1 = envoy_dynamic_module_callback_cluster_lb_get_host(lb_ptr, 0, 1);
  EXPECT_NE(nullptr, host1);
  EXPECT_EQ(hosts[1].get(), host1);

  // Out of bounds returns nullptr.
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_lb_get_host(lb_ptr, 0, 2));

  // Invalid priority returns nullptr.
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_lb_get_host(lb_ptr, 99, 0));

  // Null LB pointer returns nullptr.
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_lb_get_host(nullptr, 0, 0));
}

// Test get_host returns unhealthy hosts that get_healthy_host does not.
TEST_F(DynamicModuleClusterTest, LbGetHostIncludesUnhealthy) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 1}, hosts));

  // Mark first host as unhealthy.
  EXPECT_TRUE(cluster->updateHostHealth(hosts[0], envoy_dynamic_module_type_host_health_Unhealthy));

  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  // get_host should still return both hosts.
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(lb_ptr, 0));
  EXPECT_NE(nullptr, envoy_dynamic_module_callback_cluster_lb_get_host(lb_ptr, 0, 0));
  EXPECT_NE(nullptr, envoy_dynamic_module_callback_cluster_lb_get_host(lb_ptr, 0, 1));

  // get_healthy_host should only return one host.
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(lb_ptr, 0));
  EXPECT_NE(nullptr, envoy_dynamic_module_callback_cluster_lb_get_healthy_host(lb_ptr, 0, 0));
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_lb_get_healthy_host(lb_ptr, 0, 1));

  // The bulk getter reads the same healthy partition and returns only the healthy host.
  envoy_dynamic_module_type_cluster_host_envoy_ptr healthy[2] = {nullptr, nullptr};
  size_t healthy_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(lb_ptr, 0, healthy, 2,
                                                                         &healthy_size));
  EXPECT_EQ(1, healthy_size);
  EXPECT_EQ(hosts[1].get(), healthy[0]);
  EXPECT_EQ(nullptr, healthy[1]);
}

// Test that add_hosts supports adding hosts at a specific priority level.
TEST_F(DynamicModuleClusterTest, AddHostsToPriority) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  // Add hosts at priority 0.
  std::vector<Upstream::HostSharedPtr> hosts_p0;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts_p0, 0));

  // Add hosts at priority 1.
  std::vector<Upstream::HostSharedPtr> hosts_p1;
  ASSERT_TRUE(
      addSimpleHosts(*cluster, {"127.0.0.1:10002", "127.0.0.1:10003"}, {1, 1}, hosts_p1, 1));

  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  // Verify hosts at each priority level.
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(lb_ptr, 0));
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(lb_ptr, 1));

  // Verify priority set size.
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_priority_set_size(lb_ptr));
}

// Test add_hosts with priority via ABI callback.
TEST_F(DynamicModuleClusterTest, AddHostsWithPriorityABI) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* cluster_ptr = static_cast<void*>(cluster.get());

  // Add a host at priority 0.
  envoy_dynamic_module_type_module_buffer addr0 = {"127.0.0.1:10001", 15};
  uint32_t weight0 = 1;
  envoy_dynamic_module_type_module_buffer empty = {"", 0};
  envoy_dynamic_module_type_cluster_host_envoy_ptr host0 = nullptr;
  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_add_hosts(
      cluster_ptr, 0, &addr0, &weight0, &empty, &empty, &empty, nullptr, 0, 1, &host0));
  EXPECT_NE(nullptr, host0);

  // Add a host at priority 1.
  envoy_dynamic_module_type_module_buffer addr1 = {"127.0.0.1:10002", 15};
  uint32_t weight1 = 2;
  envoy_dynamic_module_type_cluster_host_envoy_ptr host1 = nullptr;
  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_add_hosts(
      cluster_ptr, 1, &addr1, &weight1, &empty, &empty, &empty, nullptr, 0, 1, &host1));
  EXPECT_NE(nullptr, host1);

  // Verify via LB.
  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(lb_ptr, 0));
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(lb_ptr, 1));
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_priority_set_size(lb_ptr));

  // Verify hosts can be found across priorities.
  envoy_dynamic_module_type_module_buffer search0 = {"127.0.0.1:10001", 15};
  EXPECT_EQ(host0, envoy_dynamic_module_callback_cluster_lb_find_host_by_address(lb_ptr, search0));
  envoy_dynamic_module_type_module_buffer search1 = {"127.0.0.1:10002", 15};
  EXPECT_EQ(host1, envoy_dynamic_module_callback_cluster_lb_find_host_by_address(lb_ptr, search1));
}

// Test add_hosts with locality and priority via ABI callback.
TEST_F(DynamicModuleClusterTest, AddHostsWithLocalityAndPriorityABI) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* cluster_ptr = static_cast<void*>(cluster.get());

  // Add a host at priority 1 with locality.
  envoy_dynamic_module_type_module_buffer addr = {"127.0.0.1:10001", 15};
  uint32_t weight = 1;
  envoy_dynamic_module_type_module_buffer region = {"us-east-1", 9};
  envoy_dynamic_module_type_module_buffer zone = {"zone-a", 6};
  envoy_dynamic_module_type_module_buffer sub_zone = {"", 0};
  envoy_dynamic_module_type_cluster_host_envoy_ptr host_ptr = nullptr;

  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_add_hosts(
      cluster_ptr, 1, &addr, &weight, &region, &zone, &sub_zone, nullptr, 0, 1, &host_ptr));
  EXPECT_NE(nullptr, host_ptr);

  // Verify via LB.
  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(lb_ptr, 0));
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(lb_ptr, 1));

  // Verify locality is correct at priority 1.
  envoy_dynamic_module_type_envoy_buffer result_region = {}, result_zone = {}, result_sub_zone = {};
  EXPECT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_host_locality(
      lb_ptr, 1, 0, &result_region, &result_zone, &result_sub_zone));
  EXPECT_EQ("us-east-1", std::string(result_region.ptr, result_region.length));
  EXPECT_EQ("zone-a", std::string(result_zone.ptr, result_zone.length));
}

// Test that update_host_health works correctly for hosts at non-zero priority levels.
TEST_F(DynamicModuleClusterTest, UpdateHostHealthAtNonZeroPriority) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  // Add hosts at priority 0 and priority 1.
  std::vector<Upstream::HostSharedPtr> hosts_p0;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts_p0, 0));
  std::vector<Upstream::HostSharedPtr> hosts_p1;
  ASSERT_TRUE(
      addSimpleHosts(*cluster, {"127.0.0.1:10002", "127.0.0.1:10003"}, {1, 1}, hosts_p1, 1));

  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());

  // All hosts should be healthy initially.
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(lb_ptr, 0));
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(lb_ptr, 1));

  // Mark a host at priority 1 as unhealthy.
  EXPECT_TRUE(
      cluster->updateHostHealth(hosts_p1[0], envoy_dynamic_module_type_host_health_Unhealthy));

  // Priority 0 should be unaffected, priority 1 should now have 1 healthy host.
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(lb_ptr, 0));
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(lb_ptr, 1));

  // Total hosts at priority 1 should still be 2.
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(lb_ptr, 1));

  // Restore health at priority 1.
  EXPECT_TRUE(
      cluster->updateHostHealth(hosts_p1[0], envoy_dynamic_module_type_host_health_Healthy));
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(lb_ptr, 1));
}

// The load balancer must register its membership update callback on the priority set supplied at
// construction, which production callers always fill with the worker local set from
// ``LoadBalancerParams``. Reference equality against the constructor argument proves the
// subscription target and would fail if the registration moved back to the cluster main set.
TEST_F(DynamicModuleClusterTest, LbMemberUpdateCbRegistersOnWorkerLocalPrioritySet) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);

  Upstream::PrioritySetImpl worker_local;
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, worker_local);

  EXPECT_EQ(&lb_instance->memberUpdatePrioritySet(), &worker_local);
  EXPECT_NE(&lb_instance->memberUpdatePrioritySet(), &cluster->prioritySet());
}

// Repeated construct, update, destroy cycle on the worker local priority set to cover the
// subscribe and unsubscribe paths under sanitizer builds.
TEST_F(DynamicModuleClusterTest, LbRepeatedConstructTeardownWithUpdates) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  Upstream::PrioritySetImpl worker_priority_set;
  worker_priority_set.getOrCreateHostSet(0);

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10101", "127.0.0.1:10102"}, {1, 1}, hosts));

  for (int i = 0; i < 16; ++i) {
    auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
    auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, worker_priority_set);

    Upstream::HostVectorSharedPtr all_hosts(new Upstream::HostVector{hosts[0]});
    worker_priority_set.updateHosts(
        0,
        Upstream::HostSetImpl::partitionHosts(all_hosts, Upstream::HostsPerLocalityImpl::empty()),
        {}, {hosts[0]}, {}, std::nullopt, std::nullopt);

    all_hosts = std::make_shared<Upstream::HostVector>(Upstream::HostVector{hosts[0], hosts[1]});
    worker_priority_set.updateHosts(
        0,
        Upstream::HostSetImpl::partitionHosts(all_hosts, Upstream::HostsPerLocalityImpl::empty()),
        {}, {hosts[1]}, {}, std::nullopt, std::nullopt);
  }
}

// =============================================================================
// Off-main-thread guard tests for cluster ABI callbacks.
// =============================================================================

// Verifies that `cluster_add_hosts` is fail-closed when called off the main thread.
TEST_F(DynamicModuleClusterTest, AddHostsOffMainThreadFailsClosed) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  envoy_dynamic_module_type_module_buffer addr = {"127.0.0.1:10001", 15};
  uint32_t weight = 1;
  envoy_dynamic_module_type_module_buffer empty = {"", 0};
  envoy_dynamic_module_type_cluster_host_envoy_ptr host_ptr = nullptr;
  void* cluster_ptr = cluster.get();

  EXPECT_ENVOY_BUG(
      {
        std::thread t([&] {
          EXPECT_FALSE(envoy_dynamic_module_callback_cluster_add_hosts(
              cluster_ptr, 0, &addr, &weight, &empty, &empty, &empty, nullptr, 0, 1, &host_ptr));
        });
        t.join();
      },
      "envoy_dynamic_module_callback_cluster_add_hosts must be called on the main thread");
}

TEST_F(DynamicModuleClusterTest, AddHostsWithHostnamesOffMainThreadFailsClosed) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  envoy_dynamic_module_type_module_buffer address = {"127.0.0.1:10001", 15};
  envoy_dynamic_module_type_module_buffer hostname = {"api.example.com", 15};
  uint32_t weight = 1;
  envoy_dynamic_module_type_module_buffer empty = {nullptr, 0};
  envoy_dynamic_module_type_cluster_host_envoy_ptr host_ptr = nullptr;
  void* cluster_ptr = cluster.get();

  EXPECT_ENVOY_BUG(
      {
        std::thread t([&] {
          EXPECT_FALSE(envoy_dynamic_module_callback_cluster_add_hosts_with_hostnames(
              cluster_ptr, 0, &address, &hostname, &weight, &empty, &empty, &empty, nullptr, 0, 1,
              &host_ptr));
        });
        t.join();
      },
      "envoy_dynamic_module_callback_cluster_add_hosts_with_hostnames must be called on the main "
      "thread");
}

// Verifies that `cluster_remove_hosts` is fail-closed when called off the main thread.
TEST_F(DynamicModuleClusterTest, RemoveHostsOffMainThreadFailsClosed) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  envoy_dynamic_module_type_cluster_host_envoy_ptr host_ptrs[1] = {nullptr};
  void* cluster_ptr = cluster.get();

  EXPECT_ENVOY_BUG(
      {
        std::thread t([&] {
          EXPECT_EQ(0u,
                    envoy_dynamic_module_callback_cluster_remove_hosts(cluster_ptr, host_ptrs, 1));
        });
        t.join();
      },
      "envoy_dynamic_module_callback_cluster_remove_hosts must be called on the main thread");
}

// Verifies that `cluster_update_host_health` is fail-closed when called off the main thread.
TEST_F(DynamicModuleClusterTest, UpdateHostHealthOffMainThreadFailsClosed) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  void* cluster_ptr = cluster.get();

  EXPECT_ENVOY_BUG(
      {
        std::thread t([&] {
          EXPECT_FALSE(envoy_dynamic_module_callback_cluster_update_host_health(
              cluster_ptr, nullptr, envoy_dynamic_module_type_host_health_Healthy));
        });
        t.join();
      },
      "envoy_dynamic_module_callback_cluster_update_host_health must be called on the main "
      "thread");
}

// Verifies that `cluster_pre_init_complete` is a safe no-op when called off the main thread.
TEST_F(DynamicModuleClusterTest, PreInitCompleteOffMainThreadFailsClosed) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  void* cluster_ptr = cluster.get();

  EXPECT_ENVOY_BUG(
      {
        std::thread t(
            [&] { envoy_dynamic_module_callback_cluster_pre_init_complete(cluster_ptr); });
        t.join();
      },
      "envoy_dynamic_module_callback_cluster_pre_init_complete must be called on the main thread");
}

// Verifies that `cluster_http_callout` fails closed off the main thread.
TEST_F(DynamicModuleClusterTest, HttpCalloutOffMainThreadFailsClosed) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);
  void* cluster_ptr = cluster.get();
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster(_)).Times(0);

  EXPECT_ENVOY_BUG(
      {
        std::thread t([&] {
          uint64_t callout_id = 0;
          EXPECT_EQ(
              envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest,
              envoy_dynamic_module_callback_cluster_http_callout(
                  cluster_ptr, &callout_id, {"test_cluster", 12}, nullptr, 0, {nullptr, 0}, 1000));
        });
        t.join();
      },
      "envoy_dynamic_module_callback_cluster_http_callout must be called on the main thread");
}

// Verifies that `cluster_use_persistent_host_map` is a safe no-op when called off the main thread.
TEST_F(DynamicModuleClusterTest, UsePersistentHostMapOffMainThreadFailsClosed) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  void* cluster_ptr = cluster.get();

  EXPECT_ENVOY_BUG(
      {
        std::thread t(
            [&] { envoy_dynamic_module_callback_cluster_use_persistent_host_map(cluster_ptr); });
        t.join();
      },
      "envoy_dynamic_module_callback_cluster_use_persistent_host_map must be called on the main "
      "thread");

  // The flat backing stays in use.
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts));
  EXPECT_EQ(nullptr, dynamic_cast<const Upstream::PersistentHostLookupMap*>(
                         cluster->prioritySet().crossPriorityHostMap().get()));
}

// Verifies that the cross-priority host map keeps working once `cluster_use_persistent_host_map`
// selects the persistent backing.
TEST_F(DynamicModuleClusterTest, UsePersistentHostMap) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  envoy_dynamic_module_callback_cluster_use_persistent_host_map(cluster.get());

  std::vector<std::string> addresses = {"127.0.0.1:10001", "127.0.0.1:10002"};
  std::vector<uint32_t> weights = {1, 2};
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, addresses, weights, hosts));
  const auto host_map = cluster->prioritySet().crossPriorityHostMap();
  EXPECT_NE(nullptr, dynamic_cast<const Upstream::PersistentHostLookupMap*>(host_map.get()));
  EXPECT_EQ(2, host_map->size());
  EXPECT_EQ(hosts[0], cluster->findHostByAddress("127.0.0.1:10001"));
  EXPECT_EQ(hosts[1], cluster->findHostByAddress("127.0.0.1:10002"));

  // Adding an address again is skipped based on the cross-priority host map.
  std::vector<Upstream::HostSharedPtr> duplicate_hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, duplicate_hosts));
  EXPECT_TRUE(duplicate_hosts.empty());
  EXPECT_EQ(2, cluster->prioritySet().crossPriorityHostMap()->size());

  EXPECT_EQ(1, cluster->removeHosts({hosts[0]}));
  EXPECT_EQ(1, cluster->prioritySet().crossPriorityHostMap()->size());
  EXPECT_EQ(nullptr, cluster->findHostByAddress("127.0.0.1:10001"));
  EXPECT_EQ(hosts[1], cluster->findHostByAddress("127.0.0.1:10002"));
}

// Verifies that `cluster_find_host_by_address` is fail-closed when called off the main thread.
TEST_F(DynamicModuleClusterTest, FindHostByAddressOffMainThreadFailsClosed) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  void* cluster_ptr = cluster.get();
  envoy_dynamic_module_type_module_buffer addr = {"127.0.0.1:10001", 15};

  EXPECT_ENVOY_BUG(
      {
        std::thread t([&] {
          EXPECT_EQ(nullptr,
                    envoy_dynamic_module_callback_cluster_find_host_by_address(cluster_ptr, addr));
        });
        t.join();
      },
      "envoy_dynamic_module_callback_cluster_find_host_by_address must be called on the main "
      "thread");
}

// Verifies the factory auto-freezes stat creation so `define_*` returns `Frozen` after init.
TEST_F(DynamicModuleClusterTest, MetricsFrozenAfterInit) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);

  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  EXPECT_TRUE(config->stat_creation_frozen_);

  envoy_dynamic_module_type_module_buffer name = {const_cast<char*>("frozen_counter"), 14};
  envoy_dynamic_module_type_module_buffer label = {const_cast<char*>("label"), 5};
  size_t out_id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_cluster_config_define_counter(config, name, nullptr, 0,
                                                                        &out_id));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_cluster_config_define_counter(config, name, &label, 1,
                                                                        &out_id));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_Frozen,
      envoy_dynamic_module_callback_cluster_config_define_gauge(config, name, nullptr, 0, &out_id));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_cluster_config_define_histogram(config, name, nullptr, 0,
                                                                          &out_id));
}

// Drives concurrent labeled increments from multiple threads to verify no data race in the
// registry's shared stat name pool. Run under `--config=tsan` to verify.
TEST_F(DynamicModuleClusterTest, MetricsConcurrentIncrementCounterVecNoRace) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  auto* config = cluster->config().get();
  unfreezeStatCreation(*config);

  envoy_dynamic_module_type_module_buffer name = {const_cast<char*>("race_counter"), 12};
  envoy_dynamic_module_type_module_buffer label_names = {const_cast<char*>("status"), 6};
  size_t counter_id = 0;
  ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_cluster_config_define_counter(config, name, &label_names,
                                                                        1, &counter_id));

  constexpr int kNumThreads = 8;
  constexpr int kIncrementsPerThread = 2000;

  // Pre-warm the test scope's counter cache so workers only hit the cache. `TestScope` uses an
  // unsynchronized map for counter caching that would otherwise race independently of the path
  // under test.
  for (int t = 0; t < kNumThreads; ++t) {
    const std::string label_value_str = absl::StrCat("worker_", t);
    envoy_dynamic_module_type_module_buffer label_value = {
        const_cast<char*>(label_value_str.data()), label_value_str.size()};
    ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success,
              envoy_dynamic_module_callback_cluster_config_increment_counter(config, counter_id,
                                                                             &label_value, 1, 0));
  }

  std::vector<std::thread> threads;
  threads.reserve(kNumThreads);
  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  for (int t = 0; t < kNumThreads; ++t) {
    threads.emplace_back([&, t]() {
      const std::string label_value_str = absl::StrCat("worker_", t);
      envoy_dynamic_module_type_module_buffer label_value = {
          const_cast<char*>(label_value_str.data()), label_value_str.size()};
      ready.fetch_add(1, std::memory_order_relaxed);
      while (!go.load(std::memory_order_acquire)) {
      }
      for (int i = 0; i < kIncrementsPerThread; ++i) {
        ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success,
                  envoy_dynamic_module_callback_cluster_config_increment_counter(
                      config, counter_id, &label_value, 1, 1));
      }
    });
  }
  while (ready.load(std::memory_order_acquire) < kNumThreads) {
  }
  go.store(true, std::memory_order_release);
  for (auto& th : threads) {
    th.join();
  }
}

// setHostData / getHostData return false when the priority is out of range.
TEST_F(DynamicModuleClusterTest, SetGetHostDataPriorityOutOfRange) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());

  // No priority has been populated, so any priority is out of range.
  EXPECT_FALSE(lb_instance->setHostData(/*priority=*/5, /*index=*/0, /*data=*/123));

  uintptr_t data = 0xAAA;
  EXPECT_FALSE(lb_instance->getHostData(/*priority=*/5, /*index=*/0, &data));
  // Output unchanged on the priority-out-of-range early return.
  EXPECT_EQ(0xAAAu, data);
}

// updateHostHealth returns false when the supplied host is not present in any priority set.
TEST_F(DynamicModuleClusterTest, UpdateHostHealthHostNotInAnyPriority) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Build a real host that is *not* part of any priority set. Reuse the cluster's own info object
  // so the host is well-formed.
  auto foreign_host = Upstream::makeTestHost(cluster->info(), "tcp://127.0.0.1:55555");
  EXPECT_FALSE(
      cluster->updateHostHealth(foreign_host, envoy_dynamic_module_type_host_health_Unhealthy));
}

// sendHttpCallout returns CannotCreateRequest synchronously when the module did not export
// on_cluster_http_callout_done, since there is no path for the response to be delivered.
TEST_F(DynamicModuleClusterTest, HttpCalloutRequestedWithoutDoneHook) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Strip the done hook to simulate a module that didn't implement it.
  cluster->config()->on_cluster_http_callout_done_ = nullptr;

  // No call to cluster_manager_.getThreadLocalCluster should occur — the early return fires first.
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster(_)).Times(0);

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};
  auto callout_result = envoy_dynamic_module_callback_cluster_http_callout(
      cluster.get(), &callout_id, cluster_name, headers.data(), headers.size(), body, 5000);
  EXPECT_EQ(callout_result, envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);
}

// chooseHost returns {nullptr} synchronously when the LB has no in-module instance (i.e. the
// module's on_cluster_lb_new returned null and in_module_lb_ remains unset).
TEST_F(DynamicModuleClusterTest, ChooseHostShortCircuitsWhenInModuleLbIsNull) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  DynamicModuleClusterTestPeer::clearInModuleLb(*lb_instance);

  auto response = lb_instance->chooseHost(nullptr);
  EXPECT_EQ(nullptr, response.host);
  EXPECT_EQ(nullptr, response.cancelable);
}

// DynamicModuleClusterHandle destruction is a no-op when the wrapped cluster pointer is already
// null (e.g. the handle was constructed from an empty shared_ptr).
TEST_F(DynamicModuleClusterTest, HandleDestructorIsNoOpWhenClusterIsNull) {
  // Nothing reaches the dispatcher because the destructor returns early.
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
  EXPECT_CALL(server_context_.dispatcher_, deleteInDispatcherThread(_)).Times(0);
  {
    DynamicModuleClusterHandle handle(nullptr);
  }
}

// The cluster destructor cancels any pending HTTP callouts before clearing them.
TEST_F(DynamicModuleClusterTest, DestructorCancelsPendingHttpCallouts) {
  auto result = createCluster(makeYamlConfig("cluster_no_op"));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  ASSERT_NE(nullptr, cluster);

  // Mock request whose cancel() we expect to be invoked when the cluster is destroyed.
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  EXPECT_CALL(request, cancel());

  DynamicModuleClusterTestPeer::injectPendingHttpCallout(*cluster, /*callout_id=*/42, &request);

  cluster.reset();
  // The thread-aware LB inside `result` still holds an internal handle to the cluster; reset it so
  // the cluster is actually destroyed inside this test body, where the EXPECT_CALL is in scope.
  result = absl::InternalError("cleanup");
}

std::set<std::string> addressesOf(const Upstream::HostVector& hosts) {
  std::set<std::string> addresses;
  for (const auto& host : hosts) {
    addresses.insert(host->address()->asString());
  }
  return addresses;
}

// The addresses in each bucket of a HostsPerLocality, in bucket order.
std::vector<std::set<std::string>> bucketsOf(const Upstream::HostsPerLocality& hosts_per_locality) {
  std::vector<std::set<std::string>> buckets;
  for (const auto& bucket : hosts_per_locality.get()) {
    buckets.push_back(addressesOf(bucket));
  }
  return buckets;
}

// Persistent partitions keep a different host order than a rebuild, so the comparison is by
// address.
void expectSamePartitions(const Upstream::HostSet& flat, const Upstream::HostSet& persistent) {
  EXPECT_EQ(addressesOf(flat.hosts()), addressesOf(persistent.hosts()));
  EXPECT_EQ(addressesOf(flat.healthyHosts()), addressesOf(persistent.healthyHosts()));
  EXPECT_EQ(addressesOf(flat.degradedHosts()), addressesOf(persistent.degradedHosts()));
  EXPECT_EQ(addressesOf(flat.excludedHosts()), addressesOf(persistent.excludedHosts()));
  EXPECT_EQ(flat.hostCounts().hosts, persistent.hostCounts().hosts);
  EXPECT_EQ(flat.hostCounts().healthy, persistent.hostCounts().healthy);
  EXPECT_EQ(flat.hostCounts().degraded, persistent.hostCounts().degraded);
  EXPECT_EQ(flat.hostCounts().excluded, persistent.hostCounts().excluded);
  EXPECT_EQ(bucketsOf(flat.hostsPerLocality()), bucketsOf(persistent.hostsPerLocality()));
  EXPECT_EQ(bucketsOf(flat.healthyHostsPerLocality()),
            bucketsOf(persistent.healthyHostsPerLocality()));
  EXPECT_EQ(bucketsOf(flat.degradedHostsPerLocality()),
            bucketsOf(persistent.degradedHostsPerLocality()));
  EXPECT_EQ(bucketsOf(flat.excludedHostsPerLocality()),
            bucketsOf(persistent.excludedHostsPerLocality()));
  EXPECT_EQ(flat.hostsPerLocality().hasLocalLocality(),
            persistent.hostsPerLocality().hasLocalLocality());
}

class DynamicModuleClusterPersistentPartitionsTest : public DynamicModuleClusterTest {
public:
  std::shared_ptr<DynamicModuleCluster> createDecCluster() {
    std::string yaml = makeYamlConfig("cluster_no_op");
    if (use_persistent_host_partitions_) {
      yaml += "    use_persistent_host_partitions: true\n";
    }
    auto result = createCluster(yaml);
    EXPECT_TRUE(result.ok()) << result.status().message();
    auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
    clusters_.push_back(std::move(*result));
    return cluster;
  }

  void enablePersistentPartitions() { use_persistent_host_partitions_ = true; }

  static bool isPersistent(const Upstream::HostSet& host_set) {
    return dynamic_cast<const PersistentHostSet*>(&host_set) != nullptr;
  }

  bool use_persistent_host_partitions_{};
  std::vector<std::pair<Upstream::ClusterSharedPtr, Upstream::ThreadAwareLoadBalancerPtr>>
      clusters_;
};

// The cluster opts in only when its config sets use_persistent_host_partitions.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, OptInFollowsConfig) {
  auto flat = createDecCluster();
  enablePersistentPartitions();
  auto persistent = createDecCluster();

  EXPECT_FALSE(isPersistent(*flat->prioritySet().hostSetsPerPriority()[0]));
  EXPECT_TRUE(isPersistent(*persistent->prioritySet().hostSetsPerPriority()[0]));

  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*persistent, {"127.0.0.1:10001"}, {1}, hosts, 1));
  EXPECT_TRUE(isPersistent(*persistent->prioritySet().hostSetsPerPriority()[1]));
  EXPECT_NE(nullptr, persistent->prioritySet().hostSetsPerPriority()[1]->snapshot());
  EXPECT_EQ(nullptr, flat->prioritySet().hostSetsPerPriority()[0]->snapshot());
}

// Membership callbacks carry the same delta as the rebuild path, and a health change reports an
// empty delta.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, CallbacksCarryTheDelta) {
  enablePersistentPartitions();
  auto cluster = createDecCluster();

  std::vector<std::pair<std::set<std::string>, std::set<std::string>>> member_updates;
  auto member_cb = cluster->prioritySet().addMemberUpdateCb(
      [&](const Upstream::HostVector& added, const Upstream::HostVector& removed) {
        member_updates.emplace_back(addressesOf(added), addressesOf(removed));
      });
  std::vector<uint32_t> priority_updates;
  auto priority_cb = cluster->prioritySet().addPriorityUpdateCb(
      [&](uint32_t priority, const Upstream::HostVector&, const Upstream::HostVector&) {
        priority_updates.push_back(priority);
      });

  std::vector<Upstream::HostSharedPtr> p0_hosts;
  ASSERT_TRUE(
      addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 1}, p0_hosts, 0));
  std::vector<Upstream::HostSharedPtr> p1_hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10003"}, {1}, p1_hosts, 1));
  EXPECT_TRUE(
      cluster->updateHostHealth(p0_hosts[0], envoy_dynamic_module_type_host_health_Unhealthy));
  EXPECT_EQ(2, cluster->removeHosts({p0_hosts[1], p1_hosts[0]}));

  const std::vector<std::pair<std::set<std::string>, std::set<std::string>>> expected_members = {
      {{"127.0.0.1:10001", "127.0.0.1:10002"}, {}},
      {{"127.0.0.1:10003"}, {}},
      {{}, {}},
      {{}, {"127.0.0.1:10002"}},
      {{}, {"127.0.0.1:10003"}},
  };
  EXPECT_EQ(expected_members, member_updates);
  EXPECT_EQ((std::vector<uint32_t>{0, 1, 0, 0, 1}), priority_updates);

  EXPECT_EQ(nullptr, cluster->findHostByAddress("127.0.0.1:10002"));
  EXPECT_EQ(nullptr, cluster->findHostByAddress("127.0.0.1:10003"));
  EXPECT_EQ(p0_hosts[0], cluster->findHostByAddress("127.0.0.1:10001"));
  EXPECT_EQ(1, DynamicModuleClusterTestPeer::getHostMapSize(*cluster));
}

// A change at one priority leaves the other priority's flat views untouched, and the load balancer
// callbacks read the patched partitions.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, OtherPrioritiesAreNotRebuilt) {
  enablePersistentPartitions();
  auto cluster = createDecCluster();

  std::vector<Upstream::HostSharedPtr> p0_hosts;
  ASSERT_TRUE(
      addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 1}, p0_hosts, 0));
  std::vector<Upstream::HostSharedPtr> p1_hosts;
  ASSERT_TRUE(
      addSimpleHosts(*cluster, {"127.0.0.1:10003", "127.0.0.1:10004"}, {1, 1}, p1_hosts, 1));

  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());
  const auto* p0_hosts_ptr = cluster->prioritySet().hostSetsPerPriority()[0]->hostsPtr().get();

  EXPECT_TRUE(
      cluster->updateHostHealth(p1_hosts[0], envoy_dynamic_module_type_host_health_Unhealthy));
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(lb_ptr, 1));
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(lb_ptr, 1));

  EXPECT_TRUE(
      cluster->updateHostHealth(p1_hosts[1], envoy_dynamic_module_type_host_health_Degraded));
  EXPECT_EQ(0, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(lb_ptr, 1));
  EXPECT_EQ(1, cluster->prioritySet().hostSetsPerPriority()[1]->hostCounts().degraded);

  EXPECT_EQ(1, cluster->removeHosts({p1_hosts[0]}));
  EXPECT_EQ(1, envoy_dynamic_module_callback_cluster_lb_get_hosts_count(lb_ptr, 1));
  EXPECT_EQ(p0_hosts_ptr, cluster->prioritySet().hostSetsPerPriority()[0]->hostsPtr().get());
  EXPECT_EQ(2, envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(lb_ptr, 0));
}

// Callers resolve a health update's host through the cluster, so a host outside it is a bug. The
// update fails without scanning the host sets.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, HealthUpdateForForeignHost) {
  enablePersistentPartitions();
  auto cluster = createDecCluster();
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts));

  auto foreign_host = Upstream::makeTestHost(cluster->info(), "tcp://127.0.0.1:55555");
  EXPECT_ENVOY_BUG(EXPECT_FALSE(cluster->updateHostHealth(
                       foreign_host, envoy_dynamic_module_type_host_health_Unhealthy)),
                   "health update for a host the persistent host set does not hold");
  EXPECT_EQ(1, cluster->prioritySet().hostSetsPerPriority()[0]->hostCounts().healthy);
}

// The module opts the cluster in from on_cluster_config_new, without the config field.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, ModuleOptInDuringConfigNew) {
  auto result = createCluster(makeYamlConfig("cluster_no_op", "use_persistent_host_partitions"));
  ASSERT_TRUE(result.ok()) << result.status().message();
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  clusters_.push_back(std::move(*result));

  EXPECT_EQ(reinterpret_cast<envoy_dynamic_module_type_cluster_config_module_ptr>(0x5),
            cluster->config()->in_module_config_);
  EXPECT_TRUE(cluster->config()->use_persistent_host_partitions_);
  EXPECT_TRUE(isPersistent(*cluster->prioritySet().hostSetsPerPriority()[0]));
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts, 1));
  EXPECT_TRUE(isPersistent(*cluster->prioritySet().hostSetsPerPriority()[1]));
  EXPECT_NE(nullptr, cluster->prioritySet().hostSetsPerPriority()[1]->snapshot());
}

// The host sets exist once on_cluster_config_new returns, so a later request is refused.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, ModuleOptInAfterConfigNewIsRefused) {
  auto cluster = createDecCluster();
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_config_use_persistent_host_partitions(
      cluster->config().get()));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_cluster_config_use_persistent_host_partitions(nullptr));
  EXPECT_FALSE(cluster->config()->use_persistent_host_partitions_);
  EXPECT_FALSE(isPersistent(*cluster->prioritySet().hostSetsPerPriority()[0]));
}

// Native load balancing policies read the flat host vectors on every update, so the module's
// request is refused and the cluster keeps flat host sets.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, ModuleOptInRefusedForNativeLbPolicy) {
  const std::string yaml = R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: ROUND_ROBIN
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      name: cluster_no_op
    cluster_name: use_persistent_host_partitions
)EOF";
  auto result = createCluster(yaml);
  ASSERT_TRUE(result.ok()) << result.status().message();
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);
  clusters_.push_back(std::move(*result));

  EXPECT_EQ(reinterpret_cast<envoy_dynamic_module_type_cluster_config_module_ptr>(0x6),
            cluster->config()->in_module_config_);
  EXPECT_FALSE(cluster->config()->use_persistent_host_partitions_);
  EXPECT_FALSE(isPersistent(*cluster->prioritySet().hostSetsPerPriority()[0]));
}

// Native load balancing policies read the flat host vectors on every update, so the option is
// rejected for them.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, RequiresClusterProvidedLbPolicy) {
  for (const std::string policy :
       {"ROUND_ROBIN", "LEAST_REQUEST", "RANDOM", "RING_HASH", "MAGLEV"}) {
    SCOPED_TRACE(policy);
    const std::string yaml = fmt::format(R"EOF(
name: test_cluster
connect_timeout: 0.25s
lb_policy: {}
cluster_type:
  name: envoy.clusters.dynamic_modules
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_modules.v3.ClusterConfig
    dynamic_module_config:
      name: cluster_no_op
    cluster_name: test
    use_persistent_host_partitions: true
)EOF",
                                         policy);
    EXPECT_THAT(
        createCluster(yaml),
        HasStatusMessage(HasSubstr(
            "use_persistent_host_partitions requires LB policy CLUSTER_PROVIDED, got " + policy)));
  }
}

// With a health checker, initialization and health check results re-partition inside the
// persistent host sets, so every priority keeps handing workers snapshots.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, HealthCheckerKeepsPersistentPartitions) {
  enablePersistentPartitions();
  auto cluster = createDecCluster();
  auto health_checker = std::make_shared<NiceMock<Upstream::MockHealthChecker>>();
  cluster->setHealthChecker(health_checker);
  std::vector<Upstream::HostSharedPtr> p0_hosts;
  ASSERT_TRUE(
      addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 1}, p0_hosts, 0));
  std::vector<Upstream::HostSharedPtr> p1_hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10003"}, {1}, p1_hosts, 1));
  const auto& host_sets = cluster->prioritySet().hostSetsPerPriority();
  const auto expect_snapshots = [&]() {
    for (const auto& host_set : host_sets) {
      EXPECT_TRUE(isPersistent(*host_set));
      EXPECT_NE(nullptr, host_set->snapshot());
    }
  };

  // Initialization waits for the first check of every host, then reloads every priority.
  bool initialized = false;
  cluster->initialize([&initialized] {
    initialized = true;
    return absl::OkStatus();
  });
  envoy_dynamic_module_callback_cluster_pre_init_complete(cluster.get());
  p0_hosts[0]->healthFlagSet(Upstream::Host::HealthFlag::FAILED_ACTIVE_HC);
  for (const auto& host : {p0_hosts[0], p0_hosts[1], p1_hosts[0]}) {
    health_checker->runCallbacks(host, Upstream::HealthTransition::Unchanged,
                                 Upstream::HealthState::Healthy);
  }
  ASSERT_TRUE(initialized);
  expect_snapshots();
  EXPECT_EQ(1, host_sets[0]->hostCounts().healthy);
  EXPECT_EQ(1, host_sets[1]->hostCounts().healthy);

  // A changed result for a member re-partitions that host.
  p0_hosts[0]->healthFlagClear(Upstream::Host::HealthFlag::FAILED_ACTIVE_HC);
  health_checker->runCallbacks(p0_hosts[0], Upstream::HealthTransition::Changed,
                               Upstream::HealthState::Healthy);
  expect_snapshots();
  EXPECT_EQ(2, host_sets[0]->hostCounts().healthy);

  // A changed result for a host the cluster no longer holds changes nothing.
  auto foreign_host = Upstream::makeTestHost(cluster->info(), "tcp://127.0.0.1:55555");
  foreign_host->healthFlagSet(Upstream::Host::HealthFlag::FAILED_ACTIVE_HC);
  health_checker->runCallbacks(foreign_host, Upstream::HealthTransition::Changed,
                               Upstream::HealthState::Unhealthy);
  expect_snapshots();
  EXPECT_EQ(2, host_sets[0]->hostCounts().healthy);
}

// During a membership update the load balancer reports the hosts whose health changed, with their
// priority and current health, when every updated priority keeps persistent partitions.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, HealthChangedHostsDuringMemberUpdate) {
  enablePersistentPartitions();
  auto cluster = createDecCluster();
  std::vector<Upstream::HostSharedPtr> p0_hosts;
  ASSERT_TRUE(
      addSimpleHosts(*cluster, {"127.0.0.1:10001", "127.0.0.1:10002"}, {1, 1}, p0_hosts, 0));
  std::vector<Upstream::HostSharedPtr> p1_hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10003"}, {1}, p1_hosts, 1));

  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());
  const Upstream::HostVector none;
  size_t count = 0;
  uint32_t priority = 0;
  envoy_dynamic_module_type_host_health health = envoy_dynamic_module_type_host_health_Healthy;

  // Outside the callback nothing is reported.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host_count(
      lb_ptr, &count));
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host(
                         lb_ptr, 0, &priority, &health));

  EXPECT_TRUE(
      cluster->updateHostHealth(p0_hosts[0], envoy_dynamic_module_type_host_health_Degraded));
  EXPECT_TRUE(
      cluster->updateHostHealth(p1_hosts[0], envoy_dynamic_module_type_host_health_Unhealthy));
  DynamicModuleClusterTestPeer::setMemberUpdateHosts(*lb_instance, &none, &none);
  DynamicModuleClusterTestPeer::setUpdatedPriorities(*lb_instance, {0, 1});
  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host_count(
      lb_ptr, &count));
  EXPECT_EQ(2, count);
  EXPECT_EQ(p0_hosts[0].get(),
            envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host(
                lb_ptr, 0, &priority, &health));
  EXPECT_EQ(0, priority);
  EXPECT_EQ(envoy_dynamic_module_type_host_health_Degraded, health);
  EXPECT_EQ(p1_hosts[0].get(),
            envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host(
                lb_ptr, 1, &priority, &health));
  EXPECT_EQ(1, priority);
  EXPECT_EQ(envoy_dynamic_module_type_host_health_Unhealthy, health);
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host(
                         lb_ptr, 2, &priority, &health));

  // Null arguments are rejected.
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host_count(
      nullptr, &count));
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host_count(
      lb_ptr, nullptr));
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host(
                         nullptr, 0, &priority, &health));
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host(
                         lb_ptr, 0, nullptr, &health));
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host(
                         lb_ptr, 0, &priority, nullptr));

  // Until the cluster manager hands the snapshot out, a membership update still reports the health
  // changes before it. The real membership callback it fires ends the simulated one, so start
  // another.
  EXPECT_EQ(1, cluster->removeHosts({p0_hosts[1]}));
  DynamicModuleClusterTestPeer::setMemberUpdateHosts(*lb_instance, &none, &none);
  DynamicModuleClusterTestPeer::setUpdatedPriorities(*lb_instance, {0});
  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host_count(
      lb_ptr, &count));
  EXPECT_EQ(1, count);

  // After a hand-out, a membership-only update reports no health changes.
  cluster->prioritySet().hostSetsPerPriority()[0]->snapshot();
  std::vector<Upstream::HostSharedPtr> more_hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10004"}, {1}, more_hosts, 0));
  DynamicModuleClusterTestPeer::setMemberUpdateHosts(*lb_instance, &none, &none);
  DynamicModuleClusterTestPeer::setUpdatedPriorities(*lb_instance, {0});
  ASSERT_TRUE(envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host_count(
      lb_ptr, &count));
  EXPECT_EQ(0, count);

  // A priority that does not exist makes the answer unknown.
  DynamicModuleClusterTestPeer::setUpdatedPriorities(*lb_instance, {5});
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host_count(
      lb_ptr, &count));
  DynamicModuleClusterTestPeer::setMemberUpdateHosts(*lb_instance, nullptr, nullptr);
}

// A cluster without persistent partitions cannot say which hosts changed health.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, HealthChangedHostsUnknownWithoutOptIn) {
  auto cluster = createDecCluster();
  std::vector<Upstream::HostSharedPtr> hosts;
  ASSERT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts));
  EXPECT_TRUE(cluster->updateHostHealth(hosts[0], envoy_dynamic_module_type_host_health_Degraded));

  auto handle = std::make_shared<DynamicModuleClusterHandle>(cluster);
  auto lb_instance = std::make_unique<DynamicModuleLoadBalancer>(handle, cluster->prioritySet());
  auto* lb_ptr = static_cast<void*>(lb_instance.get());
  const Upstream::HostVector none;
  DynamicModuleClusterTestPeer::setMemberUpdateHosts(*lb_instance, &none, &none);
  DynamicModuleClusterTestPeer::setUpdatedPriorities(*lb_instance, {0});
  size_t count = 0;
  uint32_t priority = 0;
  envoy_dynamic_module_type_host_health health = envoy_dynamic_module_type_host_health_Healthy;
  EXPECT_FALSE(envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host_count(
      lb_ptr, &count));
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host(
                         lb_ptr, 0, &priority, &health));
  DynamicModuleClusterTestPeer::setMemberUpdateHosts(*lb_instance, nullptr, nullptr);
}

// Random adds, removals and health changes across priorities and localities leave a persistent
// cluster with the same partitions as a cluster that rebuilds them.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, RandomUpdatesMatchRebuild) {
  *server_context_.local_info_.node_.mutable_locality() =
      Upstream::Locality("region-a", "zone-b", "");
  auto flat = createDecCluster();
  enablePersistentPartitions();
  auto persistent = createDecCluster();
  ASSERT_TRUE(isPersistent(*persistent->prioritySet().hostSetsPerPriority()[0]));

  std::vector<std::pair<std::set<std::string>, std::set<std::string>>> flat_updates;
  std::vector<std::pair<std::set<std::string>, std::set<std::string>>> persistent_updates;
  auto flat_cb = flat->prioritySet().addMemberUpdateCb(
      [&](const Upstream::HostVector& added, const Upstream::HostVector& removed) {
        flat_updates.emplace_back(addressesOf(added), addressesOf(removed));
      });
  auto persistent_cb = persistent->prioritySet().addMemberUpdateCb(
      [&](const Upstream::HostVector& added, const Upstream::HostVector& removed) {
        persistent_updates.emplace_back(addressesOf(added), addressesOf(removed));
      });

  const std::vector<std::string> zones = {"zone-a", "zone-b", "zone-c"};
  const std::vector<envoy_dynamic_module_type_host_health> health_states = {
      envoy_dynamic_module_type_host_health_Healthy, envoy_dynamic_module_type_host_health_Degraded,
      envoy_dynamic_module_type_host_health_Unhealthy};
  std::mt19937 rng(42);
  uint32_t max_excluded_hosts = 0;
  auto address = [](size_t i) { return absl::StrCat("127.0.0.1:", 20000 + i); };

  for (int step = 0; step < 300; ++step) {
    const uint32_t op = rng() % 3;
    if (op == 0) {
      std::vector<std::string> addresses, regions, zone_names, sub_zones;
      std::vector<uint32_t> weights;
      const size_t count = 1 + rng() % 4;
      for (size_t i = 0; i < count; ++i) {
        addresses.push_back(address(rng() % 60));
        weights.push_back(1 + rng() % 3);
        regions.push_back("region-a");
        zone_names.push_back(zones[rng() % zones.size()]);
        sub_zones.push_back("");
      }
      const uint32_t priority = rng() % 2;
      std::vector<Upstream::HostSharedPtr> flat_added, persistent_added;
      ASSERT_TRUE(flat->addHosts(addresses, weights, regions, zone_names, sub_zones, {}, flat_added,
                                 priority));
      ASSERT_TRUE(persistent->addHosts(addresses, weights, regions, zone_names, sub_zones, {},
                                       persistent_added, priority));
      ASSERT_EQ(flat_added.size(), persistent_added.size());
    } else if (op == 1) {
      std::vector<Upstream::HostSharedPtr> flat_removed, persistent_removed;
      const size_t count = 1 + rng() % 3;
      for (size_t i = 0; i < count; ++i) {
        const std::string target = address(rng() % 60);
        flat_removed.push_back(flat->findHostByAddress(target));
        persistent_removed.push_back(persistent->findHostByAddress(target));
      }
      ASSERT_EQ(flat->removeHosts(flat_removed), persistent->removeHosts(persistent_removed));
    } else {
      const std::string target = address(rng() % 60);
      const auto health = health_states[rng() % health_states.size()];
      const bool pending_health_check = rng() % 2 == 0;
      auto flat_host = flat->findHostByAddress(target);
      auto persistent_host = persistent->findHostByAddress(target);
      ASSERT_EQ(flat_host == nullptr, persistent_host == nullptr);
      if (flat_host != nullptr) {
        for (const auto& host : {flat_host, persistent_host}) {
          // A host that waits for its first health check has both flags.
          for (const auto flag : {Upstream::Host::HealthFlag::FAILED_ACTIVE_HC,
                                  Upstream::Host::HealthFlag::PENDING_ACTIVE_HC}) {
            if (pending_health_check) {
              host->healthFlagSet(flag);
            } else {
              host->healthFlagClear(flag);
            }
          }
        }
        ASSERT_TRUE(flat->updateHostHealth(flat_host, health));
        ASSERT_TRUE(persistent->updateHostHealth(persistent_host, health));
      }
    }

    const auto& flat_sets = flat->prioritySet().hostSetsPerPriority();
    const auto& persistent_sets = persistent->prioritySet().hostSetsPerPriority();
    ASSERT_EQ(flat_sets.size(), persistent_sets.size());
    for (size_t p = 0; p < flat_sets.size(); ++p) {
      SCOPED_TRACE(absl::StrCat("step ", step, " priority ", p));
      expectSamePartitions(*flat_sets[p], *persistent_sets[p]);
      max_excluded_hosts =
          std::max<uint32_t>(max_excluded_hosts, flat_sets[p]->hostCounts().excluded);
    }
    ASSERT_EQ(flat_updates, persistent_updates) << "step " << step;
  }
  EXPECT_GT(max_excluded_hosts, 1);
}

// Adds one host per entry of `zones`, on consecutive ports from `first_port`.
std::vector<Upstream::HostSharedPtr> addHostsInZones(DynamicModuleCluster& cluster,
                                                     const std::vector<std::string>& zones,
                                                     uint32_t first_port, uint32_t priority = 0) {
  std::vector<std::string> addresses;
  for (size_t i = 0; i < zones.size(); ++i) {
    addresses.push_back(absl::StrCat("127.0.0.1:", first_port + i));
  }
  const std::vector<std::string> empty_strings(zones.size());
  std::vector<Upstream::HostSharedPtr> hosts;
  EXPECT_TRUE(cluster.addHosts(addresses, std::vector<uint32_t>(zones.size(), 1), empty_strings,
                               zones, empty_strings, {}, hosts, priority));
  return hosts;
}

// Every per-locality list puts Envoy's own locality first and sorts the others, whatever order the
// module adds the hosts in, and keeps that through health changes and removals.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, LocalLocalityIsFirst) {
  *server_context_.local_info_.node_.mutable_locality() = Upstream::Locality("", "zone-b", "");
  using Buckets = std::vector<std::set<std::string>>;

  for (const bool persistent : {false, true}) {
    use_persistent_host_partitions_ = persistent;
    for (const uint32_t priority : {0, 1}) {
      SCOPED_TRACE(absl::StrCat(persistent ? "persistent" : "flat", " priority ", priority));
      auto cluster = createDecCluster();
      const auto expect_buckets = [&](bool has_local_locality, const Buckets& all,
                                      const Buckets& healthy, const Buckets& degraded,
                                      const Buckets& excluded) {
        const auto& host_set = *cluster->prioritySet().hostSetsPerPriority()[priority];
        // A worker reads the lists from its own copy of the host set.
        Upstream::PrioritySetImpl worker;
        worker.setHostSetFactory(persistent ? &PersistentHostSet::create : nullptr);
        worker.updateHosts(
            priority,
            persistent ? Upstream::HostSetImpl::snapshotUpdateHostsParams(host_set.snapshot())
                       : Upstream::HostSetImpl::updateHostsParams(host_set),
            nullptr, {}, {}, std::nullopt, std::nullopt);
        const Upstream::HostSet& worker_host_set = *worker.hostSetsPerPriority()[priority];
        for (const Upstream::HostSet* view : {&host_set, &worker_host_set}) {
          EXPECT_EQ(all, bucketsOf(view->hostsPerLocality()));
          EXPECT_EQ(healthy, bucketsOf(view->healthyHostsPerLocality()));
          EXPECT_EQ(degraded, bucketsOf(view->degradedHostsPerLocality()));
          EXPECT_EQ(excluded, bucketsOf(view->excludedHostsPerLocality()));
          EXPECT_EQ(has_local_locality, view->hostsPerLocality().hasLocalLocality());
          EXPECT_EQ(has_local_locality, view->healthyHostsPerLocality().hasLocalLocality());
          EXPECT_EQ(has_local_locality, view->degradedHostsPerLocality().hasLocalLocality());
          EXPECT_EQ(has_local_locality, view->excludedHostsPerLocality().hasLocalLocality());
        }
      };
      const std::string a = "127.0.0.1:10001";
      const std::string b = "127.0.0.1:10002";
      const std::string c = "127.0.0.1:10000";

      const auto remote_hosts = addHostsInZones(*cluster, {"zone-c", "zone-a"}, 10000, priority);
      ASSERT_EQ(2, remote_hosts.size());
      expect_buckets(false, {{a}, {c}}, {{a}, {c}}, {{}, {}}, {{}, {}});

      const auto local_hosts = addHostsInZones(*cluster, {"zone-b"}, 10002, priority);
      ASSERT_EQ(1, local_hosts.size());
      expect_buckets(true, {{b}, {a}, {c}}, {{b}, {a}, {c}}, {{}, {}, {}}, {{}, {}, {}});

      // The local locality keeps its place while none of its hosts is healthy. The flag puts both
      // hosts in the excluded list too.
      for (const auto& host : {local_hosts[0], remote_hosts[0]}) {
        host->healthFlagSet(Upstream::Host::HealthFlag::PENDING_ACTIVE_HC);
        ASSERT_TRUE(
            cluster->updateHostHealth(host, envoy_dynamic_module_type_host_health_Degraded));
      }
      expect_buckets(true, {{b}, {a}, {c}}, {{}, {a}, {}}, {{b}, {}, {c}}, {{b}, {}, {c}});

      EXPECT_EQ(1, cluster->removeHosts(local_hosts));
      expect_buckets(false, {{a}, {c}}, {{a}, {}}, {{}, {c}}, {{}, {c}});
    }
  }
}

// The local cluster can only have hosts at priority 0, as with other cluster types.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, LocalClusterRejectsNonZeroPriority) {
  server_context_.cluster_manager_.local_cluster_name_ = "test_cluster";
  for (const bool persistent : {false, true}) {
    SCOPED_TRACE(persistent ? "persistent" : "flat");
    use_persistent_host_partitions_ = persistent;
    auto cluster = createDecCluster();
    std::vector<Upstream::HostSharedPtr> hosts;
    EXPECT_LOG_CONTAINS("error", "Unexpected non-zero priority for local cluster 'test_cluster'.",
                        EXPECT_FALSE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts, 1)));
    EXPECT_TRUE(hosts.empty());
    EXPECT_EQ(1, cluster->prioritySet().hostSetsPerPriority().size());
    EXPECT_EQ(nullptr, cluster->findHostByAddress("127.0.0.1:10001"));

    EXPECT_TRUE(addSimpleHosts(*cluster, {"127.0.0.1:10001"}, {1}, hosts));
    EXPECT_EQ(1, hosts.size());
  }
}

// Without a node locality there is no local locality, even for hosts that have none either.
TEST_F(DynamicModuleClusterPersistentPartitionsTest, NoLocalLocalityWithoutNodeLocality) {
  server_context_.local_info_.node_.clear_locality();
  for (const bool persistent : {false, true}) {
    SCOPED_TRACE(persistent ? "persistent" : "flat");
    use_persistent_host_partitions_ = persistent;
    auto cluster = createDecCluster();
    addHostsInZones(*cluster, {"zone-a", ""}, 10000);
    const auto& hosts_per_locality =
        cluster->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality();
    EXPECT_FALSE(hosts_per_locality.hasLocalLocality());
    EXPECT_EQ((std::vector<std::set<std::string>>{{"127.0.0.1:10001"}, {"127.0.0.1:10000"}}),
              bucketsOf(hosts_per_locality));
  }
}

// A persistent or flat cluster as the local cluster of a cluster with a native load balancer.
class DynamicModuleLocalClusterTest : public DynamicModuleClusterPersistentPartitionsTest,
                                      public testing::WithParamInterface<bool> {};

INSTANTIATE_TEST_SUITE_P(PersistentPartitions, DynamicModuleLocalClusterTest, testing::Bool());

// A native load balancer keeps requests in Envoy's own zone while that zone has the capacity, and
// sends only the excess to other zones.
TEST_P(DynamicModuleLocalClusterTest, ZoneAwareRoutingPrefersLocalHosts) {
  *server_context_.local_info_.node_.mutable_locality() = Upstream::Locality("", "zone-b", "");
  ON_CALL(server_context_.runtime_loader_.snapshot_,
          featureEnabled("upstream.zone_routing.enabled", An<uint64_t>()))
      .WillByDefault(Return(true));

  // One Envoy in each zone, so each zone sends half of the requests.
  use_persistent_host_partitions_ = GetParam();
  auto local_cluster = createDecCluster();
  ASSERT_EQ(GetParam(), isPersistent(*local_cluster->prioritySet().hostSetsPerPriority()[0]));
  addHostsInZones(*local_cluster, {"zone-a", "zone-b"}, 20000);

  auto result = createCluster(
      absl::StrReplaceAll(makeYamlConfig("cluster_no_op"), {{"CLUSTER_PROVIDED", "ROUND_ROBIN"}}));
  ASSERT_OK(result);
  auto cluster = std::dynamic_pointer_cast<DynamicModuleCluster>(result->first);

  uint64_t random_value = 0;
  NiceMock<Random::MockRandomGenerator> random;
  ON_CALL(random, random()).WillByDefault([&random_value]() { return random_value; });
  auto thread_aware_lb = cluster->info()->loadBalancerFactory().create(
      cluster->info()->loadBalancerConfig(), *cluster->info(), cluster->prioritySet(),
      server_context_.runtime_loader_, random, server_context_.timeSource());
  ASSERT_OK(thread_aware_lb->initialize());
  auto lb =
      thread_aware_lb->factory()->create({cluster->prioritySet(), &local_cluster->prioritySet()});
  // The load balancer computes its zone routing when hosts change, not when it is built.
  const auto remote_hosts = addHostsInZones(*cluster, std::vector<std::string>(6, "zone-a"), 10000);
  const auto local_hosts = addHostsInZones(*cluster, std::vector<std::string>(6, "zone-b"), 10006);

  const auto picked_zones = [&]() {
    std::set<std::string> zones;
    for (int i = 0; i < 12; ++i) {
      const auto host = lb->chooseHost(nullptr).host;
      zones.insert(host == nullptr ? "no host" : host->locality().zone());
    }
    return zones;
  };
  const std::set<std::string> local_zone = {"zone-b"};
  const std::set<std::string> remote_zone = {"zone-a"};
  auto& stats = cluster->info()->lbStats();

  // Half of the hosts are local, which is enough for the half of the requests that starts here.
  EXPECT_EQ(local_zone, picked_zones());
  EXPECT_EQ(12, stats.lb_zone_routing_all_directly_.value());

  // With 5 of 11 hosts, the local zone takes 90.9% of the requests that start here, which is a draw
  // below 9090 of 10000.
  EXPECT_EQ(1, cluster->removeHosts({local_hosts[0]}));
  random_value = 9089;
  EXPECT_EQ(local_zone, picked_zones());
  EXPECT_EQ(12, stats.lb_zone_routing_sampled_.value());
  random_value = 9090;
  EXPECT_EQ(remote_zone, picked_zones());
  EXPECT_EQ(12, stats.lb_zone_routing_cross_zone_.value());

  // With 5 of 10 healthy hosts, the local zone takes them all again.
  ASSERT_TRUE(
      cluster->updateHostHealth(remote_hosts[0], envoy_dynamic_module_type_host_health_Unhealthy));
  EXPECT_EQ(local_zone, picked_zones());
  EXPECT_EQ(24, stats.lb_zone_routing_all_directly_.value());
}

} // namespace
} // namespace DynamicModules
} // namespace Clusters
} // namespace Extensions
} // namespace Envoy

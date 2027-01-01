#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/router/router.h"

#include "source/common/common/hash.h"
#include "source/common/network/utility.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/extensions/load_balancing_policies/ring_hash/ring_hash_lb.h"

#include "test/common/upstream/utility.h"
#include "test/mocks/common.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/mocks/upstream/host.h"
#include "test/mocks/upstream/host_set.h"
#include "test/mocks/upstream/load_balancer_context.h"
#include "test/mocks/upstream/priority_set.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"

#include "absl/container/node_hash_map.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::NiceMock;
using testing::Return;

namespace Envoy {
namespace Upstream {
namespace {

class TestLoadBalancerContext : public LoadBalancerContextBase {
public:
  using HostPredicate = std::function<bool(const Host&)>;

  TestLoadBalancerContext(uint64_t hash_key)
      : TestLoadBalancerContext(hash_key, 0, [](const Host&) { return false; }) {}
  TestLoadBalancerContext(uint64_t hash_key, uint32_t retry_count,
                          HostPredicate should_select_another_host)
      : hash_key_(hash_key), retry_count_(retry_count),
        should_select_another_host_(should_select_another_host) {}

  // Upstream::LoadBalancerContext
  std::optional<uint64_t> computeHashKey() override { return hash_key_; }
  uint32_t hostSelectionRetryCount() const override { return retry_count_; };
  bool shouldSelectAnotherHost(const Host& host) override {
    return should_select_another_host_(host);
  }

  std::optional<uint64_t> hash_key_;
  uint32_t retry_count_;
  HostPredicate should_select_another_host_;
};

class RingHashLoadBalancerTest : public Event::TestUsingSimulatedTime,
                                 public testing::TestWithParam<bool> {
public:
  RingHashLoadBalancerTest()
      : stat_names_(stats_store_.symbolTable()), stats_(stat_names_, *stats_store_.rootScope()) {}

  void init(bool locality_weighted_balancing = false) {
    if (locality_weighted_balancing) {
      config_.mutable_locality_weighted_lb_config();
    }

    absl::Status creation_status;
    TypedRingHashLbConfig typed_config(config_, context_.regex_engine_, creation_status);
    ASSERT(creation_status.ok());

    lb_ = std::make_unique<RingHashLoadBalancer>(
        priority_set_, stats_, *stats_store_.rootScope(), context_.runtime_loader_,
        context_.api_.random_, 50, typed_config.lb_config_, typed_config.hash_policy_);
    EXPECT_OK(lb_->initialize());
  }

  // Run all tests against both priority 0 and priority 1 host sets, to ensure
  // all the load balancers have equivalent functionality for failover host sets.
  MockHostSet& hostSet() { return GetParam() ? host_set_ : failover_host_set_; }

  NiceMock<MockPrioritySet> priority_set_;

  // Just use this as parameters of create() method but thread aware load balancer will not use it.
  NiceMock<MockPrioritySet> worker_priority_set_;
  LoadBalancerParams lb_params_{worker_priority_set_, {}};

  MockHostSet& host_set_ = *priority_set_.getMockHostSet(0);
  MockHostSet& failover_host_set_ = *priority_set_.getMockHostSet(1);
  std::shared_ptr<MockClusterInfo> info_{new NiceMock<MockClusterInfo>()};
  Stats::IsolatedStoreImpl stats_store_;
  ClusterLbStatNames stat_names_;
  ClusterLbStats stats_;
  envoy::extensions::load_balancing_policies::ring_hash::v3::RingHash config_;
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  std::unique_ptr<RingHashLoadBalancer> lb_;
};

// For tests which don't need to be run in both primary and failover modes.
using RingHashFailoverTest = RingHashLoadBalancerTest;

INSTANTIATE_TEST_SUITE_P(RingHashPrimaryOrFailover, RingHashLoadBalancerTest,
                         ::testing::Values(true, false));
INSTANTIATE_TEST_SUITE_P(RingHashPrimaryOrFailover, RingHashFailoverTest, ::testing::Values(true));

TEST_P(RingHashLoadBalancerTest, ChooseHostBeforeInit) {
  absl::Status creation_status;
  TypedRingHashLbConfig typed_config(config_, context_.regex_engine_, creation_status);
  ASSERT(creation_status.ok());

  lb_ = std::make_unique<RingHashLoadBalancer>(priority_set_, stats_, *stats_store_.rootScope(),
                                               context_.runtime_loader_, context_.api_.random_, 50,
                                               typed_config.lb_config_, typed_config.hash_policy_);
  EXPECT_EQ(nullptr, lb_->factory()->create(lb_params_)->chooseHost(nullptr).host);
}

// Given no hosts, expect chooseHost to return null.
TEST_P(RingHashLoadBalancerTest, NoHost) {
  init();
  EXPECT_EQ(nullptr, lb_->factory()->create(lb_params_)->chooseHost(nullptr).host);

  EXPECT_EQ(nullptr, lb_->factory()->create(lb_params_)->peekAnotherHost(nullptr));
  EXPECT_FALSE(lb_->factory()->create(lb_params_)->lifetimeCallbacks().has_value());
  std::vector<uint8_t> hash_key;
  auto mock_host = std::make_shared<NiceMock<MockHost>>();
  EXPECT_FALSE(lb_->factory()
                   ->create(lb_params_)
                   ->selectExistingConnection(nullptr, *mock_host, hash_key)
                   .has_value());
}

TEST_P(RingHashLoadBalancerTest, BaseMethods) {
  init();
  EXPECT_EQ(nullptr, lb_->peekAnotherHost(nullptr));
  EXPECT_FALSE(lb_->lifetimeCallbacks().has_value());
  std::vector<uint8_t> hash_key;
  auto mock_host = std::make_shared<NiceMock<MockHost>>();
  EXPECT_FALSE(lb_->selectExistingConnection(nullptr, *mock_host, hash_key).has_value());
};

// Test for thread aware load balancer destructed before load balancer factory. After CDS removes a
// cluster, the operation does not immediately reach the worker thread. There may be cases where the
// thread aware load balancer is destructed, but the load balancer factory is still used in the
// worker thread.
TEST_P(RingHashLoadBalancerTest, LbDestructedBeforeFactory) {
  init();

  auto factory = lb_->factory();
  lb_.reset();

  EXPECT_NE(nullptr, factory->create(lb_params_));
}

// Given minimum_ring_size > maximum_ring_size, expect an exception.
TEST_P(RingHashLoadBalancerTest, BadRingSizeBounds) {

  config_.mutable_minimum_ring_size()->set_value(20);
  config_.mutable_maximum_ring_size()->set_value(10);
  EXPECT_THROW_WITH_MESSAGE(init(), EnvoyException,
                            "ring hash: minimum_ring_size (20) > maximum_ring_size (10)");
}

TEST_P(RingHashLoadBalancerTest, Basic) {
  hostSet().hosts_ = {
      makeTestHost(info_, "tcp://127.0.0.1:90"), makeTestHost(info_, "tcp://127.0.0.1:91"),
      makeTestHost(info_, "tcp://127.0.0.1:92"), makeTestHost(info_, "tcp://127.0.0.1:93"),
      makeTestHost(info_, "tcp://127.0.0.1:94"), makeTestHost(info_, "tcp://127.0.0.1:95")};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(12);

  init();
  EXPECT_EQ("ring_hash_lb.size", lb_->stats().size_.name());
  EXPECT_EQ("ring_hash_lb.min_hashes_per_host", lb_->stats().min_hashes_per_host_.name());
  EXPECT_EQ("ring_hash_lb.max_hashes_per_host", lb_->stats().max_hashes_per_host_.name());
  EXPECT_EQ(12, lb_->stats().size_.value());
  EXPECT_EQ(2, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(2, lb_->stats().max_hashes_per_host_.value());

  // hash ring:
  // port | position
  // ---------------------------
  // :94  | 833437586790550860
  // :92  | 928266305478181108
  // :90  | 1033482794131418490
  // :95  | 3551244743356806947
  // :93  | 3851675632748031481
  // :91  | 5583722120771150861
  // :91  | 6311230543546372928
  // :93  | 7700377290971790572
  // :95  | 13144177310400110813
  // :92  | 13444792449719432967
  // :94  | 15516499411664133160
  // :90  | 16117243373044804889

  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);
  {
    TestLoadBalancerContext context(0);
    EXPECT_EQ(hostSet().hosts_[4], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(std::numeric_limits<uint64_t>::max());
    EXPECT_EQ(hostSet().hosts_[4], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(3551244743356806947);
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(3551244743356806948);
    EXPECT_EQ(hostSet().hosts_[3], lb->chooseHost(&context).host);
  }
  {
    EXPECT_CALL(context_.api_.random_, random()).WillOnce(Return(16117243373044804880UL));
    EXPECT_EQ(hostSet().hosts_[0], lb->chooseHost(nullptr).host);
  }
  EXPECT_EQ(0UL, stats_.lb_healthy_panic_.value());

  hostSet().healthy_hosts_.clear();
  hostSet().runCallbacks({}, {});
  lb = lb_->factory()->create(lb_params_);
  {
    TestLoadBalancerContext context(0);
    EXPECT_EQ(hostSet().hosts_[4], lb->chooseHost(&context).host);
  }
  EXPECT_EQ(1UL, stats_.lb_healthy_panic_.value());
}

// Ensure if all the hosts with priority 0 unhealthy, the next priority hosts are used.
TEST_P(RingHashFailoverTest, BasicFailover) {
  host_set_.hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80")};
  failover_host_set_.healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:82")};
  failover_host_set_.hosts_ = failover_host_set_.healthy_hosts_;

  config_.mutable_minimum_ring_size()->set_value(12);
  init();
  EXPECT_EQ(12, lb_->stats().size_.value());
  EXPECT_EQ(12, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(12, lb_->stats().max_hashes_per_host_.value());

  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);
  EXPECT_EQ(failover_host_set_.healthy_hosts_[0], lb->chooseHost(nullptr).host);

  // Add a healthy host at P=0 and it will be chosen.
  host_set_.healthy_hosts_ = host_set_.hosts_;
  host_set_.runCallbacks({}, {});
  lb = lb_->factory()->create(lb_params_);
  EXPECT_EQ(host_set_.healthy_hosts_[0], lb->chooseHost(nullptr).host);

  // Remove the healthy host and ensure we fail back over to the failover_host_set_
  host_set_.healthy_hosts_ = {};
  host_set_.runCallbacks({}, {});
  lb = lb_->factory()->create(lb_params_);
  EXPECT_EQ(failover_host_set_.healthy_hosts_[0], lb->chooseHost(nullptr).host);

  // Set up so P=0 gets 70% of the load, and P=1 gets 30%.
  host_set_.hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80"),
                      makeTestHost(info_, "tcp://127.0.0.1:81")};
  host_set_.healthy_hosts_ = {host_set_.hosts_[0]};
  host_set_.runCallbacks({}, {});
  lb = lb_->factory()->create(lb_params_);
  EXPECT_CALL(context_.api_.random_, random()).WillOnce(Return(69));
  EXPECT_EQ(host_set_.healthy_hosts_[0], lb->chooseHost(nullptr).host);
  EXPECT_CALL(context_.api_.random_, random()).WillOnce(Return(71));
  EXPECT_EQ(failover_host_set_.healthy_hosts_[0], lb->chooseHost(nullptr).host);
}

// Expect reasonable results with Murmur2 hash.
TEST_P(RingHashLoadBalancerTest, BasicWithMurmur2) {
  hostSet().hosts_ = {
      makeTestHost(info_, "tcp://127.0.0.1:80"), makeTestHost(info_, "tcp://127.0.0.1:81"),
      makeTestHost(info_, "tcp://127.0.0.1:82"), makeTestHost(info_, "tcp://127.0.0.1:83"),
      makeTestHost(info_, "tcp://127.0.0.1:84"), makeTestHost(info_, "tcp://127.0.0.1:85")};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  config_.set_hash_function(
      envoy::extensions::load_balancing_policies::ring_hash::v3::RingHash::MURMUR_HASH_2);
  config_.mutable_minimum_ring_size()->set_value(12);
  init();
  EXPECT_EQ(12, lb_->stats().size_.value());
  EXPECT_EQ(2, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(2, lb_->stats().max_hashes_per_host_.value());

  // This is the hash ring built using murmur2 hash.
  // ring hash: host=127.0.0.1:85 hash=1358027074129602068
  // ring hash: host=127.0.0.1:83 hash=4361834613929391114
  // ring hash: host=127.0.0.1:84 hash=7224494972555149682
  // ring hash: host=127.0.0.1:81 hash=7701421856454313576
  // ring hash: host=127.0.0.1:82 hash=8649315368077433379
  // ring hash: host=127.0.0.1:84 hash=8739448859063030639
  // ring hash: host=127.0.0.1:81 hash=9887544217113020895
  // ring hash: host=127.0.0.1:82 hash=10150910876324007731
  // ring hash: host=127.0.0.1:83 hash=15168472011420622455
  // ring hash: host=127.0.0.1:80 hash=15427156902705414897
  // ring hash: host=127.0.0.1:85 hash=16375050414328759093
  // ring hash: host=127.0.0.1:80 hash=17613279263364193813
  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);
  {
    TestLoadBalancerContext context(0);
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(std::numeric_limits<uint64_t>::max());
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(1358027074129602068);
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(1358027074129602069);
    EXPECT_EQ(hostSet().hosts_[3], lb->chooseHost(&context).host);
  }
  {
    EXPECT_CALL(context_.api_.random_, random()).WillOnce(Return(10150910876324007730UL));
    EXPECT_EQ(hostSet().hosts_[2], lb->chooseHost(nullptr).host);
  }
  EXPECT_EQ(0UL, stats_.lb_healthy_panic_.value());
}

// Test bounded load. This test only ensures that the
// hash balancer factory won't break the normal load balancer process.
TEST_P(RingHashLoadBalancerTest, BasicWithDoundedLoad) {
  hostSet().hosts_ = {makeTestHost(info_, "90", "tcp://127.0.0.1:90"),
                      makeTestHost(info_, "91", "tcp://127.0.0.1:91"),
                      makeTestHost(info_, "92", "tcp://127.0.0.1:92"),
                      makeTestHost(info_, "93", "tcp://127.0.0.1:93"),
                      makeTestHost(info_, "94", "tcp://127.0.0.1:94"),
                      makeTestHost(info_, "95", "tcp://127.0.0.1:95")};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(12);
  config_.mutable_consistent_hashing_lb_config()->set_use_hostname_for_hashing(true);
  config_.mutable_consistent_hashing_lb_config()->mutable_hash_balance_factor()->set_value(200);

  init();

  EXPECT_EQ("ring_hash_lb.size", lb_->stats().size_.name());
  EXPECT_EQ("ring_hash_lb.min_hashes_per_host", lb_->stats().min_hashes_per_host_.name());
  EXPECT_EQ("ring_hash_lb.max_hashes_per_host", lb_->stats().max_hashes_per_host_.name());
  EXPECT_EQ(12, lb_->stats().size_.value());
  EXPECT_EQ(2, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(2, lb_->stats().max_hashes_per_host_.value());

  // hash ring:
  // host | position
  // ---------------------------
  // 95 | 1975508444536362413
  // 95 | 2376063919839173711
  // 93 | 2386806903309390596
  // 94 | 6749904478991551885
  // 93 | 6803900775736438537
  // 92 | 7225015537174310577
  // 90 | 8787465352164086522
  // 92 | 11282020843382717940
  // 91 | 13723418369486627818
  // 90 | 13776502110861797421
  // 91 | 14338313586354474791
  // 94 | 15364271037087512980

  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);
  {
    TestLoadBalancerContext context(0);
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(std::numeric_limits<uint64_t>::max());
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(7225015537174310577);
    EXPECT_EQ(hostSet().hosts_[2], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(6803900775736438537);
    EXPECT_EQ(hostSet().hosts_[3], lb->chooseHost(&context).host);
  }
  {
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(nullptr).host);
  }
  EXPECT_EQ(0UL, stats_.lb_healthy_panic_.value());

  hostSet().healthy_hosts_.clear();
  hostSet().runCallbacks({}, {});
  lb = lb_->factory()->create(lb_params_);
  {
    TestLoadBalancerContext context(0);
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(&context).host);
  }
  EXPECT_EQ(1UL, stats_.lb_healthy_panic_.value());
}

// Expect reasonable results with hostname.
TEST_P(RingHashLoadBalancerTest, BasicWithHostname) {
  hostSet().hosts_ = {makeTestHost(info_, "90", "tcp://127.0.0.1:90"),
                      makeTestHost(info_, "91", "tcp://127.0.0.1:91"),
                      makeTestHost(info_, "92", "tcp://127.0.0.1:92"),
                      makeTestHost(info_, "93", "tcp://127.0.0.1:93"),
                      makeTestHost(info_, "94", "tcp://127.0.0.1:94"),
                      makeTestHost(info_, "95", "tcp://127.0.0.1:95")};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(12);
  config_.mutable_consistent_hashing_lb_config()->set_use_hostname_for_hashing(true);

  init();

  EXPECT_EQ("ring_hash_lb.size", lb_->stats().size_.name());
  EXPECT_EQ("ring_hash_lb.min_hashes_per_host", lb_->stats().min_hashes_per_host_.name());
  EXPECT_EQ("ring_hash_lb.max_hashes_per_host", lb_->stats().max_hashes_per_host_.name());
  EXPECT_EQ(12, lb_->stats().size_.value());
  EXPECT_EQ(2, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(2, lb_->stats().max_hashes_per_host_.value());

  // hash ring:
  // host | position
  // ---------------------------
  // 95 | 1975508444536362413
  // 95 | 2376063919839173711
  // 93 | 2386806903309390596
  // 94 | 6749904478991551885
  // 93 | 6803900775736438537
  // 92 | 7225015537174310577
  // 90 | 8787465352164086522
  // 92 | 11282020843382717940
  // 91 | 13723418369486627818
  // 90 | 13776502110861797421
  // 91 | 14338313586354474791
  // 94 | 15364271037087512980

  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);
  {
    TestLoadBalancerContext context(0);
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(std::numeric_limits<uint64_t>::max());
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(7225015537174310577);
    EXPECT_EQ(hostSet().hosts_[2], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(6803900775736438537);
    EXPECT_EQ(hostSet().hosts_[3], lb->chooseHost(&context).host);
  }
  {
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(nullptr).host);
  }
  EXPECT_EQ(0UL, stats_.lb_healthy_panic_.value());

  hostSet().healthy_hosts_.clear();
  hostSet().runCallbacks({}, {});
  lb = lb_->factory()->create(lb_params_);
  {
    TestLoadBalancerContext context(0);
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(&context).host);
  }
  EXPECT_EQ(1UL, stats_.lb_healthy_panic_.value());
}

// Expect reasonable results with metadata hash_key.
TEST_P(RingHashLoadBalancerTest, BasicWithMetadataHashKey) {
  hostSet().hosts_ = {makeTestHostWithHashKey(info_, "90", "tcp://127.0.0.1:90"),
                      makeTestHostWithHashKey(info_, "91", "tcp://127.0.0.1:91"),
                      makeTestHostWithHashKey(info_, "92", "tcp://127.0.0.1:92"),
                      makeTestHostWithHashKey(info_, "93", "tcp://127.0.0.1:93"),
                      makeTestHostWithHashKey(info_, "94", "tcp://127.0.0.1:94"),
                      makeTestHostWithHashKey(info_, "95", "tcp://127.0.0.1:95")};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(12);
  config_.mutable_consistent_hashing_lb_config()->set_use_hostname_for_hashing(true);

  init();

  EXPECT_EQ("ring_hash_lb.size", lb_->stats().size_.name());
  EXPECT_EQ("ring_hash_lb.min_hashes_per_host", lb_->stats().min_hashes_per_host_.name());
  EXPECT_EQ("ring_hash_lb.max_hashes_per_host", lb_->stats().max_hashes_per_host_.name());
  EXPECT_EQ(12, lb_->stats().size_.value());
  EXPECT_EQ(2, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(2, lb_->stats().max_hashes_per_host_.value());

  // hash ring:
  // host | position
  // ---------------------------
  // 95 | 1975508444536362413
  // 95 | 2376063919839173711
  // 93 | 2386806903309390596
  // 94 | 6749904478991551885
  // 93 | 6803900775736438537
  // 92 | 7225015537174310577
  // 90 | 8787465352164086522
  // 92 | 11282020843382717940
  // 91 | 13723418369486627818
  // 90 | 13776502110861797421
  // 91 | 14338313586354474791
  // 94 | 15364271037087512980

  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);
  {
    TestLoadBalancerContext context(0);
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(std::numeric_limits<uint64_t>::max());
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(7225015537174310577);
    EXPECT_EQ(hostSet().hosts_[2], lb->chooseHost(&context).host);
  }
  {
    TestLoadBalancerContext context(6803900775736438537);
    EXPECT_EQ(hostSet().hosts_[3], lb->chooseHost(&context).host);
  }
  {
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(nullptr).host);
  }
  EXPECT_EQ(0UL, stats_.lb_healthy_panic_.value());

  hostSet().healthy_hosts_.clear();
  hostSet().runCallbacks({}, {});
  lb = lb_->factory()->create(lb_params_);
  {
    TestLoadBalancerContext context(0);
    EXPECT_EQ(hostSet().hosts_[5], lb->chooseHost(&context).host);
  }
  EXPECT_EQ(1UL, stats_.lb_healthy_panic_.value());
}

TEST_P(RingHashLoadBalancerTest, RingHashLbWithHashPolicy) {
  hostSet().hosts_ = {makeTestHostWithHashKey(info_, "90", "tcp://127.0.0.1:90"),
                      makeTestHostWithHashKey(info_, "91", "tcp://127.0.0.1:91"),
                      makeTestHostWithHashKey(info_, "92", "tcp://127.0.0.1:92"),
                      makeTestHostWithHashKey(info_, "93", "tcp://127.0.0.1:93"),
                      makeTestHostWithHashKey(info_, "94", "tcp://127.0.0.1:94"),
                      makeTestHostWithHashKey(info_, "95", "tcp://127.0.0.1:95")};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(12);
  config_.mutable_consistent_hashing_lb_config()->set_use_hostname_for_hashing(true);
  auto* hash_policy = config_.mutable_consistent_hashing_lb_config()->add_hash_policy();
  *hash_policy->mutable_cookie()->mutable_name() = "test-cookie-name";
  *hash_policy->mutable_cookie()->mutable_path() = "/test/path";
  hash_policy->mutable_cookie()->mutable_ttl()->set_seconds(1000);

  init();

  EXPECT_EQ("ring_hash_lb.size", lb_->stats().size_.name());
  EXPECT_EQ("ring_hash_lb.min_hashes_per_host", lb_->stats().min_hashes_per_host_.name());
  EXPECT_EQ("ring_hash_lb.max_hashes_per_host", lb_->stats().max_hashes_per_host_.name());
  EXPECT_EQ(12, lb_->stats().size_.value());
  EXPECT_EQ(2, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(2, lb_->stats().max_hashes_per_host_.value());

  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);

  {
    // Cookie exists.
    Http::TestRequestHeaderMapImpl request_headers{{"cookie", "test-cookie-name=1234567890"}};
    NiceMock<StreamInfo::MockStreamInfo> stream_info;

    NiceMock<Upstream::MockLoadBalancerContext> context;
    EXPECT_CALL(context, downstreamHeaders()).Times(2).WillRepeatedly(Return(&request_headers));
    EXPECT_CALL(context, requestStreamInfo()).Times(2).WillRepeatedly(Return(&stream_info));

    EXPECT_CALL(context_.api_.random_, random()).Times(0);

    auto host_1 = lb->chooseHost(&context);
    auto host_2 = lb->chooseHost(&context);
    EXPECT_EQ(host_1.host, host_2.host);
  }

  {
    // Cookie not exists and no stream info is provided.
    Http::TestRequestHeaderMapImpl request_headers{};

    NiceMock<Upstream::MockLoadBalancerContext> context;
    EXPECT_CALL(context, downstreamHeaders()).Times(2).WillRepeatedly(Return(&request_headers));

    // No hash is generated and random will be used.
    EXPECT_CALL(context_.api_.random_, random()).Times(2);
    auto host_1 = lb->chooseHost(&context);
    auto host_2 = lb->chooseHost(&context);
  }

  {
    // Cookie not exists and no valid addresses.
    Http::TestRequestHeaderMapImpl request_headers{};
    NiceMock<StreamInfo::MockStreamInfo> stream_info;
    stream_info.downstream_connection_info_provider_->setRemoteAddress(nullptr);
    stream_info.downstream_connection_info_provider_->setLocalAddress(nullptr);

    NiceMock<Upstream::MockLoadBalancerContext> context;
    EXPECT_CALL(context, downstreamHeaders()).Times(2).WillRepeatedly(Return(&request_headers));
    EXPECT_CALL(context, requestStreamInfo()).Times(4).WillRepeatedly(Return(&stream_info));

    // No hash is generated and random will be used.
    EXPECT_CALL(context_.api_.random_, random()).Times(2);
    auto host_1 = lb->chooseHost(&context);
    auto host_2 = lb->chooseHost(&context);
  }

  {
    // Cookie not exists and has valid addresses.
    Http::TestRequestHeaderMapImpl request_headers{};
    NiceMock<StreamInfo::MockStreamInfo> stream_info;

    NiceMock<Upstream::MockLoadBalancerContext> context;
    EXPECT_CALL(context, downstreamHeaders()).Times(2).WillRepeatedly(Return(&request_headers));
    EXPECT_CALL(context, requestStreamInfo()).Times(4).WillRepeatedly(Return(&stream_info));

    const std::string address_values =
        stream_info.downstream_connection_info_provider_->remoteAddress()->asString() +
        stream_info.downstream_connection_info_provider_->localAddress()->asString();
    std::string new_cookie_value = Hex::uint64ToHex(HashUtil::xxHash64(address_values));

    EXPECT_CALL(context, setHeadersModifier(_))
        .WillRepeatedly([&](std::function<void(Http::ResponseHeaderMap&)> modifier) {
          Http::TestResponseHeaderMapImpl response;
          modifier(response);
          // Cookie is set.
          EXPECT_TRUE(
              absl::StrContains(response.get_(Http::Headers::get().SetCookie), new_cookie_value));
        });

    // Hash is generated and random will not be used.
    EXPECT_CALL(context_.api_.random_, random()).Times(0);
    auto host_1 = lb->chooseHost(&context);
    auto host_2 = lb->chooseHost(&context);
    EXPECT_EQ(host_1.host, host_2.host);
  }
}

// Test the same ring as Basic but exercise retry host predicate behavior.
TEST_P(RingHashLoadBalancerTest, BasicWithRetryHostPredicate) {
  hostSet().hosts_ = {
      makeTestHost(info_, "tcp://127.0.0.1:90"), makeTestHost(info_, "tcp://127.0.0.1:91"),
      makeTestHost(info_, "tcp://127.0.0.1:92"), makeTestHost(info_, "tcp://127.0.0.1:93"),
      makeTestHost(info_, "tcp://127.0.0.1:94"), makeTestHost(info_, "tcp://127.0.0.1:95")};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(12);

  init();
  EXPECT_EQ("ring_hash_lb.size", lb_->stats().size_.name());
  EXPECT_EQ("ring_hash_lb.min_hashes_per_host", lb_->stats().min_hashes_per_host_.name());
  EXPECT_EQ("ring_hash_lb.max_hashes_per_host", lb_->stats().max_hashes_per_host_.name());
  EXPECT_EQ(12, lb_->stats().size_.value());
  EXPECT_EQ(2, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(2, lb_->stats().max_hashes_per_host_.value());

  // hash ring:
  // port | position
  // ---------------------------
  // :94  | 833437586790550860
  // :92  | 928266305478181108
  // :90  | 1033482794131418490
  // :95  | 3551244743356806947
  // :93  | 3851675632748031481
  // :91  | 5583722120771150861
  // :91  | 6311230543546372928
  // :93  | 7700377290971790572
  // :95  | 13144177310400110813
  // :92  | 13444792449719432967
  // :94  | 15516499411664133160
  // :90  | 16117243373044804889

  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);
  {
    // Proof that we know which host will be selected.
    TestLoadBalancerContext context(0);
    EXPECT_EQ(hostSet().hosts_[4], lb->chooseHost(&context).host);
  }
  {
    // First attempt succeeds even when retry count is > 0.
    TestLoadBalancerContext context(0, 2, [](const Host&) { return false; });
    EXPECT_EQ(hostSet().hosts_[4], lb->chooseHost(&context).host);
  }
  {
    // Second attempt chooses the next host in the ring.
    TestLoadBalancerContext context(
        0, 2, [&](const Host& host) { return &host == hostSet().hosts_[4].get(); });
    EXPECT_EQ(hostSet().hosts_[2], lb->chooseHost(&context).host);
  }
  {
    // Exhausted retries return the last checked host.
    TestLoadBalancerContext context(0, 2, [](const Host&) { return true; });
    EXPECT_EQ(hostSet().hosts_[0], lb->chooseHost(&context).host);
  }
  {
    // Retries wrap around the ring.
    TestLoadBalancerContext context(0, 13, [](const Host&) { return true; });
    EXPECT_EQ(hostSet().hosts_[2], lb->chooseHost(&context).host);
  }
}

// Given 2 hosts and a minimum ring size of 3, expect 2 hashes per host and a ring size of 4.
TEST_P(RingHashLoadBalancerTest, UnevenHosts) {
  hostSet().hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80"),
                      makeTestHost(info_, "tcp://127.0.0.1:81")};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(3);
  init();
  EXPECT_EQ(4, lb_->stats().size_.value());
  EXPECT_EQ(2, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(2, lb_->stats().max_hashes_per_host_.value());

  // hash ring:
  // port | position
  // ---------------------------
  // :80  | 5454692015285649509
  // :81  | 7859399908942313493
  // :80  | 13838424394637650569
  // :81  | 16064866803292627174

  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);
  {
    TestLoadBalancerContext context(0);
    EXPECT_EQ(hostSet().hosts_[0], lb->chooseHost(&context).host);
  }

  hostSet().hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:81"),
                      makeTestHost(info_, "tcp://127.0.0.1:82")};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  // hash ring:
  // port | position
  // ------------------
  // :81  | 7859399908942313493
  // :82  | 8241336090459785962
  // :82  | 12882406409176325258
  // :81  | 16064866803292627174

  lb = lb_->factory()->create(lb_params_);
  {
    TestLoadBalancerContext context(0);
    EXPECT_EQ(hostSet().hosts_[0], lb->chooseHost(&context).host);
  }
}

// Given hosts with weights 1, 2 and 3, and a ring size of exactly 6, expect the correct number of
// hashes for each host.
TEST_P(RingHashLoadBalancerTest, HostWeightedTinyRing) {
  hostSet().hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:90", 1),
                      makeTestHost(info_, "tcp://127.0.0.1:91", 2),
                      makeTestHost(info_, "tcp://127.0.0.1:92", 3)};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  // enforce a ring size of exactly six entries

  config_.mutable_minimum_ring_size()->set_value(6);
  config_.mutable_maximum_ring_size()->set_value(6);
  init();
  EXPECT_EQ(6, lb_->stats().size_.value());
  EXPECT_EQ(1, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(3, lb_->stats().max_hashes_per_host_.value());
  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);

  // :90 should appear once, :91 should appear twice and :92 should appear three times.
  absl::node_hash_map<uint64_t, uint32_t> expected{
      {928266305478181108UL, 2},  {4443673547860492590UL, 2},  {5583722120771150861UL, 1},
      {6311230543546372928UL, 1}, {13444792449719432967UL, 2}, {16117243373044804889UL, 0}};
  for (const auto& entry : expected) {
    TestLoadBalancerContext context(entry.first);
    EXPECT_EQ(hostSet().hosts_[entry.second], lb->chooseHost(&context).host);
  }
}

// Given hosts with weights 1, 2 and 3, and a sufficiently large ring, expect that requests will
// distribute to the hosts with approximately the right proportion.
TEST_P(RingHashLoadBalancerTest, HostWeightedLargeRing) {
  hostSet().hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:90", 1),
                      makeTestHost(info_, "tcp://127.0.0.1:91", 2),
                      makeTestHost(info_, "tcp://127.0.0.1:92", 3)};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(6144);
  init();
  EXPECT_EQ(6144, lb_->stats().size_.value());
  EXPECT_EQ(1024, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(3072, lb_->stats().max_hashes_per_host_.value());
  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);

  // Generate 6000 hashes around the ring and populate a histogram of which hosts they mapped to...
  uint32_t counts[3] = {0};
  for (uint32_t i = 0; i < 6000; ++i) {
    TestLoadBalancerContext context(i * (std::numeric_limits<uint64_t>::max() / 6000));
    uint32_t port = lb->chooseHost(&context).host->address()->ip()->port();
    ++counts[port - 90];
  }

  EXPECT_EQ(987, counts[0]);  // :90 | ~1000 expected hits
  EXPECT_EQ(1932, counts[1]); // :91 | ~2000 expected hits
  EXPECT_EQ(3081, counts[2]); // :92 | ~3000 expected hits
}

// Given locality weights all 0, expect the same behavior as if no hosts were provided at all.
TEST_P(RingHashLoadBalancerTest, ZeroLocalityWeights) {
  envoy::config::core::v3::Locality zone_a;
  zone_a.set_zone("A");
  envoy::config::core::v3::Locality zone_b;
  zone_b.set_zone("B");

  hostSet().hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:90", zone_a),
                      makeTestHost(info_, "tcp://127.0.0.1:91", zone_b)};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().hosts_per_locality_ =
      makeHostsPerLocality({{hostSet().hosts_[0]}, {hostSet().hosts_[1]}});
  hostSet().healthy_hosts_per_locality_ = hostSet().hosts_per_locality_;
  hostSet().locality_weights_ = makeLocalityWeights({0, 0});
  hostSet().runCallbacks({}, {});

  init(true);
  EXPECT_EQ(nullptr, lb_->factory()->create(lb_params_)->chooseHost(nullptr).host);
}

// Given localities with weights 1, 2, 3 and 0, and a ring size of exactly 6, expect the correct
// number of hashes for each host.
TEST_P(RingHashLoadBalancerTest, LocalityWeightedTinyRing) {
  envoy::config::core::v3::Locality zone_a;
  zone_a.set_zone("A");
  envoy::config::core::v3::Locality zone_b;
  zone_b.set_zone("B");
  envoy::config::core::v3::Locality zone_c;
  zone_c.set_zone("C");
  envoy::config::core::v3::Locality zone_d;
  zone_d.set_zone("D");

  hostSet().hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:90", zone_a),
                      makeTestHost(info_, "tcp://127.0.0.1:91", zone_b),
                      makeTestHost(info_, "tcp://127.0.0.1:92", zone_c),
                      makeTestHost(info_, "tcp://127.0.0.1:93", zone_d)};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().hosts_per_locality_ = makeHostsPerLocality(
      {{hostSet().hosts_[0]}, {hostSet().hosts_[1]}, {hostSet().hosts_[2]}, {hostSet().hosts_[3]}});
  hostSet().healthy_hosts_per_locality_ = hostSet().hosts_per_locality_;
  hostSet().locality_weights_ = makeLocalityWeights({1, 2, 3, 0});
  hostSet().runCallbacks({}, {});

  // enforce a ring size of exactly six entries

  config_.mutable_minimum_ring_size()->set_value(6);
  config_.mutable_maximum_ring_size()->set_value(6);
  init(true);
  EXPECT_EQ(6, lb_->stats().size_.value());
  EXPECT_EQ(1, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(3, lb_->stats().max_hashes_per_host_.value());
  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);

  // :90 should appear once, :91 should appear twice, :92 should appear three times,
  // and :93 shouldn't appear at all.
  absl::node_hash_map<uint64_t, uint32_t> expected{
      {928266305478181108UL, 2},  {4443673547860492590UL, 2},  {5583722120771150861UL, 1},
      {6311230543546372928UL, 1}, {13444792449719432967UL, 2}, {16117243373044804889UL, 0}};
  for (const auto& entry : expected) {
    TestLoadBalancerContext context(entry.first);
    EXPECT_EQ(hostSet().hosts_[entry.second], lb->chooseHost(&context).host);
  }
}

// Given localities with weights 1, 2, 3 and 0, and a sufficiently large ring, expect that requests
// will distribute to the hosts with approximately the right proportion.
TEST_P(RingHashLoadBalancerTest, LocalityWeightedLargeRing) {
  envoy::config::core::v3::Locality zone_a;
  zone_a.set_zone("A");
  envoy::config::core::v3::Locality zone_b;
  zone_b.set_zone("B");
  envoy::config::core::v3::Locality zone_c;
  zone_c.set_zone("C");
  envoy::config::core::v3::Locality zone_d;
  zone_d.set_zone("D");

  hostSet().hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:90", zone_a),
                      makeTestHost(info_, "tcp://127.0.0.1:91", zone_b),
                      makeTestHost(info_, "tcp://127.0.0.1:92", zone_c),
                      makeTestHost(info_, "tcp://127.0.0.1:93", zone_d)};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().hosts_per_locality_ = makeHostsPerLocality(
      {{hostSet().hosts_[0]}, {hostSet().hosts_[1]}, {hostSet().hosts_[2]}, {hostSet().hosts_[3]}});
  hostSet().healthy_hosts_per_locality_ = hostSet().hosts_per_locality_;
  hostSet().locality_weights_ = makeLocalityWeights({1, 2, 3, 0});
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(6144);
  init(true);
  EXPECT_EQ(6144, lb_->stats().size_.value());
  EXPECT_EQ(1024, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(3072, lb_->stats().max_hashes_per_host_.value());
  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);

  // Generate 6000 hashes around the ring and populate a histogram of which hosts they mapped to...
  uint32_t counts[4] = {0};
  for (uint32_t i = 0; i < 6000; ++i) {
    TestLoadBalancerContext context(i * (std::numeric_limits<uint64_t>::max() / 6000));
    uint32_t port = lb->chooseHost(&context).host->address()->ip()->port();
    ++counts[port - 90];
  }

  EXPECT_EQ(987, counts[0]);  // :90 | ~1000 expected hits
  EXPECT_EQ(1932, counts[1]); // :91 | ~2000 expected hits
  EXPECT_EQ(3081, counts[2]); // :92 | ~3000 expected hits
  EXPECT_EQ(0, counts[3]);    // :93 |    =0 expected hits
}

// Given both host weights and locality weights, expect the correct number of hashes for each host.
TEST_P(RingHashLoadBalancerTest, HostAndLocalityWeightedTinyRing) {
  envoy::config::core::v3::Locality zone_a;
  zone_a.set_zone("A");
  envoy::config::core::v3::Locality zone_b;
  zone_b.set_zone("B");

  // :90 and :91 have a 1:2 ratio within the first locality, :92 and :93 have a 1:2 ratio within the
  // second locality, and the two localities have a 1:2 ratio overall.
  hostSet().hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:90", zone_a, 1),
                      makeTestHost(info_, "tcp://127.0.0.1:91", zone_a, 2),
                      makeTestHost(info_, "tcp://127.0.0.1:92", zone_b, 1),
                      makeTestHost(info_, "tcp://127.0.0.1:93", zone_b, 2)};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().hosts_per_locality_ = makeHostsPerLocality(
      {{hostSet().hosts_[0], hostSet().hosts_[1]}, {hostSet().hosts_[2], hostSet().hosts_[3]}});
  hostSet().healthy_hosts_per_locality_ = hostSet().hosts_per_locality_;
  hostSet().locality_weights_ = makeLocalityWeights({1, 2});
  hostSet().runCallbacks({}, {});

  // enforce a ring size of exactly 9 entries

  config_.mutable_minimum_ring_size()->set_value(9);
  config_.mutable_maximum_ring_size()->set_value(9);
  init(true);
  EXPECT_EQ(9, lb_->stats().size_.value());
  EXPECT_EQ(1, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(4, lb_->stats().max_hashes_per_host_.value());
  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);

  // :90 should appear once, :91 and :92 should each appear two times, and :93 should appear four
  // times, to get the correct overall proportions.
  absl::node_hash_map<uint64_t, uint32_t> expected{
      {928266305478181108UL, 2},   {3851675632748031481UL, 3},  {5583722120771150861UL, 1},
      {6311230543546372928UL, 1},  {7700377290971790572UL, 3},  {12559126875973811811UL, 3},
      {13444792449719432967UL, 2}, {13784988426630141778UL, 3}, {16117243373044804889UL, 0}};
  for (const auto& entry : expected) {
    TestLoadBalancerContext context(entry.first);
    EXPECT_EQ(hostSet().hosts_[entry.second], lb->chooseHost(&context).host);
  }
}

// Given both host weights and locality weights, and a sufficiently large ring, expect that requests
// will distribute to the hosts with approximately the right proportion.
TEST_P(RingHashLoadBalancerTest, HostAndLocalityWeightedLargeRing) {
  envoy::config::core::v3::Locality zone_a;
  zone_a.set_zone("A");
  envoy::config::core::v3::Locality zone_b;
  zone_b.set_zone("B");

  // :90 and :91 have a 1:2 ratio within the first locality, :92 and :93 have a 1:2 ratio within the
  // second locality, and the two localities have a 1:2 ratio overall.
  hostSet().hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:90", zone_a, 1),
                      makeTestHost(info_, "tcp://127.0.0.1:91", zone_a, 2),
                      makeTestHost(info_, "tcp://127.0.0.1:92", zone_b, 1),
                      makeTestHost(info_, "tcp://127.0.0.1:93", zone_b, 2)};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().hosts_per_locality_ = makeHostsPerLocality(
      {{hostSet().hosts_[0], hostSet().hosts_[1]}, {hostSet().hosts_[2], hostSet().hosts_[3]}});
  hostSet().healthy_hosts_per_locality_ = hostSet().hosts_per_locality_;
  hostSet().locality_weights_ = makeLocalityWeights({1, 2});
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(9216);
  init(true);
  EXPECT_EQ(9216, lb_->stats().size_.value());
  EXPECT_EQ(1024, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(4096, lb_->stats().max_hashes_per_host_.value());
  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);

  // Generate 9000 hashes around the ring and populate a histogram of which hosts they mapped to...
  uint32_t counts[4] = {0};
  for (uint32_t i = 0; i < 9000; ++i) {
    TestLoadBalancerContext context(i * (std::numeric_limits<uint64_t>::max() / 9000));
    uint32_t port = lb->chooseHost(&context).host->address()->ip()->port();
    ++counts[port - 90];
  }

  EXPECT_EQ(924, counts[0]);  // :90 | ~1000 expected hits
  EXPECT_EQ(2009, counts[1]); // :91 | ~2000 expected hits
  EXPECT_EQ(2053, counts[2]); // :92 | ~2000 expected hits
  EXPECT_EQ(4014, counts[3]); // :93 | ~4000 expected hits
}

// Given 4 hosts and a ring size of exactly 2, expect that 2 hosts will be present in the ring and
// the other 2 hosts will be absent.
TEST_P(RingHashLoadBalancerTest, SmallFractionalScale) {
  hostSet().hosts_ = {
      makeTestHost(info_, "tcp://127.0.0.1:90"), makeTestHost(info_, "tcp://127.0.0.1:91"),
      makeTestHost(info_, "tcp://127.0.0.1:92"), makeTestHost(info_, "tcp://127.0.0.1:93")};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(2);
  config_.mutable_maximum_ring_size()->set_value(2);
  init();
  EXPECT_EQ(2, lb_->stats().size_.value());
  EXPECT_EQ(0, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(1, lb_->stats().max_hashes_per_host_.value());
  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);

  // Generate some reasonable number of hashes around the ring and populate a histogram of which
  // hosts they mapped to. Here we don't care about the distribution (because the scale is
  // intentionally stupidly low), other than to verify that two of the hosts are absent.
  uint32_t counts[4] = {0};
  for (uint32_t i = 0; i < 1024; ++i) {
    TestLoadBalancerContext context(i * (std::numeric_limits<uint64_t>::max() / 1024));
    uint32_t port = lb->chooseHost(&context).host->address()->ip()->port();
    ++counts[port - 90];
  }

  uint32_t zeroes = 0;
  uint32_t sum = 0;
  for (auto count : counts) {
    if (count == 0) {
      ++zeroes;
    } else {
      sum += count;
    }
  }
  EXPECT_EQ(2, zeroes); // two hosts (we don't care which ones) should get no traffic
  EXPECT_EQ(1024, sum); // the other two hosts should get all the traffic
}

// Given 2 hosts and a ring size of exactly 1023, expect that one host will have 511 entries and the
// other will have 512.
TEST_P(RingHashLoadBalancerTest, LargeFractionalScale) {
  hostSet().hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:90"),
                      makeTestHost(info_, "tcp://127.0.0.1:91")};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(1023);
  config_.mutable_maximum_ring_size()->set_value(1023);
  init();
  EXPECT_EQ(1023, lb_->stats().size_.value());
  EXPECT_EQ(511, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(512, lb_->stats().max_hashes_per_host_.value());
  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);

  // Generate 1023 hashes around the ring and populate a histogram of which hosts they mapped to...
  uint32_t counts[2] = {0};
  for (uint32_t i = 0; i < 1023; ++i) {
    TestLoadBalancerContext context(i * (std::numeric_limits<uint64_t>::max() / 1023));
    uint32_t port = lb->chooseHost(&context).host->address()->ip()->port();
    ++counts[port - 90];
  }

  EXPECT_EQ(526, counts[0]); // :90 | ~512 expected hits
  EXPECT_EQ(497, counts[1]); // :91 | ~511 expected hits
}

// Given extremely lopsided locality weights, and a ring that isn't large enough to fit all hosts,
// expect that the correct proportion of hosts will be present in the ring.
TEST_P(RingHashLoadBalancerTest, LopsidedWeightSmallScale) {
  envoy::config::core::v3::Locality zone_a;
  zone_a.set_zone("A");
  envoy::config::core::v3::Locality zone_b;
  zone_b.set_zone("B");

  hostSet().hosts_.clear();
  HostVector heavy_but_sparse, light_but_dense;
  for (uint32_t i = 0; i < 1024; ++i) {
    auto host_locality = i == 0 ? zone_a : zone_b;
    auto host(makeTestHost(info_, fmt::format("tcp://127.0.0.1:{}", i), host_locality));
    hostSet().hosts_.push_back(host);
    (i == 0 ? heavy_but_sparse : light_but_dense).push_back(host);
  }
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().hosts_per_locality_ = makeHostsPerLocality({heavy_but_sparse, light_but_dense});
  hostSet().healthy_hosts_per_locality_ = hostSet().hosts_per_locality_;
  hostSet().locality_weights_ = makeLocalityWeights({127, 1});
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(1024);
  config_.mutable_maximum_ring_size()->set_value(1024);
  init(true);
  EXPECT_EQ(1024, lb_->stats().size_.value());
  EXPECT_EQ(0, lb_->stats().min_hashes_per_host_.value());
  // Host :0, from the heavy-but-sparse locality, should have 1016 out of the 1024 entries on the
  // ring, which gives us the right ratio of 127/128.
  EXPECT_EQ(1016, lb_->stats().max_hashes_per_host_.value());
  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);

  // Every 128th host in the light-but-dense locality should have an entry on the ring, for a total
  // of 8 entries. This gives us the right ratio of 1/128.
  absl::node_hash_map<uint64_t, uint32_t> expected{
      {11664790346325243808UL, 1},   {15894554872961148518UL, 128}, {13958138884277627155UL, 256},
      {15803774069438192949UL, 384}, {3829253010855396576UL, 512},  {17918147347826565154UL, 640},
      {6442769608292299103UL, 768},  {5881074926069334434UL, 896}};
  for (const auto& entry : expected) {
    TestLoadBalancerContext context(entry.first);
    EXPECT_EQ(hostSet().hosts_[entry.second], lb->chooseHost(&context).host);
  }
}

TEST(TypedRingHashLbConfigTest, TypedRingHashLbConfigTest) {
  {
    envoy::config::cluster::v3::Cluster::RingHashLbConfig legacy;
    envoy::config::cluster::v3::Cluster::CommonLbConfig common;
    TypedRingHashLbConfig typed_config(common, legacy);

    EXPECT_FALSE(typed_config.lb_config_.has_locality_weighted_lb_config());
    EXPECT_FALSE(typed_config.lb_config_.has_consistent_hashing_lb_config());
    EXPECT_FALSE(typed_config.lb_config_.has_maximum_ring_size());
    EXPECT_FALSE(typed_config.lb_config_.has_minimum_ring_size());
  }

  {
    envoy::config::cluster::v3::Cluster::RingHashLbConfig legacy;
    envoy::config::cluster::v3::Cluster::CommonLbConfig common;

    common.mutable_locality_weighted_lb_config();
    common.mutable_consistent_hashing_lb_config()->set_use_hostname_for_hashing(true);
    common.mutable_consistent_hashing_lb_config()->mutable_hash_balance_factor()->set_value(233);

    legacy.mutable_minimum_ring_size()->set_value(12);
    legacy.mutable_maximum_ring_size()->set_value(24);
    legacy.set_hash_function(envoy::config::cluster::v3::Cluster::RingHashLbConfig::MURMUR_HASH_2);

    TypedRingHashLbConfig typed_config(common, legacy);

    EXPECT_TRUE(typed_config.lb_config_.has_locality_weighted_lb_config());
    EXPECT_TRUE(typed_config.lb_config_.has_consistent_hashing_lb_config());
    EXPECT_TRUE(typed_config.lb_config_.consistent_hashing_lb_config().use_hostname_for_hashing());
    EXPECT_EQ(233,
              typed_config.lb_config_.consistent_hashing_lb_config().hash_balance_factor().value());
    EXPECT_TRUE(typed_config.lb_config_.has_maximum_ring_size());
    EXPECT_TRUE(typed_config.lb_config_.has_minimum_ring_size());
    EXPECT_EQ(12, typed_config.lb_config_.minimum_ring_size().value());
    EXPECT_EQ(24, typed_config.lb_config_.maximum_ring_size().value());

    EXPECT_EQ(envoy::extensions::load_balancing_policies::ring_hash::v3::RingHash::MURMUR_HASH_2,
              typed_config.lb_config_.hash_function());
  }
}

TEST(RingHashCoalesceDisabledTest, FallbackPathExercised) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.coalesce_lb_rebuilds_on_batch_update", "false"}});

  Stats::IsolatedStoreImpl stats_store;
  ClusterLbStatNames stat_names(stats_store.symbolTable());
  ClusterLbStats stats(stat_names, *stats_store.rootScope());
  NiceMock<MockPrioritySet> priority_set;
  NiceMock<MockPrioritySet> worker_priority_set;
  auto info = std::make_shared<NiceMock<MockClusterInfo>>();
  NiceMock<Server::Configuration::MockServerFactoryContext> context;

  envoy::extensions::load_balancing_policies::ring_hash::v3::RingHash config;
  absl::Status creation_status;
  TypedRingHashLbConfig typed_config(config, context.regex_engine_, creation_status);
  ASSERT_OK(creation_status);

  auto lb = std::make_unique<RingHashLoadBalancer>(
      priority_set, stats, *stats_store.rootScope(), context.runtime_loader_, context.api_.random_,
      50, typed_config.lb_config_, typed_config.hash_policy_);
  EXPECT_OK(lb->initialize());

  MockHostSet& host_set = *priority_set.getMockHostSet(0);
  host_set.hosts_ = {makeTestHost(info, "tcp://127.0.0.1:80")};
  host_set.healthy_hosts_ = host_set.hosts_;
  host_set.runCallbacks({}, {});

  LoadBalancerParams lb_params{worker_priority_set, {}};
  auto worker_lb = lb->factory()->create(lb_params);
  EXPECT_NE(nullptr, worker_lb);
}

// Calls lb->initialize() from inside a PrioritySet batch update. This reproduces:
// EDS batchUpdate -> updateHosts(P0) -> updateHosts(P1) -> onPreInitComplete -> initialize().
class InitializeDuringBatchUpdateCb : public PrioritySet::BatchUpdateCb {
public:
  InitializeDuringBatchUpdateCb(std::shared_ptr<MockClusterInfo> info, RingHashLoadBalancer& lb)
      : info_(info), lb_(lb) {}

  void batchUpdate(PrioritySet::HostUpdateCb& host_update_cb) override {
    HostVectorSharedPtr hosts_p0 = std::make_shared<HostVector>();
    hosts_p0->push_back(makeTestHost(info_, "tcp://127.0.0.1:80"));
    HostsPerLocalitySharedPtr hosts_per_locality_p0 = std::make_shared<HostsPerLocalityImpl>();
    host_update_cb.updateHosts(
        0,
        updateHostsParams(hosts_p0, hosts_per_locality_p0,
                          std::make_shared<const HealthyHostVector>(*hosts_p0),
                          hosts_per_locality_p0),
        {}, *hosts_p0, {}, std::nullopt, std::nullopt);

    // Grow hostSetsPerPriority() to include P1 before initialize() is called.
    HostVectorSharedPtr hosts_p1 = std::make_shared<HostVector>();
    hosts_p1->push_back(makeTestHost(info_, "tcp://127.0.0.2:80"));
    HostsPerLocalitySharedPtr hosts_per_locality_p1 = std::make_shared<HostsPerLocalityImpl>();
    host_update_cb.updateHosts(
        1,
        updateHostsParams(hosts_p1, hosts_per_locality_p1,
                          std::make_shared<const HealthyHostVector>(*hosts_p1),
                          hosts_per_locality_p1),
        {}, *hosts_p1, {}, std::nullopt, std::nullopt);

    EXPECT_OK(lb_.initialize());
  }

  std::shared_ptr<MockClusterInfo> info_;
  RingHashLoadBalancer& lb_;
};

TEST(RingHashMidBatchInitializeCrashTest, NoOobOnNewPriority) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.coalesce_lb_rebuilds_on_batch_update", "true"}});

  Stats::IsolatedStoreImpl stats_store;
  ClusterLbStatNames stat_names(stats_store.symbolTable());
  ClusterLbStats stats(stat_names, *stats_store.rootScope());
  PrioritySetImpl priority_set;
  priority_set.getOrCreateHostSet(0);
  NiceMock<MockPrioritySet> worker_priority_set;
  auto info = std::make_shared<NiceMock<MockClusterInfo>>();
  NiceMock<Server::Configuration::MockServerFactoryContext> context;

  envoy::extensions::load_balancing_policies::ring_hash::v3::RingHash config;
  absl::Status creation_status;
  TypedRingHashLbConfig typed_config(config, context.regex_engine_, creation_status);
  ASSERT_OK(creation_status);

  RingHashLoadBalancer lb(priority_set, stats, *stats_store.rootScope(), context.runtime_loader_,
                          context.api_.random_, 50, typed_config.lb_config_,
                          typed_config.hash_policy_);

  InitializeDuringBatchUpdateCb batch_update(info, lb);
  priority_set.batchHostUpdate(batch_update);

  LoadBalancerParams lb_params{worker_priority_set, {}};
  auto worker_lb = lb.factory()->create(lb_params);
  EXPECT_NE(nullptr, worker_lb);
}

// Trivial hashing load balancer used only to observe how often the factory is rebuilt.
class NoopHashingLoadBalancer : public ThreadAwareLoadBalancerBase::HashingLoadBalancer {
public:
  HostSelectionResponse chooseHost(uint64_t, uint32_t) const override { return {nullptr}; }
};

// Minimal thread-aware load balancer that counts createLoadBalancer() invocations. refresh()
// calls createLoadBalancer() once per priority, so with a fixed number of priorities the number
// of factory rebuilds (refresh() calls) can be derived from the create count.
class RefreshCountingLoadBalancer : public ThreadAwareLoadBalancerBase {
public:
  RefreshCountingLoadBalancer(const PrioritySet& priority_set, ClusterLbStats& stats,
                              Runtime::Loader& runtime, Random::RandomGenerator& random)
      : ThreadAwareLoadBalancerBase(priority_set, stats, runtime, random,
                                    /*healthy_panic_threshold=*/50,
                                    /*locality_weighted_balancing=*/false,
                                    /*hash_policy=*/nullptr) {}

  HashingLoadBalancerSharedPtr createLoadBalancer(const NormalizedHostWeightVector&, double,
                                                  double) override {
    ++create_count_;
    return std::make_shared<NoopHashingLoadBalancer>();
  }

  uint32_t create_count_{0};
};

// Applies a host set for `priority` outside of any batch (individual update).
void setHostsForPriority(PrioritySetImpl& priority_set, std::shared_ptr<MockClusterInfo> info,
                         uint32_t priority, const std::string& url) {
  HostVectorSharedPtr hosts = std::make_shared<HostVector>();
  hosts->push_back(makeTestHost(info, url));
  HostsPerLocalitySharedPtr hosts_per_locality = std::make_shared<HostsPerLocalityImpl>();
  priority_set.updateHosts(priority,
                           updateHostsParams(hosts, hosts_per_locality,
                                             std::make_shared<const HealthyHostVector>(*hosts),
                                             hosts_per_locality),
                           {}, *hosts, {}, std::nullopt, std::nullopt);
}

// Batch update that touches two existing priorities.
class TwoPriorityBatchUpdateCb : public PrioritySet::BatchUpdateCb {
public:
  explicit TwoPriorityBatchUpdateCb(std::shared_ptr<MockClusterInfo> info) : info_(info) {}

  void batchUpdate(PrioritySet::HostUpdateCb& host_update_cb) override {
    update(host_update_cb, 0, "tcp://127.0.0.1:80");
    update(host_update_cb, 1, "tcp://127.0.0.2:80");
  }

  void update(PrioritySet::HostUpdateCb& host_update_cb, uint32_t priority,
              const std::string& url) {
    HostVectorSharedPtr hosts = std::make_shared<HostVector>();
    hosts->push_back(makeTestHost(info_, url));
    HostsPerLocalitySharedPtr hosts_per_locality = std::make_shared<HostsPerLocalityImpl>();
    host_update_cb.updateHosts(priority,
                               updateHostsParams(hosts, hosts_per_locality,
                                                 std::make_shared<const HealthyHostVector>(*hosts),
                                                 hosts_per_locality),
                               {}, *hosts, {}, std::nullopt, std::nullopt);
  }

  std::shared_ptr<MockClusterInfo> info_;
};

// With both coalesce_lb_rebuilds_on_batch_update and enable_batch_aware_update enabled, a batch
// host update touching two priorities is coalesced into a single end-of-batch refresh, so
// createLoadBalancer() runs exactly once per priority (twice total).
TEST(ThreadAwareLbBatchRefreshTest, BatchUpdateCoalescesRefreshWhenBothFlagsEnabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.coalesce_lb_rebuilds_on_batch_update", "true"},
       {"envoy.reloadable_features.enable_batch_aware_update", "true"}});

  Stats::IsolatedStoreImpl stats_store;
  ClusterLbStatNames stat_names(stats_store.symbolTable());
  ClusterLbStats stats(stat_names, *stats_store.rootScope());
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto info = std::make_shared<NiceMock<MockClusterInfo>>();

  PrioritySetImpl priority_set;
  setHostsForPriority(priority_set, info, 0, "tcp://127.0.0.1:80");
  setHostsForPriority(priority_set, info, 1, "tcp://127.0.0.2:80");

  RefreshCountingLoadBalancer lb(priority_set, stats, context.runtime_loader_,
                                 context.api_.random_);
  EXPECT_OK(lb.initialize());
  // initialize() performs a single refresh over the two priorities.
  EXPECT_EQ(2, lb.create_count_);

  lb.create_count_ = 0;
  TwoPriorityBatchUpdateCb batch_update(info);
  priority_set.batchHostUpdate(batch_update);
  // A single coalesced refresh at the end of the batch: one createLoadBalancer() per priority.
  EXPECT_EQ(2, lb.create_count_);
}

// When coalesce_lb_rebuilds_on_batch_update is disabled, the factory is refreshed eagerly from the
// per-priority callback even during a batch, so a two-priority batch triggers two refreshes and
// createLoadBalancer() runs twice per refresh (four times total).
TEST(ThreadAwareLbBatchRefreshTest, BatchUpdateRefreshesPerPriorityWhenCoalesceDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.coalesce_lb_rebuilds_on_batch_update", "false"},
       {"envoy.reloadable_features.enable_batch_aware_update", "true"}});

  Stats::IsolatedStoreImpl stats_store;
  ClusterLbStatNames stat_names(stats_store.symbolTable());
  ClusterLbStats stats(stat_names, *stats_store.rootScope());
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto info = std::make_shared<NiceMock<MockClusterInfo>>();

  PrioritySetImpl priority_set;
  setHostsForPriority(priority_set, info, 0, "tcp://127.0.0.1:80");
  setHostsForPriority(priority_set, info, 1, "tcp://127.0.0.2:80");

  RefreshCountingLoadBalancer lb(priority_set, stats, context.runtime_loader_,
                                 context.api_.random_);
  EXPECT_OK(lb.initialize());
  EXPECT_EQ(2, lb.create_count_);

  lb.create_count_ = 0;
  TwoPriorityBatchUpdateCb batch_update(info);
  priority_set.batchHostUpdate(batch_update);
  // Two eager per-priority refreshes, each rebuilding both priorities.
  EXPECT_EQ(4, lb.create_count_);
}

// enable_batch_aware_update alone (without coalesce_lb_rebuilds_on_batch_update) must not coalesce
// either: both flags are required to defer the refresh.
TEST(ThreadAwareLbBatchRefreshTest, BatchUpdateRefreshesPerPriorityWhenBatchAwareDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.coalesce_lb_rebuilds_on_batch_update", "true"},
       {"envoy.reloadable_features.enable_batch_aware_update", "false"}});

  Stats::IsolatedStoreImpl stats_store;
  ClusterLbStatNames stat_names(stats_store.symbolTable());
  ClusterLbStats stats(stat_names, *stats_store.rootScope());
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto info = std::make_shared<NiceMock<MockClusterInfo>>();

  PrioritySetImpl priority_set;
  setHostsForPriority(priority_set, info, 0, "tcp://127.0.0.1:80");
  setHostsForPriority(priority_set, info, 1, "tcp://127.0.0.2:80");

  RefreshCountingLoadBalancer lb(priority_set, stats, context.runtime_loader_,
                                 context.api_.random_);
  EXPECT_OK(lb.initialize());
  EXPECT_EQ(2, lb.create_count_);

  lb.create_count_ = 0;
  TwoPriorityBatchUpdateCb batch_update(info);
  priority_set.batchHostUpdate(batch_update);
  EXPECT_EQ(4, lb.create_count_);
}

// Regression coverage for https://github.com/envoyproxy/envoy/issues/45055: an individual
// (non-batch) host update must rebuild the factory, so a worker cannot snapshot a stale factory
// after a transient health-check flap. With both flags enabled the rebuild is deferred to the
// member update callback (batchUpdateActive() is false for an individual update), but it must still
// happen. refresh() rebuilds every priority, so one individual update to a two-priority set yields
// two createLoadBalancer() calls.
TEST(ThreadAwareLbBatchRefreshTest, IndividualUpdateRefreshesFactoryWhenBothFlagsEnabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.coalesce_lb_rebuilds_on_batch_update", "true"},
       {"envoy.reloadable_features.enable_batch_aware_update", "true"}});

  Stats::IsolatedStoreImpl stats_store;
  ClusterLbStatNames stat_names(stats_store.symbolTable());
  ClusterLbStats stats(stat_names, *stats_store.rootScope());
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto info = std::make_shared<NiceMock<MockClusterInfo>>();

  PrioritySetImpl priority_set;
  setHostsForPriority(priority_set, info, 0, "tcp://127.0.0.1:80");
  setHostsForPriority(priority_set, info, 1, "tcp://127.0.0.2:80");

  RefreshCountingLoadBalancer lb(priority_set, stats, context.runtime_loader_,
                                 context.api_.random_);
  EXPECT_OK(lb.initialize());
  EXPECT_EQ(2, lb.create_count_);

  // An individual update to a single priority still refreshes the whole factory.
  lb.create_count_ = 0;
  setHostsForPriority(priority_set, info, 0, "tcp://127.0.0.1:81");
  EXPECT_EQ(2, lb.create_count_);
}

// A no-op batchHostUpdate() (such as an unchanged SOTW EDS push where
// EdsClusterImpl::BatchUpdateHelper makes zero updateHosts() calls) must not
// trigger a ThreadAwareLoadBalancerBase::refresh() rebuild.
TEST(ThreadAwareLbBatchRefreshTest, NoOpBatchUpdateDoesNotRefreshFactory) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.coalesce_lb_rebuilds_on_batch_update", "true"},
       {"envoy.reloadable_features.enable_batch_aware_update", "true"}});

  Stats::IsolatedStoreImpl stats_store;
  ClusterLbStatNames stat_names(stats_store.symbolTable());
  ClusterLbStats stats(stat_names, *stats_store.rootScope());
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto info = std::make_shared<NiceMock<MockClusterInfo>>();

  PrioritySetImpl priority_set;
  setHostsForPriority(priority_set, info, 0, "tcp://127.0.0.1:80");
  setHostsForPriority(priority_set, info, 1, "tcp://127.0.0.2:80");

  RefreshCountingLoadBalancer lb(priority_set, stats, context.runtime_loader_,
                                 context.api_.random_);
  EXPECT_OK(lb.initialize());
  EXPECT_EQ(2, lb.create_count_);

  class NoOpBatchUpdateCb : public PrioritySet::BatchUpdateCb {
  public:
    void batchUpdate(PrioritySet::HostUpdateCb&) override {}
  };

  lb.create_count_ = 0;
  NoOpBatchUpdateCb noop_batch;
  priority_set.batchHostUpdate(noop_batch);
  EXPECT_EQ(0, lb.create_count_);

  // Disabling the runtime guard restores the legacy behavior where an empty batch still triggers
  // member_update_cb_ and refreshes the factory.
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.skip_empty_batch_host_update_callbacks", "false"}});
  priority_set.batchHostUpdate(noop_batch);
  EXPECT_EQ(2, lb.create_count_);
}

// Regression test for https://github.com/envoyproxy/envoy/issues/44349.
// Null entries in PriorityState (from non-contiguous priority levels) must not segfault.
TEST_P(RingHashLoadBalancerTest, ValidateEndpointsSkipsNullPriorityEntries) {
  PriorityState priorities;

  auto hosts_p0 = std::make_unique<HostVector>();
  hosts_p0->push_back(makeTestHost(info_, "tcp://127.0.0.1:80"));
  priorities.emplace_back(std::move(hosts_p0), LocalityWeightsMap{});

  // Gaps at priorities 1-4 (null host lists, as produced by non-contiguous EDS assignments).
  for (int i = 0; i < 4; ++i) {
    priorities.emplace_back(nullptr, LocalityWeightsMap{});
  }

  auto hosts_p5 = std::make_unique<HostVector>();
  hosts_p5->push_back(makeTestHost(info_, "tcp://127.0.0.1:81"));
  priorities.emplace_back(std::move(hosts_p5), LocalityWeightsMap{});

  absl::Status creation_status;
  TypedRingHashLbConfig typed_config(config_, context_.regex_engine_, creation_status);
  ASSERT_OK(creation_status);

  EXPECT_OK(typed_config.validateEndpoints(priorities));
}

TEST_P(RingHashLoadBalancerTest, HostnameFallbackToAddress) {
  hostSet().hosts_ = {makeTestHost(info_, "foo.example.com", "tcp://127.0.0.1:90"),
                      makeTestHost(info_, "tcp://127.0.0.1:91")};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  config_.mutable_minimum_ring_size()->set_value(2);
  config_.mutable_consistent_hashing_lb_config()->set_use_hostname_for_hashing(true);

  init();
  EXPECT_EQ(2, lb_->stats().size_.value());
  EXPECT_EQ(1, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(1, lb_->stats().max_hashes_per_host_.value());

  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);
  {
    // Ring position built from the hostname.
    TestLoadBalancerContext context(HashUtil::xxHash64("foo.example.com_0"));
    EXPECT_EQ(hostSet().hosts_[0], lb->chooseHost(&context).host);
  }
  {
    // The second host has no hostname: its ring position is built from the address.
    TestLoadBalancerContext context(HashUtil::xxHash64("127.0.0.1:91_0"));
    EXPECT_EQ(hostSet().hosts_[1], lb->chooseHost(&context).host);
  }
}

TEST_P(RingHashLoadBalancerTest, HostWeightsExceedingUint32MaxWithPendingDynamicRemoval) {
  HostSharedPtr retained_host = makeTestHost(info_, "tcp://127.0.0.1:80", 3000000000U);
  retained_host->healthFlagSet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL);
  HostSharedPtr new_host = makeTestHost(info_, "tcp://127.0.0.1:81", 3000000000U);
  hostSet().hosts_ = {retained_host, new_host};
  hostSet().healthy_hosts_ = hostSet().hosts_;
  hostSet().runCallbacks({}, {});

  init();
  // Both hosts are normalized proportionally onto the ring even though their weights sum above
  // UINT32_MAX.
  EXPECT_EQ(1024, lb_->stats().size_.value());
  EXPECT_EQ(512, lb_->stats().min_hashes_per_host_.value());
  EXPECT_EQ(512, lb_->stats().max_hashes_per_host_.value());
  LoadBalancerPtr lb = lb_->factory()->create(lb_params_);
  TestLoadBalancerContext context(0);
  EXPECT_NE(nullptr, lb->chooseHost(&context).host);

  retained_host->healthFlagClear(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL);
  EXPECT_ENVOY_BUG(hostSet().runCallbacks({}, {}),
                   "weights should have been previously validated in validateEndpoints()");
}

TEST_P(RingHashLoadBalancerTest, RegularHostWeightsExceedingUint32MaxWithPendingDynamicRemoval) {
  init();

  HostSharedPtr retained_host = makeTestHost(info_, "tcp://127.0.0.1:80", 100U);
  retained_host->healthFlagSet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL);
  HostSharedPtr regular_host_1 = makeTestHost(info_, "tcp://127.0.0.1:81", 3000000000U);
  HostSharedPtr regular_host_2 = makeTestHost(info_, "tcp://127.0.0.1:82", 3000000000U);
  hostSet().hosts_ = {retained_host, regular_host_1, regular_host_2};
  hostSet().healthy_hosts_ = hostSet().hosts_;

  EXPECT_ENVOY_BUG(hostSet().runCallbacks({}, {}),
                   "weights should have been previously validated in validateEndpoints()");
}

} // namespace
} // namespace Upstream
} // namespace Envoy

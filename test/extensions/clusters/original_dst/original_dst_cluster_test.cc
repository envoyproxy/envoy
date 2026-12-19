#include <chrono>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "envoy/common/callback.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/extensions/clusters/original_dst/v3/original_dst.pb.h"
#include "envoy/stats/scope.h"

#include "source/common/network/address_impl.h"
#include "source/common/network/filter_state_dst_address.h"
#include "source/common/network/utility.h"
#include "source/common/singleton/manager_impl.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/extensions/clusters/original_dst/original_dst_cluster.h"
#include "source/server/transport_socket_config_impl.h"

#include "test/common/upstream/utility.h"
#include "test/mocks/common.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/admin.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Upstream {

class TestLoadBalancerContext : public LoadBalancerContextBase {
public:
  TestLoadBalancerContext(const Network::Connection* connection)
      : TestLoadBalancerContext(connection, nullptr) {}
  TestLoadBalancerContext(const Network::Connection* connection,
                          StreamInfo::StreamInfo* request_stream_info)
      : connection_(connection), request_stream_info_(request_stream_info) {}
  TestLoadBalancerContext(const Network::Connection* connection, const std::string& key,
                          const std::string& value)
      : TestLoadBalancerContext(connection) {
    downstream_headers_ =
        Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{{key, value}}};
  }

  // Upstream::LoadBalancerContext
  std::optional<uint64_t> computeHashKey() override { return 0; }
  const Network::Connection* downstreamConnection() const override { return connection_; }
  StreamInfo::StreamInfo* requestStreamInfo() const override { return request_stream_info_; }
  const Http::RequestHeaderMap* downstreamHeaders() const override {
    return downstream_headers_.get();
  }

  std::optional<uint64_t> hash_key_;
  const Network::Connection* connection_;
  StreamInfo::StreamInfo* request_stream_info_;
  Http::RequestHeaderMapPtr downstream_headers_;
};

class OriginalDstClusterTest : public Event::TestUsingSimulatedTime, public testing::Test {
public:
  OriginalDstClusterTest() = default;

  void setupFromYaml(const std::string& yaml, bool expect_success = true) {
    if (expect_success) {
      cleanup_timer_ = new Event::MockTimer(&server_context_.dispatcher_);
      EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
    }
    setup(parseClusterFromV3Yaml(yaml));
  }

  void setup(const envoy::config::cluster::v3::Cluster& cluster_config) {
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);

    OriginalDstClusterFactory factory;
    auto status_or_pair = factory.createClusterImpl(cluster_config, factory_context);
    THROW_IF_NOT_OK_REF(status_or_pair.status());

    cluster_ = std::dynamic_pointer_cast<OriginalDstCluster>(status_or_pair.value().first);
    priority_update_cb_ = cluster_->prioritySet().addPriorityUpdateCb(
        [&](uint32_t, const HostVector&, const HostVector&) {
          membership_updated_.ready();
          return absl::OkStatus();
        });
    ON_CALL(initialized_, ready()).WillByDefault([this] { init_complete_ = true; });
    cluster_->initialize([&]() {
      initialized_.ready();
      return absl::OkStatus();
    });
    handle_ = std::make_shared<OriginalDstClusterHandle>(cluster_);
  }

  void setupWorkerLocalFromYaml(const std::string& yaml) {
    cleanup_timer_ = nullptr;
    setup(parseClusterFromV3Yaml(yaml));
  }

  LoadBalancerPtr createLbFromHandle() {
    return OriginalDstCluster::ThreadAwareLoadBalancer(handle_).factory()->create(
        {cluster_->prioritySet(), nullptr});
  }

  void TearDown() override {
    if (init_complete_) {
      EXPECT_CALL(server_context_.dispatcher_, post(_));
      if (cleanup_timer_ != nullptr) {
        EXPECT_CALL(*cleanup_timer_, disableTimer());
      }
    }
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  Stats::TestUtil::TestStore& stats_store_ = server_context_.store_;

  std::shared_ptr<OriginalDstCluster> cluster_;
  OriginalDstClusterHandleSharedPtr handle_;
  ReadyWatcher membership_updated_;
  ReadyWatcher initialized_;
  Event::MockTimer* cleanup_timer_{nullptr};
  Common::CallbackHandlePtr priority_update_cb_;
  bool init_complete_{false};
};

namespace {
TEST(OriginalDstClusterConfigTest, GoodConfig) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: original_dst
    lb_policy: cluster_provided
    cleanup_interval: 1s
  )EOF"; // Help Emacs balance quotation marks: "

  EXPECT_TRUE(parseClusterFromV3Yaml(yaml).has_cleanup_interval());
}

TEST_F(OriginalDstClusterTest, BadConfigWithLoadAssignment) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    load_assignment:
      cluster_name: name
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 8000
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(setupFromYaml(yaml, false), EnvoyException,
                            "ORIGINAL_DST clusters must have no load assignment configured");
}

TEST_F(OriginalDstClusterTest, CleanupInterval) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
  )EOF"; // Help Emacs balance quotation marks: "

  EXPECT_CALL(initialized_, ready());
  EXPECT_CALL(membership_updated_, ready()).Times(0);
  setupFromYaml(yaml);

  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
}

TEST_F(OriginalDstClusterTest, NoContext) {
  std::string yaml = R"EOF(
    name: name,
    connect_timeout: 0.125s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
  )EOF";

  EXPECT_CALL(initialized_, ready());
  EXPECT_CALL(membership_updated_, ready()).Times(0);
  setupFromYaml(yaml);

  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      0UL,
      cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());

  // No downstream connection => no host.
  {
    TestLoadBalancerContext lb_context(nullptr);
    OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
    EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
    HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
    EXPECT_EQ(host, nullptr);

    EXPECT_EQ(nullptr, lb.peekAnotherHost(nullptr));
    EXPECT_FALSE(lb.lifetimeCallbacks().has_value());
    std::vector<uint8_t> hash_key;
    auto mock_host = std::make_shared<NiceMock<MockHost>>();
    EXPECT_FALSE(lb.selectExistingConnection(nullptr, *mock_host, hash_key).has_value());
  }

  // Downstream connection is not using original dst => no host.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);

    // First argument is normally the reference to the ThreadLocalCluster's HostSet, but in these
    // tests we do not have the thread local clusters, so we pass a reference to the HostSet of the
    // primary cluster. The implementation handles both cases the same.
    OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
    EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
    HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
    EXPECT_EQ(host, nullptr);
  }

  // No host for non-IP address
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    connection.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
        *Network::Address::PipeInstance::create("unix://foo"));

    OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
    EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
    HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
    EXPECT_EQ(host, nullptr);
  }
}

TEST_F(OriginalDstClusterTest, AddressCollision) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  // Host gets the local address of the downstream connection.
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  connection.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11"));

  // Mock the cluster manager by recreating the load balancer each time to get a fresh host map
  auto lb1 = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet());
  auto lb2 = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet());

  // Simulate concurrent request for the same address from two workers.
  Event::PostCb post_cb1;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb1](Event::PostCb cb) {
    post_cb1 = std::move(cb);
  });
  HostConstSharedPtr host1 = lb1.chooseHost(&lb_context).host;
  ASSERT_NE(host1, nullptr);
  EXPECT_EQ(*connection.connectionInfoProvider().localAddress(), *host1->address());
  Event::PostCb post_cb2;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb2](Event::PostCb cb) {
    post_cb2 = std::move(cb);
  });
  HostConstSharedPtr host2 = lb2.chooseHost(&lb_context).host;
  ASSERT_NE(host2, nullptr);
  EXPECT_EQ(*connection.connectionInfoProvider().localAddress(), *host2->address());

  // Process main callbacks sequentially.
  EXPECT_CALL(membership_updated_, ready());
  post_cb1();
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_CALL(membership_updated_, ready());
  post_cb2();
  EXPECT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());

  // First host is returned on the 3rd call
  HostConstSharedPtr host3 = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet())
                                 .chooseHost(&lb_context)
                                 .host;
  EXPECT_EQ(host3, host1);

  // Make host time out, no membership changes happen on the first timeout.
  ASSERT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
  cleanup_timer_->invokeCallback();

  // Both hosts get removed on the 2nd timeout.
  ASSERT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
  EXPECT_CALL(membership_updated_, ready());
  cleanup_timer_->invokeCallback();
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());

  // New host gets created once again.
  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb1](Event::PostCb cb) {
    post_cb1 = std::move(cb);
  });
  // Mock the cluster manager by recreating the load balancer with the new host map
  HostConstSharedPtr host4 = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet())
                                 .chooseHost(&lb_context)
                                 .host;
  post_cb1();
  EXPECT_NE(host4, nullptr);
  EXPECT_NE(host4, host1);
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

// Verifies that an existing LB instance refreshes its cached host map via the
// priority set's member update callback, so a host added after the LB was
// constructed is visible to it on the next chooseHost without recreating the LB.
TEST_F(OriginalDstClusterTest, LoadBalancerRefreshesOnMemberUpdate) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  connection.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11"));

  // Construct the LB before any host exists; its cached host_map_ is empty.
  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());

  // First chooseHost on the LB synthesizes a host and posts addHost.
  Event::PostCb post_cb;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host1 = lb.chooseHost(&lb_context).host;
  ASSERT_NE(host1, nullptr);

  // Running the posted callback registers the host in the cluster, which
  // triggers priority_set_.updateHosts and fires the LB's member_update_cb_,
  // refreshing the LB's cached host_map_.
  EXPECT_CALL(membership_updated_, ready());
  post_cb();
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());

  // The same LB instance must now find the host in the refreshed cache and
  // must not post addHost again.
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
  HostConstSharedPtr host2 = lb.chooseHost(&lb_context).host;
  EXPECT_EQ(host2, host1);
}

TEST_F(OriginalDstClusterTest, HostInUse) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  // Host gets the local address of the downstream connection.
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  connection.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11"));

  // Mock the cluster manager by recreating the load balancer each time to get a fresh host map
  auto lb = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet())
                                .chooseHost(&lb_context)
                                .host;
  EXPECT_CALL(membership_updated_, ready());
  post_cb();

  // Borrow a host handle.
  auto handle = host->acquireHandle();

  // Run cleanup 3 times, and validate the host is not removed.
  for (auto i = 0; i < 3; i++) {
    EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
    cleanup_timer_->invokeCallback();
  }
  HostConstSharedPtr host2 = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet())
                                 .chooseHost(&lb_context)
                                 .host;
  EXPECT_EQ(host2, host);

  // Reset a handle, and run cleanup twice again.
  handle.reset();
  ASSERT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
  cleanup_timer_->invokeCallback();
  EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
  EXPECT_CALL(membership_updated_, ready());
  cleanup_timer_->invokeCallback();
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

TEST_F(OriginalDstClusterTest, CollisionHostInUse) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  // Host gets the local address of the downstream connection.
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  connection.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11"));

  // Mock the cluster manager by recreating the load balancer each time to get a fresh host map
  auto lb = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet());
  Event::PostCb post_cb1;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb1](Event::PostCb cb) {
    post_cb1 = std::move(cb);
  });
  HostConstSharedPtr host1 = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet())
                                 .chooseHost(&lb_context)
                                 .host;
  Event::PostCb post_cb2;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb2](Event::PostCb cb) {
    post_cb2 = std::move(cb);
  });
  HostConstSharedPtr host2 = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet())
                                 .chooseHost(&lb_context)
                                 .host;

  EXPECT_CALL(membership_updated_, ready());
  post_cb1();
  EXPECT_CALL(membership_updated_, ready());
  post_cb2();

  // Borrow a collision host2 handle.
  auto handle = host2->acquireHandle();

  // Run cleanup 3 times, and validate the host is not removed.
  for (auto i = 0; i < 3; i++) {
    EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
    cleanup_timer_->invokeCallback();
  }
  HostConstSharedPtr host3 = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet())
                                 .chooseHost(&lb_context)
                                 .host;
  EXPECT_EQ(host3, host1);

  // Reset a handle, and run cleanup twice again.
  handle.reset();
  ASSERT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
  cleanup_timer_->invokeCallback();
  EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
  EXPECT_CALL(membership_updated_, ready());
  cleanup_timer_->invokeCallback();
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

TEST_F(OriginalDstClusterTest, Membership) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      0UL,
      cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());

  EXPECT_CALL(membership_updated_, ready());

  // Host gets the local address of the downstream connection.

  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  connection.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11"));

  Event::PostCb post_cb;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  // Mock the cluster manager by recreating the load balancer each time to get a fresh host map
  HostConstSharedPtr host = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet())
                                .chooseHost(&lb_context)
                                .host;
  post_cb();
  auto cluster_hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();

  ASSERT_NE(host, nullptr);
  EXPECT_EQ(*connection.connectionInfoProvider().localAddress(), *host->address());

  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      0UL,
      cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());

  EXPECT_EQ(host, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
  EXPECT_EQ(*connection.connectionInfoProvider().localAddress(),
            *cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->address());

  // Same host is returned on the 2nd call
  // Mock the cluster manager by recreating the load balancer with the new host map
  HostConstSharedPtr host2 = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet())
                                 .chooseHost(&lb_context)
                                 .host;
  EXPECT_EQ(host2, host);

  // Make host time out, no membership changes happen on the first timeout.
  ASSERT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
  cleanup_timer_->invokeCallback();
  EXPECT_EQ(
      cluster_hosts,
      cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()); // hosts vector remains the same

  // host gets removed on the 2nd timeout.
  ASSERT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());

  EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
  EXPECT_CALL(membership_updated_, ready());
  cleanup_timer_->invokeCallback();
  EXPECT_NE(cluster_hosts,
            cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()); // hosts vector changes

  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  cluster_hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();

  // New host gets created
  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  // Mock the cluster manager by recreating the load balancer with the new host map
  HostConstSharedPtr host3 = OriginalDstCluster::LoadBalancer(handle_, cluster_->prioritySet())
                                 .chooseHost(&lb_context)
                                 .host;
  post_cb();
  EXPECT_NE(host3, nullptr);
  EXPECT_NE(host3, host);
  EXPECT_NE(cluster_hosts,
            cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()); // hosts vector changes

  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(host3, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
}

TEST_F(OriginalDstClusterTest, Membership2) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      0UL,
      cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());

  // Host gets the local address of the downstream connection.

  NiceMock<Network::MockConnection> connection1;
  TestLoadBalancerContext lb_context1(&connection1);
  connection1.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11"));

  NiceMock<Network::MockConnection> connection2;
  TestLoadBalancerContext lb_context2(&connection2);
  connection2.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.12"));

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  EXPECT_CALL(membership_updated_, ready());
  Event::PostCb post_cb;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host1 = lb.chooseHost(&lb_context1).host;
  post_cb();
  ASSERT_NE(host1, nullptr);
  EXPECT_EQ(*connection1.connectionInfoProvider().localAddress(), *host1->address());

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host2 = lb.chooseHost(&lb_context2).host;
  post_cb();
  ASSERT_NE(host2, nullptr);
  EXPECT_EQ(*connection2.connectionInfoProvider().localAddress(), *host2->address());

  EXPECT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      0UL,
      cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());

  EXPECT_EQ(host1, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
  EXPECT_EQ(*connection1.connectionInfoProvider().localAddress(),
            *cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->address());

  EXPECT_EQ(host2, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[1]);
  EXPECT_EQ(*connection2.connectionInfoProvider().localAddress(),
            *cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[1]->address());

  auto cluster_hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();

  // Make hosts time out, no membership changes happen on the first timeout.
  ASSERT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
  cleanup_timer_->invokeCallback();
  EXPECT_EQ(
      cluster_hosts,
      cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()); // hosts vector remains the same

  // both hosts get removed on the 2nd timeout.
  ASSERT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());

  EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
  EXPECT_CALL(membership_updated_, ready());
  cleanup_timer_->invokeCallback();
  EXPECT_NE(cluster_hosts,
            cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()); // hosts vector changes

  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

// Verifies that ORIGINAL_DST clusters expose all retained hosts as healthy hosts,
// both upon initial addition and during partial cleanup rounds when some hosts become stale.
TEST_F(OriginalDstClusterTest, AllRetainedHostsExposedAsHealthy) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;

  // Set up downstream connection 1 and trigger chooseHost to asynchronously add host1
  NiceMock<Network::MockConnection> connection1;
  TestLoadBalancerContext lb_context1(&connection1);
  connection1.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11"));

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host1 = lb.chooseHost(&lb_context1).host;
  post_cb();

  // Explicitly set health flags on host1 that would normally mark it unhealthy/degraded under
  // partitionHosts()
  std::const_pointer_cast<Host>(host1)->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  std::const_pointer_cast<Host>(host1)->healthFlagSet(Host::HealthFlag::DEGRADED_ACTIVE_HC);

  // Set up downstream connection 2 and trigger chooseHost to asynchronously add host2
  NiceMock<Network::MockConnection> connection2;
  TestLoadBalancerContext lb_context2(&connection2);
  connection2.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.12"));

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host2 = lb.chooseHost(&lb_context2).host;
  post_cb();

  // Explicitly set health flag on host2 as well
  std::const_pointer_cast<Host>(host2)->healthFlagSet(Host::HealthFlag::FAILED_OUTLIER_CHECK);

  // Verify that both added hosts are present and exposed as healthy, despite health flags
  const auto& host_set = *cluster_->prioritySet().hostSetsPerPriority()[0];
  EXPECT_EQ(2UL, host_set.hosts().size());
  EXPECT_EQ(2UL, host_set.healthyHosts().size());
  EXPECT_EQ(0UL, host_set.degradedHosts().size());
  EXPECT_EQ(0UL, host_set.excludedHosts().size());

  // Mark both hosts as used_ = false by firing the cleanup timer
  EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
  cleanup_timer_->invokeCallback();
  EXPECT_EQ(2UL, host_set.hosts().size());
  EXPECT_EQ(2UL, host_set.healthyHosts().size());

  // Re-select host1 to simulate active traffic
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
  EXPECT_EQ(lb.chooseHost(&lb_context1).host, host1);

  // Cleanup timeout: host2 is removed as stale, host1 is retained
  EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
  EXPECT_CALL(membership_updated_, ready());
  cleanup_timer_->invokeCallback();

  // Verify host1 is retained in both hosts() and healthyHosts() regardless of its health flags
  EXPECT_EQ(1UL, host_set.hosts().size());
  EXPECT_EQ(1UL, host_set.healthyHosts().size());
  EXPECT_EQ(host_set.hosts()[0], host1);
  EXPECT_EQ(host_set.healthyHosts()[0], host1);
}

// Verifies behavior when envoy.reloadable_features.skip_partition_original_dst_hosts runtime guard
// is disabled. With the runtime flag disabled, partitionHosts() is used, so hosts marked with
// FAILED_ACTIVE_HC are partitioned out of healthyHosts().
TEST_F(OriginalDstClusterTest, AllRetainedHostsDisabledRuntimeGuard) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.skip_partition_original_dst_hosts", "false"}});

  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;

  NiceMock<Network::MockConnection> connection1;
  TestLoadBalancerContext lb_context1(&connection1);
  connection1.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11"));

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host1 = lb.chooseHost(&lb_context1).host;
  post_cb();

  // Explicitly mark host1 as failing active health check
  std::const_pointer_cast<Host>(host1)->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);

  // Add host2 to trigger updateHosts using partitionHosts() path
  NiceMock<Network::MockConnection> connection2;
  TestLoadBalancerContext lb_context2(&connection2);
  connection2.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.12"));

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host2 = lb.chooseHost(&lb_context2).host;
  post_cb();

  const auto& host_set = *cluster_->prioritySet().hostSetsPerPriority()[0];
  EXPECT_EQ(2UL, host_set.hosts().size());
  // When runtime flag is disabled, partitionHosts() filters out host1 (which has FAILED_ACTIVE_HC),
  // so healthyHosts() only contains host2.
  EXPECT_EQ(1UL, host_set.healthyHosts().size());
  EXPECT_EQ(host_set.healthyHosts()[0], host2);
}

TEST_F(OriginalDstClusterTest, Connection) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      0UL,
      cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());

  EXPECT_CALL(membership_updated_, ready());

  // Connection to the host is made to the downstream connection's local address.
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  connection.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv6Instance>("FD00::1"));

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
  post_cb();
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(*connection.connectionInfoProvider().localAddress(), *host->address());

  EXPECT_CALL(server_context_.dispatcher_,
              createClientConnection_(
                  PointeesEq(connection.connectionInfoProvider().localAddress()), _, _, _))
      .WillOnce(Return(new NiceMock<Network::MockClientConnection>()));
  host->createConnection(server_context_.dispatcher_, nullptr, nullptr);
}

TEST_F(OriginalDstClusterTest, MultipleClusters) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  PrioritySetImpl second;
  auto priority_update_cb = cluster_->prioritySet().addPriorityUpdateCb(
      [&](uint32_t, const HostVector& added, const HostVector& removed) {
        // Update second hostset accordingly;
        HostVectorSharedPtr new_hosts(
            new HostVector(cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()));
        auto healthy_hosts = std::make_shared<const HealthyHostVector>(
            cluster_->prioritySet().hostSetsPerPriority()[0]->hosts());
        const HostsPerLocalityConstSharedPtr empty_hosts_per_locality{new HostsPerLocalityImpl()};

        second.updateHosts(0,
                           updateHostsParams(new_hosts, empty_hosts_per_locality, healthy_hosts,
                                             empty_hosts_per_locality),
                           {}, added, removed, 0, std::nullopt);
        return absl::OkStatus();
      });

  EXPECT_CALL(membership_updated_, ready());

  // Connection to the host is made to the downstream connection's local address.
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  connection.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv6Instance>("FD00::1"));

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
  post_cb();
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(*connection.connectionInfoProvider().localAddress(), *host->address());

  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  // Check that 'second' also gets updated
  EXPECT_EQ(1UL, second.hostSetsPerPriority()[0]->hosts().size());

  EXPECT_EQ(host, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
  EXPECT_EQ(host, second.hostSetsPerPriority()[0]->hosts()[0]);
}

TEST_F(OriginalDstClusterTest, UseHttpHeaderEnabled) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    original_dst_lb_config:
      use_http_header: true
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      0UL,
      cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;

  // HTTP header override.
  TestLoadBalancerContext lb_context1(nullptr, Http::Headers::get().EnvoyOriginalDstHost.get(),
                                      "127.0.0.1:5555");

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host1 = lb.chooseHost(&lb_context1).host;
  post_cb();
  ASSERT_NE(host1, nullptr);
  EXPECT_EQ("127.0.0.1:5555", host1->address()->asString());

  // HTTP header override on downstream connection which isn't using original_dst filter
  // and/or is done over Unix Domain Socket. This works, because properties of the downstream
  // connection are never checked when using HTTP header override.
  NiceMock<Network::MockConnection> connection2;
  TestLoadBalancerContext lb_context2(&connection2, Http::Headers::get().EnvoyOriginalDstHost.get(),
                                      "127.0.0.1:5556");

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host2 = lb.chooseHost(&lb_context2).host;
  post_cb();
  ASSERT_NE(host2, nullptr);
  EXPECT_EQ("127.0.0.1:5556", host2->address()->asString());

  // HTTP header override with empty header value.
  TestLoadBalancerContext lb_context3(nullptr, Http::Headers::get().EnvoyOriginalDstHost.get(), "");

  EXPECT_CALL(membership_updated_, ready()).Times(0);
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
  HostConstSharedPtr host3 = lb.chooseHost(&lb_context3).host;
  EXPECT_EQ(host3, nullptr);
  EXPECT_EQ(
      1, TestUtility::findCounter(stats_store_, "cluster.name.original_dst_host_invalid")->value());

  // HTTP header override with invalid header value.
  TestLoadBalancerContext lb_context4(nullptr, Http::Headers::get().EnvoyOriginalDstHost.get(),
                                      "a.b.c.d");

  EXPECT_CALL(membership_updated_, ready()).Times(0);
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
  HostConstSharedPtr host4 = lb.chooseHost(&lb_context4).host;
  EXPECT_EQ(host4, nullptr);
  EXPECT_EQ(
      2, TestUtility::findCounter(stats_store_, "cluster.name.original_dst_host_invalid")->value());
}

// Verify original dst cluster can read from HTTP host header. The corner cases are tested in
// `UseHttpHeaderEnabled`.
TEST_F(OriginalDstClusterTest, UseHttpAuthorityHeader) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    original_dst_lb_config:
      use_http_header: true
      http_header_name: ":authority"
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;

  // HTTP header override by `:authority`.
  TestLoadBalancerContext lb_context1(nullptr, Http::Headers::get().Host.get(), "127.0.0.1:6666");
  lb_context1.downstream_headers_->setCopy(Http::Headers::get().EnvoyOriginalDstHost,
                                           "127.0.0.1:5555");

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host1 = lb.chooseHost(&lb_context1).host;
  post_cb();
  ASSERT_NE(host1, nullptr);
  EXPECT_EQ("127.0.0.1:6666", host1->address()->asString());
}

TEST_F(OriginalDstClusterTest, BadConfigWithHttpHeaderNameAndClearedUseHttpHeader) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    original_dst_lb_config:
      http_header_name: ":authority"
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      setupFromYaml(yaml, false), EnvoyException,
      "ORIGINAL_DST cluster: invalid config http_header_name=:authority and use_http_header is "
      "false. Set use_http_header to true if http_header_name is desired.");
}

TEST_F(OriginalDstClusterTest, UseHttpHeaderDisabled) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      0UL,
      cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;

  // Downstream connection with original_dst filter, HTTP header override ignored.
  NiceMock<Network::MockConnection> connection1;
  connection1.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11"));
  TestLoadBalancerContext lb_context1(&connection1, Http::Headers::get().EnvoyOriginalDstHost.get(),
                                      "127.0.0.1:5555");

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host1 = lb.chooseHost(&lb_context1).host;
  post_cb();
  ASSERT_NE(host1, nullptr);
  EXPECT_EQ(*connection1.connectionInfoProvider().localAddress(), *host1->address());

  // Downstream connection without original_dst filter, HTTP header override ignored.
  NiceMock<Network::MockConnection> connection2;
  connection2.stream_info_.downstream_connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11"));
  TestLoadBalancerContext lb_context2(&connection2, Http::Headers::get().EnvoyOriginalDstHost.get(),
                                      "127.0.0.1:5555");

  EXPECT_CALL(membership_updated_, ready()).Times(0);
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
  HostConstSharedPtr host2 = lb.chooseHost(&lb_context2).host;
  EXPECT_EQ(host2, nullptr);

  // Downstream connection over Unix Domain Socket, HTTP header override ignored.
  NiceMock<Network::MockConnection> connection3;
  connection3.stream_info_.downstream_connection_info_provider_->setLocalAddress(
      *Network::Address::PipeInstance::create("unix://foo"));
  TestLoadBalancerContext lb_context3(&connection3, Http::Headers::get().EnvoyOriginalDstHost.get(),
                                      "127.0.0.1:5555");

  EXPECT_CALL(membership_updated_, ready()).Times(0);
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
  HostConstSharedPtr host3 = lb.chooseHost(&lb_context3).host;
  EXPECT_EQ(host3, nullptr);
}

TEST_F(OriginalDstClusterTest, UseMetadataKeyWithRequest) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    original_dst_lb_config:
      metadata_key:
        key: xxx
        path:
        - key: a
        - key: b
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;

  NiceMock<Network::MockConnection> connection;
  NiceMock<StreamInfo::MockStreamInfo> request_stream_info;
  TestLoadBalancerContext lb_context(&connection, &request_stream_info);

  envoy::config::core::v3::Metadata req_dynamic_metadata;
  (*(*(*req_dynamic_metadata.mutable_filter_metadata())["xxx"].mutable_fields())["a"]
        .mutable_struct_value()
        ->mutable_fields())["b"]
      .set_string_value("127.0.0.1:6666");
  envoy::config::core::v3::Metadata conn_dynamic_metadata;
  (*(*(*conn_dynamic_metadata.mutable_filter_metadata())["xxx"].mutable_fields())["a"]
        .mutable_struct_value()
        ->mutable_fields())["b"]
      .set_string_value("127.0.0.1:7777");

  EXPECT_CALL(Const(request_stream_info), dynamicMetadata())
      .WillRepeatedly(ReturnRef(req_dynamic_metadata));
  EXPECT_CALL(Const(connection.stream_info_), dynamicMetadata())
      .WillRepeatedly(ReturnRef(conn_dynamic_metadata));

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
  post_cb();
  ASSERT_NE(host, nullptr);
  EXPECT_EQ("127.0.0.1:6666", host->address()->asString());
}

TEST_F(OriginalDstClusterTest, UseMetadataKeyNoRequest) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    original_dst_lb_config:
      metadata_key:
        key: xxx
        path:
        - key: a
        - key: b
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;

  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);

  envoy::config::core::v3::Metadata dynamic_metadata;
  (*(*(*dynamic_metadata.mutable_filter_metadata())["xxx"].mutable_fields())["a"]
        .mutable_struct_value()
        ->mutable_fields())["b"]
      .set_string_value("127.0.0.1:6666");

  EXPECT_CALL(Const(connection.stream_info_), dynamicMetadata())
      .WillRepeatedly(ReturnRef(dynamic_metadata));

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
  post_cb();
  ASSERT_NE(host, nullptr);
  EXPECT_EQ("127.0.0.1:6666", host->address()->asString());
}

TEST_F(OriginalDstClusterTest, UseMetadataKeyInvalidValue) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    original_dst_lb_config:
      metadata_key:
        key: xxx
        path:
        - key: a
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;

  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);

  envoy::config::core::v3::Metadata dynamic_metadata;
  (*(*dynamic_metadata.mutable_filter_metadata())["xxx"].mutable_fields())["a"].set_string_value(
      "$IP$");

  EXPECT_CALL(Const(connection.stream_info_), dynamicMetadata())
      .WillRepeatedly(ReturnRef(dynamic_metadata));

  EXPECT_CALL(membership_updated_, ready()).Times(0);
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
  HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
  EXPECT_EQ(host, nullptr);
  EXPECT_EQ(
      1, TestUtility::findCounter(stats_store_, "cluster.name.original_dst_host_invalid")->value());
}

TEST_F(OriginalDstClusterTest, UseMetadataKeyListValue) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    original_dst_lb_config:
      metadata_key:
        key: xxx
        path:
        - key: a
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;

  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);

  envoy::config::core::v3::Metadata dynamic_metadata;
  (*(*dynamic_metadata.mutable_filter_metadata())["xxx"].mutable_fields())["a"]
      .mutable_list_value()
      ->add_values()
      ->set_string_value("127.0.0.1:6666");

  EXPECT_CALL(Const(connection.stream_info_), dynamicMetadata())
      .WillRepeatedly(ReturnRef(dynamic_metadata));

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
  post_cb();
  ASSERT_NE(host, nullptr);
  EXPECT_EQ("127.0.0.1:6666", host->address()->asString());
}

TEST_F(OriginalDstClusterTest, UseFilterState) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    original_dst_lb_config:
      use_http_header: true
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;

  // Filter state takes priority over header override.
  NiceMock<Network::MockConnection> connection;
  connection.stream_info_.filterState()->setData(
      Upstream::OriginalDstClusterFilterStateKey,
      std::make_shared<Network::AddressObject>(
          std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11", 6666)));
  TestLoadBalancerContext lb_context1(&connection, Http::Headers::get().EnvoyOriginalDstHost.get(),
                                      "127.0.0.1:5555");

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host1 = lb.chooseHost(&lb_context1).host;
  post_cb();
  ASSERT_NE(host1, nullptr);
  EXPECT_EQ("10.10.11.11:6666", host1->address()->asString());
}

TEST_F(OriginalDstClusterTest, UsePortOverride) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    original_dst_lb_config:
      upstream_port_override: 443
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;

  NiceMock<Network::MockConnection> connection;
  connection.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11", 80));

  TestLoadBalancerContext lb_context1(&connection);
  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host1 = lb.chooseHost(&lb_context1).host;
  post_cb();
  ASSERT_NE(host1, nullptr);
  EXPECT_EQ("10.10.11.11:443", host1->address()->asString());
}

TEST_F(OriginalDstClusterTest, UseFilterStateWithPortOverride) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
    original_dst_lb_config:
      use_http_header: true
      upstream_port_override: 443
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;

  // Filter state takes priority over header override.
  NiceMock<Network::MockConnection> connection;
  connection.stream_info_.filterState()->setData(
      Upstream::OriginalDstClusterFilterStateKey,
      std::make_shared<Network::AddressObject>(
          std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11", 6666)));
  TestLoadBalancerContext lb_context1(&connection, Http::Headers::get().EnvoyOriginalDstHost.get(),
                                      "127.0.0.1:5555");

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host1 = lb.chooseHost(&lb_context1).host;
  post_cb();
  ASSERT_NE(host1, nullptr);
  // Port override takes priority over filter state, so 6666->443
  EXPECT_EQ("10.10.11.11:443", host1->address()->asString());
}

TEST(DestinationAddress, ObjectFactory) {
  const std::string name = "envoy.network.transport_socket.original_dst_address";
  auto* factory =
      Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(name);
  ASSERT_NE(nullptr, factory);
  EXPECT_EQ(name, factory->name());
  const std::string address = "10.0.0.10:8080";
  auto object = factory->createFromBytes(address);
  ASSERT_NE(nullptr, object);
  EXPECT_EQ(address, object->serializeAsString());
  EXPECT_THAT(object->getField("ip"), testing::VariantWith<absl::string_view>("10.0.0.10"));
  EXPECT_THAT(object->getField("port"), testing::VariantWith<int64_t>(8080));
  EXPECT_EQ(nullptr, factory->createFromBytes("foo"));
}

TEST_F(OriginalDstClusterTest, ClusterTypeConfig) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
        use_http_header: true
        http_header_name: x-custom-dst
        upstream_port_override:
          value: 8080
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupFromYaml(yaml);

  OriginalDstCluster::LoadBalancer lb(handle_, cluster_->prioritySet());
  Event::PostCb post_cb;

  // HTTP header override with custom header name.
  TestLoadBalancerContext lb_context1(nullptr, "x-custom-dst", "127.0.0.1:5555");

  EXPECT_CALL(membership_updated_, ready());
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });
  HostConstSharedPtr host1 = lb.chooseHost(&lb_context1).host;
  post_cb();
  ASSERT_NE(host1, nullptr);
  // Port override takes effect: 5555->8080
  EXPECT_EQ("127.0.0.1:8080", host1->address()->asString());
}

TEST_F(OriginalDstClusterTest, ClusterTypeConfigDefaultValues) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
  )EOF";

  EXPECT_CALL(initialized_, ready());
  EXPECT_CALL(membership_updated_, ready()).Times(0);
  setupFromYaml(yaml);

  // With default config (no use_http_header, no port override), no header-based override.
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

TEST_F(OriginalDstClusterTest, ClusterTypeConfigBadHttpHeader) {
  std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
        http_header_name: x-custom-dst
  )EOF";

  EXPECT_THROW_WITH_REGEX(setupFromYaml(yaml, false), EnvoyException,
                          "ORIGINAL_DST cluster: invalid config http_header_name=x-custom-dst");
}

TEST_F(OriginalDstClusterTest, WorkerLocalCacheOverridesAndNoMainThreadPosts) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 5s
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
        use_http_header: true
        upstream_port_override:
          value: 8443
        worker_local_host_cache: {}
  )EOF";

  EXPECT_CALL(initialized_, ready());
  EXPECT_CALL(membership_updated_, ready()).Times(0);
  setupWorkerLocalFromYaml(yaml);

  // Zero main-thread posts or PrioritySet mutations on the data path.
  EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);

  OriginalDstCluster::WorkerLocalLoadBalancer lb1(handle_);
  OriginalDstCluster::WorkerLocalLoadBalancer lb2(handle_);

  // Filter state IPv4 with port override: repeated lookups reuse the exact same Host*.
  NiceMock<Network::MockConnection> conn1;
  conn1.stream_info_.filterState()->setData(
      Upstream::OriginalDstClusterFilterStateKey,
      std::make_shared<Network::AddressObject>(
          std::make_shared<Network::Address::Ipv4Instance>("10.1.2.3", 1234)));
  TestLoadBalancerContext ctx1(&conn1);

  HostConstSharedPtr h1a = lb1.chooseHost(&ctx1).host;
  HostConstSharedPtr h1b = lb1.chooseHost(&ctx1).host;
  ASSERT_NE(h1a, nullptr);
  EXPECT_EQ(h1a.get(), h1b.get());
  EXPECT_EQ("10.1.2.3:8443", h1a->address()->asString());
  EXPECT_EQ("name10.1.2.3:8443", h1a->hostname());
  EXPECT_EQ("10.1.2.3:8443", h1a->observabilityName());

  // Second worker has its own private cache (distinct HostSharedPtr, zero cross-core sharing).
  HostConstSharedPtr h2 = lb2.chooseHost(&ctx1).host;
  ASSERT_NE(h2, nullptr);
  EXPECT_NE(h1a.get(), h2.get());
  EXPECT_EQ("10.1.2.3:8443", h2->address()->asString());

  // HTTP header IPv6 override.
  TestLoadBalancerContext ctx_v6(nullptr, Http::Headers::get().EnvoyOriginalDstHost.get(),
                                 "[2001:db8::1]:9000");
  HostConstSharedPtr h_v6a = lb1.chooseHost(&ctx_v6).host;
  HostConstSharedPtr h_v6b = lb1.chooseHost(&ctx_v6).host;
  ASSERT_NE(h_v6a, nullptr);
  EXPECT_EQ(h_v6a.get(), h_v6b.get());
  EXPECT_EQ("[2001:db8::1]:8443", h_v6a->address()->asString());

  // Restored local address with port override.
  NiceMock<Network::MockConnection> restored_conn;
  restored_conn.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.9.9.9", 1111));
  TestLoadBalancerContext restored_ctx(&restored_conn);
  HostConstSharedPtr h_restored = lb1.chooseHost(&restored_ctx).host;
  ASSERT_NE(h_restored, nullptr);
  EXPECT_EQ("10.9.9.9:8443", h_restored->address()->asString());
  EXPECT_EQ(h_restored.get(), lb1.chooseHost(&restored_ctx).host.get());

  // Non-IP address returns nullptr.
  NiceMock<Network::MockConnection> pipe_conn;
  pipe_conn.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      *Network::Address::PipeInstance::create("unix://foo"));
  TestLoadBalancerContext pipe_ctx(&pipe_conn);
  EXPECT_EQ(lb1.chooseHost(&pipe_ctx).host, nullptr);

  EXPECT_EQ(3UL, lb1.cachedHostCount());
  EXPECT_EQ(1UL, lb2.cachedHostCount());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  // The gauge is the sum over workers: 10.1.2.3:8443 is counted once per load balancer.
  EXPECT_EQ(4UL, cluster_->info()->endpointStats().membership_total_.value());
}

// The table is not bounded, and only the idle sweep removes hosts: never one that a connection
// pool references, and never one that was selected since the sweep last inspected it.
TEST_F(OriginalDstClusterTest, WorkerLocalCacheUnboundedAndSweepKeepsUsedHosts) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
        use_http_header: true
        worker_local_host_cache: {}
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupWorkerLocalFromYaml(yaml);

  OriginalDstCluster::WorkerLocalLoadBalancer lb(handle_);
  const auto choose = [&lb](const std::string& address) {
    TestLoadBalancerContext ctx(nullptr, Http::Headers::get().EnvoyOriginalDstHost.get(), address);
    return lb.chooseHost(&ctx).host;
  };

  // 16 hosts referenced by connection pools (host->used() == true).
  std::vector<HostHandlePtr> handles;
  std::vector<HostConstSharedPtr> pinned;
  for (int i = 0; i < 16; ++i) {
    pinned.push_back(choose(fmt::format("10.0.0.{}:8080", i + 1)));
    ASSERT_NE(pinned.back(), nullptr);
    handles.push_back(pinned.back()->acquireHandle());
  }
  // 1,000 more destinations, each selected once.
  for (int i = 0; i < 1000; ++i) {
    ASSERT_NE(choose(fmt::format("10.1.{}.{}:9000", i >> 8, i & 0xff)), nullptr);
  }
  EXPECT_EQ(1016UL, lb.cachedHostCount());
  EXPECT_EQ(1016UL, cluster_->info()->endpointStats().membership_total_.value());
  EXPECT_EQ(1016UL, cluster_->info()->endpointStats().membership_healthy_.value());

  // The first pass, split across calls, only unmarks.
  for (int call = 0; call < 11; ++call) {
    EXPECT_EQ(0UL, lb.runIncrementalCleanup(100));
  }
  EXPECT_EQ(1016UL, lb.cachedHostCount());

  // A host selected again between passes survives the next pass.
  HostConstSharedPtr reselected = choose("10.1.0.7:9000");
  ASSERT_NE(reselected, nullptr);

  size_t removed = 0;
  for (int call = 0; call < 11; ++call) {
    removed += lb.runIncrementalCleanup(100);
  }
  EXPECT_EQ(999UL, removed);
  EXPECT_EQ(17UL, lb.cachedHostCount());
  EXPECT_EQ(17UL, cluster_->info()->endpointStats().membership_total_.value());
  EXPECT_EQ(17UL, cluster_->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(reselected.get(), choose("10.1.0.7:9000").get());

  // Hosts referenced by connection pools stay for as long as they are referenced.
  for (int pass = 0; pass < 3; ++pass) {
    lb.runIncrementalCleanup(100);
  }
  EXPECT_EQ(16UL, lb.cachedHostCount());
  for (int i = 0; i < 16; ++i) {
    EXPECT_EQ(pinned[i].get(), choose(fmt::format("10.0.0.{}:8080", i + 1)).get());
  }

  handles.clear();
  lb.runIncrementalCleanup(100);
  lb.runIncrementalCleanup(100);
  EXPECT_EQ(0UL, lb.cachedHostCount());
  EXPECT_EQ(0UL, cluster_->info()->endpointStats().membership_total_.value());
}

// Randomized operations on WorkerLocalHostCache checked against the properties the load balancer
// relies on.
TEST_F(OriginalDstClusterTest, WorkerLocalHostCacheRandomizedSweep) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
        worker_local_host_cache: {}
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupWorkerLocalFromYaml(yaml);

  struct ModelEntry {
    HostSharedPtr host;
    HostHandlePtr handle;
    // Inserted or looked up since the previous sweepIdle() call.
    bool touched{true};
  };
  std::map<uint32_t, ModelEntry> model;
  WorkerLocalHostCache cache;
  const auto key_for = [](uint32_t id) {
    OriginalDstIpPortKey key;
    const Network::Address::Ipv4Instance address(
        fmt::format("10.{}.{}.{}", (id >> 16) & 0xff, (id >> 8) & 0xff, id & 0xff), 80);
    EXPECT_TRUE(OriginalDstIpPortKey::fromAddress(address, std::nullopt, key));
    return key;
  };
  const auto cached_hosts = [&cache]() {
    std::set<const Host*> hosts;
    cache.forEachHost([&hosts](const HostSharedPtr& host) { hosts.insert(host.get()); });
    return hosts;
  };

  TestRandomGenerator rng;
  for (int step = 0; step < 20000; ++step) {
    const uint32_t id = rng.random() % 64;
    auto it = model.find(id);
    const uint32_t op = rng.random() % 20;
    if (op < 16) {
      // Select: look up, and insert on a miss.
      if (it != model.end()) {
        ASSERT_EQ(it->second.host.get(), cache.lookup(key_for(id)).get());
        it->second.touched = true;
      } else {
        ASSERT_EQ(nullptr, cache.lookup(key_for(id)));
        HostSharedPtr host = OriginalDstHostImpl::create(
            cluster_->info(),
            std::make_shared<Network::Address::Ipv4Instance>(
                fmt::format("10.{}.{}.{}", (id >> 16) & 0xff, (id >> 8) & 0xff, id & 0xff), 80),
            cluster_->defaultSocketFactory());
        cache.insert(key_for(id), host);
        model[id].host = std::move(host);
      }
    } else if (op == 16) {
      // A connection pool takes a reference.
      if (it != model.end() && it->second.handle == nullptr) {
        it->second.handle = it->second.host->acquireHandle();
      }
    } else if (op == 17) {
      // The connection pool releases it.
      if (it != model.end()) {
        it->second.handle.reset();
      }
    } else {
      // Sweep with a budget that is sometimes smaller and sometimes larger than the table.
      const size_t removed = cache.sweepIdle(rng.random() % 24);
      const std::set<const Host*> remaining = cached_hosts();
      ASSERT_EQ(cache.size(), remaining.size());
      ASSERT_EQ(model.size() - removed, remaining.size());
      for (auto model_it = model.begin(); model_it != model.end();) {
        ModelEntry& entry = model_it->second;
        if (remaining.count(entry.host.get()) > 0) {
          entry.touched = false;
          ++model_it;
          continue;
        }
        // Removed: no connection pool may reference it, and it must not have been selected since
        // the previous call.
        ASSERT_EQ(nullptr, entry.handle);
        ASSERT_FALSE(entry.touched);
        model_it = model.erase(model_it);
      }
    }
  }

  // With no further use, everything that is not referenced goes away: the first call finishes the
  // pass that is in progress, the second unmarks the hosts used since they were last inspected
  // and the third removes them.
  size_t referenced = 0;
  for (const auto& [id, entry] : model) {
    referenced += entry.handle != nullptr ? 1 : 0;
  }
  cache.sweepIdle(1000);
  cache.sweepIdle(1000);
  cache.sweepIdle(1000);
  EXPECT_EQ(referenced, cache.size());
  for (auto& [id, entry] : model) {
    entry.handle.reset();
  }
  cache.sweepIdle(1000);
  EXPECT_EQ(0UL, cache.size());
}

TEST_F(OriginalDstClusterTest, WorkerLocalCacheIncrementalSweepAndDrainIteration) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 5s
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
        worker_local_host_cache: {}
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupWorkerLocalFromYaml(yaml);

  // Capture the worker-local sweep timer created on the TLS mock dispatcher.
  Event::MockTimer* worker_timer = new Event::MockTimer(&server_context_.thread_local_.dispatcher_);
  EXPECT_CALL(*worker_timer, enableTimer(_, _)).Times(testing::AtLeast(1));
  EXPECT_CALL(*worker_timer, disableTimer());

  OriginalDstCluster::WorkerLocalLoadBalancer lb(handle_);

  std::vector<NiceMock<Network::MockConnection>> conns(40);
  HostHandlePtr pinned_handle;
  const Host* pinned_ptr = nullptr;
  for (int i = 0; i < 40; ++i) {
    conns[i].stream_info_.filterState()->setData(
        Upstream::OriginalDstClusterFilterStateKey,
        std::make_shared<Network::AddressObject>(std::make_shared<Network::Address::Ipv4Instance>(
            fmt::format("10.2.0.{}", i + 1), 8080)));
    TestLoadBalancerContext ctx(&conns[i]);
    HostConstSharedPtr host = lb.chooseHost(&ctx).host;
    ASSERT_NE(host, nullptr);
    if (i == 0) {
      pinned_ptr = host.get();
      pinned_handle = host->acquireHandle();
    }
  }
  EXPECT_EQ(40UL, lb.cachedHostCount());
  EXPECT_EQ(40UL, cluster_->info()->endpointStats().membership_total_.value());
  EXPECT_EQ(40UL, cluster_->info()->endpointStats().membership_healthy_.value());
  EXPECT_EQ(40UL, cluster_->info()->endpointStats().membership_change_.value());

  // Verify forEachLocalHost enumerates all 40 cached hosts for CDS drain.
  size_t drained_seen = 0;
  lb.forEachLocalHost([&](const HostSharedPtr& host) {
    ASSERT_NE(host, nullptr);
    ++drained_seen;
  });
  EXPECT_EQ(40UL, drained_seen);

  // The first timer pass only unmarks hosts.
  worker_timer->invokeCallback();
  EXPECT_EQ(40UL, lb.cachedHostCount());

  // The second timer pass removes the 39 idle hosts and keeps the one a pool references.
  worker_timer->invokeCallback();
  EXPECT_EQ(1UL, lb.cachedHostCount());
  EXPECT_EQ(1UL, cluster_->info()->endpointStats().membership_total_.value());
  EXPECT_EQ(1UL, cluster_->info()->endpointStats().membership_healthy_.value());

  TestLoadBalancerContext pinned_ctx(&conns[0]);
  EXPECT_EQ(lb.chooseHost(&pinned_ctx).host.get(), pinned_ptr);

  // Releasing the handle allows subsequent sweep passes to reclaim the final host.
  pinned_handle.reset();
  worker_timer->invokeCallback();
  worker_timer->invokeCallback();
  EXPECT_EQ(0UL, lb.cachedHostCount());
  EXPECT_EQ(0UL, cluster_->info()->endpointStats().membership_total_.value());
  EXPECT_EQ(0UL, cluster_->info()->endpointStats().membership_healthy_.value());
}

// A sweep pass takes about one cleanup interval whatever the number of hosts: the timer first
// ticks more often, and then inspects more hosts per tick.
TEST_F(OriginalDstClusterTest, WorkerLocalCacheSweepTimerSchedule) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 0.1s
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
        use_http_header: true
        worker_local_host_cache: {}
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupWorkerLocalFromYaml(yaml);

  Event::MockTimer* worker_timer = new Event::MockTimer(&server_context_.thread_local_.dispatcher_);
  // An empty table is swept once per cleanup interval.
  EXPECT_CALL(*worker_timer, enableTimer(std::chrono::milliseconds(100), _));
  EXPECT_CALL(*worker_timer, disableTimer());
  OriginalDstCluster::WorkerLocalLoadBalancer lb(handle_);

  const auto add_hosts = [&lb](int first, int last) {
    for (int i = first; i < last; ++i) {
      TestLoadBalancerContext ctx(nullptr, Http::Headers::get().EnvoyOriginalDstHost.get(),
                                  fmt::format("10.3.{}.{}:80", i >> 8, i & 0xff));
      ASSERT_NE(lb.chooseHost(&ctx).host, nullptr);
    }
  };

  // 320 hosts are swept in five ticks of 64 hosts per interval.
  add_hosts(0, 320);
  EXPECT_CALL(*worker_timer, enableTimer(std::chrono::milliseconds(20), _));
  worker_timer->invokeCallback();

  // Ticks are at least 10ms apart, so with 1,280 hosts each tick inspects 128 of them. The rest
  // of the first pass, one tick of 64 hosts and nine of 128, only unmarks hosts.
  add_hosts(320, 1280);
  EXPECT_CALL(*worker_timer, enableTimer(std::chrono::milliseconds(10), _)).Times(11);
  for (int tick = 0; tick < 10; ++tick) {
    worker_timer->invokeCallback();
  }
  EXPECT_EQ(1280UL, lb.cachedHostCount());
  // The first tick of the second pass removes 128 idle hosts.
  worker_timer->invokeCallback();
  EXPECT_EQ(1152UL, lb.cachedHostCount());
}

TEST_F(OriginalDstClusterTest, WorkerLocalCacheRejectsHealthChecks) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
    health_checks:
    - timeout: 1s
      interval: 1s
      unhealthy_threshold: 2
      healthy_threshold: 2
      tcp_health_check: {}
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
        worker_local_host_cache: {}
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      setupWorkerLocalFromYaml(yaml), EnvoyException,
      "ORIGINAL_DST cluster with worker_local_host_cache does not support health_checks");
}

TEST_F(OriginalDstClusterTest, WorkerLocalCacheRejectsOutlierDetection) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
    outlier_detection: {}
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
        worker_local_host_cache: {}
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      setupWorkerLocalFromYaml(yaml), EnvoyException,
      "ORIGINAL_DST cluster with worker_local_host_cache does not support outlier_detection");
}

TEST_F(OriginalDstClusterTest, WorkerLocalCacheRejectsPerEndpointStats) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
    track_cluster_stats:
      per_endpoint_stats: true
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
        worker_local_host_cache: {}
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(setupWorkerLocalFromYaml(yaml), EnvoyException,
                            "ORIGINAL_DST cluster with worker_local_host_cache does not support "
                            "track_cluster_stats.per_endpoint_stats");
}

TEST_F(OriginalDstClusterTest, WorkerLocalCacheRejectsNetworkNamespaceAddress) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
        worker_local_host_cache: {}
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupWorkerLocalFromYaml(yaml);

  OriginalDstCluster::WorkerLocalLoadBalancer lb(handle_);
  NiceMock<Network::MockConnection> conn;
  conn.stream_info_.filterState()->setData(
      Upstream::OriginalDstClusterFilterStateKey,
      std::make_shared<Network::AddressObject>(std::make_shared<Network::Address::Ipv4Instance>(
          "10.1.2.3", 8080, nullptr, "/var/run/netns/tenant1")));
  TestLoadBalancerContext ctx(&conn);

  EXPECT_EQ(lb.chooseHost(&ctx).host, nullptr);
  EXPECT_EQ(0UL, lb.cachedHostCount());
}

TEST_F(OriginalDstClusterTest, WorkerLocalCacheTransportSocketMatchAndMembershipStats) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
        worker_local_host_cache: {}
  )EOF";

  EXPECT_CALL(initialized_, ready());
  setupWorkerLocalFromYaml(yaml);

  {
    OriginalDstCluster::WorkerLocalLoadBalancer lb(handle_);
    NiceMock<Network::MockConnection> conn1;
    conn1.stream_info_.filterState()->setData(
        Upstream::OriginalDstClusterFilterStateKey,
        std::make_shared<Network::AddressObject>(
            std::make_shared<Network::Address::Ipv4Instance>("10.5.0.1", 8080)));
    TestLoadBalancerContext ctx1(&conn1);

    // First miss creates host and increments default transport socket match + membership stats.
    ASSERT_NE(lb.chooseHost(&ctx1).host, nullptr);
    EXPECT_EQ(1UL, cluster_->info()->endpointStats().membership_total_.value());
    EXPECT_EQ(1UL, cluster_->info()->endpointStats().membership_healthy_.value());
    EXPECT_EQ(1UL, cluster_->info()->endpointStats().membership_change_.value());
    EXPECT_EQ(1UL, cluster_->defaultSocketMatchStats().total_match_count_.value());

    // Cache hit does not increment creation counters.
    ASSERT_NE(lb.chooseHost(&ctx1).host, nullptr);
    EXPECT_EQ(1UL, cluster_->defaultSocketMatchStats().total_match_count_.value());
    EXPECT_EQ(1UL, cluster_->info()->endpointStats().membership_change_.value());

    // Two more destinations.
    for (int i = 2; i <= 3; ++i) {
      NiceMock<Network::MockConnection> conn;
      conn.stream_info_.filterState()->setData(
          Upstream::OriginalDstClusterFilterStateKey,
          std::make_shared<Network::AddressObject>(
              std::make_shared<Network::Address::Ipv4Instance>(fmt::format("10.5.0.{}", i), 8080)));
      TestLoadBalancerContext ctx(&conn);
      ASSERT_NE(lb.chooseHost(&ctx).host, nullptr);
    }
    EXPECT_EQ(3UL, lb.cachedHostCount());
    EXPECT_EQ(3UL, cluster_->info()->endpointStats().membership_total_.value());
    EXPECT_EQ(3UL, cluster_->info()->endpointStats().membership_healthy_.value());
    EXPECT_EQ(3UL, cluster_->info()->endpointStats().membership_change_.value());
    EXPECT_EQ(3UL, cluster_->defaultSocketMatchStats().total_match_count_.value());
  }

  // Destroying the worker load balancer returns the membership gauges to zero.
  EXPECT_EQ(0UL, cluster_->info()->endpointStats().membership_total_.value());
  EXPECT_EQ(0UL, cluster_->info()->endpointStats().membership_healthy_.value());
}

// Parameterized suite exercising existing OriginalDstCluster routing, override, and lifecycle
// behaviors identically under both legacy main-thread mode and worker_local_host_cache mode.
class OriginalDstClusterModeTest : public OriginalDstClusterTest,
                                   public testing::WithParamInterface<bool> {
public:
  bool useWorkerLocalCache() const { return GetParam(); }

  void setupMode(const std::string& original_dst_fields = "",
                 const std::string& extra_cluster_fields = "") {
    if (!useWorkerLocalCache()) {
      std::string yaml = fmt::format(R"EOF(
    name: name
    connect_timeout: 1.250s
    type: ORIGINAL_DST
    lb_policy: CLUSTER_PROVIDED
{}
)EOF",
                                     extra_cluster_fields);
      if (!original_dst_fields.empty()) {
        yaml += "    original_dst_lb_config:\n" + original_dst_fields;
      }
      setupFromYaml(yaml);
    } else {
      std::string yaml = fmt::format(R"EOF(
    name: name
    connect_timeout: 1.250s
    lb_policy: CLUSTER_PROVIDED
{}
    cluster_type:
      name: envoy.cluster.original_dst
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
        worker_local_host_cache: {{}}
)EOF",
                                     extra_cluster_fields);
      if (!original_dst_fields.empty()) {
        yaml += original_dst_fields;
      }
      setupWorkerLocalFromYaml(yaml);
    }
  }

  LoadBalancerPtr createLb() { return createLbFromHandle(); }

  HostConstSharedPtr chooseHostExpectAdd(LoadBalancer& lb, LoadBalancerContext* context) {
    if (!useWorkerLocalCache()) {
      Event::PostCb post_cb;
      EXPECT_CALL(membership_updated_, ready());
      EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
        post_cb = std::move(cb);
      });
      HostConstSharedPtr host = lb.chooseHost(context).host;
      if (post_cb) {
        post_cb();
      }
      return host;
    }
    EXPECT_CALL(membership_updated_, ready()).Times(0);
    EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
    return lb.chooseHost(context).host;
  }

  HostConstSharedPtr chooseHostExpectNoAdd(LoadBalancer& lb, LoadBalancerContext* context) {
    EXPECT_CALL(membership_updated_, ready()).Times(0);
    EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
    return lb.chooseHost(context).host;
  }
};

INSTANTIATE_TEST_SUITE_P(CacheModes, OriginalDstClusterModeTest, testing::Values(false, true),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "WorkerLocalCache" : "Legacy";
                         });

TEST_P(OriginalDstClusterModeTest, NoContextAndNonIp) {
  EXPECT_CALL(initialized_, ready());
  setupMode();

  auto lb = createLb();
  TestLoadBalancerContext null_ctx(nullptr);
  EXPECT_EQ(chooseHostExpectNoAdd(*lb, &null_ctx), nullptr);
  EXPECT_EQ(chooseHostExpectNoAdd(*lb, nullptr), nullptr);
  EXPECT_EQ(nullptr, lb->peekAnotherHost(nullptr));
  EXPECT_FALSE(lb->lifetimeCallbacks().has_value());
  std::vector<uint8_t> hash_key;
  auto mock_host = std::make_shared<NiceMock<MockHost>>();
  EXPECT_FALSE(lb->selectExistingConnection(nullptr, *mock_host, hash_key).has_value());

  NiceMock<Network::MockConnection> conn;
  TestLoadBalancerContext unrestored_ctx(&conn);
  EXPECT_EQ(chooseHostExpectNoAdd(*lb, &unrestored_ctx), nullptr);

  conn.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      *Network::Address::PipeInstance::create("unix://foo"));
  EXPECT_EQ(chooseHostExpectNoAdd(*lb, &unrestored_ctx), nullptr);
}

TEST_P(OriginalDstClusterModeTest, ConnectionIpv6) {
  EXPECT_CALL(initialized_, ready());
  setupMode();

  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  connection.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv6Instance>("FD00::1"));

  auto lb = createLb();
  HostConstSharedPtr host = chooseHostExpectAdd(*lb, &lb_context);
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(*connection.connectionInfoProvider().localAddress(), *host->address());

  EXPECT_CALL(server_context_.dispatcher_,
              createClientConnection_(
                  PointeesEq(connection.connectionInfoProvider().localAddress()), _, _, _))
      .WillOnce(Return(new NiceMock<Network::MockClientConnection>()));
  host->createConnection(server_context_.dispatcher_, nullptr, nullptr);
}

// The upstream bind config of the cluster applies to the connections of a host in both modes.
TEST_P(OriginalDstClusterModeTest, UpstreamBindConfig) {
  EXPECT_CALL(initialized_, ready());
  setupMode("", R"EOF(
    upstream_bind_config:
      source_address:
        address: 10.9.8.7
        port_value: 0
      socket_options:
      - level: 1
        name: 2
        int_value: 3
        state: STATE_PREBIND)EOF");

  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  connection.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11", 8080));

  auto lb = createLb();
  HostConstSharedPtr host = chooseHostExpectAdd(*lb, &lb_context);
  ASSERT_NE(host, nullptr);

  // What the cluster asks for: the source address and the socket option above.
  const UpstreamLocalAddress expected =
      cluster_->info()->getUpstreamLocalAddressSelector()->getUpstreamLocalAddress(host->address(),
                                                                                   nullptr, {});
  ASSERT_NE(expected.address_, nullptr);
  EXPECT_EQ("10.9.8.7:0", expected.address_->asString());
  ASSERT_NE(expected.socket_options_, nullptr);
  ASSERT_FALSE(expected.socket_options_->empty());

  EXPECT_CALL(
      server_context_.dispatcher_,
      createClientConnection_(PointeesEq(host->address()), PointeesEq(expected.address_), _, _))
      .WillOnce([&expected](Network::Address::InstanceConstSharedPtr,
                            Network::Address::InstanceConstSharedPtr, Network::TransportSocketPtr&,
                            const Network::ConnectionSocket::OptionsSharedPtr& options)
                    -> Network::ClientConnection* {
        EXPECT_NE(options, nullptr);
        if (options != nullptr) {
          EXPECT_EQ(*expected.socket_options_, *options);
        }
        return new NiceMock<Network::MockClientConnection>();
      });
  host->createConnection(server_context_.dispatcher_, nullptr, nullptr);
}

TEST_P(OriginalDstClusterModeTest, UseHttpHeaderEnabled) {
  EXPECT_CALL(initialized_, ready());
  setupMode("        use_http_header: true\n");

  auto lb = createLb();
  TestLoadBalancerContext ctx1(nullptr, Http::Headers::get().EnvoyOriginalDstHost.get(),
                               "127.0.0.1:5555");
  HostConstSharedPtr host1 = chooseHostExpectAdd(*lb, &ctx1);
  ASSERT_NE(host1, nullptr);
  EXPECT_EQ("127.0.0.1:5555", host1->address()->asString());

  NiceMock<Network::MockConnection> conn2;
  TestLoadBalancerContext ctx2(&conn2, Http::Headers::get().EnvoyOriginalDstHost.get(),
                               "127.0.0.1:5556");
  HostConstSharedPtr host2 = chooseHostExpectAdd(*lb, &ctx2);
  ASSERT_NE(host2, nullptr);
  EXPECT_EQ("127.0.0.1:5556", host2->address()->asString());

  TestLoadBalancerContext ctx3(nullptr, Http::Headers::get().EnvoyOriginalDstHost.get(), "");
  EXPECT_EQ(chooseHostExpectNoAdd(*lb, &ctx3), nullptr);
  EXPECT_EQ(
      1, TestUtility::findCounter(stats_store_, "cluster.name.original_dst_host_invalid")->value());

  TestLoadBalancerContext ctx4(nullptr, Http::Headers::get().EnvoyOriginalDstHost.get(), "a.b.c.d");
  EXPECT_EQ(chooseHostExpectNoAdd(*lb, &ctx4), nullptr);
  EXPECT_EQ(
      2, TestUtility::findCounter(stats_store_, "cluster.name.original_dst_host_invalid")->value());
}

TEST_P(OriginalDstClusterModeTest, UseHttpAuthorityHeader) {
  EXPECT_CALL(initialized_, ready());
  setupMode("        use_http_header: true\n"
            "        http_header_name: \":authority\"\n");

  auto lb = createLb();
  TestLoadBalancerContext ctx(nullptr, Http::Headers::get().Host.get(), "127.0.0.1:6666");
  ctx.downstream_headers_->setCopy(Http::Headers::get().EnvoyOriginalDstHost, "127.0.0.1:5555");
  HostConstSharedPtr host = chooseHostExpectAdd(*lb, &ctx);
  ASSERT_NE(host, nullptr);
  EXPECT_EQ("127.0.0.1:6666", host->address()->asString());
}

TEST_P(OriginalDstClusterModeTest, UseHttpHeaderDisabled) {
  EXPECT_CALL(initialized_, ready());
  setupMode();

  auto lb = createLb();
  NiceMock<Network::MockConnection> conn1;
  conn1.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11"));
  TestLoadBalancerContext ctx1(&conn1, Http::Headers::get().EnvoyOriginalDstHost.get(),
                               "127.0.0.1:5555");
  HostConstSharedPtr host1 = chooseHostExpectAdd(*lb, &ctx1);
  ASSERT_NE(host1, nullptr);
  EXPECT_EQ(*conn1.connectionInfoProvider().localAddress(), *host1->address());

  NiceMock<Network::MockConnection> conn2;
  conn2.stream_info_.downstream_connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11"));
  TestLoadBalancerContext ctx2(&conn2, Http::Headers::get().EnvoyOriginalDstHost.get(),
                               "127.0.0.1:5555");
  EXPECT_EQ(chooseHostExpectNoAdd(*lb, &ctx2), nullptr);
}

TEST_P(OriginalDstClusterModeTest, UseMetadataKeyPrecedenceAndListAndInvalid) {
  EXPECT_CALL(initialized_, ready());
  setupMode("        metadata_key:\n"
            "          key: xxx\n"
            "          path:\n"
            "          - key: a\n"
            "          - key: b\n");

  auto lb = createLb();
  NiceMock<Network::MockConnection> conn;
  NiceMock<StreamInfo::MockStreamInfo> req_si;
  TestLoadBalancerContext ctx(&conn, &req_si);

  envoy::config::core::v3::Metadata req_md;
  (*(*(*req_md.mutable_filter_metadata())["xxx"].mutable_fields())["a"]
        .mutable_struct_value()
        ->mutable_fields())["b"]
      .set_string_value("127.0.0.1:6666");
  envoy::config::core::v3::Metadata conn_md;
  (*(*(*conn_md.mutable_filter_metadata())["xxx"].mutable_fields())["a"]
        .mutable_struct_value()
        ->mutable_fields())["b"]
      .set_string_value("127.0.0.1:7777");
  EXPECT_CALL(Const(req_si), dynamicMetadata()).WillRepeatedly(ReturnRef(req_md));
  EXPECT_CALL(Const(conn.stream_info_), dynamicMetadata()).WillRepeatedly(ReturnRef(conn_md));

  HostConstSharedPtr host1 = chooseHostExpectAdd(*lb, &ctx);
  ASSERT_NE(host1, nullptr);
  EXPECT_EQ("127.0.0.1:6666", host1->address()->asString());

  // Connection metadata fallback when no request stream info is present.
  TestLoadBalancerContext conn_only_ctx(&conn);
  HostConstSharedPtr host2 = chooseHostExpectAdd(*lb, &conn_only_ctx);
  ASSERT_NE(host2, nullptr);
  EXPECT_EQ("127.0.0.1:7777", host2->address()->asString());

  // List value in dynamic metadata extracts first element.
  NiceMock<Network::MockConnection> list_conn;
  TestLoadBalancerContext list_ctx(&list_conn);
  envoy::config::core::v3::Metadata list_md;
  (*(*(*list_md.mutable_filter_metadata())["xxx"].mutable_fields())["a"]
        .mutable_struct_value()
        ->mutable_fields())["b"]
      .mutable_list_value()
      ->add_values()
      ->set_string_value("127.0.0.1:8888");
  EXPECT_CALL(Const(list_conn.stream_info_), dynamicMetadata()).WillRepeatedly(ReturnRef(list_md));
  HostConstSharedPtr host3 = chooseHostExpectAdd(*lb, &list_ctx);
  ASSERT_NE(host3, nullptr);
  EXPECT_EQ("127.0.0.1:8888", host3->address()->asString());

  // Invalid dynamic metadata increments original_dst_host_invalid.
  NiceMock<Network::MockConnection> bad_conn;
  TestLoadBalancerContext bad_ctx(&bad_conn);
  envoy::config::core::v3::Metadata bad_md;
  (*(*(*bad_md.mutable_filter_metadata())["xxx"].mutable_fields())["a"]
        .mutable_struct_value()
        ->mutable_fields())["b"]
      .set_string_value("$IP$");
  EXPECT_CALL(Const(bad_conn.stream_info_), dynamicMetadata()).WillRepeatedly(ReturnRef(bad_md));
  EXPECT_EQ(chooseHostExpectNoAdd(*lb, &bad_ctx), nullptr);
  EXPECT_EQ(
      1, TestUtility::findCounter(stats_store_, "cluster.name.original_dst_host_invalid")->value());
}

TEST_P(OriginalDstClusterModeTest, UseFilterStateAndPortOverride) {
  EXPECT_CALL(initialized_, ready());
  setupMode("        use_http_header: true\n"
            "        upstream_port_override: 443\n");

  auto lb = createLb();
  // Request stream info filter state takes priority over connection filter state & header.
  NiceMock<Network::MockConnection> conn;
  conn.stream_info_.filterState()->setData(
      Upstream::OriginalDstClusterFilterStateKey,
      std::make_shared<Network::AddressObject>(
          std::make_shared<Network::Address::Ipv4Instance>("10.10.11.12", 7777)));
  NiceMock<StreamInfo::MockStreamInfo> req_si;
  req_si.filterState()->setData(
      Upstream::OriginalDstClusterFilterStateKey,
      std::make_shared<Network::AddressObject>(
          std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11", 6666)));

  TestLoadBalancerContext req_ctx(&conn, &req_si);
  req_ctx.downstream_headers_ =
      std::make_unique<Http::TestRequestHeaderMapImpl>(Http::TestRequestHeaderMapImpl{
          {Http::Headers::get().EnvoyOriginalDstHost.get(), "127.0.0.1:5555"}});
  HostConstSharedPtr host1 = chooseHostExpectAdd(*lb, &req_ctx);
  ASSERT_NE(host1, nullptr);
  EXPECT_EQ("10.10.11.11:443", host1->address()->asString());
  // Second hit returns the exact same cached host without adding.
  EXPECT_EQ(chooseHostExpectNoAdd(*lb, &req_ctx).get(), host1.get());

  // Connection filter state takes priority over header when request filter state is absent.
  TestLoadBalancerContext conn_ctx(&conn, Http::Headers::get().EnvoyOriginalDstHost.get(),
                                   "127.0.0.1:5555");
  HostConstSharedPtr host2 = chooseHostExpectAdd(*lb, &conn_ctx);
  ASSERT_NE(host2, nullptr);
  EXPECT_EQ("10.10.11.12:443", host2->address()->asString());
}

TEST_P(OriginalDstClusterModeTest, HostInUseSurvivesCleanup) {
  EXPECT_CALL(initialized_, ready());
  setupMode("", "    cleanup_interval: 1s");

  Event::MockTimer* worker_timer = nullptr;
  if (useWorkerLocalCache()) {
    worker_timer = new Event::MockTimer(&server_context_.thread_local_.dispatcher_);
    EXPECT_CALL(*worker_timer, enableTimer(_, _)).Times(testing::AtLeast(1));
    EXPECT_CALL(*worker_timer, disableTimer());
  }

  auto lb = createLb();
  NiceMock<Network::MockConnection> conn;
  conn.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.10.11.11", 8080));
  TestLoadBalancerContext ctx(&conn);

  HostConstSharedPtr host = chooseHostExpectAdd(*lb, &ctx);
  ASSERT_NE(host, nullptr);
  HostHandlePtr handle = host->acquireHandle();
  EXPECT_TRUE(host->used());

  // Run two cleanup cycles while handle is active; host must remain retained.
  for (int round = 0; round < 2; ++round) {
    if (useWorkerLocalCache()) {
      worker_timer->invokeCallback();
    } else {
      EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
      cleanup_timer_->invokeCallback();
    }
  }
  EXPECT_EQ(chooseHostExpectNoAdd(*lb, &ctx).get(), host.get());
  EXPECT_EQ(1UL, cluster_->info()->endpointStats().membership_total_.value());

  // Releasing handle allows subsequent cleanup cycles to evict the idle host.
  handle.reset();
  if (useWorkerLocalCache()) {
    worker_timer->invokeCallback();
    worker_timer->invokeCallback();
  } else {
    EXPECT_CALL(*cleanup_timer_, enableTimer(_, _)).Times(2);
    EXPECT_CALL(membership_updated_, ready());
    cleanup_timer_->invokeCallback();
    cleanup_timer_->invokeCallback();
  }
  EXPECT_EQ(0UL, cluster_->info()->endpointStats().membership_total_.value());
}

} // namespace
} // namespace Upstream
} // namespace Envoy

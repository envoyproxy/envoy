#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/extensions/clusters/common/dns/v3/dns.pb.h"
#include "envoy/extensions/clusters/dns/v3/dns_cluster.pb.h"
#include "envoy/extensions/clusters/dynamic_forward_proxy/v3/cluster.pb.h"
#include "envoy/extensions/clusters/dynamic_forward_proxy/v3/cluster.pb.validate.h"

#include "source/common/router/string_accessor_impl.h"
#include "source/common/singleton/manager_impl.h"
#include "source/common/upstream/cluster_factory_impl.h"
#include "source/extensions/clusters/dynamic_forward_proxy/cluster.h"

#include "test/common/upstream/utility.h"
#include "test/extensions/common/dynamic_forward_proxy/mocks.h"
#include "test/mocks/http/conn_pool.h"
#include "test/mocks/network/connection.h"
#include "test/mocks/server/admin.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/server/options.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/upstream/health_checker.h"
#include "test/mocks/upstream/host.h"
#include "test/mocks/upstream/load_balancer.h"
#include "test/mocks/upstream/load_balancer_context.h"
#include "test/mocks/upstream/priority_set.h"
#include "test/test_common/environment.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"

using testing::_;
using testing::AnyNumber;
using testing::AtLeast;
using testing::DoAll;
using testing::InSequence;
using testing::NiceMock;
using testing::Return;
using testing::SizeIs;
using testing::StrictMock;

namespace Envoy {
namespace Extensions {
namespace Clusters {
namespace DynamicForwardProxy {

class ClusterTest : public testing::Test,
                    public Extensions::Common::DynamicForwardProxy::DnsCacheManagerFactory {
public:
  void initialize(const std::string& yaml_config, bool uses_tls, bool coalesce = false) {
    scoped_runtime_.mergeValues({{"envoy.reloadable_features.dfp_cluster_coalesce_host_updates",
                                  coalesce ? "true" : "false"}});
    if (coalesce) {
      host_update_flush_ = new NiceMock<Event::MockSchedulableCallback>(
          &server_context_.dispatcher_, &host_update_flush_destroyed_);
    }
    envoy::config::cluster::v3::Cluster cluster_config =
        Upstream::parseClusterFromV3Yaml(yaml_config);
    envoy::extensions::clusters::dynamic_forward_proxy::v3::ClusterConfig config;
    THROW_IF_NOT_OK(Config::Utility::translateOpaqueConfig(
        cluster_config.cluster_type().typed_config(), ProtobufMessage::getStrictValidationVisitor(),
        config));

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               true);

    ON_CALL(server_context_, api()).WillByDefault(testing::ReturnRef(*api_));

    if (uses_tls) {
      EXPECT_CALL(server_context_.ssl_context_manager_, createSslClientContext(_, _));
    }
    EXPECT_CALL(*dns_cache_manager_, getCache(_));
    // Below we return a nullptr handle which has no effect on the code under test but isn't
    // actually correct. It's possible this will have to change in the future.
    EXPECT_CALL(*dns_cache_manager_->dns_cache_, addUpdateCallbacks_(_))
        .WillOnce(DoAll(SaveArgAddress(&update_callbacks_), Return(nullptr)));
    auto cache = dns_cache_manager_->getCache(config.dns_cache_config()).value();
    absl::Status creation_status = absl::OkStatus();
    cluster_.reset(new Cluster(cluster_config, std::move(cache), config, factory_context,
                               this->get(), creation_status));
    THROW_IF_NOT_OK_REF(creation_status);
    thread_aware_lb_ = std::make_unique<Cluster::ThreadAwareLoadBalancer>(cluster_);
    lb_factory_ = thread_aware_lb_->factory();
    refreshLb();

    ON_CALL(lb_context_, downstreamHeaders()).WillByDefault(Return(&downstream_headers_));
    ON_CALL(connection_, streamInfo()).WillByDefault(ReturnRef(stream_info_));
    ON_CALL(lb_context_, requestStreamInfo()).WillByDefault(Return(&stream_info_));
    ON_CALL(lb_context_, downstreamConnection()).WillByDefault(Return(&connection_));

    member_update_cb_ = cluster_->prioritySet().addMemberUpdateCb(
        [this](const Upstream::HostVector& hosts_added, const Upstream::HostVector& hosts_removed) {
          onMemberUpdateCb(hosts_added, hosts_removed);
          return absl::OkStatus();
        });

    absl::flat_hash_map<std::string, Extensions::Common::DynamicForwardProxy::DnsHostInfoSharedPtr>
        existing_hosts;
    for (const auto& host : host_map_) {
      existing_hosts.emplace(host.first, host.second);
    }
    EXPECT_CALL(*dns_cache_manager_->dns_cache_, iterateHostMap(_)).WillOnce([&](auto cb) {
      for (const auto& host : host_map_) {
        cb(host.first, host.second);
      }
    });
    if (!existing_hosts.empty()) {
      EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(existing_hosts.size()), SizeIs(0)));
    }
    cluster_->initialize([] { return absl::OkStatus(); });
  }

  Extensions::Common::DynamicForwardProxy::DnsCacheManagerSharedPtr get() override {
    return dns_cache_manager_;
  }

  void makeTestHost(const std::string& host, const std::string& address) {
    EXPECT_TRUE(host_map_.find(host) == host_map_.end());
    host_map_[host] = std::make_shared<Extensions::Common::DynamicForwardProxy::MockDnsHostInfo>();
    host_map_[host]->address_ = Network::Utility::parseInternetAddressNoThrow(address);

    // Allow touch() to still be strict.
    EXPECT_CALL(*host_map_[host], address()).Times(AtLeast(0));
    EXPECT_CALL(*host_map_[host], addressList()).Times(AtLeast(0));
    EXPECT_CALL(*host_map_[host], isIpAddress()).Times(AtLeast(0));
    EXPECT_CALL(*host_map_[host], resolvedHost()).Times(AtLeast(0));
  }

  void updateTestHostAddress(const std::string& host, const std::string& address) {
    EXPECT_FALSE(host_map_.find(host) == host_map_.end());
    host_map_[host]->address_ = Network::Utility::parseInternetAddressNoThrow(address);
  }

  void refreshLb() { lb_ = lb_factory_->create(lb_params_); }

  Upstream::MockLoadBalancerContext* setHostAndReturnContext(const std::string& host) {
    downstream_headers_.remove(":authority");
    downstream_headers_.addCopy(":authority", host);
    return &lb_context_;
  }

  Upstream::MockLoadBalancerContext* setFilterStateHostAndReturnContext(const std::string& host) {
    StreamInfo::FilterStateSharedPtr filter_state = lb_context_.requestStreamInfo()->filterState();

    filter_state->setData("envoy.upstream.dynamic_host",
                          std::make_shared<Router::StringAccessorImpl>(host),
                          StreamInfo::FilterState::LifeSpan::Connection,
                          StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);

    return &lb_context_;
  }

  void setOutlierFailed(const std::string& host) {
    for (auto& h : cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()) {
      if (h->hostname() == host) {
        h->healthFlagSet(Upstream::Host::HealthFlag::FAILED_OUTLIER_CHECK);
        break;
      }
    }
  }

  void clearOutlierFailed(const std::string& host) {
    for (auto& h : cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()) {
      if (h->hostname() == host) {
        h->healthFlagClear(Upstream::Host::HealthFlag::FAILED_OUTLIER_CHECK);
        break;
      }
    }
  }

  MOCK_METHOD(void, onMemberUpdateCb,
              (const Upstream::HostVector& hosts_added, const Upstream::HostVector& hosts_removed));

  TestScopedRuntime scoped_runtime_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  NiceMock<testing::MockFunction<void()>> host_update_flush_destroyed_;
  Event::MockSchedulableCallback* host_update_flush_{};
  Stats::TestUtil::TestStore& stats_store_ = server_context_.store_;
  Api::ApiPtr api_{Api::createApiForTest(stats_store_)};
  Ssl::MockContextManager ssl_context_manager_;

  std::shared_ptr<Extensions::Common::DynamicForwardProxy::MockDnsCacheManager> dns_cache_manager_{
      new Extensions::Common::DynamicForwardProxy::MockDnsCacheManager()};
  std::shared_ptr<Cluster> cluster_;
  Upstream::ThreadAwareLoadBalancerPtr thread_aware_lb_;
  Upstream::LoadBalancerFactorySharedPtr lb_factory_;
  Upstream::LoadBalancerPtr lb_;
  NiceMock<Upstream::MockLoadBalancerContext> lb_context_;
  Http::TestRequestHeaderMapImpl downstream_headers_;
  Extensions::Common::DynamicForwardProxy::DnsCache::UpdateCallbacks* update_callbacks_{};
  absl::flat_hash_map<std::string,
                      std::shared_ptr<Extensions::Common::DynamicForwardProxy::MockDnsHostInfo>>
      host_map_;
  Envoy::Common::CallbackHandlePtr member_update_cb_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
  NiceMock<Network::MockConnection> connection_;

  // Just use this as parameters of create() method but thread aware load balancer will not use it.
  NiceMock<Upstream::MockPrioritySet> worker_priority_set_;
  Upstream::LoadBalancerParams lb_params_{worker_priority_set_, {}};

  const std::string sub_cluster_yaml_config_ = R"EOF(
name: name
connect_timeout: 0.25s
cluster_type:
  name: dynamic_forward_proxy
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_forward_proxy.v3.ClusterConfig
    sub_clusters_config:
      max_sub_clusters: 1024
)EOF";

  const std::string default_yaml_config_ = R"EOF(
name: name
connect_timeout: 0.25s
cluster_type:
  name: dynamic_forward_proxy
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_forward_proxy.v3.ClusterConfig
    dns_cache_config:
      name: foo
      dns_lookup_family: AUTO
)EOF";

  const std::string coalesce_connection_config_ = R"EOF(
name: name
connect_timeout: 0.25s
cluster_type:
  name: dynamic_forward_proxy
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_forward_proxy.v3.ClusterConfig
    allow_coalesced_connections: true
    dns_cache_config:
      name: foo
      dns_lookup_family: AUTO
)EOF";
};

// createSubClusterConfig twice.
TEST_F(ClusterTest, CreateSubClusterConfig) {
  initialize(sub_cluster_yaml_config_, false);

  const std::string cluster_name = "fake_cluster_name";
  const std::string host = "localhost";
  const int port = 80;
  std::pair<bool, std::optional<envoy::config::cluster::v3::Cluster>> sub_cluster_pair =
      cluster_->createSubClusterConfig(cluster_name, host, port);
  EXPECT_EQ(true, sub_cluster_pair.first);
  EXPECT_EQ(true, sub_cluster_pair.second.has_value());

  // create again, already exists
  sub_cluster_pair = cluster_->createSubClusterConfig(cluster_name, host, port);
  EXPECT_EQ(true, sub_cluster_pair.first);
  EXPECT_EQ(false, sub_cluster_pair.second.has_value());
}

// Sub cluster does not exist and load balancer should return nullptr.
TEST_F(ClusterTest, SubClusterNotExist) {
  initialize(sub_cluster_yaml_config_, false);

  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster("DFPCluster:localhost:80"))
      .WillOnce(Return(nullptr));

  EXPECT_EQ(nullptr, lb_->chooseHost(setHostAndReturnContext("localhost")).host);
}

// Load balancer will return null host if the cluster is destroyed in the main thread.
TEST_F(ClusterTest, ClusterDestroyedInMainThread) {
  initialize(default_yaml_config_, false);
  makeTestHost("host1:0", "1.2.3.4");
  InSequence s;

  // LB will immediately resolve host1.
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ("1.2.3.4:0",
            cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->address()->asString());
  EXPECT_CALL(*host_map_["host1:0"], touch());
  EXPECT_EQ("1.2.3.4:0",
            lb_->chooseHost(setHostAndReturnContext("host1:0")).host->address()->asString());

  // Destroy the cluster, LB will return nullptr without accessing the cluster.
  cluster_.reset();
  EXPECT_EQ(nullptr, lb_->chooseHost(setHostAndReturnContext("host1:0")).host);
}

// dns_cluster_config in sub_clusters_config causes sub clusters to use the DnsCluster extension.
TEST_F(ClusterTest, CreateSubClusterConfigWithDnsClusterConfig) {
  const std::string yaml_config = R"EOF(
name: name
connect_timeout: 0.25s
cluster_type:
  name: dynamic_forward_proxy
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_forward_proxy.v3.ClusterConfig
    sub_clusters_config:
      max_sub_clusters: 1024
      dns_cluster_config:
        dns_lookup_family: V4_ONLY
        dns_refresh_rate: 30s
        all_addresses_in_single_endpoint: true
        dns_failure_refresh_rate:
          base_interval: 5s
          max_interval: 10s
)EOF";
  initialize(yaml_config, false);

  const std::string cluster_name = "test_cluster";
  auto [ok, sub_config] = cluster_->createSubClusterConfig(cluster_name, "example.com", 443);

  EXPECT_TRUE(ok);
  ASSERT_TRUE(sub_config.has_value());
  // Sub cluster should use the DnsCluster extension, not legacy STRICT_DNS.
  EXPECT_EQ(envoy::config::cluster::v3::Cluster::kClusterType,
            sub_config->cluster_discovery_type_case());
  EXPECT_EQ("envoy.cluster.dns", sub_config->cluster_type().name());

  // DNS settings from the provided config are propagated unchanged, including
  // all_addresses_in_single_endpoint.
  envoy::extensions::clusters::dns::v3::DnsCluster dns_config;
  ASSERT_TRUE(sub_config->cluster_type().typed_config().UnpackTo(&dns_config));
  EXPECT_EQ(envoy::extensions::clusters::common::dns::v3::V4_ONLY, dns_config.dns_lookup_family());
  EXPECT_EQ(30, dns_config.dns_refresh_rate().seconds());
  EXPECT_TRUE(dns_config.all_addresses_in_single_endpoint());
}

// Without dns_cluster_config, sub clusters use legacy STRICT_DNS and inherit parent DNS settings.
TEST_F(ClusterTest, CreateSubClusterConfigWithoutDnsClusterConfig) {
  const std::string yaml_config = R"EOF(
name: name
connect_timeout: 0.25s
dns_lookup_family: V6_ONLY
dns_refresh_rate: 45s
cluster_type:
  name: dynamic_forward_proxy
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_forward_proxy.v3.ClusterConfig
    sub_clusters_config:
      max_sub_clusters: 1024
)EOF";
  initialize(yaml_config, false);

  const std::string cluster_name = "inherit_cluster";
  auto [ok, sub_config] = cluster_->createSubClusterConfig(cluster_name, "example.com", 80);

  EXPECT_TRUE(ok);
  ASSERT_TRUE(sub_config.has_value());
  // No dns_cluster_config: legacy STRICT_DNS type, DNS settings inherited from parent.
  EXPECT_EQ(envoy::config::cluster::v3::Cluster::kType, sub_config->cluster_discovery_type_case());
  EXPECT_EQ(envoy::config::cluster::v3::Cluster::STRICT_DNS, sub_config->type());
  EXPECT_EQ(envoy::config::cluster::v3::Cluster::V6_ONLY, sub_config->dns_lookup_family());
  EXPECT_EQ(45, sub_config->dns_refresh_rate().seconds());
}

// Basic flow of the cluster including adding hosts and removing them.
TEST_F(ClusterTest, BasicFlow) {
  initialize(default_yaml_config_, false);
  makeTestHost("host1:0", "1.2.3.4");
  InSequence s;

  EXPECT_EQ(nullptr, lb_->chooseHost(setHostAndReturnContext("")).host);

  // Verify no host LB cases.
  EXPECT_EQ(nullptr, lb_->chooseHost(setHostAndReturnContext("foo")).host);
  EXPECT_EQ(nullptr, lb_->peekAnotherHost(setHostAndReturnContext("foo")));

  // LB will immediately resolve host1.
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ("1.2.3.4:0",
            cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->address()->asString());
  EXPECT_CALL(*host_map_["host1:0"], touch());
  EXPECT_EQ("1.2.3.4:0",
            lb_->chooseHost(setHostAndReturnContext("host1:0")).host->address()->asString());

  // After changing the address, LB will immediately resolve the new address with a refresh.
  updateTestHostAddress("host1:0", "2.3.4.5");
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ("2.3.4.5:0",
            cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->address()->asString());
  EXPECT_CALL(*host_map_["host1:0"], touch());
  EXPECT_EQ("2.3.4.5:0",
            lb_->chooseHost(setHostAndReturnContext("host1:0")).host->address()->asString());

  // Remove the host, LB will immediately fail to find the host in the map.
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(0), SizeIs(1)));
  update_callbacks_->onDnsHostRemove("host1:0");
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(nullptr, lb_->chooseHost(setHostAndReturnContext("host1:0")).host);
}

// An address change updates the host in place, so its cross priority host map entry moves with it,
// and once the host is removed a new host at its first address takes that entry.
TEST_F(ClusterTest, InPlaceAddressChangeMovesCrossPriorityHostMapEntry) {
  initialize(default_yaml_config_, false);
  makeTestHost("host1:0", "1.2.3.4");
  EXPECT_CALL(*this, onMemberUpdateCb(_, _)).Times(AnyNumber());
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  ASSERT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  const Upstream::HostSharedPtr first =
      cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];

  updateTestHostAddress("host1:0", "2.3.4.5");
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  ASSERT_EQ(first, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
  EXPECT_EQ(nullptr, cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0"));
  EXPECT_EQ(first, cluster_->prioritySet().crossPriorityHostMap()->findHost("2.3.4.5:0"));

  update_callbacks_->onDnsHostRemove("host1:0");
  EXPECT_TRUE(cluster_->prioritySet().crossPriorityHostMap()->empty());

  makeTestHost("host2:0", "1.2.3.4");
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  ASSERT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0],
            cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0"));
}

// A host without an entry, because another hostname resolved to its address first, takes the entry
// of the free address it changes to in place.
TEST_F(ClusterTest, InPlaceAddressChangeOfHostWithoutEntryTakesFreeAddress) {
  initialize(default_yaml_config_, false);
  makeTestHost("host1:0", "1.2.3.4");
  makeTestHost("host2:0", "1.2.3.4");
  EXPECT_CALL(*this, onMemberUpdateCb(_, _)).Times(AnyNumber());
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  const Upstream::HostVector& hosts = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(2UL, hosts.size());
  const Upstream::HostSharedPtr host1 = hosts[0]->hostname() == "host1:0" ? hosts[0] : hosts[1];
  const Upstream::HostSharedPtr host2 = hosts[0]->hostname() == "host2:0" ? hosts[0] : hosts[1];
  ASSERT_EQ(host1, cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0"));

  updateTestHostAddress("host2:0", "2.3.4.5");
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  EXPECT_EQ(host1, cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0"));
  EXPECT_EQ(host2, cluster_->prioritySet().crossPriorityHostMap()->findHost("2.3.4.5:0"));
}

// A proxied host has no address, and another DNS result for it updates it in place.
TEST_F(ClusterTest, InPlaceUpdateOfHostWithoutAddress) {
  initialize(default_yaml_config_, false);
  makeTestHost("host1:80", "1.2.3.4");
  auto host_info = host_map_["host1:80"];
  host_info->address_.reset();
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:80", host_info));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:80", host_info));
  ASSERT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  const Upstream::HostSharedPtr host = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];
  EXPECT_EQ(nullptr, host->address());

  // A later resolution gives the host an address, which it takes in the map.
  updateTestHostAddress("host1:80", "1.2.3.4");
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:80", host_info));
  EXPECT_EQ(1, cluster_->prioritySet().crossPriorityHostMap()->size());
  EXPECT_EQ(host, cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0"));
}

// A queued removal of a proxied host without an address stays queued when another host's address
// changes in place.
TEST_F(ClusterTest, CoalescedInPlaceAddressChangeKeepsRemovalOfHostWithoutAddressQueued) {
  initialize(default_yaml_config_, false, true);
  makeTestHost("host1:80", "1.2.3.4");
  makeTestHost("host2:0", "2.3.4.5");
  host_map_["host1:80"]->address_.reset();
  EXPECT_CALL(*host_update_flush_, scheduleCallbackCurrentIteration()).Times(AnyNumber());
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(2), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:80", host_map_["host1:80"]));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  host_update_flush_->invokeCallback();
  testing::Mock::VerifyAndClearExpectations(this);
  const Upstream::HostSharedPtr host2 =
      cluster_->prioritySet().crossPriorityHostMap()->findHost("2.3.4.5:0");
  ASSERT_NE(nullptr, host2);

  EXPECT_CALL(*this, onMemberUpdateCb(_, _)).Times(0);
  update_callbacks_->onDnsHostRemove("host1:80");
  updateTestHostAddress("host2:0", "3.4.5.6");
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  testing::Mock::VerifyAndClearExpectations(this);
  EXPECT_TRUE(host_update_flush_->enabled_);
  EXPECT_EQ(host2, cluster_->prioritySet().crossPriorityHostMap()->findHost("3.4.5.6:0"));

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(0), SizeIs(1)));
  host_update_flush_->invokeCallback();
  ASSERT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(host2, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
}

// With coalescing, several DNS results in one loop pass publish one host-set update.
TEST_F(ClusterTest, CoalescedAddsPublishOnce) {
  initialize(default_yaml_config_, false, true);
  makeTestHost("host1:0", "1.2.3.4");
  makeTestHost("host2:0", "1.2.3.5");
  makeTestHost("host3:0", "1.2.3.6");

  // The publish runs at the end of the current loop pass, before the loop polls for new events.
  EXPECT_CALL(*host_update_flush_, scheduleCallbackCurrentIteration());
  EXPECT_CALL(*host_update_flush_, scheduleCallbackNextIteration()).Times(0);
  EXPECT_CALL(*this, onMemberUpdateCb(_, _)).Times(0);
  for (const std::string host : {"host1:0", "host2:0", "host3:0"}) {
    EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate(host, host_map_[host]).ok());
  }
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  // Requests already see the new hosts before the publish.
  EXPECT_CALL(*host_map_["host1:0"], touch());
  EXPECT_EQ("1.2.3.4:0",
            lb_->chooseHost(setHostAndReturnContext("host1:0")).host->address()->asString());

  testing::Mock::VerifyAndClearExpectations(this);
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(3), SizeIs(0)));
  host_update_flush_->invokeCallback();
  EXPECT_EQ(3UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

// A host whose address changes in place before its add is published gets no cross priority host
// map entry until the publish, which adds it at its current address.
TEST_F(ClusterTest, CoalescedInPlaceAddressChangeBeforePublish) {
  initialize(default_yaml_config_, false, true);
  makeTestHost("host1:0", "1.2.3.4");
  EXPECT_CALL(*host_update_flush_, scheduleCallbackCurrentIteration()).Times(AnyNumber());
  EXPECT_CALL(*this, onMemberUpdateCb(_, _)).Times(0);
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]).ok());
  updateTestHostAddress("host1:0", "2.3.4.5");
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]).ok());
  EXPECT_TRUE(cluster_->prioritySet().crossPriorityHostMap()->empty());
  testing::Mock::VerifyAndClearExpectations(this);

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  host_update_flush_->invokeCallback();
  ASSERT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(nullptr, cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0"));
  EXPECT_EQ(cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0],
            cluster_->prioritySet().crossPriorityHostMap()->findHost("2.3.4.5:0"));
}

// A host whose address changes in place to the address of a host whose removal is still queued
// takes that address, since the queued removal is published first.
TEST_F(ClusterTest, CoalescedInPlaceAddressChangeOntoAddressOfQueuedRemoval) {
  initialize(default_yaml_config_, false, true);
  makeTestHost("host1:0", "1.2.3.4");
  makeTestHost("host2:0", "2.3.4.5");
  EXPECT_CALL(*host_update_flush_, scheduleCallbackCurrentIteration()).Times(AnyNumber());
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(2), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  host_update_flush_->invokeCallback();
  testing::Mock::VerifyAndClearExpectations(this);
  const Upstream::HostSharedPtr host2 =
      cluster_->prioritySet().crossPriorityHostMap()->findHost("2.3.4.5:0");
  ASSERT_NE(nullptr, host2);

  // The publish carries the host away from its old address, so workers do not find it there.
  Upstream::HostLookupMapConstSharedPtr published;
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(0), SizeIs(1)))
      .WillOnce([&](const auto&, const auto&) {
        published = cluster_->prioritySet().crossPriorityHostMap();
      });
  update_callbacks_->onDnsHostRemove("host1:0");
  updateTestHostAddress("host2:0", "1.2.3.4");
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  testing::Mock::VerifyAndClearExpectations(this);
  EXPECT_FALSE(host_update_flush_->enabled_);
  ASSERT_NE(nullptr, published);
  EXPECT_TRUE(published->empty());
  ASSERT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(1, cluster_->prioritySet().crossPriorityHostMap()->size());
  EXPECT_EQ(host2, cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0"));
}

// A host whose address changes in place onto the address of a queued removal does not take it when
// a queued add at that address takes it first.
TEST_F(ClusterTest, CoalescedInPlaceAddressChangeOntoAddressOfQueuedRemovalAndAdd) {
  initialize(default_yaml_config_, false, true);
  makeTestHost("host1:0", "1.2.3.4");
  makeTestHost("host2:0", "2.3.4.5");
  makeTestHost("host3:0", "1.2.3.4");
  EXPECT_CALL(*host_update_flush_, scheduleCallbackCurrentIteration()).Times(AnyNumber());
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(2), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  host_update_flush_->invokeCallback();
  testing::Mock::VerifyAndClearExpectations(this);
  const Upstream::HostSharedPtr host2 =
      cluster_->prioritySet().crossPriorityHostMap()->findHost("2.3.4.5:0");
  ASSERT_NE(nullptr, host2);

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(1)));
  update_callbacks_->onDnsHostRemove("host1:0");
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host3:0", host_map_["host3:0"]));
  updateTestHostAddress("host2:0", "1.2.3.4");
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  testing::Mock::VerifyAndClearExpectations(this);
  EXPECT_FALSE(host_update_flush_->enabled_);
  ASSERT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  const Upstream::HostSharedPtr holder =
      cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0");
  ASSERT_NE(nullptr, holder);
  EXPECT_EQ("host3:0", holder->hostname());
  EXPECT_EQ(nullptr, cluster_->prioritySet().crossPriorityHostMap()->findHost("2.3.4.5:0"));
  EXPECT_EQ(1, cluster_->prioritySet().crossPriorityHostMap()->size());
}

// A queued removal of a host at another address stays queued when a host's address changes in
// place, so the pass still publishes once.
TEST_F(ClusterTest, CoalescedInPlaceAddressChangeKeepsUnrelatedRemovalQueued) {
  initialize(default_yaml_config_, false, true);
  makeTestHost("host1:0", "1.2.3.4");
  makeTestHost("host2:0", "2.3.4.5");
  EXPECT_CALL(*host_update_flush_, scheduleCallbackCurrentIteration()).Times(AnyNumber());
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(2), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  host_update_flush_->invokeCallback();
  testing::Mock::VerifyAndClearExpectations(this);
  const Upstream::HostSharedPtr host2 =
      cluster_->prioritySet().crossPriorityHostMap()->findHost("2.3.4.5:0");
  ASSERT_NE(nullptr, host2);

  EXPECT_CALL(*this, onMemberUpdateCb(_, _)).Times(0);
  update_callbacks_->onDnsHostRemove("host1:0");
  updateTestHostAddress("host2:0", "3.4.5.6");
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  EXPECT_EQ(host2, cluster_->prioritySet().crossPriorityHostMap()->findHost("3.4.5.6:0"));
  testing::Mock::VerifyAndClearExpectations(this);

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(0), SizeIs(1)));
  host_update_flush_->invokeCallback();
  ASSERT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(nullptr, cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0"));
  EXPECT_EQ(host2, cluster_->prioritySet().crossPriorityHostMap()->findHost("3.4.5.6:0"));
}

// A queued removal of a host at the new address that does not hold the address stays queued, since
// publishing it frees nothing. Each move reads the holder without publishing a snapshot, so moves
// onto that address do not make each next change copy the map.
TEST_F(ClusterTest, CoalescedInPlaceAddressChangeKeepsRemovalOfNonHolderQueued) {
  initialize(default_yaml_config_, false, true);
  makeTestHost("host1:0", "1.2.3.4");
  makeTestHost("host2:0", "2.3.4.5");
  makeTestHost("host3:0", "1.2.3.4");
  makeTestHost("host4:0", "3.4.5.6");
  EXPECT_CALL(*host_update_flush_, scheduleCallbackCurrentIteration()).Times(AnyNumber());
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  host_update_flush_->invokeCallback();
  testing::Mock::VerifyAndClearExpectations(this);
  const Upstream::HostSharedPtr host1 =
      cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0");
  ASSERT_NE(nullptr, host1);
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(3), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host3:0", host_map_["host3:0"]));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host4:0", host_map_["host4:0"]));
  host_update_flush_->invokeCallback();
  testing::Mock::VerifyAndClearExpectations(this);
  const Upstream::HostLookupMapConstSharedPtr published =
      cluster_->prioritySet().crossPriorityHostMap();
  ASSERT_EQ(host1, published->findHost("1.2.3.4:0"));
  const long published_refs = published.use_count();

  EXPECT_CALL(*this, onMemberUpdateCb(_, _)).Times(0);
  update_callbacks_->onDnsHostRemove("host3:0");
  for (const std::string host : {"host2:0", "host4:0"}) {
    updateTestHostAddress(host, "1.2.3.4");
    EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate(host, host_map_[host]));
    // The priority set still holds the snapshot published before the moves.
    EXPECT_EQ(published_refs, published.use_count());
  }
  testing::Mock::VerifyAndClearExpectations(this);
  EXPECT_TRUE(host_update_flush_->enabled_);
  EXPECT_EQ(1, cluster_->prioritySet().crossPriorityHostMap()->size());
  EXPECT_EQ(host1, cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0"));

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(0), SizeIs(1)));
  host_update_flush_->invokeCallback();
  EXPECT_EQ(3UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(1, cluster_->prioritySet().crossPriorityHostMap()->size());
  EXPECT_EQ(host1, cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0"));
}

// A DNS result that keeps a host's address leaves a queued removal of the host holding that address
// queued, since the host cannot take an address it already sits at.
TEST_F(ClusterTest, CoalescedUpdateWithUnchangedAddressKeepsRemovalQueued) {
  initialize(default_yaml_config_, false, true);
  makeTestHost("host1:0", "1.2.3.4");
  makeTestHost("host2:0", "1.2.3.4");
  EXPECT_CALL(*host_update_flush_, scheduleCallbackCurrentIteration()).Times(AnyNumber());
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  host_update_flush_->invokeCallback();
  testing::Mock::VerifyAndClearExpectations(this);
  const Upstream::HostSharedPtr host1 =
      cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0");
  ASSERT_NE(nullptr, host1);
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  host_update_flush_->invokeCallback();
  testing::Mock::VerifyAndClearExpectations(this);

  EXPECT_CALL(*this, onMemberUpdateCb(_, _)).Times(0);
  update_callbacks_->onDnsHostRemove("host1:0");
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  testing::Mock::VerifyAndClearExpectations(this);
  EXPECT_TRUE(host_update_flush_->enabled_);
  EXPECT_EQ(host1, cluster_->prioritySet().crossPriorityHostMap()->findHost("1.2.3.4:0"));

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(0), SizeIs(1)));
  host_update_flush_->invokeCallback();
}

// A host added and removed in the same pass is published only as removed, so workers drain any
// connection pools they opened to it through the host map.
TEST_F(ClusterTest, CoalescedAddThenRemove) {
  initialize(default_yaml_config_, false, true);
  makeTestHost("host1:0", "1.2.3.4");

  EXPECT_CALL(*this, onMemberUpdateCb(_, _)).Times(0);
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]).ok());
  update_callbacks_->onDnsHostRemove("host1:0");
  testing::Mock::VerifyAndClearExpectations(this);

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(0), SizeIs(1)));
  host_update_flush_->invokeCallback();
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(nullptr, lb_->chooseHost(setHostAndReturnContext("host1:0")).host);
}

// An address change that replaces a published host publishes the old host as removed and the new
// host as added in one update.
TEST_F(ClusterTest, CoalescedReplace) {
  initialize(R"EOF(
name: name
connect_timeout: 0.25s
cluster_type:
  name: dynamic_forward_proxy
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_forward_proxy.v3.ClusterConfig
    skip_draining_on_resolution: false
    dns_cache_config:
      name: foo
      dns_lookup_family: AUTO
)EOF",
             false, true);
  makeTestHost("host1:0", "1.2.3.4");

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]).ok());
  host_update_flush_->invokeCallback();
  const auto old_host = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];

  updateTestHostAddress("host1:0", "2.3.4.5");
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]).ok());
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), testing::ElementsAre(old_host)));
  host_update_flush_->invokeCallback();
  // Release the matcher's reference to the old host before the stats store is torn down.
  testing::Mock::VerifyAndClearExpectations(this);
  ASSERT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ("2.3.4.5:0",
            cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->address()->asString());
}

// Turning the guard off at runtime stops coalescing once the pending publish has run.
TEST_F(ClusterTest, CoalescedGuardTurnedOff) {
  initialize(default_yaml_config_, false, true);
  makeTestHost("host1:0", "1.2.3.4");
  makeTestHost("host2:0", "1.2.3.5");
  makeTestHost("host3:0", "1.2.3.6");

  EXPECT_CALL(*this, onMemberUpdateCb(_, _)).Times(0);
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]).ok());
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.dfp_cluster_coalesce_host_updates", "false"}});
  // A publish is still pending, so this result joins it.
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]).ok());
  testing::Mock::VerifyAndClearExpectations(this);

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(2), SizeIs(0)));
  host_update_flush_->invokeCallback();
  testing::Mock::VerifyAndClearExpectations(this);

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host3:0", host_map_["host3:0"]).ok());
  EXPECT_EQ(3UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

// With an outlier detector the member update is published immediately, so the detector monitors
// the host before any request can use it.
TEST_F(ClusterTest, NoCoalescingWithOutlierDetector) {
  initialize(default_yaml_config_, false);
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.dfp_cluster_coalesce_host_updates", "true"}});
  cluster_->setOutlierDetector(std::make_shared<NiceMock<Upstream::Outlier::MockDetector>>());
  makeTestHost("host1:0", "1.2.3.4");

  EXPECT_CALL(server_context_.dispatcher_, createSchedulableCallback_(_)).Times(0);
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]).ok());
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(0), SizeIs(1)));
  update_callbacks_->onDnsHostRemove("host1:0");
}

// With a health checker the member update is published immediately.
TEST_F(ClusterTest, NoCoalescingWithHealthChecker) {
  initialize(default_yaml_config_, false);
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.dfp_cluster_coalesce_host_updates", "true"}});
  cluster_->setHealthChecker(std::make_shared<NiceMock<Upstream::MockHealthChecker>>());
  makeTestHost("host1:0", "1.2.3.4");

  EXPECT_CALL(server_context_.dispatcher_, createSchedulableCallback_(_)).Times(0);
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]).ok());
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

// A published host removed and re-added in the same pass ends up present.
TEST_F(ClusterTest, CoalescedRemoveThenAdd) {
  initialize(default_yaml_config_, false, true);
  makeTestHost("host1:0", "1.2.3.4");

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]).ok());
  host_update_flush_->invokeCallback();
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());

  update_callbacks_->onDnsHostRemove("host1:0");
  updateTestHostAddress("host1:0", "2.3.4.5");
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]).ok());
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(1)));
  host_update_flush_->invokeCallback();
  ASSERT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ("2.3.4.5:0",
            cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->address()->asString());
}

// Destroying the cluster with a pending publish destroys the flush without publishing.
TEST_F(ClusterTest, CoalescedDestroyWithPendingUpdate) {
  initialize(default_yaml_config_, false, true);
  makeTestHost("host1:0", "1.2.3.4");

  EXPECT_CALL(*this, onMemberUpdateCb(_, _)).Times(0);
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]).ok());
  lb_.reset();
  thread_aware_lb_.reset();
  lb_factory_.reset();
  EXPECT_CALL(host_update_flush_destroyed_, Call());
  cluster_.reset();
  testing::Mock::VerifyAndClearExpectations(&host_update_flush_destroyed_);
}

// A publish carries only the hosts added since the previous publish.
TEST_F(ClusterTest, CoalescedPublishCarriesOnlyNewHosts) {
  initialize(default_yaml_config_, false, true);
  makeTestHost("host1:0", "1.2.3.4");
  makeTestHost("host2:0", "1.2.3.5");

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]).ok());
  host_update_flush_->invokeCallback();
  testing::Mock::VerifyAndClearExpectations(this);

  EXPECT_CALL(*this, onMemberUpdateCb(_, SizeIs(0)))
      .WillOnce([](const Upstream::HostVector& hosts_added, const Upstream::HostVector&) {
        ASSERT_EQ(1UL, hosts_added.size());
        EXPECT_EQ("1.2.3.5:0", hosts_added[0]->address()->asString());
      });
  EXPECT_TRUE(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]).ok());
  host_update_flush_->invokeCallback();
  testing::Mock::VerifyAndClearExpectations(this);
  EXPECT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

// Outlier detection
TEST_F(ClusterTest, OutlierDetection) {
  initialize(default_yaml_config_, false);
  makeTestHost("host1:0", "1.2.3.4");
  makeTestHost("host2:0", "5.6.7.8");
  InSequence s;

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  EXPECT_CALL(*host_map_["host1:0"], touch());
  EXPECT_EQ("1.2.3.4:0",
            lb_->chooseHost(setHostAndReturnContext("host1:0")).host->address()->asString());

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host2:0", host_map_["host2:0"]));
  EXPECT_CALL(*host_map_["host2:0"], touch());
  EXPECT_EQ("5.6.7.8:0",
            lb_->chooseHost(setHostAndReturnContext("host2:0")).host->address()->asString());

  // Fail outlier check for host1
  setOutlierFailed("host1:0");
  EXPECT_EQ(nullptr, lb_->chooseHost(setHostAndReturnContext("host1:0")).host);
  // "host2:0" should not be affected
  EXPECT_CALL(*host_map_["host2:0"], touch());
  EXPECT_EQ("5.6.7.8:0",
            lb_->chooseHost(setHostAndReturnContext("host2:0")).host->address()->asString());

  // Clear outlier check failure for host1, it should be available again
  clearOutlierFailed("host1:0");
  EXPECT_CALL(*host_map_["host1:0"], touch());
  EXPECT_EQ("1.2.3.4:0",
            lb_->chooseHost(setHostAndReturnContext("host1:0")).host->address()->asString());
}

// Various invalid LB context permutations in case the cluster is used outside of HTTP.
TEST_F(ClusterTest, InvalidLbContext) {
  initialize(default_yaml_config_, false);
  ON_CALL(lb_context_, downstreamHeaders()).WillByDefault(Return(nullptr));
  EXPECT_EQ(nullptr, lb_->chooseHost(&lb_context_).host);
  EXPECT_EQ(nullptr, lb_->chooseHost(nullptr).host);
}

TEST_F(ClusterTest, LoadBalancer_ResolutionCompletesBetweenHostAndCacheLookups) {
  initialize(default_yaml_config_, false);
  makeTestHost("host1:80", "1.2.3.4");
  auto host_info = host_map_["host1:80"];
  EXPECT_CALL(*host_info, details()).WillOnce(Return("Unknown_error"));
  NiceMock<Upstream::MockBasicResourceLimit> resource_limit;
  EXPECT_CALL(*dns_cache_manager_->dns_cache_, canCreateDnsRequest_())
      .WillOnce(Return(new Upstream::ResourceAutoIncDec(resource_limit)));
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_CALL(*dns_cache_manager_->dns_cache_, loadDnsCacheEntry_("host1", 80, _, _))
      .WillOnce([&](auto, auto, auto, auto&) {
        // The initial cluster lookup has missed; publish the host before returning the cache hit.
        EXPECT_OK(cluster_->onDnsHostAddOrUpdate("host1:80", host_info));
        return Common::DynamicForwardProxy::MockDnsCache::MockLoadDnsCacheEntryResult{
            Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::InCache, nullptr,
            host_info};
      });
  EXPECT_CALL(*host_info, touch());

  auto result = lb_->chooseHost(setHostAndReturnContext("host1"));
  ASSERT_NE(nullptr, result.host);
  EXPECT_EQ(*host_info->address_, *result.host->address());
  EXPECT_EQ(nullptr, result.cancelable);
}

TEST_F(ClusterTest, LoadBalancer_CachedDnsFailurePreservesDetails) {
  initialize(default_yaml_config_, false);
  auto host_info = std::make_shared<StrictMock<Common::DynamicForwardProxy::MockDnsHostInfo>>();
  const std::string details = "dns_resolution_failure{test_failure}";
  EXPECT_CALL(*host_info, details()).WillOnce(Return(details));
  EXPECT_CALL(*this, onMemberUpdateCb(_, _)).Times(0);
  NiceMock<Upstream::MockBasicResourceLimit> resource_limit;
  EXPECT_CALL(*dns_cache_manager_->dns_cache_, canCreateDnsRequest_())
      .WillOnce(Return(new Upstream::ResourceAutoIncDec(resource_limit)));
  EXPECT_CALL(*dns_cache_manager_->dns_cache_, loadDnsCacheEntry_("host1", 80, _, _))
      .WillOnce(Return(Common::DynamicForwardProxy::MockDnsCache::MockLoadDnsCacheEntryResult{
          Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::InCache, nullptr,
          host_info}));

  auto result = lb_->chooseHost(setHostAndReturnContext("host1"));
  EXPECT_EQ(nullptr, result.host);
  EXPECT_EQ(details, result.details);
  EXPECT_EQ(nullptr, result.cancelable);
}

TEST_F(ClusterTest, LoadBalancer_ProxiedHostWithNullAddressIsSelected) {
  initialize(default_yaml_config_, false);
  makeTestHost("host1:80", "1.2.3.4");
  auto host_info = host_map_["host1:80"];
  host_info->address_.reset();
  EXPECT_CALL(*host_info, details()).WillRepeatedly(Return("proxy_resolve"));
  NiceMock<Upstream::MockBasicResourceLimit> resource_limit;
  Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryCallbacks* callbacks = nullptr;
  EXPECT_CALL(*dns_cache_manager_->dns_cache_, canCreateDnsRequest_())
      .WillOnce(Return(new Upstream::ResourceAutoIncDec(resource_limit)))
      .WillOnce(Return(new Upstream::ResourceAutoIncDec(resource_limit)));
  EXPECT_CALL(*dns_cache_manager_->dns_cache_, loadDnsCacheEntry_("host1", 80, _, _))
      .WillOnce([&](auto, auto, auto, auto& cb) {
        callbacks = &cb;
        return Common::DynamicForwardProxy::MockDnsCache::MockLoadDnsCacheEntryResult{
            Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::Loading,
            new NiceMock<Common::DynamicForwardProxy::MockLoadDnsCacheEntryHandle>(), std::nullopt};
      })
      .WillOnce([&](auto, auto, auto, auto&) {
        // Publish after the initial host-map miss so the synchronous path must consult the cache.
        EXPECT_OK(cluster_->onDnsHostAddOrUpdate("host1:80", host_info));
        return Common::DynamicForwardProxy::MockDnsCache::MockLoadDnsCacheEntryResult{
            Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::InCache, nullptr,
            host_info};
      });
  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_CALL(*host_info, touch()).Times(2);

  auto async_result = lb_->chooseHost(setHostAndReturnContext("host1"));
  EXPECT_EQ(nullptr, async_result.host);
  ASSERT_NE(nullptr, async_result.cancelable);
  ASSERT_NE(nullptr, callbacks);
  auto sync_result = lb_->chooseHost(setHostAndReturnContext("host1"));
  ASSERT_NE(nullptr, sync_result.host);
  EXPECT_EQ("host1:80", sync_result.host->hostname());
  EXPECT_EQ(nullptr, sync_result.host->address());
  EXPECT_EQ("proxy_resolve", sync_result.details);
  EXPECT_EQ(nullptr, sync_result.cancelable);
  EXPECT_CALL(lb_context_, onAsyncHostSelection(_, _))
      .WillOnce([&](Upstream::HostConstSharedPtr&& host, std::string&& details) {
        ASSERT_NE(nullptr, host);
        EXPECT_EQ("host1:80", host->hostname());
        EXPECT_EQ(sync_result.host, host);
        EXPECT_EQ(host_info->details(), details);
      });
  callbacks->onLoadDnsCacheComplete(host_info);
}

TEST_F(ClusterTest, LoadBalancer_SyncAndAsyncResolvedEntryResultsMatch) {
  initialize(default_yaml_config_, false);
  NiceMock<Upstream::MockBasicResourceLimit> resource_limit;
  for (const auto& scenario :
       {"success", "missing_host", "dns_failure", "null_info", "absent_info"}) {
    SCOPED_TRACE(scenario);
    const std::string hostname = absl::StrCat(scenario, ":80");
    const bool success = std::string(scenario) == "success";
    const bool has_info =
        std::string(scenario) != "null_info" && std::string(scenario) != "absent_info";
    Common::DynamicForwardProxy::DnsHostInfoSharedPtr info;
    if (has_info) {
      makeTestHost(hostname, "1.2.3.4");
      auto mock_info = host_map_[hostname];
      if (std::string(scenario) == "dns_failure") {
        mock_info->address_.reset();
      }
      EXPECT_CALL(*mock_info, details())
          .WillRepeatedly(Return(std::string(scenario) == "dns_failure"
                                     ? "dns_resolution_failure{test_failure}"
                                     : "Unknown_error"));
      info = mock_info;
    }
    Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryCallbacks* callbacks = nullptr;
    EXPECT_CALL(*dns_cache_manager_->dns_cache_, canCreateDnsRequest_())
        .WillOnce(Return(new Upstream::ResourceAutoIncDec(resource_limit)))
        .WillOnce(Return(new Upstream::ResourceAutoIncDec(resource_limit)));
    EXPECT_CALL(*dns_cache_manager_->dns_cache_, loadDnsCacheEntry_(scenario, 80, _, _))
        .WillOnce([&](auto, auto, auto, auto& cb) {
          callbacks = &cb;
          return Common::DynamicForwardProxy::MockDnsCache::MockLoadDnsCacheEntryResult{
              Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::Loading,
              new NiceMock<Common::DynamicForwardProxy::MockLoadDnsCacheEntryHandle>(),
              std::nullopt};
        })
        .WillOnce([&](auto, auto, auto, auto&) {
          if (success) {
            EXPECT_OK(cluster_->onDnsHostAddOrUpdate(hostname, info));
          }
          std::optional<Common::DynamicForwardProxy::DnsHostInfoSharedPtr> cached_info = info;
          if (std::string(scenario) == "absent_info") {
            cached_info.reset();
          }
          return Common::DynamicForwardProxy::MockDnsCache::MockLoadDnsCacheEntryResult{
              Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::InCache, nullptr,
              cached_info};
        });
    if (success) {
      EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
      EXPECT_CALL(*host_map_[hostname], touch()).Times(2);
    }

    auto async_result = lb_->chooseHost(setHostAndReturnContext(scenario));
    ASSERT_NE(nullptr, async_result.cancelable);
    ASSERT_NE(nullptr, callbacks);
    auto sync_result = lb_->chooseHost(setHostAndReturnContext(scenario));
    EXPECT_EQ(success, sync_result.host != nullptr);
    EXPECT_EQ(has_info ? info->details() : "no_host", sync_result.details);
    EXPECT_CALL(lb_context_, onAsyncHostSelection(_, _))
        .WillOnce([&](Upstream::HostConstSharedPtr&& host, std::string&& details) {
          EXPECT_EQ(sync_result.host, host);
          EXPECT_EQ(sync_result.details, details);
        });
    callbacks->onLoadDnsCacheComplete(info);
  }
}

TEST_F(ClusterTest, LoadBalancer_CleansUpPendingAsyncHostSelectionOnDestroy) {
  initialize(default_yaml_config_, false);

  NiceMock<Upstream::MockBasicResourceLimit> resource_limit;
  auto* dns_cache_handle =
      new NiceMock<Extensions::Common::DynamicForwardProxy::MockLoadDnsCacheEntryHandle>();

  EXPECT_CALL(resource_limit, inc());
  auto* dns_request = new Upstream::ResourceAutoIncDec(resource_limit);
  EXPECT_CALL(resource_limit, dec());
  EXPECT_CALL(*dns_cache_handle, onDestroy());
  EXPECT_CALL(*dns_cache_manager_->dns_cache_, canCreateDnsRequest_())
      .WillOnce(Return(dns_request));
  EXPECT_CALL(*dns_cache_manager_->dns_cache_, loadDnsCacheEntry_("host1", 80, _, _))
      .WillOnce([dns_cache_handle](absl::string_view, uint16_t, bool,
                                   Extensions::Common::DynamicForwardProxy::DnsCache::
                                       LoadDnsCacheEntryCallbacks&) {
        return Extensions::Common::DynamicForwardProxy::MockDnsCache::MockLoadDnsCacheEntryResult{
            Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::Loading,
            dns_cache_handle, std::nullopt};
      });
  EXPECT_CALL(lb_context_, onAsyncHostSelection(_, _))
      .WillOnce([](Upstream::HostConstSharedPtr&& host, std::string&& details) {
        EXPECT_EQ(host, nullptr);
        EXPECT_EQ(details, "load_balancer_destroyed");
      });

  auto host_selection = lb_->chooseHost(setHostAndReturnContext("host1"));
  ASSERT_EQ(nullptr, host_selection.host);
  ASSERT_NE(nullptr, host_selection.cancelable);

  lb_.reset();
}

TEST_F(ClusterTest, FilterStateHostOverride) {
  initialize(default_yaml_config_, false);
  makeTestHost("host1:0", "1.2.3.4");

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  EXPECT_CALL(*host_map_["host1:0"], touch());
  EXPECT_EQ(
      "1.2.3.4:0",
      lb_->chooseHost(setFilterStateHostAndReturnContext("host1:0")).host->address()->asString());
}

// Verify cluster attaches to a populated cache.
TEST_F(ClusterTest, PopulatedCache) {
  makeTestHost("host1:0", "1.2.3.4");
  makeTestHost("host2:0", "1.2.3.5");
  initialize(default_yaml_config_, false);
  EXPECT_EQ(2UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

TEST_F(ClusterTest, LoadBalancer_LifetimeCallbacksWithoutCoalescing) {
  initialize(default_yaml_config_, false);

  OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetime_callbacks =
      lb_->lifetimeCallbacks();
  ASSERT_FALSE(lifetime_callbacks.has_value());
}

TEST_F(ClusterTest, LoadBalancer_LifetimeCallbacksWithCoalescing) {
  initialize(coalesce_connection_config_, false);

  OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetime_callbacks =
      lb_->lifetimeCallbacks();
  ASSERT_TRUE(lifetime_callbacks.has_value());
}

TEST_F(ClusterTest, LoadBalancer_SelectPoolNoConnections) {
  initialize(coalesce_connection_config_, false);

  const std::string hostname = "mail.example.org";
  Upstream::MockHost host;
  EXPECT_CALL(host, hostname()).WillRepeatedly(testing::ReturnRef(hostname));
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.3:50000");
  EXPECT_CALL(host, address()).WillRepeatedly(testing::Return(address));
  std::vector<uint8_t> hash_key = {1, 2, 3};

  std::optional<Upstream::SelectedPoolAndConnection> selection =
      lb_->selectExistingConnection(&lb_context_, host, hash_key);

  EXPECT_FALSE(selection.has_value());
}

TEST_F(ClusterTest, LoadBalancer_SelectPoolMatchingConnection) {
  initialize(coalesce_connection_config_, false);

  const std::string hostname = "mail.example.org";
  Upstream::MockHost host;
  EXPECT_CALL(host, hostname()).WillRepeatedly(testing::ReturnRef(hostname));
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.3:50000");
  EXPECT_CALL(host, address()).WillRepeatedly(testing::Return(address));
  std::vector<uint8_t> hash_key = {1, 2, 3};

  Envoy::Http::ConnectionPool::MockInstance pool;
  Envoy::Network::MockConnection connection;
  OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetime_callbacks =
      lb_->lifetimeCallbacks();
  ASSERT_TRUE(lifetime_callbacks.has_value());

  EXPECT_CALL(connection, connectionInfoProvider()).Times(testing::AnyNumber());
  EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return("h2"));
  auto ssl_info = std::make_shared<Ssl::MockConnectionInfo>();
  EXPECT_CALL(connection, ssl()).WillRepeatedly(Return(ssl_info));
  lifetime_callbacks->onConnectionOpen(pool, hash_key, connection);
  std::vector<std::string> dns_sans = {"www.example.org", "mail.example.org"};
  EXPECT_CALL(*ssl_info, dnsSansPeerCertificate()).WillOnce(Return(dns_sans));

  std::optional<Upstream::SelectedPoolAndConnection> selection =
      lb_->selectExistingConnection(&lb_context_, host, hash_key);

  ASSERT_TRUE(selection.has_value());
  EXPECT_EQ(&pool, &selection->pool_);
  EXPECT_EQ(&connection, &selection->connection_);
}

TEST_F(ClusterTest, LoadBalancer_SelectPoolMatchingConnectionHttp3) {
  initialize(coalesce_connection_config_, false);

  const std::string hostname = "mail.example.org";
  Upstream::MockHost host;
  EXPECT_CALL(host, hostname()).WillRepeatedly(testing::ReturnRef(hostname));
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.3:50000");
  EXPECT_CALL(host, address()).WillRepeatedly(testing::Return(address));
  std::vector<uint8_t> hash_key = {1, 2, 3};

  Envoy::Http::ConnectionPool::MockInstance pool;
  Envoy::Network::MockConnection connection;
  OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetime_callbacks =
      lb_->lifetimeCallbacks();
  ASSERT_TRUE(lifetime_callbacks.has_value());

  EXPECT_CALL(connection, connectionInfoProvider()).Times(testing::AnyNumber());
  EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return("h3"));
  auto ssl_info = std::make_shared<Ssl::MockConnectionInfo>();
  EXPECT_CALL(connection, ssl()).WillRepeatedly(Return(ssl_info));
  lifetime_callbacks->onConnectionOpen(pool, hash_key, connection);
  std::vector<std::string> dns_sans = {"www.example.org", "mail.example.org"};
  EXPECT_CALL(*ssl_info, dnsSansPeerCertificate()).WillOnce(Return(dns_sans));

  std::optional<Upstream::SelectedPoolAndConnection> selection =
      lb_->selectExistingConnection(&lb_context_, host, hash_key);

  ASSERT_TRUE(selection.has_value());
  EXPECT_EQ(&pool, &selection->pool_);
  EXPECT_EQ(&connection, &selection->connection_);
}

TEST_F(ClusterTest, LoadBalancer_SelectPoolNoMatchingConnectionAfterDraining) {
  initialize(coalesce_connection_config_, false);

  const std::string hostname = "mail.example.org";
  Upstream::MockHost host;
  EXPECT_CALL(host, hostname()).WillRepeatedly(testing::ReturnRef(hostname));
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.3:50000");
  EXPECT_CALL(host, address()).WillRepeatedly(testing::Return(address));
  std::vector<uint8_t> hash_key = {1, 2, 3};

  Envoy::Http::ConnectionPool::MockInstance pool;
  Envoy::Network::MockConnection connection;
  OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetime_callbacks =
      lb_->lifetimeCallbacks();
  ASSERT_TRUE(lifetime_callbacks.has_value());

  EXPECT_CALL(connection, connectionInfoProvider()).Times(testing::AnyNumber());
  EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return("h2"));
  auto ssl_info = std::make_shared<Ssl::MockConnectionInfo>();
  EXPECT_CALL(connection, ssl()).WillRepeatedly(Return(ssl_info));
  lifetime_callbacks->onConnectionOpen(pool, hash_key, connection);

  // Drain the connection then no verify that no connection is subsequently selected.
  lifetime_callbacks->onConnectionDraining(pool, hash_key, connection);

  std::optional<Upstream::SelectedPoolAndConnection> selection =
      lb_->selectExistingConnection(&lb_context_, host, hash_key);

  ASSERT_FALSE(selection.has_value());
}

TEST_F(ClusterTest, LoadBalancer_SelectPoolInvalidAlpn) {
  initialize(coalesce_connection_config_, false);

  const std::string hostname = "mail.example.org";
  Upstream::MockHost host;
  EXPECT_CALL(host, hostname()).WillRepeatedly(testing::ReturnRef(hostname));
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.3:50000");
  EXPECT_CALL(host, address()).WillRepeatedly(testing::Return(address));
  std::vector<uint8_t> hash_key = {1, 2, 3};

  Envoy::Http::ConnectionPool::MockInstance pool;
  Envoy::Network::MockConnection connection;
  OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetime_callbacks =
      lb_->lifetimeCallbacks();
  ASSERT_TRUE(lifetime_callbacks.has_value());

  EXPECT_CALL(connection, connectionInfoProvider()).Times(testing::AnyNumber());
  EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return("hello"));
  auto ssl_info = std::make_shared<Ssl::MockConnectionInfo>();
  EXPECT_CALL(connection, ssl()).WillRepeatedly(Return(ssl_info));
  lifetime_callbacks->onConnectionOpen(pool, hash_key, connection);

  std::optional<Upstream::SelectedPoolAndConnection> selection =
      lb_->selectExistingConnection(&lb_context_, host, hash_key);

  ASSERT_FALSE(selection.has_value());
}

TEST_F(ClusterTest, LoadBalancer_SelectPoolSanMismatch) {
  initialize(coalesce_connection_config_, false);

  const std::string hostname = "mail.example.org";
  Upstream::MockHost host;
  EXPECT_CALL(host, hostname()).WillRepeatedly(testing::ReturnRef(hostname));
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.3:50000");
  EXPECT_CALL(host, address()).WillRepeatedly(testing::Return(address));
  std::vector<uint8_t> hash_key = {1, 2, 3};

  Envoy::Http::ConnectionPool::MockInstance pool;
  Envoy::Network::MockConnection connection;
  OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetime_callbacks =
      lb_->lifetimeCallbacks();
  ASSERT_TRUE(lifetime_callbacks.has_value());
  EXPECT_CALL(connection, connectionInfoProvider()).Times(testing::AnyNumber());
  EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return("h2"));
  auto ssl_info = std::make_shared<Ssl::MockConnectionInfo>();
  EXPECT_CALL(connection, ssl()).WillRepeatedly(Return(ssl_info));
  lifetime_callbacks->onConnectionOpen(pool, hash_key, connection);
  std::vector<std::string> dns_sans = {"www.example.org"};
  EXPECT_CALL(*ssl_info, dnsSansPeerCertificate()).WillOnce(Return(dns_sans));

  std::optional<Upstream::SelectedPoolAndConnection> selection =
      lb_->selectExistingConnection(&lb_context_, host, hash_key);

  ASSERT_FALSE(selection.has_value());
}

TEST_F(ClusterTest, LoadBalancer_SelectPoolHashMismatch) {
  initialize(coalesce_connection_config_, false);

  const std::string hostname = "mail.example.org";
  Upstream::MockHost host;
  EXPECT_CALL(host, hostname()).WillRepeatedly(testing::ReturnRef(hostname));
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.3:50000");
  EXPECT_CALL(host, address()).WillRepeatedly(testing::Return(address));
  std::vector<uint8_t> hash_key = {1, 2, 3};

  Envoy::Http::ConnectionPool::MockInstance pool;
  Envoy::Network::MockConnection connection;
  OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetime_callbacks =
      lb_->lifetimeCallbacks();
  ASSERT_TRUE(lifetime_callbacks.has_value());
  EXPECT_CALL(connection, connectionInfoProvider()).Times(testing::AnyNumber());
  EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return("h2"));
  auto ssl_info = std::make_shared<Ssl::MockConnectionInfo>();
  EXPECT_CALL(connection, ssl()).WillRepeatedly(Return(ssl_info));
  lifetime_callbacks->onConnectionOpen(pool, hash_key, connection);

  hash_key[0]++;
  std::optional<Upstream::SelectedPoolAndConnection> selection =
      lb_->selectExistingConnection(&lb_context_, host, hash_key);

  ASSERT_FALSE(selection.has_value());
}

TEST_F(ClusterTest, LoadBalancer_SelectPoolIpMismatch) {
  initialize(coalesce_connection_config_, false);

  const std::string hostname = "mail.example.org";
  Upstream::MockHost host;
  EXPECT_CALL(host, hostname()).WillRepeatedly(testing::ReturnRef(hostname));
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.4:50000");
  EXPECT_CALL(host, address()).WillRepeatedly(testing::Return(address));
  std::vector<uint8_t> hash_key = {1, 2, 3};

  Envoy::Http::ConnectionPool::MockInstance pool;
  Envoy::Network::MockConnection connection;
  OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetime_callbacks =
      lb_->lifetimeCallbacks();
  ASSERT_TRUE(lifetime_callbacks.has_value());
  EXPECT_CALL(connection, connectionInfoProvider()).Times(testing::AnyNumber());
  EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return("h2"));
  auto ssl_info = std::make_shared<Ssl::MockConnectionInfo>();
  EXPECT_CALL(connection, ssl()).WillRepeatedly(Return(ssl_info));
  lifetime_callbacks->onConnectionOpen(pool, hash_key, connection);
  std::vector<std::string> dns_sans = {"www.example.org", "mail.example.org"};
  EXPECT_CALL(*ssl_info, dnsSansPeerCertificate()).WillRepeatedly(Return(dns_sans));

  std::optional<Upstream::SelectedPoolAndConnection> selection =
      lb_->selectExistingConnection(&lb_context_, host, hash_key);

  ASSERT_FALSE(selection.has_value());
}

TEST_F(ClusterTest, LoadBalancer_SelectPoolEmptyHostname) {
  initialize(coalesce_connection_config_, false);

  const std::string hostname = "mail.example.org";
  Upstream::MockHost host;
  EXPECT_CALL(host, hostname()).WillRepeatedly(testing::ReturnRef(hostname));
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.4:50000");
  EXPECT_CALL(host, address()).WillRepeatedly(testing::Return(address));
  std::vector<uint8_t> hash_key = {1, 2, 3};

  Envoy::Http::ConnectionPool::MockInstance pool;
  Envoy::Network::MockConnection connection;
  OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetime_callbacks =
      lb_->lifetimeCallbacks();
  ASSERT_TRUE(lifetime_callbacks.has_value());
  EXPECT_CALL(connection, connectionInfoProvider()).Times(testing::AnyNumber());
  EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return("h2"));
  auto ssl_info = std::make_shared<Ssl::MockConnectionInfo>();
  std::vector<std::string> dns_sans = {"www.example.org", "mail.example.org"};
  EXPECT_CALL(connection, ssl()).WillRepeatedly(Return(ssl_info));
  lifetime_callbacks->onConnectionOpen(pool, hash_key, connection);
  EXPECT_CALL(*ssl_info, dnsSansPeerCertificate()).WillRepeatedly(Return(dns_sans));

  const std::string empty_hostname = "";
  Upstream::MockHost empty_host;
  EXPECT_CALL(empty_host, hostname()).WillRepeatedly(testing::ReturnRef(empty_hostname));

  std::optional<Upstream::SelectedPoolAndConnection> selection =
      lb_->selectExistingConnection(&lb_context_, empty_host, hash_key);

  ASSERT_FALSE(selection.has_value());
}

TEST_F(ClusterTest, LoadBalancer_SelectPoolNoSSSL) {
  initialize(coalesce_connection_config_, false);

  const std::string hostname = "mail.example.org";
  Upstream::MockHost host;
  EXPECT_CALL(host, hostname()).WillRepeatedly(testing::ReturnRef(hostname));
  Network::Address::InstanceConstSharedPtr address =
      *Network::Utility::resolveUrl("tcp://10.0.0.4:50000");
  EXPECT_CALL(host, address()).WillRepeatedly(testing::Return(address));
  std::vector<uint8_t> hash_key = {1, 2, 3};

  Envoy::Http::ConnectionPool::MockInstance pool;
  Envoy::Network::MockConnection connection;
  OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetime_callbacks =
      lb_->lifetimeCallbacks();
  ASSERT_TRUE(lifetime_callbacks.has_value());
  EXPECT_CALL(connection, connectionInfoProvider()).Times(testing::AnyNumber());
  EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return("h2"));
  auto ssl_info = nullptr;
  EXPECT_CALL(connection, ssl()).WillRepeatedly(Return(ssl_info));
  lifetime_callbacks->onConnectionOpen(pool, hash_key, connection);

  std::optional<Upstream::SelectedPoolAndConnection> selection =
      lb_->selectExistingConnection(&lb_context_, host, hash_key);

  ASSERT_FALSE(selection.has_value());
}

class ClusterFactoryTest : public testing::Test {
public:
  ClusterFactoryTest()
      : registered_dns_factory_(dns_resolver_factory_),
        dns_resolver_(new Network::MockDnsResolver()) {
    EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
        .WillRepeatedly(Return(dns_resolver_));
  }

protected:
  void createCluster(const std::string& yaml_config) {
    envoy::config::cluster::v3::Cluster cluster_config =
        Upstream::parseClusterFromV3Yaml(yaml_config);
    Upstream::ClusterFactoryContextImpl cluster_factory_context(server_context_, nullptr, nullptr,
                                                                true);
    std::unique_ptr<Upstream::ClusterFactory> cluster_factory = std::make_unique<ClusterFactory>();

    auto result = cluster_factory->create(cluster_config, cluster_factory_context);
    if (result.ok()) {
      cluster_ = result->first;
      thread_aware_lb_ = std::move(result->second);
    } else {
      throw EnvoyException(std::string(result.status().message()));
    }
  }

private:
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  Stats::TestUtil::TestStore& stats_store_ = server_context_.store_;
  Api::ApiPtr api_{Api::createApiForTest(stats_store_)};

  Upstream::ClusterSharedPtr cluster_;
  Upstream::ThreadAwareLoadBalancerPtr thread_aware_lb_;
  NiceMock<Network::MockDnsResolverFactory> dns_resolver_factory_;
  Registry::InjectFactory<Network::DnsResolverFactory> registered_dns_factory_;
  std::shared_ptr<Network::MockDnsResolver> dns_resolver_;
};

TEST_F(ClusterFactoryTest, InvalidUpstreamHttpProtocolOptions) {
  const std::string yaml_config = TestEnvironment::substitute(R"EOF(
name: name
connect_timeout: 0.25s
cluster_type:
  name: dynamic_forward_proxy
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_forward_proxy.v3.ClusterConfig
    dns_cache_config:
      name: foo
upstream_http_protocol_options: {}
)EOF");

  EXPECT_THROW_WITH_MESSAGE(
      createCluster(yaml_config), EnvoyException,
      "dynamic_forward_proxy cluster must have auto_sni and auto_san_validation true unless "
      "allow_insecure_cluster_options is set.");
}

TEST_F(ClusterFactoryTest, InsecureUpstreamHttpProtocolOptions) {
  const std::string yaml_config = TestEnvironment::substitute(R"EOF(
name: name
connect_timeout: 0.25s
cluster_type:
  name: dynamic_forward_proxy
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_forward_proxy.v3.ClusterConfig
    allow_insecure_cluster_options: true
    dns_cache_config:
      name: foo
upstream_http_protocol_options: {}
)EOF");

  createCluster(yaml_config);
}

TEST_F(ClusterFactoryTest, InvalidSubprotocolOptions) {
  const std::string yaml_config = R"EOF(
name: name
connect_timeout: 0.25s
cluster_type:
  name: dynamic_forward_proxy
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_forward_proxy.v3.ClusterConfig
    sub_clusters_config:
      max_sub_clusters: 1024
      lb_policy: CLUSTER_PROVIDED
)EOF";

  EXPECT_THROW(createCluster(yaml_config), EnvoyException);
}

TEST(ObjectFactory, DynamicHost) {
  const std::string name = "envoy.upstream.dynamic_host";
  auto* factory =
      Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(name);
  ASSERT_NE(nullptr, factory);
  EXPECT_EQ(name, factory->name());
  const std::string host = "site.com";
  auto object = factory->createFromBytes(host);
  ASSERT_NE(nullptr, object);
  EXPECT_EQ(host, object->serializeAsString());
}

TEST(ObjectFactory, DynamicPort) {
  const std::string name = "envoy.upstream.dynamic_port";
  auto* factory =
      Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(name);
  ASSERT_NE(nullptr, factory);
  EXPECT_EQ(name, factory->name());
  const std::string port = "8080";
  auto object = factory->createFromBytes(port);
  ASSERT_NE(nullptr, object);
  EXPECT_EQ(port, object->serializeAsString());
  ASSERT_EQ(nullptr, factory->createFromBytes("blah"));
}

TEST_F(ClusterTest, HostReplacedOnAddressChangeWhenSkipDrainingDisabled) {
  initialize(R"EOF(
name: name
connect_timeout: 0.25s
cluster_type:
  name: dynamic_forward_proxy
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_forward_proxy.v3.ClusterConfig
    skip_draining_on_resolution: false
    dns_cache_config:
      name: foo
      dns_lookup_family: AUTO
)EOF",
             false);
  makeTestHost("host1:0", "1.2.3.4");
  InSequence s;

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  const auto original_host = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];
  EXPECT_EQ("1.2.3.4:0", original_host->address()->asString());

  updateTestHostAddress("host1:0", "2.3.4.5");
  EXPECT_CALL(*this, onMemberUpdateCb(_, _))
      .WillOnce(
          [&](const Upstream::HostVector& hosts_added, const Upstream::HostVector& hosts_removed) {
            ASSERT_EQ(1UL, hosts_added.size());
            ASSERT_EQ(1UL, hosts_removed.size());
            EXPECT_EQ(original_host, hosts_removed[0]);
            EXPECT_NE(original_host, hosts_added[0]);
            EXPECT_EQ("2.3.4.5:0", hosts_added[0]->address()->asString());
          });
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));

  // The old instance kept its original address and only the new instance is in the host set.
  EXPECT_EQ("1.2.3.4:0", original_host->address()->asString());
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ("2.3.4.5:0",
            cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]->address()->asString());
}

TEST_F(ClusterTest, AddressChangeUpdatesHostInPlaceByDefault) {
  initialize(default_yaml_config_, false);
  makeTestHost("host1:0", "1.2.3.4");
  InSequence s;

  EXPECT_CALL(*this, onMemberUpdateCb(SizeIs(1), SizeIs(0)));
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  const auto original_host = cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];
  EXPECT_EQ("1.2.3.4:0", original_host->address()->asString());

  // No onMemberUpdateCb expectation: an unexpected call on the mock would fail the test.
  updateTestHostAddress("host1:0", "2.3.4.5");
  EXPECT_OK(update_callbacks_->onDnsHostAddOrUpdate("host1:0", host_map_["host1:0"]));
  EXPECT_EQ(original_host, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts()[0]);
  EXPECT_EQ("2.3.4.5:0", original_host->address()->asString());
}

} // namespace DynamicForwardProxy
} // namespace Clusters
} // namespace Extensions
} // namespace Envoy

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/extensions/filters/network/tcp_proxy/v3/tcp_proxy.pb.h"

#include "test/extensions/filters/http/dynamic_forward_proxy/test_resolver.h"
#include "test/integration/integration.h"
#include "test/test_common/registry.h"

using testing::Eq;

namespace Envoy {
namespace {

// tcp_proxy in front of a dynamic forward proxy cluster that takes the upstream host from filter
// state. The cluster resolves the host asynchronously, and DNS resolution blocks until the test
// calls TestResolver::unblockResolve().
class TcpProxyDynamicForwardProxyIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public BaseIntegrationTest {
public:
  TcpProxyDynamicForwardProxyIntegrationTest()
      : BaseIntegrationTest(GetParam(), ConfigHelper::tcpProxyConfig()),
        inject_resolver_factory_(resolver_factory_) {
    Registry::InjectFactory<Network::DnsResolverFactory>::forceAllowDuplicates();
  }

  void initialize() override {
    config_helper_.renameListener("tcp_proxy");
    // Lets the loopback address resolve on hosts without a global IPv6 address.
    config_helper_.addRuntimeOverride("envoy.reloadable_features.getaddrinfo_no_ai_flags", "true");
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      config_helper_.addNetworkFilter(
          fmt::format(R"EOF(
name: envoy.filters.network.set_filter_state
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.network.set_filter_state.v3.Config
  on_new_connection:
  - object_key: envoy.upstream.dynamic_host
    factory_key: envoy.string
    format_string:
      text_format_source:
        inline_string: "localhost:{}"
)EOF",
                      fake_upstreams_[0]->localAddress()->ip()->port()));

      auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
      cluster->clear_load_assignment();
      cluster->set_lb_policy(envoy::config::cluster::v3::Cluster::CLUSTER_PROVIDED);
      TestUtility::loadFromYaml(fmt::format(R"EOF(
name: envoy.clusters.dynamic_forward_proxy
typed_config:
  "@type": type.googleapis.com/envoy.extensions.clusters.dynamic_forward_proxy.v3.ClusterConfig
  dns_cache_config:
    name: foo
    dns_lookup_family: {}
    typed_dns_resolver_config:
      name: envoy.network.dns_resolver.getaddrinfo
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.network.dns_resolver.getaddrinfo.v3.GetAddrInfoDnsResolverConfig
)EOF",
                                            Network::Test::ipVersionToDnsFamily(GetParam())),
                                *cluster->mutable_cluster_type());
    });
    if (max_downstream_connection_duration_.has_value()) {
      config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        for (auto& filter : *bootstrap.mutable_static_resources()
                                 ->mutable_listeners(0)
                                 ->mutable_filter_chains(0)
                                 ->mutable_filters()) {
          if (!filter.typed_config()
                   .Is<envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy>()) {
            continue;
          }
          auto tcp_proxy_config =
              MessageUtil::anyConvert<envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy>(
                  filter.typed_config());
          tcp_proxy_config.mutable_max_downstream_connection_duration()->set_nanos(
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  max_downstream_connection_duration_.value())
                  .count());
          std::ignore = filter.mutable_typed_config()->PackFrom(tcp_proxy_config);
        }
      });
    }
    // Deliver the DFP cluster via filesystem CDS so it can be removed.
    if (use_cds_) {
      config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        envoy::config::cluster::v3::Cluster cluster = bootstrap.static_resources().clusters(0);
        bootstrap.mutable_static_resources()->clear_clusters();
        auto* cds_config = bootstrap.mutable_dynamic_resources()->mutable_cds_config();
        cds_config->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
        cds_config->mutable_path_config_source()->set_path(cds_helper_.cdsPath());
        cds_helper_.setCds({cluster});
      });
    }
    BaseIntegrationTest::initialize();
  }

  bool use_cds_{false};
  CdsHelper cds_helper_;

  // Completes the blocked DNS resolution with the loopback address of the test's IP version.
  void unblockResolve() {
    Network::TestResolver::unblockResolve(Network::Test::getLoopbackAddressString(GetParam()));
  }

  // Waits until the connection has started DNS resolution and has no upstream connection.
  void waitForParkedConnection() {
    test_server_->waitForCounter("dns_cache.foo.dns_query_attempt", Eq(1));
    EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_total")->value());
  }

  std::optional<std::chrono::milliseconds> max_downstream_connection_duration_;
  Network::OverrideAddrInfoDnsResolverFactory resolver_factory_;
  Registry::InjectFactory<Network::DnsResolverFactory> inject_resolver_factory_;
};

INSTANTIATE_TEST_SUITE_P(IpVersions, TcpProxyDynamicForwardProxyIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// The connection waits for DNS resolution of a cold host, then connects to it and proxies data.
TEST_P(TcpProxyDynamicForwardProxyIntegrationTest, ConnectionWaitsForDnsResolution) {
  initialize();
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("tcp_proxy"));
  ASSERT_TRUE(tcp_client->write("hello"));
  waitForParkedConnection();

  unblockResolve();
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));
  ASSERT_TRUE(fake_upstream_connection->write("world"));
  tcp_client->waitForData("world");

  tcp_client->close();
  ASSERT_TRUE(fake_upstream_connection->waitForDisconnect());
  test_server_->waitForCounter("dns_cache.foo.dns_query_success", Eq(1));
}

// A connection closed by Envoy while DNS resolution is in flight cancels host selection, and does
// not connect upstream once DNS resolves. A new connection then uses the cached host.
TEST_P(TcpProxyDynamicForwardProxyIntegrationTest, ConnectionClosedWhileWaitingForDns) {
  max_downstream_connection_duration_ = std::chrono::milliseconds(100);
  initialize();
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("tcp_proxy"));
  waitForParkedConnection();
  tcp_client->waitForDisconnect();
  test_server_->waitForCounter(listenerStatPrefix("downstream_cx_destroy"), Eq(1));

  unblockResolve();
  test_server_->waitForCounter("dns_cache.foo.dns_query_success", Eq(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_total")->value());

  tcp_client = makeTcpConnection(lookupPort("tcp_proxy"));
  ASSERT_TRUE(tcp_client->write("hello"));
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));
  tcp_client->close();
  ASSERT_TRUE(fake_upstream_connection->waitForDisconnect());
}

// A failed DNS resolution closes the waiting connection.
TEST_P(TcpProxyDynamicForwardProxyIntegrationTest, DnsResolutionFailure) {
  initialize();
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("tcp_proxy"));
  waitForParkedConnection();

  Network::TestResolver::unblockResolve("doesnotexist.invalid");
  tcp_client->waitForDisconnect();
  test_server_->waitForCounter("dns_cache.foo.dns_query_failure", Eq(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_total")->value());
}

// With the runtime guard off, the connection is closed without waiting for DNS resolution.
TEST_P(TcpProxyDynamicForwardProxyIntegrationTest, RuntimeGuardDisabled) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.tcp_proxy_async_host_selection",
                                    "false");
  initialize();
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("tcp_proxy"));
  tcp_client->waitForDisconnect();
  EXPECT_EQ(0, test_server_->counter("dns_cache.foo.dns_query_success")->value());
}

// CDS removes the DFP cluster while a connection waits for DNS. Its load balancer fails the
// selection from within the cluster removal, and the connection is closed.
TEST_P(TcpProxyDynamicForwardProxyIntegrationTest, ClusterRemovedWhileWaitingForDns) {
  use_cds_ = true;
  initialize();
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("tcp_proxy"));
  waitForParkedConnection();

  cds_helper_.setCds({});
  test_server_->waitForCounter("cluster_manager.cluster_removed", Eq(1));
  tcp_client->waitForDisconnect();
}

} // namespace
} // namespace Envoy

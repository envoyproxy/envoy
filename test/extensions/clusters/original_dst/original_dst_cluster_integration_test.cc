#include <chrono>
#include <memory>
#include <string>
#include <tuple>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/extensions/filters/listener/proxy_protocol/v3/proxy_protocol.pb.h"
#include "envoy/extensions/filters/network/tcp_proxy/v3/tcp_proxy.pb.h"
#include "envoy/network/filter.h"
#include "envoy/server/filter_config.h"

#include "source/common/network/filter_state_dst_address.h"
#include "source/common/network/utility.h"
#include "source/extensions/clusters/original_dst/original_dst_cluster.h"

#include "test/integration/integration.h"
#include "test/test_common/environment.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/registry.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace {

using testing::Eq;
using testing::Ge;

// The IP version, and whether the cluster keeps its hosts on each worker thread
// (worker_local_host_cache) instead of in its host set.
using TestParams = std::tuple<Network::Address::IpVersion, bool>;

std::string testParamsToString(const testing::TestParamInfo<TestParams>& info) {
  return fmt::format("{}_{}", TestUtility::ipVersionToString(std::get<0>(info.param)),
                     std::get<1>(info.param) ? "WorkerLocalHostCache" : "Default");
}

// A server whose cluster is an ORIGINAL_DST cluster in one of its two modes. The tests below
// route to it from the TCP proxy and from the UDP proxy. original_dst_load_integration_test
// covers HTTP routes.
class OriginalDstClusterIntegrationTest : public testing::TestWithParam<TestParams>,
                                          public BaseIntegrationTest {
public:
  explicit OriginalDstClusterIntegrationTest(const std::string& config,
                                             uint32_t cleanup_interval_seconds = 1)
      : BaseIntegrationTest(std::get<0>(GetParam()), config),
        cleanup_interval_seconds_(cleanup_interval_seconds) {
    // The cluster has no endpoint to assign the fake upstream port to.
    config_helper_.skipPortUsageValidation();
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      std::string yaml = fmt::format(R"EOF(
      name: cluster_0
      connect_timeout: 5s
      lb_policy: CLUSTER_PROVIDED
      cleanup_interval: {}s
      cluster_type:
        name: envoy.cluster.original_dst
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster)EOF",
                                     cleanup_interval_seconds_);
      if (workerLocalHostCache()) {
        yaml += "\n          worker_local_host_cache: {}";
      }
      envoy::config::cluster::v3::Cluster cluster;
      TestUtility::loadFromYaml(yaml, cluster);
      *bootstrap.mutable_static_resources()->mutable_clusters(0) = cluster;
    });
  }

  bool workerLocalHostCache() const { return std::get<1>(GetParam()); }

  uint64_t counterValue(const std::string& name) { return test_server_->counter(name)->value(); }
  uint64_t gaugeValue(const std::string& name) { return test_server_->gauge(name)->value(); }

  // Waits for the first host of the cluster. In the default mode it arrives in a host set update
  // from the main thread. With worker_local_host_cache the worker keeps it to itself.
  void waitForFirstHost() {
    test_server_->waitForGauge("cluster.cluster_0.membership_total", Eq(1));
    if (workerLocalHostCache()) {
      EXPECT_EQ(0, counterValue("cluster_manager.cluster_updated"));
    } else {
      test_server_->waitForCounter("cluster_manager.cluster_updated", Ge(1));
    }
  }

  // Waits until the cluster has no host. With worker_local_host_cache the main thread has still
  // not sent a host set update.
  void waitForNoHosts() {
    test_server_->waitForGauge("cluster.cluster_0.membership_total", Eq(0));
    if (workerLocalHostCache()) {
      EXPECT_EQ(0, counterValue("cluster_manager.cluster_updated"));
    }
  }

  const uint32_t cleanup_interval_seconds_;
};

class OriginalDstTcpProxyIntegrationTest : public OriginalDstClusterIntegrationTest {
public:
  OriginalDstTcpProxyIntegrationTest()
      : OriginalDstClusterIntegrationTest(ConfigHelper::tcpProxyConfig()) {
    config_helper_.renameListener("tcp_proxy");
  }

  // The original destination is the local address of the downstream connection. Here the PROXY
  // protocol listener filter restores it from a header that the client sends first.
  void useProxyProtocolDestination() {
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* filter =
          bootstrap.mutable_static_resources()->mutable_listeners(0)->add_listener_filters();
      filter->set_name("envoy.filters.listener.proxy_protocol");
      std::ignore = filter->mutable_typed_config()->PackFrom(
          envoy::extensions::filters::listener::proxy_protocol::v3::ProxyProtocol());
    });
  }

  std::string proxyProtocolHeader() {
    return fmt::format("PROXY {} {} 65535 {}\r\n",
                       version_ == Network::Address::IpVersion::v4 ? "TCP4 1.2.3.4"
                                                                   : "TCP6 1:2:3::4",
                       Network::Test::getLoopbackAddressString(version_),
                       fake_upstreams_[0]->localAddress()->ip()->port());
  }

  // The original destination is in filter state that a network filter sets on the downstream
  // connection.
  void useFilterStateDestination() {
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* filter_chain =
          bootstrap.mutable_static_resources()->mutable_listeners(0)->mutable_filter_chains(0);
      TestUtility::loadFromYaml(fmt::format(R"EOF(
      name: envoy.filters.network.set_filter_state
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.network.set_filter_state.v3.Config
        on_new_connection:
        - object_key: envoy.network.transport_socket.original_dst_address
          factory_key: envoy.network.transport_socket.original_dst_address
          format_string:
            text_format_source:
              inline_string: "{}"
      )EOF",
                                            fake_upstreams_[0]->localAddress()->asString()),
                                *filter_chain->add_filters());
      // The filter has to run before the TCP proxy.
      filter_chain->mutable_filters()->SwapElements(0, filter_chain->filters_size() - 1);
    });
  }

  // The TCP proxy sends the downstream bytes in an HTTP CONNECT request.
  void useTunneling() {
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* filter_chain =
          bootstrap.mutable_static_resources()->mutable_listeners(0)->mutable_filter_chains(0);
      for (auto& filter : *filter_chain->mutable_filters()) {
        envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy tcp_proxy;
        if (filter.typed_config().UnpackTo(&tcp_proxy)) {
          tcp_proxy.mutable_tunneling_config()->set_hostname("foo.lyft.com:80");
          std::ignore = filter.mutable_typed_config()->PackFrom(tcp_proxy);
        }
      }
    });
  }
};

INSTANTIATE_TEST_SUITE_P(
    IpVersionsAndHostModes, OriginalDstTcpProxyIntegrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()), testing::Bool()),
    testParamsToString);

// The TCP proxy connects to the original destination of the downstream connection. The host
// stays for as long as a proxied connection uses it, and goes away afterwards.
TEST_P(OriginalDstTcpProxyIntegrationTest, HostStaysWhileConnected) {
  useProxyProtocolDestination();
  initialize();

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("tcp_proxy"));
  ASSERT_TRUE(tcp_client->write(proxyProtocolHeader() + "hello"));
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));
  ASSERT_TRUE(fake_upstream_connection->write("world"));
  tcp_client->waitForData("world");
  waitForFirstHost();

  // Several cleanup intervals pass. Nothing selects the host again, but the connection pool of
  // the proxied connection uses it, so cleanup leaves it alone.
  timeSystem().advanceTimeWait(std::chrono::seconds(3 * cleanup_interval_seconds_));
  EXPECT_EQ(1, gaugeValue("cluster.cluster_0.membership_total"));

  // A second connection to the same destination uses the same host.
  IntegrationTcpClientPtr tcp_client2 = makeTcpConnection(lookupPort("tcp_proxy"));
  ASSERT_TRUE(tcp_client2->write(proxyProtocolHeader() + "hello2"));
  FakeRawConnectionPtr fake_upstream_connection2;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection2));
  ASSERT_TRUE(fake_upstream_connection2->waitForData(6));
  EXPECT_EQ(1, gaugeValue("cluster.cluster_0.membership_total"));
  EXPECT_EQ(1, counterValue("cluster.cluster_0.membership_change"));
  EXPECT_EQ(2, counterValue("cluster.cluster_0.upstream_cx_total"));

  tcp_client->close();
  tcp_client2->close();
  ASSERT_TRUE(fake_upstream_connection->waitForDisconnect());
  ASSERT_TRUE(fake_upstream_connection2->waitForDisconnect());

  // Without a connection the host is idle, and cleanup removes it.
  test_server_->waitForGauge("cluster.cluster_0.upstream_cx_active", Eq(0));
  waitForNoHosts();
}

// The TCP proxy tunnels the downstream connection in an HTTP/1.1 CONNECT request over TLS, to a
// destination that a network filter put into filter state.
TEST_P(OriginalDstTcpProxyIntegrationTest, ConnectTunnelOverTls) {
  upstream_tls_ = true;
  setUpstreamProtocol(Http::CodecType::HTTP1);
  config_helper_.configureUpstreamTls();
  useFilterStateDestination();
  useTunneling();
  initialize();

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("tcp_proxy"));
  FakeHttpConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection));
  FakeStreamPtr upstream_request;
  ASSERT_TRUE(fake_upstream_connection->waitForNewStream(*dispatcher_, upstream_request));
  ASSERT_TRUE(upstream_request->waitForHeadersComplete());
  EXPECT_EQ("CONNECT", upstream_request->headers().getMethodValue());
  EXPECT_EQ("foo.lyft.com:80", upstream_request->headers().getHostValue());
  upstream_request->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);

  ASSERT_TRUE(tcp_client->write("hello"));
  ASSERT_TRUE(upstream_request->waitForData(*dispatcher_, 5));
  upstream_request->encodeData("world", false);
  tcp_client->waitForData("world");
  waitForFirstHost();
  test_server_->waitForCounter("cluster.cluster_0.ssl.handshake", Eq(1));
  EXPECT_EQ(1, counterValue("cluster.cluster_0.upstream_cx_total"));

  tcp_client->close();
  ASSERT_TRUE(fake_upstream_connection->waitForDisconnect());

  test_server_->waitForGauge("cluster.cluster_0.upstream_cx_active", Eq(0));
  waitForNoHosts();
}

// A UDP session filter that puts the original destination into the filter state of the session.
// A UDP session has no downstream connection to take a destination from, so a session filter has
// to supply one before the UDP proxy can route to an ORIGINAL_DST cluster.
class DestinationSessionFilter : public Network::UdpSessionReadFilter {
public:
  explicit DestinationSessionFilter(Network::Address::InstanceConstSharedPtr destination)
      : destination_(std::move(destination)) {}

  // Network::UdpSessionReadFilter
  Network::UdpSessionReadFilterStatus onNewSession() override {
    callbacks_->streamInfo().filterState()->setData(
        Upstream::OriginalDstClusterFilterStateKey,
        std::make_shared<Network::AddressObject>(destination_));
    return Network::UdpSessionReadFilterStatus::Continue;
  }
  Network::UdpSessionReadFilterStatus onData(Network::UdpRecvData&) override {
    return Network::UdpSessionReadFilterStatus::Continue;
  }
  void initializeReadFilterCallbacks(Network::UdpSessionReadFilterCallbacks& callbacks) override {
    callbacks_ = &callbacks;
  }

private:
  const Network::Address::InstanceConstSharedPtr destination_;
  Network::UdpSessionReadFilterCallbacks* callbacks_{};
};

// The configuration of the filter is the destination, as "address:port".
class DestinationSessionFilterConfigFactory
    : public Server::Configuration::NamedUdpSessionFilterConfigFactory {
public:
  // Server::Configuration::NamedUdpSessionFilterConfigFactory
  Network::UdpSessionFilterFactoryCb
  createFilterFactoryFromProto(const Protobuf::Message& config,
                               Server::Configuration::FactoryContext&) override {
    const Network::Address::InstanceConstSharedPtr destination =
        Network::Utility::parseInternetAddressAndPortNoThrow(
            Protobuf::DynamicCastMessage<Protobuf::StringValue>(config).value());
    RELEASE_ASSERT(destination != nullptr, "");
    return [destination](Network::UdpSessionFilterChainFactoryCallbacks& callbacks) {
      callbacks.addReadFilter(std::make_shared<DestinationSessionFilter>(destination));
    };
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::StringValue>();
  }
  std::string name() const override { return "test.udp_session.original_dst_address"; }
};

class OriginalDstUdpProxyIntegrationTest : public OriginalDstClusterIntegrationTest {
public:
  // In the default mode a session ends one to two cleanup intervals after it started; see the
  // test. The interval leaves time to carry a datagram and its response before that.
  OriginalDstUdpProxyIntegrationTest()
      : OriginalDstClusterIntegrationTest(ConfigHelper::baseUdpListenerConfig(),
                                          /*cleanup_interval_seconds=*/2),
        session_filter_registration_(session_filter_factory_) {
    setUdpFakeUpstream(FakeUpstreamConfig::UdpConfig());
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      TestUtility::loadFromYaml(
          fmt::format(R"EOF(
      name: udp_proxy
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.udp.udp_proxy.v3.UdpProxyConfig
        stat_prefix: foo
        matcher:
          on_no_match:
            action:
              name: route
              typed_config:
                "@type": type.googleapis.com/envoy.extensions.filters.udp.udp_proxy.v3.Route
                cluster: cluster_0
        session_filters:
        - name: test.udp_session.original_dst_address
          typed_config:
            "@type": type.googleapis.com/google.protobuf.StringValue
            value: "{}"
      )EOF",
                      fake_upstreams_[0]->localAddress()->asString()),
          *bootstrap.mutable_static_resources()->mutable_listeners(0)->add_listener_filters());
    });
  }

  DestinationSessionFilterConfigFactory session_filter_factory_;
  Registry::InjectFactory<Server::Configuration::NamedUdpSessionFilterConfigFactory>
      session_filter_registration_;
};

INSTANTIATE_TEST_SUITE_P(
    IpVersionsAndHostModes, OriginalDstUdpProxyIntegrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()), testing::Bool()),
    testParamsToString);

// The UDP proxy selects a host when a session starts. No connection pool uses the host, so
// cleanup removes it one to two intervals later, while the session is still there. What happens
// to the session differs between the two modes.
TEST_P(OriginalDstUdpProxyIntegrationTest, SessionAndHostCleanup) {
  initialize();
  const Network::Address::InstanceConstSharedPtr listener_address = *Network::Utility::resolveUrl(
      fmt::format("tcp://{}:{}", Network::Test::getLoopbackAddressUrlString(version_),
                  lookupPort("listener_0")));
  Network::Test::UdpSyncPeer client(version_);

  client.write("hello", *listener_address);
  Network::UdpRecvData request;
  ASSERT_TRUE(fake_upstreams_[0]->waitForUdpDatagram(request));
  EXPECT_EQ("hello", request.buffer_->toString());
  fake_upstreams_[0]->sendUdpDatagram("world", request.addresses_.peer_);
  Network::UdpRecvData response;
  client.recv(response);
  EXPECT_EQ("world", response.buffer_->toString());
  // The session selected a host. The host reached the cluster in a host set update from the main
  // thread in the default mode only.
  test_server_->waitForCounter("udp.foo.downstream_sess_total", Eq(1));
  test_server_->waitForCounter("cluster.cluster_0.membership_change", Ge(1));
  if (!workerLocalHostCache()) {
    test_server_->waitForCounter("cluster_manager.cluster_updated", Ge(1));
  }

  // Cleanup removes the host.
  test_server_->waitForCounter("cluster.cluster_0.membership_change", Ge(2));
  waitForNoHosts();

  Network::UdpRecvData request2;
  if (workerLocalHostCache()) {
    // The worker dropped the host from its table, and nothing tells the UDP proxy. The session
    // keeps the host and its upstream socket, and the cluster does not count the host any more.
    client.write("hello2", *listener_address);
    ASSERT_TRUE(fake_upstreams_[0]->waitForUdpDatagram(request2));
    EXPECT_EQ("hello2", request2.buffer_->toString());
    EXPECT_EQ(request.addresses_.peer_->asString(), request2.addresses_.peer_->asString());
    EXPECT_EQ(1, counterValue("udp.foo.downstream_sess_total"));
    EXPECT_EQ(1, gaugeValue("udp.foo.downstream_sess_active"));
    EXPECT_EQ(0, gaugeValue("cluster.cluster_0.membership_total"));
    EXPECT_EQ(0, counterValue("cluster_manager.cluster_updated"));
  } else {
    // The host set update that removes the host ends the session. The next datagram starts a
    // new session, which adds a host again.
    test_server_->waitForGauge("udp.foo.downstream_sess_active", Eq(0));
    client.write("hello2", *listener_address);
    ASSERT_TRUE(fake_upstreams_[0]->waitForUdpDatagram(request2));
    EXPECT_EQ("hello2", request2.buffer_->toString());
    test_server_->waitForCounter("udp.foo.downstream_sess_total", Eq(2));
    test_server_->waitForCounter("cluster.cluster_0.membership_change", Ge(3));
  }

  // The session, old or new, carries the response.
  fake_upstreams_[0]->sendUdpDatagram("world2", request2.addresses_.peer_);
  Network::UdpRecvData response2;
  client.recv(response2);
  EXPECT_EQ("world2", response2.buffer_->toString());
}

} // namespace
} // namespace Envoy

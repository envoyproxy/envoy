#include "envoy/admin/v3/config_dump.pb.h"
#include "envoy/admin/v3/config_dump_shared.pb.h"
#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/config/route/v3/route.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/extensions/filters/network/tcp_proxy/v3/tcp_proxy.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/tls.pb.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "test/common/grpc/grpc_client_integration.h"
#include "test/config/v2_link_hacks.h"
#include "test/integration/http_integration.h"
#include "test/integration/ssl_utility.h"
#include "test/test_common/environment.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/resources.h"
#include "test/test_common/utility.h"

#include "absl/synchronization/notification.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace {

using testing::Eq;
using testing::Ge;

class ListenerFcdsIntegrationTest : public Grpc::DeltaSotwIntegrationParamTest,
                                    public HttpIntegrationTest {
public:
  ListenerFcdsIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP1, ipVersion()) {
    skip_tag_extraction_rule_check_ = true;
  }

  ~ListenerFcdsIntegrationTest() override {
    if (fcds_connection_ != nullptr) {
      AssertionResult result = fcds_connection_->close();
      RELEASE_ASSERT(result, result.message());
      result = fcds_connection_->waitForDisconnect();
      RELEASE_ASSERT(result, result.message());
      fcds_connection_.reset();
    }
    if (lds_connection_ != nullptr) {
      AssertionResult result = lds_connection_->close();
      RELEASE_ASSERT(result, result.message());
      result = lds_connection_->waitForDisconnect();
      RELEASE_ASSERT(result, result.message());
      lds_connection_.reset();
    }
  }

  void addFcdsCluster(const std::string& cluster_name) {
    config_helper_.addConfigModifier(
        [cluster_name](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          auto* fcds_cluster = bootstrap.mutable_static_resources()->add_clusters();
          fcds_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
          fcds_cluster->set_name(cluster_name);
          ConfigHelper::setHttp2(*fcds_cluster);
        });
  }

  void initialize() override {
    defer_listener_finalization_ = true;
    setUpstreamCount(1);

    addFcdsCluster("fcds_cluster");
    use_lds_ = false;

    // Add LDS cluster.
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* lds_cluster = bootstrap.mutable_static_resources()->add_clusters();
      lds_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      lds_cluster->set_name("lds_cluster");
      ConfigHelper::setHttp2(*lds_cluster);
    });

    // Setup dynamic LDS config.
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      const bool is_delta = (this->sotwOrDelta() == Grpc::SotwOrDelta::Delta ||
                             this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedDelta);
      auto* ads_config = bootstrap.mutable_dynamic_resources()->mutable_ads_config();
      ads_config->set_api_type(is_delta ? envoy::config::core::v3::ApiConfigSource::DELTA_GRPC
                                        : envoy::config::core::v3::ApiConfigSource::GRPC);
      auto* grpc_service = ads_config->add_grpc_services();
      setGrpcService(*grpc_service, "fcds_cluster", getFcdsFakeUpstream().localAddress());

      listener_config_.Swap(bootstrap.mutable_static_resources()->mutable_listeners(0));
      listener_config_.set_name(listener_name_);

      // Setup dynamic FCDS config on the listener template via ADS.
      auto* fcds_config = listener_config_.mutable_fcds_config();
      fcds_config->mutable_config_source()->mutable_ads();

      // Add a dynamic filter chain reference.
      listener_config_.mutable_filter_chains()->Clear();

      TestUtility::loadFromYaml(matcher_yaml_, *listener_config_.mutable_filter_chain_matcher());

      if (two_listeners_) {
        listener_config2_ = listener_config_;
        listener_config2_.set_name("testing-listener-1");
      }

      bootstrap.mutable_static_resources()->mutable_listeners()->Clear();
      auto* lds_config_source = bootstrap.mutable_dynamic_resources()->mutable_lds_config();
      lds_config_source->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
      auto* lds_api_config_source = lds_config_source->mutable_api_config_source();
      lds_api_config_source->set_api_type(is_delta
                                              ? envoy::config::core::v3::ApiConfigSource::DELTA_GRPC
                                              : envoy::config::core::v3::ApiConfigSource::GRPC);
      lds_api_config_source->set_transport_api_version(envoy::config::core::v3::V3);
      auto* lds_grpc_service = lds_api_config_source->add_grpc_services();
      setGrpcService(*lds_grpc_service, "lds_cluster", getLdsFakeUpstream().localAddress());
    });

    HttpIntegrationTest::initialize();
  }

  void createUpstreams() override {
    HttpIntegrationTest::createUpstreams();
    // Create the LDS upstream (fake_upstreams_[1]).
    addFakeUpstream(Http::CodecType::HTTP2);
    // Create the FCDS upstream (fake_upstreams_[2]).
    addFakeUpstream(Http::CodecType::HTTP2);
  }

  FakeUpstream& getLdsFakeUpstream() const { return *fake_upstreams_[2]; }
  FakeUpstream& getFcdsFakeUpstream() const { return *fake_upstreams_[1]; }

  void waitLdsStream() {
    AssertionResult result =
        getLdsFakeUpstream().waitForHttpConnection(*dispatcher_, lds_connection_);
    RELEASE_ASSERT(result, result.message());
    result = lds_connection_->waitForNewStream(*dispatcher_, lds_stream_);
    RELEASE_ASSERT(result, result.message());
    lds_stream_->startGrpcStream();
  }

  void waitXdsStream(const std::vector<envoy::config::listener::v3::Listener>& listeners) {
    waitLdsStream();

    // Send LDS response pointing to dynamic filter chains.
    sendLdsResponse(listeners, "1");

    // Wait for FCDS connection.
    auto& fcds_upstream = getFcdsFakeUpstream();
    AssertionResult result = fcds_upstream.waitForHttpConnection(*dispatcher_, fcds_connection_);
    RELEASE_ASSERT(result, result.message());
    result = fcds_connection_->waitForNewStream(*dispatcher_, fcds_stream_);
    RELEASE_ASSERT(result, result.message());
    fcds_stream_->startGrpcStream();
    if (this->sotwOrDelta() == Grpc::SotwOrDelta::Delta ||
        this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedDelta) {
      envoy::service::discovery::v3::DeltaDiscoveryRequest request;
      RELEASE_ASSERT(fcds_stream_->waitForGrpcMessage(*dispatcher_, request), "");
    } else {
      envoy::service::discovery::v3::DiscoveryRequest request;
      RELEASE_ASSERT(fcds_stream_->waitForGrpcMessage(*dispatcher_, request), "");
    }
  }

  void waitXdsStream() { waitXdsStream({listener_config_}); }

  void sendLdsResponse(const std::vector<envoy::config::listener::v3::Listener>& added_or_updated,
                       const std::vector<std::string>& removed, const std::string& version) {
    if (this->sotwOrDelta() == Grpc::SotwOrDelta::Delta ||
        this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedDelta) {
      sendDeltaDiscoveryResponse(Config::TestTypeUrl::get().Listener, added_or_updated, removed,
                                 version, lds_stream_.get());
    } else {
      envoy::service::discovery::v3::DiscoveryResponse response;
      response.set_version_info(version);
      response.set_type_url(Config::TestTypeUrl::get().Listener);
      for (const auto& listener : added_or_updated) {
        std::ignore = response.add_resources()->PackFrom(listener);
      }
      lds_stream_->sendGrpcMessage(response);
    }
  }

  void sendLdsResponse(const std::vector<envoy::config::listener::v3::Listener>& listeners,
                       const std::string& version) {
    sendLdsResponse(listeners, {}, version);
  }

  void sendLdsResponse(const std::string& version) { sendLdsResponse({listener_config_}, version); }

  envoy::config::listener::v3::FilterChain buildFilterChain(const std::string& name,
                                                            int direct_response_status) {
    envoy::config::listener::v3::FilterChain filter_chain;
    filter_chain.set_name(name);
    auto* filter = filter_chain.add_filters();
    filter->set_name("envoy.filters.network.http_connection_manager");

    envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager hcm;
    hcm.set_stat_prefix("fcds_test");
    auto* virtual_host = hcm.mutable_route_config()->add_virtual_hosts();
    virtual_host->set_name("fcds_vhost");
    virtual_host->add_domains("*");
    auto* route = virtual_host->add_routes();
    route->mutable_match()->set_prefix("/");
    route->mutable_direct_response()->set_status(direct_response_status);
    route->mutable_direct_response()->mutable_body()->set_inline_string("fcds body");

    auto* router = hcm.add_http_filters();
    router->set_name("envoy.filters.http.router");
    std::ignore = router->mutable_typed_config()->PackFrom(
        envoy::extensions::filters::http::router::v3::Router());
    std::ignore = filter->mutable_typed_config()->PackFrom(hcm);
    return filter_chain;
  }

  envoy::config::listener::v3::FilterChain buildInvalidFilterChain(const std::string& name) {
    envoy::config::listener::v3::FilterChain filter_chain;
    filter_chain.set_name(name);
    auto* filter = filter_chain.add_filters();
    filter->set_name("envoy.filters.network.does_not_exist");
    filter->mutable_typed_config()->set_type_url("type.googleapis.com/does_not_exist");
    return filter_chain;
  }

  envoy::config::listener::v3::FilterChain buildTcpProxyFilterChain(const std::string& name,
                                                                    const std::string& cluster_name,
                                                                    bool check_drain_close) {
    envoy::config::listener::v3::FilterChain filter_chain;
    filter_chain.set_name(name);
    auto* filter = filter_chain.add_filters();
    filter->set_name("envoy.filters.network.tcp_proxy");

    envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy tcp_proxy;
    tcp_proxy.set_stat_prefix("fcds_tcp");
    tcp_proxy.set_cluster(cluster_name);
    if (check_drain_close) {
      tcp_proxy.mutable_check_drain_close()->set_value(true);
    }
    std::ignore = filter->mutable_typed_config()->PackFrom(tcp_proxy);
    return filter_chain;
  }

  // Builds a filter chain like buildFilterChain() whose TLS transport socket loads its certificate
  // over SDS from the given file.
  envoy::config::listener::v3::FilterChain buildSdsTlsFilterChain(const std::string& name,
                                                                  int direct_response_status,
                                                                  const std::string& sds_path) {
    envoy::config::listener::v3::FilterChain filter_chain =
        buildFilterChain(name, direct_response_status);
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    auto* secret_config =
        tls_context.mutable_common_tls_context()->add_tls_certificate_sds_secret_configs();
    secret_config->set_name("server_cert");
    auto* sds_config = secret_config->mutable_sds_config();
    sds_config->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
    sds_config->mutable_path_config_source()->set_path(sds_path);
    auto* transport_socket = filter_chain.mutable_transport_socket();
    transport_socket->set_name("envoy.transport_sockets.tls");
    std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);
    return filter_chain;
  }

  void
  sendFcdsResponse(const std::vector<envoy::config::listener::v3::FilterChain>& added_or_updated,
                   const std::vector<std::string>& removed, const std::string& version) {
    if (this->sotwOrDelta() == Grpc::SotwOrDelta::Delta ||
        this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedDelta) {
      auto response = createDeltaDiscoveryResponse(Config::TestTypeUrl::get().FilterChain,
                                                   added_or_updated, removed, version, {}, {});
      response.set_nonce(version);
      fcds_stream_->sendGrpcMessage(response);
    } else {
      envoy::service::discovery::v3::DiscoveryResponse response;
      response.set_version_info(version);
      response.set_type_url(Config::TestTypeUrl::get().FilterChain);
      response.set_nonce(version);
      for (const auto& filter_chain : added_or_updated) {
        std::ignore = response.add_resources()->PackFrom(filter_chain);
      }
      fcds_stream_->sendGrpcMessage(response);
    }
  }

  void sendFcdsResponse(const std::vector<envoy::config::listener::v3::FilterChain>& filter_chains,
                        const std::string& version) {
    sendFcdsResponse(filter_chains, {}, version);
  }

  // For chains that warm synchronously, the FCDS ACK is held until the coalesced TLS update
  // has been posted. update_success only records acceptance and can precede that post.
  AssertionResult waitForFcdsUpdate(const std::string& version) {
    auto wait_for_ack = [this, &version](auto request) -> AssertionResult {
      do {
        const auto result = fcds_stream_->waitForGrpcMessage(*dispatcher_, request);
        if (!result) {
          return result;
        }
      } while (request.response_nonce() != version);
      if (request.has_error_detail()) {
        return AssertionFailure() << request.DebugString();
      }
      return AssertionSuccess();
    };
    const auto result = (sotwOrDelta() == Grpc::SotwOrDelta::Delta ||
                         sotwOrDelta() == Grpc::SotwOrDelta::UnifiedDelta)
                            ? wait_for_ack(envoy::service::discovery::v3::DeltaDiscoveryRequest{})
                            : wait_for_ack(envoy::service::discovery::v3::DiscoveryRequest{});
    if (!result) {
      return result;
    }
    // An ACK guarantees the TLS update was posted, but workers may not have processed it yet.
    test_server_->waitForWorkerThreads();
    return AssertionSuccess();
  }

  // A matcher that selects the first filter chain for the connections to port 1, and the second
  // one for the other connections.
  static std::string matcherYaml(absl::string_view port_1_filter_chain,
                                 absl::string_view filter_chain) {
    return fmt::format(R"EOF(
        matcher_tree:
          input:
            name: port
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationPortInput
          exact_match_map:
            map:
              "1":
                action:
                  name: filter-chain-name
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: {}
        on_no_match:
          action:
            name: filter-chain-name
            typed_config:
              "@type": type.googleapis.com/google.protobuf.StringValue
              value: {}
      )EOF",
                       port_1_filter_chain, filter_chain);
  }

  // Runs the function on the main thread and waits for it.
  void runOnMainThread(std::function<void(Server::ListenerManager&)> function) {
    absl::Notification done;
    test_server_->server().dispatcher().post([this, &function, &done]() {
      function(test_server_->server().listenerManager());
      done.Notify();
    });
    done.WaitForNotification();
  }

  // Sends a request on the connection and checks the status of the response.
  void sendRequest(IntegrationCodecClient& codec_client, absl::string_view status = "200") {
    IntegrationStreamDecoderPtr response =
        codec_client.makeHeaderOnlyRequest(default_request_headers_);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ(status, response->headers().getStatusValue());
  }

  // In place address updates need fixed ports, so the tests cannot bind to port zero. On Linux, a
  // socket with reuse port holds each port until the test ends, so that no other process takes it,
  // and the listener shares the port, since it uses reuse port by default there.
  uint32_t freePort() {
#ifdef __linux__
    auto [address, socket] =
        Network::Test::bindFreeLoopbackPort(version_, Network::Socket::Type::Stream, true);
    port_sockets_.push_back(std::move(socket));
    return address->ip()->port();
#else
    return Network::Test::findOrCheckFreePort(Network::Test::getCanonicalLoopbackAddress(version_),
                                              Network::Socket::Type::Stream)
        ->ip()
        ->port();
#endif
  }

  // Adds an address with the IP of the listener address and the port to the listener.
  void addAddress(uint32_t port) {
    auto* socket_address =
        listener_config_.add_additional_addresses()->mutable_address()->mutable_socket_address();
    socket_address->set_address(listener_config_.address().socket_address().address());
    socket_address->set_port_value(port);
  }

  void testRemovalOfFcdsFilterChainDrain(bool release_idle, bool with_connection);

  // Updates a listener with inline and FCDS filter chains in place to drop its FCDS filter chain,
  // and checks that the connection on it gets a GOAWAY only with the drain notification and is
  // then closed.
  void testInPlaceUpdateOfListenerWithInlineAndFcdsFilterChains(bool connection_event_drain) {
    downstream_protocol_ = Http::CodecType::HTTP2;
    drain_strategy_ = Server::DrainStrategy::Immediate;
    setDrainTime(std::chrono::seconds(5 * TIMEOUT_FACTOR));
    matcher_yaml_ = matcherYaml("inline_filter_chain", "dynamic_filter_chain_1");
    on_server_init_function_ = [&]() {
      *listener_config_.add_filter_chains() = buildFilterChain("inline_filter_chain", 200);
      waitXdsStream();
      sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200)}, "1");
    };
    initialize();
    test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
    registerTestServerPorts({listener_name_});
    IntegrationCodecClientPtr dropped_codec_client = makeHttpConnection(lookupPort(listener_name_));
    sendRequest(*dropped_codec_client);

    TestUtility::loadFromYaml(matcherYaml("inline_filter_chain", "inline_filter_chain"),
                              *listener_config_.mutable_filter_chain_matcher());
    sendLdsResponse("2");
    test_server_->waitForCounter("listener_manager.lds.update_success", Eq(2));
    EXPECT_EQ(1, test_server_->counter("listener_manager.listener_in_place_updated")->value());
    sendRequest(*dropped_codec_client);
    EXPECT_EQ(connection_event_drain, dropped_codec_client->sawGoAway());
    ASSERT_TRUE(dropped_codec_client->waitForDisconnect());
    IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
    sendRequest(*codec_client);
    codec_client->close();
  }

  envoy::config::listener::v3::Listener listener_config_;
  envoy::config::listener::v3::Listener listener_config2_;
  bool two_listeners_{false};
  std::string listener_name_{"testing-listener-0"};
  // The sockets that hold the ports of freePort().
  std::vector<Network::SocketPtr> port_sockets_;
  // The filter chain matcher applied to the listener. Defaults to a single dynamic filter chain and
  // can be overridden before initialize() to reference several chains.
  std::string matcher_yaml_{R"EOF(
        matcher_tree:
          input:
            name: port
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationPortInput
          exact_match_map:
            map:
              "10000":
                action:
                  name: filter-chain-name
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: dynamic_filter_chain_1
        on_no_match:
          action:
            name: filter-chain-name
            typed_config:
              "@type": type.googleapis.com/google.protobuf.StringValue
              value: dynamic_filter_chain_1
      )EOF"};
  FakeHttpConnectionPtr lds_connection_;
  FakeHttpConnectionPtr fcds_connection_;
  FakeStreamPtr lds_stream_;
  FakeStreamPtr fcds_stream_;
};

INSTANTIATE_TEST_SUITE_P(IpVersionsAndGrpcTypes, ListenerFcdsIntegrationTest,
                         DELTA_SOTW_GRPC_CLIENT_INTEGRATION_PARAMS);

// Tests that the listener successfully warms using FCDS dynamic filter chains
// and performs in-place updates when the filter chain is modified.
TEST_P(ListenerFcdsIntegrationTest, BasicFcdsInPlaceUpdate) {
  on_server_init_function_ = [&]() {
    waitXdsStream();
    // Resolve warming by sending FCDS response with 200 direct response config.
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200)}, "1");
  };
  initialize();

  // Wait for the listener to be active and listening on workers.
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});

  // Verify dynamic filter chain serves HTTP 200 correctly.
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};
  IntegrationStreamDecoderPtr response = codec_client->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("fcds body", response->body());
  codec_client->close();

  // Perform in-place FCDS update modifying the direct response status code to 404!
  sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 404)}, "2");

  // Wait for FCDS acceptance and worker publication.
  ASSERT_TRUE(waitForFcdsUpdate("2"));
  // A new connection uses the updated chain without reconstructing the listener.
  IntegrationCodecClientPtr codec_client2 = makeHttpConnection(lookupPort(listener_name_));
  IntegrationStreamDecoderPtr response2 = codec_client2->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("404", response2->headers().getStatusValue());
  codec_client2->close();

  // Assert that the listener was NOT added or created again (meaning no reconstruction).
  // Total added must remain 1.
  EXPECT_EQ(1, test_server_->counter("listener_manager.listener_added")->value());
}

// A listener without an FCDS config source finds a filter chain that a local caller adds to the
// listener manager, serves its update, and closes new connections once the caller removes it.
TEST_P(ListenerFcdsIntegrationTest, ListenerServesLocalFilterChain) {
  // This runs on the main thread before the server receives the listener.
  on_server_ready_function_ = [this](IntegrationTestServer& server) {
    const absl::StatusOr<bool> added = server.server().listenerManager().addOrUpdateFilterChain(
        buildFilterChain("dynamic_filter_chain_1", 200));
    EXPECT_TRUE(added.ok() && *added);
  };
  on_server_init_function_ = [&]() {
    waitLdsStream();
    listener_config_.mutable_fcds_config()->clear_config_source();
    sendLdsResponse("1");
  };
  initialize();
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
  sendRequest(*codec_client);
  codec_client->close();

  runOnMainThread([this](Server::ListenerManager& listener_manager) {
    const absl::StatusOr<bool> updated =
        listener_manager.addOrUpdateFilterChain(buildFilterChain("dynamic_filter_chain_1", 404));
    EXPECT_TRUE(updated.ok() && *updated);
  });
  test_server_->waitForWorkerThreads();
  codec_client = makeHttpConnection(lookupPort(listener_name_));
  sendRequest(*codec_client, "404");
  codec_client->close();

  runOnMainThread([](Server::ListenerManager& listener_manager) {
    EXPECT_TRUE(listener_manager.removeFilterChain("dynamic_filter_chain_1"));
  });
  test_server_->waitForWorkerThreads();
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort(listener_name_));
  tcp_client->waitForDisconnect();
}

// A listener without an FCDS config source waits for a local caller to add its filter chain, so
// Envoy starts its workers only once the filter chain is added.
TEST_P(ListenerFcdsIntegrationTest, ListenerWaitsForLocalFilterChain) {
  on_server_init_function_ = [&]() {
    waitLdsStream();
    listener_config_.mutable_fcds_config()->clear_config_source();
    sendLdsResponse("1");
  };
  initialize();
  test_server_->waitForCounter("listener_manager.lds.update_success", Eq(1));
  runOnMainThread([](Server::ListenerManager& listener_manager) {
    EXPECT_FALSE(listener_manager.isWorkerStarted());
  });

  runOnMainThread([this](Server::ListenerManager& listener_manager) {
    const absl::StatusOr<bool> added =
        listener_manager.addOrUpdateFilterChain(buildFilterChain("dynamic_filter_chain_1", 200));
    EXPECT_TRUE(added.ok() && *added);
  });
  test_server_->waitForGauge("listener_manager.workers_started", Eq(1));
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
  sendRequest(*codec_client);
  codec_client->close();
}

// The workers drop the versions of a local filter chain that no listener uses while the main
// thread builds other filter chains, so the main thread deletes them.
TEST_P(ListenerFcdsIntegrationTest, UnusedLocalFilterChainIsDeletedOnTheMainThread) {
  on_server_ready_function_ = [this](IntegrationTestServer& server) {
    const absl::StatusOr<bool> added = server.server().listenerManager().addOrUpdateFilterChain(
        buildFilterChain("dynamic_filter_chain_1", 200));
    EXPECT_TRUE(added.ok() && *added);
  };
  on_server_init_function_ = [&]() {
    waitLdsStream();
    listener_config_.mutable_fcds_config()->clear_config_source();
    sendLdsResponse("1");
  };
  initialize();
  test_server_->waitForGauge("listener_manager.workers_started", Eq(1));

  for (const int status : {200, 404}) {
    runOnMainThread([this, status](Server::ListenerManager& listener_manager) {
      EXPECT_TRUE(listener_manager.addOrUpdateFilterChain(buildFilterChain("unused", status)).ok());
    });
  }
  runOnMainThread([this](Server::ListenerManager& listener_manager) {
    EXPECT_TRUE(listener_manager.removeFilterChain("unused"));
    EXPECT_TRUE(
        listener_manager.addOrUpdateFilterChain(buildFilterChain("other_unused", 200)).ok());
  });
  test_server_->waitForWorkerThreads();
}

// A filter chain that FCDS updates after startup loads the SDS secret of its TLS context before it
// serves, since its transport socket warms with the filter chain instead of the started server.
TEST_P(ListenerFcdsIntegrationTest, FcdsUpdateAfterStartupLoadsSdsSecret) {
  on_server_init_function_ = [&]() {
    waitXdsStream();
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200)}, "1");
  };
  initialize();
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
  sendRequest(*codec_client);
  codec_client->close();

  const std::string sds_path = TestEnvironment::writeStringToFileForTest(
      "fcds_server_cert.sds.yaml",
      fmt::format(R"EOF(
resources:
- "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.Secret
  name: server_cert
  tls_certificate:
    certificate_chain:
      filename: "{}"
    private_key:
      filename: "{}"
)EOF",
                  TestEnvironment::runfilesPath("test/config/integration/certs/servercert.pem"),
                  TestEnvironment::runfilesPath("test/config/integration/certs/serverkey.pem")));
  sendFcdsResponse({buildSdsTlsFilterChain("dynamic_filter_chain_1", 404, sds_path)}, "2");
  ASSERT_TRUE(waitForFcdsUpdate("2"));

  Network::UpstreamTransportSocketFactoryPtr tls_client_factory =
      Ssl::createClientSslTransportSocketFactory({}, context_manager_, *api_,
                                                 &server_factory_context_.serverScope());
  IntegrationCodecClientPtr tls_codec_client =
      makeHttpConnection(dispatcher_->createClientConnection(
          Ssl::getSslAddress(version_, lookupPort(listener_name_)),
          Network::Address::InstanceConstSharedPtr(),
          tls_client_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr));
  sendRequest(*tls_codec_client, "404");
  tls_codec_client->close();
}

// Tests that a single FCDS push warming several filter chains leaves every chain serving traffic,
// exercising the coalesced thread local update path for a batch of warmed chains.
TEST_P(ListenerFcdsIntegrationTest, FcdsBatchWarmsMultipleFilterChains) {
  const std::vector<std::string> chain_names{"dynamic_filter_chain_1", "dynamic_filter_chain_2",
                                             "dynamic_filter_chain_3", "dynamic_filter_chain_4"};
  matcher_yaml_ = R"EOF(
        matcher_tree:
          input:
            name: port
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationPortInput
          exact_match_map:
            map:
              "10001":
                action:
                  name: filter-chain-name
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: dynamic_filter_chain_2
              "10002":
                action:
                  name: filter-chain-name
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: dynamic_filter_chain_3
              "10003":
                action:
                  name: filter-chain-name
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: dynamic_filter_chain_4
        on_no_match:
          action:
            name: filter-chain-name
            typed_config:
              "@type": type.googleapis.com/google.protobuf.StringValue
              value: dynamic_filter_chain_1
      )EOF";

  on_server_init_function_ = [&]() {
    waitXdsStream();
    // Warm every referenced chain in a single FCDS response.
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200),
                      buildFilterChain("dynamic_filter_chain_2", 201),
                      buildFilterChain("dynamic_filter_chain_3", 202),
                      buildFilterChain("dynamic_filter_chain_4", 203)},
                     "1");
  };
  initialize();

  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});

  ASSERT_TRUE(waitForFcdsUpdate("1"));

  // Verify that every chain in the batch was accepted.
  for (const std::string& name : chain_names) {
    EXPECT_EQ(1, test_server_->counter(fmt::format("filter_chain_manager.{}.update_success", name))
                     ->value());
  }

  // The on_no_match chain serves live traffic.
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
  IntegrationStreamDecoderPtr response = codec_client->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  codec_client->close();

  // A second push updates every chain at once.
  sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 404),
                    buildFilterChain("dynamic_filter_chain_2", 211),
                    buildFilterChain("dynamic_filter_chain_3", 212),
                    buildFilterChain("dynamic_filter_chain_4", 213)},
                   "2");
  ASSERT_TRUE(waitForFcdsUpdate("2"));
  for (const std::string& name : chain_names) {
    EXPECT_EQ(2, test_server_->counter(fmt::format("filter_chain_manager.{}.update_success", name))
                     ->value());
  }

  IntegrationCodecClientPtr codec_client2 = makeHttpConnection(lookupPort(listener_name_));
  IntegrationStreamDecoderPtr response2 = codec_client2->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("404", response2->headers().getStatusValue());
  codec_client2->close();

  // The listener is updated in place rather than rebuilt.
  EXPECT_EQ(1, test_server_->counter("listener_manager.listener_added")->value());
}

TEST_P(ListenerFcdsIntegrationTest, TwoListenersSharedFilterChain) {
  two_listeners_ = true;
  on_server_init_function_ = [&]() {
    waitXdsStream({listener_config_, listener_config2_});
    // Resolve warming by sending FCDS response with 200 direct response config.
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200)}, "1");
  };
  initialize();

  // Wait for BOTH listeners to be active and listening.
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(2));
  registerTestServerPorts({listener_name_, "testing-listener-1"});

  // Verify both listeners serve HTTP 200 correctly.
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};

  IntegrationCodecClientPtr codec_client1 = makeHttpConnection(lookupPort(listener_name_));
  IntegrationStreamDecoderPtr response1 = codec_client1->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_EQ("200", response1->headers().getStatusValue());
  codec_client1->close();

  IntegrationCodecClientPtr codec_client2 = makeHttpConnection(lookupPort("testing-listener-1"));
  IntegrationStreamDecoderPtr response2 = codec_client2->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("200", response2->headers().getStatusValue());
  codec_client2->close();

  // Perform in-place FCDS update modifying the direct response status code to 404!
  sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 404)}, "2");

  // Wait for FCDS acceptance and worker publication.
  ASSERT_TRUE(waitForFcdsUpdate("2"));

  // Verify both listeners serve HTTP 404 correctly.
  IntegrationCodecClientPtr codec_client1_updated = makeHttpConnection(lookupPort(listener_name_));
  IntegrationStreamDecoderPtr response1_updated =
      codec_client1_updated->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response1_updated->waitForEndStream());
  EXPECT_EQ("404", response1_updated->headers().getStatusValue());
  codec_client1_updated->close();

  IntegrationCodecClientPtr codec_client2_updated =
      makeHttpConnection(lookupPort("testing-listener-1"));
  IntegrationStreamDecoderPtr response2_updated =
      codec_client2_updated->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response2_updated->waitForEndStream());
  EXPECT_EQ("404", response2_updated->headers().getStatusValue());
  codec_client2_updated->close();

  // Total listeners added must be 2.
  EXPECT_EQ(2, test_server_->counter("listener_manager.listener_added")->value());
}

TEST_P(ListenerFcdsIntegrationTest, FcdsFilterChainRemovalAndDraining) {
  // SotW gRPC subscriptions do not support dynamic resource deletion notifications
  // from empty discovery responses. Skip the test case for SotW runs.
  if (this->sotwOrDelta() == Grpc::SotwOrDelta::Sotw ||
      this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedSotw) {
    GTEST_SKIP();
  }

  // Use HTTP2 to test GOAWAY behavior.
  downstream_protocol_ = Http::CodecType::HTTP2;

  // Set a very short drain time so the test doesn't take long. The immediate strategy makes the
  // draining connection drain-close on the first response after the update; the default gradual
  // strategy would ramp that over the drain window instead.
  setDrainTime(std::chrono::seconds(5));
  drain_strategy_ = Server::DrainStrategy::Immediate;

  on_server_init_function_ = [&]() {
    waitXdsStream();
    // Resolve warming by sending FCDS response with 200 direct response config.
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200)}, "1");
  };
  initialize();

  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});

  // Make an active connection.
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};
  IntegrationStreamDecoderPtr response = codec_client->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  // Validate that the stat prefix for HCM listener stats is
  // "filter_chain.dynamic_filter_chain_1.http.fcds_test".
  test_server_->waitForCounter(
      "filter_chain.dynamic_filter_chain_1.http.fcds_test.downstream_rq_2xx", Ge(1));

  // Now perform in-place FCDS update removing the filter chain.
  // We send an empty list of filter chains, which means dynamic_filter_chain_1 is removed.
  sendFcdsResponse({}, {"dynamic_filter_chain_1"}, "2");

  // Wait for FCDS acceptance and worker publication.
  ASSERT_TRUE(waitForFcdsUpdate("2"));

  // Check that the filter chain is now in draining state!
  test_server_->waitForGauge("listener_manager.total_filter_chains_draining", Eq(1));

  // Make a second request on the same connection. This should trigger the GOAWAY frame.
  IntegrationStreamDecoderPtr response2 = codec_client->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("200", response2->headers().getStatusValue());

  // Verify that the client saw the GOAWAY frame!
  EXPECT_TRUE(codec_client->sawGoAway());

  // Wait for the client connection to be disconnected (which happens after GOAWAY is processed and
  // drain timer fires).
  ASSERT_TRUE(codec_client->waitForDisconnect());

  // Wait for the draining filter chain count to drop to 0.
  test_server_->waitForGauge("listener_manager.total_filter_chains_draining", Eq(0));

  // Try to connect after removal. We expect it to be rejected.
  IntegrationCodecClientPtr codec_client2 = makeRawHttpConnection(
      makeClientConnection(lookupPort(listener_name_)), std::nullopt, std::nullopt, false);

  // Wait for the no_filter_chain_match counter to increment.
  test_server_->waitForCounter(listenerStatPrefix("no_filter_chain_match"), Ge(1));

  // The connection should be closed.
  ASSERT_TRUE(codec_client2->waitForDisconnect(std::chrono::seconds(5)));
}

// Tests that removing a TCP Proxy filter chain via FCDS keeps the existing connection working while
// it drains, closes it once the drain sequence completes, and rejects new connections.
TEST_P(ListenerFcdsIntegrationTest, FcdsTcpFilterChainRemovalAndDraining) {
  // SotW gRPC subscriptions do not support dynamic resource deletion notifications
  // from empty discovery responses. Skip the test case for SotW runs.
  if (this->sotwOrDelta() == Grpc::SotwOrDelta::Sotw ||
      this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedSotw) {
    GTEST_SKIP();
  }

  // Set a very short drain time so the test doesn't take long.
  setDrainTime(std::chrono::seconds(5));

  on_server_init_function_ = [&]() {
    waitXdsStream();
    // Resolve warming by sending FCDS response with a tcp_proxy filter chain.
    sendFcdsResponse({buildTcpProxyFilterChain("dynamic_filter_chain_1", "cluster_0",
                                               /*check_drain_close=*/false)},
                     "1");
  };
  initialize();

  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});

  // Establish a connection and confirm the proxy path works in both directions.
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort(listener_name_));
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));
  ASSERT_TRUE(tcp_client->write("hello"));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));
  ASSERT_TRUE(fake_upstream_connection->write("world"));
  tcp_client->waitForData("world");

  // Now perform in-place FCDS update removing the filter chain.
  sendFcdsResponse({}, {"dynamic_filter_chain_1"}, "2");

  // Wait for FCDS acceptance and worker publication.
  ASSERT_TRUE(waitForFcdsUpdate("2"));

  // Check that the filter chain is now draining.
  test_server_->waitForGauge("listener_manager.total_filter_chains_draining", Eq(1));

  // The existing connection keeps working while its filter chain drains.
  tcp_client->clearData();
  ASSERT_TRUE(fake_upstream_connection->write("world2"));
  tcp_client->waitForData("world2");
  EXPECT_EQ("world2", tcp_client->data());

  // The connection is not drain-closed early because check_drain_close is not set.
  EXPECT_EQ(0, test_server_->counter("tcp.fcds_tcp.downstream_cx_drain_close")->value());

  // The connection is closed once the drain sequence completes.
  tcp_client->waitForDisconnect();

  // Wait for the draining filter chain count to drop to 0.
  test_server_->waitForGauge("listener_manager.total_filter_chains_draining", Eq(0));

  // Try to connect after removal. We expect it to be rejected.
  IntegrationTcpClientPtr tcp_client2 = makeTcpConnection(lookupPort(listener_name_));
  test_server_->waitForCounter(listenerStatPrefix("no_filter_chain_match"), Ge(1));
  tcp_client2->waitForDisconnect();
}

// Removes a tcp_proxy FCDS filter chain with a drain time much longer than the test. With
// release_idle, the filter chain is released once it has no connection left: at once when it has
// none, and when its last connection closes otherwise. Without it, the filter chain is held for the
// drain time. A connection on the removed filter chain keeps working either way.
void ListenerFcdsIntegrationTest::testRemovalOfFcdsFilterChainDrain(bool release_idle,
                                                                    bool with_connection) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.release_idle_draining_filter_chains",
                                    release_idle ? "true" : "false");
  setDrainTime(std::chrono::seconds(600));
  on_server_init_function_ = [&]() {
    waitXdsStream();
    sendFcdsResponse({buildTcpProxyFilterChain("dynamic_filter_chain_1", "cluster_0",
                                               /*check_drain_close=*/false)},
                     "1");
  };
  initialize();
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});

  IntegrationTcpClientPtr tcp_client;
  FakeRawConnectionPtr fake_upstream_connection;
  if (with_connection) {
    tcp_client = makeTcpConnection(lookupPort(listener_name_));
    ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));
    ASSERT_TRUE(tcp_client->write("hello"));
    ASSERT_TRUE(fake_upstream_connection->waitForData(5));
  }

  sendFcdsResponse({}, {"dynamic_filter_chain_1"}, "2");
  ASSERT_TRUE(waitForFcdsUpdate("2"));
  if (!with_connection && release_idle) {
    test_server_->waitForGauge("listener_manager.total_filter_chains_draining", Eq(0));
    return;
  }
  test_server_->waitForGauge("listener_manager.total_filter_chains_draining", Eq(1));

  if (with_connection) {
    // Outlast the first connection checks: the connection keeps working and holds the filter chain.
    timeSystem().advanceTimeWait(std::chrono::seconds(4));
    ASSERT_TRUE(fake_upstream_connection->write("world"));
    tcp_client->waitForData("world");
    EXPECT_EQ(1, test_server_->gauge("listener_manager.total_filter_chains_draining")->value());
    tcp_client->close();
    ASSERT_TRUE(fake_upstream_connection->waitForDisconnect());
    if (release_idle) {
      test_server_->waitForGauge("listener_manager.total_filter_chains_draining", Eq(0));
      return;
    }
  }
  timeSystem().advanceTimeWait(std::chrono::seconds(4));
  EXPECT_EQ(1, test_server_->gauge("listener_manager.total_filter_chains_draining")->value());
}

TEST_P(ListenerFcdsIntegrationTest, IdleRemovedFcdsFilterChainIsReleasedBeforeDrainTime) {
  if (this->sotwOrDelta() == Grpc::SotwOrDelta::Sotw ||
      this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedSotw) {
    GTEST_SKIP();
  }
  testRemovalOfFcdsFilterChainDrain(/*release_idle=*/true, /*with_connection=*/false);
}

TEST_P(ListenerFcdsIntegrationTest, BusyRemovedFcdsFilterChainIsReleasedWhenItsConnectionCloses) {
  if (this->sotwOrDelta() == Grpc::SotwOrDelta::Sotw ||
      this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedSotw) {
    GTEST_SKIP();
  }
  testRemovalOfFcdsFilterChainDrain(/*release_idle=*/true, /*with_connection=*/true);
}

TEST_P(ListenerFcdsIntegrationTest, IdleRemovedFcdsFilterChainKeepsDrainTimeWhenGuardDisabled) {
  if (this->sotwOrDelta() == Grpc::SotwOrDelta::Sotw ||
      this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedSotw) {
    GTEST_SKIP();
  }
  testRemovalOfFcdsFilterChainDrain(/*release_idle=*/false, /*with_connection=*/false);
}

TEST_P(ListenerFcdsIntegrationTest, BusyRemovedFcdsFilterChainKeepsDrainTimeWhenGuardDisabled) {
  if (this->sotwOrDelta() == Grpc::SotwOrDelta::Sotw ||
      this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedSotw) {
    GTEST_SKIP();
  }
  testRemovalOfFcdsFilterChainDrain(/*release_idle=*/false, /*with_connection=*/true);
}

// Tests that with check_drain_close enabled, removing a tcp_proxy filter chain via FCDS closes
// the existing connection using the per-connection drain notification.
TEST_P(ListenerFcdsIntegrationTest, FcdsTcpFilterChainGracefulDrainClose) {
  // SotW gRPC subscriptions do not support dynamic resource deletion notifications
  // from empty discovery responses. Skip the test case for SotW runs.
  if (this->sotwOrDelta() == Grpc::SotwOrDelta::Sotw ||
      this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedSotw) {
    GTEST_SKIP();
  }

  // Set a very short drain time so the test doesn't take long. The immediate strategy makes the
  // draining connection drain-close at the first opportunity; the default gradual strategy would
  // ramp that over the drain window instead.
  setDrainTime(std::chrono::seconds(5));
  drain_strategy_ = Server::DrainStrategy::Immediate;

  on_server_init_function_ = [&]() {
    waitXdsStream();
    // Resolve warming by sending FCDS response with a tcp_proxy filter chain.
    sendFcdsResponse({buildTcpProxyFilterChain("dynamic_filter_chain_1", "cluster_0",
                                               /*check_drain_close=*/true)},
                     "1");
  };
  initialize();

  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});

  // Establish a connection and confirm the proxy path works.
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort(listener_name_));
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));
  ASSERT_TRUE(tcp_client->write("hello"));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));

  // Now perform in-place FCDS update removing the filter chain.
  sendFcdsResponse({}, {"dynamic_filter_chain_1"}, "2");
  ASSERT_TRUE(waitForFcdsUpdate("2"));
  test_server_->waitForGauge("listener_manager.total_filter_chains_draining", Eq(1));

  // Upstream data on the draining connection triggers the per-connection drain close.
  ASSERT_TRUE(fake_upstream_connection->write("world"));

  // The pending data is flushed to the client before the connection is drain-closed.
  tcp_client->waitForData("world");
  EXPECT_EQ("world", tcp_client->data());
  tcp_client->waitForDisconnect();

  // Confirm the drain-close path was taken.
  test_server_->waitForCounter("tcp.fcds_tcp.downstream_cx_drain_close", Ge(1));

  // Wait for the draining filter chain count to drop to 0.
  test_server_->waitForGauge("listener_manager.total_filter_chains_draining", Eq(0));
}

// Tests that FCDS update failure during warming completes LDS warming
// and new connections are rejected because there are no filter chains.
TEST_P(ListenerFcdsIntegrationTest, FcdsUpdateFailureAndLdsUnwarming) {
  on_server_init_function_ = [&]() {
    waitXdsStream();
    // Resolve warming by sending FCDS response with invalid filter chain.
    // This should cause validation failure and trigger onConfigUpdateFailed.
    sendFcdsResponse({buildInvalidFilterChain("dynamic_filter_chain_1")}, "1");
  };
  initialize();

  // Wait for the listener to be created. It should succeed despite FCDS failure
  // because FCDS ready() is called on failure.
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});

  // Try to connect. We expect it to be rejected because there are no filter chains.
  IntegrationCodecClientPtr codec_client = makeRawHttpConnection(
      makeClientConnection(lookupPort(listener_name_)), std::nullopt, std::nullopt, false);

  // Wait for the no_filter_chain_match counter to increment.
  test_server_->waitForCounter(listenerStatPrefix("no_filter_chain_match"), Ge(1));

  // The connection should be closed.
  ASSERT_TRUE(codec_client->waitForDisconnect(std::chrono::seconds(5)));
}

// Tests that adding, removing, and then re-adding the same filter chain
// results in a working listener.
TEST_P(ListenerFcdsIntegrationTest, FcdsAddRemoveAdd) {
  // SotW gRPC subscriptions do not support dynamic resource deletion notifications
  // from empty discovery responses. Skip the test case for SotW runs.
  if (this->sotwOrDelta() == Grpc::SotwOrDelta::Sotw ||
      this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedSotw) {
    GTEST_SKIP();
  }

  on_server_init_function_ = [&]() {
    waitXdsStream();
    // 1. Add filter chain.
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200)}, "1");
  };
  initialize();

  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});

  // Verify connection works.
  {
    IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
    Http::TestRequestHeaderMapImpl request_headers{
        {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};
    IntegrationStreamDecoderPtr response = codec_client->makeHeaderOnlyRequest(request_headers);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
    codec_client->close();
  }

  // 2. Remove filter chain.
  sendFcdsResponse({}, {"dynamic_filter_chain_1"}, "2");

  // Wait for update.
  ASSERT_TRUE(waitForFcdsUpdate("2"));

  // Verify connection is rejected.
  {
    IntegrationCodecClientPtr codec_client = makeRawHttpConnection(
        makeClientConnection(lookupPort(listener_name_)), std::nullopt, std::nullopt, false);
    test_server_->waitForCounter(listenerStatPrefix("no_filter_chain_match"), Ge(1));
    ASSERT_TRUE(codec_client->waitForDisconnect(std::chrono::seconds(5)));
  }

  // 3. Add the same filter chain again.
  sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200)}, "3");

  // Wait for update.
  ASSERT_TRUE(waitForFcdsUpdate("3"));

  // Verify connection works again.
  {
    IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
    Http::TestRequestHeaderMapImpl request_headers{
        {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};
    IntegrationStreamDecoderPtr response = codec_client->makeHeaderOnlyRequest(request_headers);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
    codec_client->close();
  }
}

// Tests that a full listener update via LDS preserves existing warmed FCDS subscriptions.
TEST_P(ListenerFcdsIntegrationTest, LdsUpdateWithFcds) {
  on_server_init_function_ = [&]() {
    waitXdsStream();
    // Resolve warming by sending FCDS response with 200 direct response config.
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200)}, "1");
  };
  initialize();

  // Wait for the listener to be active and listening on workers.
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});

  // Verify dynamic filter chain serves HTTP 200 correctly.
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};
  IntegrationStreamDecoderPtr response = codec_client->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("fcds body", response->body());
  codec_client->close();

  // Perform LDS update by adding a new field (e.g. metadata) to trigger listener update.
  auto* metadata = listener_config_.mutable_metadata();
  (*metadata->mutable_filter_metadata())["envoy.lb"].mutable_fields()->insert(
      {"some_key", ValueUtil::stringValue("some_value")});

  // Send the updated LDS response.
  sendLdsResponse({listener_config_}, "2");

  // Wait for LDS update success.
  test_server_->waitForCounter("listener_manager.lds.update_success", Ge(2));

  // The listener is updated. Since the metadata changed, this causes a full listener update.
  // We expect a new listener created and old one destroyed.
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(2));
  test_server_->waitForCounter("listener_manager.listener_modified", Eq(1));
  EXPECT_EQ(1, test_server_->counter("listener_manager.listener_added")->value());

  // Verify dynamic filter chain STILL serves HTTP 200 correctly after LDS update!
  IntegrationCodecClientPtr codec_client2 = makeHttpConnection(lookupPort(listener_name_));
  IntegrationStreamDecoderPtr response2 = codec_client2->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("200", response2->headers().getStatusValue());
  EXPECT_EQ("fcds body", response2->body());
  codec_client2->close();
}

TEST_P(ListenerFcdsIntegrationTest, LdsRemovalWithSharedFcds) {
  // Use HTTP2 to test GOAWAY behavior.
  downstream_protocol_ = Http::CodecType::HTTP2;

  // Set a very short drain time so the test doesn't take long.
  setDrainTime(std::chrono::seconds(2));

  two_listeners_ = true;
  on_server_init_function_ = [&]() {
    waitXdsStream({listener_config_, listener_config2_});
    // Resolve warming by sending FCDS response with 200 direct response config.
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200)}, "1");
  };
  initialize();

  // Wait for BOTH listeners to be active and listening.
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(2));
  registerTestServerPorts({listener_name_, "testing-listener-1"});

  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};

  // Establish connection to Listener A (listener_name_).
  IntegrationCodecClientPtr codec_client_a = makeHttpConnection(lookupPort(listener_name_));
  IntegrationStreamDecoderPtr response_a = codec_client_a->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response_a->waitForEndStream());
  EXPECT_EQ("200", response_a->headers().getStatusValue());

  // Establish connection to Listener B (testing-listener-1).
  IntegrationCodecClientPtr codec_client_b = makeHttpConnection(lookupPort("testing-listener-1"));
  IntegrationStreamDecoderPtr response_b = codec_client_b->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response_b->waitForEndStream());
  EXPECT_EQ("200", response_b->headers().getStatusValue());

  const bool is_delta = (this->sotwOrDelta() == Grpc::SotwOrDelta::Delta ||
                         this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedDelta);

  // Perform LDS update removing Listener A (listener_name_).
  if (is_delta) {
    sendLdsResponse({}, {listener_config_.name()}, "2");
  } else {
    sendLdsResponse({listener_config2_}, {}, "2");
  }

  // Wait for LDS update success.
  test_server_->waitForCounter("listener_manager.lds.update_success", Ge(2));

  // In both SotW and Delta, only Listener A is removed (or omitted).
  // Listener B is untouched. In SotW the listener manager blocks its identical config, and in Delta
  // the update does not name it.
  // So only Listener A goes to draining.
  test_server_->waitForGauge("listener_manager.total_listeners_draining", Eq(1));

  // Make a second request on Listener A's connection.
  // Without the fix, this request should succeed and we should NOT see GOAWAY
  // because the FCDS filter chain's shared context is not set to draining.
  IntegrationStreamDecoderPtr response_a2 = codec_client_a->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response_a2->waitForEndStream());
  EXPECT_EQ("200", response_a2->headers().getStatusValue());
  EXPECT_FALSE(codec_client_a->sawGoAway());

  // Eventually, after 2s drain timeout, the listener is destroyed and connection is closed.
  // We wait up to 10s to be safe.
  ASSERT_TRUE(codec_client_a->waitForDisconnect(std::chrono::seconds(10)));

  // Make a second request on Listener B's connection.
  IntegrationStreamDecoderPtr response_b2 = codec_client_b->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response_b2->waitForEndStream());
  EXPECT_EQ("200", response_b2->headers().getStatusValue());
  EXPECT_FALSE(codec_client_b->sawGoAway());

  // Wait for draining listeners to drop to 0.
  test_server_->waitForGauge("listener_manager.total_listeners_draining", Eq(0));

  // Connection B must still be connected.
  EXPECT_TRUE(codec_client_b->connected());

  if (codec_client_b->connected()) {
    codec_client_b->close();
  }
}

// An in place update that drops an FCDS filter chain drains the connections of the listener on it,
// but not those of the other listeners that use it.
TEST_P(ListenerFcdsIntegrationTest, InPlaceUpdateDrainsDroppedFcdsFilterChain) {
  downstream_protocol_ = Http::CodecType::HTTP2;
  drain_strategy_ = Server::DrainStrategy::Immediate;
  setDrainTime(std::chrono::seconds(5 * TIMEOUT_FACTOR));
  two_listeners_ = true;
  matcher_yaml_ = matcherYaml("dynamic_filter_chain_2", "dynamic_filter_chain_1");
  on_server_init_function_ = [&]() {
    waitXdsStream({listener_config_, listener_config2_});
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200),
                      buildFilterChain("dynamic_filter_chain_2", 200)},
                     "1");
  };
  initialize();
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(2));
  registerTestServerPorts({listener_name_, "testing-listener-1"});
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
  sendRequest(*codec_client);
  IntegrationCodecClientPtr other_codec_client =
      makeHttpConnection(lookupPort("testing-listener-1"));
  sendRequest(*other_codec_client);

  TestUtility::loadFromYaml(matcherYaml("dynamic_filter_chain_2", "dynamic_filter_chain_2"),
                            *listener_config_.mutable_filter_chain_matcher());
  sendLdsResponse({listener_config_, listener_config2_}, "2");
  test_server_->waitForCounter("listener_manager.lds.update_success", Eq(2));
  EXPECT_EQ(1, test_server_->counter("listener_manager.listener_in_place_updated")->value());
  sendRequest(*codec_client);
  EXPECT_TRUE(codec_client->sawGoAway());
  ASSERT_TRUE(codec_client->waitForDisconnect());
  test_server_->waitForGauge("listener_manager.total_filter_chains_draining", Eq(0));
  sendRequest(*other_codec_client);
  EXPECT_FALSE(other_codec_client->sawGoAway());
  other_codec_client->close();
}

// An in place update of a listener whose filter chains all come from FCDS keeps the connections on
// the FCDS filter chains that it keeps.
TEST_P(ListenerFcdsIntegrationTest, InPlaceUpdateKeepsFcdsFilterChainConnections) {
  downstream_protocol_ = Http::CodecType::HTTP2;
  setDrainTime(std::chrono::seconds(2 * TIMEOUT_FACTOR));
  matcher_yaml_ = matcherYaml("dynamic_filter_chain_2", "dynamic_filter_chain_1");
  on_server_init_function_ = [&]() {
    waitXdsStream();
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200),
                      buildFilterChain("dynamic_filter_chain_2", 200)},
                     "1");
  };
  initialize();
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
  sendRequest(*codec_client);

  TestUtility::loadFromYaml(matcherYaml("dynamic_filter_chain_1", "dynamic_filter_chain_1"),
                            *listener_config_.mutable_filter_chain_matcher());
  sendLdsResponse("2");
  test_server_->waitForCounter("listener_manager.listener_in_place_updated", Eq(1));
  // The update is applied, so the drain of the dropped filter chain has started.
  test_server_->waitForCounter("listener_manager.lds.update_success", Eq(2));
  test_server_->waitForGauge("listener_manager.total_filter_chains_draining", Eq(0));
  sendRequest(*codec_client);
  EXPECT_FALSE(codec_client->sawGoAway());
  codec_client->close();
}

// Without the runtime guard of the in place address updates, an update of a listener whose filter
// chains all come from FCDS drains the entire listener, also when it only changes the filter chain
// matcher.
TEST_P(ListenerFcdsIntegrationTest, MatcherUpdateWithInPlaceAddressUpdateDisabled) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.listener_in_place_address_update",
                                    "false");
  downstream_protocol_ = Http::CodecType::HTTP2;
  drain_strategy_ = Server::DrainStrategy::Immediate;
  setDrainTime(std::chrono::seconds(2 * TIMEOUT_FACTOR));
  matcher_yaml_ = matcherYaml("dynamic_filter_chain_2", "dynamic_filter_chain_1");
  on_server_init_function_ = [&]() {
    waitXdsStream();
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200),
                      buildFilterChain("dynamic_filter_chain_2", 200)},
                     "1");
  };
  initialize();
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
  sendRequest(*codec_client);

  TestUtility::loadFromYaml(matcherYaml("dynamic_filter_chain_1", "dynamic_filter_chain_1"),
                            *listener_config_.mutable_filter_chain_matcher());
  sendLdsResponse("2");
  test_server_->waitForCounter("listener_manager.lds.update_success", Eq(2));
  EXPECT_EQ(0, test_server_->counter("listener_manager.listener_in_place_updated")->value());
  sendRequest(*codec_client);
  EXPECT_TRUE(codec_client->sawGoAway());
  ASSERT_TRUE(codec_client->waitForDisconnect());
}

// With the drain notification, an in place update of a listener with inline and FCDS filter chains
// drains the connections on the FCDS filter chain that it drops.
TEST_P(ListenerFcdsIntegrationTest,
       InPlaceUpdateDrainsDroppedFcdsFilterChainWithInlineFilterChain) {
  testInPlaceUpdateOfListenerWithInlineAndFcdsFilterChains(true);
}

// Without the drain notification, an in place update of a listener with inline and FCDS filter
// chains closes the connections on the FCDS filter chain that it drops once the drain completes.
TEST_P(ListenerFcdsIntegrationTest, InPlaceUpdateWithConnectionEventDrainDisabled) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.use_connection_event_drain",
                                    "false");
  testInPlaceUpdateOfListenerWithInlineAndFcdsFilterChains(false);
}

// The drain of an in place update that dropped two FCDS filter chains only closes the connections
// of the one that a later update does not use again.
TEST_P(ListenerFcdsIntegrationTest, InPlaceUpdateKeepsReaddedFcdsFilterChainConnections) {
  downstream_protocol_ = Http::CodecType::HTTP2;
  setDrainTime(std::chrono::seconds(5 * TIMEOUT_FACTOR));
  matcher_yaml_ = matcherYaml("dynamic_filter_chain_1", "dynamic_filter_chain_2");
  on_server_init_function_ = [&]() {
    waitXdsStream();
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200),
                      buildFilterChain("dynamic_filter_chain_2", 200)},
                     "1");
  };
  initialize();
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});
  IntegrationCodecClientPtr dropped_codec_client = makeHttpConnection(lookupPort(listener_name_));
  sendRequest(*dropped_codec_client);

  // The first update drops both filter chains, and the second one uses the first filter chain
  // again.
  TestUtility::loadFromYaml(matcherYaml("dynamic_filter_chain_3", "dynamic_filter_chain_3"),
                            *listener_config_.mutable_filter_chain_matcher());
  sendLdsResponse("2");
  test_server_->waitForGauge("listener_manager.total_listeners_warming", Eq(1));
  sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200),
                    buildFilterChain("dynamic_filter_chain_2", 200),
                    buildFilterChain("dynamic_filter_chain_3", 200)},
                   "2");
  test_server_->waitForGauge("listener_manager.total_listeners_warming", Eq(0));
  EXPECT_EQ(2, test_server_->gauge("listener_manager.total_filter_chains_draining")->value());
  TestUtility::loadFromYaml(matcherYaml("dynamic_filter_chain_3", "dynamic_filter_chain_1"),
                            *listener_config_.mutable_filter_chain_matcher());
  sendLdsResponse("3");
  test_server_->waitForCounter("listener_manager.lds.update_success", Eq(3));
  EXPECT_EQ(1, test_server_->gauge("listener_manager.total_filter_chains_draining")->value());
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
  sendRequest(*codec_client);

  ASSERT_TRUE(dropped_codec_client->waitForDisconnect());
  test_server_->waitForGauge("listener_manager.total_filter_chains_draining", Eq(0));
  sendRequest(*codec_client);
  EXPECT_FALSE(codec_client->sawGoAway());
  codec_client->close();
}

// An update that replaces an address of a listener whose filter chains all come from FCDS keeps the
// connections of the other address, and the FCDS filter chains stay attached and serve the added
// address.
TEST_P(ListenerFcdsIntegrationTest, InPlaceAddressUpdateKeepsFcdsFilterChainConnections) {
#ifdef WIN32
  GTEST_SKIP() << "Envoy always uses ExactBalance at WIN32.";
#endif
  downstream_protocol_ = Http::CodecType::HTTP2;
  setDrainTime(std::chrono::seconds(5 * TIMEOUT_FACTOR));
  on_server_init_function_ = [&]() {
    const uint32_t port1 = freePort();
    listener_config_.mutable_address()->mutable_socket_address()->set_port_value(port1);
    uint32_t port2;
    do {
      port2 = freePort();
    } while (port2 == port1);
    addAddress(port2);
    waitXdsStream();
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200)}, "1");
  };
  initialize();
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({"address1", "address2"});
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort("address1"));
  sendRequest(*codec_client);
  IntegrationCodecClientPtr removed_codec_client = makeHttpConnection(lookupPort("address2"));
  sendRequest(*removed_codec_client);

  const uint32_t port = freePort();
  listener_config_.mutable_additional_addresses(0)
      ->mutable_address()
      ->mutable_socket_address()
      ->set_port_value(port);
  sendLdsResponse("2");
  test_server_->waitForCounter("listener_manager.listener_in_place_updated", Eq(1));
  test_server_->waitForCounter("listener_manager.listener_create_success", Eq(2));
  IntegrationCodecClientPtr added_codec_client = makeHttpConnection(port);
  sendRequest(*added_codec_client);
  added_codec_client->close();
  ASSERT_TRUE(removed_codec_client->waitForDisconnect());
  test_server_->waitForGauge("listener_manager.total_listener_addresses_draining", Eq(0));
  sendRequest(*codec_client);
  EXPECT_FALSE(codec_client->sawGoAway());
  codec_client->close();

  sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 404)}, "2");
  ASSERT_TRUE(waitForFcdsUpdate("2"));
  IntegrationCodecClientPtr updated_codec_client = makeHttpConnection(port);
  sendRequest(*updated_codec_client, "404");
  updated_codec_client->close();
}

// An address update that replaces a warming address update keeps the connections of the kept
// address once it warms, and serves the addresses that both updates add.
TEST_P(ListenerFcdsIntegrationTest, InPlaceAddressUpdateReplacesWarmingUpdate) {
#ifdef WIN32
  GTEST_SKIP() << "Envoy always uses ExactBalance at WIN32.";
#endif
  downstream_protocol_ = Http::CodecType::HTTP2;
  drain_strategy_ = Server::DrainStrategy::Immediate;
  on_server_init_function_ = [&]() {
    listener_config_.mutable_address()->mutable_socket_address()->set_port_value(freePort());
    waitXdsStream();
    sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200)}, "1");
  };
  initialize();
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
  sendRequest(*codec_client);

  // The first update waits for a filter chain that FCDS has not sent yet.
  std::vector<uint32_t> added_ports;
  const auto add_address = [this, &added_ports]() {
    uint32_t port;
    do {
      port = freePort();
    } while (std::find(added_ports.begin(), added_ports.end(), port) != added_ports.end());
    added_ports.push_back(port);
    addAddress(port);
  };
  add_address();
  TestUtility::loadFromYaml(matcherYaml("dynamic_filter_chain_2", "dynamic_filter_chain_1"),
                            *listener_config_.mutable_filter_chain_matcher());
  sendLdsResponse("2");
  test_server_->waitForGauge("listener_manager.total_listeners_warming", Eq(1));
  add_address();
  sendLdsResponse("3");
  test_server_->waitForCounter("listener_manager.lds.update_success", Eq(3));
  EXPECT_EQ(2, test_server_->counter("listener_manager.listener_in_place_updated")->value());
  EXPECT_EQ(1, test_server_->gauge("listener_manager.total_listeners_warming")->value());

  sendFcdsResponse({buildFilterChain("dynamic_filter_chain_1", 200),
                    buildFilterChain("dynamic_filter_chain_2", 200)},
                   "2");
  test_server_->waitForGauge("listener_manager.total_listeners_warming", Eq(0));
  test_server_->waitForCounter("listener_manager.listener_create_success", Eq(2));
  for (uint32_t port : added_ports) {
    IntegrationCodecClientPtr added_codec_client = makeHttpConnection(port);
    sendRequest(*added_codec_client);
    added_codec_client->close();
  }
  sendRequest(*codec_client);
  EXPECT_FALSE(codec_client->sawGoAway());
  codec_client->close();
}

// Verifies that /config_dump exposes FCDS filter chains (including resource, name_regex, mask
// filtering, redaction of sensitive fields, and update failure diagnostics).
TEST_P(ListenerFcdsIntegrationTest, FcdsConfigDump) {
  DISABLE_IF_ADMIN_DISABLED;
  matcher_yaml_ = matcherYaml("dynamic_filter_chain_2", "dynamic_filter_chain_1");

  // Build dynamic_filter_chain_1 with an inline TLS private key to verify secret redaction.
  envoy::config::listener::v3::FilterChain tls_chain =
      buildFilterChain("dynamic_filter_chain_1", 200);
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  auto* tls_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
  tls_cert->mutable_certificate_chain()->set_inline_string(TestEnvironment::readFileToStringForTest(
      TestEnvironment::runfilesPath("test/config/integration/certs/servercert.pem")));
  tls_cert->mutable_private_key()->set_inline_string(TestEnvironment::readFileToStringForTest(
      TestEnvironment::runfilesPath("test/config/integration/certs/serverkey.pem")));
  auto* transport_socket = tls_chain.mutable_transport_socket();
  transport_socket->set_name("envoy.transport_sockets.tls");
  std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);

  on_server_init_function_ = [&]() {
    waitXdsStream();
    sendFcdsResponse({tls_chain, buildFilterChain("dynamic_filter_chain_2", 201)}, "1");
  };
  initialize();

  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  ASSERT_TRUE(waitForFcdsUpdate("1"));

  auto fetch_config_dump = [this](const std::string& path) {
    auto response = IntegrationUtil::makeSingleRequest(test_server_->adminAddress(), "GET", path,
                                                       "", Http::CodecType::HTTP1);
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
    envoy::admin::v3::ConfigDump config_dump;
    TestUtility::loadFromJson(response->body(), config_dump);
    return config_dump;
  };

  // Full /config_dump includes FcdsConfigDump with both active filter chains and redacts secrets.
  {
    const auto config_dump = fetch_config_dump("/config_dump");
    bool found_fcds = false;
    for (const auto& cfg : config_dump.configs()) {
      if (cfg.Is<envoy::admin::v3::FcdsConfigDump>()) {
        found_fcds = true;
        envoy::admin::v3::FcdsConfigDump fcds_dump;
        ASSERT_TRUE(cfg.UnpackTo(&fcds_dump));
        EXPECT_EQ(fcds_dump.dynamic_active_filter_chains_size(), 2);
        EXPECT_EQ(fcds_dump.dynamic_warming_filter_chains_size(), 0);
        for (const auto& entry : fcds_dump.dynamic_active_filter_chains()) {
          EXPECT_EQ(entry.version_info(), "1");
          EXPECT_TRUE(entry.has_last_updated());
          envoy::config::listener::v3::FilterChain unpacked_chain;
          ASSERT_TRUE(entry.filter_chain().UnpackTo(&unpacked_chain));
          EXPECT_EQ(unpacked_chain.name(), entry.name());
          if (entry.name() == "dynamic_filter_chain_1") {
            envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext dumped_tls;
            ASSERT_TRUE(unpacked_chain.transport_socket().typed_config().UnpackTo(&dumped_tls));
            ASSERT_EQ(dumped_tls.common_tls_context().tls_certificates_size(), 1);
            EXPECT_EQ(
                dumped_tls.common_tls_context().tls_certificates(0).private_key().inline_string(),
                "[redacted]");
          }
        }
      }
    }
    EXPECT_TRUE(found_fcds);
  }

  // Filtering by ?resource=dynamic_active_filter_chains&name_regex=.*_2 returns only chain 2.
  {
    const auto config_dump =
        fetch_config_dump("/config_dump?resource=dynamic_active_filter_chains&name_regex=.*_2");
    ASSERT_EQ(config_dump.configs_size(), 1);
    envoy::admin::v3::FcdsConfigDump::DynamicFilterChain entry;
    ASSERT_TRUE(config_dump.configs(0).UnpackTo(&entry));
    EXPECT_EQ(entry.name(), "dynamic_filter_chain_2");
    EXPECT_EQ(entry.version_info(), "1");
  }

  // Filtering with ?mask trims both outer DynamicFilterChain and inner FilterChain Any fields.
  {
    const auto config_dump =
        fetch_config_dump("/config_dump?resource=dynamic_active_filter_chains&name_regex=.*_2"
                          "&mask=name,version_info,filter_chain.name");
    ASSERT_EQ(config_dump.configs_size(), 1);
    envoy::admin::v3::FcdsConfigDump::DynamicFilterChain entry;
    ASSERT_TRUE(config_dump.configs(0).UnpackTo(&entry));
    EXPECT_EQ(entry.name(), "dynamic_filter_chain_2");
    EXPECT_EQ(entry.version_info(), "1");
    EXPECT_FALSE(entry.has_last_updated());
    envoy::config::listener::v3::FilterChain unpacked_chain;
    ASSERT_TRUE(entry.filter_chain().UnpackTo(&unpacked_chain));
    EXPECT_EQ(unpacked_chain.name(), "dynamic_filter_chain_2");
    EXPECT_EQ(unpacked_chain.filters_size(), 0);
  }

  // A rejected FCDS update preserves the active chain in /config_dump.
  sendFcdsResponse({buildInvalidFilterChain("dynamic_filter_chain_1"),
                    buildFilterChain("dynamic_filter_chain_2", 201)},
                   "2");
  test_server_->waitForCounter("filter_chain_manager.dynamic_filter_chain_1.update_rejected",
                               Ge(1));
  {
    const auto config_dump =
        fetch_config_dump("/config_dump?resource=dynamic_active_filter_chains&name_regex=.*_1");
    ASSERT_EQ(config_dump.configs_size(), 1);
    envoy::admin::v3::FcdsConfigDump::DynamicFilterChain entry;
    ASSERT_TRUE(config_dump.configs(0).UnpackTo(&entry));
    EXPECT_EQ(entry.name(), "dynamic_filter_chain_1");
    EXPECT_EQ(entry.version_info(), "1");
  }
}

class ListenerFcdsRdsIntegrationTest : public ListenerFcdsIntegrationTest {
public:
  ~ListenerFcdsRdsIntegrationTest() override {
    if (rds_connection_ != nullptr) {
      AssertionResult result = rds_connection_->close();
      RELEASE_ASSERT(result, result.message());
      result = rds_connection_->waitForDisconnect();
      RELEASE_ASSERT(result, result.message());
      rds_connection_.reset();
    }
  }

  void createUpstreams() override {
    ListenerFcdsIntegrationTest::createUpstreams();
    // Create the RDS upstream (fake_upstreams_[3]).
    addFakeUpstream(Http::CodecType::HTTP2);
  }

  FakeUpstream& getRdsFakeUpstream() const { return *fake_upstreams_[3]; }

  void initialize() override {
    defer_listener_finalization_ = true;
    setUpstreamCount(1);

    addFcdsCluster("fcds_cluster");
    use_lds_ = false;

    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* lds_cluster = bootstrap.mutable_static_resources()->add_clusters();
      lds_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      lds_cluster->set_name("lds_cluster");
      ConfigHelper::setHttp2(*lds_cluster);
    });

    // Setup dynamic LDS config.
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      const bool is_delta = (this->sotwOrDelta() == Grpc::SotwOrDelta::Delta ||
                             this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedDelta);
      auto* ads_config = bootstrap.mutable_dynamic_resources()->mutable_ads_config();
      ads_config->set_api_type(is_delta ? envoy::config::core::v3::ApiConfigSource::DELTA_GRPC
                                        : envoy::config::core::v3::ApiConfigSource::GRPC);
      auto* grpc_service = ads_config->add_grpc_services();
      setGrpcService(*grpc_service, "fcds_cluster", getFcdsFakeUpstream().localAddress());

      listener_config_.Swap(bootstrap.mutable_static_resources()->mutable_listeners(0));
      listener_config_.set_name(listener_name_);

      // Setup dynamic FCDS config on the listener template via ADS.
      auto* fcds_config = listener_config_.mutable_fcds_config();
      fcds_config->mutable_config_source()->mutable_ads();

      // Add a dynamic filter chain reference.
      listener_config_.mutable_filter_chains()->Clear();

      TestUtility::loadFromYaml(matcher_yaml_, *listener_config_.mutable_filter_chain_matcher());

      if (two_listeners_) {
        listener_config2_ = listener_config_;
        listener_config2_.set_name("testing-listener-1");
      }

      bootstrap.mutable_static_resources()->mutable_listeners()->Clear();
      auto* lds_config_source = bootstrap.mutable_dynamic_resources()->mutable_lds_config();
      lds_config_source->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
      auto* lds_api_config_source = lds_config_source->mutable_api_config_source();
      lds_api_config_source->set_api_type(is_delta
                                              ? envoy::config::core::v3::ApiConfigSource::DELTA_GRPC
                                              : envoy::config::core::v3::ApiConfigSource::GRPC);
      lds_api_config_source->set_transport_api_version(envoy::config::core::v3::ApiVersion::V3);
      auto* lds_grpc_service = lds_api_config_source->add_grpc_services();
      setGrpcService(*lds_grpc_service, "lds_cluster", getLdsFakeUpstream().localAddress());
    });

    // Add RDS cluster.
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* rds_cluster = bootstrap.mutable_static_resources()->add_clusters();
      rds_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      rds_cluster->set_name("rds_cluster");
      ConfigHelper::setHttp2(*rds_cluster);
    });

    HttpIntegrationTest::initialize();
  }

  void waitRdsStream() {
    auto& rds_upstream = getRdsFakeUpstream();
    AssertionResult result = rds_upstream.waitForHttpConnection(*dispatcher_, rds_connection_);
    RELEASE_ASSERT(result, result.message());
    result = rds_connection_->waitForNewStream(*dispatcher_, rds_stream_);
    RELEASE_ASSERT(result, result.message());
    rds_stream_->startGrpcStream();
    if (this->sotwOrDelta() == Grpc::SotwOrDelta::Delta ||
        this->sotwOrDelta() == Grpc::SotwOrDelta::UnifiedDelta) {
      envoy::service::discovery::v3::DeltaDiscoveryRequest request;
      RELEASE_ASSERT(rds_stream_->waitForGrpcMessage(*dispatcher_, request), "");
    } else {
      envoy::service::discovery::v3::DiscoveryRequest request;
      RELEASE_ASSERT(rds_stream_->waitForGrpcMessage(*dispatcher_, request), "");
    }
  }

  void sendRdsResponse(const std::string& route_config_name, const std::string& cluster_name,
                       const std::string& version) {
    constexpr absl::string_view route_config_tmpl = R"EOF(
        name: {}
        virtual_hosts:
        - name: integration
          domains: ["*"]
          routes:
          - match: {{ prefix: "/" }}
            route: {{ cluster: {} }}
  )EOF";
    auto route_config_yaml = fmt::format(route_config_tmpl, route_config_name, cluster_name);
    envoy::config::route::v3::RouteConfiguration route_config;
    TestUtility::loadFromYaml(route_config_yaml, route_config);

    if (sotwOrDelta() == Grpc::SotwOrDelta::Delta ||
        sotwOrDelta() == Grpc::SotwOrDelta::UnifiedDelta) {
      sendDeltaDiscoveryResponse(
          Config::TestTypeUrl::get().RouteConfiguration,
          std::vector<envoy::config::route::v3::RouteConfiguration>{route_config}, {}, version,
          rds_stream_.get());
    } else {
      envoy::service::discovery::v3::DiscoveryResponse response;
      response.set_version_info(version);
      response.set_type_url(Config::TestTypeUrl::get().RouteConfiguration);
      std::ignore = response.add_resources()->PackFrom(route_config);
      rds_stream_->sendGrpcMessage(response);
    }
  }

  envoy::config::listener::v3::FilterChain
  buildRdsFilterChain(const std::string& name, const std::string& route_config_name) {
    envoy::config::listener::v3::FilterChain filter_chain;
    filter_chain.set_name(name);
    auto* filter = filter_chain.add_filters();
    filter->set_name("envoy.filters.network.http_connection_manager");

    envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager hcm;
    hcm.set_stat_prefix("fcds_hcm");

    auto* rds = hcm.mutable_rds();
    rds->set_route_config_name(route_config_name);
    rds->mutable_config_source()->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
    auto* api_config_source = rds->mutable_config_source()->mutable_api_config_source();
    api_config_source->set_api_type((sotwOrDelta() == Grpc::SotwOrDelta::Delta ||
                                     sotwOrDelta() == Grpc::SotwOrDelta::UnifiedDelta)
                                        ? envoy::config::core::v3::ApiConfigSource::DELTA_GRPC
                                        : envoy::config::core::v3::ApiConfigSource::GRPC);
    api_config_source->set_transport_api_version(envoy::config::core::v3::ApiVersion::V3);
    auto* grpc_service = api_config_source->add_grpc_services();
    setGrpcService(*grpc_service, "rds_cluster", getRdsFakeUpstream().localAddress());

    auto* router = hcm.add_http_filters();
    router->set_name("envoy.filters.http.router");
    std::ignore = router->mutable_typed_config()->PackFrom(
        envoy::extensions::filters::http::router::v3::Router());

    std::ignore = filter->mutable_typed_config()->PackFrom(hcm);
    return filter_chain;
  }

  FakeHttpConnectionPtr rds_connection_;
  FakeStreamPtr rds_stream_;
};

INSTANTIATE_TEST_SUITE_P(IpVersionsAndGrpcTypesRds, ListenerFcdsRdsIntegrationTest,
                         DELTA_SOTW_GRPC_CLIENT_INTEGRATION_PARAMS);

TEST_P(ListenerFcdsRdsIntegrationTest, FcdsRdsWarming) {
  on_server_init_function_ = [&]() {
    waitXdsStream();
    // Resolve FCDS warming by sending FCDS response with RDS config.
    sendFcdsResponse({buildRdsFilterChain("dynamic_filter_chain_1", "route_config_1")}, "1");
    // FCDS warming is NOT complete yet because RDS is not fetched!
    // We should wait for RDS connection.
    waitRdsStream();
    // Send RDS response. This will complete RDS warming, which completes FCDS warming,
    // which completes listener initialization!
    sendRdsResponse("route_config_1", "cluster_0", "1");
  };

  initialize();

  // Wait for the listener to be active and listening on workers.
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));
  registerTestServerPorts({listener_name_});

  // Verify traffic works (routed to cluster_0 backend).
  IntegrationCodecClientPtr codec_client = makeHttpConnection(lookupPort(listener_name_));
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};

  auto response = codec_client->makeHeaderOnlyRequest(request_headers);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  // Send back response.
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  codec_client->close();
}

} // namespace
} // namespace Envoy

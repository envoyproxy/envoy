#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/config/route/v3/route.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/grpc/status.h"
#include "envoy/stats/scope.h"

#include "source/common/config/protobuf_link_hacks.h"
#include "source/common/config/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"

#include "test/common/grpc/grpc_client_integration.h"
#include "test/config/v2_link_hacks.h"
#include "test/integration/http_integration.h"
#include "test/integration/utility.h"
#include "test/integration/vhds.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/resources.h"
#include "test/test_common/utility.h"

#include "absl/synchronization/notification.h"
#include "gtest/gtest.h"

using testing::AssertionResult;

namespace Envoy {
namespace {

// TODO (dmitri-d) move config yaml into ConfigHelper
const char RdsWithoutVhdsConfig[] = R"EOF(
name: my_route
virtual_hosts:
- name: vhost_rds1
  domains: ["vhost.rds.first"]
  routes:
  - match: { prefix: "/rdsone" }
    route: { cluster: my_service }
)EOF";

class VhdsInitializationTest : public HttpIntegrationTest,
                               public Grpc::UnifiedOrLegacyMuxIntegrationParamTest {
public:
  VhdsInitializationTest() : HttpIntegrationTest(Http::CodecType::HTTP2, ipVersion(), config()) {
    use_lds_ = false;
    config_helper_.addRuntimeOverride("envoy.reloadable_features.unified_mux",
                                      isUnified() ? "true" : "false");
  }

  void TearDown() override { cleanUpXdsConnection(); }

  // Overridden to insert this stuff into the initialize() at the very beginning of
  // HttpIntegrationTest::testRouterRequestAndResponseWithBody().
  void initialize() override {
    // Controls how many addFakeUpstream() will happen in
    // BaseIntegrationTest::createUpstreams() (which is part of initialize()).
    // Make sure this number matches the size of the 'clusters' repeated field in the bootstrap
    // config that you use!
    setUpstreamCount(2);                         // the CDS cluster
    setUpstreamProtocol(Http::CodecType::HTTP2); // CDS uses gRPC uses HTTP2.

    // BaseIntegrationTest::initialize() does many things:
    // 1) It appends to fake_upstreams_ as many as you asked for via setUpstreamCount().
    // 2) It updates your bootstrap config with the ports your fake upstreams are actually listening
    //    on (since you're supposed to leave them as 0).
    // 3) It creates and starts an IntegrationTestServer - the thing that wraps the almost-actual
    //    Envoy used in the tests.
    // 4) Bringing up the server usually entails waiting to ensure that any listeners specified in
    //    the bootstrap config have come up, and registering them in a port map (see lookupPort()).
    //    However, this test needs to defer all of that to later.
    defer_listener_finalization_ = true;
    HttpIntegrationTest::initialize();

    // Now that the upstream has been created, process Envoy's request to discover it.
    // (First, we have to let Envoy establish its connection to the RDS server.)
    AssertionResult result = // xds_connection_ is filled with the new FakeHttpConnection.
        fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, xds_connection_);
    RELEASE_ASSERT(result, result.message());
    result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
    RELEASE_ASSERT(result, result.message());
    xds_stream_->startGrpcStream();

    EXPECT_TRUE(compareSotwDiscoveryRequest(Config::TestTypeUrl::get().RouteConfiguration, "",
                                            {"my_route"}, true));
    sendSotwDiscoveryResponse<envoy::config::route::v3::RouteConfiguration>(
        Config::TestTypeUrl::get().RouteConfiguration,
        {TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
            RdsWithoutVhdsConfig)},
        "1");

    // Wait for our statically specified listener to become ready, and register its port in the
    // test framework's downstream listener port map.
    test_server_->waitUntilListenersReady();
    registerTestServerPorts({"http"});
  }

  FakeStreamPtr vhds_stream_;
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, VhdsInitializationTest,
                         UNIFIED_LEGACY_GRPC_CLIENT_INTEGRATION_PARAMS);

// tests a scenario when:
//  - RouteConfiguration without VHDS is received
//  - RouteConfiguration update with VHDS configuration in it is received
//  - Upstream makes a request to a VirtualHost in the VHDS update
TEST_P(VhdsInitializationTest, InitializeVhdsAfterRdsHasBeenInitialized) {
  // Calls our initialize(), which includes establishing a listener, route, and cluster.
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/rdsone", "vhost.rds.first");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // Update RouteConfig, this time include VHDS config
  sendSotwDiscoveryResponse<envoy::config::route::v3::RouteConfiguration>(
      Config::TestTypeUrl::get().RouteConfiguration,
      {TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(RdsConfigWithVhosts)},
      "2");

  auto result = xds_connection_->waitForNewStream(*dispatcher_, vhds_stream_);
  RELEASE_ASSERT(result, result.message());
  vhds_stream_->startGrpcStream();

  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get()));
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost,
      {TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(
          fmt::format(VhostTemplate, "my_route/vhost_0", "vhost.first"))},
      {}, "1", vhds_stream_.get());
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get()));

  // Confirm vhost.first that was configured via VHDS is reachable
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/", "vhost.first");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());
}

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, VhdsIntegrationTest, VHDS_INTEGRATION_PARAMS,
                         vhdsTestParamsToString);

TEST_P(VhdsIntegrationTest, RdsUpdateWithoutVHDSChangesDoesNotRestartVHDS) {
  if (routeConfigType() != RouteConfigType::Rds) {
    GTEST_SKIP() << "This test requires RDS update";
  }
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/", "sni.lyft.com");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // Update RouteConfig, but don't change VHDS config
  sendSotwDiscoveryResponse<envoy::config::route::v3::RouteConfiguration>(
      Config::TestTypeUrl::get().RouteConfiguration,
      {TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(RdsConfigWithVhosts)},
      "2");

  // Confirm vhost_0 that was originally configured via VHDS is reachable
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/", "sni.lyft.com");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());
}

// An inline ("static") route configuration that uses VHDS warms up with the listener it is
// configured in: the listener stays warming, and Envoy doesn't start its workers, until the
// initial VHDS response has delivered the virtual hosts the route configuration serves.
TEST_P(VhdsIntegrationTest, InitialVhdsBlocksListenerWarmingWithInlineRouteConfig) {
  if (routeConfigType() != RouteConfigType::Static) {
    GTEST_SKIP() << "This test covers the inline route configuration";
  }

  // Returns once Envoy has asked for the virtual hosts, i.e. once everything the inline route
  // configuration needs in order to go live has happened except the response itself.
  initializeUpToInitialVhdsRequest();

  // The listener is still warming: the inline route configuration hasn't gone live, so Envoy
  // hasn't started its workers.
  EXPECT_FALSE(workersStarted());

  // The virtual hosts arrive, so the route configuration goes live and the listener finishes
  // warming.
  sendInitialVhdsResponse();
  waitForListenerToServe();

  // The virtual host that only VHDS knows about is reachable, i.e. the listener didn't come up
  // serving a route configuration that was missing it.
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/", "sni.lyft.com");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());
}

// A dynamic (RDS) route configuration that uses VHDS warms up the same way: receiving the
// RouteConfiguration over RDS is not by itself enough to finish warming the listener, the initial
// VHDS response has to arrive first.
TEST_P(VhdsIntegrationTest, InitialVhdsBlocksListenerWarmingWithRdsRouteConfig) {
  if (routeConfigType() != RouteConfigType::Rds) {
    GTEST_SKIP() << "This test covers the dynamic route configuration";
  }

  // Returns once the RDS response has been delivered and Envoy has asked for the virtual hosts.
  initializeUpToInitialVhdsRequest();

  // The RouteConfiguration has already arrived over RDS and Envoy has started the VHDS
  // subscription that it configures, so RDS is no longer what the listener is waiting on. It is
  // still warming, which is what makes this a test of VHDS gating warming rather than of RDS.
  auto config_reload = test_server_->counter("http.config_test.rds.my_route.config_reload");
  ASSERT_NE(nullptr, config_reload);
  EXPECT_EQ(0, config_reload->value());
  EXPECT_FALSE(workersStarted());

  sendInitialVhdsResponse();
  // The route configuration is published exactly once, by the initial VHDS response.
  test_server_->waitForCounter("http.config_test.rds.my_route.config_reload", testing::Eq(1));
  waitForListenerToServe();

  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/", "sni.lyft.com");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());
}

class VhdsWaitForWarmOnInitFalseIntegrationTest : public VhdsIntegrationTest {
public:
  VhdsWaitForWarmOnInitFalseIntegrationTest() { useRdsWithVhosts(); }

  const envoy::config::route::v3::RouteConfiguration rdsConfig() const override {
    envoy::config::route::v3::RouteConfiguration config = VhdsIntegrationTest::rdsConfig();
    config.mutable_vhds()->mutable_wait_for_warm_on_init()->set_value(false);
    return config;
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, VhdsWaitForWarmOnInitFalseIntegrationTest,
                         VHDS_INTEGRATION_PARAMS, vhdsTestParamsToString);

TEST_P(VhdsWaitForWarmOnInitFalseIntegrationTest,
       WaitForWarmOnInitFalseAllowsTrafficBeforeVhdsResponse) {
  initializeUpToInitialVhdsRequest();

  // With wait_for_warm_on_init set to false, listener warming completes before `vhds_stream_`
  // sends any DeltaDiscoveryResponse.
  waitForListenerToServe();

  // Static virtual host serves 200 immediately while the initial VHDS request is still pending.
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/rdsone", "vhost.rds.first");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // Domains that only VHDS knows about return 404 while initial VHDS is still pending.
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
          {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "sni.lyft.com"}});
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("404", response->headers().getStatusValue());
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // Deliver the initial VHDS response for sni.lyft.com and wait for reload.
  sendInitialVhdsResponse();
  if (routeConfigType() == RouteConfigType::Rds) {
    test_server_->waitForCounter("http.config_test.rds.vhds.my_route.config_reload",
                                 testing::Eq(1));
    test_server_->waitForCounter("http.config_test.rds.my_route.config_reload", testing::Eq(2));
  } else {
    test_server_->waitForCounter("vhds.my_route.config_reload", testing::Eq(1));
  }
  test_server_->waitForWorkerThreads();

  // The VHDS virtual host is now reachable.
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/", "sni.lyft.com");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());
}

// An inline route configuration that uses VHDS, in a listener that arrives over LDS after the
// server is already live. This is deliberately a separate fixture from VhdsIntegrationTest, whose
// listener comes from the bootstrap and is therefore built while the server is still initializing.
//
// The distinction matters: the route config provider registers its warming target with the
// *listener's* init manager. Registering it with the server's - which is Initialized once the
// server is live - hits Init::ManagerImpl::add()'s State::Initialized case, which asserts in debug
// builds and, because that case has no return, silently drops the target in release builds so the
// VHDS subscription is never started at all.
class VhdsInlineOnLdsListenerTest : public HttpIntegrationTest,
                                    public Grpc::UnifiedOrLegacyMuxIntegrationParamTest {
public:
  VhdsInlineOnLdsListenerTest()
      : HttpIntegrationTest(Http::CodecType::HTTP2, ipVersion(), config()) {
    use_lds_ = false;
    config_helper_.addRuntimeOverride("envoy.reloadable_features.unified_mux",
                                      isUnified() ? "true" : "false");
  }

  void TearDown() override { cleanUpXdsConnection(); }

  // A listener whose HCM carries an inline route configuration that uses VHDS - the shape that the
  // server-init-manager registration used to break.
  envoy::config::listener::v3::Listener listenerWithInlineVhds() {
    return TestUtility::parseYaml<envoy::config::listener::v3::Listener>(fmt::format(
        R"EOF(
name: http
address:
  socket_address:
    address: {}
    port_value: 0
filter_chains:
- filters:
  - name: http
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager
      stat_prefix: vhds_lds_test
      codec_type: HTTP2
      http_filters:
      - name: envoy.filters.http.router
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
      route_config:
        name: my_route
        vhds:
          config_source:
            api_config_source:
              api_type: DELTA_GRPC
              transport_api_version: V3
              grpc_services:
                envoy_grpc:
                  cluster_name: xds_cluster
)EOF",
        Network::Test::getLoopbackAddressString(ipVersion())));
  }

  void initialize() override {
    // Drop the bootstrap listener and serve listeners over LDS from the same xDS cluster instead.
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      bootstrap.mutable_static_resources()->mutable_listeners()->Clear();
      auto* lds_config = bootstrap.mutable_dynamic_resources()->mutable_lds_config();
      lds_config->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
      auto* api_config_source = lds_config->mutable_api_config_source();
      api_config_source->set_api_type(envoy::config::core::v3::ApiConfigSource::GRPC);
      api_config_source->set_transport_api_version(envoy::config::core::v3::V3);
      api_config_source->add_grpc_services()->mutable_envoy_grpc()->set_cluster_name("xds_cluster");
    });

    setUpstreamCount(2);
    setUpstreamProtocol(Http::CodecType::HTTP2);
    defer_listener_finalization_ = true;
    HttpIntegrationTest::initialize();

    AssertionResult result =
        fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, xds_connection_);
    RELEASE_ASSERT(result, result.message());
    result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
    RELEASE_ASSERT(result, result.message());
    xds_stream_->startGrpcStream();

    // Complete LDS with no listeners at all, so the server finishes initializing and starts its
    // workers. Everything the test does after this happens against a live server whose init
    // manager is Initialized, which is the whole point of the fixture.
    EXPECT_TRUE(compareSotwDiscoveryRequest(Config::TestTypeUrl::get().Listener, "", {}, true));
    sendSotwDiscoveryResponse<envoy::config::listener::v3::Listener>(
        Config::TestTypeUrl::get().Listener, {}, "1");
    test_server_->waitForGauge("listener_manager.workers_started", testing::Eq(1));
  }

  FakeStreamPtr vhds_stream_;
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, VhdsInlineOnLdsListenerTest,
                         UNIFIED_LEGACY_GRPC_CLIENT_INTEGRATION_PARAMS);

TEST_P(VhdsInlineOnLdsListenerTest, InlineVhdsOnListenerAddedAfterServerIsLive) {
  initialize();

  // Deliver the listener now that the server is live.
  sendSotwDiscoveryResponse<envoy::config::listener::v3::Listener>(
      Config::TestTypeUrl::get().Listener, {listenerWithInlineVhds()}, "2");

  // Because the workers are already running, a newly added listener goes into warming_listeners_
  // rather than straight into active_listeners_, so unlike the bootstrap case this gauge is a
  // direct read of "the listener is warming".
  test_server_->waitForGauge("listener_manager.total_listeners_warming", testing::Eq(1));

  // The inline route configuration started its VHDS subscription. This is the assertion the old
  // implementation failed: it registered the VHDS init target with the server's init manager,
  // which is Initialized by now, so the target was dropped and start() never ran - meaning this
  // stream would never be created and the wait below would time out.
  AssertionResult result = xds_connection_->waitForNewStream(*dispatcher_, vhds_stream_);
  RELEASE_ASSERT(result, result.message());
  vhds_stream_->startGrpcStream();
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get()));

  // The virtual hosts haven't arrived, so the listener is still warming and not yet serving.
  EXPECT_EQ(1, test_server_->gauge("listener_manager.total_listeners_warming")->value());
  EXPECT_EQ(0, test_server_->gauge("listener_manager.total_listeners_active")->value());

  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost,
      {TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(
          fmt::format(VhostTemplate, "my_route/vhost_0", "sni.lyft.com"))},
      {}, "1", vhds_stream_.get());

  // The virtual hosts arrived, so the route configuration goes live and the listener finishes
  // warming.
  test_server_->waitForGauge("listener_manager.total_listeners_warming", testing::Eq(0));
  test_server_->waitForGauge("listener_manager.total_listeners_active", testing::Eq(1));
  test_server_->waitUntilListenersReady();
  registerTestServerPorts({"http"});

  // The virtual host that only VHDS knows about is reachable, i.e. the listener didn't come up
  // serving a route configuration that was missing it.
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/", "sni.lyft.com");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());
}

// On-demand VHDS tests with the filter chain add-header-filter -> on_demand -> router.
// add-header-filter stamps x-header-to-add on every decodeHeaders() call, so the upstream
// sees one copy when the stream is continued (guard on) and two copies when it is recreated
// (envoy.reloadable_features.on_demand_vhds_no_recreate_stream set to false).
class OnDemandVhdsRecreateStreamRegressionTest : public VhdsIntegrationTest {
public:
  void initialize() override {
    config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.on_demand
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand
    )EOF");
    config_helper_.prependFilter(R"EOF(
    name: add-header-filter
    typed_config:
      "@type": type.googleapis.com/test.integration.filters.AddHeaderEmptyFilterConfig
    )EOF");
    VhdsIntegrationTest::initialize();
  }

  // Sends a header-only request for the unknown vhost.first, resolves it through VHDS and
  // expects a 200. upstream_request_ is left for the caller's assertions.
  void runVhdsOnDemandHeaderOnly() {
    initialize();

    codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
    Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                   {":path", "/"},
                                                   {":scheme", "http"},
                                                   {":authority", "vhost.first"},
                                                   {"x-lyft-user-id", "123"}};
    IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);

    // Verify on-demand VHDS discovery is triggered for the unknown vhost.
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                             {vhdsRequestResourceName("vhost.first")}, {},
                                             vhds_stream_.get()));

    sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
        Config::TestTypeUrl::get().VirtualHost, {buildVirtualHost2()}, {}, "2", vhds_stream_.get(),
        {"my_route/vhost.first"});
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                             vhds_stream_.get()));

    waitForNextUpstreamRequest(1);
    EXPECT_TRUE(upstream_request_->complete());

    upstream_request_->encodeHeaders(default_response_headers_, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  // Same as runVhdsOnDemandHeaderOnly() with a fully read request body, which must reach the
  // upstream intact.
  void runVhdsOnDemandWithBody() {
    initialize();

    codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
    Http::TestRequestHeaderMapImpl request_headers{{":method", "POST"},
                                                   {":path", "/"},
                                                   {":scheme", "http"},
                                                   {":authority", "vhost.first"},
                                                   {"x-lyft-user-id", "123"}};
    const std::string request_body(64, 'a');
    IntegrationStreamDecoderPtr response =
        codec_client_->makeRequestWithBody(request_headers, request_body, /*end_stream=*/true);

    // Verify on-demand VHDS discovery is triggered for the unknown vhost.
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                             {vhdsRequestResourceName("vhost.first")}, {},
                                             vhds_stream_.get()));

    sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
        Config::TestTypeUrl::get().VirtualHost, {buildVirtualHost2()}, {}, "2", vhds_stream_.get(),
        {"my_route/vhost.first"});
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                             vhds_stream_.get()));

    waitForNextUpstreamRequest(1);
    EXPECT_TRUE(upstream_request_->complete());
    EXPECT_EQ(request_body, upstream_request_->body().toString());

    upstream_request_->encodeHeaders(default_response_headers_, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  // vhost.first with a single route for /foo: VHDS resolves the host, but /bar matches no route.
  envoy::config::route::v3::VirtualHost buildVirtualHostWithoutMatchingRoute() {
    return TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(R"EOF(
name: my_route/vhost_1
domains: ["vhost.first"]
routes:
- match: { prefix: "/foo" }
  route: { cluster: "my_service" }
)EOF");
  }

  // Sends a header-only request for /bar on the unknown vhost.first, which VHDS resolves to a
  // virtual host without a route for /bar, and expects a 404 without another VHDS request.
  void runVhdsOnDemandNoMatchingRoute() {
    initialize();

    codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
    Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                   {":path", "/bar"},
                                                   {":scheme", "http"},
                                                   {":authority", "vhost.first"},
                                                   {"x-lyft-user-id", "123"}};
    IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);

    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                             {vhdsRequestResourceName("vhost.first")}, {},
                                             vhds_stream_.get()));
    sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
        Config::TestTypeUrl::get().VirtualHost, {buildVirtualHostWithoutMatchingRoute()}, {}, "2",
        vhds_stream_.get(), {"my_route/vhost.first"});
    // Only the ACK follows, no new request for vhost.first.
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                             vhds_stream_.get()));

    // Waiting for VHDS again would only end the request at the stream idle timeout.
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("404", response->headers().getStatusValue());
    // The stream was neither recreated nor sent through add-header-filter again.
    EXPECT_EQ(1, test_server_->counter("http.config_test.downstream_rq_total")->value());
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, OnDemandVhdsRecreateStreamRegressionTest,
                         VHDS_INTEGRATION_PARAMS, vhdsTestParamsToString);

// Request with body, guard on: the decode chain runs once.
TEST_P(OnDemandVhdsRecreateStreamRegressionTest,
       VhdsOnDemandUpdateWithBodyDoesNotRerunDecodeChain) {
  runVhdsOnDemandWithBody();

  EXPECT_EQ(upstream_request_->headers().get(Http::LowerCaseString("x-header-to-add")).size(), 1)
      << "add-header-filter ran more than once: the on_demand VHDS path used "
         "recreateStream() instead of continueDecoding().";

  cleanupUpstreamAndDownstream();
}

// Request with body, guard off: the stream is recreated and the decode chain runs twice.
TEST_P(OnDemandVhdsRecreateStreamRegressionTest,
       VhdsOnDemandUpdateWithBodyLegacyRecreateStreamRerunsDecodeChain) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.on_demand_vhds_no_recreate_stream",
                                    "false");

  runVhdsOnDemandWithBody();

  EXPECT_EQ(upstream_request_->headers().get(Http::LowerCaseString("x-header-to-add")).size(), 2)
      << "legacy recreateStream() VHDS path should re-run the decode chain, "
         "stamping x-header-to-add a second time.";

  cleanupUpstreamAndDownstream();
}

// Header-only request, guard on: the request is routed to the vhost resolved by VHDS and the
// decode chain runs once.
TEST_P(OnDemandVhdsRecreateStreamRegressionTest,
       VhdsOnDemandUpdateHeaderOnlyDoesNotRerunDecodeChain) {
  runVhdsOnDemandHeaderOnly();

  EXPECT_EQ(upstream_request_->headers().get(Http::LowerCaseString("x-header-to-add")).size(), 1)
      << "add-header-filter ran more than once for a header-only request.";

  cleanupUpstreamAndDownstream();
}

// Header-only request, guard off: the stream is recreated and the decode chain runs twice.
TEST_P(OnDemandVhdsRecreateStreamRegressionTest,
       VhdsOnDemandUpdateHeaderOnlyLegacyRecreateStreamRerunsDecodeChain) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.on_demand_vhds_no_recreate_stream",
                                    "false");

  runVhdsOnDemandHeaderOnly();

  EXPECT_EQ(upstream_request_->headers().get(Http::LowerCaseString("x-header-to-add")).size(), 2)
      << "legacy recreateStream() VHDS path should re-run the decode chain on a "
         "header-only request.";

  cleanupUpstreamAndDownstream();
}

// A second request for the same vhost is routed without another VHDS request.
TEST_P(OnDemandVhdsRecreateStreamRegressionTest, VhdsOnDemandUpdateSecondRequestUsesPostVhdsRoute) {
  runVhdsOnDemandHeaderOnly();
  ASSERT_TRUE(upstream_request_->complete());

  Http::TestRequestHeaderMapImpl second_request_headers{{":method", "GET"},
                                                        {":path", "/"},
                                                        {":scheme", "http"},
                                                        {":authority", "vhost.first"},
                                                        {"x-lyft-user-id", "456"}};
  IntegrationStreamDecoderPtr second_response =
      codec_client_->makeHeaderOnlyRequest(second_request_headers);

  waitForNextUpstreamRequest(1);
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(upstream_request_->headers().get(Http::LowerCaseString("x-header-to-add")).size(), 1)
      << "add-header-filter ran more than once on the second request; the "
         "second request unexpectedly traversed the on_demand stall path.";

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(second_response->waitForEndStream());
  EXPECT_EQ("200", second_response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

// VHDS cannot resolve the vhost: the request gets a 404 and no further VHDS request is sent.
TEST_P(OnDemandVhdsRecreateStreamRegressionTest,
       VhdsOnDemandUpdateUnknownVhostReturns404WithoutLoop) {
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "vhost.unknown"},
                                                 {"x-lyft-user-id", "123"}};
  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);

  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                           {vhdsRequestResourceName("vhost.unknown")}, {},
                                           vhds_stream_.get()));

  notifyAboutAliasResolutionFailure("2", vhds_stream_, {"my_route/vhost.unknown"});

  response->waitForHeaders();
  EXPECT_EQ("404", response->headers().getStatusValue());

  // Only the ACK follows, no new request for vhost.unknown.
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get()));

  cleanupUpstreamAndDownstream();
}

// VHDS resolves the vhost, but none of its routes match the request: the request gets a 404
// instead of waiting for VHDS again.
TEST_P(OnDemandVhdsRecreateStreamRegressionTest, VhdsOnDemandUpdateNoMatchingRouteReturns404) {
  runVhdsOnDemandNoMatchingRoute();
  cleanupUpstreamAndDownstream();
}

// Same as above with the legacy recreateStream() path.
TEST_P(OnDemandVhdsRecreateStreamRegressionTest,
       VhdsOnDemandUpdateNoMatchingRouteLegacyRecreateStreamReturns404) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.on_demand_vhds_no_recreate_stream",
                                    "false");
  runVhdsOnDemandNoMatchingRoute();
  cleanupUpstreamAndDownstream();
}

// End-to-end test for Envoy's subscription selectors over Delta ADS with two
// RouteConfigurations sharing a single VirtualHost subscription.
class SubscriptionSelectorsAdsVhdsIntegrationTest : public HttpIntegrationTest,
                                                    public Grpc::GrpcClientIntegrationParamTest {
public:
  SubscriptionSelectorsAdsVhdsIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP2, ipVersion(), config()) {
    use_lds_ = false;
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      bootstrap.mutable_enable_xds_subscription_selectors()->set_value(true);
      auto* dynamic_resources = bootstrap.mutable_dynamic_resources();
      auto* ads_config = dynamic_resources->mutable_ads_config();
      ads_config->set_api_type(envoy::config::core::v3::ApiConfigSource::DELTA_GRPC);
      ads_config->add_grpc_services()->mutable_envoy_grpc()->set_cluster_name("xds_cluster");

      // Replace the single listener from config() with two listeners pointing at route_a and
      // route_b over ADS, with on-demand enabled on http_a.
      auto* static_resources = bootstrap.mutable_static_resources();
      auto base_listener = static_resources->listeners(0);
      static_resources->clear_listeners();

      auto configure_listener = [&](const std::string& listener_name,
                                    const std::string& stat_prefix, const std::string& route_name,
                                    bool add_on_demand) {
        auto* listener = static_resources->add_listeners();
        listener->CopyFrom(base_listener);
        listener->set_name(listener_name);
        auto* filter = listener->mutable_filter_chains(0)->mutable_filters(0);
        envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager hcm;
        ASSERT_TRUE(filter->typed_config().UnpackTo(&hcm));
        hcm.set_stat_prefix(stat_prefix);
        auto* rds = hcm.mutable_rds();
        rds->set_route_config_name(route_name);
        rds->mutable_config_source()->clear_api_config_source();
        rds->mutable_config_source()->mutable_ads();
        if (add_on_demand) {
          envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter on_demand;
          TestUtility::loadFromYaml(R"EOF(
name: envoy.filters.http.on_demand
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand
)EOF",
                                    on_demand);
          auto* filters = hcm.mutable_http_filters();
          auto router_filter = (*filters)[0];
          filters->Clear();
          filters->Add()->CopyFrom(on_demand);
          filters->Add()->CopyFrom(router_filter);
        }
        std::ignore = filter->mutable_typed_config()->PackFrom(hcm);
      };

      configure_listener("http_a", "config_a", "route_a", true);
      configure_listener("http_b", "config_b", "route_b", false);
    });
  }

  void TearDown() override { cleanUpXdsConnection(); }

  static envoy::config::route::v3::RouteConfiguration
  buildAdsVhdsRouteConfig(const std::string& name) {
    return TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(fmt::format(R"EOF(
name: {}
vhds:
  config_source:
    ads: {{}}
)EOF",
                                                                                            name));
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, SubscriptionSelectorsAdsVhdsIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS);

TEST_P(SubscriptionSelectorsAdsVhdsIntegrationTest, PerRouteConfigEmptySubscriptionAndReadiness) {
  setUpstreamCount(2);
  setUpstreamProtocol(Http::CodecType::HTTP2);
  defer_listener_finalization_ = true;
  HttpIntegrationTest::initialize();

  AssertionResult result = fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, xds_connection_);
  RELEASE_ASSERT(result, result.message());
  result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
  RELEASE_ASSERT(result, result.message());
  xds_stream_->startGrpcStream();

  // Collect initial RDS subscriptions for route_a and route_b (may arrive in 1 or 2 messages).
  // The first message on the stream must advertise the subscription selectors client feature.
  absl::flat_hash_set<std::string> rds_subscribed;
  bool checked_first_node = false;
  while (rds_subscribed.size() < 2) {
    envoy::service::discovery::v3::DeltaDiscoveryRequest rds_req;
    ASSERT_TRUE(xds_stream_->waitForGrpcMessage(*dispatcher_, rds_req));
    EXPECT_EQ(Config::TestTypeUrl::get().RouteConfiguration, rds_req.type_url());
    if (!checked_first_node) {
      checked_first_node = true;
      EXPECT_THAT(rds_req.node().client_features(),
                  testing::Contains(std::string(Config::SubscriptionSelectorsClientFeature)));
    }
    for (const auto& name : rds_req.resource_names_subscribe()) {
      rds_subscribed.insert(name);
    }
  }
  EXPECT_THAT(rds_subscribed, testing::UnorderedElementsAre("route_a", "route_b"));

  // Push route_a and route_b, both configured with VHDS over ADS.
  sendDeltaDiscoveryResponse<envoy::config::route::v3::RouteConfiguration>(
      Config::TestTypeUrl::get().RouteConfiguration,
      {buildAdsVhdsRouteConfig("route_a"), buildAdsVhdsRouteConfig("route_b")}, {}, "1",
      xds_stream_.get());

  // Collect the RDS ACK and the VHDS subscribe request(s) for "route_a/-" and "route_b/-".
  absl::flat_hash_set<std::string> vhds_subscribed;
  bool got_rds_ack = false;
  while (!got_rds_ack || vhds_subscribed.size() < 2) {
    envoy::service::discovery::v3::DeltaDiscoveryRequest req;
    ASSERT_TRUE(xds_stream_->waitForGrpcMessage(*dispatcher_, req));
    if (req.type_url() == Config::TestTypeUrl::get().RouteConfiguration) {
      got_rds_ack = true;
    } else {
      ASSERT_EQ(Config::TestTypeUrl::get().VirtualHost, req.type_url());
      EXPECT_FALSE(req.resource_names_subscribe().empty())
          << "VHDS should subscribe to '<route_config_name>/-' instead of legacy empty wildcard";
      for (const auto& name : req.resource_names_subscribe()) {
        vhds_subscribed.insert(name);
      }
    }
  }
  EXPECT_THAT(vhds_subscribed, testing::UnorderedElementsAre("route_a/-", "route_b/-"));

  // Echo ONLY "route_a/-" in removed_resources: route_a finishes VHDS initialization while route_b
  // does not receive an update yet.
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost, {}, {"route_a/-"}, "v1", xds_stream_.get());
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           xds_stream_.get()));
  test_server_->waitForCounter("http.config_a.rds.vhds.route_a.update_success", testing::Eq(1));
  EXPECT_EQ(0, test_server_->counter("http.config_b.rds.vhds.route_b.update_success")->value());

  // Now echo "route_b/-" in removed_resources: route_b finishes VHDS initialization and both
  // listeners become ready.
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost, {}, {"route_b/-"}, "v2", xds_stream_.get());
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           xds_stream_.get()));
  test_server_->waitForCounter("http.config_b.rds.vhds.route_b.update_success", testing::Eq(1));
  test_server_->waitUntilListenersReady();
  registerTestServerPorts({"http_a", "http_b"});

  // On-demand fetch for route_a/vhost.first still works end-to-end.
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http_a")));
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "vhost.first"}};
  auto response = codec_client_->makeHeaderOnlyRequest(request_headers);

  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                           {"route_a/vhost.first"}, {}, xds_stream_.get()));
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost,
      {TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(
          fmt::format(VhostTemplate, "route_a/vhost_1", "vhost.first"))},
      {}, "v3", xds_stream_.get(), {"route_a/vhost.first"});
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           xds_stream_.get()));

  waitForNextUpstreamRequest(1);
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

} // namespace
} // namespace Envoy

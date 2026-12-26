#include <tuple>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/config/core/v3/grpc_service.pb.h"
#include "envoy/config/route/v3/route.pb.h"
#include "envoy/config/route/v3/scoped_route.pb.h"
#include "envoy/extensions/access_loggers/file/v3/file.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/config/api_version.h"

#include "test/common/grpc/grpc_client_integration.h"
#include "test/config/v2_link_hacks.h"
#include "test/integration/http_integration.h"
#include "test/integration/http_protocol_integration.h"
#include "test/integration/scoped_rds.h"
#include "test/integration/vhds.h"
#include "test/test_common/printers.h"
#include "test/test_common/resources.h"

#include "absl/synchronization/notification.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace {

using OnDemandScopedRdsIntegrationTest = ScopedRdsIntegrationTest;
using testing::ContainsRegex;
using testing::Eq;
using testing::Ge;

// Adds a file access log printing the discovery filter state (useAccessLog() needs an existing
// HCM access log).
void addDiscoveryAccessLog(ConfigHelper& config_helper, const std::string& path) {
  config_helper.addConfigModifier(
      [path](
          envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) {
        envoy::extensions::access_loggers::file::v3::FileAccessLog file_log;
        file_log.set_path(path);
        file_log.mutable_log_format()->mutable_text_format_source()->set_inline_string(
            "route=%FILTER_STATE(envoy.filters.http.on_demand.discovery:FIELD:route_status)% "
            "host=%FILTER_STATE(envoy.filters.http.on_demand.discovery:FIELD:host)% "
            "vhost=%FILTER_STATE(envoy.filters.http.on_demand.discovery:FIELD:vhost)% "
            "cluster=%FILTER_STATE(envoy.filters.http.on_demand.discovery:FIELD:cluster)% "
            "route_us=%FILTER_STATE(envoy.filters.http.on_demand.discovery:FIELD:route_discovery_"
            "duration_us)%\n");
        auto* access_log = hcm.add_access_log();
        access_log->set_name("envoy.access_loggers.file");
        std::ignore = access_log->mutable_typed_config()->PackFrom(file_log);
      });
}

INSTANTIATE_TEST_SUITE_P(IpVersionsAndGrpcTypes, OnDemandScopedRdsIntegrationTest,
                         DELTA_SOTW_GRPC_CLIENT_INTEGRATION_PARAMS);

// Test that a scoped route config update is performed on demand and http request will succeed.
TEST_P(OnDemandScopedRdsIntegrationTest, OnDemandUpdateSuccess) {
  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.on_demand
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand
    )EOF");
  const std::string scope_route1 = R"EOF(
name: foo_scope1
route_configuration_name: foo_route1
on_demand: true
key:
  fragments:
    - string_key: foo
)EOF";
  on_server_init_function_ = [this, &scope_route1]() {
    createScopedRdsStream();
    sendSrdsResponse({scope_route1}, {scope_route1}, {}, "1");
  };
  initialize();
  registerTestServerPorts({"http"});

  constexpr absl::string_view route_config_tmpl = R"EOF(
      name: {}
      virtual_hosts:
      - name: integration
        domains: ["*"]
        routes:
        - match: {{ prefix: "/" }}
          route: {{ cluster: {} }}
)EOF";
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  // Request that match lazily loaded scope will trigger on demand loading.
  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                     {":path", "/meh"},
                                     {":authority", "sni.lyft.com"},
                                     {":scheme", "http"},
                                     {"Addr", "x-foo-key=foo"}});
  createRdsStream("foo_route1");
  sendRdsResponse(fmt::format(route_config_tmpl, "foo_route1", "cluster_0"), "1");
  test_server_->waitForCounter("http.config_test.rds.foo_route1.update_success", Ge(1));

  waitForNextUpstreamRequest();
  // Send response headers, and end_stream if there is no response body.
  upstream_request_->encodeHeaders(default_response_headers_, true);

  response->waitForHeaders();
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());

  cleanupUpstreamAndDownstream();
}

// With on demand update filter configured, scope not match should still return 404
TEST_P(OnDemandScopedRdsIntegrationTest, OnDemandUpdateScopeNotMatch) {

  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.on_demand
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand
    )EOF");

  constexpr absl::string_view scope_tmpl = R"EOF(
name: {}
route_configuration_name: {}
key:
  fragments:
    - string_key: {}
)EOF";
  const std::string scope_route1 = fmt::format(scope_tmpl, "foo_scope1", "foo_route1", "foo-route");

  constexpr absl::string_view route_config_tmpl = R"EOF(
      name: {}
      virtual_hosts:
      - name: integration
        domains: ["*"]
        routes:
        - match: {{ prefix: "/meh" }}
          route: {{ cluster: {} }}
)EOF";

  on_server_init_function_ = [&]() {
    createScopedRdsStream();
    sendSrdsResponse({scope_route1}, {scope_route1}, {}, "1");
    createRdsStream("foo_route1");
    // CreateRdsStream waits for connection which is fired by RDS subscription.
    sendRdsResponse(fmt::format(route_config_tmpl, "foo_route1", "cluster_0"), "1");
  };
  initialize();
  registerTestServerPorts({"http"});

  // No scope key matches "bar".
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                     {":path", "/meh"},
                                     {":authority", "sni.lyft.com"},
                                     {":scheme", "http"},
                                     {"Addr", "x-foo-key=bar"}});
  ASSERT_TRUE(response->waitForEndStream());
  verifyResponse(std::move(response), "404", Http::TestResponseHeaderMapImpl{}, "");
  cleanupUpstreamAndDownstream();
}

// With on demand update filter configured, scope match but virtual host don't match, should still
// return 404
TEST_P(OnDemandScopedRdsIntegrationTest, OnDemandUpdatePrimaryVirtualHostNotMatch) {

  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.on_demand
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand
    )EOF");

  constexpr absl::string_view scope_tmpl = R"EOF(
name: {}
route_configuration_name: {}
key:
  fragments:
    - string_key: {}
)EOF";
  const std::string scope_route1 = fmt::format(scope_tmpl, "foo_scope1", "foo_route1", "foo-route");

  constexpr absl::string_view route_config_tmpl = R"EOF(
      name: {}
      virtual_hosts:
      - name: integration
        domains: ["*"]
        routes:
        - match: {{ prefix: "/meh" }}
          route: {{ cluster: {} }}
)EOF";

  on_server_init_function_ = [&]() {
    createScopedRdsStream();
    sendSrdsResponse({scope_route1}, {scope_route1}, {}, "1");
    createRdsStream("foo_route1");
    // CreateRdsStream waits for connection which is fired by RDS subscription.
    sendRdsResponse(fmt::format(route_config_tmpl, "foo_route1", "cluster_0"), "1");
  };
  initialize();
  registerTestServerPorts({"http"});

  // No virtual host matches "neh".
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                     {":path", "/neh"},
                                     {":authority", "sni.lyft.com"},
                                     {":scheme", "http"},
                                     {"Addr", "x-foo-key=foo"}});
  ASSERT_TRUE(response->waitForEndStream());
  verifyResponse(std::move(response), "404", Http::TestResponseHeaderMapImpl{}, "");
  cleanupUpstreamAndDownstream();
}

// With on demand update filter configured, scope match but virtual host don't match, should still
// return 404
TEST_P(OnDemandScopedRdsIntegrationTest, OnDemandUpdateVirtualHostNotMatch) {

  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.on_demand
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand
    )EOF");

  const std::string scope_route1 = R"EOF(
name: foo_scope
route_configuration_name: foo_route1
key:
  fragments:
    - string_key: foo
)EOF";
  const std::string scope_route2 = R"EOF(
name: bar_scope
route_configuration_name: foo_route1
on_demand: true
key:
  fragments:
    - string_key: bar
)EOF";
  constexpr absl::string_view route_config_tmpl = R"EOF(
      name: {}
      virtual_hosts:
      - name: integration
        domains: ["*"]
        routes:
        - match: {{ prefix: "/meh" }}
          route: {{ cluster: {} }}
)EOF";

  on_server_init_function_ = [&]() {
    createScopedRdsStream();
    sendSrdsResponse({scope_route1, scope_route2}, {scope_route1, scope_route2}, {}, "1");
    createRdsStream("foo_route1");
    // CreateRdsStream waits for connection which is fired by RDS subscription.
    sendRdsResponse(fmt::format(route_config_tmpl, "foo_route1", "cluster_0"), "1");
  };
  initialize();
  registerTestServerPorts({"http"});

  // No scope key matches "bar".
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                     {":path", "/neh"},
                                     {":authority", "sni.lyft.com"},
                                     {":scheme", "http"},
                                     {"Addr", "x-foo-key=bar"}});
  ASSERT_TRUE(response->waitForEndStream());
  verifyResponse(std::move(response), "404", Http::TestResponseHeaderMapImpl{}, "");
  cleanupUpstreamAndDownstream();
}

// Eager and lazy scopes share the same route configuration
TEST_P(OnDemandScopedRdsIntegrationTest, DifferentPriorityScopeShareRoute) {
  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.on_demand
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand
    )EOF");

  const std::string scope_route1 = R"EOF(
name: foo_scope
route_configuration_name: foo_route1
key:
  fragments:
    - string_key: foo
)EOF";
  const std::string scope_route2 = R"EOF(
name: bar_scope
route_configuration_name: foo_route1
on_demand: true
key:
  fragments:
    - string_key: bar
)EOF";

  constexpr absl::string_view route_config_tmpl = R"EOF(
      name: {}
      virtual_hosts:
      - name: integration
        domains: ["*"]
        routes:
        - match: {{ prefix: "/" }}
          route: {{ cluster: {} }}
)EOF";

  on_server_init_function_ = [&]() {
    createScopedRdsStream();
    sendSrdsResponse({scope_route1, scope_route2}, {scope_route1, scope_route2}, {}, "1");
    createRdsStream("foo_route1");
    // CreateRdsStream waits for connection which is fired by RDS subscription.
    sendRdsResponse(fmt::format(route_config_tmpl, "foo_route1", "cluster_0"), "1");
  };
  initialize();
  registerTestServerPorts({"http"});
  codec_client_ = makeHttpConnection(lookupPort("http"));
  test_server_->waitForCounter("http.config_test.rds.foo_route1.update_success", Ge(1));
  cleanupUpstreamAndDownstream();
  // "foo" request should succeed because the foo scope is loaded eagerly by default.
  // "bar" request will initialize rds provider on demand and also succeed.
  for (const std::string& scope_key : std::vector<std::string>{"foo", "bar"}) {
    sendRequestAndVerifyResponse(
        Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                       {":path", "/meh"},
                                       {":authority", "sni.lyft.com"},
                                       {":scheme", "http"},
                                       {"Addr", fmt::format("x-foo-key={}", scope_key)}},
        456, Http::TestResponseHeaderMapImpl{{":status", "200"}, {"service", scope_key}}, 123, 0);
  }
}

TEST_P(OnDemandScopedRdsIntegrationTest, OnDemandUpdateAfterActiveStreamDestroyed) {
  config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.on_demand
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand
    )EOF");
  const std::string scope_route1 = R"EOF(
name: foo_scope1
route_configuration_name: foo_route1
on_demand: true
key:
  fragments:
    - string_key: foo
)EOF";
  on_server_init_function_ = [this, &scope_route1]() {
    createScopedRdsStream();
    sendSrdsResponse({scope_route1}, {scope_route1}, {}, "1");
  };
  initialize();
  registerTestServerPorts({"http"});

  constexpr absl::string_view route_config_tmpl = R"EOF(
      name: {}
      virtual_hosts:
      - name: integration
        domains: ["*"]
        routes:
        - match: {{ prefix: "/" }}
          route: {{ cluster: {} }}
)EOF";
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  // A request that match lazily loaded scope will trigger on demand loading.
  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                     {":path", "/meh"},
                                     {":authority", "sni.lyft.com"},
                                     {":scheme", "http"},
                                     {"Addr", "x-foo-key=foo"}});
  test_server_->waitForCounter("http.config_test.rds.foo_route1.update_attempt", Ge(1));
  // Close the connection and destroy the active stream.
  cleanupUpstreamAndDownstream();
  test_server_->waitForWorkerThreads();
  // Push rds update, on demand updated callback is post to worker thread.
  // There is no exception thrown even when active stream is dead because weak_ptr can't be
  // locked.
  createRdsStream("foo_route1");
  sendRdsResponse(fmt::format(route_config_tmpl, "foo_route1", "cluster_0"), "1");
  test_server_->waitForCounter("http.config_test.rds.foo_route1.update_success", Ge(1));
}

class OnDemandVhdsIntegrationTest : public VhdsIntegrationTest {
  void initialize() override {
    config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.on_demand
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand
    )EOF");
    VhdsIntegrationTest::initialize();
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, OnDemandVhdsIntegrationTest, VHDS_INTEGRATION_PARAMS,
                         vhdsTestParamsToString);
// tests a scenario when:
//  - a spontaneous VHDS DiscoveryResponse adds two virtual hosts
//  - the next spontaneous VHDS DiscoveryResponse removes newly added virtual hosts
//  - Upstream makes a request to an (now) unknown domain
//  - A VHDS DiscoveryResponse received containing update for the domain
//  - Upstream receives a 200 response
TEST_P(OnDemandVhdsIntegrationTest, VhdsVirtualHostAddUpdateRemove) {
  // Calls our initialize(), which includes establishing a listener, route, and cluster.
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1);
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // A spontaneous VHDS DiscoveryResponse adds two virtual hosts
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost, buildVirtualHost1(), {}, "2", vhds_stream_.get());
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get()));

  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/one", "vhost.first");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/two", "vhost.second");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // A spontaneous VHDS DiscoveryResponse removes newly added virtual hosts
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost, {}, {"my_route/vhost_1", "my_route/vhost_2"}, "3",
      vhds_stream_.get());
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get()));

  // an upstream request to an (now) unknown domain
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "vhost.first"},
                                                 {"x-lyft-user-id", "123"}};
  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                           {vhdsRequestResourceName("vhost.first")}, {},
                                           vhds_stream_.get()));
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost, {buildVirtualHost2()}, {}, "4", vhds_stream_.get(),
      {"my_route/vhost.first"});

  waitForNextUpstreamRequest(1);
  // Send response headers, and end_stream if there is no response body.
  upstream_request_->encodeHeaders(default_response_headers_, true);

  response->waitForHeaders();
  EXPECT_EQ("200", response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

// tests a scenario when:
//  - an RDS exchange contains a non-empty virtual_hosts array
//  - a spontaneous VHDS DiscoveryResponse adds two virtual hosts
//  - the next spontaneous VHDS DiscoveryResponse removes newly added virtual hosts
//  - Upstream makes a request to an (now) unknown domain
//  - A VHDS DiscoveryResponse received containing update for the domain
//  - Upstream receives a 200 response
TEST_P(OnDemandVhdsIntegrationTest, RdsWithVirtualHostsVhdsVirtualHostAddUpdateRemove) {
  // RDS exchange with a non-empty virtual_hosts field
  useRdsWithVhosts();

  testRouterHeaderOnlyRequestAndResponse(nullptr, 1);
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // A spontaneous VHDS DiscoveryResponse adds two virtual hosts
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost, buildVirtualHost1(), {}, "2", vhds_stream_.get());
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get()));

  // verify that rds-based virtual host can be resolved
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/rdsone", "vhost.rds.first");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/one", "vhost.first");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/two", "vhost.second");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // A spontaneous VHDS DiscoveryResponse removes virtual hosts added via vhds
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost, {}, {"my_route/vhost_1", "my_route/vhost_2"}, "3",
      vhds_stream_.get());
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get()));

  // verify rds-based virtual host is still present
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/rdsone", "vhost.rds.first");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "vhost.first"},
                                                 {"x-lyft-user-id", "123"}};
  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                           {vhdsRequestResourceName("vhost.first")}, {},
                                           vhds_stream_.get()));
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost, {buildVirtualHost2()}, {}, "4", vhds_stream_.get(),
      {"my_route/vhost.first"});

  waitForNextUpstreamRequest(1);
  // Send response headers, and end_stream if there is no response body.
  upstream_request_->encodeHeaders(default_response_headers_, true);

  response->waitForHeaders();
  EXPECT_EQ("200", response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

// tests a scenario where:
//  a Resource received in a DeltaDiscoveryResponse has name that matches the value used in the
//  on-demand request
TEST_P(OnDemandVhdsIntegrationTest, VhdsOnDemandUpdateWithResourceNameAsAlias) {
  access_log_name_ = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  addDiscoveryAccessLog(config_helper_, access_log_name_);
  // RDS exchange with a non-empty virtual_hosts field
  useRdsWithVhosts();

  testRouterHeaderOnlyRequestAndResponse(nullptr, 1);
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // verify that rds-based virtual host can be resolved
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/rdsone", "vhost.rds.first");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // Attempt to make a request to an unknown host
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "vhost_1"},
                                                 {"x-lyft-user-id", "123"}};
  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                           {vhdsRequestResourceName("vhost_1")}, {},
                                           vhds_stream_.get()));

  envoy::service::discovery::v3::DeltaDiscoveryResponse vhds_update =
      createDeltaDiscoveryResponseWithResourceNameUsedAsAlias();
  vhds_stream_->sendGrpcMessage(vhds_update);

  waitForNextUpstreamRequest(1);
  // Send response headers, and end_stream if there is no response body.
  upstream_request_->encodeHeaders(default_response_headers_, true);

  response->waitForHeaders();
  EXPECT_EQ("200", response->headers().getStatusValue());

  // The unknown host triggered an on-demand route discovery that found the virtual host.
  test_server_->waitForCounter("http.config_test.on_demand.route_discovery_requested", Ge(1));
  test_server_->waitForCounter("http.config_test.on_demand.route_discovery_found", Ge(1));
  EXPECT_EQ(0,
            test_server_->counter("http.config_test.on_demand.route_discovery_not_found")->value());
  EXPECT_EQ(0, test_server_->gauge("http.config_test.on_demand.route_discovery_pending")->value());

  cleanupUpstreamAndDownstream();

  // Requests that did not wait log "-"; the third one shows what was discovered.
  const std::vector<std::string> entries = waitForAccessLogEntries(access_log_name_, nullptr, 3);
  EXPECT_EQ("route=- host=- vhost=- cluster=- route_us=-", entries[0]);
  EXPECT_EQ("route=- host=- vhost=- cluster=- route_us=-", entries[1]);
  EXPECT_THAT(entries[2], ContainsRegex("^route=found host=vhost_1 vhost=my_route/vhost_1 "
                                        "cluster=- route_us=[0-9]+$"));
}

// tests a scenario when:
//  - Upstream makes a request to an unknown host
//  - the management server never answers the discovery request
//  - the client goes away while the request waits
// The discovery counts as cancelled, and the access log (run before onDestroy()) shows it.
TEST_P(OnDemandVhdsIntegrationTest, VhdsOnDemandUpdateCancelledWhenTheClientGoesAway) {
  access_log_name_ = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  addDiscoveryAccessLog(config_helper_, access_log_name_);
  useRdsWithVhosts();

  testRouterHeaderOnlyRequestAndResponse(nullptr, 1);
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/rdsone", "vhost.rds.first");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "vhost_1"},
                                                 {"x-lyft-user-id", "123"}};
  // The decoder must outlive the close below, which resets the request it belongs to.
  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                           {vhdsRequestResourceName("vhost_1")}, {},
                                           vhds_stream_.get()));
  test_server_->waitForGauge("http.config_test.on_demand.route_discovery_pending", Eq(1));

  // No answer: the client goes away instead.
  codec_client_->close();

  test_server_->waitForCounter("http.config_test.on_demand.route_discovery_cancelled", Eq(1));
  test_server_->waitForGauge("http.config_test.on_demand.route_discovery_pending", Eq(0));
  EXPECT_EQ(0, test_server_->counter("http.config_test.on_demand.route_discovery_found")->value());
  EXPECT_EQ(0,
            test_server_->counter("http.config_test.on_demand.route_discovery_not_found")->value());

  const std::vector<std::string> entries = waitForAccessLogEntries(access_log_name_, nullptr, 3);
  EXPECT_EQ("route=cancelled host=vhost_1 vhost=- cluster=- route_us=-", entries[2]);
}

// tests a scenario when:
//  - an RDS exchange contains a non-empty virtual_hosts array
//  - a spontaneous VHDS DiscoveryResponse adds two virtual hosts
//  - Upstream makes a request to an unknown domain
//  - A VHDS DiscoveryResponse received but contains no update for the domain (the management server
//  couldn't resolve it)
//  - Upstream receives a 404 response
//  - A repeated request for the same domain on a new stream receives a 404 answered locally,
//  without a new DeltaDiscoveryRequest
TEST_P(OnDemandVhdsIntegrationTest, VhdsOnDemandUpdateFailToResolveTheAlias) {
  // RDS exchange with a non-empty virtual_hosts field
  useRdsWithVhosts();

  testRouterHeaderOnlyRequestAndResponse(nullptr, 1);
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // verify that rds-based virtual host can be resolved
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/rdsone", "vhost.rds.first");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // Attempt to make a request to an unknown host
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "vhost.third"},
                                                 {"x-lyft-user-id", "123"}};
  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                           {vhdsRequestResourceName("vhost.third")}, {},
                                           vhds_stream_.get()));
  // Send an empty response back (the management server isn't aware of vhost.third)
  notifyAboutAliasResolutionFailure("4", vhds_stream_, {"my_route/vhost.third"});

  response->waitForHeaders();
  EXPECT_EQ("404", response->headers().getStatusValue());

  // The discovery completed, but the virtual host did not become available.
  test_server_->waitForCounter("http.config_test.on_demand.route_discovery_not_found", Ge(1));
  EXPECT_EQ(0, test_server_->counter("http.config_test.on_demand.route_discovery_found")->value());
  EXPECT_EQ(0, test_server_->gauge("http.config_test.on_demand.route_discovery_pending")->value());

  // Consume the ack of the resolution failure, so that the wire is known to be empty afterwards.
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get()));

  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // A repeated request for the answered domain on a new stream is answered locally from the
  // published route configuration: a 404 without a new DeltaDiscoveryRequest.
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  IntegrationStreamDecoderPtr repeated_response =
      codec_client_->makeHeaderOnlyRequest(request_headers);
  repeated_response->waitForHeaders();
  EXPECT_EQ("404", repeated_response->headers().getStatusValue());

  // Prove that the repeated request put nothing on the wire: the next DeltaDiscoveryRequest is
  // the one of a request for a different unknown domain, alone.
  Http::TestRequestHeaderMapImpl other_request_headers{{":method", "GET"},
                                                       {":path", "/"},
                                                       {":scheme", "http"},
                                                       {":authority", "vhost.fourth"},
                                                       {"x-lyft-user-id", "123"}};
  IntegrationStreamDecoderPtr other_response =
      codec_client_->makeHeaderOnlyRequest(other_request_headers);
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                           {vhdsRequestResourceName("vhost.fourth")}, {},
                                           vhds_stream_.get()));
  notifyAboutAliasResolutionFailure("5", vhds_stream_, {"my_route/vhost.fourth"});

  other_response->waitForHeaders();
  EXPECT_EQ("404", other_response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

// tests a scenario when:
//  - an RDS exchange contains a non-empty virtual_hosts array
//  - Upstream makes a request to vhost.third that cannot be resolved by the management server
//  - Management server sends a spontaneous update for vhost.first and an empty response for
//  vhost.third
//  - Upstream receives a 404 response
TEST_P(OnDemandVhdsIntegrationTest, VhdsOnDemandUpdateFailToResolveOneAliasOutOfSeveral) {
  // RDS exchange with a non-empty virtual_hosts field
  useRdsWithVhosts();

  testRouterHeaderOnlyRequestAndResponse(nullptr, 1);
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // verify that rds-based virtual host can be resolved
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/rdsone", "vhost.rds.first");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // Attempt to make a request to an unknown host
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "vhost.third"},
                                                 {"x-lyft-user-id", "123"}};
  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                           {vhdsRequestResourceName("vhost.third")}, {},
                                           vhds_stream_.get()));
  // Send an empty response back (the management server isn't aware of vhost.third)
  sendDeltaDiscoveryResponseWithUnresolvedAliases({buildVirtualHost2()}, {}, "4", vhds_stream_,
                                                  {"my_route/vhost.first"},
                                                  {"my_route/vhost.third"});

  response->waitForHeaders();
  EXPECT_EQ("404", response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

// Verify that an vhds update succeeds even when the client closes its connection
TEST_P(OnDemandVhdsIntegrationTest, VhdsOnDemandUpdateHttpConnectionCloses) {
  // RDS exchange with a non-empty virtual_hosts field
  useRdsWithVhosts();

  testRouterHeaderOnlyRequestAndResponse(nullptr, 1);
  cleanupUpstreamAndDownstream();
  EXPECT_TRUE(codec_client_->waitForDisconnect());

  // Attempt to make a request to an unknown host
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "vhost_1"},
                                                 {"x-lyft-user-id", "123"}};
  auto encoder_decoder = codec_client_->startRequest(request_headers);
  Http::RequestEncoder& encoder = encoder_decoder.first;
  IntegrationStreamDecoderPtr response = std::move(encoder_decoder.second);
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                           {vhdsRequestResourceName("vhost_1")}, {},
                                           vhds_stream_.get()));

  envoy::service::discovery::v3::DeltaDiscoveryResponse vhds_update =
      createDeltaDiscoveryResponseWithResourceNameUsedAsAlias();
  vhds_stream_->sendGrpcMessage(vhds_update);

  codec_client_->sendReset(encoder);
  ASSERT_TRUE(response->waitForReset());
  EXPECT_TRUE(codec_client_->connected());

  cleanupUpstreamAndDownstream();
}

constexpr absl::string_view VhostTemplateAfterUpdate = R"EOF(
name: {}
domains: [{}]
routes:
- match: {{ prefix: "/after_update" }}
  route: {{ cluster: "my_service" }}
)EOF";

// Verifies that after multiple vhds updates, virtual hosts from earlier updates still can receive
// updates See https://github.com/envoyproxy/envoy/issues/12158 for more details
TEST_P(OnDemandVhdsIntegrationTest, MultipleUpdates) {
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1);
  cleanupUpstreamAndDownstream();
  EXPECT_TRUE(codec_client_->waitForDisconnect());

  {
    // make first vhds request (for vhost.first)
    codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
    Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                   {":path", "/"},
                                                   {":scheme", "http"},
                                                   {":authority", "vhost.first"},
                                                   {"x-lyft-user-id", "123"}};
    IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                             {vhdsRequestResourceName("vhost.first")}, {},
                                             vhds_stream_.get()));
    sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
        Config::TestTypeUrl::get().VirtualHost, {buildVirtualHost2()}, {}, "4", vhds_stream_.get(),
        {"my_route/vhost.first"});
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                             vhds_stream_.get()));

    waitForNextUpstreamRequest(1);
    // Send response headers, and end_stream if there is no response body.
    upstream_request_->encodeHeaders(default_response_headers_, true);

    response->waitForHeaders();
    EXPECT_EQ("200", response->headers().getStatusValue());

    cleanupUpstreamAndDownstream();
    EXPECT_TRUE(codec_client_->waitForDisconnect());
  }
  {
    // make second vhds request (for vhost.second)
    codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
    Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                   {":path", "/"},
                                                   {":scheme", "http"},
                                                   {":authority", "vhost.second"},
                                                   {"x-lyft-user-id", "123"}};
    IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                             {vhdsRequestResourceName("vhost.second")}, {},
                                             vhds_stream_.get()));
    sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
        Config::TestTypeUrl::get().VirtualHost,
        {TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(
            virtualHostYaml("my_route/vhost_2", "vhost.second"))},
        {}, "4", vhds_stream_.get(), {"my_route/vhost.second"});
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                             vhds_stream_.get()));

    waitForNextUpstreamRequest(1);
    // Send response headers, and end_stream if there is no response body.
    upstream_request_->encodeHeaders(default_response_headers_, true);

    response->waitForHeaders();
    EXPECT_EQ("200", response->headers().getStatusValue());

    cleanupUpstreamAndDownstream();
    EXPECT_TRUE(codec_client_->waitForDisconnect());
  }
  {
    // Attempt to push updates for both vhost.first and vhost.second
    sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
        Config::TestTypeUrl::get().VirtualHost,
        {TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(
             fmt::format(VhostTemplateAfterUpdate, "my_route/vhost_1", "vhost.first")),
         TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(
             fmt::format(VhostTemplateAfterUpdate, "my_route/vhost_2", "vhost.second"))},
        {}, "5", vhds_stream_.get());
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                             vhds_stream_.get()));

    // verify that both virtual hosts have been updated
    testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/after_update", "vhost.first");
    cleanupUpstreamAndDownstream();
    ASSERT_TRUE(codec_client_->waitForDisconnect());

    testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/after_update", "vhost.second");
    cleanupUpstreamAndDownstream();
    ASSERT_TRUE(codec_client_->waitForDisconnect());
  }
}

// Verifies that invalid VHDS updates get rejected and do not affect subsequent updates
// see https://github.com/envoyproxy/envoy/issues/14918
TEST_P(OnDemandVhdsIntegrationTest, AttemptAddingDuplicateDomainNames) {
  // RDS exchange with a non-empty virtual_hosts field
  useRdsWithVhosts();

  testRouterHeaderOnlyRequestAndResponse(nullptr, 1);
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // A spontaneous VHDS DiscoveryResponse with duplicate domains that results in an error in the
  // ack.
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost,
      {TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(
           virtualHostYaml("my_route/vhost_1", "vhost.duplicate")),
       TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(
           virtualHostYaml("my_route/vhost_2", "vhost.duplicate"))},
      {}, "2", vhds_stream_.get());
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get(), 13,
                                           "Only unique values for domains are permitted"));

  // Another update, this time valid, should result in no errors
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost,
      {TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(
          virtualHostYaml("my_route/vhost_3", "vhost.third"))},
      {}, "2", vhds_stream_.get());
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get()));

  cleanupUpstreamAndDownstream();
}

// Verifies that when a disconnect to the xds server happens, there should be a proper upgrade to
// "*" for the VHDS subscription when the Envoy reconnects to the server and has resources that were
// fetched through the wildcard.
TEST_P(OnDemandVhdsIntegrationTest, VhdsWildcardUpgradeOnReconnect) {
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1);
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "vhost.first"},
                                                 {"x-lyft-user-id", "123"}};
  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                           {vhdsRequestResourceName("vhost.first")}, {},
                                           vhds_stream_.get()));
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost, {buildVirtualHost2()}, {}, "103", vhds_stream_.get(),
      {"my_route/vhost.first"});
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get()));

  waitForNextUpstreamRequest(1);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  response->waitForHeaders();
  EXPECT_EQ("200", response->headers().getStatusValue());
  cleanupUpstreamAndDownstream();

  if (routeConfigType() == RouteConfigType::Rds) {
    EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().RouteConfiguration, "",
                                        {"my_route"}, {}, {}, true));
  }

  // Disconnect VHDS stream and reconnect.
  vhds_stream_->finishGrpcStream(Grpc::Status::Internal);
  AssertionResult result = xds_connection_->waitForNewStream(*dispatcher_, vhds_stream_);
  RELEASE_ASSERT(result, result.message());
  vhds_stream_->startGrpcStream();

  // Upon reconnection, we expect re-subscriptions to "*" and "my_route/vhost.first" that was
  // obtained through the on demand request earlier.
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                           {"*", "my_route/vhost.first"}, {}, vhds_stream_.get()));
}

// End-to-end regression guard for on-demand VHDS after the switch to accept()-based routing: two
// requests to two DIFFERENT unknown virtual hosts each trigger an on-demand VHDS fetch (via
// requestOnDemandUpdate()/update()), and both must be routed and resolved. VHDS declares
// accept("my_route/*") for routing, so on-demand virtual-host names under that route configuration
// are delivered to the subscription and the requests succeed.
TEST_P(OnDemandVhdsIntegrationTest, VhdsTwoOnDemandVirtualHostsRouteResponses) {
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1);
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // First on-demand virtual host: vhost.first.
  {
    codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
    Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                   {":path", "/"},
                                                   {":scheme", "http"},
                                                   {":authority", "vhost.first"},
                                                   {"x-lyft-user-id", "123"}};
    IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                             {vhdsRequestResourceName("vhost.first")}, {},
                                             vhds_stream_.get()));
    sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
        Config::TestTypeUrl::get().VirtualHost, {buildVirtualHost2()}, {}, "2", vhds_stream_.get(),
        {"my_route/vhost.first"});
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                             vhds_stream_.get()));
    waitForNextUpstreamRequest(1);
    upstream_request_->encodeHeaders(default_response_headers_, true);
    response->waitForHeaders();
    EXPECT_EQ("200", response->headers().getStatusValue());
    cleanupUpstreamAndDownstream();
    ASSERT_TRUE(codec_client_->waitForDisconnect());
  }

  // Second on-demand virtual host: vhost.second, a DIFFERENT name -> a second append() on the same
  // subscription. Its response must also be routed for the request to succeed.
  {
    codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
    Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                   {":path", "/"},
                                                   {":scheme", "http"},
                                                   {":authority", "vhost.second"},
                                                   {"x-lyft-user-id", "123"}};
    IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                             {vhdsRequestResourceName("vhost.second")}, {},
                                             vhds_stream_.get()));
    sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
        Config::TestTypeUrl::get().VirtualHost,
        {TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(
            virtualHostYaml("my_route/vhost_2", "vhost.second"))},
        {}, "3", vhds_stream_.get(), {"my_route/vhost.second"});
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                             vhds_stream_.get()));
    waitForNextUpstreamRequest(1);
    upstream_request_->encodeHeaders(default_response_headers_, true);
    response->waitForHeaders();
    EXPECT_EQ("200", response->headers().getStatusValue());
    cleanupUpstreamAndDownstream();
    ASSERT_TRUE(codec_client_->waitForDisconnect());
  }
}

TEST_P(OnDemandVhdsIntegrationTest, VhdsOnDemandUpdateWithTrailersOnly) {
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1);
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "POST"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "vhost.first"},
                                                 {"x-lyft-user-id", "123"}};
  auto encoder_decoder = codec_client_->startRequest(request_headers);
  Http::RequestEncoder& encoder = encoder_decoder.first;
  IntegrationStreamDecoderPtr response = std::move(encoder_decoder.second);
  test_server_->waitForGauge("http.config_test.on_demand.route_discovery_pending", Eq(1));

  // Send trailers without body data while route discovery is paused in StopIteration.
  Http::TestRequestTrailerMapImpl request_trailers{{"x-trailer", "trailer-value"}};
  codec_client_->sendTrailers(encoder, request_trailers);
  test_server_->waitForWorkerThreads();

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
  EXPECT_EQ("", upstream_request_->body().toString());
  ASSERT_NE(nullptr, upstream_request_->trailers());
  EXPECT_EQ("trailer-value", upstream_request_->trailers()
                                 ->get(Http::LowerCaseString("x-trailer"))[0]
                                 ->value()
                                 .getStringView());
  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  cleanupUpstreamAndDownstream();
}

// Test class for VHDS on-demand updates with request bodies
class OnDemandVhdsWithBodyIntegrationTest
    : public testing::TestWithParam<std::tuple<HttpProtocolTestParams, VhdsIntegrationTestParam>>,
      public HttpIntegrationTest {
public:
  using ParamType = std::tuple<HttpProtocolTestParams, VhdsIntegrationTestParam>;

  const HttpProtocolTestParams& httpProtocolParams() const { return std::get<0>(GetParam()); }
  const VhdsIntegrationTestParam& vhdsParams() const { return std::get<1>(GetParam()); }

  Network::Address::IpVersion ipVersion() const { return std::get<0>(vhdsParams()); }
  Grpc::ClientType clientType() const { return std::get<1>(vhdsParams()); }
  bool isUnified() const { return std::get<2>(vhdsParams()) == Grpc::LegacyOrUnified::Unified; }
  RouteConfigType routeConfigType() const { return std::get<3>(vhdsParams()); }

  OnDemandVhdsWithBodyIntegrationTest()
      : HttpIntegrationTest(httpProtocolParams().downstream_protocol, httpProtocolParams().version,
                            ConfigHelper::httpProxyConfig(
                                /*downstream_is_quic=*/httpProtocolParams().downstream_protocol ==
                                Http::CodecType::HTTP3)),
        use_universal_header_validator_(httpProtocolParams().use_universal_header_validator) {
    setupHttp2ImplOverrides(httpProtocolParams().http2_implementation);
    config_helper_.addRuntimeOverride("envoy.reloadable_features.enable_universal_header_validator",
                                      use_universal_header_validator_ ? "true" : "false");
    use_lds_ = false;
    config_helper_.addRuntimeOverride("envoy.reloadable_features.unified_mux",
                                      isUnified() ? "true" : "false");
    config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.on_demand
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand
    )EOF");
  }

  void SetUp() override {
    setDownstreamProtocol(httpProtocolParams().downstream_protocol);
    setUpstreamProtocol(httpProtocolParams().upstream_protocol);
  }

  void TearDown() override { cleanUpXdsConnection(); }

  std::string virtualHostYaml(const std::string& name, const std::string& domain) {
    return fmt::format(R"EOF(
name: {}
domains: [{}]
routes:
- match: {{ prefix: "/" }}
  route: {{ cluster: "cluster_0" }}
)EOF",
                       name, domain);
  }

  std::string vhdsRequestResourceName(const std::string& host_header) {
    return "my_route/" + host_header;
  }

  envoy::config::route::v3::VirtualHost buildVirtualHost(const std::string& name,
                                                         const std::string& domain) {
    return TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(
        virtualHostYaml(name, domain));
  }

  void initialize() override {
    setUpstreamCount(2);                         // xds_cluster and cluster_0
    setUpstreamProtocol(Http::CodecType::HTTP2); // xDS uses gRPC uses HTTP2

    const auto ip_version = httpProtocolParams().version;
    config_helper_.addConfigModifier([this, ip_version](
                                         envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      // Add xds_cluster for VHDS
      auto* xds_cluster = bootstrap.mutable_static_resources()->add_clusters();
      xds_cluster->MergeFrom(ConfigHelper::buildStaticCluster(
          "xds_cluster", /*port=*/0, Network::Test::getLoopbackAddressString(ip_version)));
      ConfigHelper::setHttp2(*xds_cluster);

      auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
      auto* filter_chain = listener->mutable_filter_chains(0);
      auto* config_blob = filter_chain->mutable_filters(0)->mutable_typed_config();

      ASSERT_TRUE(config_blob->Is<envoy::extensions::filters::network::http_connection_manager::v3::
                                      HttpConnectionManager>());
      auto hcm_config = MessageUtil::anyConvert<
          envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager>(
          *config_blob);

      if (routeConfigType() == RouteConfigType::Rds) {
        // Use RDS instead of static route_config so Envoy connects to xDS server.
        hcm_config.clear_route_config();
        auto* rds_config = hcm_config.mutable_rds();
        rds_config->set_route_config_name("my_route");
        auto* rds_config_source = rds_config->mutable_config_source();
        rds_config_source->mutable_api_config_source()->set_api_type(
            envoy::config::core::v3::ApiConfigSource::GRPC);
        rds_config_source->mutable_api_config_source()
            ->add_grpc_services()
            ->mutable_envoy_grpc()
            ->set_cluster_name("xds_cluster");
      } else {
        // Use static route, and set the VHDS so it uses the xds_cluster.
        hcm_config.clear_rds();
        auto* route_config = hcm_config.mutable_route_config();
        route_config->set_name("my_route");
        route_config->clear_virtual_hosts();
        auto* vhds_config_source = route_config->mutable_vhds()->mutable_config_source();
        vhds_config_source->mutable_api_config_source()->set_api_type(
            envoy::config::core::v3::ApiConfigSource::DELTA_GRPC);
        vhds_config_source->mutable_api_config_source()
            ->add_grpc_services()
            ->mutable_envoy_grpc()
            ->set_cluster_name("xds_cluster");
      }

      std::ignore = config_blob->PackFrom(hcm_config);
    });

    // The listener warms on the route configuration's xDS init targets (RDS, then VHDS), which
    // are served below by this thread. Waiting for the listener before serving them only returns
    // once the initial_fetch_timeout (15s) gives up on each of them.
    defer_listener_finalization_ = true;
    HttpIntegrationTest::initialize();

    // Set up xDS connection (xds_cluster is the second cluster, so it maps to fake_upstreams_[1])
    auto result = fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, xds_connection_);
    RELEASE_ASSERT(result, result.message());

    if (routeConfigType() == RouteConfigType::Rds) {
      result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
      RELEASE_ASSERT(result, result.message());
      xds_stream_->startGrpcStream();

      EXPECT_TRUE(compareSotwDiscoveryRequest(Config::TestTypeUrl::get().RouteConfiguration, "",
                                              {"my_route"}, true));
      // Set a RouteConfiguration with dynamic VHDS.
      envoy::config::route::v3::RouteConfiguration route_config;
      route_config.set_name("my_route");
      auto* vhds_config_source = route_config.mutable_vhds()->mutable_config_source();
      vhds_config_source->mutable_api_config_source()->set_api_type(
          envoy::config::core::v3::ApiConfigSource::DELTA_GRPC);
      vhds_config_source->mutable_api_config_source()
          ->add_grpc_services()
          ->mutable_envoy_grpc()
          ->set_cluster_name("xds_cluster");
      sendSotwDiscoveryResponse<envoy::config::route::v3::RouteConfiguration>(
          Config::TestTypeUrl::get().RouteConfiguration, {route_config}, "1");
    }

    result = xds_connection_->waitForNewStream(*dispatcher_, vhds_stream_);
    RELEASE_ASSERT(result, result.message());
    vhds_stream_->startGrpcStream();

    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                             vhds_stream_.get()));

    // Deliver the initial VHDS response the route configuration is warming on, then wait for the
    // listener to finish warming and the workers to start serving it.
    sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
        Config::TestTypeUrl::get().VirtualHost,
        {buildVirtualHost("my_route/vhost_0", "vhost.first")}, {}, "1", vhds_stream_.get());
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                             vhds_stream_.get()));
    test_server_->waitUntilListenersReady();
    test_server_->waitForGauge("listener_manager.workers_started", testing::Eq(1));
    registerTestServerPorts({"http"});
  }

  FakeStreamPtr vhds_stream_;

protected:
  const bool use_universal_header_validator_;
};

INSTANTIATE_TEST_SUITE_P(
    ProtocolsAndGrpcTypes, OnDemandVhdsWithBodyIntegrationTest,
    testing::Combine(
        testing::ValuesIn(HttpProtocolIntegrationTest::getProtocolTestParamsWithoutHTTP3()),
        VHDS_INTEGRATION_PARAMS),
    [](const testing::TestParamInfo<std::tuple<HttpProtocolTestParams, VhdsIntegrationTestParam>>&
           info) {
      return absl::StrCat(
          HttpProtocolIntegrationTest::protocolTestParamsToString(
              testing::TestParamInfo<HttpProtocolTestParams>(std::get<0>(info.param), 0)),
          "_",
          vhdsTestParamsToString(
              testing::TestParamInfo<VhdsIntegrationTestParam>(std::get<1>(info.param), 0)));
    });

// Test VHDS on-demand update with a request body
TEST_P(OnDemandVhdsWithBodyIntegrationTest, VhdsOnDemandUpdateWithBody) {
  // TODO(wdauchy): Fix Unified mux to properly handle on-demand VHDS updates.
  if (isUnified()) {
    GTEST_SKIP() << "Unified mux times out when processing on-demand VHDS updates";
  }
  initialize();
  // Make a request with body to an unknown virtual host
  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "POST"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "vhost.with.body"},
                                                 {"x-lyft-user-id", "123"}};
  const std::string request_body = "test request body";
  IntegrationStreamDecoderPtr response =
      codec_client_->makeRequestWithBody(request_headers, request_body, true);

  // Verify VHDS on-demand request is sent
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                           {vhdsRequestResourceName("vhost.with.body")}, {},
                                           vhds_stream_.get()));

  // Send VHDS response with the virtual host
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost,
      {buildVirtualHost("my_route/vhost_with_body", "vhost.with.body")}, {}, "2",
      vhds_stream_.get(), {"my_route/vhost.with.body"});

  // Wait for VHDS ACK to ensure the response is processed
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get()));

  // Wait for upstream request (cluster_0 is the first cluster, so it maps to fake_upstreams_[0])
  waitForNextUpstreamRequest(0);

  // Verify the request body was received correctly
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(request_body, upstream_request_->body().toString());

  // Send response
  upstream_request_->encodeHeaders(default_response_headers_, true);

  response->waitForHeaders();
  EXPECT_EQ("200", response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

// Test class for VHDS subscribing to an xdstp default virtual host collection
// (default_resource_locator). On-demand virtual host discovery is disabled in this
// mode.
class VhdsXdstpCollectionIntegrationTest : public HttpIntegrationTest,
                                           public testing::TestWithParam<VhdsIntegrationTestParam> {
public:
  VhdsXdstpCollectionIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP2, ipVersion(), config()) {
    use_lds_ = false;
    config_helper_.addRuntimeOverride("envoy.reloadable_features.unified_mux",
                                      isUnified() ? "true" : "false");
  }

  Network::Address::IpVersion ipVersion() const { return std::get<0>(GetParam()); }
  Grpc::ClientType clientType() const { return std::get<1>(GetParam()); }
  bool isUnified() const { return std::get<2>(GetParam()) == Grpc::LegacyOrUnified::Unified; }
  RouteConfigType routeConfigType() const { return std::get<3>(GetParam()); }

  void TearDown() override { cleanUpXdsConnection(); }

  std::string virtualHostYaml(const std::string& name, const std::string& domain) {
    return fmt::format(VhostTemplate, name, domain);
  }

  std::string collectionResourceName(const std::string& domain) {
    return "xdstp://test/envoy.config.route.v3.VirtualHost/default/" + domain;
  }

  void initialize() override {
    config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.on_demand
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand
    )EOF");

    if (routeConfigType() == RouteConfigType::Static) {
      config_helper_.addConfigModifier(
          [&](envoy::extensions::filters::network::http_connection_manager::v3::
                  HttpConnectionManager& hcm) -> void {
            hcm.clear_rds();
            auto* route_config = hcm.mutable_route_config();
            route_config->CopyFrom(
                TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
                    RdsConfigWithXdstpDefaultCollection));
          });
    }

    setUpstreamCount(2);
    setUpstreamProtocol(Http::CodecType::HTTP2);

    defer_listener_finalization_ = true;
    HttpIntegrationTest::initialize();

    AssertionResult result =
        fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, xds_connection_);
    RELEASE_ASSERT(result, result.message());

    if (routeConfigType() == RouteConfigType::Rds) {
      result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
      RELEASE_ASSERT(result, result.message());
      xds_stream_->startGrpcStream();

      EXPECT_TRUE(compareSotwDiscoveryRequest(Config::TestTypeUrl::get().RouteConfiguration, "",
                                              {"my_route"}, true));
      sendSotwDiscoveryResponse<envoy::config::route::v3::RouteConfiguration>(
          Config::TestTypeUrl::get().RouteConfiguration,
          {TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
              RdsConfigWithXdstpDefaultCollection)},
          "1");
    }

    // VHDS opens a delta stream subscribing to the xdstp collection.
    result = xds_connection_->waitForNewStream(*dispatcher_, vhds_stream_);
    RELEASE_ASSERT(result, result.message());
    vhds_stream_->startGrpcStream();

    EXPECT_TRUE(compareDeltaDiscoveryRequest(
        Config::TestTypeUrl::get().VirtualHost,
        {"xdstp://test/envoy.config.route.v3.VirtualHost/default/*"}, {}, vhds_stream_.get()));

    // Deliver the initial virtual host via the xdstp collection response.
    sendDeltaVhdsResponse(vhds_stream_,
                          {{collectionResourceName("sni.lyft.com"),
                            TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(
                                virtualHostYaml("vhost_0", "sni.lyft.com"))}},
                          {}, "1");
    EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                             vhds_stream_.get()));

    test_server_->waitUntilListenersReady();
    registerTestServerPorts({"http"});
  }

  FakeStreamPtr vhds_stream_;
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, VhdsXdstpCollectionIntegrationTest,
                         VHDS_INTEGRATION_PARAMS, vhdsTestParamsToString);

// Verify that when default_resource_locator is configured:
// 1. VHDS subscribes to the xdstp glob collection at startup.
// 2. Virtual hosts from the initial collection response are routable.
// 3. On-demand virtual host discovery is disabled: a request to an unknown domain does NOT trigger
//    an on-demand delta request and is answered with a 404 instead.
TEST_P(VhdsXdstpCollectionIntegrationTest, OnDemandDisabledWhenUsingDefaultCollection) {
  // Confirm the virtual host delivered via the initial collection response is reachable.
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/", "sni.lyft.com");
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // Request to an unknown domain. Because on-demand discovery is disabled while subscribing to a
  // default collection, no on-demand VHDS request is issued and the request is answered locally.
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "vhost.first"},
                                                 {"x-lyft-user-id", "123"}};
  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("404", response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

class OnDemandVhdsWaitForWarmOnInitFalseIntegrationTest : public VhdsIntegrationTest {
public:
  const envoy::config::route::v3::RouteConfiguration rdsConfig() const override {
    envoy::config::route::v3::RouteConfiguration config = VhdsIntegrationTest::rdsConfig();
    config.mutable_vhds()->mutable_wait_for_warm_on_init()->set_value(false);
    return config;
  }

  void prependOnDemandFilter(const std::string& filter_yaml) {
    config_helper_.prependFilter(filter_yaml);
  }

  void initialize() override {
    prependOnDemandFilter(R"EOF(
    name: envoy.filters.http.on_demand
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand
    )EOF");
    initializeUpToInitialVhdsRequest();
    waitForListenerToServe();
  }

  void waitForMainThreadDispatcher() {
    absl::Notification done;
    test_server_->server().dispatcher().post([&done]() { done.Notify(); });
    done.WaitForNotification();
  }

  std::string vhdsUpdateAttemptStatName() const {
    return routeConfigType() == RouteConfigType::Rds
               ? "http.config_test.rds.vhds.my_route.update_attempt"
               : "vhds.my_route.update_attempt";
  }

  void expectVhdsSubscribeAndAck(const std::string& expected_resource_name) {
    envoy::service::discovery::v3::DeltaDiscoveryRequest first;
    ASSERT_TRUE(vhds_stream_->waitForGrpcMessage(*dispatcher_, first));
    EXPECT_EQ(Config::TestTypeUrl::get().VirtualHost, first.type_url());
    EXPECT_TRUE(first.resource_names_unsubscribe().empty());

    const std::set<std::string> subscribed(first.resource_names_subscribe().begin(),
                                           first.resource_names_subscribe().end());
    if (subscribed.empty()) {
      EXPECT_FALSE(first.response_nonce().empty());
      EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost,
                                               {expected_resource_name}, {}, vhds_stream_.get()));
    } else {
      EXPECT_THAT(subscribed, testing::ElementsAre(expected_resource_name));
      if (first.response_nonce().empty()) {
        EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                                 vhds_stream_.get()));
      }
    }
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, OnDemandVhdsWaitForWarmOnInitFalseIntegrationTest,
                         VHDS_INTEGRATION_PARAMS, vhdsTestParamsToString);

TEST_P(OnDemandVhdsWaitForWarmOnInitFalseIntegrationTest,
       LatchedRequestFallsThroughToOnDemandAfterUnmatchedInitialWildcard) {
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "vhost.first"},
                                                 {"x-lyft-user-id", "123"}};
  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);

  test_server_->waitForGauge("http.config_test.on_demand.route_discovery_pending", Eq(1));
  waitForMainThreadDispatcher();
  EXPECT_EQ(1, test_server_->counter(vhdsUpdateAttemptStatName())->value());

  // Initial wildcard response delivers an unrelated vhost, so vhost.first falls through to
  // per-domain on-demand VHDS discovery.
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost, {buildVirtualHost()}, {}, "1", vhds_stream_.get());
  expectVhdsSubscribeAndAck(vhdsRequestResourceName("vhost.first"));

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
  EXPECT_EQ(0, test_server_->gauge("http.config_test.on_demand.route_discovery_pending")->value());
  EXPECT_EQ(1, test_server_->counter("http.config_test.on_demand.route_discovery_found")->value());

  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());
}

class OnDemandVhdsWaitForWarmOnInitFalseOdCdsIntegrationTest
    : public OnDemandVhdsWaitForWarmOnInitFalseIntegrationTest {
public:
  void initialize() override {
    prependOnDemandFilter(R"EOF(
    name: envoy.filters.http.on_demand
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand
      odcds:
        source:
          api_config_source:
            api_type: DELTA_GRPC
            grpc_services:
              envoy_grpc:
                cluster_name: xds_cluster
        timeout: "2.5s"
    )EOF");
    initializeUpToInitialVhdsRequest();
    dynamic_cluster_upstream_idx_ = fake_upstreams_.size();
    addFakeUpstream(Http::CodecType::HTTP2);
    dynamic_cluster_ = ConfigHelper::buildStaticCluster(
        "dynamic_cluster",
        fake_upstreams_[dynamic_cluster_upstream_idx_]->localAddress()->ip()->port(),
        Network::Test::getLoopbackAddressString(ipVersion()));
    waitForListenerToServe();
  }

  FakeStreamPtr odcds_stream_;
  std::size_t dynamic_cluster_upstream_idx_{0};
  envoy::config::cluster::v3::Cluster dynamic_cluster_;
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType,
                         OnDemandVhdsWaitForWarmOnInitFalseOdCdsIntegrationTest,
                         VHDS_INTEGRATION_PARAMS, vhdsTestParamsToString);

TEST_P(OnDemandVhdsWaitForWarmOnInitFalseOdCdsIntegrationTest,
       LatchedRequestResolvedByInitialWildcardWithFallbackAndOdCds) {
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/"},
                                                 {":scheme", "http"},
                                                 {":authority", "odcds.example.com"},
                                                 {"x-lyft-user-id", "123"}};
  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);

  test_server_->waitForGauge("http.config_test.on_demand.route_discovery_pending", Eq(1));
  waitForMainThreadDispatcher();
  EXPECT_EQ(1, test_server_->counter(vhdsUpdateAttemptStatName())->value());

  // Initial wildcard response delivers both a vhost targeting an undiscovered cluster and a
  // catch-all '*' fallback vhost without triggering per-domain VHDS requests.
  const auto vhost = TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(R"EOF(
name: my_route/odcds_vhost
domains: ["odcds.example.com"]
routes:
- match: { prefix: "/" }
  route: { cluster: "dynamic_cluster" }
)EOF");
  sendDeltaDiscoveryResponse<envoy::config::route::v3::VirtualHost>(
      Config::TestTypeUrl::get().VirtualHost,
      {vhost, TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(
                  virtualHostYaml("my_route/fallback_vhost", "\"*\""))},
      {}, "1", vhds_stream_.get());
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().VirtualHost, {}, {},
                                           vhds_stream_.get()));

  test_server_->waitForCounter("http.config_test.on_demand.route_discovery_found", Eq(1));
  test_server_->waitForGauge("http.config_test.on_demand.cluster_discovery_pending", Eq(1));
  EXPECT_EQ(1,
            test_server_->counter("http.config_test.on_demand.route_discovery_requested")->value());
  EXPECT_EQ(2, test_server_->counter(vhdsUpdateAttemptStatName())->value());

  AssertionResult result = xds_connection_->waitForNewStream(*dispatcher_, odcds_stream_);
  RELEASE_ASSERT(result, result.message());
  odcds_stream_->startGrpcStream();
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().Cluster, {"dynamic_cluster"},
                                           {}, odcds_stream_.get()));
  sendDeltaDiscoveryResponse<envoy::config::cluster::v3::Cluster>(
      Config::TestTypeUrl::get().Cluster, {dynamic_cluster_}, {}, "1", odcds_stream_.get());
  EXPECT_TRUE(compareDeltaDiscoveryRequest(Config::TestTypeUrl::get().Cluster, {}, {},
                                           odcds_stream_.get()));

  waitForNextUpstreamRequest(dynamic_cluster_upstream_idx_);
  EXPECT_TRUE(upstream_request_->complete());
  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(
      1, test_server_->counter("http.config_test.on_demand.cluster_discovery_available")->value());

  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // Subsequent requests for arbitrary unmatched domains match the catch-all '*' vhost immediately
  // without issuing any on-demand discovery or VHDS requests.
  testRouterHeaderOnlyRequestAndResponse(nullptr, 1, "/", "arbitrary.unmatched.example.com");
  EXPECT_EQ(1,
            test_server_->counter("http.config_test.on_demand.route_discovery_requested")->value());
  EXPECT_EQ(2, test_server_->counter(vhdsUpdateAttemptStatName())->value());
  cleanupUpstreamAndDownstream();
  ASSERT_TRUE(codec_client_->waitForDisconnect());
}

} // namespace
} // namespace Envoy

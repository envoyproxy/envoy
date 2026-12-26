#include "test/integration/integration_admin_test.h"

#include <string>

#include "envoy/admin/v3/config_dump.pb.h"
#include "envoy/common/optref.h"
#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/metrics/v3/stats.pb.h"
#include "envoy/config/route/v3/route.pb.h"
#include "envoy/http/header_map.h"

#include "source/common/common/fmt.h"
#include "source/common/config/api_version.h"
#include "source/common/profiler/profiler.h"
#include "source/common/stats/histogram_impl.h"
#include "source/common/stats/stats_matcher_impl.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/integration/socket_interface_swap.h"
#include "test/integration/utility.h"
#include "test/test_common/stats_utility.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "absl/synchronization/notification.h"
#include "gtest/gtest.h"
#include "spdlog/spdlog.h"

using testing::ContainsRegex;
using testing::Eq;
using testing::HasSubstr;
using testing::Not;

namespace Envoy {

INSTANTIATE_TEST_SUITE_P(Protocols, IntegrationAdminTest,
                         testing::ValuesIn(HttpProtocolIntegrationTest::getProtocolTestParams(
                             {Http::CodecType::HTTP1, Http::CodecType::HTTP2},
                             {Http::CodecType::HTTP1})),
                         HttpProtocolIntegrationTest::protocolTestParamsToString);

namespace {

absl::string_view contentType(const BufferingStreamDecoderPtr& response) {
  const Http::HeaderEntry* entry = response->headers().ContentType();
  if (entry == nullptr) {
    return "(null)";
  }
  return entry->value().getStringView();
}

} // namespace

TEST_P(IntegrationAdminTest, AdminLogging) {
  initialize();

  BufferingStreamDecoderPtr response;
  EXPECT_EQ("200", request("admin", "POST", "/logging", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_THAT(response->headers(),
              ContainsHeader(Http::Headers::get().XContentTypeOptions, "nosniff"));

  // Bad level
  EXPECT_EQ("400", request("admin", "POST", "/logging?level=blah", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_THAT(response->headers(),
              ContainsHeader(Http::Headers::get().XContentTypeOptions, "nosniff"));
  EXPECT_THAT(response->body(), HasSubstr("error: unknown logger level\n"));

  // Bad logger
  EXPECT_EQ("400", request("admin", "POST", "/logging?blah=info", response));
  EXPECT_THAT(response->body(), HasSubstr("error: unknown logger name\n"));

  // Invalid number of query parameters
  EXPECT_EQ("400", request("admin", "POST", "/logging?level=blah&assert=trace", response));
  EXPECT_THAT(response->body(), HasSubstr("error: invalid number of parameters\n"));

  // This is going to stomp over custom log levels that are set on the command line.
  EXPECT_EQ("200", request("admin", "POST", "/logging?level=warning", response));
  for (const Logger::Logger& logger : Logger::Registry::loggers()) {
    EXPECT_EQ("warning", logger.levelString());
  }

  // Change particular log level.
  EXPECT_EQ("200", request("admin", "POST", "/logging?assert=trace", response));
  EXPECT_EQ(spdlog::level::trace, Logger::Registry::getLog(Logger::Id::assert).level());

  // Change particular log level.
  EXPECT_EQ("400", request("admin", "POST", "/logging?assert=blah", response));

  // Multiple loggers at once with bad logger name.
  EXPECT_EQ("400",
            request("admin", "POST",
                    "/logging?paths=blah:debug,assert:debug,admin:debug,config:debug", response));
  EXPECT_THAT(response->body(), HasSubstr("error: unknown logger name\n"));
  EXPECT_EQ(spdlog::level::trace, Logger::Registry::getLog(Logger::Id::assert).level());

  // Multiple loggers at once with bad logger level.
  EXPECT_EQ("400", request("admin", "POST", "/logging?paths=assert:blah,admin:debug,config:debug",
                           response));
  EXPECT_THAT(response->body(), HasSubstr("error: unknown logger level\n"));
  EXPECT_EQ(spdlog::level::trace, Logger::Registry::getLog(Logger::Id::assert).level());

  // Multiple loggers at once with empty logger name or empty logger level.
  const absl::string_view bad_loggers[] = {
      ":debug",
      "init:",
  };
  for (auto bad_logger : bad_loggers) {
    EXPECT_EQ("400", request("admin", "POST",
                             fmt::format("/logging?paths=assert:debug,admin:debug,config:debug,{}",
                                         bad_logger),
                             response));
    EXPECT_THAT(response->body(), HasSubstr("error: empty logger name or empty logger level\n"));
    EXPECT_EQ(spdlog::level::trace, Logger::Registry::getLog(Logger::Id::assert).level());
  }

  // Multiple loggers at once
  EXPECT_EQ("200", request("admin", "POST", "/logging?paths=assert:trace,admin:trace,config:trace",
                           response));
  EXPECT_EQ(spdlog::level::trace, Logger::Registry::getLog(Logger::Id::assert).level());
  EXPECT_EQ(spdlog::level::trace, Logger::Registry::getLog(Logger::Id::admin).level());
  EXPECT_EQ(spdlog::level::trace, Logger::Registry::getLog(Logger::Id::config).level());

  spdlog::string_view_t level_name = spdlog::level::level_string_views[default_log_level_];
  EXPECT_EQ("200",
            request("admin", "POST", fmt::format("/logging?level={}", level_name), response));
  for (const Logger::Logger& logger : Logger::Registry::loggers()) {
    EXPECT_EQ(level_name, logger.levelString());
  }
}

TEST_P(IntegrationAdminTest, Admin) {
  // The `usedonly` assertions below expect no histograms, which only holds until the first stats
  // flush merges the admin request/connection histograms into the parent store and marks them
  // used. The default 5s flush interval is shorter than a slow run of this test, so push it out to
  // the configurable maximum (the proto caps this just under 5m) rather than racing the timer.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    bootstrap.mutable_stats_flush_interval()->set_seconds(299);
  });
  initialize();

  BufferingStreamDecoderPtr response;
  EXPECT_EQ("404", request("admin", "GET", "/notfound", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_THAT(response->body(), HasSubstr("invalid path. admin commands are:"));

  EXPECT_EQ("200", request("admin", "GET", "/help", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_THAT(response->body(), HasSubstr("admin commands are:"));

  EXPECT_EQ("200", request("admin", "GET", "/", response));
#ifdef ENVOY_ADMIN_HTML
  EXPECT_EQ("text/html; charset=UTF-8", contentType(response));
  EXPECT_THAT(response->body(), HasSubstr("<title>Envoy Admin</title>"));
#else
  EXPECT_EQ("text/plain", contentType(response));
  EXPECT_THAT(response->body(), HasSubstr("HTML output was disabled"));
#endif

  EXPECT_EQ("200", request("admin", "GET", "/server_info", response));
  EXPECT_EQ("application/json", contentType(response));

  EXPECT_EQ("200", request("admin", "GET", "/ready", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));

  EXPECT_EQ("200", request("admin", "GET", "/stats", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));

  // Our first attempt to get recent lookups will get the error message as they
  // are off by default.
  EXPECT_EQ("200", request("admin", "GET", "/stats/recentlookups", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_THAT(response->body(), HasSubstr("Lookup tracking is not enabled"));

  // Now enable recent-lookups tracking and check that we get a count.
  EXPECT_EQ("200", request("admin", "POST", "/stats/recentlookups/enable", response));
  EXPECT_EQ("200", request("admin", "GET", "/stats/recentlookups", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_TRUE(absl::StartsWith(response->body(), "   Count Lookup\n")) << response->body();
  EXPECT_THAT(response->body(), ContainsRegex("total: [1-9][0-9]*\n"));

  // Now disable recent-lookups tracking and check that we get the error again.
  EXPECT_EQ("200", request("admin", "POST", "/stats/recentlookups/disable", response));
  EXPECT_EQ("200", request("admin", "GET", "/stats/recentlookups", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_THAT(response->body(), HasSubstr("Lookup tracking is not enabled"));

  EXPECT_EQ("200", request("admin", "GET", "/stats?usedonly", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));

  // Testing a filter with no matches
  EXPECT_EQ("200", request("admin", "GET", "/stats?filter=foo", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));

  // Testing a filter with matches
  EXPECT_EQ("200", request("admin", "GET", "/stats?filter=server", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));

  EXPECT_EQ("200", request("admin", "GET", "/stats?filter=server&usedonly", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));

  EXPECT_EQ("200", request("admin", "GET", "/stats?format=json&usedonly", response));
  EXPECT_EQ("application/json", contentType(response));
  validateStatsJson(response->body(), 0);

  EXPECT_EQ("400", request("admin", "GET", "/stats?format=blah", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));

  EXPECT_EQ("200", request("admin", "GET", "/stats?format=json", response));
  EXPECT_EQ("application/json", contentType(response));
  validateStatsJson(response->body(), 1);

  // Filtering stats by a regex with one match should return just that match.
  EXPECT_EQ("200",
            request("admin", "GET", "/stats?format=json&filter=^server\\.version$", response));
  EXPECT_EQ("application/json", contentType(response));
  validateStatsJson(response->body(), 0);
  EXPECT_THAT("{\"stats\":[{\"name\":\"server.version\",\"value\":0}]}",
              JsonStringEq(response->body()));

  // Filtering stats by a non-full-string regex should also return just that match.
  EXPECT_EQ("200", request("admin", "GET", "/stats?format=json&filter=server\\.version", response));
  EXPECT_EQ("application/json", contentType(response));
  validateStatsJson(response->body(), 0);
  EXPECT_THAT("{\"stats\":[{\"name\":\"server.version\",\"value\":0}]}",
              JsonStringEq(response->body()));

  // Filtering stats by a regex with no matches (".*not_intended_to_appear.*") should return a
  // valid, empty, stats array.
  EXPECT_EQ("200",
            request("admin", "GET", "/stats?format=json&filter=not_intended_to_appear", response));
  EXPECT_EQ("application/json", contentType(response));
  validateStatsJson(response->body(), 0);
  EXPECT_THAT(response->body(), Eq("{\"stats\":[]}"));

  EXPECT_EQ("200", request("admin", "GET", "/stats?format=prometheus", response));
  EXPECT_THAT(response->body(),
              HasSubstr("envoy_http_downstream_rq_xx{envoy_http_conn_manager_prefix=\"admin\","
                        "envoy_response_code_class=\"4\"} 2\n"));
  EXPECT_THAT(response->body(), HasSubstr("# TYPE envoy_http_downstream_rq_xx counter\n"));
  EXPECT_THAT(response->body(),
              HasSubstr("envoy_listener_admin_http_downstream_rq_xx{envoy_http_conn_manager_prefix="
                        "\"admin\",envoy_response_code_class=\"4\"} 2\n"));
  EXPECT_THAT(response->body(), HasSubstr("# TYPE envoy_cluster_upstream_cx_active gauge\n"));
  EXPECT_THAT(response->body(),
              HasSubstr("envoy_cluster_upstream_cx_active{envoy_cluster_name=\"cluster_0\"} 0\n"));

  // Test that a specific bucket config is applied. Buckets 1-4 (inclusive) are set in initialize().
  for (int i = 1; i <= 4; i++) {
    EXPECT_THAT(
        response->body(),
        HasSubstr(fmt::format("envoy_cluster_upstream_cx_connect_ms_bucket{{envoy_cluster_name="
                              "\"cluster_0\",le=\"{}\"}} 0\n",
                              i)));
  }

  // Test that other histograms use the default buckets.
  for (double bucket : Stats::HistogramSettingsImpl::defaultBuckets()) {
    EXPECT_THAT(
        response->body(),
        HasSubstr(fmt::format("envoy_cluster_upstream_cx_length_ms_bucket{{envoy_cluster_name="
                              "\"cluster_0\",le=\"{0:.32g}\"}} 0\n",
                              bucket)));
  }

  EXPECT_EQ("200", request("admin", "GET", "/stats/prometheus", response));
  EXPECT_THAT(response->body(),
              HasSubstr("envoy_http_downstream_rq_xx{envoy_http_conn_manager_prefix=\"admin\","
                        "envoy_response_code_class=\"4\"} 2\n"));
  EXPECT_THAT(response->body(), HasSubstr("# TYPE envoy_http_downstream_rq_xx counter\n"));
  EXPECT_THAT(response->body(),
              HasSubstr("envoy_listener_admin_http_downstream_rq_xx{envoy_http_conn_manager_prefix="
                        "\"admin\",envoy_response_code_class=\"4\"} 2\n"));
  EXPECT_THAT(response->body(), HasSubstr("# TYPE envoy_cluster_upstream_cx_active gauge\n"));
  EXPECT_THAT(response->body(),
              HasSubstr("envoy_cluster_upstream_cx_active{envoy_cluster_name=\"cluster_0\"} 0\n"));

  EXPECT_EQ("200", request("admin", "GET", "/clusters", response));
  EXPECT_THAT(response->body(), HasSubstr("added_via_api"));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));

  EXPECT_EQ("200", request("admin", "GET", "/clusters?format=json", response));
  EXPECT_EQ("application/json", contentType(response));
  EXPECT_OK(Json::Factory::loadFromString(response->body()).status());

  EXPECT_EQ("400", request("admin", "POST", "/cpuprofiler", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));

  EXPECT_EQ("200", request("admin", "GET", "/hot_restart_version", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));

  EXPECT_EQ("200", request("admin", "POST", "/reset_counters", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));

  EXPECT_EQ("200", request("admin", "POST", "/stats/recentlookups/enable", response));
  EXPECT_EQ("200", request("admin", "POST", "/stats/recentlookups/clear", response));
  EXPECT_EQ("200", request("admin", "GET", "/stats/recentlookups", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));

  switch (GetParam().downstream_protocol) {
  case Http::CodecType::HTTP1:
    EXPECT_EQ("   Count Lookup\n"
              "\n"
              "total: 0\n",
              response->body());
    break;
  case Http::CodecType::HTTP2:
    EXPECT_EQ("   Count Lookup\n"
              "\n"
              "total: 0\n",
              response->body());
    break;
  case Http::CodecType::HTTP3:
    PANIC("not implemented");
  }

  EXPECT_EQ("200", request("admin", "GET", "/certs", response));
  EXPECT_EQ("application/json", contentType(response));

  EXPECT_EQ("200", request("admin", "GET", "/runtime", response));
  EXPECT_EQ("application/json", contentType(response));

  EXPECT_EQ("200", request("admin", "POST", "/runtime_modify?foo=bar&foo1=bar1", response));

  EXPECT_EQ("200", request("admin", "GET", "/runtime?format=json", response));
  EXPECT_EQ("application/json", contentType(response));

  Json::ObjectSharedPtr json = Json::Factory::loadFromString(response->body()).value();
  auto entries = json->getObject("entries").value();
  auto foo_obj = entries->getObject("foo").value();
  EXPECT_EQ("bar", *foo_obj->getString("final_value"));
  auto foo1_obj = entries->getObject("foo1").value();
  EXPECT_EQ("bar1", *foo1_obj->getString("final_value"));

  EXPECT_EQ("200", request("admin", "GET", "/listeners", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  auto listeners = test_server_->server().listenerManager().listeners();
  auto listener_it = listeners.cbegin();
  for (; listener_it != listeners.end(); ++listener_it) {
    for (auto& socket_factory : listener_it->get().listenSocketFactories()) {
      EXPECT_THAT(response->body(),
                  HasSubstr(fmt::format("{}::{}", listener_it->get().name(),
                                        socket_factory->localAddress()->asString())));
    }
  }

  EXPECT_EQ("200", request("admin", "GET", "/listeners?format=json", response));
  EXPECT_EQ("application/json", contentType(response));

  json = Json::Factory::loadFromString(response->body()).value();
  std::vector<Json::ObjectSharedPtr> listener_info =
      json->getObjectArray("listener_statuses").value();
  auto listener_info_it = listener_info.cbegin();
  listeners = test_server_->server().listenerManager().listeners();
  listener_it = listeners.cbegin();
  for (; listener_info_it != listener_info.end() && listener_it != listeners.end();
       ++listener_info_it, ++listener_it) {
    auto local_address = (*listener_info_it)->getObject("local_address").value();
    auto socket_address = local_address->getObject("socket_address").value();
    EXPECT_EQ(
        listener_it->get().listenSocketFactories()[0]->localAddress()->ip()->addressAsString(),
        *socket_address->getString("address"));
    EXPECT_EQ(listener_it->get().listenSocketFactories()[0]->localAddress()->ip()->port(),
              *socket_address->getInteger("port_value"));

    std::vector<Json::ObjectSharedPtr> additional_local_addresses =
        (*listener_info_it)->getObjectArray("additional_local_addresses").value();
    for (std::vector<Json::ObjectSharedPtr>::size_type i = 0; i < additional_local_addresses.size();
         i++) {
      auto socket_address = *additional_local_addresses[i]->getObject("socket_address");
      EXPECT_EQ(listener_it->get()
                    .listenSocketFactories()[i + 1]
                    ->localAddress()
                    ->ip()
                    ->addressAsString(),
                *socket_address->getString("address"));
      EXPECT_EQ(listener_it->get().listenSocketFactories()[i + 1]->localAddress()->ip()->port(),
                *socket_address->getInteger("port_value"));
    }
  }

  EXPECT_EQ("200", request("admin", "GET", "/config_dump", response));
  EXPECT_EQ("application/json", contentType(response));
  json = Json::Factory::loadFromString(response->body()).value();
  size_t index = 0;
  const std::string expected_types[] = {"type.googleapis.com/envoy.admin.v3.BootstrapConfigDump",
                                        "type.googleapis.com/envoy.admin.v3.ClustersConfigDump",
                                        "type.googleapis.com/envoy.admin.v3.ListenersConfigDump",
                                        "type.googleapis.com/envoy.admin.v3.ScopedRoutesConfigDump",
                                        "type.googleapis.com/envoy.admin.v3.RoutesConfigDump",
                                        "type.googleapis.com/envoy.admin.v3.SecretsConfigDump"};

  auto array = json->getObjectArray("configs").value();
  for (const Json::ObjectSharedPtr& obj_ptr : array) {
    EXPECT_TRUE(expected_types[index].compare(*obj_ptr->getString("@type")) == 0);
    index++;
  }

  // Validate we can parse as proto.
  envoy::admin::v3::ConfigDump config_dump;
  TestUtility::loadFromJson(response->body(), config_dump);
  EXPECT_EQ(6, config_dump.configs_size());

  // .. and that we can unpack one of the entries.
  envoy::admin::v3::RoutesConfigDump route_config_dump;
  std::ignore = config_dump.configs(4).UnpackTo(&route_config_dump);
  envoy::config::route::v3::RouteConfiguration route_config;
  EXPECT_TRUE(route_config_dump.static_route_configs(0).route_config().UnpackTo(&route_config));
  EXPECT_EQ("route_config_0", route_config.name());

  envoy::admin::v3::SecretsConfigDump secret_config_dump;
  std::ignore = config_dump.configs(5).UnpackTo(&secret_config_dump);
  EXPECT_EQ("secret_static_0", secret_config_dump.static_secrets(0).name());

  EXPECT_EQ("200", request("admin", "GET", "/config_dump?include_eds", response));
  EXPECT_EQ("application/json", contentType(response));
  json = Json::Factory::loadFromString(response->body()).value();
  index = 0;
  const std::string expected_types_eds[] = {
      "type.googleapis.com/envoy.admin.v3.BootstrapConfigDump",
      "type.googleapis.com/envoy.admin.v3.ClustersConfigDump",
      "type.googleapis.com/envoy.admin.v3.EndpointsConfigDump",
      "type.googleapis.com/envoy.admin.v3.ListenersConfigDump",
      "type.googleapis.com/envoy.admin.v3.ScopedRoutesConfigDump",
      "type.googleapis.com/envoy.admin.v3.RoutesConfigDump",
      "type.googleapis.com/envoy.admin.v3.SecretsConfigDump"};

  array = json->getObjectArray("configs").value();
  for (const Json::ObjectSharedPtr& obj_ptr : array) {
    EXPECT_TRUE(expected_types_eds[index].compare(*obj_ptr->getString("@type")) == 0);
    index++;
  }

  // Validate we can parse as proto.
  envoy::admin::v3::ConfigDump config_dump_with_eds;
  TestUtility::loadFromJson(response->body(), config_dump_with_eds);
  EXPECT_EQ(7, config_dump_with_eds.configs_size());

  EXPECT_EQ("200", request("admin", "GET", "/config_dump?name_regex=route_config_0", response));
  EXPECT_EQ("application/json", contentType(response));
  envoy::admin::v3::ConfigDump name_filtered_config_dump;
  TestUtility::loadFromJson(response->body(), name_filtered_config_dump);
  EXPECT_EQ(6, config_dump.configs_size());

  // SecretsConfigDump should have been totally filtered away.
  secret_config_dump.Clear();
  std::ignore = name_filtered_config_dump.configs(5).UnpackTo(&secret_config_dump);
  EXPECT_EQ(secret_config_dump.static_secrets().size(), 0);

  response = IntegrationUtil::makeSingleRequest(lookupPort("admin"), "POST",
                                                "/drain_listeners?inboundonly", "",
                                                downstreamProtocol(), version_);
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_EQ("OK\n", response->body());

  // Validate that the listener stopped stat is not used and still zero.
  EXPECT_FALSE(test_server_->counter("listener_manager.listener_stopped")->used());
  EXPECT_EQ(0, test_server_->counter("listener_manager.listener_stopped")->value());

  // Now validate that the drain_listeners stops the listeners.
  response = IntegrationUtil::makeSingleRequest(lookupPort("admin"), "POST", "/drain_listeners", "",
                                                downstreamProtocol(), version_);
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_EQ("OK\n", response->body());

  test_server_->waitForCounter("listener_manager.listener_stopped", Eq(1));
}

// The bootstrap config dump reports the node's live dynamic context params, which bootstrap
// extensions set via the context provider and which otherwise only appear in xDS discovery
// requests.
TEST_P(IntegrationAdminTest, ConfigDumpNodeDynamicParameters) {
  initialize();

  absl::Status status;
  absl::Notification param_set;
  test_server_->server().dispatcher().post([&]() {
    status = test_server_->server().localInfo().contextProvider().setDynamicContextParam(
        "type.googleapis.com/some.resource.Type", "some_key", "some_value");
    param_set.Notify();
  });
  param_set.WaitForNotification();
  ASSERT_OK(status);

  BufferingStreamDecoderPtr response;
  EXPECT_EQ("200", request("admin", "GET", "/config_dump?mask=bootstrap", response));
  envoy::admin::v3::ConfigDump config_dump;
  TestUtility::loadFromJson(response->body(), config_dump);
  ASSERT_EQ(1, config_dump.configs_size());
  envoy::admin::v3::BootstrapConfigDump bootstrap_dump;
  ASSERT_TRUE(config_dump.configs(0).UnpackTo(&bootstrap_dump));
  const auto& dynamic_params = bootstrap_dump.bootstrap().node().dynamic_parameters();
  ASSERT_TRUE(dynamic_params.contains("type.googleapis.com/some.resource.Type"));
  EXPECT_EQ("some_value",
            dynamic_params.at("type.googleapis.com/some.resource.Type").params().at("some_key"));
}

TEST_P(IntegrationAdminTest, CloseAdminKeepAliveAfterShutdown) {
  if (downstreamProtocol() != Http::CodecType::HTTP1) {
    GTEST_SKIP() << "This test checks the HTTP/1 keep-alive response.";
  }
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("admin"));
  Http::TestRequestHeaderMapImpl request_headers = {
      {":method", "GET"}, {":path", "/ready"}, {":authority", "admin"}, {":scheme", "http"}};

  auto response = codec_client_->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
  ASSERT_NE("close", response->headers().getConnectionValue());

  absl::Notification shutdown;
  test_server_->server().dispatcher().post([&]() {
    test_server_->server().shutdownAdmin();
    shutdown.Notify();
  });
  shutdown.WaitForNotification();

  response = codec_client_->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
  EXPECT_EQ("close", response->headers().getConnectionValue());
}

// Test Prometheus protobuf format with content negotiation via Accept header, and
// correct response content type.
TEST_P(IntegrationAdminTest, AdminPrometheusProtobufFormat) {
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("admin"));

  Http::TestRequestHeaderMapImpl request_headers = {
      {":method", "GET"},
      {":path", "/stats/prometheus"},
      {":authority", "admin"},
      {":scheme", "http"},
      {"accept",
       "application/"
       "vnd.google.protobuf;proto=io.prometheus.client.MetricFamily;encoding=delimited;q=0.6"},
  };

  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());

  EXPECT_EQ("application/vnd.google.protobuf; "
            "proto=io.prometheus.client.MetricFamily; encoding=delimited",
            response->headers().getContentTypeValue());

  // Validate that it is well-formed protobuf output.
  auto families = parsePrometheusProtobuf(response->body());
  EXPECT_GT(families.size(), 0);

  codec_client_->close();
}

// Validates that /healthcheck/fail does not drain-close admin connections.
TEST_P(IntegrationAdminTest, AdminNotDrainClosedOnHealthCheckFail) {
  initialize();

  BufferingStreamDecoderPtr response;
  EXPECT_EQ("200", request("admin", "POST", "/healthcheck/fail", response));

  // The server is now health check failed. A subsequent admin request must not be drain-closed.
  EXPECT_EQ("200", request("admin", "GET", "/server_info", response));
  EXPECT_NE("close", response->headers().getConnectionValue());

  // The header check above only covers HTTP/1; the counter covers both protocols.
  const Stats::CounterSharedPtr drain_close =
      test_server_->counter("http.admin.downstream_cx_drain_close");
  ASSERT_NE(nullptr, drain_close);
  EXPECT_EQ(0, drain_close->value());
}

// Validates that the "inboundonly" drains inbound listeners.
TEST_P(IntegrationAdminTest, AdminDrainInboundOnly) {
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    auto* inbound_listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    inbound_listener->set_traffic_direction(envoy::config::core::v3::INBOUND);
    inbound_listener->set_name("inbound_0");
  });
  initialize();

  BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners?inboundonly", "", downstreamProtocol(),
      version_);
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_EQ("OK\n", response->body());

  // Validate that the inbound listener has been stopped.
  test_server_->waitForCounter("listener_manager.listener_stopped", Eq(1));
}

TEST_P(IntegrationAdminTest, AdminDrainInboundOnlyIdempotent) {
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    auto* inbound_listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    inbound_listener->set_traffic_direction(envoy::config::core::v3::INBOUND);
    inbound_listener->set_name("inbound_0");
  });
  drain_strategy_ = Server::DrainStrategy::Immediate;
  initialize();

  BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners?inboundonly&graceful", "",
      downstreamProtocol(), version_);
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_EQ("OK\n", response->body());

  BufferingStreamDecoderPtr response2 = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners?inboundonly&graceful", "",
      downstreamProtocol(), version_);
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_EQ("OK\n", response->body());

  // This should actually cause a new drain since this one isn't inbound_only
  BufferingStreamDecoderPtr response3 = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners?graceful", "", downstreamProtocol(), version_);
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_EQ("OK\n", response->body());

  codec_client_ = makeHttpConnection(lookupPort("inbound_0"));
  EXPECT_FALSE(codec_client_->disconnected());

  IntegrationStreamDecoderPtr response4 =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response4->waitForEndStream());
  EXPECT_TRUE(response4->complete());
  EXPECT_THAT(response4->headers(), Http::HttpStatusIs("200"));
  ASSERT_TRUE(codec_client_->waitForDisconnect());
  if (downstreamProtocol() == Http::CodecType::HTTP2) {
    EXPECT_TRUE(codec_client_->sawGoAway());
  } else {
    EXPECT_EQ("close", response4->headers().getConnectionValue());
  }

  // Validate that the inbound listener has been stopped and that we don't double count
  // the inbound_only drain and the universal drain.
  test_server_->waitForCounter("listener_manager.listener_stopped", Eq(1));
}

// Validates that the inbound only query param only drains inbound listeners when graceful is set.
TEST_P(IntegrationAdminTest, AdminDrainInboundOnlyGracefulConnectionCloseForInbound) {
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    auto* inbound_listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    inbound_listener->set_traffic_direction(envoy::config::core::v3::INBOUND);
    inbound_listener->set_name("inbound_0");
  });
  drain_strategy_ = Server::DrainStrategy::Immediate;
  initialize();
  // Drain immediately to avoid waiting for the listener to stop.

  BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners?inboundonly&graceful", "",
      downstreamProtocol(), version_);
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_EQ("OK\n", response->body());

  codec_client_ = makeHttpConnection(lookupPort("inbound_0"));
  EXPECT_FALSE(codec_client_->disconnected());

  IntegrationStreamDecoderPtr response2 =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_TRUE(response2->complete());
  EXPECT_THAT(response2->headers(), Http::HttpStatusIs("200"));
  ASSERT_TRUE(codec_client_->waitForDisconnect());
  if (downstreamProtocol() == Http::CodecType::HTTP2) {
    EXPECT_TRUE(codec_client_->sawGoAway());
  } else {
    EXPECT_EQ("close", response2->headers().getConnectionValue());
  }

  // Validate that the inbound listener has been stopped.
  test_server_->waitForCounter("listener_manager.listener_stopped", Eq(1));
}

// Validates that the inbound only query param only drains inbound listeners when graceful is set.
TEST_P(IntegrationAdminTest, AdminDrainInboundOnlyGracefulNoConnectionCloseForOutbound) {
  // Drain immediately to avoid waiting for the listener to stop.
  drain_strategy_ = Server::DrainStrategy::Immediate;
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    auto* inbound_listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    inbound_listener->set_traffic_direction(envoy::config::core::v3::OUTBOUND);
    inbound_listener->set_name("outbound_0");
  });
  initialize();

  BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners?inboundonly&graceful", "",
      downstreamProtocol(), version_);
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_EQ("OK\n", response->body());

  codec_client_ = makeHttpConnection(lookupPort("outbound_0"));
  EXPECT_FALSE(codec_client_->disconnected());

  IntegrationStreamDecoderPtr response2;
  response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_TRUE(response2->complete());
  EXPECT_THAT(response->headers(), Http::HttpStatusIs("200"));
  EXPECT_FALSE(
      codec_client_->disconnected()); // Should still be connected because we only drained inbound
  if (downstreamProtocol() == Http::CodecType::HTTP2) {
    EXPECT_FALSE(codec_client_->sawGoAway());
  } else {
    EXPECT_NE("close", response2->headers().getConnectionValue());
  }

  // Validate that the inbound listener has been stopped.
  test_server_->waitForCounter("listener_manager.listener_stopped", Eq(0));
}

TEST_P(IntegrationAdminTest, AdminOnDestroyCallbacks) {
  initialize();
  bool test = true;

  // add an handler which adds a callback to the list of callback called when connection is dropped.
  auto callback = [&test](Http::HeaderMap&, Buffer::Instance&,
                          Server::AdminStream& admin_stream) -> Http::Code {
    auto on_destroy_callback = [&test]() { test = false; };

    // Add the on_destroy_callback to the admin_filter list of callbacks.
    admin_stream.addOnDestroyCallback(std::move(on_destroy_callback));
    return Http::Code::OK;
  };

  EXPECT_TRUE(
      test_server_->server().admin()->addHandler("/foo/bar", "hello", callback, true, false));

  // As part of the request, on destroy() should be called and the on_destroy_callback invoked.
  BufferingStreamDecoderPtr response;
  EXPECT_EQ("200", request("admin", "GET", "/foo/bar", response));
  // Check that the added callback was invoked.
  EXPECT_EQ(test, false);

  // Small test to cover new the flush interval on the statsConfig in Instance.h.
  EXPECT_EQ(test_server_->server().statsConfig().flushInterval(), std::chrono::milliseconds(5000));
}

TEST_P(IntegrationAdminTest, AdminCpuProfilerStart) {
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    auto* admin = bootstrap.mutable_admin();
    admin->set_profile_path(TestEnvironment::temporaryPath("/envoy.prof"));
  });

  initialize();
  BufferingStreamDecoderPtr response;
#ifdef PROFILER_AVAILABLE
  EXPECT_EQ("200", request("admin", "POST", "/cpuprofiler?enable=y", response));
#else
  EXPECT_EQ("500", request("admin", "POST", "/cpuprofiler?enable=y", response));
#endif

  EXPECT_EQ("200", request("admin", "POST", "/cpuprofiler?enable=n", response));
}

TEST_P(IntegrationAdminTest, AdminStatsHtmlXss) {
  setUpstreamCount(2);
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
    *cluster =
        ConfigHelper::buildStaticCluster("cluster_<script>alert(1)</script>", 0, "127.0.0.1");
  });
  initialize();

  BufferingStreamDecoderPtr response;
#ifdef ENVOY_ADMIN_HTML
  EXPECT_EQ("200", request("admin", "GET", "/stats?format=html", response));
  EXPECT_EQ("text/html; charset=UTF-8", contentType(response));
  EXPECT_THAT(response->body(), HasSubstr("cluster_&lt;script&gt;alert(1)&lt;/script&gt;"));
  EXPECT_THAT(response->body(), Not(HasSubstr("cluster_<script>alert(1)</script>")));
#else
  EXPECT_EQ("400", request("admin", "GET", "/stats?format=html", response));
  EXPECT_EQ("text/plain; charset=UTF-8", contentType(response));
  EXPECT_THAT(response->body(), HasSubstr("HTML output was disabled"));
#endif
}

class IntegrationAdminIpv4Ipv6Test : public testing::Test, public HttpIntegrationTest {
public:
  IntegrationAdminIpv4Ipv6Test()
      : HttpIntegrationTest(Http::CodecType::HTTP1, Network::Address::IpVersion::v4) {
    // This test doesn't have any configuration that creates stats, and one of the tests is failing
    // for unknown reason on Windows only, so disable.
    skip_tag_extraction_rule_check_ = true;
  }

  void initialize() override {
    config_helper_.addConfigModifier(
        [&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
          auto* socket_address =
              bootstrap.mutable_admin()->mutable_address()->mutable_socket_address();
          socket_address->set_ipv4_compat(true);
          socket_address->set_address("::");
        });
    HttpIntegrationTest::initialize();
  }
};

// Verify an IPv4 client can connect to the admin interface listening on :: when
// IPv4 compat mode is enabled.
TEST_F(IntegrationAdminIpv4Ipv6Test, Ipv4Ipv6Listen) {
  if (TestEnvironment::shouldRunTestForIpVersion(Network::Address::IpVersion::v4) &&
      TestEnvironment::shouldRunTestForIpVersion(Network::Address::IpVersion::v6)) {
    initialize();
    BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
        lookupPort("admin"), "GET", "/server_info", "", downstreamProtocol(), version_);
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }
}

// Testing the behavior of StatsMatcher, which allows/denies the  instantiation of stats based on
// restrictions on their names.
//
// Note: using 'Event::TestUsingSimulatedTime' appears to conflict with LDS in
// StatsMatcherIntegrationTest.IncludeExact, which manifests in a coverage test
// crash, which is really difficult to debug. See #7215. It's possible this is
// due to a bad interaction between the wait-for constructs in the integration
// test framework with sim-time.
class StatsMatcherIntegrationTest
    : public testing::Test,
      public HttpIntegrationTest,
      public testing::WithParamInterface<Network::Address::IpVersion> {
public:
  StatsMatcherIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {}

  void initialize() override {
    config_helper_.addConfigModifier(
        [this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
          *bootstrap.mutable_stats_config()->mutable_stats_matcher() = stats_matcher_;
        });
    HttpIntegrationTest::initialize();
  }
  void makeRequest() {
    response_ = IntegrationUtil::makeSingleRequest(lookupPort("admin"), "GET", "/stats", "",
                                                   downstreamProtocol(), version_);
    ASSERT_TRUE(response_->complete());
    EXPECT_EQ("200", response_->headers().getStatusValue());
  }

  BufferingStreamDecoderPtr response_;
  envoy::config::metrics::v3::StatsMatcher stats_matcher_;
};
INSTANTIATE_TEST_SUITE_P(IpVersions, StatsMatcherIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Verify that StatsMatcher prevents the printing of uninstantiated stats.
TEST_P(StatsMatcherIntegrationTest, ExcludePrefixServerDot) {
  stats_matcher_.mutable_exclusion_list()->add_patterns()->set_prefix("server.");
  initialize();
  makeRequest();
  EXPECT_THAT(response_->body(), Not(HasSubstr("server.")));
}

TEST_P(StatsMatcherIntegrationTest, DEPRECATED_FEATURE_TEST(DISABLED_ExcludeRequests)) {
  stats_matcher_.mutable_exclusion_list()->add_patterns()->MergeFrom(
      TestUtility::createRegexMatcher(".*requests.*"));
  initialize();
  makeRequest();
  EXPECT_THAT(response_->body(), Not(HasSubstr("requests")));
}

TEST_P(StatsMatcherIntegrationTest, DEPRECATED_FEATURE_TEST(ExcludeExact)) {
  stats_matcher_.mutable_exclusion_list()->add_patterns()->set_exact("server.concurrency");
  initialize();
  makeRequest();
  EXPECT_THAT(response_->body(), Not(HasSubstr("server.concurrency")));
}

TEST_P(StatsMatcherIntegrationTest, DEPRECATED_FEATURE_TEST(DISABLED_ExcludeMultipleExact)) {
  stats_matcher_.mutable_exclusion_list()->add_patterns()->set_exact("server.concurrency");
  stats_matcher_.mutable_exclusion_list()->add_patterns()->MergeFrom(
      TestUtility::createRegexMatcher(".*live"));
  initialize();
  makeRequest();
  EXPECT_THAT(response_->body(), Not(HasSubstr("server.concurrency")));
  EXPECT_THAT(response_->body(), Not(HasSubstr("server.live")));
}

// TODO(ambuc): Find a cleaner way to test this. This test has an unfortunate compromise:
// `listener_manager.listener_create_success` must be instantiated, because BaseIntegrationTest
// blocks on its creation (see waitForCounter and the suite of waitFor* functions).
// If this invariant is changed, this test must be rewritten.
TEST_P(StatsMatcherIntegrationTest, DEPRECATED_FEATURE_TEST(IncludeExact)) {
  // Stats matching does not play well with LDS, at least in test. See #7215.
  use_lds_ = false;
  stats_matcher_.mutable_inclusion_list()->add_patterns()->set_exact(
      "listener_manager.listener_create_success");
  initialize();
  makeRequest();
  EXPECT_EQ(response_->body(), "listener_manager.listener_create_success: 1\n");
}

// Emits num_chunks chunks of chunk_size bytes, counts the chunks produced in num_produced and
// notifies all_produced after the last one.
class CountingChunksRequest : public Server::Admin::Request {
public:
  CountingChunksRequest(uint32_t num_chunks, uint32_t chunk_size,
                        std::atomic<uint32_t>& num_produced, absl::Notification& all_produced)
      : num_chunks_(num_chunks), chunk_size_(chunk_size), num_produced_(num_produced),
        all_produced_(all_produced) {}

  Http::Code start(Http::ResponseHeaderMap&) override { return Http::Code::OK; }
  bool nextChunk(Buffer::Instance& response) override {
    response.add(std::string(chunk_size_, 'a'));
    if (++num_produced_ < num_chunks_) {
      return true;
    }
    all_produced_.Notify();
    return false;
  }

private:
  const uint32_t num_chunks_;
  const uint32_t chunk_size_;
  std::atomic<uint32_t>& num_produced_;
  absl::Notification& all_produced_;
};

class AdminFlowControlIntegrationTest : public SocketInterfaceSwap,
                                        public HttpProtocolIntegrationTest {
public:
  static constexpr uint32_t BufferLimit = 16 * 1024;
  static constexpr uint32_t ChunkSize = 16 * 1024;
  static constexpr uint32_t NumChunks = 64;

  AdminFlowControlIntegrationTest() : SocketInterfaceSwap(Network::Socket::Type::Stream) {}

  void initializeWithBufferLimit(uint32_t limit) {
    // Flow control only applies when yielding between chunks.
    config_helper_.addRuntimeOverride("envoy.reloadable_features.admin_filter_yield_between_chunks",
                                      "true");
    config_helper_.addConfigModifier([limit](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      if (limit > 0) {
        bootstrap.mutable_admin()->mutable_per_connection_buffer_limit_bytes()->set_value(limit);
      }
    });
    initialize();
    ASSERT_TRUE(test_server_->server().admin()->addStreamingHandler(
        "/chunks", "chunks",
        [this](Server::AdminStream&) -> Server::Admin::RequestPtr {
          return std::make_unique<CountingChunksRequest>(NumChunks, ChunkSize, num_produced_,
                                                         all_produced_);
        },
        true, false));
    ASSERT_TRUE(test_server_->server().admin()->addHandler(
        "/body_size", "body_size",
        [](Http::ResponseHeaderMap&, Buffer::Instance& response,
           Server::AdminStream& admin_stream) -> Http::Code {
          const Buffer::Instance* body = admin_stream.getRequestBody();
          response.add(absl::StrCat(body == nullptr ? 0 : body->length()));
          return Http::Code::OK;
        },
        true, false));
    // Dispatcher callbacks must be created on the main thread.
    runOnMainThread([this]() {
      next_iteration_cb_ = test_server_->server().dispatcher().createSchedulableCallback(
          [this]() { iteration_done_->Notify(); });
    });
  }

  // Starts /chunks on the admin port with writes to the client stalled.
  IntegrationStreamDecoderPtr startStalledRequest() {
    write_matcher_->setSourcePort(lookupPort("admin"));
    write_matcher_->setWriteReturnsEagain();
    codec_client_ = makeHttpConnection(lookupPort("admin"));
    return codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
        {":method", "GET"}, {":path", "/chunks"}, {":scheme", "http"}, {":authority", "admin"}});
  }

  ~AdminFlowControlIntegrationTest() override {
    // The callback must be destroyed on the main thread that runs it.
    if (next_iteration_cb_ != nullptr) {
      runOnMainThread([this]() { next_iteration_cb_.reset(); });
    }
  }

  void runOnMainThread(std::function<void()> cb) {
    absl::Notification done;
    test_server_->server().dispatcher().post([&cb, &done]() {
      cb();
      done.Notify();
    });
    done.WaitForNotification();
  }

  // Blocks until the main thread has started this many new event loop iterations. A posted
  // callback alone is not enough, as several posts may run within the same iteration. An unpaused
  // response produces a chunk per event loop iteration.
  void waitForMainThreadIterations(uint32_t iterations) {
    for (uint32_t i = 0; i < iterations; ++i) {
      absl::Notification done;
      iteration_done_ = done;
      // libevent locks the event base, so this is safe off the main thread.
      next_iteration_cb_->scheduleCallbackNextIteration();
      done.WaitForNotification();
      iteration_done_.reset();
    }
  }

  std::atomic<uint32_t> num_produced_{0};
  absl::Notification all_produced_;
  Event::SchedulableCallbackPtr next_iteration_cb_;
  OptRef<absl::Notification> iteration_done_;
};

// Runs each test once per downstream protocol, HTTP/1 and HTTP/2. Admin has no upstream, so the
// upstream protocol is unused.
INSTANTIATE_TEST_SUITE_P(Protocols, AdminFlowControlIntegrationTest,
                         testing::ValuesIn(HttpProtocolIntegrationTest::getProtocolTestParams(
                             {Http::CodecType::HTTP1, Http::CodecType::HTTP2},
                             {Http::CodecType::HTTP1})),
                         HttpProtocolIntegrationTest::protocolTestParamsToString);

TEST_P(AdminFlowControlIntegrationTest, StalledClientStopsAdminResponseProduction) {
  initializeWithBufferLimit(BufferLimit);
  IntegrationStreamDecoderPtr response = startStalledRequest();

  test_server_->waitForGauge("http.admin.downstream_cx_tx_bytes_buffered",
                             testing::Ge(BufferLimit));
  // Without flow control these iterations would produce much more than 2 chunks.
  waitForMainThreadIterations(8 * NumChunks);
  // A chunk is as large as the limit, so the first one already raises the high watermark.
  EXPECT_LE(num_produced_.load(), 2u);
  EXPECT_LE(test_server_->gauge("http.admin.downstream_cx_tx_bytes_buffered")->value(),
            BufferLimit + ChunkSize);

  write_matcher_->setResumeWrites();
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(NumChunks * ChunkSize, response->body().size());
  EXPECT_EQ(NumChunks, num_produced_.load());
}

TEST_P(AdminFlowControlIntegrationTest, NoBufferLimitProducesWholeResponse) {
  initializeWithBufferLimit(0);
  IntegrationStreamDecoderPtr response = startStalledRequest();

  test_server_->waitForGauge("http.admin.downstream_cx_tx_bytes_buffered", testing::Ge(ChunkSize));
  // Without a limit the whole response is produced even though nothing is written.
  ASSERT_TRUE(
      all_produced_.WaitForNotificationWithTimeout(absl::FromChrono(TestUtility::DefaultTimeout)));
  EXPECT_EQ(NumChunks, num_produced_.load());

  write_matcher_->setResumeWrites();
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ(NumChunks * ChunkSize, response->body().size());
}

TEST_P(AdminFlowControlIntegrationTest, RequestBodyNotLimitedByBufferLimit) {
  initializeWithBufferLimit(BufferLimit);
  codec_client_ = makeHttpConnection(lookupPort("admin"));
  // 1 MiB is far larger than the buffer limit. On HTTP/2, 65536 bytes also crosses the clamped
  // stream window only with the END_STREAM frame.
  for (const uint64_t body_size : {65536u, 1024u * 1024u}) {
    IntegrationStreamDecoderPtr response =
        codec_client_->makeRequestWithBody(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                          {":path", "/body_size"},
                                                                          {":scheme", "http"},
                                                                          {":authority", "admin"}},
                                           body_size);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
    // The handler sees the whole body.
    EXPECT_EQ(absl::StrCat(body_size), response->body());
  }
  EXPECT_EQ(0, test_server_->counter("http.admin.downstream_rq_too_large")->value());
}

} // namespace Envoy

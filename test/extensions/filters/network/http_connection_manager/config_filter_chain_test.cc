#include "envoy/extensions/filters/http/router/v3/router.pb.h"

#include "source/extensions/filters/network/http_connection_manager/config.h"

#include "test/extensions/filters/network/http_connection_manager/config_test_base.h"
#include "test/integration/filters/test_filters.pb.h"
#include "test/mocks/config/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/overload_manager.h"
#include "test/test_common/status_utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Return;

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace HttpConnectionManager {
namespace {

class FilterChainTest : public HttpConnectionManagerConfigTest {
public:
  const std::string basic_config_ = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: encoder-decoder-buffer-filter
  typed_config:
    "@type": type.googleapis.com/test.integration.filters.EncoderDecoderBufferFilterConfig
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router

  )EOF";
};

TEST_F(FilterChainTest, CreateFilterChain) {
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(basic_config_), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
  EXPECT_CALL(callbacks, addStreamFilter(_));        // Buffer
  EXPECT_CALL(callbacks, addStreamDecoderFilter(_)); // Router
  config.createFilterChain(callbacks);
}

TEST_F(FilterChainTest, CreateFilterChainWithDisabledFilter) {
  const std::string config_yaml = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: encoder-decoder-buffer-filter
  disabled: true
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(basic_config_), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
  EXPECT_CALL(callbacks, addStreamDecoderFilter(_)); // Router
  config.createFilterChain(callbacks);
}

TEST_F(FilterChainTest, CreateFilterChainWithDisabledTerminalFilter) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: encoder-decoder-buffer-filter
  typed_config:
    "@type": type.googleapis.com/test.integration.filters.EncoderDecoderBufferFilterConfig
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  disabled: true
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Error: the last (terminal) filter (envoy.filters.http.router) in the chain cannot be "
      "disabled by default.");
}

TEST_F(FilterChainTest, CreateFilterChainSkipsFilterWhileLoadShedPointSheds) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: encoder-decoder-buffer-filter
  typed_config:
    "@type": type.googleapis.com/test.integration.filters.EncoderDecoderBufferFilterConfig
  load_shed_point: test.optional_work
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  // The server overload manager is used even if the listener bypasses it.
  ON_CALL(context_, shouldBypassOverloadManager()).WillByDefault(Return(true));
  Server::MockLoadShedPoint optional_work;
  EXPECT_CALL(context_.server_factory_context_.overload_manager_,
              getLoadShedPoint("test.optional_work"))
      .WillOnce(Return(&optional_work));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  {
    EXPECT_CALL(optional_work, shouldShedLoad()).WillOnce(Return(false));
    NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
    EXPECT_CALL(callbacks, addStreamFilter(_));        // Buffer
    EXPECT_CALL(callbacks, addStreamDecoderFilter(_)); // Router
    config.createFilterChain(callbacks);
  }
  {
    EXPECT_CALL(optional_work, shouldShedLoad()).WillOnce(Return(true));
    NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
    EXPECT_CALL(callbacks, addStreamFilter(_)).Times(0); // Buffer
    EXPECT_CALL(callbacks, addStreamDecoderFilter(_));   // Router
    config.createFilterChain(callbacks);
  }
}

TEST_F(FilterChainTest, CreateFilterChainWithUnconfiguredLoadShedPoint) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: encoder-decoder-buffer-filter
  typed_config:
    "@type": type.googleapis.com/test.integration.filters.EncoderDecoderBufferFilterConfig
  load_shed_point: test.optional_work
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.overload_manager_,
              getLoadShedPoint("test.optional_work"))
      .WillOnce(Return(nullptr));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
  EXPECT_CALL(callbacks, addStreamFilter(_));        // Buffer
  EXPECT_CALL(callbacks, addStreamDecoderFilter(_)); // Router
  config.createFilterChain(callbacks);
}

TEST_F(FilterChainTest, CreateFilterChainWithLoadShedPointOnTerminalFilter) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  load_shed_point: test.optional_work
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Error: the last (terminal) filter (envoy.filters.http.router) in the chain cannot set a "
      "load shed point.");
}

TEST_F(FilterChainTest, DynamicFilterWithLoadShedPointSkipsMissingConfig) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: foo
  config_discovery:
    config_source: { ads: {} }
    type_urls:
    - type.googleapis.com/envoy.extensions.filters.http.health_check.v3.HealthCheck
  load_shed_point: test.optional_work
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  Server::MockLoadShedPoint optional_work;
  EXPECT_CALL(context_.server_factory_context_.overload_manager_,
              getLoadShedPoint("test.optional_work"))
      .WillOnce(Return(&optional_work));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  // Not shedding: missing config installs MissingConfigFilter (500 fallback).
  {
    EXPECT_CALL(optional_work, shouldShedLoad()).WillOnce(Return(false));
    NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
    EXPECT_CALL(callbacks, addStreamDecoderFilter(_)).Times(2); // MissingConfigFilter + Router
    config.createFilterChain(callbacks);
  }
  // Shedding takes precedence: filter skipped, no MissingConfigFilter.
  {
    EXPECT_CALL(optional_work, shouldShedLoad()).WillOnce(Return(true));
    NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
    EXPECT_CALL(callbacks, addStreamDecoderFilter(_)); // Router only
    config.createFilterChain(callbacks);
  }
}

TEST_F(FilterChainTest, CreateDynamicFilterChain) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: foo
  config_discovery:
    config_source: { ads: {} }
    type_urls:
    - type.googleapis.com/envoy.extensions.filters.http.health_check.v3.HealthCheck
- name: bar
  config_discovery:
    config_source: { ads: {} }
    type_urls:
    - type.googleapis.com/envoy.extensions.filters.http.health_check.v3.HealthCheck
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";
  // Force a simulated time system.
  Http::MockStreamDecoderFilterCallbacks decoder_callbacks;
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
  Http::StreamDecoderFilterSharedPtr missing_config_filter;
  EXPECT_CALL(callbacks, addStreamDecoderFilter(_))
      .Times(2)
      .WillOnce(testing::SaveArg<0>(&missing_config_filter))
      .WillOnce(Return()); // MissingConfigFilter (only once) and router
  config.createFilterChain(callbacks);
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(decoder_callbacks, streamInfo()).WillRepeatedly(ReturnRef(stream_info));
  EXPECT_CALL(decoder_callbacks, sendLocalReply(Http::Code::InternalServerError, _, _, _, _))
      .WillRepeatedly(Return());
  Http::TestRequestHeaderMapImpl headers;
  missing_config_filter->setDecoderFilterCallbacks(decoder_callbacks);
  missing_config_filter->decodeHeaders(headers, false);
  EXPECT_TRUE(stream_info.hasResponseFlag(StreamInfo::CoreResponseFlag::NoFilterConfigFound));
}

// Tests where upgrades are configured on via the HCM.
TEST_F(FilterChainTest, CreateUpgradeFilterChain) {
  auto hcm_config = parseHttpConnectionManagerFromYaml(basic_config_);
  hcm_config.add_upgrade_configs()->set_upgrade_type("websocket");

  HttpConnectionManagerConfig config(hcm_config, context_, date_provider_,
                                     route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;

  // Check the case where WebSockets are configured in the HCM, and no router
  // config is present. We should create an upgrade filter chain for
  // WebSockets.
  {
    EXPECT_CALL(callbacks, addStreamFilter(_));        // Buffer
    EXPECT_CALL(callbacks, addStreamDecoderFilter(_)); // Router
    EXPECT_TRUE(config.createUpgradeFilterChain("WEBSOCKET", nullptr, callbacks));
  }

  // Check the case where WebSockets are configured in the HCM, and no router
  // config is present. We should not create an upgrade filter chain for Foo
  {
    EXPECT_CALL(callbacks, addStreamFilter(_)).Times(0);
    EXPECT_CALL(callbacks, addStreamDecoderFilter(_)).Times(0);
    EXPECT_FALSE(config.createUpgradeFilterChain("foo", nullptr, callbacks));
  }

  // Now override the HCM with a route-specific disabling of WebSocket to
  // verify route-specific disabling works.
  {
    std::map<std::string, bool> upgrade_map;
    upgrade_map.emplace(std::make_pair("WebSocket", false));
    EXPECT_FALSE(config.createUpgradeFilterChain("WEBSOCKET", &upgrade_map, callbacks));
  }

  // For paranoia's sake make sure route-specific enabling doesn't break
  // anything.
  {
    EXPECT_CALL(callbacks, addStreamFilter(_));        // Buffer
    EXPECT_CALL(callbacks, addStreamDecoderFilter(_)); // Router
    std::map<std::string, bool> upgrade_map;
    upgrade_map.emplace(std::make_pair("WebSocket", true));
    EXPECT_TRUE(config.createUpgradeFilterChain("WEBSOCKET", &upgrade_map, callbacks));
  }
}

// Tests where upgrades are configured off via the HCM.
TEST_F(FilterChainTest, CreateUpgradeFilterChainHCMDisabled) {
  auto hcm_config = parseHttpConnectionManagerFromYaml(basic_config_);
  hcm_config.add_upgrade_configs()->set_upgrade_type("websocket");
  hcm_config.mutable_upgrade_configs(0)->mutable_enabled()->set_value(false);

  HttpConnectionManagerConfig config(hcm_config, context_, date_provider_,
                                     route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;

  // Check the case where WebSockets are off in the HCM, and no router config is present.
  {
    EXPECT_FALSE(config.createUpgradeFilterChain("WEBSOCKET", nullptr, callbacks));
  }

  // Check the case where WebSockets are off in the HCM and in router config.
  {
    std::map<std::string, bool> upgrade_map;
    upgrade_map.emplace(std::make_pair("WebSocket", false));
    EXPECT_FALSE(config.createUpgradeFilterChain("WEBSOCKET", &upgrade_map, callbacks));
  }

  // With a route-specific enabling for WebSocket, WebSocket should work.
  {
    std::map<std::string, bool> upgrade_map;
    upgrade_map.emplace(std::make_pair("WebSocket", true));
    EXPECT_TRUE(config.createUpgradeFilterChain("WEBSOCKET", &upgrade_map, callbacks));
  }

  // With only a route-config we should do what the route config says.
  {
    std::map<std::string, bool> upgrade_map;
    upgrade_map.emplace(std::make_pair("foo", true));
    upgrade_map.emplace(std::make_pair("bar", false));
    EXPECT_TRUE(config.createUpgradeFilterChain("foo", &upgrade_map, callbacks));
    EXPECT_FALSE(config.createUpgradeFilterChain("bar", &upgrade_map, callbacks));
    EXPECT_FALSE(config.createUpgradeFilterChain("eep", &upgrade_map, callbacks));
  }
}

TEST_F(FilterChainTest, CreateCustomUpgradeFilterChain) {
  auto hcm_config = parseHttpConnectionManagerFromYaml(basic_config_);
  auto websocket_config = hcm_config.add_upgrade_configs();
  websocket_config->set_upgrade_type("websocket");

  {
    auto* filter = websocket_config->add_filters();
    filter->set_name("envoy.filters.http.router");
    envoy::extensions::filters::http::router::v3::Router config;
    std::ignore = filter->mutable_typed_config()->PackFrom(config);
  }

  auto foo_config = hcm_config.add_upgrade_configs();
  foo_config->set_upgrade_type("foo");
  {
    auto* filter = foo_config->add_filters();
    filter->set_name("encoder-decoder-buffer-filter");
    test::integration::filters::EncoderDecoderBufferFilterConfig config;
    std::ignore = filter->mutable_typed_config()->PackFrom(config);
  }
  {
    auto* filter = foo_config->add_filters();
    filter->set_name("encoder-decoder-buffer-filter");
    test::integration::filters::EncoderDecoderBufferFilterConfig config;
    std::ignore = filter->mutable_typed_config()->PackFrom(config);
  }
  {
    auto* filter = foo_config->add_filters();
    filter->set_name("envoy.filters.http.router");
    envoy::extensions::filters::http::router::v3::Router config;
    std::ignore = filter->mutable_typed_config()->PackFrom(config);
  }

  HttpConnectionManagerConfig config(hcm_config, context_, date_provider_,
                                     route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  {
    NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
    EXPECT_CALL(callbacks, addStreamFilter(_));        // Buffer
    EXPECT_CALL(callbacks, addStreamDecoderFilter(_)); // Router
    config.createFilterChain(callbacks);
  }

  {
    NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
    EXPECT_CALL(callbacks, addStreamDecoderFilter(_));
    EXPECT_TRUE(config.createUpgradeFilterChain("websocket", nullptr, callbacks));
  }

  {
    NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
    EXPECT_CALL(callbacks, addStreamDecoderFilter(_));
    EXPECT_CALL(callbacks, addStreamFilter(_)).Times(2); // Buffer
    EXPECT_TRUE(config.createUpgradeFilterChain("Foo", nullptr, callbacks));
  }
}

TEST_F(FilterChainTest, CreateCustomUpgradeFilterChainWithRouterNotLast) {
  auto hcm_config = parseHttpConnectionManagerFromYaml(basic_config_);
  auto websocket_config = hcm_config.add_upgrade_configs();
  websocket_config->set_upgrade_type("websocket");

  {
    auto* filter = websocket_config->add_filters();
    filter->set_name("envoy.filters.http.router");
    envoy::extensions::filters::http::router::v3::Router config;
    std::ignore = filter->mutable_typed_config()->PackFrom(config);
  }

  auto foo_config = hcm_config.add_upgrade_configs();
  foo_config->set_upgrade_type("foo");
  {
    auto* filter = foo_config->add_filters();
    filter->set_name("envoy.filters.http.router");
    envoy::extensions::filters::http::router::v3::Router config;
    std::ignore = filter->mutable_typed_config()->PackFrom(config);
  }
  {
    auto* filter = foo_config->add_filters();
    filter->set_name("encoder-decoder-buffer-filter");
    test::integration::filters::EncoderDecoderBufferFilterConfig config;
    std::ignore = filter->mutable_typed_config()->PackFrom(config);
  }

  HttpConnectionManagerConfig config(hcm_config, context_, date_provider_,
                                     route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  EXPECT_EQ(
      creation_status_.message(),
      "Error: terminal filter named envoy.filters.http.router of type envoy.filters.http.router "
      "must be the last filter in a http upgrade filter chain.");
}

TEST_F(FilterChainTest, InvalidConfig) {
  auto hcm_config = parseHttpConnectionManagerFromYaml(basic_config_);
  hcm_config.add_upgrade_configs()->set_upgrade_type("WEBSOCKET");
  hcm_config.add_upgrade_configs()->set_upgrade_type("websocket");

  HttpConnectionManagerConfig config(hcm_config, context_, date_provider_,
                                     route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  EXPECT_EQ(creation_status_.message(),
            "Error: multiple upgrade configs with the same name: 'websocket'");
}

} // namespace
} // namespace HttpConnectionManager
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy

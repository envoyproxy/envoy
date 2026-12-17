#include <algorithm>
#include <chrono>
#include <memory>
#include <string>

#include "envoy/admin/v3/config_dump_shared.pb.h"
#include "envoy/admin/v3/config_dump_shared.pb.validate.h"
#include "envoy/config/route/v3/route.pb.h"
#include "envoy/config/worker_config_update_notifier.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/service/discovery/v3/discovery.pb.h"
#include "envoy/stats/scope.h"

#include "source/common/config/utility.h"
#include "source/common/json/json_loader.h"
#include "source/common/router/config_impl.h"
#include "source/common/router/rds_impl.h"
#include "source/common/router/route_provider_manager.h"

#ifdef ENVOY_ADMIN_FUNCTIONALITY
#include "source/server/admin/admin.h"
#endif
#include "test/mocks/init/mocks.h"
#include "test/mocks/matcher/mocks.h"
#include "test/mocks/protobuf/mocks.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/test_common/printers.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Eq;
using testing::InSequence;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Router {
namespace {

using ::Envoy::Matchers::MockStringMatcher;
using ::Envoy::Matchers::UniversalStringMatcher;

envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager
parseHttpConnectionManagerFromYaml(const std::string& yaml_string) {
  envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager
      http_connection_manager;
  TestUtility::loadFromYaml(yaml_string, http_connection_manager);
  return http_connection_manager;
}

class RdsTestBase : public testing::Test {
public:
  RdsTestBase() {
    // For server_factory_context
    ON_CALL(server_factory_context_, scope()).WillByDefault(ReturnRef(*scope_.rootScope()));
    ON_CALL(server_factory_context_, messageValidationContext())
        .WillByDefault(ReturnRef(validation_context_));
    EXPECT_CALL(validation_context_, dynamicValidationVisitor())
        .WillRepeatedly(ReturnRef(validation_visitor_));

    ON_CALL(outer_init_manager_, add(_)).WillByDefault([this](const Init::Target& target) {
      init_target_handle_ = target.createHandle("test");
    });
    ON_CALL(outer_init_manager_, initialize(_)).WillByDefault([this](const Init::Watcher& watcher) {
      init_target_handle_->initialize(watcher);
    });
  }

  Event::SimulatedTimeSystem& timeSystem() { return time_system_; }

  Event::SimulatedTimeSystem time_system_;
  NiceMock<ProtobufMessage::MockValidationContext> validation_context_;
  NiceMock<ProtobufMessage::MockValidationVisitor> validation_visitor_;
  NiceMock<Init::MockManager> outer_init_manager_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;
  Init::ExpectableWatcherImpl init_watcher_;
  Init::TargetHandlePtr init_target_handle_;
  Envoy::Config::SubscriptionCallbacks* rds_callbacks_{};
  NiceMock<Stats::MockIsolatedStatsStore> scope_;
  // Destroying a handle withdraws its request.
  std::vector<Common::CallbackHandlePtr> handles_;
};

class RdsImplTest : public RdsTestBase {
public:
  RdsImplTest() {
    EXPECT_CALL(server_factory_context_.admin_.config_tracker_, add_("routes", _));
    route_config_provider_manager_ =
        std::make_unique<RouteConfigProviderManagerImpl>(server_factory_context_.admin_);
  }
  ~RdsImplTest() override { server_factory_context_.thread_local_.shutdownThread(); }

  RouteConfigProviderSharedPtr create(
      const envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
          config,
      Server::Configuration::ServerFactoryContext& factory_context,
      ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager,
      const std::string& stat_prefix, RouteConfigProviderManager& route_config_provider_manager) {

    switch (config.route_specifier_case()) {
    case envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager::
        RouteSpecifierCase::kRouteConfig:
      // The inline route configuration inherits the init manager of its owner, i.e. of the HTTP
      // connection manager.
      return route_config_provider_manager.createStaticRouteConfigProvider(
          config.route_config(), factory_context, init_manager, validator);
    case envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager::
        RouteSpecifierCase::kRds:
      return route_config_provider_manager.createRdsRouteConfigProvider(
          // At the creation of a RDS route config provider, the factory_context's initManager is
          // always valid, though the init manager may go away later when the listener goes away.
          config.rds(), factory_context, stat_prefix, init_manager);
    case envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager::
        RouteSpecifierCase::kScopedRoutes:
      FALLTHRU; // PANIC
    case envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager::
        RouteSpecifierCase::ROUTE_SPECIFIER_NOT_SET:
      PANIC("not implemented");
    }
    PANIC_DUE_TO_CORRUPT_ENUM;
  }

  void setup(const std::string& override_config = "") {
    std::string config_yaml = R"EOF(
rds:
  config_source:
    api_config_source:
      api_type: REST
      cluster_names:
      - foo_cluster
      refresh_delay: 1s
  route_config_name: foo_route_config
codec_type: auto
stat_prefix: foo
http_filters:
- name: http_dynamo_filter
  typed_config: {}
    )EOF";

    if (!override_config.empty()) {
      config_yaml = override_config;
    }
    EXPECT_CALL(outer_init_manager_, add(_));
    rds_ =
        create(parseHttpConnectionManagerFromYaml(config_yaml), server_factory_context_,
               validation_visitor_, outer_init_manager_, "foo.", *route_config_provider_manager_);
    rds_callbacks_ = server_factory_context_.cluster_manager_.subscription_factory_.callbacks_;
    EXPECT_CALL(*server_factory_context_.cluster_manager_.subscription_factory_.subscription_,
                start(_));
    outer_init_manager_.initialize(init_watcher_);
  }

  RouteConstSharedPtr route(Http::TestRequestHeaderMapImpl headers) {
    NiceMock<Envoy::StreamInfo::MockStreamInfo> stream_info;
    headers.addCopy("x-forwarded-proto", "http");
    return rds_->configCast()->route(headers, stream_info, 0);
  }

  // A VHDS delta response adding one virtual host.
  static Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource>
  vhdsResources(const std::string& name, const std::string& domain) {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> resources;
    auto* added = resources.Add();
    added->set_name(name);
    added->set_version("1");
    std::ignore = added->mutable_resource()->PackFrom(
        TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(fmt::format(R"EOF(
name: {}
domains: ["{}"]
routes:
- match: {{ prefix: "/" }}
  route: {{ cluster: "foo" }}
)EOF",
                                                                                  name, domain)));
    return resources;
  }

  // An RDS response for foo_route_config that configures VHDS. The VHDS configuration is the same
  // for every version, so that a test can change the route configuration without changing it.
  static std::string vhdsRdsConfigJson(absl::string_view version,
                                       absl::string_view vhost_name = "foo") {
    return fmt::format(R"EOF(
{{
  "version_info": "{0}",
  "resources": [
    {{
      "@type": "type.googleapis.com/envoy.config.route.v3.RouteConfiguration",
      "name": "foo_route_config",
      "virtual_hosts": [
        {{
          "name": "{1}",
          "domains": ["{1}"],
          "routes": [{{"match": {{"prefix": "/{1}"}}, "route": {{"cluster": "foo"}}}}]
        }}
      ],
      "vhds": {{
        "config_source": {{
          "resource_api_version": "V3",
          "api_config_source": {{
            "api_type": "DELTA_GRPC",
            "transport_api_version": "V3",
            "grpc_services": {{"envoy_grpc": {{"cluster_name": "xds_cluster"}}}}
          }}
        }}
      }}
    }}
  ]
}}
)EOF",
                       version, vhost_name);
  }

  NiceMock<Server::MockInstance> server_;
  RouteConfigProviderManagerImplPtr route_config_provider_manager_;
  RouteConfigProviderSharedPtr rds_;
};

TEST_F(RdsImplTest, RdsAndStatic) {
  const std::string config_yaml = R"EOF(
rds: {}
route_config: {}
codec_type: auto
stat_prefix: foo
http_filters:
- name: http_dynamo_filter
  config: {}
    )EOF";

  EXPECT_THROW(create(parseHttpConnectionManagerFromYaml(config_yaml), server_factory_context_,
                      validation_visitor_, outer_init_manager_, "foo.",
                      *route_config_provider_manager_),
               EnvoyException);
}

TEST_F(RdsImplTest, RdsAndStaticWithUnknownFilterPerVirtualHostConfig) {
  const std::string config_yaml = R"EOF(
route_config:
  virtual_hosts:
  - name: bar
    domains: ["*"]
    routes:
      - match: { prefix: "/" }
    typed_per_filter_config:
      filter.unknown:
        "@type": type.googleapis.com/google.protobuf.Struct
        value:
          seconds: 123
codec_type: auto
stat_prefix: foo
http_filters:
- name: filter.unknown
    )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      create(parseHttpConnectionManagerFromYaml(config_yaml), server_factory_context_,
             validation_visitor_, outer_init_manager_, "foo.", *route_config_provider_manager_),
      EnvoyException,
      "Didn't find a registered implementation for 'filter.unknown' with type URL: "
      "'google.protobuf.Struct'");
}

TEST_F(RdsImplTest, RdsAndStaticWithOptionalUnknownFilterPerVirtualHostConfig) {
  const std::string config_yaml = R"EOF(
route_config:
  virtual_hosts:
  - name: bar
    domains: ["*"]
    routes:
      - match: { prefix: "/" }
    typed_per_filter_config:
      filter.unknown:
        "@type": type.googleapis.com/envoy.config.route.v3.FilterConfig
        is_optional: true
        config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            seconds: 123
codec_type: auto
stat_prefix: foo
http_filters:
- name: filter.unknown
  is_optional: true
    )EOF";

  create(parseHttpConnectionManagerFromYaml(config_yaml), server_factory_context_,
         validation_visitor_, outer_init_manager_, "foo.", *route_config_provider_manager_);
}

TEST_F(RdsImplTest, DestroyDuringInitialize) {
  InSequence s;
  setup();
  // EXPECT_CALL(server_factory_context_, scope());
  EXPECT_CALL(init_watcher_, ready());
  rds_.reset();
}

TEST_F(RdsImplTest, Basic) {
  InSequence s;
  Buffer::OwnedImpl empty;
  Buffer::OwnedImpl data;

  setup();

  // Make sure the initial empty route table works.
  EXPECT_EQ(nullptr, route(Http::TestRequestHeaderMapImpl{{":authority", "foo"}}));

  // Initial request.
  const std::string response1_json = R"EOF(
{
  "version_info": "1",
  "resources": [
    {
      "@type": "type.googleapis.com/envoy.config.route.v3.RouteConfiguration",
      "name": "foo_route_config",
      "virtual_hosts": null
    }
  ]
}
)EOF";
  auto response1 =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(response1_json);
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response1);

  EXPECT_CALL(init_watcher_, ready());
  EXPECT_OK(rds_callbacks_->onConfigUpdate(decoded_resources.refvec_, response1.version_info()));
  EXPECT_EQ(nullptr, route(Http::TestRequestHeaderMapImpl{{":authority", "foo"}}));

  // 2nd request with same response. Based on hash should not reload config.
  EXPECT_OK(rds_callbacks_->onConfigUpdate(decoded_resources.refvec_, response1.version_info()));
  EXPECT_EQ(nullptr, route(Http::TestRequestHeaderMapImpl{{":authority", "foo"}}));

  // Load the config and verified shared count.
  // ConfigConstSharedPtr is shared between: RouteConfigUpdateReceiverImpl, rds_ (via tls_), and
  // config local var below.
  ConfigConstSharedPtr config = rds_->configCast();
  EXPECT_EQ(3, config.use_count());

  // Third request.
  const std::string response2_json = R"EOF(
{
  "version_info": "2",
  "resources": [
    {
      "@type": "type.googleapis.com/envoy.config.route.v3.RouteConfiguration",
      "name": "foo_route_config",
      "virtual_hosts": [
        {
          "name": "integration",
          "domains": [
            "*"
          ],
          "routes": [
            {
              "match": {
                "prefix": "/foo"
              },
              "route": {
                "cluster_header": ":authority"
              }
            }
          ]
        }
      ]
    }
  ]
}
  )EOF";
  auto response2 =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(response2_json);
  const auto decoded_resources_2 =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response2);

  // Make sure we don't lookup/verify clusters.
  EXPECT_CALL(server_factory_context_.cluster_manager_, getThreadLocalCluster(Eq("bar"))).Times(0);
  EXPECT_OK(rds_callbacks_->onConfigUpdate(decoded_resources_2.refvec_, response2.version_info()));
  EXPECT_EQ("foo", route(Http::TestRequestHeaderMapImpl{{":authority", "foo"}, {":path", "/foo"}})
                       ->routeEntry()
                       ->clusterName());

  // Old config use count should be 1 now.
  EXPECT_EQ(1, config.use_count());
  EXPECT_EQ(2UL, scope_.counter("foo.rds.foo_route_config.config_reload").value());
  EXPECT_TRUE(scope_.findGaugeByString("foo.rds.foo_route_config.config_reload_time_ms"));
}

// validate there will be exception throw when unknown factory found for per virtualhost typed
// config.
TEST_F(RdsImplTest, UnknownFacotryForPerVirtualHostTypedConfig) {
  InSequence s;

  setup();

  const std::string response1_json = R"EOF(
{
  "version_info": "1",
  "resources": [
    {
      "@type": "type.googleapis.com/envoy.config.route.v3.RouteConfiguration",
      "name": "foo_route_config",
      "virtual_hosts": [
        {
          "name": "integration",
          "domains": [
            "*"
          ],
          "routes": [
            {
              "match": {
                "prefix": "/foo"
              },
              "route": {
                "cluster_header": ":authority"
              }
            }
          ],
          "typed_per_filter_config": {
            "filter.unknown": {
              "@type": "type.googleapis.com/google.protobuf.Struct"
            }
          }
        }
      ]
    }
  ]
}
)EOF";
  auto response1 =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(response1_json);
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response1);

  EXPECT_CALL(init_watcher_, ready());
  EXPECT_THROW_WITH_MESSAGE(
      EXPECT_OK(
          rds_callbacks_->onConfigUpdate(decoded_resources.refvec_, response1.version_info())),
      EnvoyException,
      "Didn't find a registered implementation for 'filter.unknown' with type URL: "
      "'google.protobuf.Struct'");
}

// Validate the optional unknown factory will be ignored for per virtualhost typed config.
TEST_F(RdsImplTest, OptionalUnknownFacotryForPerVirtualHostTypedConfig) {
  InSequence s;
  const std::string config_yaml = R"EOF(
rds:
  config_source:
    api_config_source:
      api_type: REST
      cluster_names:
      - foo_cluster
      refresh_delay: 1s
  route_config_name: foo_route_config
codec_type: auto
stat_prefix: foo
http_filters:
- name: filter.unknown
  is_optional: true
    )EOF";

  setup(config_yaml);

  const std::string response1_json = R"EOF(
{
  "version_info": "1",
  "resources": [
    {
      "@type": "type.googleapis.com/envoy.config.route.v3.RouteConfiguration",
      "name": "foo_route_config",
      "virtual_hosts": [
        {
          "name": "integration",
          "domains": [
            "*"
          ],
          "routes": [
            {
              "match": {
                "prefix": "/foo"
              },
              "route": {
                "cluster_header": ":authority"
              }
            }
          ],
          "typed_per_filter_config": {
            "filter.unknown": {
              "@type": "type.googleapis.com/envoy.config.route.v3.FilterConfig",
              "is_optional": true,
              "config": {
                "@type": "type.googleapis.com/google.protobuf.Struct"
              }
            }
          }
        }
      ]
    }
  ]
}
)EOF";
  auto response1 =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(response1_json);
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response1);

  EXPECT_CALL(init_watcher_, ready());
  EXPECT_OK(rds_callbacks_->onConfigUpdate(decoded_resources.refvec_, response1.version_info()));
}

// validate there will be exception throw when unknown factory found for per route typed config.
TEST_F(RdsImplTest, UnknownFacotryForPerRouteTypedConfig) {
  InSequence s;

  setup();

  const std::string response1_json = R"EOF(
{
  "version_info": "1",
  "resources": [
    {
      "@type": "type.googleapis.com/envoy.config.route.v3.RouteConfiguration",
      "name": "foo_route_config",
      "virtual_hosts": [
        {
          "name": "integration",
          "domains": [
            "*"
          ],
          "routes": [
            {
              "match": {
                "prefix": "/foo"
              },
              "route": {
                "cluster_header": ":authority"
              },
              "typed_per_filter_config": {
                "filter.unknown": {
                  "@type": "type.googleapis.com/google.protobuf.Struct"
                }
              }
            }
          ],
        }
      ]
    }
  ]
}
)EOF";
  auto response1 =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(response1_json);
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response1);

  EXPECT_CALL(init_watcher_, ready());
  EXPECT_THROW_WITH_MESSAGE(
      EXPECT_OK(
          rds_callbacks_->onConfigUpdate(decoded_resources.refvec_, response1.version_info())),
      EnvoyException,
      "Didn't find a registered implementation for 'filter.unknown' with type URL: "
      "'google.protobuf.Struct'");

  // The rejected configuration is rejected again when it is resent.
  EXPECT_THROW_WITH_MESSAGE(
      EXPECT_OK(
          rds_callbacks_->onConfigUpdate(decoded_resources.refvec_, response1.version_info())),
      EnvoyException,
      "Didn't find a registered implementation for 'filter.unknown' with type URL: "
      "'google.protobuf.Struct'");
}

// Validates behavior when the config is delivered but it fails PGV validation.
// The invalid config won't affect existing valid config.
TEST_F(RdsImplTest, FailureInvalidConfig) {
  InSequence s;

  setup();
  EXPECT_CALL(init_watcher_, ready());

  const std::string valid_json = R"EOF(
{
  "version_info": "1",
  "resources": [
    {
      "@type": "type.googleapis.com/envoy.config.route.v3.RouteConfiguration",
      "name": "foo_route_config",
      "virtual_hosts": null
    }
  ]
}
)EOF";

  auto response1 =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(valid_json);
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response1);
  EXPECT_OK(rds_callbacks_->onConfigUpdate(decoded_resources.refvec_, response1.version_info()));
  // Sadly the RdsRouteConfigSubscription privately inherited from
  // SubscriptionCallbacks, so we has to use reinterpret_cast here.
  RdsRouteConfigSubscription* rds_subscription =
      reinterpret_cast<RdsRouteConfigSubscription*>(rds_callbacks_);
  auto config_impl_pointer = rds_subscription->routeConfigProvider()->config();
  // Now send an invalid config update.
  const std::string invalid_json =
      R"EOF(
{
  "version_info": "1",
  "resources": [
    {
      "@type": "type.googleapis.com/envoy.config.route.v3.RouteConfiguration",
      "name": "INVALID_NAME_FOR_route_config",
      "virtual_hosts": null
    }
  ]
}
)EOF";

  auto response2 =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(invalid_json);
  const auto decoded_resources_2 =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response2);

  EXPECT_EQ(rds_callbacks_->onConfigUpdate(decoded_resources_2.refvec_, response2.version_info())
                .message(),
            "Unexpected RDS configuration (expecting foo_route_config): "
            "INVALID_NAME_FOR_route_config");

  // Verify that the config is still the old value.
  ASSERT_EQ(config_impl_pointer, rds_subscription->routeConfigProvider()->config());
}

// rds and vhds configurations change together
TEST_F(RdsImplTest, VHDSandRDSupdateTogether) {
  setup();

  const std::string response1_json = R"EOF(
{
  "version_info": "1",
  "resources": [
    {
      "@type": "type.googleapis.com/envoy.config.route.v3.RouteConfiguration",
      "name": "foo_route_config",
      "virtual_hosts": [
        {
          "name": "foo",
          "domains": [
            "foo"
          ],
          "routes": [
            {
              "match": {
                "prefix": "/foo"
              },
              "route": {
                "cluster": "foo"
              }
            }
          ]
        }
      ],
      "vhds": {
        "config_source": {
          "resource_api_version": "V3",
          "api_config_source": {
            "api_type": "DELTA_GRPC",
            "transport_api_version": "V3",
            "grpc_services": {
              "envoy_grpc": {
                "cluster_name": "xds_cluster"
              }
            }
          }
        }
      }
    }
  ]
}
)EOF";
  auto response1 =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(response1_json);
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response1);

  // The route configuration configures VHDS, so it isn't published until the initial VHDS fetch
  // has landed, and this subscription stays unready until then.
  EXPECT_CALL(init_watcher_, ready()).Times(0);
  EXPECT_OK(rds_callbacks_->onConfigUpdate(decoded_resources.refvec_, response1.version_info()));
  EXPECT_FALSE(rds_->configCast()->usesVhds());
  ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

  Envoy::Config::SubscriptionCallbacks* vhds_callbacks =
      server_factory_context_.cluster_manager_.subscription_factory_.callbacks_;
  ASSERT_NE(rds_callbacks_, vhds_callbacks);

  // Landing the initial VHDS fetch publishes the route configuration.
  const auto vhds_resources = vhdsResources("bar", "bar");
  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(vhds_resources);
  EXPECT_CALL(init_watcher_, ready());
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "1"));

  EXPECT_TRUE(rds_->configCast()->usesVhds());
  EXPECT_EQ("foo", route(Http::TestRequestHeaderMapImpl{{":authority", "foo"}, {":path", "/foo"}})
                       ->routeEntry()
                       ->clusterName());
}

TEST_F(RdsImplTest, VhdsWaitForWarmOnInitFalseMarksReadyImmediately) {
  setup();

  const std::string response_json = R"EOF(
{
  "version_info": "1",
  "resources": [
    {
      "@type": "type.googleapis.com/envoy.config.route.v3.RouteConfiguration",
      "name": "foo_route_config",
      "virtual_hosts": [
        {
          "name": "foo",
          "domains": [
            "foo"
          ],
          "routes": [
            {
              "match": {
                "prefix": "/foo"
              },
              "route": {
                "cluster": "foo"
              }
            }
          ]
        }
      ],
      "vhds": {
        "config_source": {
          "resource_api_version": "V3",
          "api_config_source": {
            "api_type": "DELTA_GRPC",
            "transport_api_version": "V3",
            "grpc_services": {
              "envoy_grpc": {
                "cluster_name": "xds_cluster"
              }
            }
          }
        },
        "wait_for_warm_on_init": false
      }
    }
  ]
}
)EOF";
  auto response =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(response_json);
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response);

  // With wait_for_warm_on_init set to false, initialization marks ready immediately upon RDS update
  // without waiting for the initial VHDS update.
  EXPECT_CALL(init_watcher_, ready());
  EXPECT_OK(rds_callbacks_->onConfigUpdate(decoded_resources.refvec_, response.version_info()));
  ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

  EXPECT_EQ(1UL, scope_.counter("foo.rds.foo_route_config.config_reload").value());
  EXPECT_TRUE(rds_->configCast()->usesVhds());
  EXPECT_EQ("foo", route(Http::TestRequestHeaderMapImpl{{":authority", "foo"}, {":path", "/foo"}})
                       ->routeEntry()
                       ->clusterName());
  EXPECT_EQ(nullptr, route(Http::TestRequestHeaderMapImpl{{":authority", "bar"}, {":path", "/"}}));

  Envoy::Config::SubscriptionCallbacks* vhds_callbacks =
      server_factory_context_.cluster_manager_.subscription_factory_.callbacks_;
  ASSERT_NE(nullptr, vhds_callbacks);
  ASSERT_NE(rds_callbacks_, vhds_callbacks);

  // Subsequent VHDS updates publish the new virtual hosts without re-firing init_watcher_.ready().
  EXPECT_CALL(init_watcher_, ready()).Times(0);
  const auto vhds_resources = vhdsResources("bar", "bar");
  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(vhds_resources);
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "1"));

  EXPECT_EQ(2UL, scope_.counter("foo.rds.foo_route_config.config_reload").value());
  EXPECT_EQ(1UL, scope_.counter("foo.rds.vhds.foo_route_config.config_reload").value());
  EXPECT_EQ("foo", route(Http::TestRequestHeaderMapImpl{{":authority", "foo"}, {":path", "/foo"}})
                       ->routeEntry()
                       ->clusterName());
  EXPECT_EQ("foo", route(Http::TestRequestHeaderMapImpl{{":authority", "bar"}, {":path", "/"}})
                       ->routeEntry()
                       ->clusterName());

  vhds_callbacks->onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::FetchTimedout,
                                       nullptr);
}

// VHDS added by an RDS update to a route configuration that didn't have it before starts the VHDS
// subscription.
TEST_F(RdsImplTest, VHDSAddedByALaterRDSUpdate) {
  setup();

  const std::string without_vhds_json = R"EOF(
{
  "version_info": "1",
  "resources": [
    {
      "@type": "type.googleapis.com/envoy.config.route.v3.RouteConfiguration",
      "name": "foo_route_config",
      "virtual_hosts": [
        {
          "name": "foo",
          "domains": ["foo"],
          "routes": [{"match": {"prefix": "/foo"}, "route": {"cluster": "foo"}}]
        }
      ]
    }
  ]
}
)EOF";
  auto response1 =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(without_vhds_json);
  const auto decoded_resources_1 =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response1);

  EXPECT_CALL(init_watcher_, ready());
  EXPECT_OK(rds_callbacks_->onConfigUpdate(decoded_resources_1.refvec_, response1.version_info()));
  EXPECT_FALSE(rds_->configCast()->usesVhds());
  // No VHDS subscription yet, so the RDS one is still the most recently created subscription.
  EXPECT_EQ(rds_callbacks_,
            server_factory_context_.cluster_manager_.subscription_factory_.callbacks_);

  auto response2 = TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(
      vhdsRdsConfigJson("2"));
  const auto decoded_resources_2 =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response2);
  EXPECT_OK(rds_callbacks_->onConfigUpdate(decoded_resources_2.refvec_, response2.version_info()));

  // The VHDS subscription was created, so it is now the most recently created subscription. This
  // subscription has already published a route configuration, so the update goes live right away
  // and the VHDS subscription warms up with a throwaway init manager rather than holding the live
  // route configuration back until its initial fetch lands.
  Envoy::Config::SubscriptionCallbacks* vhds_callbacks =
      server_factory_context_.cluster_manager_.subscription_factory_.callbacks_;
  EXPECT_NE(rds_callbacks_, vhds_callbacks);
  EXPECT_TRUE(rds_->configCast()->usesVhds());

  const auto vhds_resources = vhdsResources("bar", "bar");
  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(vhds_resources);
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "2"));
  EXPECT_TRUE(rds_->configCast()->usesVhds());
}

// A VHDS update publishes through the RDS publishing path, so that everything that hangs off it -
// the route config provider, the update callbacks that scoped RDS registers - sees the rebuilt
// route configuration. It must not re-create the VHDS subscription that is delivering the update.
TEST_F(RdsImplTest, VhdsUpdatePublishesWithoutRecreatingTheVhdsSubscription) {
  setup();

  // The route configurations that every worker has installed, which include the virtual hosts
  // that VHDS delivered.
  std::vector<envoy::config::route::v3::RouteConfiguration> installed;
  auto handle = server_factory_context_.workerConfigUpdateNotifier()
                    .addCallback<envoy::config::route::v3::RouteConfiguration>(
                        "foo_route_config",
                        [&](const auto& resource, const auto&) { installed.push_back(resource); });
  const auto has_virtual_host = [](const envoy::config::route::v3::RouteConfiguration& config,
                                   absl::string_view name) {
    return std::any_of(config.virtual_hosts().begin(), config.virtual_hosts().end(),
                       [name](const auto& virtual_host) { return virtual_host.name() == name; });
  };

  auto rds_response = TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(
      vhdsRdsConfigJson("1"));
  const auto decoded_rds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(rds_response);

  EXPECT_CALL(init_watcher_, ready());
  EXPECT_OK(
      rds_callbacks_->onConfigUpdate(decoded_rds_resources.refvec_, rds_response.version_info()));
  // Not published yet: the route configuration waits for the initial VHDS fetch.
  EXPECT_EQ(0UL, scope_.counter("foo.rds.foo_route_config.config_reload").value());

  // The RDS update created the VHDS subscription, so the subscription factory now hands out its
  // callbacks.
  Envoy::Config::SubscriptionCallbacks* vhds_callbacks =
      server_factory_context_.cluster_manager_.subscription_factory_.callbacks_;
  ASSERT_NE(nullptr, vhds_callbacks);
  ASSERT_NE(rds_callbacks_, vhds_callbacks);

  // The initial VHDS fetch publishes the route configuration that was waiting for it.
  const auto first_vhds_resources = vhdsResources("bar", "bar");
  const auto first_decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(first_vhds_resources);
  EXPECT_OK(vhds_callbacks->onConfigUpdate(first_decoded_vhds_resources.refvec_, {}, "2"));
  EXPECT_EQ(1UL, scope_.counter("foo.rds.foo_route_config.config_reload").value());

  // Deliver a second VHDS update through the same subscription.
  const auto second_vhds_resources = vhdsResources("baz", "baz");
  const auto second_decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(second_vhds_resources);
  EXPECT_OK(vhds_callbacks->onConfigUpdate(second_decoded_vhds_resources.refvec_, {}, "3"));

  // The VhdsSubscription survived delivering its own updates, i.e. it wasn't re-created and
  // destroyed while its onConfigUpdate() was on the stack.
  EXPECT_EQ(2UL, scope_.counter("foo.rds.vhds.foo_route_config.config_reload").value());
  EXPECT_EQ(vhds_callbacks,
            server_factory_context_.cluster_manager_.subscription_factory_.callbacks_);
  // The RDS publishing path ran for each VHDS update, which is what propagates the rebuilt route
  // configuration to the update callbacks.
  EXPECT_EQ(2UL, scope_.counter("foo.rds.foo_route_config.config_reload").value());
  // Each VHDS update is notified with the route configuration that it installed.
  ASSERT_EQ(2, installed.size());
  EXPECT_TRUE(has_virtual_host(installed[0], "bar"));
  EXPECT_TRUE(has_virtual_host(installed[1], "baz"));

  // Pushing the same RDS response again changes nothing, so nothing is installed or notified.
  EXPECT_OK(rds_callbacks_->onConfigUpdate(decoded_rds_resources.refvec_, "4"));
  EXPECT_EQ(2UL, scope_.counter("foo.rds.foo_route_config.config_reload").value());
  EXPECT_EQ(2, installed.size());

  // A changed RDS response is notified with the change, and keeps the VHDS virtual hosts.
  auto changed_rds = TestUtility::anyConvert<envoy::config::route::v3::RouteConfiguration>(
      rds_response.resources(0));
  changed_rds.set_ignore_port_in_host_matching(true);
  const auto changed_resources = TestUtility::decodeResources({changed_rds});
  EXPECT_OK(rds_callbacks_->onConfigUpdate(changed_resources.refvec_, "5"));
  ASSERT_EQ(3, installed.size());
  EXPECT_TRUE(installed[2].ignore_port_in_host_matching());
  EXPECT_TRUE(has_virtual_host(installed[2], "baz"));

  EXPECT_EQ("foo", route(Http::TestRequestHeaderMapImpl{{":authority", "bar"}, {":path", "/"}})
                       ->routeEntry()
                       ->clusterName());
}

// An RDS update that leaves the VHDS configuration unchanged keeps the VHDS subscription that is
// already running: that subscription is the one delivering the virtual hosts of the route
// configuration that is being updated.
TEST_F(RdsImplTest, RdsUpdateWithUnchangedVhdsKeepsTheVhdsSubscription) {
  setup();

  // Exactly one VHDS subscription is created for all of the RDS updates below, i.e. the first one
  // creates it and the later ones neither re-create nor drop it.
  EXPECT_CALL(server_factory_context_.cluster_manager_.subscription_factory_,
              subscriptionFromConfigSource(_, _, _, _, _, _));

  auto first_rds_response =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(
          vhdsRdsConfigJson("1"));
  const auto first_decoded_rds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(
          first_rds_response);
  EXPECT_CALL(init_watcher_, ready());
  EXPECT_OK(rds_callbacks_->onConfigUpdate(first_decoded_rds_resources.refvec_,
                                           first_rds_response.version_info()));

  Envoy::Config::SubscriptionCallbacks* vhds_callbacks =
      server_factory_context_.cluster_manager_.subscription_factory_.callbacks_;
  ASSERT_NE(nullptr, vhds_callbacks);
  ASSERT_NE(rds_callbacks_, vhds_callbacks);

  // The initial VHDS fetch publishes the route configuration that was waiting for it.
  const auto vhds_resources = vhdsResources("bar", "bar");
  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(vhds_resources);
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "1"));
  EXPECT_EQ(1UL, scope_.counter("foo.rds.foo_route_config.config_reload").value());

  // A second RDS update changes the virtual hosts of the route configuration but not its VHDS
  // configuration, so the VHDS subscription of the first update is kept.
  auto second_rds_response =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(
          vhdsRdsConfigJson("2", "baz"));
  const auto second_decoded_rds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(
          second_rds_response);
  EXPECT_OK(rds_callbacks_->onConfigUpdate(second_decoded_rds_resources.refvec_,
                                           second_rds_response.version_info()));
  EXPECT_EQ(2UL, scope_.counter("foo.rds.foo_route_config.config_reload").value());
  EXPECT_EQ(vhds_callbacks,
            server_factory_context_.cluster_manager_.subscription_factory_.callbacks_);

  // A third one behaves the same way. If the second update had dropped the subscription, this one
  // would have had to create a new one, because a route configuration that configures VHDS without
  // a subscription to deliver its virtual hosts is never updated again.
  auto third_rds_response =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(
          vhdsRdsConfigJson("3", "qux"));
  const auto third_decoded_rds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(
          third_rds_response);
  EXPECT_OK(rds_callbacks_->onConfigUpdate(third_decoded_rds_resources.refvec_,
                                           third_rds_response.version_info()));
  EXPECT_EQ(3UL, scope_.counter("foo.rds.foo_route_config.config_reload").value());
  EXPECT_EQ(vhds_callbacks,
            server_factory_context_.cluster_manager_.subscription_factory_.callbacks_);

  // The virtual host that VHDS delivered is still merged into the route configuration of the last
  // RDS update.
  EXPECT_TRUE(rds_->configCast()->usesVhds());
  EXPECT_EQ("foo", route(Http::TestRequestHeaderMapImpl{{":authority", "qux"}, {":path", "/qux"}})
                       ->routeEntry()
                       ->clusterName());
  EXPECT_EQ("foo", route(Http::TestRequestHeaderMapImpl{{":authority", "bar"}, {":path", "/"}})
                       ->routeEntry()
                       ->clusterName());
}

// Validate behavior when the config fails delivery at the subscription level.
TEST_F(RdsImplTest, FailureSubscription) {
  InSequence s;

  setup();

  EXPECT_CALL(init_watcher_, ready());
  // onConfigUpdateFailed() should not be called for gRPC stream connection failure
  rds_callbacks_->onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::FetchTimedout, {});
}

// Verifies that a queued up request for a virtual host update doesn't crash if
// RdsRouteConfigProvider is deallocated
TEST_F(RdsImplTest, VirtualHostUpdateWhenProviderHasBeenDeallocated) {
  const std::string rds_config = R"EOF(
rds:
  route_config_name: my_route
  config_source:
    api_config_source:
      api_type: GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
)EOF";

  Event::PostCb post_cb;
  testing::NiceMock<Event::MockDispatcher> local_thread_dispatcher;
  testing::MockFunction<void(bool)> mock_callback;
  {
    auto rds =
        create(parseHttpConnectionManagerFromYaml(rds_config), server_factory_context_,
               validation_visitor_, outer_init_manager_, "foo.", *route_config_provider_manager_);

    EXPECT_CALL(server_factory_context_.dispatcher_, post(_))
        .WillOnce([&post_cb](Event::PostCb cb) { post_cb = std::move(cb); });
    handles_.push_back(rds->requestVirtualHostsUpdate(
        "testing", local_thread_dispatcher,
        std::make_shared<Http::RouteConfigUpdatedCallback>(
            Http::RouteConfigUpdatedCallback(mock_callback.AsStdFunction())),
        std::nullopt));
  }

  // Invoke the callback that was scheduled on the main thread
  // RdsRouteConfigProvider in rds is out of scope and callback's captured parameters are no longer
  // valid
  EXPECT_CALL(mock_callback, Call(_)).Times(0);
  EXPECT_NO_THROW(post_cb());
}

TEST_F(RdsImplTest, RdsRouteConfigProviderImplSubscriptionSetup) {
  setup();
  EXPECT_CALL(init_watcher_, ready());
  RdsRouteConfigSubscription& subscription =
      dynamic_cast<RdsRouteConfigProviderImpl&>(*rds_).subscription();
  EXPECT_EQ(rds_.get(), subscription.routeConfigProvider());
}

class RdsRouteConfigSubscriptionTest : public RdsTestBase {
public:
  RdsRouteConfigSubscriptionTest() {
    EXPECT_CALL(server_factory_context_.admin_.config_tracker_, add_("routes", _));
    route_config_provider_manager_ =
        std::make_unique<RouteConfigProviderManagerImpl>(server_factory_context_.admin_);
  }

  ~RdsRouteConfigSubscriptionTest() override {
    server_factory_context_.thread_local_.shutdownThread();
  }

  RouteConfigProviderManagerImplPtr route_config_provider_manager_;
};

class RouteConfigProviderManagerImplTest : public RdsTestBase {
public:
  void setup() {
    // Get a RouteConfigProvider. This one should create an entry in the RouteConfigProviderManager.
    rds_.set_route_config_name("foo_route_config");
    rds_.mutable_config_source()->set_path("foo_path");
    provider_ = route_config_provider_manager_->createRdsRouteConfigProvider(
        rds_, server_factory_context_, "foo_prefix.", outer_init_manager_);
    rds_callbacks_ = server_factory_context_.cluster_manager_.subscription_factory_.callbacks_;
  }

  RouteConfigProviderManagerImplTest() {
    EXPECT_CALL(server_factory_context_.admin_.config_tracker_, add_("routes", _));
    route_config_provider_manager_ =
        std::make_unique<RouteConfigProviderManagerImpl>(server_factory_context_.admin_);
  }

  ~RouteConfigProviderManagerImplTest() override {
    server_factory_context_.thread_local_.shutdownThread();
  }

  envoy::extensions::filters::network::http_connection_manager::v3::Rds rds_;
  RouteConfigProviderManagerImplPtr route_config_provider_manager_;
  RouteConfigProviderSharedPtr provider_;
};

envoy::config::route::v3::RouteConfiguration
parseRouteConfigurationFromV3Yaml(const std::string& yaml) {
  envoy::config::route::v3::RouteConfiguration route_config;
  TestUtility::loadFromYaml(yaml, route_config);
  return route_config;
}

TEST_F(RouteConfigProviderManagerImplTest, ConfigDumpDuringProviderDestruction) {
  setup();
  outer_init_manager_.initialize(init_watcher_);

  init_watcher_.expectReady().WillOnce([this]() {
    UniversalStringMatcher name_matcher;
    const auto config_dump = route_config_provider_manager_->dumpRouteConfigs(name_matcher);
    EXPECT_TRUE(config_dump->dynamic_route_configs().empty());
  });

  provider_.reset();
}

TEST_F(RouteConfigProviderManagerImplTest, ConfigDump) {
  UniversalStringMatcher universal_name_matcher;
  auto message_ptr =
      server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["routes"](
          universal_name_matcher);
  const auto& route_config_dump =
      TestUtility::downcastAndValidate<const envoy::admin::v3::RoutesConfigDump&>(*message_ptr);

  // No routes at all, no last_updated timestamp
  envoy::admin::v3::RoutesConfigDump expected_route_config_dump;
  TestUtility::loadFromYaml(R"EOF(
static_route_configs:
dynamic_route_configs:
)EOF",
                            expected_route_config_dump);
  EXPECT_EQ(expected_route_config_dump.DebugString(), route_config_dump.DebugString());

  const std::string config_yaml = R"EOF(
name: foo
virtual_hosts:
  - name: bar
    domains: ["*"]
    routes:
      - match: { prefix: "/" }
        route: { cluster: baz }
)EOF";

  timeSystem().setSystemTime(std::chrono::milliseconds(1234567891234));

  // Only static route.
  server_factory_context_.cluster_manager_.initializeClusters({"baz"}, {});
  RouteConfigProviderPtr static_config =
      route_config_provider_manager_->createStaticRouteConfigProvider(
          parseRouteConfigurationFromV3Yaml(config_yaml), server_factory_context_,
          outer_init_manager_, validation_visitor_);
  message_ptr = server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["routes"](
      universal_name_matcher);
  const auto& route_config_dump2 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::RoutesConfigDump&>(*message_ptr);
  TestUtility::loadFromYaml(R"EOF(
static_route_configs:
  - route_config:
      "@type": type.googleapis.com/envoy.config.route.v3.RouteConfiguration
      name: foo
      virtual_hosts:
        - name: bar
          domains: ["*"]
          routes:
            - match: { prefix: "/" }
              route: { cluster: baz }
    last_updated:
      seconds: 1234567891
      nanos: 234000000
dynamic_route_configs:
)EOF",
                            expected_route_config_dump);
  EXPECT_EQ(expected_route_config_dump.DebugString(), route_config_dump2.DebugString());

  // Static + dynamic.
  setup();
  EXPECT_CALL(*server_factory_context_.cluster_manager_.subscription_factory_.subscription_,
              start(_));
  outer_init_manager_.initialize(init_watcher_);

  const std::string response1_json = R"EOF(
{
  "version_info": "1",
  "resources": [
    {
      "@type": "type.googleapis.com/envoy.config.route.v3.RouteConfiguration",
      "name": "foo_route_config",
      "virtual_hosts": null
    }
  ]
}
)EOF";
  auto response1 =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(response1_json);
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response1);

  EXPECT_CALL(init_watcher_, ready());
  EXPECT_OK(rds_callbacks_->onConfigUpdate(decoded_resources.refvec_, response1.version_info()));
  message_ptr = server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["routes"](
      universal_name_matcher);
  const auto& route_config_dump3 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::RoutesConfigDump&>(*message_ptr);
  TestUtility::loadFromYaml(R"EOF(
static_route_configs:
  - route_config:
      "@type": type.googleapis.com/envoy.config.route.v3.RouteConfiguration
      name: foo
      virtual_hosts:
        - name: bar
          domains: ["*"]
          routes:
            - match: { prefix: "/" }
              route: { cluster: baz }
    last_updated:
      seconds: 1234567891
      nanos: 234000000
dynamic_route_configs:
  - version_info: "1"
    route_config:
      "@type": type.googleapis.com/envoy.config.route.v3.RouteConfiguration
      name: foo_route_config
      virtual_hosts:
    last_updated:
      seconds: 1234567891
      nanos: 234000000
)EOF",
                            expected_route_config_dump);
  EXPECT_EQ(expected_route_config_dump.DebugString(), route_config_dump3.DebugString());

  MockStringMatcher mock_name_matcher;
  EXPECT_CALL(mock_name_matcher, match("foo")).WillOnce(Return(true));
  EXPECT_CALL(mock_name_matcher, match("foo_route_config")).WillOnce(Return(false));
  message_ptr = server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["routes"](
      mock_name_matcher);
  const auto& route_config_dump4 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::RoutesConfigDump&>(*message_ptr);
  TestUtility::loadFromYaml(R"EOF(
static_route_configs:
  - route_config:
      "@type": type.googleapis.com/envoy.config.route.v3.RouteConfiguration
      name: foo
      virtual_hosts:
        - name: bar
          domains: ["*"]
          routes:
            - match: { prefix: "/" }
              route: { cluster: baz }
    last_updated:
      seconds: 1234567891
      nanos: 234000000
)EOF",
                            expected_route_config_dump);
  EXPECT_EQ(expected_route_config_dump.DebugString(), route_config_dump4.DebugString());

  EXPECT_CALL(mock_name_matcher, match("foo")).WillOnce(Return(false));
  EXPECT_CALL(mock_name_matcher, match("foo_route_config")).WillOnce(Return(true));
  message_ptr = server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["routes"](
      mock_name_matcher);
  const auto& route_config_dump5 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::RoutesConfigDump&>(*message_ptr);
  TestUtility::loadFromYaml(R"EOF(
dynamic_route_configs:
  - version_info: "1"
    route_config:
      "@type": type.googleapis.com/envoy.config.route.v3.RouteConfiguration
      name: foo_route_config
      virtual_hosts:
    last_updated:
      seconds: 1234567891
      nanos: 234000000
)EOF",
                            expected_route_config_dump);
  EXPECT_EQ(expected_route_config_dump.DebugString(), route_config_dump5.DebugString());
}

TEST_F(RouteConfigProviderManagerImplTest, Basic) {
  Buffer::OwnedImpl data;

  // Get a RouteConfigProvider. This one should create an entry in the RouteConfigProviderManager.
  setup();

  EXPECT_FALSE(provider_->configInfo().has_value());

  const auto route_config = parseRouteConfigurationFromV3Yaml(R"EOF(
name: foo_route_config
virtual_hosts:
  - name: bar
    domains: ["*"]
    routes:
      - match: { prefix: "/" }
        route: { cluster: baz }
)EOF");
  const auto decoded_resources = TestUtility::decodeResources({route_config});

  EXPECT_OK(
      server_factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
          decoded_resources.refvec_, "1"));

  RouteConfigProviderSharedPtr provider2 =
      route_config_provider_manager_->createRdsRouteConfigProvider(
          rds_, server_factory_context_, "foo_prefix", outer_init_manager_);

  // provider2 should have route config immediately after create
  EXPECT_TRUE(provider2->configInfo().has_value());

  EXPECT_EQ(provider_, provider2) << "fail to obtain the same rds config provider object";

  // So this means that both provider have same subscription.
  EXPECT_EQ(&dynamic_cast<RdsRouteConfigProviderImpl&>(*provider_).subscription(),
            &dynamic_cast<RdsRouteConfigProviderImpl&>(*provider2).subscription());
  EXPECT_EQ(&provider_->configInfo().value().config_, &provider2->configInfo().value().config_);

  envoy::extensions::filters::network::http_connection_manager::v3::Rds rds2;
  rds2.set_route_config_name("foo_route_config");
  rds2.mutable_config_source()->set_path("bar_path");
  RouteConfigProviderSharedPtr provider3 =
      route_config_provider_manager_->createRdsRouteConfigProvider(
          rds2, server_factory_context_, "foo_prefix", outer_init_manager_);
  EXPECT_NE(provider3, provider_);
  EXPECT_OK(
      server_factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
          decoded_resources.refvec_, "provider3"));
  UniversalStringMatcher universal_name_matcher;
  EXPECT_EQ(2UL, route_config_provider_manager_->dumpRouteConfigs(universal_name_matcher)
                     ->dynamic_route_configs()
                     .size());

  provider_.reset();
  provider2.reset();

  // All shared_ptrs to the provider pointed at by provider1, and provider2 have been deleted, so
  // now we should only have the provider pointed at by provider3.
  auto dynamic_route_configs =
      route_config_provider_manager_->dumpRouteConfigs(universal_name_matcher)
          ->dynamic_route_configs();
  EXPECT_EQ(1UL, dynamic_route_configs.size());

  // Make sure the left one is provider3
  EXPECT_EQ("provider3", dynamic_route_configs[0].version_info());

  provider3.reset();

  EXPECT_EQ(0UL, route_config_provider_manager_->dumpRouteConfigs(universal_name_matcher)
                     ->dynamic_route_configs()
                     .size());
}

TEST_F(RouteConfigProviderManagerImplTest, SameProviderOnTwoInitManager) {
  Buffer::OwnedImpl data;
  // Get a RouteConfigProvider. This one should create an entry in the RouteConfigProviderManager.
  setup();

  EXPECT_FALSE(provider_->configInfo().has_value());

  NiceMock<Server::Configuration::MockServerFactoryContext> mock_factory_context2;

  Init::WatcherImpl real_watcher("real", []() {});
  Init::ManagerImpl real_init_manager("real");

  RouteConfigProviderSharedPtr provider2 =
      route_config_provider_manager_->createRdsRouteConfigProvider(rds_, mock_factory_context2,
                                                                   "foo_prefix", real_init_manager);

  EXPECT_FALSE(provider2->configInfo().has_value());

  EXPECT_EQ(provider_, provider2) << "fail to obtain the same rds config provider object";
  real_init_manager.initialize(real_watcher);
  EXPECT_EQ(Init::Manager::State::Initializing, real_init_manager.state());

  {
    const auto route_config = parseRouteConfigurationFromV3Yaml(R"EOF(
name: foo_route_config
virtual_hosts:
  - name: bar
    domains: ["*"]
    routes:
      - match: { prefix: "/" }
        route: { cluster: baz }
)EOF");
    const auto decoded_resources = TestUtility::decodeResources({route_config});

    EXPECT_OK(
        server_factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
            decoded_resources.refvec_, "1"));

    EXPECT_TRUE(provider_->configInfo().has_value());
    EXPECT_TRUE(provider2->configInfo().has_value());
    EXPECT_EQ(Init::Manager::State::Initialized, real_init_manager.state());
  }
}

TEST_F(RouteConfigProviderManagerImplTest, OnConfigUpdateEmpty) {
  setup();
  EXPECT_CALL(*server_factory_context_.cluster_manager_.subscription_factory_.subscription_,
              start(_));
  outer_init_manager_.initialize(init_watcher_);
  EXPECT_CALL(init_watcher_, ready());
  EXPECT_OK(
      server_factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
          {}, ""));
}

TEST_F(RouteConfigProviderManagerImplTest, OnConfigUpdateWrongSize) {
  setup();
  EXPECT_CALL(*server_factory_context_.cluster_manager_.subscription_factory_.subscription_,
              start(_));
  outer_init_manager_.initialize(init_watcher_);
  envoy::config::route::v3::RouteConfiguration route_config;
  const auto decoded_resources = TestUtility::decodeResources({route_config, route_config});
  EXPECT_CALL(init_watcher_, ready());
  EXPECT_EQ(server_factory_context_.cluster_manager_.subscription_factory_.callbacks_
                ->onConfigUpdate(decoded_resources.refvec_, "")
                .message(),
            "Unexpected RDS resource length: 2");
}

// Regression test for https://github.com/envoyproxy/envoy/issues/7939
TEST_F(RouteConfigProviderManagerImplTest, ConfigDumpAfterConfigRejected) {
  UniversalStringMatcher universal_name_matcher;
  auto message_ptr =
      server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["routes"](
          universal_name_matcher);
  const auto& route_config_dump =
      TestUtility::downcastAndValidate<const envoy::admin::v3::RoutesConfigDump&>(*message_ptr);

  // No routes at all, no last_updated timestamp
  envoy::admin::v3::RoutesConfigDump expected_route_config_dump;
  TestUtility::loadFromYaml(R"EOF(
static_route_configs:
dynamic_route_configs:
)EOF",
                            expected_route_config_dump);
  EXPECT_EQ(expected_route_config_dump.DebugString(), route_config_dump.DebugString());

  timeSystem().setSystemTime(std::chrono::milliseconds(1234567891234));

  // dynamic.
  setup();
  EXPECT_CALL(*server_factory_context_.cluster_manager_.subscription_factory_.subscription_,
              start(_));
  outer_init_manager_.initialize(init_watcher_);

  const std::string response1_yaml = R"EOF(
version_info: '1'
resources:
- "@type": type.googleapis.com/envoy.config.route.v3.RouteConfiguration
  name: foo_route_config
  virtual_hosts:
  - name: integration
    domains:
    - "*"
    routes:
    - match:
        prefix: "/foo"
      route:
        cluster_header: ":authority"
  - name: duplicate
    domains:
    - "*"
    routes:
    - match:
        prefix: "/foo"
      route:
        cluster_header: ":authority"
)EOF";
  auto response1 =
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(response1_yaml);
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response1);

  EXPECT_CALL(init_watcher_, ready());

  EXPECT_THROW_WITH_MESSAGE(EXPECT_OK(rds_callbacks_->onConfigUpdate(decoded_resources.refvec_,
                                                                     response1.version_info())),
                            EnvoyException,
                            "Only a single wildcard domain is permitted in route foo_route_config");

  message_ptr = server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["routes"](
      universal_name_matcher);
  const auto& route_config_dump3 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::RoutesConfigDump&>(*message_ptr);
  TestUtility::loadFromYaml(R"EOF(
static_route_configs:
dynamic_route_configs:
)EOF",
                            expected_route_config_dump);
  EXPECT_EQ(expected_route_config_dump.DebugString(), route_config_dump3.DebugString());
}

TEST_F(RouteConfigProviderManagerImplTest, NormalizeDynamicProviderConfig) {
  setup();

  const auto route_config = parseRouteConfigurationFromV3Yaml(R"EOF(
name: foo_route_config
virtual_hosts:
  - name: bar
    domains: ["*"]
    routes:
      - match: { prefix: "/" }
        route: { cluster: baz }
)EOF");
  const auto decoded_resources = TestUtility::decodeResources({route_config});

  EXPECT_OK(
      server_factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
          decoded_resources.refvec_, "1"));

  UniversalStringMatcher universal_name_matcher;
  EXPECT_EQ(1UL, route_config_provider_manager_->dumpRouteConfigs(universal_name_matcher)
                     ->dynamic_route_configs()
                     .size());

  // Test that modifying the initial_fetch_timeout in the config_source doesn't affect
  // provider selection due to config normalization.
  envoy::extensions::filters::network::http_connection_manager::v3::Rds rds2;
  rds2 = rds_;
  // Modify parameters which should not affect the provider. The same provider should be picked,
  // regardless of the fact that initial_fetch_timeout is different for both configs.
  rds2.mutable_config_source()->mutable_initial_fetch_timeout()->set_seconds(
      rds_.config_source().initial_fetch_timeout().seconds() + 1);

  RouteConfigProviderSharedPtr provider2 =
      route_config_provider_manager_->createRdsRouteConfigProvider(
          rds2, server_factory_context_, "foo_prefix", outer_init_manager_);

  EXPECT_OK(
      server_factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
          decoded_resources.refvec_, "provider2"));
  // We expect only 1 provider since the configurations are considered equivalent after
  // normalization.
  EXPECT_EQ(1UL, route_config_provider_manager_->dumpRouteConfigs(universal_name_matcher)
                     ->dynamic_route_configs()
                     .size());
}

class RdsVhdsOnDemandTest : public RdsImplTest {
public:
  // Applies an RDS update that configures VHDS and returns the VHDS subscription callbacks.
  Envoy::Config::SubscriptionCallbacks* setupWithVhds() {
    setup();
    auto rds_response = TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(
        vhdsRdsConfigJson("1"));
    const auto decoded_rds_resources =
        TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(rds_response);
    EXPECT_CALL(init_watcher_, ready());
    EXPECT_OK(
        rds_callbacks_->onConfigUpdate(decoded_rds_resources.refvec_, rds_response.version_info()));
    return server_factory_context_.cluster_manager_.subscription_factory_.callbacks_;
  }

  // A VHDS delta response resolving the alias for `domain` to a virtual host serving it.
  static Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource>
  aliasedVhdsResources(const std::string& name, const std::string& domain) {
    auto resources = vhdsResources(name, domain);
    resources.Mutable(0)->add_aliases("foo_route_config/" + domain);
    return resources;
  }

  // A VHDS delta response answering that the virtual host of the aliased domain doesn't exist.
  static Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource>
  emptyVhdsResource(const std::string& domain) {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> resources;
    resources.Add()->set_name("foo_route_config/" + domain);
    return resources;
  }

  Envoy::Config::MockSubscription& vhdsSubscription() {
    return *server_factory_context_.cluster_manager_.subscription_factory_.subscription_;
  }

  testing::NiceMock<Event::MockDispatcher> local_thread_dispatcher_;
  testing::MockFunction<void(bool)> mock_callback_;
  std::shared_ptr<Http::RouteConfigUpdatedCallback> callback_holder_{
      std::make_shared<Http::RouteConfigUpdatedCallback>(mock_callback_.AsStdFunction())};
};

// An on-demand request for an alias the server has already answered to an earlier request is
// answered from the published route configuration, without another round trip through VHDS.
TEST_F(RdsVhdsOnDemandTest, AnsweredAliasIsAnsweredLocally) {
  Envoy::Config::SubscriptionCallbacks* vhds_callbacks = setupWithVhds();
  ASSERT_NE(nullptr, vhds_callbacks);

  // Land the initial fetch, which is what publishes the route configuration.
  const auto initial_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          vhdsResources("vhost_initial", "initial.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(initial_resources.refvec_, {}, "1"));

  // The first request for 'bar.com' goes to the server and is queued.
  EXPECT_CALL(vhdsSubscription(),
              requestOnDemandUpdate(absl::flat_hash_set<std::string>{"foo_route_config/bar.com"}));
  EXPECT_CALL(mock_callback_, Call(_)).Times(0);
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_,
                                                     callback_holder_, std::nullopt));
  ::testing::Mock::VerifyAndClearExpectations(&mock_callback_);

  // The server resolves the alias of 'bar.com' to the virtual host 'vhost_bar', which answers
  // the queued request.
  EXPECT_CALL(mock_callback_, Call(true));
  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          aliasedVhdsResources("vhost_bar", "bar.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "2"));
  ::testing::Mock::VerifyAndClearExpectations(&mock_callback_);

  // A repeated request for the answered alias doesn't go back to the server and is answered with
  // the existence of the virtual host in the published configuration. Both dispatcher mocks run
  // their posted callbacks inline.
  EXPECT_CALL(vhdsSubscription(), requestOnDemandUpdate(_)).Times(0);
  EXPECT_CALL(mock_callback_, Call(true));
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_,
                                                     callback_holder_, std::nullopt));
}

// A name or alias the server volunteered without a request never enters the answered cache: the
// first request for such an alias still goes to the server, so that the alias becomes part of
// the subscription interest and survives a stream reconnect. Answering it locally instead would
// serve data the server has no obligation to ever update.
TEST_F(RdsVhdsOnDemandTest, UnrequestedAliasIsNotAnsweredLocally) {
  Envoy::Config::SubscriptionCallbacks* vhds_callbacks = setupWithVhds();
  ASSERT_NE(nullptr, vhds_callbacks);

  // The server pushes 'vhost_bar' with the alias of 'bar.com' unsolicited.
  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          aliasedVhdsResources("vhost_bar", "bar.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "1"));

  // The first request for 'bar.com' is not answered locally.
  EXPECT_CALL(vhdsSubscription(),
              requestOnDemandUpdate(absl::flat_hash_set<std::string>{"foo_route_config/bar.com"}));
  EXPECT_CALL(mock_callback_, Call(_)).Times(0);
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_,
                                                     callback_holder_, std::nullopt));
}

// An alias the server answered with an empty resource (the virtual host doesn't exist) is
// answered locally with 'false' on a repeated request instead of asking the server again.
TEST_F(RdsVhdsOnDemandTest, AnsweredEmptyAliasIsAnsweredLocally) {
  Envoy::Config::SubscriptionCallbacks* vhds_callbacks = setupWithVhds();
  ASSERT_NE(nullptr, vhds_callbacks);

  // Land the initial fetch, which is what publishes the route configuration.
  const auto initial_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          vhdsResources("vhost_bar", "bar.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(initial_resources.refvec_, {}, "1"));

  // The first request for an unanswered domain goes to the server.
  EXPECT_CALL(vhdsSubscription(), requestOnDemandUpdate(absl::flat_hash_set<std::string>{
                                      "foo_route_config/unknown.com"}));
  EXPECT_CALL(mock_callback_, Call(_)).Times(0);
  handles_.push_back(rds_->requestVirtualHostsUpdate("unknown.com", local_thread_dispatcher_,
                                                     callback_holder_, std::nullopt));
  ::testing::Mock::VerifyAndClearExpectations(&mock_callback_);

  // The server answers with an empty resource: the virtual host doesn't exist. That answers the
  // queued request with 'false'.
  const auto decoded_empty_resource =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          emptyVhdsResource("unknown.com"));
  EXPECT_CALL(mock_callback_, Call(false));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_empty_resource.refvec_, {}, "2"));
  ::testing::Mock::VerifyAndClearExpectations(&mock_callback_);

  // A repeated request for the same domain is answered locally with 'false', without going back
  // to the server.
  EXPECT_CALL(vhdsSubscription(), requestOnDemandUpdate(_)).Times(0);
  EXPECT_CALL(mock_callback_, Call(false));
  handles_.push_back(rds_->requestVirtualHostsUpdate("unknown.com", local_thread_dispatcher_,
                                                     callback_holder_, std::nullopt));
}

// A callback that is queued although its alias is already answered (this happens when the
// request arrives while the answering update is still warming, or when the update that carried
// the alias is superseded before it is published) is resolved at the next publish, even though
// that update doesn't carry the alias among its own resource ids.
TEST_F(RdsVhdsOnDemandTest, QueuedCallbackForAnsweredAliasResolvesOnNextPublish) {
  TestScopedRuntime scoped_runtime;

  Envoy::Config::SubscriptionCallbacks* vhds_callbacks = setupWithVhds();
  ASSERT_NE(nullptr, vhds_callbacks);

  // Land the initial fetch, which is what publishes the route configuration.
  const auto initial_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          vhdsResources("vhost_initial", "initial.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(initial_resources.refvec_, {}, "1"));

  // The first request for 'bar.com' goes to the server, which resolves the alias and answers it.
  EXPECT_CALL(vhdsSubscription(),
              requestOnDemandUpdate(absl::flat_hash_set<std::string>{"foo_route_config/bar.com"}));
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_,
                                                     callback_holder_, std::nullopt));
  EXPECT_CALL(mock_callback_, Call(true));
  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          aliasedVhdsResources("vhost_bar", "bar.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "2"));
  ::testing::Mock::VerifyAndClearExpectations(&mock_callback_);

  // Queue a callback for the answered alias by disabling the cache for the request. This stands
  // in for the warming window, which a unit test can't hold open: a request that arrives while
  // the answering update is warming is queued the same way.
  scoped_runtime.mergeValues({{"envoy.reloadable_features.vhds_answered_alias_cache", "false"}});
  EXPECT_CALL(vhdsSubscription(),
              requestOnDemandUpdate(absl::flat_hash_set<std::string>{"foo_route_config/bar.com"}));
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_,
                                                     callback_holder_, std::nullopt));

  // With the cache enabled again, the next publish resolves the queued callback, although the
  // update carries only an unrelated virtual host.
  scoped_runtime.mergeValues({{"envoy.reloadable_features.vhds_answered_alias_cache", "true"}});
  EXPECT_CALL(mock_callback_, Call(true));
  const auto decoded_other_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          vhdsResources("vhost_baz", "baz.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_other_resources.refvec_, {}, "3"));
}

// Requests for the same alias in flight together share the first one's timeout, and a late answer
// is still applied.
TEST_F(RdsVhdsOnDemandTest, RequestsInFlightShareTheTimeout) {
  Envoy::Config::SubscriptionCallbacks* vhds_callbacks = setupWithVhds();
  ASSERT_NE(nullptr, vhds_callbacks);
  const auto initial_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          vhdsResources("vhost_initial", "initial.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(initial_resources.refvec_, {}, "1"));

  std::vector<Http::RouteConfigUpdateResult> results;
  auto make_callback = [&results]() {
    return std::make_shared<Http::RouteConfigUpdatedCallback>(
        [&results](Http::RouteConfigUpdateResult result) { results.push_back(result); });
  };
  auto first = make_callback();
  auto joiner = make_callback();

  auto* timer = new Event::MockTimer(&server_factory_context_.dispatcher_);
  EXPECT_CALL(*timer, enabled()).Times(testing::AnyNumber());
  EXPECT_CALL(*timer, enableTimer(std::chrono::milliseconds(100), _));
  EXPECT_CALL(vhdsSubscription(),
              requestOnDemandUpdate(absl::flat_hash_set<std::string>{"foo_route_config/bar.com"}))
      .Times(2);
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_, first,
                                                     std::chrono::milliseconds(100)));
  // The joiner waits for what remains of the first request's timeout, not for its own.
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_, joiner,
                                                     std::chrono::milliseconds(500)));
  EXPECT_TRUE(results.empty());

  timer->invokeCallback();
  ASSERT_EQ(2U, results.size());
  for (const auto& result : results) {
    EXPECT_TRUE(result.timed_out_);
    EXPECT_FALSE(result.exists_);
  }

  // A request after the timeout waits for a new one.
  results.clear();
  auto* next_timer = new Event::MockTimer(&server_factory_context_.dispatcher_);
  EXPECT_CALL(*next_timer, enabled()).Times(testing::AnyNumber());
  EXPECT_CALL(*next_timer, enableTimer(std::chrono::milliseconds(100), _));
  EXPECT_CALL(vhdsSubscription(),
              requestOnDemandUpdate(absl::flat_hash_set<std::string>{"foo_route_config/bar.com"}));
  auto next = make_callback();
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_, next,
                                                     std::chrono::milliseconds(100)));
  EXPECT_TRUE(results.empty());

  // The answer in time resolves it with the virtual host, and no timeout follows.
  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          aliasedVhdsResources("vhost_bar", "bar.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "2"));
  ASSERT_EQ(1U, results.size());
  EXPECT_TRUE(results[0].exists_);
  EXPECT_FALSE(results[0].timed_out_);
}

// Destroying the handle of a request withdraws it, so a later answer resumes nobody.
TEST_F(RdsVhdsOnDemandTest, DestroyingTheHandleWithdrawsTheRequest) {
  Envoy::Config::SubscriptionCallbacks* vhds_callbacks = setupWithVhds();
  ASSERT_NE(nullptr, vhds_callbacks);
  const auto initial_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          vhdsResources("vhost_initial", "initial.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(initial_resources.refvec_, {}, "1"));

  std::vector<Http::RouteConfigUpdateResult> results;
  auto callback = std::make_shared<Http::RouteConfigUpdatedCallback>(
      [&results](Http::RouteConfigUpdateResult result) { results.push_back(result); });
  EXPECT_CALL(vhdsSubscription(), requestOnDemandUpdate(_));
  auto handle =
      rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_, callback, std::nullopt);
  ASSERT_NE(nullptr, handle);
  handle.reset();

  // The request is gone, so the answer resumes nobody.
  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          aliasedVhdsResources("vhost_bar", "bar.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "2"));
  EXPECT_TRUE(results.empty());
}

// A request answered locally from the answered alias cache is never queued, so dropping its handle
// does not post to the main thread.
TEST_F(RdsVhdsOnDemandTest, HandleOfLocallyAnsweredRequestDoesNotPost) {
  Envoy::Config::SubscriptionCallbacks* vhds_callbacks = setupWithVhds();
  ASSERT_NE(nullptr, vhds_callbacks);
  const auto initial_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          vhdsResources("vhost_initial", "initial.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(initial_resources.refvec_, {}, "1"));

  // The server answers 'bar.com' to a first request.
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_,
                                                     callback_holder_, std::nullopt));
  EXPECT_CALL(mock_callback_, Call(true));
  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          aliasedVhdsResources("vhost_bar", "bar.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "2"));
  ::testing::Mock::VerifyAndClearExpectations(&mock_callback_);

  // The next request is answered locally.
  EXPECT_CALL(mock_callback_, Call(true));
  auto handle = rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_,
                                                callback_holder_, std::nullopt);
  ASSERT_NE(nullptr, handle);
  EXPECT_CALL(server_factory_context_.dispatcher_, post(_)).Times(0);
  handle.reset();
}

// A request with no timeout does not time out with the others.
TEST_F(RdsVhdsOnDemandTest, RequestWithoutTimeoutKeepsWaiting) {
  Envoy::Config::SubscriptionCallbacks* vhds_callbacks = setupWithVhds();
  ASSERT_NE(nullptr, vhds_callbacks);
  const auto initial_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          vhdsResources("vhost_initial", "initial.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(initial_resources.refvec_, {}, "1"));

  EXPECT_CALL(vhdsSubscription(), requestOnDemandUpdate(_)).Times(2);
  auto* timer = new Event::MockTimer(&server_factory_context_.dispatcher_);
  EXPECT_CALL(*timer, enabled()).Times(testing::AnyNumber());
  EXPECT_CALL(*timer, enableTimer(std::chrono::milliseconds(100), _));
  EXPECT_CALL(mock_callback_, Call(true));
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_,
                                                     callback_holder_, std::nullopt));
  std::vector<Http::RouteConfigUpdateResult> results;
  auto bounded = std::make_shared<Http::RouteConfigUpdatedCallback>(
      [&results](Http::RouteConfigUpdateResult result) { results.push_back(result); });
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_, bounded,
                                                     std::chrono::milliseconds(100)));
  timer->invokeCallback();
  ASSERT_EQ(1U, results.size());
  EXPECT_TRUE(results[0].timed_out_);

  // The one without a timeout is answered by the late answer.
  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          aliasedVhdsResources("vhost_bar", "bar.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "2"));
}

// With the runtime guard disabled, even an answered alias goes back to the server.
TEST_F(RdsVhdsOnDemandTest, AnsweredAliasCacheDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.vhds_answered_alias_cache", "false"}});

  Envoy::Config::SubscriptionCallbacks* vhds_callbacks = setupWithVhds();
  ASSERT_NE(nullptr, vhds_callbacks);

  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          aliasedVhdsResources("vhost_bar", "bar.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "1"));

  EXPECT_CALL(vhdsSubscription(),
              requestOnDemandUpdate(absl::flat_hash_set<std::string>{"foo_route_config/bar.com"}));
  EXPECT_CALL(mock_callback_, Call(_)).Times(0);
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_,
                                                     callback_holder_, std::nullopt));
}

// A virtual host that answered an alias and was later removed by the server stays answered: the
// published configuration now answers that the virtual host doesn't exist, so a repeated request
// is answered locally with 'false' instead of going back to the server.
TEST_F(RdsVhdsOnDemandTest, RemovedAnsweredVirtualHostIsAnsweredLocallyWithFalse) {
  Envoy::Config::SubscriptionCallbacks* vhds_callbacks = setupWithVhds();
  ASSERT_NE(nullptr, vhds_callbacks);

  // Land the initial fetch, which is what publishes the route configuration.
  const auto initial_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          vhdsResources("vhost_initial", "initial.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(initial_resources.refvec_, {}, "1"));

  // The first request for 'bar.com' goes to the server, which answers it with 'vhost_bar'.
  EXPECT_CALL(vhdsSubscription(),
              requestOnDemandUpdate(absl::flat_hash_set<std::string>{"foo_route_config/bar.com"}));
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_,
                                                     callback_holder_, std::nullopt));
  EXPECT_CALL(mock_callback_, Call(true));
  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          aliasedVhdsResources("vhost_bar", "bar.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "2"));
  ::testing::Mock::VerifyAndClearExpectations(&mock_callback_);

  // The server removes 'vhost_bar' on its own.
  Protobuf::RepeatedPtrField<std::string> removed_resources;
  *removed_resources.Add() = "vhost_bar";
  const Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> nothing_added;
  const auto decoded_nothing_added =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(nothing_added);
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_nothing_added.refvec_, removed_resources, "3"));

  // A repeated request for 'bar.com' is answered locally with 'false': the subscription to the
  // alias stays, so the server pushes an update on its own if the virtual host comes back.
  EXPECT_CALL(vhdsSubscription(), requestOnDemandUpdate(_)).Times(0);
  EXPECT_CALL(mock_callback_, Call(false));
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_,
                                                     callback_holder_, std::nullopt));
}

// With the runtime guard disabled, a publish whose update carries no resource ids returns before
// walking the queued callbacks, which is the legacy behavior: a callback whose alias isn't among
// the resource ids of a subsequent update stays queued.
TEST_F(RdsVhdsOnDemandTest, AnsweredAliasCacheDisabledPublishWithoutAliasesLeavesCallbacksQueued) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.vhds_answered_alias_cache", "false"}});

  Envoy::Config::SubscriptionCallbacks* vhds_callbacks = setupWithVhds();
  ASSERT_NE(nullptr, vhds_callbacks);

  // Land the initial fetch, which is what publishes the route configuration.
  const auto initial_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(
          vhdsResources("vhost_initial", "initial.com"));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(initial_resources.refvec_, {}, "1"));

  // A request for 'bar.com' goes to the server and is queued.
  EXPECT_CALL(vhdsSubscription(),
              requestOnDemandUpdate(absl::flat_hash_set<std::string>{"foo_route_config/bar.com"}));
  handles_.push_back(rds_->requestVirtualHostsUpdate("bar.com", local_thread_dispatcher_,
                                                     callback_holder_, std::nullopt));

  // A removal-only update publishes with no resource ids, so the queued callback stays queued.
  EXPECT_CALL(mock_callback_, Call(_)).Times(0);
  Protobuf::RepeatedPtrField<std::string> removed_resources;
  *removed_resources.Add() = "vhost_initial";
  const Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> nothing_added;
  const auto decoded_nothing_added =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(nothing_added);
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_nothing_added.refvec_, removed_resources, "2"));
}

} // namespace
} // namespace Router
} // namespace Envoy

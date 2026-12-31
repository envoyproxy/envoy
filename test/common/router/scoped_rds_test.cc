#include <chrono>
#include <string>

#include "envoy/admin/v3/config_dump_shared.pb.h"
#include "envoy/admin/v3/config_dump_shared.pb.validate.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/config/route/v3/route.pb.h"
#include "envoy/config/route/v3/scoped_route.pb.h"
#include "envoy/config/route/v3/scoped_route.pb.validate.h"
#include "envoy/config/subscription.h"
#include "envoy/config/worker_config_update_notifier.h"
#include "envoy/event/dispatcher.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/init/manager.h"
#include "envoy/service/discovery/v3/discovery.pb.h"
#include "envoy/stats/scope.h"

#include "source/common/config/api_version.h"
#include "source/common/config/config_provider_impl.h"
#include "source/common/config/null_grpc_mux_impl.h"
#include "source/common/init/target_impl.h"
#include "source/common/protobuf/message_validator_impl.h"
#include "source/common/router/route_provider_manager.h"
#include "source/common/router/scoped_rds.h"
#include "source/common/router/static_route_provider_impl.h"

#include "test/extensions/filters/http/common/empty_http_filter_config.h"
#include "test/mocks/config/mocks.h"
#include "test/mocks/matcher/mocks.h"
#include "test/mocks/protobuf/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/registry.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/string_view.h"
#include "absl/strings/substitute.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::AnyNumber;
using testing::Eq;
using testing::InSequence;
using testing::IsNull;
using testing::Key;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Router {
namespace {

using ::Envoy::Matchers::MockStringMatcher;
using ::Envoy::Matchers::UniversalStringMatcher;

using ::Envoy::Http::TestRequestHeaderMapImpl;

envoy::config::route::v3::ScopedRouteConfiguration
parseScopedRouteConfigurationFromYaml(const std::string& yaml) {
  envoy::config::route::v3::ScopedRouteConfiguration scoped_route_config;
  TestUtility::loadFromYaml(yaml, scoped_route_config);
  return scoped_route_config;
}

envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager
parseHttpConnectionManagerFromYaml(const std::string& config_yaml) {
  envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager
      http_connection_manager;
  TestUtility::loadFromYaml(config_yaml, http_connection_manager);
  return http_connection_manager;
}

class ScopedRoutesTestBase : public testing::Test {
protected:
  ScopedRoutesTestBase() {
    ON_CALL(server_factory_context_, messageValidationContext())
        .WillByDefault(ReturnRef(validation_context_));
    EXPECT_CALL(validation_context_, dynamicValidationVisitor())
        .WillRepeatedly(ReturnRef(ProtobufMessage::getStrictValidationVisitor()));

    EXPECT_CALL(server_factory_context_.admin_.config_tracker_, add_("routes", _));
    route_config_provider_manager_ =
        std::make_unique<RouteConfigProviderManagerImpl>(server_factory_context_.admin_);

    EXPECT_CALL(server_factory_context_.admin_.config_tracker_, add_("route_scopes", _));
    config_provider_manager_ = std::make_unique<ScopedRoutesConfigProviderManager>(
        server_factory_context_.admin_, *route_config_provider_manager_);
  }

  ~ScopedRoutesTestBase() override { server_factory_context_.thread_local_.shutdownThread(); }

  // The delta style API helper.
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource>
  anyToResource(Protobuf::RepeatedPtrField<Protobuf::Any>& resources, const std::string& version) {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources;
    for (const auto& resource_any : resources) {
      auto config =
          TestUtility::anyConvert<envoy::config::route::v3::ScopedRouteConfiguration>(resource_any);
      auto* to_add = added_resources.Add();
      to_add->set_name(config.name());
      to_add->set_version(version);
      std::ignore = to_add->mutable_resource()->PackFrom(config);
    }
    return added_resources;
  }

  Event::SimulatedTimeSystem& timeSystem() { return time_system_; }

  NiceMock<Init::MockManager> context_init_manager_;
  NiceMock<ProtobufMessage::MockValidationContext> validation_context_;
  // server_factory_context_ is used by rds
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;
  RouteConfigProviderManagerPtr route_config_provider_manager_;
  ScopedRoutesConfigProviderManagerPtr config_provider_manager_;

  Event::SimulatedTimeSystem time_system_;

  NiceMock<Event::MockDispatcher> event_dispatcher_;
};

using InlineScopedRoutesTest = ScopedRoutesTestBase;

constexpr char hcm_config_base[] = R"EOF(
codec_type: auto
stat_prefix: foo
http_filters:
  - name: http_dynamo_filter
    typed_config:
)EOF";

TEST_F(InlineScopedRoutesTest, RouteConfigurationNameNotSupported) {
  const std::string hcm_config = absl::StrCat(hcm_config_base, R"EOF(
scoped_routes:
  name: foo-scoped-routes
  scope_key_builder:
    fragments:
      - header_value_extractor:
          name: addr
          element_separator: ","
          index: 0
  scoped_route_configurations_list:
    scoped_route_configurations:
      - name: foo-scope
        route_configuration_name: foo-route
        key:
          fragments: { string_key: foo-key }
      - name: foo2-scope
        route_configuration:
          name: foo2
          virtual_hosts:
            - name: bar
              domains: ["*"]
              routes:
                - match: { prefix: "/" }
                  route: { cluster: baz }
        key:
          fragments: { string_key: foo-key-2 }
)EOF");

  EXPECT_THROW_WITH_REGEX(
      ScopedRoutesConfigProviderUtil::create(parseHttpConnectionManagerFromYaml(hcm_config),
                                             server_factory_context_, context_init_manager_, "foo.",
                                             *config_provider_manager_),
      EnvoyException, "Fetching routes via RDS \\(route_configuration_name\\) is not supported");
}

TEST_F(InlineScopedRoutesTest, RouteConfigurationRequired) {
  const std::string hcm_config = absl::StrCat(hcm_config_base, R"EOF(
scoped_routes:
  name: foo-scoped-routes
  scope_key_builder:
    fragments:
      - header_value_extractor:
          name: addr
          element_separator: ","
          index: 0
  scoped_route_configurations_list:
    scoped_route_configurations:
      - name: foo-scope
        key:
          fragments: { string_key: foo-key }
)EOF");

  EXPECT_THROW_WITH_MESSAGE(
      Envoy::Config::ConfigProviderPtr provider = ScopedRoutesConfigProviderUtil::create(
          parseHttpConnectionManagerFromYaml(hcm_config), server_factory_context_,
          context_init_manager_, "foo.", *config_provider_manager_),
      EnvoyException, "You must specify a route_configuration with inline scoped routes.");
}

TEST_F(InlineScopedRoutesTest, InlineRouteConfigurations) {
  server_factory_context_.cluster_manager_.initializeClusters({"baz"}, {});
  const std::string hcm_config = absl::StrCat(hcm_config_base, R"EOF(
scoped_routes:
  name: $0
  scope_key_builder:
    fragments:
      - header_value_extractor:
          name: addr
          element_separator: ","
          index: 0
  scoped_route_configurations_list:
    scoped_route_configurations:
      - name: foo-scope
        route_configuration:
          name: foo
          virtual_hosts:
            - name: bar
              domains: ["*"]
              routes:
                - match: { prefix: "/" }
                  route: { cluster: baz }
        key:
          fragments: { string_key: foo-key }
      - name: foo2-scope
        route_configuration:
          name: foo2
          virtual_hosts:
            - name: bar
              domains: ["*"]
              routes:
                - match: { prefix: "/" }
                  route: { cluster: baz }
        key:
          fragments: { string_key: foo-key-2 }
)EOF");
  const auto config =
      parseHttpConnectionManagerFromYaml(absl::Substitute(hcm_config, "foo-scoped-routes"));
  Envoy::Config::ConfigProviderPtr provider = ScopedRoutesConfigProviderUtil::create(
      config, server_factory_context_, context_init_manager_, "foo.", *config_provider_manager_);
  Envoy::Router::ScopeKeyBuilderPtr scope_key_builder =
      ScopedRoutesConfigProviderUtil::createScopeKeyBuilder(config);
  ASSERT_THAT(provider->config<ScopedConfigImpl>(), Not(IsNull()));
  EXPECT_EQ(provider->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder->computeScopeKey(
                    TestRequestHeaderMapImpl{{"addr", "foo-key"}}))
                ->name(),
            "foo");
  EXPECT_EQ(provider->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder->computeScopeKey(
                    TestRequestHeaderMapImpl{{"addr", "foo-key-2"}}))
                ->name(),
            "foo2");
  EXPECT_EQ(provider->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder->computeScopeKey(
                    TestRequestHeaderMapImpl{{"addr", "foo-key,foo-key-2"}}))
                ->name(),
            "foo");
}

TEST_F(InlineScopedRoutesTest, ConfigLoadAndDump) {
  server_factory_context_.cluster_manager_.initializeClusters({"baz"}, {});
  timeSystem().setSystemTime(std::chrono::milliseconds(1234567891234));
  const std::string hcm_config = absl::StrCat(hcm_config_base, R"EOF(
scoped_routes:
  name: $0
  scope_key_builder:
    fragments:
      - header_value_extractor:
          name: Addr
          index: 0
  scoped_route_configurations_list:
    scoped_route_configurations:
      - name: foo
        route_configuration:
          name: foo
          virtual_hosts:
            - name: bar
              domains: ["*"]
              routes:
                - match: { prefix: "/" }
                  route: { cluster: baz }
        key:
          fragments: { string_key: "172.10.10.10" }
      - name: foo2
        route_configuration:
          name: foo2
          virtual_hosts:
            - name: bar2
              domains: ["*"]
              routes:
                - match: { prefix: "/" }
                  route: { cluster: baz }
        key:
          fragments: { string_key: "172.10.10.20" }
)EOF");
  Envoy::Config::ConfigProviderPtr inline_config_provider = ScopedRoutesConfigProviderUtil::create(
      parseHttpConnectionManagerFromYaml(absl::Substitute(hcm_config, "foo-scoped-routes")),
      server_factory_context_, context_init_manager_, "foo.", *config_provider_manager_);
  UniversalStringMatcher universal_matcher;
  ProtobufTypes::MessagePtr message =
      server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["route_scopes"](
          universal_matcher);
  const auto& scoped_routes_config_dump =
      TestUtility::downcastAndValidate<const envoy::admin::v3::ScopedRoutesConfigDump&>(*message);

  envoy::admin::v3::ScopedRoutesConfigDump expected_config_dump;
  TestUtility::loadFromYaml(R"EOF(
inline_scoped_route_configs:
  - name: foo-scoped-routes
    scoped_route_configs:
     - name: foo
       "@type": type.googleapis.com/envoy.config.route.v3.ScopedRouteConfiguration
       route_configuration:
         name: foo
         virtual_hosts:
           - name: bar
             domains: ["*"]
             routes:
               - match: { prefix: "/" }
                 route: { cluster: baz }
       key:
         fragments: { string_key: "172.10.10.10" }
     - name: foo2
       "@type": type.googleapis.com/envoy.config.route.v3.ScopedRouteConfiguration
       route_configuration:
         name: foo2
         virtual_hosts:
           - name: bar2
             domains: ["*"]
             routes:
               - match: { prefix: "/" }
                 route: { cluster: baz }
       key:
         fragments: { string_key: "172.10.10.20" }
    last_updated:
      seconds: 1234567891
      nanos: 234000000
dynamic_scoped_route_configs:
)EOF",
                            expected_config_dump);
  EXPECT_THAT(expected_config_dump, ProtoEq(scoped_routes_config_dump));

  testing::StrictMock<MockStringMatcher> mock_matcher;
  EXPECT_CALL(mock_matcher, match("foo")).WillOnce(Return(false));
  EXPECT_CALL(mock_matcher, match("foo2")).WillOnce(Return(true));
  message =
      server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["route_scopes"](
          mock_matcher);
  const auto& filtered_config_dump =
      TestUtility::downcastAndValidate<const envoy::admin::v3::ScopedRoutesConfigDump&>(*message);
  TestUtility::loadFromYaml(R"EOF(
inline_scoped_route_configs:
  - name: foo-scoped-routes
    scoped_route_configs:
     - name: foo2
       "@type": type.googleapis.com/envoy.config.route.v3.ScopedRouteConfiguration
       route_configuration:
         name: foo2
         virtual_hosts:
           - name: bar2
             domains: ["*"]
             routes:
               - match: { prefix: "/" }
                 route: { cluster: baz }
       key:
         fragments: { string_key: "172.10.10.20" }
    last_updated:
      seconds: 1234567891
      nanos: 234000000
dynamic_scoped_route_configs:
)EOF",
                            expected_config_dump);
  EXPECT_THAT(expected_config_dump, ProtoEq(filtered_config_dump));
}

class ScopedRdsTest : public ScopedRoutesTestBase {
protected:
  void setup() {
    ON_CALL(server_factory_context_.cluster_manager_, adsMux())
        .WillByDefault(Return(std::make_shared<::Envoy::Config::NullGrpcMuxImpl>()));

    InSequence s;
    // Since server_factory_context_.cluster_manager_.subscription_factory_.callbacks_ is taken by
    // the SRDS subscription. We need to return a different MockSubscription here for each RDS
    // subscription. To build the map from RDS route_config_name to the RDS subscription, we need to
    // get the route_config_name by mocking start() on the Config::Subscription.

    // srds subscription
    EXPECT_CALL(server_factory_context_.cluster_manager_.subscription_factory_,
                subscriptionFromConfigSource(_, _, _, _, _, _))
        .Times(AnyNumber());
    // rds subscription
    EXPECT_CALL(
        server_factory_context_.cluster_manager_.subscription_factory_,
        subscriptionFromConfigSource(
            _,
            Eq(Grpc::Common::typeUrl(
                envoy::config::route::v3::RouteConfiguration().GetDescriptor()->full_name())),
            _, _, _, _))
        .Times(AnyNumber())
        .WillRepeatedly([this](const envoy::config::core::v3::ConfigSource&, absl::string_view,
                               Stats::Scope&, Envoy::Config::SubscriptionCallbacks& callbacks,
                               Envoy::Config::OpaqueResourceDecoderSharedPtr,
                               const Envoy::Config::SubscriptionOptions&) {
          auto ret = std::make_unique<NiceMock<Envoy::Config::MockSubscription>>();
          rds_subscription_by_config_subscription_[ret.get()] = &callbacks;
          EXPECT_CALL(*ret, start(_))
              .WillOnce([this, config_sub_addr = ret.get()](
                            const absl::flat_hash_set<std::string>& resource_names) {
                EXPECT_EQ(resource_names.size(), 1);
                auto iter = rds_subscription_by_config_subscription_.find(config_sub_addr);
                EXPECT_NE(iter, rds_subscription_by_config_subscription_.end());
                rds_subscription_by_name_[*resource_names.begin()] = iter->second;
              });
          return ret;
        });

    ON_CALL(context_init_manager_, add(_)).WillByDefault([this](const Init::Target& target) {
      target_handles_.push_back(target.createHandle("test"));
    });
    ON_CALL(context_init_manager_, initialize(_))
        .WillByDefault([this](const Init::Watcher& watcher) {
          for (auto& handle_ : target_handles_) {
            handle_->initialize(watcher);
          }
        });

    const std::string config_yaml = R"EOF(
name: foo_scoped_routes
scope_key_builder:
  fragments:
    - header_value_extractor:
        name: Addr
        element:
          key: x-foo-key
          separator: ;
)EOF";
    envoy::extensions::filters::network::http_connection_manager::v3::ScopedRoutes
        scoped_routes_config;
    TestUtility::loadFromYaml(config_yaml, scoped_routes_config);
    auto scope_key_builder_config = scoped_routes_config.scope_key_builder();
    scope_key_builder_ = std::make_unique<ScopeKeyBuilderImpl>(std::move(scope_key_builder_config));
    provider_ = config_provider_manager_->createXdsConfigProvider(
        scoped_routes_config.scoped_rds(), server_factory_context_, context_init_manager_, "foo.",
        ScopedRoutesConfigProviderManagerOptArg(scoped_routes_config.name(),
                                                scoped_routes_config.rds_config_source(),
                                                context_init_manager_));
    srds_subscription_ = server_factory_context_.cluster_manager_.subscription_factory_.callbacks_;
  }

  void srdsUpdateWithYaml(std::vector<std::string> const& config_yamls,
                          std::string const& version) {
    std::vector<envoy::config::route::v3::ScopedRouteConfiguration> resources;
    resources.reserve(config_yamls.size());
    for (std::string const& config_yaml : config_yamls) {
      resources.push_back(parseScopedRouteConfigurationFromYaml(config_yaml));
    }
    const auto decoded_resources = TestUtility::decodeResources(resources);
    EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, version));
  }

  // Helper function which pushes an update to given RDS subscription, the start(_) of the
  // subscription must have been called.
  void pushRdsConfig(const std::vector<std::string>& route_config_names, const std::string& version,
                     const fmt::format_string<const std::string&>& override_config_tmpl = "") {
    constexpr absl::string_view default_route_config_tmpl = R"EOF(
      name: {}
      virtual_hosts:
      - name: test
        domains: ["*"]
        routes:
        - match: {{ prefix: "/" }}
          route: {{ cluster: bluh }}
)EOF";

    fmt::format_string<const std::string&> route_config_tmpl =
        fmt::basic_string_view<char>(override_config_tmpl).size() != 0 ? override_config_tmpl
                                                                       : default_route_config_tmpl;
    for (const std::string& name : route_config_names) {
      const auto route_config =
          TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
              fmt::format(route_config_tmpl, name));
      const auto decoded_resources = TestUtility::decodeResources({route_config});
      if (!rds_subscription_by_name_.contains(name)) {
        continue;
      }
      EXPECT_OK(
          rds_subscription_by_name_[name]->onConfigUpdate(decoded_resources.refvec_, version));
    }
  }

  ScopedRdsConfigProvider* getScopedRdsProvider() const {
    return dynamic_cast<ScopedRdsConfigProvider*>(provider_.get());
  }
  // Helper function which returns the ScopedRouteMap of the subscription.
  const ScopedRouteMap& getScopedRouteMap() const {
    return getScopedRdsProvider()->subscription().scopedRouteMap();
  }

  Envoy::Config::SubscriptionCallbacks* srds_subscription_{};
  Envoy::Router::ScopeKeyBuilderPtr scope_key_builder_;
  Envoy::Config::ConfigProviderPtr provider_;
  std::list<Init::TargetHandlePtr> target_handles_;
  Init::ExpectableWatcherImpl init_watcher_;

  // RDS mocks.
  absl::flat_hash_map<Envoy::Config::Subscription*, Envoy::Config::SubscriptionCallbacks*>
      rds_subscription_by_config_subscription_;
  absl::flat_hash_map<std::string, Envoy::Config::SubscriptionCallbacks*> rds_subscription_by_name_;

  Envoy::Stats::Gauge& all_scopes_{server_factory_context_.store_.gauge(
      "foo.scoped_rds.foo_scoped_routes.all_scopes", Stats::Gauge::ImportMode::Accumulate)};
  Envoy::Stats::Gauge& active_scopes_{server_factory_context_.store_.gauge(
      "foo.scoped_rds.foo_scoped_routes.active_scopes", Stats::Gauge::ImportMode::Accumulate)};
  Envoy::Stats::Gauge& on_demand_scopes_{server_factory_context_.store_.gauge(
      "foo.scoped_rds.foo_scoped_routes.on_demand_scopes", Stats::Gauge::ImportMode::Accumulate)};
};

TEST_F(ScopedRdsTest, EmptyRouteConfigurationNameFailsConfigUpdate) {
  setup();
  init_watcher_.expectReady().Times(0);
  const std::string config_yaml = R"EOF(
name: foo_scope
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const envoy::config::route::v3::ScopedRouteConfiguration resource =
      parseScopedRouteConfigurationFromYaml(config_yaml);
  const Envoy::Config::DecodedResourcesWrapper decoded_resources =
      TestUtility::decodeResources({resource});
  context_init_manager_.initialize(init_watcher_);

  EXPECT_EQ(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, "1").message(),
            "route_configuration_name is empty.");
}

TEST_F(ScopedRdsTest, WorkerNotificationWaitsForEveryScopedSlot) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  srdsUpdateWithYaml({R"EOF(
name: first
route_configuration_name: foo_routes
key: { fragments: [{ string_key: first }] }
)EOF",
                      R"EOF(
name: second
route_configuration_name: foo_routes
key: { fragments: [{ string_key: second }] }
)EOF"},
                     "1");
  pushRdsConfig({"foo_routes"}, "1");

  std::vector<std::function<void()>> worker_posts;
  // The first post updates the provider on the main thread for afterProviderUpdate(). The
  // remaining posts stand in for the scoped slots on workers, in dispatcher FIFO order.
  EXPECT_CALL(server_factory_context_.thread_local_, runOnAllThreads(_))
      .WillOnce([](std::function<void()> cb) { cb(); })
      .WillRepeatedly([&](std::function<void()> cb) { worker_posts.push_back(std::move(cb)); });
  EXPECT_CALL(server_factory_context_.thread_local_, runOnAllThreads(_, _))
      .WillOnce([&](std::function<void()> cb, std::function<void()> complete) {
        worker_posts.push_back([cb = std::move(cb), complete = std::move(complete)] {
          cb();
          complete();
        });
      });
  int notifications = 0;
  auto handle =
      server_factory_context_.workerConfigUpdateNotifier()
          .addCallback<envoy::config::route::v3::RouteConfiguration>(
              "foo_routes", [&](const auto&, const auto& update) {
                ++notifications;
                if (update.version_ == "2") {
                  for (const std::string key : {"first", "second"}) {
                    const auto scope_key = scope_key_builder_->computeScopeKey(
                        TestRequestHeaderMapImpl{{"Addr", absl::StrCat("x-foo-key;", key)}});
                    const auto config =
                        getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                            scope_key);
                    ASSERT_NE(nullptr, config);
                    EXPECT_EQ("foo_routes", config->name());
                    NiceMock<Envoy::StreamInfo::MockStreamInfo> info;
                    const RouteConstSharedPtr route =
                        config->route(TestRequestHeaderMapImpl{{":authority", "example.com"},
                                                               {":path", "/"},
                                                               {"x-forwarded-proto", "http"}},
                                      info, 0);
                    ASSERT_NE(nullptr, route);
                    EXPECT_EQ("updated", route->routeEntry()->clusterName());
                  }
                }
              });
  EXPECT_EQ(0, notifications);
  handle->reportInstalled();
  EXPECT_EQ(1, notifications);
  pushRdsConfig({"foo_routes"}, "2", R"EOF(
name: {}
virtual_hosts:
- name: test
  domains: ["*"]
  routes:
  - match: {{ prefix: "/" }}
    route: {{ cluster: updated }}
)EOF");
  ASSERT_EQ(3, worker_posts.size());
  EXPECT_EQ(1, notifications);
  worker_posts[0]();
  EXPECT_EQ(1, notifications);
  worker_posts[1]();
  EXPECT_EQ(1, notifications);
  worker_posts[2]();
  EXPECT_EQ(2, notifications);
}

// Test an exception will be throw when unknown factory in the per-virtualhost typed config.
TEST_F(ScopedRdsTest, UnknownFactoryForPerVirtualHostTypedConfig) {
  setup();
  init_watcher_.expectReady().Times(0); // The onConfigUpdate will simply throw an exception.
  const std::string config_yaml = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";

  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml);
  const auto decoded_resources = TestUtility::decodeResources({resource});

  context_init_manager_.initialize(init_watcher_);
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, "1"));

  constexpr absl::string_view route_config_tmpl = R"EOF(
      name: {}
      virtual_hosts:
      - name: test
        domains: ["*"]
        routes:
        - match: {{ prefix: "/" }}
          route: {{ cluster: bluh }}
        typed_per_filter_config:
          filter.unknown:
            "@type": type.googleapis.com/google.protobuf.Struct
)EOF";

  EXPECT_THROW_WITH_MESSAGE(pushRdsConfig({"foo_routes"}, "111", route_config_tmpl), EnvoyException,
                            "Didn't find a registered implementation for 'filter.unknown' with "
                            "type URL: 'google.protobuf.Struct'");
}

// Test that scopes with same config as existing scopes will be skipped in a config push.
TEST_F(ScopedRdsTest, UnchangedScopesAreSkipped) {
  setup();
  init_watcher_.expectReady();
  const std::string config_yaml = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml);
  const std::string config_yaml2 = R"EOF(
name: foo_scope2
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF";
  const auto resource_2 = parseScopedRouteConfigurationFromYaml(config_yaml2);

  // Delta API.
  const auto decoded_resources = TestUtility::decodeResources({resource, resource_2});
  context_init_manager_.initialize(init_watcher_);
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, {}, "v1"));
  EXPECT_EQ(1UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_EQ(2UL, all_scopes_.value());
  pushRdsConfig({"foo_routes"}, "111");
  Envoy::Router::ScopedRdsConfigSubscription* srds_delta_subscription =
      static_cast<Envoy::Router::ScopedRdsConfigSubscription*>(srds_subscription_);
  ASSERT_NE(srds_delta_subscription, nullptr);
  ASSERT_EQ("v1", srds_delta_subscription->configInfo()->last_config_version_);
  // Push again the same set of config with different version number, the config will be skipped.
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, {}, "123"));
  ASSERT_EQ("v1", srds_delta_subscription->configInfo()->last_config_version_);
  EXPECT_EQ(2UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
}

// A VHDS update to a route configuration that a scope points at propagates to the scope. The
// rebuilt route configuration reaches the scope through the RDS subscription's update callbacks,
// which is the path a VHDS update used to skip entirely.
TEST_F(ScopedRdsTest, VhdsUpdateOfScopedRouteConfiguration) {
  setup();

  const std::string config_yaml = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml);
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  const auto decoded_resources = TestUtility::decodeResources({resource});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, "1"));

  // Capture the VHDS subscription that the RDS update below creates. The RDS expectation in
  // setup() only matches RouteConfiguration resources, and the generic one already handed out its
  // single mock subscription to SRDS.
  Envoy::Config::SubscriptionCallbacks* vhds_callbacks = nullptr;
  EXPECT_CALL(server_factory_context_.cluster_manager_.subscription_factory_,
              subscriptionFromConfigSource(
                  _,
                  Eq(Grpc::Common::typeUrl(
                      envoy::config::route::v3::VirtualHost().GetDescriptor()->full_name())),
                  _, _, _, _))
      .WillOnce([&vhds_callbacks](const envoy::config::core::v3::ConfigSource&, absl::string_view,
                                  Stats::Scope&, Envoy::Config::SubscriptionCallbacks& callbacks,
                                  Envoy::Config::OpaqueResourceDecoderSharedPtr,
                                  const Envoy::Config::SubscriptionOptions&) {
        vhds_callbacks = &callbacks;
        return std::make_unique<NiceMock<Envoy::Config::MockSubscription>>();
      });

  // RDS gives foo_routes a VHDS config source and a single virtual host.
  constexpr absl::string_view vhds_route_config_tmpl = R"EOF(
      name: {}
      virtual_hosts:
      - name: from_rds
        domains: ["rds.com"]
        routes:
        - match: {{ prefix: "/" }}
          route: {{ cluster: bluh }}
      vhds:
        config_source:
          resource_api_version: V3
          api_config_source:
            api_type: DELTA_GRPC
            transport_api_version: V3
            grpc_services:
              envoy_grpc:
                cluster_name: xds_cluster
)EOF";
  pushRdsConfig({"foo_routes"}, "111", vhds_route_config_tmpl);
  ASSERT_NE(nullptr, vhds_callbacks);

  const auto scope_key = scope_key_builder_->computeScopeKey(
      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}});
  auto scoped_config = getScopedRdsProvider()->config<ScopedConfigImpl>();
  ASSERT_THAT(scoped_config, Not(IsNull()));
  // The route configuration configures VHDS, so it isn't published to the scope until the initial
  // VHDS fetch has landed.
  const auto config_after_rds = scoped_config->getRouteConfig(scope_key);
  ASSERT_THAT(config_after_rds, Not(IsNull()));
  EXPECT_EQ("", config_after_rds->name());

  // VHDS adds a virtual host to foo_routes.
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources;
  auto* added = added_resources.Add();
  added->set_name("from_vhds");
  added->set_version("222");
  std::ignore = added->mutable_resource()->PackFrom(
      TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(R"EOF(
name: from_vhds
domains: ["vhds.com"]
routes:
- match: { prefix: "/" }
  route: { cluster: bluh }
)EOF"));
  const auto decoded_vhds_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_vhds_resources.refvec_, {}, "222"));

  // The scope now serves the route configuration that the initial VHDS fetch completed.
  const auto config_after_vhds =
      getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(scope_key);
  ASSERT_THAT(config_after_vhds, Not(IsNull()));
  EXPECT_EQ("foo_routes", config_after_vhds->name());
  EXPECT_NE(config_after_rds.get(), config_after_vhds.get());

  NiceMock<Envoy::StreamInfo::MockStreamInfo> stream_info;
  TestRequestHeaderMapImpl headers{
      {":authority", "vhds.com"}, {":path", "/"}, {"x-forwarded-proto", "http"}};
  const RouteConstSharedPtr route = config_after_vhds->route(headers, stream_info, 0);
  ASSERT_NE(nullptr, route);
  EXPECT_EQ("bluh", route->routeEntry()->clusterName());
}

// Tests that multiple uniquely named non-conflict resources are allowed in config updates.
TEST_F(ScopedRdsTest, MultipleResourcesSotw) {
  setup();

  const std::string config_yaml = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml);
  const std::string config_yaml2 = R"EOF(
name: foo_scope2
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF";
  const auto resource_2 = parseScopedRouteConfigurationFromYaml(config_yaml2);
  init_watcher_.expectReady(); // Only the SRDS parent_init_target_.
  context_init_manager_.initialize(init_watcher_);
  const auto decoded_resources = TestUtility::decodeResources({resource, resource_2});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, "1"));
  EXPECT_EQ(1UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_EQ(2UL, active_scopes_.value());

  // Verify the config is a ScopedConfigImpl instance, both scopes point to "" as RDS hasn't kicked
  // in yet(NullConfigImpl returned).
  ASSERT_THAT(getScopedRdsProvider(), Not(IsNull()));
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "");
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "");
  // RDS updates foo_routes.
  pushRdsConfig({"foo_routes"}, "111");
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "foo_routes");

  // Delete foo_scope2.
  const auto decoded_resources_2 = TestUtility::decodeResources({resource});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources_2.refvec_, "3"));
  EXPECT_EQ(1UL, all_scopes_.value());
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("foo_scope")));
  EXPECT_EQ(2UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_TRUE(server_factory_context_.store_.findGaugeByString(
      "foo.scoped_rds.foo_scoped_routes.config_reload_time_ms"));

  // now scope key "x-bar-key" points to nowhere.
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}})),
              IsNull());
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");
}

// Tests that multiple uniquely named non-conflict resources are allowed in config updates.
TEST_F(ScopedRdsTest, MultipleResourcesDelta) {
  setup();
  init_watcher_.expectReady();
  const std::string config_yaml = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml);
  const std::string config_yaml2 = R"EOF(
name: foo_scope2
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF";
  const auto resource_2 = parseScopedRouteConfigurationFromYaml(config_yaml2);

  // Delta API.
  const auto decoded_resources = TestUtility::decodeResources({resource, resource_2});
  context_init_manager_.initialize(init_watcher_);
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, {}, "1"));
  EXPECT_EQ(1UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_EQ(2UL, all_scopes_.value());

  // Verify the config is a ScopedConfigImpl instance, both scopes point to "" as RDS hasn't kicked
  // in yet(NullConfigImpl returned).
  ASSERT_THAT(getScopedRdsProvider(), Not(IsNull()));
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "");
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "");
  // RDS updates foo_routes.
  pushRdsConfig({"foo_routes"}, "111");
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "foo_routes");

  // Delete foo_scope2.
  Protobuf::RepeatedPtrField<std::string> deletes;
  *deletes.Add() = "foo_scope2";
  const auto decoded_resources_2 = TestUtility::decodeResources({resource});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources_2.refvec_, deletes, "2"));
  EXPECT_EQ(1UL, all_scopes_.value());
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("foo_scope")));
  EXPECT_EQ(2UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  // now scope key "x-bar-key" points to nowhere.
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}})),
              IsNull());
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");
}

TEST_F(ScopedRdsTest, ScopedRdsSupportsInlineRds) {
  server_factory_context_.cluster_manager_.initializeClusters({"baz"}, {});
  setup();

  const std::string config_yaml = R"EOF(
name: foo_scope
route_configuration:
  name: route_config
  virtual_hosts:
    - name: virtual_host
      domains: ["*"]
      routes:
        - match: { prefix: "/" }
          route: { cluster: baz }
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml);

  init_watcher_.expectReady(); // Only the SRDS parent_init_target_.
  context_init_manager_.initialize(init_watcher_);
  const auto decoded_resources = TestUtility::decodeResources({resource});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, "1"));
  EXPECT_EQ(1UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_EQ(1UL, all_scopes_.value());
  // Inline RDS doesn't count as an active scope.
  EXPECT_EQ(0UL, active_scopes_.value());

  // Verify the config is a ScopedConfigImpl instance, scope points to route_config already as there
  // is no need to wait for RDS.
  ASSERT_THAT(getScopedRdsProvider(), Not(IsNull()));
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "route_config");
}

class ScopedRdsPartialAcceptanceTest : public ScopedRdsTest,
                                       public testing::WithParamInterface<bool> {
protected:
  bool partialAcceptanceEnabled() const { return GetParam(); }
};

INSTANTIATE_TEST_SUITE_P(PartialAcceptance, ScopedRdsPartialAcceptanceTest, testing::Bool());

// Tests a two-push scenario where an inline-RDS push partially fails validation:
//
// 1. A delta push carries three inline-RDS scopes, in this order: `valid_scope`, `bad_scope`
//    (whose route points at a cluster unknown to the ClusterManager), and `other_scope`. Building
//    `bad_scope`'s static route config throws.
//    - When `envoy.reloadable_features.srds_partial_acceptance` is false, the exception aborts
//      `addOrUpdateScopes()` mid-loop: `valid_scope` has already been written into the main-thread
//      `scoped_route_map_` while `applyConfigUpdate()` is never reached (so worker threads never
//      see it), and `other_scope` is never reached at all.
//    - When `envoy.reloadable_features.srds_partial_acceptance` is true, the exception is caught
//      and returned as an InvalidArgumentError (NACK), while both `valid_scope` and `other_scope`
//      are written into `scoped_route_map_` AND propagated to worker threads.
// 2. `bad_scope` is removed and the management server re-sends `{valid_scope, other_scope}` (ACK).
//    - When the flag is false, `valid_scope` is skipped by the `configHash()` short-circuit in
//      `addOrUpdateScopes()` because it is already in `scoped_route_map_`, so it remains visible
//      in `/config_dump` but permanently absent from worker threads.
//    - When the flag is true, both `valid_scope` and `other_scope` resolve on worker threads.
TEST_P(ScopedRdsPartialAcceptanceTest, PartiallyFailedInlineRdsPush) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.srds_partial_acceptance",
                               partialAcceptanceEnabled() ? "true" : "false"}});

  // "unknown_cluster" is intentionally NOT registered with the ClusterManager.
  server_factory_context_.cluster_manager_.initializeClusters({"baz"}, {});
  setup();

  constexpr absl::string_view scope_tmpl = R"EOF(
name: $0
route_configuration:
  name: $0_routes
  virtual_hosts:
    - name: virtual_host
      domains: ["*"]
      routes:
        - match: { prefix: "/" }
          route: { cluster: $1 }
key:
  fragments:
    - string_key: $2
)EOF";
  const auto valid_resource = parseScopedRouteConfigurationFromYaml(
      absl::Substitute(scope_tmpl, "valid_scope", "baz", "valid-key"));
  const auto bad_resource = parseScopedRouteConfigurationFromYaml(
      absl::Substitute(scope_tmpl, "bad_scope", "unknown_cluster", "bad-key"));
  const auto other_resource = parseScopedRouteConfigurationFromYaml(
      absl::Substitute(scope_tmpl, "other_scope", "baz", "other-key"));

  // Route config as seen by the worker thread (the thread-local ScopedConfigImpl).
  auto worker_route_config = [this](absl::string_view key) {
    return getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
        scope_key_builder_->computeScopeKey(
            TestRequestHeaderMapImpl{{"Addr", absl::StrCat("x-foo-key;", key)}}));
  };
  // Scope names as reported by the admin `route_scopes` config dump.
  auto dumped_scope_names = [this]() {
    UniversalStringMatcher universal_matcher;
    ProtobufTypes::MessagePtr message =
        server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["route_scopes"](
            universal_matcher);
    const auto& dump =
        TestUtility::downcastAndValidate<const envoy::admin::v3::ScopedRoutesConfigDump&>(*message);
    std::vector<std::string> names;
    for (const auto& dynamic_config : dump.dynamic_scoped_route_configs()) {
      for (const auto& any : dynamic_config.scoped_route_configs()) {
        names.push_back(
            TestUtility::anyConvert<envoy::config::route::v3::ScopedRouteConfiguration>(any)
                .name());
      }
    }
    return names;
  };

  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);

  // --- Update 1: {valid_scope, bad_scope, other_scope} -> NACK. ---
  const auto time = std::chrono::milliseconds(1234567891234);
  timeSystem().setSystemTime(time);
  {
    const auto decoded_resources =
        TestUtility::decodeResources({valid_resource, bad_resource, other_resource});
    if (partialAcceptanceEnabled()) {
      const absl::Status status =
          srds_subscription_->onConfigUpdate(decoded_resources.refvec_, {}, "1");
      EXPECT_FALSE(status.ok());
      EXPECT_THAT(status.message(), testing::HasSubstr("route: unknown cluster 'unknown_cluster'"));
    } else {
      EXPECT_THROW_WITH_REGEX(
          (void)srds_subscription_->onConfigUpdate(decoded_resources.refvec_, {}, "1"),
          EnvoyException, "route: unknown cluster 'unknown_cluster'");
    }
  }
  EXPECT_EQ(0UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));
  EXPECT_THAT(worker_route_config("bad-key"), IsNull());
  if (partialAcceptanceEnabled()) {
    // Both valid scopes must be in scoped_route_map_ AND propagated to worker threads.
    EXPECT_EQ(2UL, all_scopes_.value());
    EXPECT_EQ(std::chrono::time_point_cast<std::chrono::milliseconds>(provider_->lastUpdated())
                  .time_since_epoch(),
              time);
    EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("valid_scope"), Key("other_scope")));
    EXPECT_THAT(dumped_scope_names(), testing::ElementsAre("other_scope", "valid_scope"));
    ASSERT_THAT(worker_route_config("valid-key"), Not(IsNull()));
    EXPECT_EQ(worker_route_config("valid-key")->name(), "valid_scope_routes");
    ASSERT_THAT(worker_route_config("other-key"), Not(IsNull()));
    EXPECT_EQ(worker_route_config("other-key")->name(), "other_scope_routes");
  } else {
    // BUG (when flag is false): the scope processed before the bad one leaked into the main-thread
    // map even though the push was rejected. other_scope comes after the bad one, so it was never
    // processed, and none of the scopes were propagated to worker threads.
    EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("valid_scope")));
    EXPECT_THAT(worker_route_config("valid-key"), IsNull());
    EXPECT_THAT(worker_route_config("other-key"), IsNull());
  }

  // --- Update 2: bad_scope removed, remaining scopes re-sent -> ACK. ---
  {
    Protobuf::RepeatedPtrField<std::string> removed;
    *removed.Add() = "bad_scope";
    const auto decoded_resources = TestUtility::decodeResources({valid_resource, other_resource});
    EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, removed, "2"));
  }
  EXPECT_EQ(1UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_EQ(2UL, all_scopes_.value());
  // Main thread and config_dump report both scopes as active.
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("valid_scope"), Key("other_scope")));
  EXPECT_THAT(dumped_scope_names(), testing::ElementsAre("other_scope", "valid_scope"));
  ASSERT_THAT(worker_route_config("other-key"), Not(IsNull()));
  EXPECT_EQ(worker_route_config("other-key")->name(), "other_scope_routes");
  if (partialAcceptanceEnabled()) {
    ASSERT_THAT(worker_route_config("valid-key"), Not(IsNull()));
    EXPECT_EQ(worker_route_config("valid-key")->name(), "valid_scope_routes");
  } else {
    // BUG (when flag is false): valid_scope was skipped as "unchanged" and is still missing from
    // worker threads.
    EXPECT_THAT(worker_route_config("valid-key"), IsNull());
  }
}

// Tests a partially failed push where the valid scopes use dynamic RDS (`route_configuration_name`)
// and `bad_scope` is missing `route_configuration_name`:
//
// - When `envoy.reloadable_features.srds_partial_acceptance` is false, `addOrUpdateScopes()`
//   creates the RDS subscription for `valid_scope` (processed before `bad_scope`) and inserts it
//   into `scoped_route_map_`, then aborts on `bad_scope` before reaching `other_scope`. Because
//   the `srds_initialization_continuation` cleanup still starts `valid_scope`'s RDS subscription
//   on unwind, an RDS push for `valid_scope_routes` triggers `onRdsConfigUpdate()` and propagates
//   `valid_scope` to worker threads, while `other_scope` (after `bad_scope`) is completely skipped.
// - When `envoy.reloadable_features.srds_partial_acceptance` is true, both `valid_scope` and
//   `other_scope` have their RDS subscriptions started and both propagate to worker threads once
//   their RDS configs arrive.
TEST_P(ScopedRdsPartialAcceptanceTest, PartiallyFailedDynamicRdsPush) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.srds_partial_acceptance",
                               partialAcceptanceEnabled() ? "true" : "false"}});

  server_factory_context_.cluster_manager_.initializeClusters({"bluh"}, {});
  setup();

  constexpr absl::string_view rds_scope_tmpl = R"EOF(
name: $0
route_configuration_name: $0_routes
key:
  fragments:
    - string_key: $1
)EOF";
  // `bad_scope` omits both `route_configuration` and `route_configuration_name`.
  constexpr absl::string_view bad_scope_yaml = R"EOF(
name: bad_scope
key:
  fragments:
    - string_key: bad-key
)EOF";
  const auto valid_resource = parseScopedRouteConfigurationFromYaml(
      absl::Substitute(rds_scope_tmpl, "valid_scope", "valid-key"));
  const auto bad_resource = parseScopedRouteConfigurationFromYaml(std::string(bad_scope_yaml));
  const auto other_resource = parseScopedRouteConfigurationFromYaml(
      absl::Substitute(rds_scope_tmpl, "other_scope", "other-key"));

  auto worker_route_config = [this](absl::string_view key) {
    return getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
        scope_key_builder_->computeScopeKey(
            TestRequestHeaderMapImpl{{"Addr", absl::StrCat("x-foo-key;", key)}}));
  };
  auto dumped_scope_names = [this]() {
    UniversalStringMatcher universal_matcher;
    ProtobufTypes::MessagePtr message =
        server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["route_scopes"](
            universal_matcher);
    const auto& dump =
        TestUtility::downcastAndValidate<const envoy::admin::v3::ScopedRoutesConfigDump&>(*message);
    std::vector<std::string> names;
    for (const auto& dynamic_config : dump.dynamic_scoped_route_configs()) {
      for (const auto& any : dynamic_config.scoped_route_configs()) {
        names.push_back(
            TestUtility::anyConvert<envoy::config::route::v3::ScopedRouteConfiguration>(any)
                .name());
      }
    }
    return names;
  };

  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);

  // --- Update 1: {valid_scope, bad_scope, other_scope} -> NACK. ---
  {
    const auto decoded_resources =
        TestUtility::decodeResources({valid_resource, bad_resource, other_resource});
    const absl::Status status =
        srds_subscription_->onConfigUpdate(decoded_resources.refvec_, {}, "1");
    EXPECT_FALSE(status.ok());
    EXPECT_THAT(status.message(), testing::HasSubstr("route_configuration_name is empty."));
  }
  EXPECT_EQ(0UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());

  // Deliver RDS configs for any started RDS subscriptions.
  pushRdsConfig({"valid_scope_routes", "other_scope_routes"}, "111");

  EXPECT_THAT(worker_route_config("bad-key"), IsNull());
  if (partialAcceptanceEnabled()) {
    // Both valid_scope and other_scope were accepted, had their RDS subscriptions started, and
    // were propagated to worker threads upon receiving their RDS configs.
    EXPECT_EQ(2UL, all_scopes_.value());
    EXPECT_EQ(2UL, active_scopes_.value());
    EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("valid_scope"), Key("other_scope")));
    EXPECT_THAT(dumped_scope_names(), testing::ElementsAre("other_scope", "valid_scope"));
    ASSERT_THAT(worker_route_config("valid-key"), Not(IsNull()));
    EXPECT_EQ(worker_route_config("valid-key")->name(), "valid_scope_routes");
    ASSERT_THAT(worker_route_config("other-key"), Not(IsNull()));
    EXPECT_EQ(worker_route_config("other-key")->name(), "other_scope_routes");
  } else {
    // When flag is false: valid_scope (processed before bad_scope) had its RDS subscription
    // created and started on unwind, so onRdsConfigUpdate() propagated it to worker threads even
    // though the SRDS push was rejected and config_dump is still empty. other_scope (after
    // bad_scope) was skipped and never received an RDS subscription.
    EXPECT_EQ(0UL, all_scopes_.value());
    EXPECT_EQ(1UL, active_scopes_.value());
    EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("valid_scope")));
    EXPECT_THAT(dumped_scope_names(), testing::IsEmpty());
    ASSERT_THAT(worker_route_config("valid-key"), Not(IsNull()));
    EXPECT_EQ(worker_route_config("valid-key")->name(), "valid_scope_routes");
    EXPECT_THAT(worker_route_config("other-key"), IsNull());
  }

  // --- Update 2: bad_scope removed, remaining scopes re-sent -> ACK. ---
  {
    Protobuf::RepeatedPtrField<std::string> removed;
    *removed.Add() = "bad_scope";
    const auto decoded_resources = TestUtility::decodeResources({valid_resource, other_resource});
    EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, removed, "2"));
  }
  pushRdsConfig({"other_scope_routes"}, "222");

  EXPECT_EQ(1UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_EQ(2UL, active_scopes_.value());
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("valid_scope"), Key("other_scope")));
  EXPECT_THAT(dumped_scope_names(), testing::ElementsAre("other_scope", "valid_scope"));
  ASSERT_THAT(worker_route_config("valid-key"), Not(IsNull()));
  EXPECT_EQ(worker_route_config("valid-key")->name(), "valid_scope_routes");
  ASSERT_THAT(worker_route_config("other-key"), Not(IsNull()));
  EXPECT_EQ(worker_route_config("other-key")->name(), "other_scope_routes");
}

// Tests that conflict resources in the same push are detected.
TEST_F(ScopedRdsTest, MultipleResourcesWithKeyConflictSotW) {
  setup();

  const std::string config_yaml = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml);
  const std::string config_yaml2 = R"EOF(
name: foo_scope2
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource_2 = parseScopedRouteConfigurationFromYaml(config_yaml2);
  init_watcher_.expectReady().Times(0); // The onConfigUpdate will simply throw an exception.
  context_init_manager_.initialize(init_watcher_);
  const auto decoded_resources = TestUtility::decodeResources({resource, resource_2});
  EXPECT_THAT(
      srds_subscription_->onConfigUpdate(decoded_resources.refvec_, "1").message(),
      testing::MatchesRegex(
          ".*scope key conflict found, first scope is 'foo_scope', second scope is 'foo_scope2'"));
  EXPECT_EQ(
      // Fully rejected.
      0UL, server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
               .value());
  // Scope key "x-foo-key" points to nowhere.
  ASSERT_THAT(getScopedRdsProvider(), Not(IsNull()));
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}})),
              IsNull());
  EXPECT_EQ(server_factory_context_.store_.counter("foo.rds.foo_routes.config_reload").value(),
            0UL);
}

// Tests that conflict resources in the same push are detected in delta api form.
TEST_F(ScopedRdsTest, MultipleResourcesWithKeyConflictDelta) {
  setup();

  const std::string config_yaml = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml);
  const std::string config_yaml2 = R"EOF(
name: foo_scope2
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource_2 = parseScopedRouteConfigurationFromYaml(config_yaml2);
  init_watcher_.expectReady().Times(0); // The onConfigUpdate will simply throw an exception.
  context_init_manager_.initialize(init_watcher_);

  const auto decoded_resources = TestUtility::decodeResources({resource, resource_2});
  EXPECT_THAT(
      srds_subscription_->onConfigUpdate(decoded_resources.refvec_, "1").message(),
      testing::MatchesRegex(
          ".*scope key conflict found, first scope is 'foo_scope', second scope is 'foo_scope2'"));
  EXPECT_EQ(
      // Fully rejected.
      0UL, server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
               .value());
  // Scope key "x-foo-key" points to nowhere.
  ASSERT_THAT(getScopedRdsProvider(), Not(IsNull()));
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}})),
              IsNull());
  EXPECT_EQ(server_factory_context_.store_.counter("foo.rds.foo_routes.config_reload").value(),
            0UL);
}

// Tests that scope-key conflict resources in different config updates are handled correctly.
TEST_F(ScopedRdsTest, ScopeKeyReuseInDifferentPushes) {
  setup();

  const std::string config_yaml1 = R"EOF(
name: foo_scope1
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const std::string config_yaml2 = R"EOF(
name: foo_scope2
route_configuration_name: bar_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml1);
  const auto resource_2 = parseScopedRouteConfigurationFromYaml(config_yaml2);
  const auto decoded_resources = TestUtility::decodeResources({resource, resource_2});
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, "1"));
  EXPECT_EQ(1UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  // Scope key "x-foo-key" points to nowhere.
  ASSERT_THAT(getScopedRdsProvider(), Not(IsNull()));
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));
  // No RDS "foo_routes" config push happened yet, Router::NullConfig is returned.
  EXPECT_THAT(getScopedRdsProvider()
                  ->config<ScopedConfigImpl>()
                  ->getRouteConfig(scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                  ->name(),
              "");
  pushRdsConfig({"foo_routes", "bar_routes"}, "111");
  EXPECT_EQ(server_factory_context_.store_.counter("foo.rds.foo_routes.config_reload").value(),
            1UL);
  EXPECT_EQ(server_factory_context_.store_.counter("foo.rds.bar_routes.config_reload").value(),
            1UL);
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");

  const std::string config_yaml3 = R"EOF(
name: foo_scope3
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";

  // Remove foo_scope1 and add a new scope3 reuses the same scope_key.
  const auto resource_3 = parseScopedRouteConfigurationFromYaml(config_yaml3);
  const auto decoded_resources_2 = TestUtility::decodeResources({resource_2, resource_3});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources_2.refvec_, "2"));
  EXPECT_EQ(2UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  // foo_scope is deleted, and foo_scope2 is added.
  EXPECT_EQ(all_scopes_.value(), 2UL);
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("foo_scope2"), Key("foo_scope3")));
  // The same scope-key now points to the same route table.
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");

  // Push a new scope foo_scope4 with the same key as foo_scope2 but a different route-table, this
  // ends in an exception.
  const std::string config_yaml4 = R"EOF(
name: foo_scope4
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF";
  const auto resource_4 = parseScopedRouteConfigurationFromYaml(config_yaml4);
  const auto decoded_resources_3 =
      TestUtility::decodeResources({resource_2, resource_3, resource_4});
  EXPECT_THAT(
      srds_subscription_->onConfigUpdate(decoded_resources_3.refvec_, "3").message(),
      testing::MatchesRegex(
          ".*scope key conflict found, first scope is 'foo_scope2', second scope is 'foo_scope4'"));
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("foo_scope2"), Key("foo_scope3")));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "bar_routes");

  // Delete foo_scope2, and push a new foo_scope4 with the same scope key but different route-table.
  const auto decoded_resources_4 = TestUtility::decodeResources({resource_3, resource_4});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources_4.refvec_, "4"));
  EXPECT_EQ(server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value(),
            3UL);
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("foo_scope3"), Key("foo_scope4")));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "foo_routes");
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");

  // Modify foo_scope4 to use a different scope key.
  const std::string config_yaml4_modified = R"EOF(
name: foo_scope4
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-baz-key
)EOF";
  const auto resource_4_modified = parseScopedRouteConfigurationFromYaml(config_yaml4_modified);
  const auto decoded_resources_5 = TestUtility::decodeResources({resource_3, resource_4_modified});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources_5.refvec_, "5"));
  EXPECT_EQ(server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value(),
            4UL);
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("foo_scope3"), Key("foo_scope4")));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-baz-key"}}))
                ->name(),
            "foo_routes");
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}})),
              IsNull());

  // Remove foo_scope4.
  const auto decoded_resources_6 = TestUtility::decodeResources({resource_3});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources_6.refvec_, "6"));
  EXPECT_EQ(server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value(),
            5UL);
  EXPECT_EQ(1UL, all_scopes_.value());
  EXPECT_EQ(getScopedRouteMap().count("foo_scope4"), 0);
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-baz-key"}})),
              IsNull());

  // Re-add foo_scope2 which was conflicting with the previous version of foo_scope4.
  const auto decoded_resources_7 = TestUtility::decodeResources({resource_2, resource_3});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources_7.refvec_, "7"));
  pushRdsConfig({"bar_routes"}, "111");
  EXPECT_EQ(server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value(),
            6UL);
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("foo_scope2"), Key("foo_scope3")));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "bar_routes");
}

TEST_F(ScopedRdsTest, ScopeKeyReuseInDifferentPushesDelta) {
  setup();

  const std::string config_yaml1 = R"EOF(
name: foo_scope1
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const std::string config_yaml2 = R"EOF(
name: foo_scope2
route_configuration_name: bar_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml1);
  const auto resource_2 = parseScopedRouteConfigurationFromYaml(config_yaml2);
  const auto decoded_resources = TestUtility::decodeResources({resource, resource_2});
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, {}, "1"));
  EXPECT_EQ(1UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  // Scope key "x-foo-key" points to nowhere.
  ASSERT_THAT(getScopedRdsProvider(), Not(IsNull()));
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));
  // No RDS "foo_routes" config push happened yet, Router::NullConfig is returned.
  EXPECT_THAT(getScopedRdsProvider()
                  ->config<ScopedConfigImpl>()
                  ->getRouteConfig(scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                  ->name(),
              "");
  pushRdsConfig({"foo_routes", "bar_routes"}, "111");
  EXPECT_EQ(server_factory_context_.store_.counter("foo.rds.foo_routes.config_reload").value(),
            1UL);
  EXPECT_EQ(server_factory_context_.store_.counter("foo.rds.bar_routes.config_reload").value(),
            1UL);
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");

  const std::string config_yaml3 = R"EOF(
name: foo_scope3
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";

  // Remove foo_scope1 and add a new scope3 reuses the same scope_key.
  const auto resource_3 = parseScopedRouteConfigurationFromYaml(config_yaml3);
  const auto decoded_resources_2 = TestUtility::decodeResources({resource_3});
  Protobuf::RepeatedPtrField<std::string> deletes;
  *deletes.Add() = "foo_scope1";
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources_2.refvec_, deletes, "2"));
  EXPECT_EQ(2UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  // foo_scope is deleted, and foo_scope2 is added.
  EXPECT_EQ(all_scopes_.value(), 2UL);
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("foo_scope2"), Key("foo_scope3")));
  // The same scope-key now points to the same route table.
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");

  // Push a new scope foo_scope4 with the same key as foo_scope2 but a different route-table, this
  // ends in an exception.
  const std::string config_yaml4 = R"EOF(
name: foo_scope4
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF";
  const auto resource_4 = parseScopedRouteConfigurationFromYaml(config_yaml4);
  const auto decoded_resources_3 = TestUtility::decodeResources({resource_4});
  EXPECT_THAT(
      srds_subscription_->onConfigUpdate(decoded_resources_3.refvec_, {}, "3").message(),
      testing::MatchesRegex(
          ".*scope key conflict found, first scope is 'foo_scope2', second scope is 'foo_scope4'"));
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("foo_scope2"), Key("foo_scope3")));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "bar_routes");

  // Delete foo_scope2, and push a new foo_scope4 with the same scope key but different route-table.
  const auto decoded_resources_4 = TestUtility::decodeResources({resource_4});
  deletes.Clear();
  *deletes.Add() = "foo_scope2";
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources_4.refvec_, deletes, "4"));
  EXPECT_EQ(server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value(),
            3UL);
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("foo_scope3"), Key("foo_scope4")));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "foo_routes");
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");

  // Modify foo_scope4 to use a different scope key.
  const std::string config_yaml4_modified = R"EOF(
name: foo_scope4
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-baz-key
)EOF";
  const auto resource_4_modified = parseScopedRouteConfigurationFromYaml(config_yaml4_modified);
  const auto decoded_resources_5 = TestUtility::decodeResources({resource_4_modified});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources_5.refvec_, {}, "5"));
  EXPECT_EQ(server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value(),
            4UL);
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("foo_scope3"), Key("foo_scope4")));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-baz-key"}}))
                ->name(),
            "foo_routes");
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}})),
              IsNull());

  // Remove foo_scope4.
  deletes.Clear();
  *deletes.Add() = "foo_scope4";
  EXPECT_OK(srds_subscription_->onConfigUpdate({}, deletes, "6"));
  EXPECT_EQ(server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value(),
            5UL);
  EXPECT_EQ(1UL, all_scopes_.value());
  EXPECT_EQ(getScopedRouteMap().count("foo_scope4"), 0);
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-baz-key"}})),
              IsNull());

  // Re-add foo_scope2 which was conflicting with the previous version of foo_scope4.
  const auto decoded_resources_7 = TestUtility::decodeResources({resource_2});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources_7.refvec_, {}, "7"));
  pushRdsConfig({"bar_routes"}, "111");
  EXPECT_EQ(server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value(),
            6UL);
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("foo_scope2"), Key("foo_scope3")));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "bar_routes");
}

// Tests that only one resource is provided during a config update.
TEST_F(ScopedRdsTest, InvalidDuplicateResourceSotw) {
  setup();
  init_watcher_.expectReady().Times(
      0); // parent_init_target_ ready will be called by onConfigUpdateFailed
  context_init_manager_.initialize(init_watcher_);

  const std::string config_yaml = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml);
  const auto decoded_resources = TestUtility::decodeResources({resource, resource});
  EXPECT_EQ(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, "1").message(),
            "Error adding/updating scoped route(s): duplicate scoped route "
            "configuration 'foo_scope' found");
}

// Tests duplicate resources in the same update, should be fully rejected.
TEST_F(ScopedRdsTest, InvalidDuplicateResourceDelta) {
  setup();
  init_watcher_.expectReady().Times(0);
  context_init_manager_.initialize(init_watcher_);

  const std::string config_yaml = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml);
  const auto decoded_resources = TestUtility::decodeResources({resource, resource});
  EXPECT_EQ(
      srds_subscription_->onConfigUpdate(decoded_resources.refvec_, {}, "1").message(),
      "Error adding/updating scoped route(s): duplicate scoped route configuration 'foo_scope' "
      "found");
  EXPECT_EQ(
      // Fully rejected.
      0UL, server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
               .value());
  // Scope key "x-foo-key" points to nowhere.
  ASSERT_THAT(getScopedRdsProvider(), Not(IsNull()));
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}})),
              IsNull());
  EXPECT_EQ(server_factory_context_.store_.counter("foo.rds.foo_routes.config_reload").value(),
            0UL);
}

// Tests a config update failure.
TEST_F(ScopedRdsTest, ConfigUpdateFailure) {
  setup();

  const auto time = std::chrono::milliseconds(1234567891234);
  timeSystem().setSystemTime(time);
  const EnvoyException ex(fmt::format("config failure"));
  // Verify the failure updates the lastUpdated() timestamp.
  srds_subscription_->onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::UpdateRejected,
                                           &ex);
  EXPECT_EQ(std::chrono::time_point_cast<std::chrono::milliseconds>(provider_->lastUpdated())
                .time_since_epoch(),
            time);
}

TEST_F(ScopedRdsTest, ConfigDumpDuringSubscriptionDestruction) {
  setup();
  context_init_manager_.initialize(init_watcher_);

  init_watcher_.expectReady().WillOnce([this]() {
    UniversalStringMatcher name_matcher;
    const auto message = config_provider_manager_->dumpConfigs(name_matcher);
    const auto& config_dump =
        TestUtility::downcastAndValidate<const envoy::admin::v3::ScopedRoutesConfigDump&>(*message);
    EXPECT_TRUE(config_dump.dynamic_scoped_route_configs().empty());
  });

  provider_.reset();
}

// Tests that the /config_dump handler returns the corresponding scoped routing
// config.
TEST_F(ScopedRdsTest, ConfigDump) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  UniversalStringMatcher universal_matcher;
  auto message_ptr =
      server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["route_scopes"](
          universal_matcher);
  const auto& scoped_routes_config_dump =
      TestUtility::downcastAndValidate<const envoy::admin::v3::ScopedRoutesConfigDump&>(
          *message_ptr);

  // No routes at all(no SRDS push yet), no last_updated timestamp
  envoy::admin::v3::ScopedRoutesConfigDump expected_config_dump;
  TestUtility::loadFromYaml(R"EOF(
inline_scoped_route_configs:
dynamic_scoped_route_configs:
)EOF",
                            expected_config_dump);
  EXPECT_TRUE(TestUtility::protoEqual(expected_config_dump, scoped_routes_config_dump));

  timeSystem().setSystemTime(std::chrono::milliseconds(1234567891234));

  const std::string hcm_base_config_yaml = R"EOF(
codec_type: auto
stat_prefix: foo
http_filters:
  - name: http_dynamo_filter
    typed_config:
scoped_routes:
  name: $0
  scope_key_builder:
    fragments:
      - header_value_extractor:
          name: Addr
          index: 0
$1
)EOF";

  const auto resource = parseScopedRouteConfigurationFromYaml(R"EOF(
name: dynamic-foo
route_configuration_name: dynamic-foo-route-config
key:
  fragments: { string_key: "172.30.30.10" }
)EOF");
  timeSystem().setSystemTime(std::chrono::milliseconds(1234567891567));
  const auto decoded_resources = TestUtility::decodeResources({resource});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, "1"));

  TestUtility::loadFromYaml(R"EOF(
inline_scoped_route_configs:
dynamic_scoped_route_configs:
  - name: foo_scoped_routes
    scoped_route_configs:
      - name: dynamic-foo
        "@type": type.googleapis.com/envoy.config.route.v3.ScopedRouteConfiguration
        route_configuration_name: dynamic-foo-route-config
        key:
          fragments: { string_key: "172.30.30.10" }
    last_updated:
      seconds: 1234567891
      nanos: 567000000
    version_info: "1"
)EOF",
                            expected_config_dump);
  message_ptr =
      server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["route_scopes"](
          universal_matcher);
  const auto& scoped_routes_config_dump3 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::ScopedRoutesConfigDump&>(
          *message_ptr);
  EXPECT_THAT(expected_config_dump, ProtoEq(scoped_routes_config_dump3));

  NiceMock<MockStringMatcher> mock_matcher;
  EXPECT_CALL(mock_matcher, match("dynamic-foo")).WillOnce(Return(false));
  TestUtility::loadFromYaml(R"EOF(
inline_scoped_route_configs:
dynamic_scoped_route_configs:
  - name: foo_scoped_routes
    last_updated:
      seconds: 1234567891
      nanos: 567000000
    version_info: "1"
)EOF",
                            expected_config_dump);
  message_ptr =
      server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["route_scopes"](
          mock_matcher);
  const auto& scoped_routes_config_dump4 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::ScopedRoutesConfigDump&>(
          *message_ptr);
  EXPECT_THAT(expected_config_dump, ProtoEq(scoped_routes_config_dump4));

  EXPECT_CALL(mock_matcher, match("dynamic-foo")).WillOnce(Return(true));
  TestUtility::loadFromYaml(R"EOF(
inline_scoped_route_configs:
dynamic_scoped_route_configs:
  - name: foo_scoped_routes
    scoped_route_configs:
      - name: dynamic-foo
        "@type": type.googleapis.com/envoy.config.route.v3.ScopedRouteConfiguration
        route_configuration_name: dynamic-foo-route-config
        key:
          fragments: { string_key: "172.30.30.10" }
    last_updated:
      seconds: 1234567891
      nanos: 567000000
    version_info: "1"
)EOF",
                            expected_config_dump);
  message_ptr =
      server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["route_scopes"](
          mock_matcher);
  const auto& scoped_routes_config_dump5 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::ScopedRoutesConfigDump&>(
          *message_ptr);
  EXPECT_THAT(expected_config_dump, ProtoEq(scoped_routes_config_dump5));

  EXPECT_OK(srds_subscription_->onConfigUpdate({}, "2"));
  TestUtility::loadFromYaml(R"EOF(
inline_scoped_route_configs:
dynamic_scoped_route_configs:
  - name: foo_scoped_routes
    last_updated:
      seconds: 1234567891
      nanos: 567000000
    version_info: "2"
)EOF",
                            expected_config_dump);
  message_ptr =
      server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["route_scopes"](
          universal_matcher);
  const auto& scoped_routes_config_dump6 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::ScopedRoutesConfigDump&>(
          *message_ptr);
  EXPECT_THAT(expected_config_dump, ProtoEq(scoped_routes_config_dump6));

  const std::string inline_scoped_route_configs_yaml = R"EOF(
  scoped_route_configurations_list:
    scoped_route_configurations:
      - name: foo
        route_configuration:
          name: foo
          virtual_hosts:
            - name: bar
              domains: ["*"]
              routes:
                - match: { prefix: "/" }
                  route: { cluster: baz }
        key:
          fragments: { string_key: "172.10.10.10" }
)EOF";
  server_factory_context_.cluster_manager_.initializeClusters({"baz"}, {});
  Envoy::Config::ConfigProviderPtr inline_config = ScopedRoutesConfigProviderUtil::create(
      parseHttpConnectionManagerFromYaml(absl::Substitute(hcm_base_config_yaml, "foo-scoped-routes",
                                                          inline_scoped_route_configs_yaml)),
      server_factory_context_, context_init_manager_, "foo.", *config_provider_manager_);
  message_ptr =
      server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["route_scopes"](
          universal_matcher);
  const auto& scoped_routes_config_dump7 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::ScopedRoutesConfigDump&>(
          *message_ptr);
  TestUtility::loadFromYaml(R"EOF(
inline_scoped_route_configs:
  - name: foo-scoped-routes
    scoped_route_configs:
     - name: foo
       "@type": type.googleapis.com/envoy.config.route.v3.ScopedRouteConfiguration
       route_configuration:
         name: foo
         virtual_hosts:
           - name: bar
             domains: ["*"]
             routes:
               - match: { prefix: "/" }
                 route: { cluster: baz }
       key:
         fragments: { string_key: "172.10.10.10" }
    last_updated:
      seconds: 1234567891
      nanos: 567000000
dynamic_scoped_route_configs:
  - name: foo_scoped_routes
    last_updated:
      seconds: 1234567891
      nanos: 567000000
    version_info: "2"
)EOF",
                            expected_config_dump);
  EXPECT_THAT(expected_config_dump, ProtoEq(scoped_routes_config_dump7));
}

// Tests that multiple dynamic scopes in /config_dump are returned in sorted order.
TEST_F(ScopedRdsTest, ConfigDumpDeterministicOrdering) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);

  timeSystem().setSystemTime(std::chrono::milliseconds(1234567891234));

  const auto res_z = parseScopedRouteConfigurationFromYaml(R"EOF(
name: z-scope
route_configuration_name: z-routes
key:
  fragments: { string_key: "172.30.30.30" }
)EOF");
  const auto res_a = parseScopedRouteConfigurationFromYaml(R"EOF(
name: a-scope
route_configuration_name: a-routes
key:
  fragments: { string_key: "172.30.30.10" }
)EOF");
  const auto res_m = parseScopedRouteConfigurationFromYaml(R"EOF(
name: m-scope
route_configuration_name: m-routes
key:
  fragments: { string_key: "172.30.30.20" }
)EOF");

  const auto decoded_resources = TestUtility::decodeResources({res_z, res_a, res_m});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, "1"));
  pushRdsConfig({"z-routes", "a-routes", "m-routes"}, "1");

  UniversalStringMatcher universal_matcher;
  auto message_ptr =
      server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["route_scopes"](
          universal_matcher);
  const auto& scoped_routes_config_dump =
      TestUtility::downcastAndValidate<const envoy::admin::v3::ScopedRoutesConfigDump&>(
          *message_ptr);

  ASSERT_EQ(scoped_routes_config_dump.dynamic_scoped_route_configs_size(), 1);
  const auto& dynamic_config = scoped_routes_config_dump.dynamic_scoped_route_configs(0);
  ASSERT_EQ(dynamic_config.scoped_route_configs_size(), 3);

  envoy::config::route::v3::ScopedRouteConfiguration scope0, scope1, scope2;
  EXPECT_TRUE(dynamic_config.scoped_route_configs(0).UnpackTo(&scope0));
  EXPECT_TRUE(dynamic_config.scoped_route_configs(1).UnpackTo(&scope1));
  EXPECT_TRUE(dynamic_config.scoped_route_configs(2).UnpackTo(&scope2));

  EXPECT_EQ(scope0.name(), "a-scope");
  EXPECT_EQ(scope1.name(), "m-scope");
  EXPECT_EQ(scope2.name(), "z-scope");
}

// Tests whether scope key conflict with updated scopes is ignored.
TEST_F(ScopedRdsTest, IgnoreConflictWithUpdatedScopeDelta) {
  setup();
  const std::string config_yaml = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml);
  const std::string config_yaml2 = R"EOF(
name: bar_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF";
  const auto resource_2 = parseScopedRouteConfigurationFromYaml(config_yaml2);

  // Delta API.
  const auto decoded_resources = TestUtility::decodeResources({resource, resource_2});
  context_init_manager_.initialize(init_watcher_);
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, {}, "1"));
  EXPECT_EQ(1UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_EQ(2UL, all_scopes_.value());

  const std::string config_yaml3 = R"EOF(
name: bar_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource_3 = parseScopedRouteConfigurationFromYaml(config_yaml);
  const std::string config_yaml4 = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF";
  const auto resource_4 = parseScopedRouteConfigurationFromYaml(config_yaml2);
  const auto decoded_resources_2 = TestUtility::decodeResources({resource_3, resource_4});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources_2.refvec_, {}, "2"));
  EXPECT_EQ(2UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_EQ(2UL, all_scopes_.value());
}

// Tests whether scope key conflict with updated scopes is ignored.
TEST_F(ScopedRdsTest, IgnoreConflictWithUpdatedScopeSotW) {
  setup();
  const std::string config_yaml = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml);
  const std::string config_yaml2 = R"EOF(
name: bar_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF";
  const auto resource_2 = parseScopedRouteConfigurationFromYaml(config_yaml2);

  // Delta API.
  const auto decoded_resources = TestUtility::decodeResources({resource, resource_2});
  context_init_manager_.initialize(init_watcher_);
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, "1"));
  EXPECT_EQ(1UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_EQ(2UL, all_scopes_.value());

  const std::string config_yaml3 = R"EOF(
name: bar_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const auto resource_3 = parseScopedRouteConfigurationFromYaml(config_yaml);
  const std::string config_yaml4 = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF";
  const auto resource_4 = parseScopedRouteConfigurationFromYaml(config_yaml2);
  const auto decoded_resources_2 = TestUtility::decodeResources({resource_3, resource_4});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources_2.refvec_, "2"));
  EXPECT_EQ(2UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_EQ(2UL, all_scopes_.value());
}

// Compare behavior of a lazy scope and an eager scope scopes that share that same route
// configuration. Route config of on demand scope shouldn't be loaded.
TEST_F(ScopedRdsTest, OnDemandScopeNotLoadedWithoutRequest) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  // Scope should be loaded eagerly by default.
  const std::string eager_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";

  // On demand scope should be loaded lazily.
  const std::string lazy_resource = R"EOF(
name: foo_scope2
route_configuration_name: foo_routes
on_demand: true
key:
  fragments:
    - string_key: x-bar-key
)EOF";

  srdsUpdateWithYaml({lazy_resource, eager_resource}, "1");
  EXPECT_EQ(1UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_EQ(2UL, all_scopes_.value());

  // Verify the config is a ScopedConfigImpl instance, both scopes point to "" as RDS hasn't kicked
  // in yet(NullConfigImpl returned).
  ASSERT_THAT(getScopedRdsProvider(), Not(IsNull()));
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));
  // Route config for foo key is NullConfigImpl and route config for bar key is nullptr
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "");
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}})),
              IsNull());
  pushRdsConfig({"foo_routes"}, "111");
  // Scope foo now have route config but route config for scope bar is still nullptr.
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}})),
              IsNull());
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_EQ(1UL, active_scopes_.value());
  EXPECT_EQ(1UL, on_demand_scopes_.value());
}

// Push Rds update after on demand request, route configuration should be initialized.
TEST_F(ScopedRdsTest, PushRdsAfterOndemandRequest) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  // Scope should be loaded eagerly by default.
  const std::string eager_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";

  // On demand scope should be loaded lazily.
  const std::string lazy_resource = R"EOF(
name: foo_scope2
route_configuration_name: foo_routes
on_demand: true
key:
  fragments:
    - string_key: x-bar-key
)EOF";

  srdsUpdateWithYaml({eager_resource, lazy_resource}, "1");
  EXPECT_EQ(1UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_EQ(2UL, all_scopes_.value());

  // Verify the config is a ScopedConfigImpl instance, both scopes point to "" as RDS hasn't kicked
  // in yet(NullConfigImpl returned).
  ASSERT_THAT(getScopedRdsProvider(), Not(IsNull()));
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "");
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}})),
              IsNull());
  EXPECT_EQ(1UL, active_scopes_.value());

  ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(
      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}});
  EXPECT_CALL(event_dispatcher_, post(_));
  Http::RouteConfigUpdatedCallback route_config_updated_cb =
      [](Envoy::Config::OnDemandDiscoveryStatus) {};
  getScopedRdsProvider()->onDemandRdsUpdate(std::move(scope_key), event_dispatcher_,
                                            std::move(route_config_updated_cb));
  // After on demand request, push rds update, both scopes should find the route configuration.
  pushRdsConfig({"foo_routes"}, "111");
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "foo_routes");
  // Now we have 1 active on demand scope and 1 eager loading scope.
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_EQ(2UL, active_scopes_.value());
  EXPECT_EQ(1UL, on_demand_scopes_.value());
}

TEST_F(ScopedRdsTest, PushRdsBeforeOndemandRequest) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  // Scope should be loaded eagerly by default.
  const std::string eager_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";

  // On demand scope should be loaded lazily.
  const std::string lazy_resource = R"EOF(
name: foo_scope2
route_configuration_name: foo_routes
on_demand: true
key:
  fragments:
    - string_key: x-bar-key
)EOF";

  srdsUpdateWithYaml({eager_resource, lazy_resource}, "1");
  EXPECT_EQ(1UL,
            server_factory_context_.store_.counter("foo.scoped_rds.foo_scoped_routes.config_reload")
                .value());
  EXPECT_EQ(2UL, all_scopes_.value());

  // Verify the config is a ScopedConfigImpl instance, both scopes point to "" as RDS hasn't kicked
  // in yet(NullConfigImpl returned).
  ASSERT_THAT(getScopedRdsProvider(), Not(IsNull()));
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "");
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}})),
              IsNull());
  // Push rds update before on demand srds request.
  pushRdsConfig({"foo_routes"}, "111");
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");
  ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(
      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}});
  EXPECT_CALL(server_factory_context_.dispatcher_, post(_));
  EXPECT_CALL(event_dispatcher_, post(_));
  Http::RouteConfigUpdatedCallback route_config_updated_cb =
      [](Envoy::Config::OnDemandDiscoveryStatus) {};
  getScopedRdsProvider()->onDemandRdsUpdate(std::move(scope_key), event_dispatcher_,
                                            std::move(route_config_updated_cb));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "foo_routes");
}

// Change a scope from lazy to eager will enable eager loading.
TEST_F(ScopedRdsTest, UpdateOnDemandScopeToEagerScope) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  // On demand scope should be loaded lazily.
  const std::string lazy_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
on_demand: true
key:
  fragments:
    - string_key: x-foo-key
)EOF";

  srdsUpdateWithYaml({lazy_resource}, "1");
  ASSERT_THAT(getScopedRdsProvider(), Not(IsNull()));
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));

  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}})),
              IsNull());
  EXPECT_EQ(0UL, active_scopes_.value());
  EXPECT_EQ(1UL, on_demand_scopes_.value());
  // The on demand scope will be overwritten.
  const std::string eager_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  srdsUpdateWithYaml({eager_resource}, "2");
  EXPECT_EQ(1UL, all_scopes_.value());
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "");
  pushRdsConfig({"foo_routes"}, "111");
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");
  // Now we have 1 eager scope.
  EXPECT_EQ(1UL, active_scopes_.value());
  EXPECT_EQ(0UL, on_demand_scopes_.value());
  EXPECT_EQ(1UL, all_scopes_.value());
}

// Change a scope from eager to lazy will delete the route table.
TEST_F(ScopedRdsTest, UpdateEagerScopeToOnDemandScope) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);

  const std::string eager_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";

  srdsUpdateWithYaml({eager_resource}, "1");
  EXPECT_EQ(1UL, active_scopes_.value());
  EXPECT_EQ(0UL, on_demand_scopes_.value());
  // The scope is eager loading and rds update will be accepted.
  pushRdsConfig({"foo_routes"}, "111");
  ASSERT_THAT(getScopedRdsProvider(), Not(IsNull()));
  ASSERT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>(), Not(IsNull()));
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");
  // Update the scope to on demand, rds provider and the route config will be deleted.
  const std::string lazy_resource = R"EOF(
  name: foo_scope
  route_configuration_name: foo_routes
  on_demand: true
  key:
    fragments:
      - string_key: x-bar-key
  )EOF";
  srdsUpdateWithYaml({lazy_resource}, "2");
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}})),
              IsNull());
  // The new scope will be on demand and inactive after srds update.
  EXPECT_EQ(0UL, active_scopes_.value());
  EXPECT_EQ(1UL, on_demand_scopes_.value());
  EXPECT_EQ(1UL, all_scopes_.value());
} // namespace

// Post on demand callbacks multiple times, all should be executed after rds update.
TEST_F(ScopedRdsTest, MultipleOnDemandUpdatedCallback) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  // On demand scope should be loaded lazily.
  const std::string lazy_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
on_demand: true
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  srdsUpdateWithYaml({lazy_resource}, "1");

  EXPECT_EQ(0UL, active_scopes_.value());
  EXPECT_EQ(1UL, on_demand_scopes_.value());
  // All the on demand updated callbacks will be executed when the route table comes.
  for (int i = 0; i < 5; i++) {
    ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(
        TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}});
    Http::RouteConfigUpdatedCallback route_config_updated_cb =
        [](Envoy::Config::OnDemandDiscoveryStatus) {};
    getScopedRdsProvider()->onDemandRdsUpdate(std::move(scope_key), event_dispatcher_,
                                              std::move(route_config_updated_cb));
  }
  // After on demand request, push rds update, the callbacks will be executed.
  EXPECT_CALL(event_dispatcher_, post(_)).Times(5);
  pushRdsConfig({"foo_routes"}, "111");
  // Route table have been fetched, callbacks will be executed immediately.
  for (int i = 0; i < 5; i++) {
    EXPECT_CALL(event_dispatcher_, post(_));
    ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(
        TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}});
    Http::RouteConfigUpdatedCallback route_config_updated_cb =
        [](Envoy::Config::OnDemandDiscoveryStatus) {};
    getScopedRdsProvider()->onDemandRdsUpdate(std::move(scope_key), event_dispatcher_,
                                              std::move(route_config_updated_cb));
  }
  // Activating the same on_demand scope multiple times, active_scopes is still 1.
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");
  EXPECT_EQ(1UL, active_scopes_.value());
  EXPECT_EQ(1UL, on_demand_scopes_.value());
}

// A delta RDS removal of a route table fetched on demand unloads it: the scope
// goes back to its never-fetched state, Envoy unsubscribes from the table, and
// the next matching request fetches it again. An eager scope keeps its table,
// as before.
TEST_F(ScopedRdsTest, OnDemandRouteConfigRemovalUnloadsScope) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  const std::string eager_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  const std::string lazy_resource = R"EOF(
name: bar_scope
route_configuration_name: bar_routes
on_demand: true
key:
  fragments:
    - string_key: x-bar-key
)EOF";
  srdsUpdateWithYaml({eager_resource, lazy_resource}, "1");
  EXPECT_EQ(1UL, active_scopes_.value());
  EXPECT_EQ(1UL, on_demand_scopes_.value());

  // The on-demand scope is requested and its table fetched.
  {
    ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(
        TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}});
    getScopedRdsProvider()->onDemandRdsUpdate(std::move(scope_key), event_dispatcher_,
                                              [](Envoy::Config::OnDemandDiscoveryStatus) {});
  }
  EXPECT_CALL(event_dispatcher_, post(_));
  pushRdsConfig({"foo_routes", "bar_routes"}, "111");
  EXPECT_EQ(2UL, active_scopes_.value());
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "bar_routes");

  // The server removes bar_routes: the on-demand scope drops its table and
  // provider.
  Protobuf::RepeatedPtrField<std::string> removed;
  *removed.Add() = "bar_routes";
  ASSERT_TRUE(rds_subscription_by_name_.contains("bar_routes"));
  EXPECT_OK(rds_subscription_by_name_["bar_routes"]->onConfigUpdate({}, removed, "112"));
  // The provider is released once the update that removed its table has
  // returned (end of the event-loop iteration).
  server_factory_context_.dispatcher_.clearDeferredDeleteList();
  EXPECT_EQ(1UL, active_scopes_.value());
  EXPECT_EQ(1UL, on_demand_scopes_.value());
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
                  scope_key_builder_->computeScopeKey(
                      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}})),
              IsNull());

  // Removing the eager scope's table is ignored, as before.
  Protobuf::RepeatedPtrField<std::string> removed_eager;
  *removed_eager.Add() = "foo_routes";
  EXPECT_OK(rds_subscription_by_name_["foo_routes"]->onConfigUpdate({}, removed_eager, "113"));
  EXPECT_EQ(1UL, active_scopes_.value());
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}))
                ->name(),
            "foo_routes");

  // The next request on the on-demand scope pauses and starts a new fetch,
  // which the next push satisfies.
  bool resumed = false;
  {
    ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(
        TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}});
    getScopedRdsProvider()->onDemandRdsUpdate(
        std::move(scope_key), event_dispatcher_,
        [&resumed](Envoy::Config::OnDemandDiscoveryStatus status) {
          resumed = status == Envoy::Config::OnDemandDiscoveryStatus::Available;
        });
  }
  EXPECT_FALSE(resumed);
  EXPECT_CALL(event_dispatcher_, post(_)).WillOnce([](Event::PostCb cb) { cb(); });
  pushRdsConfig({"bar_routes"}, "114");
  EXPECT_TRUE(resumed);
  EXPECT_EQ(2UL, active_scopes_.value());
  EXPECT_EQ(getScopedRdsProvider()
                ->config<ScopedConfigImpl>()
                ->getRouteConfig(scope_key_builder_->computeScopeKey(
                    TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-bar-key"}}))
                ->name(),
            "bar_routes");
}

// A removal that arrives while requests are still paused on the on-demand
// scope (its table was requested but never delivered) resumes them, reporting
// the table as missing.
TEST_F(ScopedRdsTest, OnDemandRouteConfigRemovalResumesPausedRequests) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  const std::string lazy_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
on_demand: true
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  srdsUpdateWithYaml({lazy_resource}, "1");

  std::optional<Envoy::Config::OnDemandDiscoveryStatus> resumed;
  {
    ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(
        TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}});
    getScopedRdsProvider()->onDemandRdsUpdate(
        std::move(scope_key), event_dispatcher_,
        [&resumed](Envoy::Config::OnDemandDiscoveryStatus status) { resumed = status; });
  }
  EXPECT_EQ(1UL, active_scopes_.value());
  EXPECT_FALSE(resumed.has_value());

  Protobuf::RepeatedPtrField<std::string> removed;
  *removed.Add() = "foo_routes";
  ASSERT_TRUE(rds_subscription_by_name_.contains("foo_routes"));
  EXPECT_CALL(event_dispatcher_, post(_)).WillOnce([](Event::PostCb cb) { cb(); });
  EXPECT_OK(rds_subscription_by_name_["foo_routes"]->onConfigUpdate({}, removed, "2"));
  server_factory_context_.dispatcher_.clearDeferredDeleteList();
  EXPECT_EQ(Envoy::Config::OnDemandDiscoveryStatus::Missing, resumed);
  EXPECT_EQ(0UL, active_scopes_.value());
  EXPECT_EQ(1UL, on_demand_scopes_.value());
}

// With the missing route table remembered, the subscription is kept and later requests, including
// those of another scope sharing the table, are answered without waiting.
TEST_F(ScopedRdsTest, OnDemandMissingRouteConfigIsRemembered) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.srds_missing_route_config_cache", "true"}});
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  const auto lazy_scope = [](const std::string& name, const std::string& key) {
    return absl::StrCat("name: ", name, "\nroute_configuration_name: foo_routes\non_demand: true\n",
                        "key:\n  fragments:\n    - string_key: ", key, "\n");
  };
  srdsUpdateWithYaml({lazy_scope("foo_scope", "x-foo-key"), lazy_scope("bar_scope", "x-bar-key")},
                     "1");
  ON_CALL(event_dispatcher_, post(_)).WillByDefault([](Event::PostCb cb) { cb(); });

  std::vector<Envoy::Config::OnDemandDiscoveryStatus> results;
  const auto request = [&](const std::string& key) {
    getScopedRdsProvider()->onDemandRdsUpdate(
        scope_key_builder_->computeScopeKey(
            TestRequestHeaderMapImpl{{"Addr", absl::StrCat("x-foo-key;", key)}}),
        event_dispatcher_,
        [&results](Envoy::Config::OnDemandDiscoveryStatus status) { results.push_back(status); });
  };

  request("x-foo-key");
  EXPECT_TRUE(results.empty());

  Protobuf::RepeatedPtrField<std::string> removed;
  *removed.Add() = "foo_routes";
  ASSERT_TRUE(rds_subscription_by_name_.contains("foo_routes"));
  EXPECT_OK(rds_subscription_by_name_["foo_routes"]->onConfigUpdate({}, removed, "2"));
  EXPECT_THAT(results, testing::ElementsAre(Envoy::Config::OnDemandDiscoveryStatus::Missing));
  EXPECT_EQ(1UL, active_scopes_.value());

  request("x-foo-key");
  request("x-bar-key");
  EXPECT_THAT(results, testing::ElementsAre(Envoy::Config::OnDemandDiscoveryStatus::Missing,
                                            Envoy::Config::OnDemandDiscoveryStatus::Missing,
                                            Envoy::Config::OnDemandDiscoveryStatus::Missing));

  // The table is created later and added on the subscription that was kept.
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      "name: foo_routes\nvirtual_hosts:\n- name: test\n  domains: [\"*\"]\n");
  const auto added = TestUtility::decodeResources({route_config});
  EXPECT_OK(rds_subscription_by_name_["foo_routes"]->onConfigUpdate(added.refvec_, {}, "3"));
  const auto table = [&]() {
    return getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
        scope_key_builder_->computeScopeKey(
            TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}));
  };
  ASSERT_NE(nullptr, table());
  EXPECT_EQ("foo_routes", table()->name());
  results.clear();
  request("x-foo-key");
  EXPECT_THAT(results, testing::ElementsAre(Envoy::Config::OnDemandDiscoveryStatus::Available));

  // Removing a table that arrived unloads it, guard or not.
  EXPECT_OK(rds_subscription_by_name_["foo_routes"]->onConfigUpdate({}, removed, "4"));
  server_factory_context_.dispatcher_.clearDeferredDeleteList();
  EXPECT_EQ(0UL, active_scopes_.value());
  EXPECT_THAT(table(), IsNull());
}

// Turning the guard off leaves the remembered answer in place: the subscription that was kept never
// asks for the table again.
TEST_F(ScopedRdsTest, OnDemandMissingRouteConfigIsAnsweredAfterTheGuardIsTurnedOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.srds_missing_route_config_cache", "true"}});
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  srdsUpdateWithYaml({"name: foo_scope\nroute_configuration_name: foo_routes\non_demand: true\n"
                      "key:\n  fragments:\n    - string_key: x-foo-key\n"},
                     "1");
  ON_CALL(event_dispatcher_, post(_)).WillByDefault([](Event::PostCb cb) { cb(); });
  std::vector<Envoy::Config::OnDemandDiscoveryStatus> results;
  const auto request = [&]() {
    getScopedRdsProvider()->onDemandRdsUpdate(
        scope_key_builder_->computeScopeKey(
            TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}),
        event_dispatcher_,
        [&results](Envoy::Config::OnDemandDiscoveryStatus status) { results.push_back(status); });
  };

  request();
  Protobuf::RepeatedPtrField<std::string> removed;
  *removed.Add() = "foo_routes";
  EXPECT_OK(rds_subscription_by_name_["foo_routes"]->onConfigUpdate({}, removed, "2"));

  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.srds_missing_route_config_cache", "false"}});
  request();
  EXPECT_THAT(results, testing::ElementsAre(Envoy::Config::OnDemandDiscoveryStatus::Missing,
                                            Envoy::Config::OnDemandDiscoveryStatus::Missing));
}

// A route filter config that keeps the route table using it warming until markAllReady().
class WarmingRouteFilterConfig : public Extensions::HttpFilters::Common::EmptyHttpFilterConfig {
public:
  struct EmptyRouteSpecificFilterConfig : public RouteSpecificFilterConfig {};

  WarmingRouteFilterConfig() : EmptyHttpFilterConfig("srds.test.warming_filter") {}

  absl::StatusOr<Http::FilterFactoryCb>
  createFilter(const std::string&, Server::Configuration::FactoryContext&) override {
    PANIC("not implemented");
  }
  ProtobufTypes::MessagePtr createEmptyRouteConfigProto() override {
    return std::make_unique<Protobuf::Timestamp>();
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Timestamp>();
  }
  std::set<std::string> configTypes() override { return {"google.protobuf.Timestamp"}; }
  absl::StatusOr<RouteSpecificFilterConfigConstSharedPtr>
  createHttpFilterRouteConfig(const Protobuf::Message&,
                              Server::Configuration::ServerFactoryContext&,
                              Server::Configuration::ExtraFactoryContext& extra_context) override {
    if (extra_context.init_manager.has_value()) {
      targets_.push_back(std::make_unique<Init::TargetImpl>("srds_test_warming_filter", []() {}));
      extra_context.init_manager->add(*targets_.back());
    }
    return std::make_shared<EmptyRouteSpecificFilterConfig>();
  }

  void markAllReady() {
    for (auto& target : targets_) {
      target->ready();
    }
  }

private:
  std::vector<std::unique_ptr<Init::TargetImpl>> targets_;
};

constexpr absl::string_view warming_route_config_tmpl = R"EOF(
      name: {}
      virtual_hosts:
      - name: test
        domains: ["*"]
        typed_per_filter_config:
          srds.test.warming_filter:
            "@type": type.googleapis.com/google.protobuf.Timestamp
            value: "1970-01-01T00:00:01Z"
)EOF";

// A table removed while it warms did arrive, so it is unloaded and the warm-up does not publish it.
TEST_F(ScopedRdsTest, OnDemandRouteConfigRemovedWhileWarmingIsUnloaded) {
  WarmingRouteFilterConfig warming_filter_factory;
  Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> registered_factory(
      warming_filter_factory);
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.srds_missing_route_config_cache", "true"}});
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  srdsUpdateWithYaml({"name: foo_scope\nroute_configuration_name: foo_routes\non_demand: true\n"
                      "key:\n  fragments:\n    - string_key: x-foo-key\n"},
                     "1");
  ON_CALL(event_dispatcher_, post(_)).WillByDefault([](Event::PostCb cb) { cb(); });
  std::vector<Envoy::Config::OnDemandDiscoveryStatus> results;
  const auto scope_key = [&]() {
    return scope_key_builder_->computeScopeKey(
        TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}});
  };
  getScopedRdsProvider()->onDemandRdsUpdate(
      scope_key(), event_dispatcher_,
      [&results](Envoy::Config::OnDemandDiscoveryStatus status) { results.push_back(status); });
  pushRdsConfig({"foo_routes"}, "1", warming_route_config_tmpl);
  EXPECT_TRUE(results.empty());

  Protobuf::RepeatedPtrField<std::string> removed;
  *removed.Add() = "foo_routes";
  EXPECT_OK(rds_subscription_by_name_["foo_routes"]->onConfigUpdate({}, removed, "2"));
  EXPECT_THAT(results, testing::ElementsAre(Envoy::Config::OnDemandDiscoveryStatus::Missing));
  EXPECT_EQ(0UL, active_scopes_.value());

  warming_filter_factory.markAllReady();
  server_factory_context_.dispatcher_.clearDeferredDeleteList();
  EXPECT_THAT(getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(scope_key()),
              IsNull());
}

// A table still warming on a subscription another scope holds will be published, so a request waits
// for it instead of being told it is missing.
TEST_F(ScopedRdsTest, OnDemandRequestWaitsForWarmingRouteConfigDespiteRemoval) {
  WarmingRouteFilterConfig warming_filter_factory;
  Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> registered_factory(
      warming_filter_factory);
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  srdsUpdateWithYaml({"name: eager_scope\nroute_configuration_name: foo_routes\n"
                      "key:\n  fragments:\n    - string_key: x-bar-key\n",
                      "name: foo_scope\nroute_configuration_name: foo_routes\non_demand: true\n"
                      "key:\n  fragments:\n    - string_key: x-foo-key\n"},
                     "1");
  ON_CALL(event_dispatcher_, post(_)).WillByDefault([](Event::PostCb cb) { cb(); });
  std::vector<Envoy::Config::OnDemandDiscoveryStatus> results;
  pushRdsConfig({"foo_routes"}, "1", warming_route_config_tmpl);
  Protobuf::RepeatedPtrField<std::string> removed;
  *removed.Add() = "foo_routes";
  EXPECT_OK(rds_subscription_by_name_["foo_routes"]->onConfigUpdate({}, removed, "2"));

  getScopedRdsProvider()->onDemandRdsUpdate(
      scope_key_builder_->computeScopeKey(
          TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}),
      event_dispatcher_,
      [&results](Envoy::Config::OnDemandDiscoveryStatus status) { results.push_back(status); });
  EXPECT_TRUE(results.empty());

  warming_filter_factory.markAllReady();
  EXPECT_THAT(results, testing::ElementsAre(Envoy::Config::OnDemandDiscoveryStatus::Available));
}

// With the guard off, an eager scope sharing the table still holds the subscription after the
// on-demand scope is unloaded.
TEST_F(ScopedRdsTest, OnDemandMissingRouteConfigSharedWithEagerScope) {
  setup();
  // The eager scope's table never arrives, so initialization never completes.
  context_init_manager_.initialize(init_watcher_);
  srdsUpdateWithYaml({"name: eager_scope\nroute_configuration_name: foo_routes\n"
                      "key:\n  fragments:\n    - string_key: x-bar-key\n",
                      "name: foo_scope\nroute_configuration_name: foo_routes\non_demand: true\n"
                      "key:\n  fragments:\n    - string_key: x-foo-key\n"},
                     "1");
  ON_CALL(event_dispatcher_, post(_)).WillByDefault([](Event::PostCb cb) { cb(); });
  std::vector<Envoy::Config::OnDemandDiscoveryStatus> results;
  const auto request = [&]() {
    getScopedRdsProvider()->onDemandRdsUpdate(
        scope_key_builder_->computeScopeKey(
            TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}),
        event_dispatcher_,
        [&results](Envoy::Config::OnDemandDiscoveryStatus status) { results.push_back(status); });
  };

  request();
  Protobuf::RepeatedPtrField<std::string> removed;
  *removed.Add() = "foo_routes";
  EXPECT_OK(rds_subscription_by_name_["foo_routes"]->onConfigUpdate({}, removed, "2"));
  server_factory_context_.dispatcher_.clearDeferredDeleteList();
  request();
  EXPECT_THAT(results, testing::ElementsAre(Envoy::Config::OnDemandDiscoveryStatus::Missing,
                                            Envoy::Config::OnDemandDiscoveryStatus::Missing));
}

// A scope updated (same name, different bytes) while a request is paused on it
// must not strand the request: the pending callback moves to the replacing
// helper and runs when its route table arrives.
TEST_F(ScopedRdsTest, OnDemandCallbackSurvivesScopeUpdate) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  const std::string lazy_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
on_demand: true
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  srdsUpdateWithYaml({lazy_resource}, "1");
  EXPECT_EQ(1UL, on_demand_scopes_.value());

  // A request pauses on the scope; the RDS subscription for foo_routes starts.
  bool resumed = false;
  ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(
      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}});
  getScopedRdsProvider()->onDemandRdsUpdate(
      std::move(scope_key), event_dispatcher_,
      [&resumed](Envoy::Config::OnDemandDiscoveryStatus status) {
        resumed = status == Envoy::Config::OnDemandDiscoveryStatus::Available;
      });
  EXPECT_FALSE(resumed);

  // The scope is updated before the route table arrives (here: a metadata-free
  // byte change via a second key fragment). This replaces the scope's RDS
  // provider helper.
  const std::string updated_lazy_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
on_demand: true
key:
  fragments:
    - string_key: x-foo-key
    - string_key: x-foo-key-2
)EOF";
  srdsUpdateWithYaml({updated_lazy_resource}, "2");
  EXPECT_EQ(1UL, all_scopes_.value());
  EXPECT_EQ(1UL, on_demand_scopes_.value());
  EXPECT_FALSE(resumed);

  // The route table arrives: the paused request resumes.
  EXPECT_CALL(event_dispatcher_, post(_)).WillOnce([](Event::PostCb cb) { cb(); });
  pushRdsConfig({"foo_routes"}, "111");
  EXPECT_TRUE(resumed);
}

// A scope updated to eager (on_demand: false) while a request is paused on it
// resumes the request as soon as the eager scope's route table arrives.
TEST_F(ScopedRdsTest, OnDemandCallbackSurvivesUpdateToEagerScope) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  const std::string lazy_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
on_demand: true
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  srdsUpdateWithYaml({lazy_resource}, "1");

  bool resumed = false;
  ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(
      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}});
  getScopedRdsProvider()->onDemandRdsUpdate(
      std::move(scope_key), event_dispatcher_,
      [&resumed](Envoy::Config::OnDemandDiscoveryStatus status) {
        resumed = status == Envoy::Config::OnDemandDiscoveryStatus::Available;
      });

  const std::string eager_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  srdsUpdateWithYaml({eager_resource}, "2");
  EXPECT_EQ(0UL, on_demand_scopes_.value());
  EXPECT_FALSE(resumed);

  EXPECT_CALL(event_dispatcher_, post(_)).WillOnce([](Event::PostCb cb) { cb(); });
  pushRdsConfig({"foo_routes"}, "111");
  EXPECT_TRUE(resumed);
}

// A scope removed while a request is paused on it resumes the request, which
// then finds no scope.
TEST_F(ScopedRdsTest, OnDemandCallbackRunsOnScopeRemoval) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  const std::string lazy_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
on_demand: true
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  srdsUpdateWithYaml({lazy_resource}, "1");

  bool resumed = false;
  ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(
      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}});
  getScopedRdsProvider()->onDemandRdsUpdate(
      std::move(scope_key), event_dispatcher_,
      [&resumed](Envoy::Config::OnDemandDiscoveryStatus status) {
        resumed = status == Envoy::Config::OnDemandDiscoveryStatus::Available;
      });
  EXPECT_FALSE(resumed);

  // Removing the scope destroys its helper, which resumes the request instead
  // of dropping it.
  EXPECT_CALL(event_dispatcher_, post(_)).WillOnce([](Event::PostCb cb) { cb(); });
  EXPECT_OK(srds_subscription_->onConfigUpdate({}, "2"));
  EXPECT_EQ(0UL, all_scopes_.value());
  EXPECT_TRUE(resumed);
}

// During server shutdown, ListenerManagerImpl destroys workers (and their
// dispatchers) before active listeners (and their ScopedRdsConfigSubscription).
// Destroying the subscription with leftover on-demand callbacks must not post
// to already-destroyed worker dispatchers.
TEST_F(ScopedRdsTest, OnDemandCallbackNotRunOnSubscriptionDestruction) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  const std::string eager_resource = R"EOF(
name: eager_scope
route_configuration_name: eager_routes
key:
  fragments:
    - string_key: x-eager-key
)EOF";
  const std::string lazy_resource = R"EOF(
name: lazy_scope
route_configuration_name: lazy_routes
on_demand: true
key:
  fragments:
    - string_key: x-lazy-key
)EOF";
  srdsUpdateWithYaml({eager_resource, lazy_resource}, "1");

  auto worker_dispatcher = std::make_unique<NiceMock<Event::MockDispatcher>>();
  bool resumed = false;
  getScopedRdsProvider()->onDemandRdsUpdate(
      scope_key_builder_->computeScopeKey(
          TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-eager-key"}}),
      *worker_dispatcher, [&resumed](Envoy::Config::OnDemandDiscoveryStatus status) {
        resumed = status == Envoy::Config::OnDemandDiscoveryStatus::Available;
      });
  getScopedRdsProvider()->onDemandRdsUpdate(
      scope_key_builder_->computeScopeKey(
          TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-lazy-key"}}),
      *worker_dispatcher, [&resumed](Envoy::Config::OnDemandDiscoveryStatus status) {
        resumed = status == Envoy::Config::OnDemandDiscoveryStatus::Available;
      });
  EXPECT_FALSE(resumed);

  // Simulate ListenerManagerImpl teardown order: worker dispatchers are
  // destroyed before the listener's ScopedRdsConfigSubscription. Even without
  // global threading shutdown, destroying the subscription must drop leftover
  // callbacks rather than posting to dead worker dispatchers.
  worker_dispatcher.reset();
  provider_.reset();
  EXPECT_FALSE(resumed);
}

// Even if a scope helper is destroyed outside subscription teardown after
// global threading shutdown, it must not post to dead worker dispatchers.
TEST_F(ScopedRdsTest, OnDemandCallbackNotRunOnScopeRemovalAfterShutdown) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  const std::string lazy_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
on_demand: true
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  srdsUpdateWithYaml({lazy_resource}, "1");

  auto worker_dispatcher = std::make_unique<NiceMock<Event::MockDispatcher>>();
  bool resumed = false;
  getScopedRdsProvider()->onDemandRdsUpdate(
      scope_key_builder_->computeScopeKey(
          TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}),
      *worker_dispatcher, [&resumed](Envoy::Config::OnDemandDiscoveryStatus status) {
        resumed = status == Envoy::Config::OnDemandDiscoveryStatus::Available;
      });
  EXPECT_FALSE(resumed);

  server_factory_context_.thread_local_.shutdownGlobalThreading();
  worker_dispatcher.reset();
  // A late on-demand update arriving after global threading shutdown must also
  // be dropped without posting back to a worker dispatcher.
  EXPECT_CALL(event_dispatcher_, post(_)).Times(0);
  getScopedRdsProvider()->onDemandRdsUpdate(
      scope_key_builder_->computeScopeKey(
          TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}),
      event_dispatcher_, [&resumed](Envoy::Config::OnDemandDiscoveryStatus status) {
        resumed = status == Envoy::Config::OnDemandDiscoveryStatus::Available;
      });
  EXPECT_OK(srds_subscription_->onConfigUpdate({}, "2"));
  EXPECT_EQ(0UL, all_scopes_.value());
  EXPECT_FALSE(resumed);
}

// Similarly, an RDS route configuration removal after global threading shutdown
// must not post to dead worker dispatchers.
TEST_F(ScopedRdsTest, OnDemandRouteConfigRemovalDoesNotRunCallbacksAfterShutdown) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  const std::string lazy_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
on_demand: true
key:
  fragments:
    - string_key: x-foo-key
)EOF";
  srdsUpdateWithYaml({lazy_resource}, "1");

  auto worker_dispatcher = std::make_unique<NiceMock<Event::MockDispatcher>>();
  bool resumed = false;
  getScopedRdsProvider()->onDemandRdsUpdate(
      scope_key_builder_->computeScopeKey(
          TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}}),
      *worker_dispatcher, [&resumed](Envoy::Config::OnDemandDiscoveryStatus status) {
        resumed = status == Envoy::Config::OnDemandDiscoveryStatus::Available;
      });
  EXPECT_FALSE(resumed);

  server_factory_context_.thread_local_.shutdownGlobalThreading();
  worker_dispatcher.reset();
  Protobuf::RepeatedPtrField<std::string> removed;
  *removed.Add() = "foo_routes";
  ASSERT_TRUE(rds_subscription_by_name_.contains("foo_routes"));
  EXPECT_OK(rds_subscription_by_name_["foo_routes"]->onConfigUpdate({}, removed, "2"));
  server_factory_context_.dispatcher_.clearDeferredDeleteList();
  EXPECT_FALSE(resumed);
}

TEST_F(ScopedRdsTest, DanglingSubscriptionOnDemandUpdate) {
  setup();
  Http::RouteConfigUpdatedCallback route_config_updated_cb =
      [](Envoy::Config::OnDemandDiscoveryStatus) {};
  Event::PostCb temp_post_cb;
  EXPECT_CALL(server_factory_context_.dispatcher_, post(_))
      .WillOnce([&temp_post_cb](Event::PostCb cb) { temp_post_cb = std::move(cb); });
  std::shared_ptr<ScopeKey> scope_key = scope_key_builder_->computeScopeKey(
      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}});
  getScopedRdsProvider()->onDemandRdsUpdate(scope_key, event_dispatcher_,
                                            std::move(route_config_updated_cb));
  // Destroy the scoped_rds subscription by destroying its only config provider.
  provider_.reset();
  EXPECT_CALL(event_dispatcher_, post(_));
  temp_post_cb();
}

// Delete the on demand scope before on demand update in main thread.
TEST_F(ScopedRdsTest, OnDemandScopeDeleted) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);
  // On demand scope should be loaded lazily.
  const std::string lazy_resource = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
on_demand: true
key:
  fragments:
    - string_key: x-foo-key
)EOF";

  srdsUpdateWithYaml({lazy_resource}, "1");
  EXPECT_EQ(0UL, active_scopes_.value());
  EXPECT_EQ(1UL, on_demand_scopes_.value());
  // All the on demand updated callbacks will be executed when the route table comes.
  {
    ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(
        TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}});
    Http::RouteConfigUpdatedCallback route_config_updated_cb =
        [](Envoy::Config::OnDemandDiscoveryStatus status) {
          const bool scope_exist = status == Envoy::Config::OnDemandDiscoveryStatus::Available;
          EXPECT_TRUE(scope_exist);
        };
    getScopedRdsProvider()->onDemandRdsUpdate(std::move(scope_key), event_dispatcher_,
                                              std::move(route_config_updated_cb));
  }
  // After on demand request, push rds update, the callbacks will be executed.
  EXPECT_CALL(event_dispatcher_, post(_));
  pushRdsConfig({"foo_routes"}, "111");

  ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(
      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-foo-key"}});
  // Delete the scope route.
  EXPECT_OK(srds_subscription_->onConfigUpdate({}, "2"));
  EXPECT_EQ(0UL, all_scopes_.value());
  EXPECT_CALL(event_dispatcher_, post(_));
  // Scope no longer exists after srds update.
  Http::RouteConfigUpdatedCallback route_config_updated_cb =
      [](Envoy::Config::OnDemandDiscoveryStatus status) {
        const bool scope_exist = status == Envoy::Config::OnDemandDiscoveryStatus::Available;
        EXPECT_FALSE(scope_exist);
      };
  getScopedRdsProvider()->onDemandRdsUpdate(std::move(scope_key), event_dispatcher_,
                                            std::move(route_config_updated_cb));
}

TEST_F(ScopedRdsTest, OnScopeKeyBuilderUpdate) {
  setup();

  // update scope_key_builder separator to ,
  const std::string hcm_config = R"EOF(
name: foo_scoped_routes
scope_key_builder:
  fragments:
    - header_value_extractor:
        name: Addr
        element:
          key: x-foo-key
          separator: ","
)EOF";
  envoy::extensions::filters::network::http_connection_manager::v3::ScopedRoutes
      scoped_routes_config;
  TestUtility::loadFromYaml(hcm_config, scoped_routes_config);
  auto scope_key_builder_config = scoped_routes_config.scope_key_builder();
  scope_key_builder_ = std::make_unique<ScopeKeyBuilderImpl>(std::move(scope_key_builder_config));
  provider_ = config_provider_manager_->createXdsConfigProvider(
      scoped_routes_config.scoped_rds(), server_factory_context_, context_init_manager_, "foo.",
      ScopedRoutesConfigProviderManagerOptArg(scoped_routes_config.name(),
                                              scoped_routes_config.rds_config_source(),
                                              context_init_manager_));
  srds_subscription_ = server_factory_context_.cluster_manager_.subscription_factory_.callbacks_;

  const std::string config_yaml = R"EOF(
name: foo_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF";
  const auto resource = parseScopedRouteConfigurationFromYaml(config_yaml);
  init_watcher_.expectReady(); // Only the SRDS parent_init_target_.
  context_init_manager_.initialize(init_watcher_);
  const auto decoded_resources = TestUtility::decodeResources({resource});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_resources.refvec_, "1"));

  pushRdsConfig({"foo_routes"}, "111");

  auto config = getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
      scope_key_builder_->computeScopeKey(
          TestRequestHeaderMapImpl{{"Addr", "x-foo-key,x-bar-key"}}));
  ASSERT_THAT(config, Not(IsNull()));
  EXPECT_EQ(config->name(), "foo_routes");
}

// Verify that on-demand update for a scope with inline route_configuration (no RDS provider)
// does not crash and returns false to the callback. This guards against the case where a scope
// exists in scope_name_by_hash_ but not in route_provider_by_scope_ because it uses an inline
// route_configuration instead of route_configuration_name.
TEST_F(ScopedRdsTest, OnDemandUpdateInlineScopeDoesNotCrash) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);

  // Initialize cluster so the inline route_configuration validation passes.
  server_factory_context_.cluster_manager_.initializeClusters({"some_cluster"}, {});

  // Create a scope with inline route_configuration (no route_configuration_name).
  // This scope will be in scope_name_by_hash_ but NOT in route_provider_by_scope_.
  const std::string inline_scope_resource = R"EOF(
name: inline_scope
route_configuration:
  name: inline_routes
  virtual_hosts:
    - name: default
      domains: ["*"]
      routes:
        - match: { prefix: "/known" }
          route: { cluster: some_cluster }
key:
  fragments:
    - string_key: x-inline-key
)EOF";

  srdsUpdateWithYaml({inline_scope_resource}, "1");
  EXPECT_EQ(1UL, all_scopes_.value());
  // Inline scopes don't increment active_scopes_ (that counter tracks RDS-backed scopes).
  EXPECT_EQ(0UL, active_scopes_.value());

  // The inline scope's route config should be available.
  auto route_config = getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
      scope_key_builder_->computeScopeKey(
          TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-inline-key"}}));
  ASSERT_THAT(route_config, Not(IsNull()));
  EXPECT_EQ(route_config->name(), "inline_routes");

  // Now simulate an on-demand update for this inline scope.
  // Before the fix, this would crash because operator[] on route_provider_by_scope_
  // would insert a null unique_ptr and then dereference it.
  ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(
      TestRequestHeaderMapImpl{{"Addr", "x-foo-key;x-inline-key"}});

  Event::PostCb main_thread_post_cb;
  EXPECT_CALL(server_factory_context_.dispatcher_, post(_))
      .WillOnce([&main_thread_post_cb](Event::PostCb cb) { main_thread_post_cb = std::move(cb); });

  bool callback_called = false;
  bool callback_value = true; // Initialize to true to verify it gets set to false.
  Http::RouteConfigUpdatedCallback route_config_updated_cb =
      [&](Envoy::Config::OnDemandDiscoveryStatus status) {
        const bool result = status == Envoy::Config::OnDemandDiscoveryStatus::Available;
        callback_called = true;
        callback_value = result;
      };

  getScopedRdsProvider()->onDemandRdsUpdate(std::move(scope_key), event_dispatcher_,
                                            std::move(route_config_updated_cb));

  // Execute the posted callback on the main thread (simulates dispatcher).
  EXPECT_CALL(event_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) { cb(); });
  main_thread_post_cb();

  // The callback should have been invoked with false (no RDS provider for inline scope).
  EXPECT_TRUE(callback_called);
  EXPECT_FALSE(callback_value);
}

// Verify capacity pre-reservation across initial empty-map loads, incremental net-new scope
// additions, inline-to-RDS / RDS-to-inline transitions (where net_new_scopes == 0 while
// net_new_rds_scopes > 0), and in-place RDS updates (where both counts are 0).
TEST_F(ScopedRdsTest, PreReservesCapacityAcrossInitialAndInPlaceUpdates) {
  server_factory_context_.cluster_manager_.initializeClusters({"baz"}, {});
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);

  // 1. Initial load with one RDS scope and one inline scope into empty maps.
  const auto scope1_rds = parseScopedRouteConfigurationFromYaml(R"EOF(
name: foo_scope1
route_configuration_name: shared_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF");
  const auto scope2_inline = parseScopedRouteConfigurationFromYaml(R"EOF(
name: foo_scope2
route_configuration:
  name: inline_routes_2
  virtual_hosts:
    - name: inline_vhost
      domains: ["*"]
      routes:
        - match: { prefix: "/" }
          route: { cluster: baz }
key:
  fragments:
    - string_key: x-bar-key
)EOF");
  const auto decoded_initial = TestUtility::decodeResources({scope1_rds, scope2_inline});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_initial.refvec_, {}, "1"));
  pushRdsConfig({"shared_routes"}, "111");
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_EQ(1UL, active_scopes_.value());

  // 2. Incremental addition of a net-new RDS scope into non-empty maps.
  const auto scope3_rds = parseScopedRouteConfigurationFromYaml(R"EOF(
name: foo_scope3
route_configuration_name: shared_routes
key:
  fragments:
    - string_key: x-baz-key
)EOF");
  const auto decoded_incremental = TestUtility::decodeResources({scope3_rds});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_incremental.refvec_, {}, "2"));
  EXPECT_EQ(3UL, all_scopes_.value());
  EXPECT_EQ(2UL, active_scopes_.value());

  // 3. Transition foo_scope1 from RDS to inline and foo_scope2 from inline to RDS in the same
  // batch (net_new_scopes == 0, net_new_rds_scopes == 1).
  const auto scope1_inline = parseScopedRouteConfigurationFromYaml(R"EOF(
name: foo_scope1
route_configuration:
  name: inline_routes_1
  virtual_hosts:
    - name: inline_vhost
      domains: ["*"]
      routes:
        - match: { prefix: "/" }
          route: { cluster: baz }
key:
  fragments:
    - string_key: x-foo-key
)EOF");
  const auto scope2_rds = parseScopedRouteConfigurationFromYaml(R"EOF(
name: foo_scope2
route_configuration_name: shared_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF");
  const auto decoded_transition = TestUtility::decodeResources({scope1_inline, scope2_rds});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_transition.refvec_, {}, "3"));
  EXPECT_EQ(3UL, all_scopes_.value());
  EXPECT_EQ(2UL, active_scopes_.value());

  auto worker_route_config = [this](absl::string_view key) {
    return getScopedRdsProvider()->config<ScopedConfigImpl>()->getRouteConfig(
        scope_key_builder_->computeScopeKey(
            TestRequestHeaderMapImpl{{"Addr", absl::StrCat("x-foo-key;", key)}}));
  };
  ASSERT_THAT(worker_route_config("x-foo-key"), Not(IsNull()));
  EXPECT_EQ(worker_route_config("x-foo-key")->name(), "inline_routes_1");
  ASSERT_THAT(worker_route_config("x-bar-key"), Not(IsNull()));
  EXPECT_EQ(worker_route_config("x-bar-key")->name(), "shared_routes");

  // 4. In-place RDS update of foo_scope2 and foo_scope3 (net_new_scopes == 0,
  // net_new_rds_scopes == 0).
  const auto scope2_rds_v2 = parseScopedRouteConfigurationFromYaml(R"EOF(
name: foo_scope2
route_configuration_name: other_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF");
  const auto scope3_rds_v2 = parseScopedRouteConfigurationFromYaml(R"EOF(
name: foo_scope3
route_configuration_name: other_routes
key:
  fragments:
    - string_key: x-baz-key
)EOF");
  const auto decoded_inplace = TestUtility::decodeResources({scope2_rds_v2, scope3_rds_v2});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_inplace.refvec_, {}, "4"));
  pushRdsConfig({"other_routes"}, "222");
  ASSERT_THAT(worker_route_config("x-bar-key"), Not(IsNull()));
  EXPECT_EQ(worker_route_config("x-bar-key")->name(), "other_routes");
  ASSERT_THAT(worker_route_config("x-baz-key"), Not(IsNull()));
  EXPECT_EQ(worker_route_config("x-baz-key")->name(), "other_routes");
}

// Verify conflict detection for duplicate scope names within a batch, intra-batch key conflicts,
// key conflicts with untouched existing scopes, key replacement when the previous owner is
// removed, and retained-scope filtering during state-of-the-world updates.
TEST_F(ScopedRdsTest, ConflictDetectionAndRetainedScopeCleanup) {
  setup();
  init_watcher_.expectReady();
  context_init_manager_.initialize(init_watcher_);

  const auto resource_1 = parseScopedRouteConfigurationFromYaml(R"EOF(
name: foo_scope1
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF");
  const auto resource_2 = parseScopedRouteConfigurationFromYaml(R"EOF(
name: foo_scope2
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-bar-key
)EOF");
  const auto decoded_initial = TestUtility::decodeResources({resource_1, resource_2});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_initial.refvec_, {}, "1"));
  pushRdsConfig({"foo_routes"}, "111");
  EXPECT_EQ(2UL, all_scopes_.value());

  // 1. Duplicate scope name in the same batch.
  const auto dup_name_a = parseScopedRouteConfigurationFromYaml(R"EOF(
name: dup_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-key-a
)EOF");
  const auto dup_name_b = parseScopedRouteConfigurationFromYaml(R"EOF(
name: dup_scope
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-key-b
)EOF");
  const auto decoded_dup_name = TestUtility::decodeResources({dup_name_a, dup_name_b});
  EXPECT_EQ(srds_subscription_->onConfigUpdate(decoded_dup_name.refvec_, {}, "2").message(),
            "Error adding/updating scoped route(s): duplicate scoped route configuration "
            "'dup_scope' found");

  // 2. Intra-batch key conflict between two newly added scopes.
  const auto batch_key_a = parseScopedRouteConfigurationFromYaml(R"EOF(
name: batch_scope1
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-shared-key
)EOF");
  const auto batch_key_b = parseScopedRouteConfigurationFromYaml(R"EOF(
name: batch_scope2
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-shared-key
)EOF");
  const auto decoded_batch_key = TestUtility::decodeResources({batch_key_a, batch_key_b});
  EXPECT_EQ(srds_subscription_->onConfigUpdate(decoded_batch_key.refvec_, {}, "3").message(),
            "Error adding/updating scoped route(s): scope key conflict found, first scope is "
            "'batch_scope1', second scope is 'batch_scope2'");

  // 3. Key conflict with an existing untouched scope (foo_scope1).
  const auto existing_key_conflict = parseScopedRouteConfigurationFromYaml(R"EOF(
name: conflict_with_existing
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF");
  const auto decoded_existing_conflict = TestUtility::decodeResources({existing_key_conflict});
  EXPECT_EQ(
      srds_subscription_->onConfigUpdate(decoded_existing_conflict.refvec_, {}, "4").message(),
      "Error adding/updating scoped route(s): scope key conflict found, first scope is "
      "'foo_scope1', second scope is 'conflict_with_existing'");

  // 4. Replacing foo_scope1's key with a new scope while removing foo_scope1 in the same batch,
  // and retaining foo_scope2 via SotW update.
  const auto replacement_scope = parseScopedRouteConfigurationFromYaml(R"EOF(
name: foo_scope1_v2
route_configuration_name: foo_routes
key:
  fragments:
    - string_key: x-foo-key
)EOF");
  const auto decoded_sotw = TestUtility::decodeResources({replacement_scope, resource_2});
  EXPECT_OK(srds_subscription_->onConfigUpdate(decoded_sotw.refvec_, "5"));
  EXPECT_EQ(2UL, all_scopes_.value());
  EXPECT_THAT(getScopedRouteMap(), UnorderedElementsAre(Key("foo_scope1_v2"), Key("foo_scope2")));
}

} // namespace
} // namespace Router
} // namespace Envoy

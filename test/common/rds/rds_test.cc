#include <algorithm>
#include <chrono>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "envoy/admin/v3/config_dump_shared.pb.h"
#include "envoy/admin/v3/config_dump_shared.pb.validate.h"
#include "envoy/config/route/v3/route.pb.h"
#include "envoy/config/route/v3/route.pb.validate.h"
#include "envoy/extensions/filters/network/thrift_proxy/v3/route.pb.h"
#include "envoy/extensions/filters/network/thrift_proxy/v3/route.pb.validate.h"
#include "envoy/extensions/filters/network/thrift_proxy/v3/thrift_proxy.pb.h"
#include "envoy/service/discovery/v3/discovery.pb.h"
#include "envoy/stats/scope.h"

#include "source/common/common/base64.h"
#include "source/common/common/hash.h"
#include "source/common/config/opaque_resource_decoder_impl.h"
#include "source/common/config/worker_config_update_notifier_impl.h"
#include "source/common/init/manager_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/common/rds/common/route_config_provider_manager_impl.h"
#include "source/common/rds/rds_route_config_provider_impl.h"
#include "source/common/rds/rds_route_config_subscription.h"
#include "source/common/rds/route_config_provider_manager.h"
#include "source/common/rds/route_config_update_receiver_impl.h"
#include "source/common/rds/static_route_config_provider_impl.h"

#include "test/mocks/init/mocks.h"
#include "test/mocks/protobuf/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/logging.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::ReturnRef;

namespace Envoy {
namespace Rds {
namespace {

class RdsTestBase : public testing::Test {
public:
  RdsTestBase() {
    ON_CALL(server_factory_context_, scope()).WillByDefault(ReturnRef(*scope_.rootScope()));
    ON_CALL(server_factory_context_, messageValidationContext())
        .WillByDefault(ReturnRef(validation_context_));
  }

  ~RdsTestBase() override { server_factory_context_.thread_local_.shutdownThread(); }

  Event::SimulatedTimeSystem& timeSystem() { return time_system_; }

  Event::SimulatedTimeSystem time_system_;
  NiceMock<ProtobufMessage::MockValidationContext> validation_context_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;
  NiceMock<Stats::MockIsolatedStatsStore> scope_;
  Init::ManagerImpl init_manager_{"test route config"};
};

class TestConfig : public Config {
public:
  TestConfig() = default;
  TestConfig(const envoy::config::route::v3::RouteConfiguration& rc,
             Server::Configuration::ServerFactoryContext&, bool)
      : rc_(rc) {}
  const std::string* route(const std::string& name) const {
    for (const auto& virtual_host_config : rc_.virtual_hosts()) {
      if (virtual_host_config.name() == name) {
        return &virtual_host_config.name();
      }
    }
    return nullptr;
  }

private:
  envoy::config::route::v3::RouteConfiguration rc_;
};

class RdsConfigUpdateReceiverTest : public RdsTestBase {
public:
  void setup() {
    config_update_ = std::make_unique<RouteConfigUpdateReceiverImpl>(config_traits_, proto_traits_,
                                                                     server_factory_context_);
  }

  const std::string* route(const std::string& path) {
    return std::static_pointer_cast<const TestConfig>(config_update_->parsedConfiguration())
        ->route(path);
  }

  Common::ProtoTraitsImpl<envoy::config::route::v3::RouteConfiguration, 1> proto_traits_;
  Common::ConfigTraitsImpl<envoy::config::route::v3::RouteConfiguration, TestConfig, TestConfig>
      config_traits_;
  RouteConfigUpdatePtr config_update_;
};

TEST_F(RdsConfigUpdateReceiverTest, OnRdsUpdate) {
  setup();

  EXPECT_TRUE(config_update_->parsedConfiguration());
  EXPECT_EQ(nullptr, route("foo"));
  EXPECT_FALSE(config_update_->configInfo().has_value());

  const std::string response1_json = R"EOF(
{
  "name": "foo_route_config",
  "virtual_hosts": null
}
)EOF";
  auto response1 =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(response1_json);

  SystemTime time1(std::chrono::milliseconds(1234567891234));
  timeSystem().setSystemTime(time1);

  EXPECT_OK(config_update_->onRdsUpdate(response1, "1"));
  EXPECT_EQ(nullptr, route("foo"));
  EXPECT_TRUE(config_update_->configInfo().has_value());
  EXPECT_EQ("1", config_update_->configInfo().value().version_);
  EXPECT_EQ(time1, config_update_->lastUpdated());

  EXPECT_OK(config_update_->onRdsUpdate(response1, "2"));
  EXPECT_EQ(nullptr, route("foo"));
  EXPECT_EQ("1", config_update_->configInfo().value().version_);

  std::shared_ptr<const Config> config = config_update_->parsedConfiguration();
  EXPECT_EQ(2, config.use_count());

  const std::string response2_json = R"EOF(
{
  "name": "foo_route_config",
  "virtual_hosts": [
    {
      "name": "foo",
      "domains": [
        "*"
      ],
    }
  ]
}
  )EOF";

  auto response2 =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(response2_json);

  SystemTime time2(std::chrono::milliseconds(1234567891235));
  timeSystem().setSystemTime(time2);

  EXPECT_OK(config_update_->onRdsUpdate(response2, "2"));
  EXPECT_EQ("foo", *route("foo"));
  EXPECT_TRUE(config_update_->configInfo().has_value());
  EXPECT_EQ("2", config_update_->configInfo().value().version_);
  EXPECT_EQ(time2, config_update_->lastUpdated());
  EXPECT_EQ(MessageUtil::serializeDeterministically(response2),
            config_update_->configInfo().value().config_.value());
  envoy::config::route::v3::RouteConfiguration unpacked_response2;
  EXPECT_OK(
      MessageUtil::unpackTo(config_update_->configInfo().value().config_, unpacked_response2));
  EXPECT_TRUE(TestUtility::protoEqual(response2, unpacked_response2));

  EXPECT_EQ(1, config.use_count());
}

TEST_F(RdsConfigUpdateReceiverTest, OnRdsUpdateWithReuseSerializedGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.rds_reuse_serialized_route_config", "false"}});
  setup();

  const std::string response_json = R"EOF(
{
  "name": "foo_route_config",
  "virtual_hosts": [
    {
      "name": "foo",
      "domains": ["*"]
    }
  ]
}
)EOF";
  auto response =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(response_json);

  EXPECT_OK(config_update_->onRdsUpdate(response, "1"));
  EXPECT_EQ("foo", *route("foo"));
  ASSERT_TRUE(config_update_->configInfo().has_value());
  EXPECT_EQ("1", config_update_->configInfo().value().version_);
  envoy::config::route::v3::RouteConfiguration unpacked;
  EXPECT_OK(MessageUtil::unpackTo(config_update_->configInfo().value().config_, unpacked));
  EXPECT_TRUE(TestUtility::protoEqual(response, unpacked));
}

TEST_F(RdsConfigUpdateReceiverTest, EmptyRouteConfig) {
  setup();

  envoy::config::route::v3::RouteConfiguration empty_config;
  SystemTime time1(std::chrono::milliseconds(1234567891234));
  timeSystem().setSystemTime(time1);

  EXPECT_OK(config_update_->onRdsUpdate(empty_config, "empty_version"));
  EXPECT_TRUE(config_update_->configInfo().has_value());
  EXPECT_EQ("", config_update_->configInfo().value().name_);
  EXPECT_EQ("empty_version", config_update_->configInfo().value().version_);
  Protobuf::Any expected_any;
  MessageUtil::packFrom(expected_any, empty_config);
  EXPECT_TRUE(TestUtility::protoEqual(expected_any, config_update_->configInfo().value().config_));
  EXPECT_EQ(time1, config_update_->lastUpdated());
}

// An update that only serializes an Any payload differently should not change the configuration.
TEST_F(RdsConfigUpdateReceiverTest, OnRdsUpdateWithReserializedAnyIsNoop) {
  setup();

  envoy::config::route::v3::RouteConfiguration route_config;
  route_config.set_name("foo_route_config");
  // The same struct with its two fields serialized in two orders.
  Protobuf::Any& any = (*route_config.mutable_metadata()->mutable_typed_filter_metadata())["foo"];
  any.set_type_url("type.googleapis.com/google.protobuf.Struct");
  any.set_value(Base64::decode("CgsKA2NkZRIEGgJpagoLCgJhYhIFGgNmZ2g="));

  const auto& receiver = dynamic_cast<const RouteConfigUpdateReceiverImpl&>(*config_update_);

  EXPECT_OK(config_update_->onRdsUpdate(route_config, "1"));
  EXPECT_EQ("1", config_update_->configInfo().value().version_);
  const uint64_t config_hash = config_update_->configHash();
  EXPECT_EQ(HashUtil::xxHash64(MessageUtil::serializeDeterministically(route_config)),
            receiver.serializedConfigHashForTest());

  any.set_value(Base64::decode("CgsKAmFiEgUaA2ZnaAoLCgNjZGUSBBoCaWo="));
  EXPECT_OK(config_update_->onRdsUpdate(route_config, "2"));
  EXPECT_EQ("1", config_update_->configInfo().value().version_);
  EXPECT_EQ(config_hash, config_update_->configHash());
  // The receiver keeps the new bytes, so that the next push of them skips MessageUtil::hash().
  EXPECT_EQ(HashUtil::xxHash64(MessageUtil::serializeDeterministically(route_config)),
            receiver.serializedConfigHashForTest());

  // A changed route configuration still applies.
  route_config.add_internal_only_headers("x-foo");
  EXPECT_OK(config_update_->onRdsUpdate(route_config, "3"));
  EXPECT_EQ("3", config_update_->configInfo().value().version_);
  EXPECT_NE(config_hash, config_update_->configHash());
}

class RdsConfigProviderManagerTest : public RdsTestBase {
public:
  RdsConfigProviderManagerTest() : manager_(server_factory_context_.admin_) {}

  RouteConfigProviderSharedPtr createDynamic() {
    envoy::extensions::filters::network::thrift_proxy::v3::Trds rds;
    rds.mutable_config_source()->set_path("dummy");
    rds.set_route_config_name("test_route");
    return manager_.createRdsRouteConfigProvider(rds, server_factory_context_, "test_listener.",
                                                 outer_init_manager_);
  }

  RouteConfigProviderSharedPtr createStatic() {
    envoy::config::route::v3::RouteConfiguration route_config;
    TestUtility::loadFromYaml(R"EOF(
name: foo
virtual_hosts: null
)EOF",
                              route_config);
    return manager_.createStaticRouteConfigProvider(route_config, server_factory_context_,
                                                    init_manager_);
  }

  template <class RouteConfiguration = envoy::config::route::v3::RouteConfiguration>
  void setConfigToDynamicProvider(const std::string& response_json) {
    auto response =
        TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(response_json);
    const auto decoded_resources = TestUtility::decodeResources<RouteConfiguration>(response);
    THROW_IF_NOT_OK(
        server_factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
            decoded_resources.refvec_, response.version_info()));
  }

  NiceMock<Init::MockManager> outer_init_manager_;
  Common::RouteConfigProviderManagerImpl<
      envoy::extensions::filters::network::thrift_proxy::v3::Trds,
      envoy::config::route::v3::RouteConfiguration, 1, TestConfig, TestConfig>
      manager_;
};

TEST_F(RdsConfigProviderManagerTest, ProviderAddErase) {
  Matchers::UniversalStringMatcher universal_name_matcher;
  auto config_tracker_callback =
      server_factory_context_.admin_.config_tracker_.config_tracker_callbacks_["trds_routes"];

  timeSystem().setSystemTime(std::chrono::milliseconds(1234567891234));

  auto message_ptr = config_tracker_callback(universal_name_matcher);
  const auto& dump1 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::RoutesConfigDump&>(*message_ptr);
  EXPECT_EQ(0, dump1.dynamic_route_configs().size());
  EXPECT_EQ(0, dump1.static_route_configs().size());

  RouteConfigProviderSharedPtr static_provider = createStatic();
  RouteConfigProviderSharedPtr dynamic_provider = createDynamic();
  setConfigToDynamicProvider<>(R"EOF(
version_info: "1"
resources:
  - "@type": type.googleapis.com/envoy.config.route.v3.RouteConfiguration
    name: test_route
    virtual_hosts: null
)EOF");

  message_ptr = config_tracker_callback(universal_name_matcher);
  const auto& dump2 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::RoutesConfigDump&>(*message_ptr);
  EXPECT_EQ(1, dump2.dynamic_route_configs().size());
  EXPECT_EQ(1, dump2.static_route_configs().size());

  envoy::admin::v3::RoutesConfigDump expected_dump;
  TestUtility::loadFromYaml(R"EOF(
static_route_configs:
  - route_config:
      "@type": type.googleapis.com/envoy.config.route.v3.RouteConfiguration
      name: foo
    last_updated:
      seconds: 1234567891
      nanos: 234000000
dynamic_route_configs:
  - version_info: "1"
    route_config:
      "@type": type.googleapis.com/envoy.config.route.v3.RouteConfiguration
      name: test_route
    last_updated:
      seconds: 1234567891
      nanos: 234000000
)EOF",
                            expected_dump);
  EXPECT_EQ(expected_dump.DebugString(), dump2.DebugString());

  EXPECT_EQ(1UL, scope_.counter("test_listener.trds.test_route.config_reload").value());

  static_provider.reset();
  message_ptr = config_tracker_callback(universal_name_matcher);
  const auto& dump3 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::RoutesConfigDump&>(*message_ptr);
  EXPECT_EQ(1, dump3.dynamic_route_configs().size());
  EXPECT_EQ(0, dump3.static_route_configs().size());

  dynamic_provider.reset();
  message_ptr = config_tracker_callback(universal_name_matcher);
  const auto& dump4 =
      TestUtility::downcastAndValidate<const envoy::admin::v3::RoutesConfigDump&>(*message_ptr);
  EXPECT_EQ(0, dump4.dynamic_route_configs().size());
  EXPECT_EQ(0, dump4.static_route_configs().size());
}

TEST_F(RdsConfigProviderManagerTest, FailureInvalidResourceType) {
  RouteConfigProviderSharedPtr dynamic_provider = createDynamic();

  const std::string wrong_name = R"EOF(
version_info: "1"
resources:
  - "@type": type.googleapis.com/envoy.config.route.v3.RouteConfiguration
    name: not_test_route
    virtual_hosts: null
)EOF";
  EXPECT_THROW_WITH_MESSAGE(setConfigToDynamicProvider<>(wrong_name), EnvoyException,
                            "Unexpected TRDS configuration (expecting test_route): not_test_route");

  const std::string wrong_type = R"EOF(
version_info: "1"
resources:
  - "@type": type.googleapis.com/envoy.extensions.filters.network.thrift_proxy.v3.RouteConfiguration
    name: test_route
    routes: null
)EOF";
  EXPECT_THROW_WITH_MESSAGE(
      setConfigToDynamicProvider<
          envoy::extensions::filters::network::thrift_proxy::v3::RouteConfiguration>(wrong_type),
      EnvoyException,
      "Unexpected TRDS configuration type (expecting envoy.config.route.v3.RouteConfiguration): "
      "envoy.extensions.filters.network.thrift_proxy.v3.RouteConfiguration");
}

// A route configuration that owns a resource that needs to be warmed up before the route
// configuration can be published.
class WarmingTestConfig : public TestConfig {
public:
  WarmingTestConfig(const envoy::config::route::v3::RouteConfiguration& rc,
                    Server::Configuration::ServerFactoryContext& context,
                    Init::Manager& init_manager, bool ready_synchronously,
                    bool ready_on_destruction = false)
      : TestConfig(rc, context, false), ready_on_destruction_(ready_on_destruction),
        target_(fmt::format("warming target {}", rc.name()), [this, ready_synchronously]() {
          initializing_ = true;
          // The resource is already available, so it signals readiness from within the
          // initialization callback, i.e. before the init manager is done starting its
          // targets up.
          if (ready_synchronously) {
            target_.ready();
          }
        }) {
    init_manager.add(target_);
  }

  ~WarmingTestConfig() override {
    // Some resources give up and signal readiness when they are destroyed rather than leaving
    // whatever waits for them warming forever. The VHDS subscription of a route configuration is
    // one of them.
    if (ready_on_destruction_) {
      target_.ready();
    }
  }

  // Simulates the resource that is owned by this route configuration becoming ready.
  void ready() { target_.ready(); }

  // Whether the init manager that this route configuration was created with has started warming
  // this route configuration up.
  bool initializing_{false};

private:
  const bool ready_on_destruction_;
  Init::TargetImpl target_;
};

// Config traits that create route configurations which own a resource that needs to be warmed up,
// so that the warming of an update can be driven by the test.
class WarmingConfigTraits : public ConfigTraits {
public:
  ConfigConstSharedPtr createNullConfig() const override {
    return std::make_shared<const TestConfig>();
  }

  ConfigConstSharedPtr createConfig(const Protobuf::Message& rc,
                                    Server::Configuration::ServerFactoryContext& context,
                                    Init::Manager& init_manager, bool) const override {
    ASSERT(Envoy::Protobuf::DynamicCastMessage<envoy::config::route::v3::RouteConfiguration>(&rc));
    const auto& route_config = static_cast<const envoy::config::route::v3::RouteConfiguration&>(rc);
    if (!warming_) {
      return std::make_shared<const TestConfig>(route_config, context, false);
    }
    // The created configurations are kept alive so that a test can complete the warming of an
    // update that has already been superseded by a newer one.
    configs_.push_back(std::make_shared<WarmingTestConfig>(
        route_config, context, init_manager, ready_synchronously_, ready_on_destruction_));
    return configs_.back();
  }

  // Whether the created route configurations own a resource that needs to be warmed up.
  bool warming_{true};
  // Whether that resource is ready as soon as it is asked to initialize.
  bool ready_synchronously_{false};
  // Whether that resource signals readiness when it is destroyed.
  bool ready_on_destruction_{false};
  mutable std::vector<std::shared_ptr<WarmingTestConfig>> configs_;
};

// Route config provider that can be told to fail publishing a warmed up route configuration.
class TestRouteConfigProviderImpl : public RdsRouteConfigProviderImpl {
public:
  using RdsRouteConfigProviderImpl::RdsRouteConfigProviderImpl;

  absl::Status onConfigUpdate() override {
    RETURN_IF_NOT_OK(publish_status_);
    return RdsRouteConfigProviderImpl::onConfigUpdate();
  }

  absl::Status publish_status_;
};

// Subscription that can be told to fail the hooks that a derived subscription uses to react to a
// warmed up route configuration being published.
class TestRdsRouteConfigSubscription : public RdsRouteConfigSubscription {
public:
  // The constructor of the base class is protected, so it can't just be inherited with a
  // using-declaration: an inherited constructor keeps the access of the base one.
  template <typename... Args>
  TestRdsRouteConfigSubscription(Args&&... args)
      : RdsRouteConfigSubscription(std::forward<Args>(args)...) {}

  absl::Status before_provider_update_status_;
  absl::Status after_provider_update_status_;
  std::function<void()> after_provider_update_;

private:
  absl::Status beforeProviderUpdate() override { return before_provider_update_status_; }
  absl::Status afterProviderUpdate() override {
    if (after_provider_update_) {
      after_provider_update_();
    }
    return after_provider_update_status_;
  }
};

class RdsWarmingTest : public RdsTestBase {
public:
  RdsWarmingTest()
      : provider_manager_(server_factory_context_.admin_, "trds_warming_routes", proto_traits_) {}

  void createProvider(RdsRouteConfigSubscriptionSharedPtr* retained_subscription = nullptr) {
    envoy::extensions::filters::network::thrift_proxy::v3::Trds rds;
    rds.mutable_config_source()->set_path("dummy");
    rds.set_route_config_name("test_route");
    provider_ = provider_manager_.addDynamicProvider(
        rds, rds.route_config_name(), outer_init_manager_,
        [this, &rds, retained_subscription](uint64_t manager_identifier)
            -> absl::StatusOr<std::pair<RouteConfigProviderSharedPtr, const Init::Target*>> {
          auto config_update = std::make_unique<RouteConfigUpdateReceiverImpl>(
              config_traits_, proto_traits_, server_factory_context_);
          auto resource_decoder = std::make_shared<Envoy::Config::OpaqueResourceDecoderImpl<
              envoy::config::route::v3::RouteConfiguration>>(
              server_factory_context_.messageValidationContext().dynamicValidationVisitor(),
              "name");
          absl::Status creation_status = absl::OkStatus();
          RdsRouteConfigSubscriptionSharedPtr subscription =
              std::make_shared<TestRdsRouteConfigSubscription>(
                  std::move(config_update), std::move(resource_decoder), rds.config_source(),
                  rds.route_config_name(), manager_identifier, server_factory_context_,
                  "test_listener.", "TRDS", provider_manager_, creation_status);
          RETURN_IF_NOT_OK(creation_status);
          if (retained_subscription != nullptr) {
            *retained_subscription = subscription;
          }
          auto provider = std::make_shared<TestRouteConfigProviderImpl>(std::move(subscription),
                                                                        server_factory_context_);
          return std::make_pair(provider, &provider->subscription().initTarget());
        });
    // Starts the subscription.
    outer_init_manager_.initialize(init_watcher_);
  }

  absl::Status pushUpdate(const std::string& response_json) {
    auto response =
        TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(response_json);
    const auto decoded_resources =
        TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(response);
    return server_factory_context_.cluster_manager_.subscription_factory_.callbacks_
        ->onConfigUpdate(decoded_resources.refvec_, response.version_info());
  }

  // The virtual host of the route configuration that is visible to the workers, if any.
  const std::string* publishedRoute(const std::string& name) {
    return std::static_pointer_cast<const TestConfig>(provider_->config())->route(name);
  }

  TestRouteConfigProviderImpl& provider() {
    return *std::static_pointer_cast<TestRouteConfigProviderImpl>(provider_);
  }

  RouteConfigUpdateReceiver& receiver() { return *provider().subscription().routeConfigUpdate(); }

  TestRdsRouteConfigSubscription& subscription() {
    return static_cast<TestRdsRouteConfigSubscription&>(provider().subscription());
  }

  uint64_t configReloads() {
    return scope_.counter("test_listener.trds.test_route.config_reload").value();
  }

  static std::string routeConfig(absl::string_view version, absl::string_view vhost) {
    return fmt::format(R"EOF(
version_info: "{}"
resources:
  - "@type": type.googleapis.com/envoy.config.route.v3.RouteConfiguration
    name: test_route
    virtual_hosts:
      - name: {}
        domains: ["*"]
)EOF",
                       version, vhost);
  }

  Common::ProtoTraitsImpl<envoy::config::route::v3::RouteConfiguration, 1> proto_traits_;
  WarmingConfigTraits config_traits_;
  Envoy::Rds::RouteConfigProviderManager provider_manager_;
  Init::ManagerImpl outer_init_manager_{"test outer init manager"};
  Init::ExpectableWatcherImpl init_watcher_;
  RouteConfigProviderSharedPtr provider_;
};

// A route configuration that is still warming up isn't published, and the subscription doesn't
// signal readiness until it is.
TEST_F(RdsWarmingTest, UpdateIsPublishedOnlyAfterItIsWarmedUp) {
  createProvider();

  init_watcher_.expectReady().Times(0);
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  ASSERT_EQ(1, config_traits_.configs_.size());
  EXPECT_TRUE(config_traits_.configs_[0]->initializing_);
  // Not visible to the workers yet.
  EXPECT_EQ(nullptr, publishedRoute("foo"));
  EXPECT_EQ(0, configReloads());
  ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

  init_watcher_.expectReady();
  config_traits_.configs_[0]->ready();
  EXPECT_NE(nullptr, publishedRoute("foo"));
  EXPECT_EQ(1, configReloads());
}

// The subscription remembers a removal of its route configuration until a delta update adds it.
TEST_F(RdsWarmingTest, RemovedByServerFollowsDeltaUpdates) {
  config_traits_.warming_ = false;
  createProvider();
  auto* callbacks = server_factory_context_.cluster_manager_.subscription_factory_.callbacks_;
  EXPECT_FALSE(subscription().removedByServer());

  Protobuf::RepeatedPtrField<std::string> removed;
  *removed.Add() = "other_route";
  EXPECT_TRUE(callbacks->onConfigUpdate({}, removed, "1").ok());
  EXPECT_FALSE(subscription().removedByServer());

  *removed.Add() = "test_route";
  EXPECT_TRUE(callbacks->onConfigUpdate({}, removed, "2").ok());
  EXPECT_TRUE(subscription().removedByServer());

  // A rejected add is not an answer.
  const auto rejected = TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(
      TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(R"EOF(
version_info: "3"
resources:
  - "@type": type.googleapis.com/envoy.config.route.v3.RouteConfiguration
    name: other_route
)EOF"));
  EXPECT_FALSE(callbacks->onConfigUpdate(rejected.refvec_, {}, "3").ok());
  EXPECT_TRUE(subscription().removedByServer());

  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::RouteConfiguration>(
          TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(
              routeConfig("4", "foo")));
  init_watcher_.expectReady();
  EXPECT_TRUE(callbacks->onConfigUpdate(decoded_resources.refvec_, {}, "4").ok());
  EXPECT_FALSE(subscription().removedByServer());
}

// A route configuration that has nothing to warm up is published synchronously, i.e. from within
// onConfigUpdate().
TEST_F(RdsWarmingTest, UpdateWithNothingToWarmUpIsPublishedSynchronously) {
  config_traits_.warming_ = false;
  createProvider();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  EXPECT_NE(nullptr, publishedRoute("foo"));
  EXPECT_EQ(1, configReloads());
}

// A route configuration whose resources are ready as soon as they are asked to initialize is
// published synchronously, from within the init manager that is starting them up.
TEST_F(RdsWarmingTest, UpdateWhoseResourcesAreImmediatelyReadyIsPublishedSynchronously) {
  config_traits_.ready_synchronously_ = true;
  createProvider();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  ASSERT_EQ(1, config_traits_.configs_.size());
  EXPECT_TRUE(config_traits_.configs_[0]->initializing_);
  EXPECT_NE(nullptr, publishedRoute("foo"));
  EXPECT_EQ(1, configReloads());

  // A second such update is published as well, i.e. the init manager of the first one is replaced
  // rather than reused.
  EXPECT_TRUE(pushUpdate(routeConfig("2", "bar")).ok());
  ASSERT_EQ(2, config_traits_.configs_.size());
  EXPECT_NE(nullptr, publishedRoute("bar"));
  EXPECT_EQ(2, configReloads());
}

// Nothing about an update that is still warming up is visible until it is published.
TEST_F(RdsWarmingTest, WarmingUpdateIsNotVisibleBeforeItIsPublished) {
  createProvider();

  init_watcher_.expectReady().Times(0);
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  ASSERT_EQ(1, config_traits_.configs_.size());
  EXPECT_TRUE(receiver().configWarming());
  // The published route configuration is still the null config, so there is no version yet.
  EXPECT_FALSE(receiver().configInfo().has_value());
  EXPECT_EQ(0, receiver().configHash());
  ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

  init_watcher_.expectReady();
  config_traits_.configs_[0]->ready();
  EXPECT_FALSE(receiver().configWarming());
  ASSERT_TRUE(receiver().configInfo().has_value());
  EXPECT_EQ("1", receiver().configInfo().value().version_);
  EXPECT_NE(0, receiver().configHash());
}

// An update that arrives while a previous update is still warming up supersedes it. The superseded
// update is never published, even if it finishes warming up.
TEST_F(RdsWarmingTest, UpdateWhileWarmingSupersedesThePreviousUpdate) {
  createProvider();

  init_watcher_.expectReady().Times(0);
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  EXPECT_TRUE(pushUpdate(routeConfig("2", "bar")).ok());
  ASSERT_EQ(2, config_traits_.configs_.size());

  // The abandoned update publishes nothing and doesn't signal readiness.
  config_traits_.configs_[0]->ready();
  EXPECT_EQ(nullptr, publishedRoute("foo"));
  EXPECT_EQ(nullptr, publishedRoute("bar"));
  EXPECT_EQ(0, configReloads());
  ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

  init_watcher_.expectReady();
  config_traits_.configs_[1]->ready();
  EXPECT_EQ(nullptr, publishedRoute("foo"));
  EXPECT_NE(nullptr, publishedRoute("bar"));
  EXPECT_EQ(1, configReloads());
}

// An update that turns out to be a no-op leaves an update that is still warming up alone.
TEST_F(RdsWarmingTest, NoopUpdateWhileWarmingLeavesTheWarmingUpdateAlone) {
  createProvider();

  init_watcher_.expectReady().Times(0);
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  // Same route configuration, different version. No new route configuration is built.
  EXPECT_TRUE(pushUpdate(routeConfig("2", "foo")).ok());
  ASSERT_EQ(1, config_traits_.configs_.size());
  ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

  init_watcher_.expectReady();
  config_traits_.configs_[0]->ready();
  EXPECT_NE(nullptr, publishedRoute("foo"));
  EXPECT_EQ(1, configReloads());
}

// An empty update while an update is still warming up leaves the warming update alone and doesn't
// signal readiness on its behalf.
TEST_F(RdsWarmingTest, EmptyUpdateWhileWarmingLeavesTheWarmingUpdateAlone) {
  createProvider();

  init_watcher_.expectReady().Times(0);
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  EXPECT_TRUE(pushUpdate(R"EOF(
version_info: "2"
resources: []
)EOF")
                  .ok());
  EXPECT_EQ(1UL, scope_.counter("test_listener.trds.test_route.update_empty").value());
  ASSERT_EQ(1, config_traits_.configs_.size());
  ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

  init_watcher_.expectReady();
  config_traits_.configs_[0]->ready();
  EXPECT_NE(nullptr, publishedRoute("foo"));
}

// Destroying everything while an update is still warming up must not publish that update, even
// though the resource it warms up signals readiness as it is destroyed. By then the subscription
// that would publish it is being destroyed itself.
TEST_F(RdsWarmingTest, DestructionWhileWarmingDoesNotPublishTheWarmingUpdate) {
  config_traits_.ready_on_destruction_ = true;
  createProvider();

  init_watcher_.expectReady().Times(0);
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  ASSERT_EQ(1, config_traits_.configs_.size());
  EXPECT_TRUE(receiver().configWarming());
  EXPECT_EQ(0, configReloads());
  ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

  // Hand the only remaining reference to the route configuration over to the receiver, so that the
  // resource that is warming up is destroyed together with it.
  config_traits_.configs_.clear();

  // The subscription signals readiness as it is destroyed, so that nothing keeps warming with it.
  init_watcher_.expectReady();
  provider_.reset();
  EXPECT_EQ(0, configReloads());
}

// A failure to publish a route configuration that was warmed up asynchronously can't be reported to
// the xDS layer anymore, and the subscription stays unready.
TEST_F(RdsWarmingTest, FailureToPublishAWarmedUpUpdate) {
  createProvider();

  init_watcher_.expectReady().Times(0);
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  ASSERT_EQ(1, config_traits_.configs_.size());
  ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

  // Warming completes but publishing fails. Nothing is published and the failure is only logged,
  // but readiness is signalled all the same.
  init_watcher_.expectReady();
  provider().publish_status_ = absl::InvalidArgumentError("publishing failed");
  EXPECT_LOG_CONTAINS("warn",
                      "rds: onConfigUpdate() failed for route config 'test_route': publishing "
                      "failed",
                      config_traits_.configs_[0]->ready());
  EXPECT_EQ(nullptr, publishedRoute("foo"));
}

// A failure to publish a route configuration that had nothing to warm up behaves the same way,
// even though the publishing happens synchronously inside the xDS update: the update is still
// accepted and readiness is still signalled.
TEST_F(RdsWarmingTest, FailureToPublishAnUpdateWithNothingToWarmUp) {
  config_traits_.warming_ = false;
  createProvider();

  init_watcher_.expectReady();
  provider().publish_status_ = absl::InvalidArgumentError("publishing failed");
  EXPECT_LOG_CONTAINS("warn",
                      "rds: onConfigUpdate() failed for route config 'test_route': publishing "
                      "failed",
                      EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok()));
  EXPECT_EQ(nullptr, publishedRoute("foo"));
}

// A failure of the hooks that a derived subscription uses to react to a published route
// configuration can't be reported to the xDS layer either. Both are only logged, and neither
// stops the route configuration from being published.
TEST_F(RdsWarmingTest, FailureOfTheProviderUpdateHooks) {
  createProvider();
  subscription().before_provider_update_status_ = absl::InvalidArgumentError("before failed");
  subscription().after_provider_update_status_ = absl::InvalidArgumentError("after failed");

  init_watcher_.expectReady().Times(0);
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  ASSERT_EQ(1, config_traits_.configs_.size());
  ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

  init_watcher_.expectReady();
  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages(
          {{"warn", "rds: beforeProviderUpdate() failed for route config 'test_route': before "
                    "failed"},
           {"warn",
            "rds: afterProviderUpdate() failed for route config 'test_route': after failed"}}),
      config_traits_.configs_[0]->ready());
  EXPECT_NE(nullptr, publishedRoute("foo"));
  EXPECT_EQ(1, configReloads());
}

// Notifications for route configurations that every worker has installed.
class RdsWorkerConfigUpdateTest : public RdsWarmingTest {
public:
  // A copy of a notified update, since the notified references don't outlive the callback.
  struct NotifiedUpdate {
    std::string name_;
    std::string version_;
    envoy::config::route::v3::RouteConfiguration route_config_;
  };

  static constexpr absl::string_view RouteConfigType = "envoy.config.route.v3.RouteConfiguration";

  // Watches the named resource, recording notified updates in updates_. Like a subscriber that
  // wants the latest version, it also has what is already installed reported.
  Envoy::Config::WorkerConfigUpdateNotifier::CallbackHandlePtr
  subscribe(absl::string_view route_config_name = "test_route",
            absl::string_view resource_type = RouteConfigType) {
    auto handle =
        Envoy::Config::WorkerConfigUpdateNotifierImpl::get(
            server_factory_context_.singletonManager())
            ->addCallback(
                resource_type, route_config_name,
                [this](const Envoy::Config::WorkerConfigUpdate& update) {
                  EXPECT_EQ(RouteConfigType, update.resource_type_);
                  NotifiedUpdate& notified = updates_.emplace_back(NotifiedUpdate{
                      std::string(update.resource_name_), std::string(update.version_), {}});
                  ASSERT_TRUE(update.resource_.UnpackTo(&notified.route_config_));
                });
    handle->reportInstalled();
    return handle;
  }

  // Holds back the completion of updates that are posted to all threads, as if the workers hadn't
  // installed them yet. Completions are released by completeWorkerUpdates().
  void deferWorkerUpdates() {
    EXPECT_CALL(server_factory_context_.thread_local_, runOnAllThreads(_, _))
        .WillRepeatedly([this](std::function<void()> cb, std::function<void()> complete_cb) {
          cb();
          pending_completions_.push_back(std::move(complete_cb));
        });
  }

  // Releases the completions of the oldest `count` pending updates, in the order in which they
  // were posted, which is the order in which the workers install them.
  void completeWorkerUpdates(size_t count = std::numeric_limits<size_t>::max()) {
    count = std::min(count, pending_completions_.size());
    std::vector<std::function<void()>> completions(
        std::make_move_iterator(pending_completions_.begin()),
        std::make_move_iterator(pending_completions_.begin() + count));
    pending_completions_.erase(pending_completions_.begin(), pending_completions_.begin() + count);
    for (auto& complete_cb : completions) {
      complete_cb();
    }
  }

  uint64_t workerUpdates() {
    return scope_.counter("test_listener.trds.test_route.config_reload_worker_complete").value();
  }

  // Asserts that the notified update carries the route configuration with the given version and
  // single virtual host, as published by routeConfig().
  static void expectRouteConfig(const NotifiedUpdate& update, absl::string_view version,
                                absl::string_view vhost) {
    EXPECT_EQ("test_route", update.name_);
    EXPECT_EQ(version, update.version_);
    EXPECT_EQ("test_route", update.route_config_.name());
    ASSERT_EQ(1, update.route_config_.virtual_hosts_size());
    EXPECT_EQ(vhost, update.route_config_.virtual_hosts(0).name());
  }

  std::vector<NotifiedUpdate> updates_;
  std::vector<std::function<void()>> pending_completions_;
};

// An update is notified once it has been installed on all workers, with the installed route
// configuration and its version.
TEST_F(RdsWorkerConfigUpdateTest, NotifiesAfterAllWorkersAreUpdated) {
  config_traits_.warming_ = false;
  createProvider();
  auto handle = subscribe();
  deferWorkerUpdates();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  // Published, but not yet installed on all workers.
  EXPECT_NE(nullptr, publishedRoute("foo"));
  EXPECT_EQ(1, configReloads());
  EXPECT_EQ(0, workerUpdates());
  EXPECT_TRUE(updates_.empty());

  completeWorkerUpdates();
  EXPECT_EQ(1, workerUpdates());
  ASSERT_EQ(1, updates_.size());
  expectRouteConfig(updates_[0], "1", "foo");
}

// An update that is still warming up hasn't been posted to the workers yet, so it isn't notified
// until it is warmed up.
TEST_F(RdsWorkerConfigUpdateTest, WarmingUpdateIsNotifiedOnlyAfterItIsWarmedUp) {
  createProvider();
  auto handle = subscribe();

  init_watcher_.expectReady().Times(0);
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  ASSERT_EQ(1, config_traits_.configs_.size());
  EXPECT_EQ(0, workerUpdates());
  EXPECT_TRUE(updates_.empty());
  ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

  init_watcher_.expectReady();
  config_traits_.configs_[0]->ready();
  EXPECT_EQ(1, workerUpdates());
  ASSERT_EQ(1, updates_.size());
  expectRouteConfig(updates_[0], "1", "foo");
}

// An update that is superseded before every worker has installed it isn't notified. Only the
// latest route configuration is, once every worker has installed it as well.
TEST_F(RdsWorkerConfigUpdateTest, SupersededUpdateIsNotNotified) {
  config_traits_.warming_ = false;
  createProvider();
  auto handle = subscribe();
  deferWorkerUpdates();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  EXPECT_TRUE(pushUpdate(routeConfig("2", "bar")).ok());
  ASSERT_EQ(2, pending_completions_.size());

  // The workers have installed the first update, but not the second one yet.
  completeWorkerUpdates(1);
  EXPECT_EQ(1, workerUpdates());
  EXPECT_TRUE(updates_.empty());

  completeWorkerUpdates();
  EXPECT_EQ(2, workerUpdates());
  ASSERT_EQ(1, updates_.size());
  expectRouteConfig(updates_[0], "2", "bar");
}

// Reverting to a previous route configuration before the workers have installed the intermediate
// one isn't mistaken for the previous route configuration being installed, even though it has the
// same hash: some workers may still be routing with the intermediate one.
TEST_F(RdsWorkerConfigUpdateTest, RevertedUpdateIsNotifiedOnlyOnceInstalled) {
  config_traits_.warming_ = false;
  createProvider();
  auto handle = subscribe();
  deferWorkerUpdates();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  const uint64_t first_hash = receiver().configHash();
  EXPECT_TRUE(pushUpdate(routeConfig("2", "bar")).ok());
  EXPECT_TRUE(pushUpdate(routeConfig("3", "foo")).ok());
  EXPECT_EQ(first_hash, receiver().configHash());
  ASSERT_EQ(3, pending_completions_.size());

  // The workers have installed the first update only.
  completeWorkerUpdates(1);
  EXPECT_TRUE(updates_.empty());

  completeWorkerUpdates();
  EXPECT_EQ(3, workerUpdates());
  ASSERT_EQ(1, updates_.size());
  expectRouteConfig(updates_[0], "3", "foo");
}

// A route configuration that the provider failed to publish isn't installed on the workers, so the
// update that the workers did install isn't notified with it.
TEST_F(RdsWorkerConfigUpdateTest, FailedPublishIsNotNotified) {
  config_traits_.warming_ = false;
  createProvider();
  auto handle = subscribe();
  deferWorkerUpdates();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  provider().publish_status_ = absl::InvalidArgumentError("publishing failed");
  EXPECT_LOG_CONTAINS("warn", "publishing failed",
                      EXPECT_TRUE(pushUpdate(routeConfig("2", "bar")).ok()));
  ASSERT_EQ(1, pending_completions_.size());

  completeWorkerUpdates();
  EXPECT_EQ(1, workerUpdates());
  EXPECT_TRUE(updates_.empty());
}

TEST_F(RdsWorkerConfigUpdateTest, ReentrantFailedPublishDoesNotCompleteTheNewerVersion) {
  config_traits_.warming_ = false;
  createProvider();
  auto handle = subscribe();
  deferWorkerUpdates();
  bool reentered = false;
  static_cast<TestRdsRouteConfigSubscription&>(provider().subscription()).after_provider_update_ =
      [&] {
        if (reentered) {
          return;
        }
        reentered = true;
        provider().publish_status_ = absl::InvalidArgumentError("publishing failed");
        EXPECT_TRUE(pushUpdate(routeConfig("2", "bar")).ok());
      };
  init_watcher_.expectReady();
  EXPECT_LOG_CONTAINS("warn", "publishing failed",
                      EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok()));
  ASSERT_EQ(1, pending_completions_.size());
  completeWorkerUpdates();
  EXPECT_EQ(1, workerUpdates());
  EXPECT_TRUE(updates_.empty());
  auto late = subscribe();
  EXPECT_TRUE(updates_.empty());
}

// An update that doesn't change the route configuration isn't applied, and isn't notified either.
TEST_F(RdsWorkerConfigUpdateTest, NoopUpdateIsNotNotified) {
  config_traits_.warming_ = false;
  createProvider();
  auto handle = subscribe();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  EXPECT_TRUE(pushUpdate(routeConfig("2", "foo")).ok());
  EXPECT_EQ(1, workerUpdates());
  ASSERT_EQ(1, updates_.size());
  expectRouteConfig(updates_[0], "1", "foo");
}

// Callbacks are only notified about the route configuration that they watch, and not after their
// handle is destroyed.
TEST_F(RdsWorkerConfigUpdateTest, CallbacksAreScopedToRouteConfigAndHandle) {
  config_traits_.warming_ = false;
  createProvider();
  auto other_handle = subscribe("other_route");

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  EXPECT_EQ(1, workerUpdates());
  EXPECT_TRUE(updates_.empty());

  // Subscribing late reports the installed route configuration.
  auto handle = subscribe();
  ASSERT_EQ(1, updates_.size());
  expectRouteConfig(updates_[0], "1", "foo");

  EXPECT_TRUE(pushUpdate(routeConfig("2", "bar")).ok());
  ASSERT_EQ(2, updates_.size());
  expectRouteConfig(updates_[1], "2", "bar");

  handle.reset();
  EXPECT_TRUE(pushUpdate(routeConfig("3", "baz")).ok());
  EXPECT_EQ(3, workerUpdates());
  EXPECT_EQ(2, updates_.size());
}

// Callbacks are only notified about the resource type that they watch, even if a resource of
// another type has the same name.
TEST_F(RdsWorkerConfigUpdateTest, CallbacksAreScopedToResourceType) {
  config_traits_.warming_ = false;
  createProvider();
  auto handle = subscribe("test_route", "envoy.extensions.filters.network.thrift_proxy.v3."
                                        "RouteConfiguration");

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  EXPECT_EQ(1, workerUpdates());
  EXPECT_TRUE(updates_.empty());

  // Nor is it reported as installed when added late.
  auto late_handle = subscribe("test_route", "envoy.extensions.filters.network.thrift_proxy.v3."
                                             "RouteConfiguration");
  EXPECT_TRUE(updates_.empty());
}

// Updates are still counted when no one has subscribed.
TEST_F(RdsWorkerConfigUpdateTest, NoSubscribers) {
  config_traits_.warming_ = false;
  createProvider();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  EXPECT_EQ(1, workerUpdates());
}

// A callback that is added after the latest route configuration has been installed on every worker
// is invoked with it when what is installed is reported, and then with later updates.
TEST_F(RdsWorkerConfigUpdateTest, LateSubscriberIsNotifiedOfInstalledRouteConfig) {
  config_traits_.warming_ = false;
  createProvider();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  EXPECT_EQ(1, workerUpdates());

  auto handle = subscribe();
  ASSERT_EQ(1, updates_.size());
  expectRouteConfig(updates_[0], "1", "foo");

  EXPECT_TRUE(pushUpdate(routeConfig("2", "bar")).ok());
  ASSERT_EQ(2, updates_.size());
  expectRouteConfig(updates_[1], "2", "bar");
}

// A callback that is added before anything has been installed on every worker isn't invoked until
// the route configuration is.
TEST_F(RdsWorkerConfigUpdateTest, LateSubscriberBeforeFirstInstall) {
  createProvider();
  init_watcher_.expectReady().Times(0);
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());

  // Still warming up.
  auto handle = subscribe();
  EXPECT_TRUE(updates_.empty());
  ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

  init_watcher_.expectReady();
  config_traits_.configs_[0]->ready();
  ASSERT_EQ(1, updates_.size());
  expectRouteConfig(updates_[0], "1", "foo");
}

// A callback that is added while the latest route configuration is still being installed on the
// workers isn't invoked with the previous one, which some workers no longer route with. It is
// invoked once the latest one has been installed on every worker.
TEST_F(RdsWorkerConfigUpdateTest, LateSubscriberWhileUpdateIsBeingInstalled) {
  config_traits_.warming_ = false;
  createProvider();
  deferWorkerUpdates();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  completeWorkerUpdates();
  EXPECT_TRUE(pushUpdate(routeConfig("2", "bar")).ok());

  auto handle = subscribe();
  EXPECT_TRUE(updates_.empty());

  completeWorkerUpdates();
  ASSERT_EQ(1, updates_.size());
  expectRouteConfig(updates_[0], "2", "bar");
}

// A route configuration that the provider failed to publish isn't reported to a callback that is
// added late, since the workers still route with the previous one.
TEST_F(RdsWorkerConfigUpdateTest, LateSubscriberAfterFailedPublish) {
  config_traits_.warming_ = false;
  createProvider();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  provider().publish_status_ = absl::InvalidArgumentError("publishing failed");
  EXPECT_LOG_CONTAINS("warn", "publishing failed",
                      EXPECT_TRUE(pushUpdate(routeConfig("2", "bar")).ok()));

  auto handle = subscribe();
  EXPECT_TRUE(updates_.empty());
}

// A destroyed subscription is no longer reported to callbacks that are added late.
TEST_F(RdsWorkerConfigUpdateTest, LateSubscriberAfterProviderIsDestroyed) {
  config_traits_.warming_ = false;
  createProvider();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  provider_.reset();

  auto handle = subscribe();
  EXPECT_TRUE(updates_.empty());
}

// A completion that arrives after the provider and its subscription are destroyed is dropped.
TEST_F(RdsWorkerConfigUpdateTest, CompletionAfterProviderIsDestroyed) {
  config_traits_.warming_ = false;
  createProvider();
  auto handle = subscribe();
  deferWorkerUpdates();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  ASSERT_EQ(1, pending_completions_.size());

  provider_.reset();
  completeWorkerUpdates();
  EXPECT_TRUE(updates_.empty());
}

TEST_F(RdsWorkerConfigUpdateTest, HookCanDestroyProviderBeforeCompletionBarrier) {
  config_traits_.warming_ = false;
  RdsRouteConfigSubscriptionSharedPtr retained_subscription;
  createProvider(&retained_subscription);
  auto handle = subscribe();
  deferWorkerUpdates();
  subscription().after_provider_update_ = [this]() { provider_.reset(); };
  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  EXPECT_EQ(nullptr, provider_);
  EXPECT_TRUE(pending_completions_.empty());
  EXPECT_EQ(0, workerUpdates());
  EXPECT_TRUE(updates_.empty());
}

// A callback must not destroy the provider, and with it the subscription, while it runs, since the
// subscription owns the route configuration that the callback is being invoked with. It has to post
// that to the main thread's dispatcher instead.
TEST_F(RdsWorkerConfigUpdateTest, DestroyingSubscriptionWhileInvokedIsFatal) {
  config_traits_.warming_ = false;
  createProvider();
  deferWorkerUpdates();
  auto& notifier = server_factory_context_.workerConfigUpdateNotifier();
  auto destroy_provider = [this](const Envoy::Config::WorkerConfigUpdate&) { provider_.reset(); };
  auto handle = notifier.addCallback(RouteConfigType, "test_route", destroy_provider);
  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate(routeConfig("1", "foo")).ok());
  EXPECT_DEATH(completeWorkerUpdates(), "source was destroyed while callbacks were being invoked");

  // While being reported to. The update is installed without the callback first.
  handle.reset();
  completeWorkerUpdates();
  handle = notifier.addCallback(RouteConfigType, "test_route", destroy_provider);
  EXPECT_DEATH(handle->reportInstalled(),
               "source was destroyed while callbacks were being invoked");
}

// RDS route configurations of a type other than the HTTP one, here Thrift's, are notified with
// their own resource type, so they are told apart from HTTP route configurations of the same name.
class RdsWorkerConfigUpdateResourceTypeTest : public RdsTestBase {
public:
  using ThriftRouteConfiguration =
      envoy::extensions::filters::network::thrift_proxy::v3::RouteConfiguration;

  static constexpr absl::string_view ThriftType =
      "envoy.extensions.filters.network.thrift_proxy.v3.RouteConfiguration";

  class ThriftTestConfig : public Config {
  public:
    ThriftTestConfig() = default;
    ThriftTestConfig(const ThriftRouteConfiguration&, Server::Configuration::ServerFactoryContext&,
                     bool) {}
  };

  RdsWorkerConfigUpdateResourceTypeTest()
      : provider_manager_(server_factory_context_.admin_, "trds_routes", proto_traits_) {}

  void createProvider() {
    envoy::extensions::filters::network::thrift_proxy::v3::Trds rds;
    rds.mutable_config_source()->set_path("dummy");
    rds.set_route_config_name("test_route");
    provider_ = provider_manager_.addDynamicProvider(
        rds, rds.route_config_name(), outer_init_manager_,
        [this, &rds](uint64_t manager_identifier)
            -> absl::StatusOr<std::pair<RouteConfigProviderSharedPtr, const Init::Target*>> {
          auto config_update = std::make_unique<RouteConfigUpdateReceiverImpl>(
              config_traits_, proto_traits_, server_factory_context_);
          auto resource_decoder =
              std::make_shared<Envoy::Config::OpaqueResourceDecoderImpl<ThriftRouteConfiguration>>(
                  server_factory_context_.messageValidationContext().dynamicValidationVisitor(),
                  "name");
          auto subscription_or = RdsRouteConfigSubscription::create(
              std::move(config_update), std::move(resource_decoder), rds.config_source(),
              rds.route_config_name(), manager_identifier, server_factory_context_,
              "test_listener.", "TRDS", provider_manager_);
          RETURN_IF_NOT_OK(subscription_or.status());
          RdsRouteConfigSubscriptionSharedPtr subscription = std::move(*subscription_or);
          auto provider = std::make_shared<RdsRouteConfigProviderImpl>(std::move(subscription),
                                                                       server_factory_context_);
          return std::make_pair(provider, &provider->subscription().initTarget());
        });
    outer_init_manager_.initialize(init_watcher_);
  }

  absl::Status pushUpdate(absl::string_view version) {
    auto response = TestUtility::parseYaml<envoy::service::discovery::v3::DiscoveryResponse>(
        fmt::format(R"EOF(
version_info: "{}"
resources:
  - "@type": type.googleapis.com/envoy.extensions.filters.network.thrift_proxy.v3.RouteConfiguration
    name: test_route
)EOF",
                    version));
    const auto decoded_resources = TestUtility::decodeResources<ThriftRouteConfiguration>(response);
    return server_factory_context_.cluster_manager_.subscription_factory_.callbacks_
        ->onConfigUpdate(decoded_resources.refvec_, response.version_info());
  }

  // Watches the test route configuration of the given proto type, recording "<type>@<version>"
  // for each notified update in updates_, including what is already installed.
  template <class RouteConfigProto>
  Envoy::Config::WorkerConfigUpdateNotifier::CallbackHandlePtr subscribe() {
    auto handle =
        Envoy::Config::WorkerConfigUpdateNotifierImpl::get(
            server_factory_context_.singletonManager())
            ->addCallback<RouteConfigProto>(
                "test_route", [this](const RouteConfigProto& route_config,
                                     const Envoy::Config::WorkerConfigUpdate& update) {
                  EXPECT_EQ("test_route", route_config.name());
                  EXPECT_EQ("test_route", update.resource_name_);
                  updates_.push_back(absl::StrCat(update.resource_type_, "@", update.version_));
                });
    handle->reportInstalled();
    return handle;
  }

  Common::ProtoTraitsImpl<ThriftRouteConfiguration, 1> proto_traits_;
  Common::ConfigTraitsImpl<ThriftRouteConfiguration, ThriftTestConfig, ThriftTestConfig>
      config_traits_;
  Envoy::Rds::RouteConfigProviderManager provider_manager_;
  Init::ManagerImpl outer_init_manager_{"test outer init manager"};
  Init::ExpectableWatcherImpl init_watcher_;
  RouteConfigProviderSharedPtr provider_;
  std::vector<std::string> updates_;
};

TEST_F(RdsWorkerConfigUpdateResourceTypeTest, NotifiedWithOwnResourceType) {
  createProvider();
  auto thrift_handle = subscribe<ThriftRouteConfiguration>();
  auto http_handle = subscribe<envoy::config::route::v3::RouteConfiguration>();

  init_watcher_.expectReady();
  EXPECT_TRUE(pushUpdate("1").ok());
  EXPECT_THAT(updates_, testing::ElementsAre(absl::StrCat(ThriftType, "@1")));

  // Callbacks that are added late are told apart in the same way.
  auto late_thrift_handle = subscribe<ThriftRouteConfiguration>();
  auto late_http_handle = subscribe<envoy::config::route::v3::RouteConfiguration>();
  EXPECT_THAT(updates_,
              testing::ElementsAre(absl::StrCat(ThriftType, "@1"), absl::StrCat(ThriftType, "@1")));
}

} // namespace
} // namespace Rds
} // namespace Envoy

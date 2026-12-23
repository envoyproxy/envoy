#include <functional>
#include <memory>
#include <vector>

#include "envoy/common/logger.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/runtime/extensible_runtime.h"
#include "envoy/server/filter_config.h"

#include "source/common/config/decoded_resource_impl.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/runtime/extensible_runtime.h"
#include "source/extensions/listener_managers/validation_listener_manager/validation_listener_manager.h"
#include "source/server/admin/admin_filter.h"
#include "source/server/config_validation/server.h"
#include "source/server/process_context_impl.h"

#include "test/common/config/dummy_config.pb.h"
#include "test/integration/server.h"
#include "test/mocks/common.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/bootstrap_extension_factory.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/server/listener_factory_context.h"
#include "test/mocks/server/options.h"
#include "test/mocks/stats/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/file_system_for_test.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_time.h"

using testing::HasSubstr;
using testing::NiceMock;
using testing::Return;

namespace Envoy {
namespace Server {
namespace {

class NullptrComponentFactory : public TestComponentFactory {
public:
  DrainManagerPtr createDrainManager(Instance&) override { return nullptr; }
};

// Test param is the path to the config file to validate.
class ValidationServerTest : public testing::TestWithParam<std::string> {
public:
  static void setupTestDirectory() {
    TestEnvironment::exec(
        {TestEnvironment::runfilesPath("test/config_test/configs_test_setup.sh")});
    directory_ = TestEnvironment::temporaryDirectory() + "/test/config_test/";
  }

  static void SetUpTestSuite() { // NOLINT(readability-identifier-naming)
    setupTestDirectory();
  }

protected:
  ValidationServerTest() : options_(directory_ + GetParam()) {}

  static std::string directory_;
  testing::NiceMock<MockOptions> options_;
  TestComponentFactory component_factory_;
};

std::string ValidationServerTest::directory_ = "";

// ValidationServerTest_1 is created only to run different set of parameterized
// tests than set of tests for ValidationServerTest.
class ValidationServerTest1 : public ValidationServerTest {
public:
  static const std::vector<std::string> getAllConfigFiles() {
    setupTestDirectory();

    auto files = TestUtility::listFiles(ValidationServerTest::directory_, false);

    // Strip directory part. options_ adds it for each test.
    for (auto& file : files) {
      file = file.substr(directory_.length() + 1);
    }
    return files;
  }
};

// RuntimeFeatureValidationServerTest is used to test validation with non-default runtime
// values.
class RuntimeFeatureValidationServerTest : public ValidationServerTest {
public:
  static void SetUpTestSuite() { // NOLINT(readability-identifier-naming)
    setupTestDirectory();
  }

  static void setupTestDirectory() {
    directory_ = TestEnvironment::runfilesPath("test/server/config_validation/test_data/");
  }

  static const std::vector<std::string> getAllConfigFiles() {
    setupTestDirectory();
    return {"runtime_config.yaml"};
  }
};

class JsonApplicationLogsValidationServerTest : public ValidationServerTest {
public:
  static void SetUpTestSuite() { // NOLINT(readability-identifier-naming)
    setupTestDirectory();
  }

  static void setupTestDirectory() {
    directory_ = TestEnvironment::runfilesPath("test/server/config_validation/test_data/");
  }

  static const std::vector<std::string> getAllConfigFiles() {
    setupTestDirectory();
    return {"json_application_logs.yaml"};
  }
};

class JsonApplicationLogsValidationServerForbiddenFlagvTest : public ValidationServerTest {
public:
  static void SetUpTestSuite() { // NOLINT(readability-identifier-naming)
    setupTestDirectory();
  }
  static void setupTestDirectory() {
    directory_ = TestEnvironment::runfilesPath("test/server/config_validation/test_data/");
  }
  static const std::vector<std::string> getAllConfigFiles() {
    setupTestDirectory();
    return {"json_application_logs_forbidden_flagv.yaml"};
  }
};

class JsonApplicationLogsValidationServerForbiddenFlagUnderscoreTest : public ValidationServerTest {
public:
  static void SetUpTestSuite() { // NOLINT(readability-identifier-naming)
    setupTestDirectory();
  }
  static void setupTestDirectory() {
    directory_ = TestEnvironment::runfilesPath("test/server/config_validation/test_data/");
  }
  static const std::vector<std::string> getAllConfigFiles() {
    setupTestDirectory();
    return {"json_application_logs_forbidden_flag_.yaml"};
  }
};

class TextApplicationLogsValidationServerTest : public ValidationServerTest {
public:
  static void SetUpTestSuite() { // NOLINT(readability-identifier-naming)
    setupTestDirectory();
  }

  static void setupTestDirectory() {
    directory_ = TestEnvironment::runfilesPath("test/server/config_validation/test_data/");
  }

  static const std::vector<std::string> getAllConfigFiles() {
    setupTestDirectory();
    return {"text_application_logs.yaml"};
  }
};

TEST_P(ValidationServerTest, Validate) {
  EXPECT_TRUE(validateConfig(options_, Network::Address::InstanceConstSharedPtr(),
                             component_factory_, Thread::threadFactoryForTest(),
                             Filesystem::fileSystemForTest()));
}

TEST_P(ValidationServerTest, NoopLifecycleNotifier) {
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  ValidationInstance server(options_, time_system.timeSystem(),
                            Network::Address::InstanceConstSharedPtr(), stats_store,
                            access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                            Filesystem::fileSystemForTest());
  server.registerCallback(ServerLifecycleNotifier::Stage::ShutdownExit, [] { FAIL(); });
  server.registerCallback(ServerLifecycleNotifier::Stage::ShutdownExit,
                          [](Event::PostCb) { FAIL(); });
  server.setSinkPredicates(std::make_unique<testing::NiceMock<Stats::MockSinkPredicates>>());
  server.shutdown();
}

// A test to increase coverage of dummy methods (naively implemented methods
// needed for interface implementation).
TEST_P(ValidationServerTest, DummyMethodsTest) {
  // Setup the server instance.
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  ValidationInstance server(options_, time_system.timeSystem(),
                            Network::Address::InstanceConstSharedPtr(), stats_store,
                            access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                            Filesystem::fileSystemForTest());

  // Execute dummy methods.
  server.drainListeners(std::nullopt);
  server.failHealthcheck(true);
  server.lifecycleNotifier();
  server.secretManager();
  server.drainManager();
  EXPECT_FALSE(server.isShutdown());
  EXPECT_FALSE(server.healthCheckFailed());
  server.grpcContext();
  EXPECT_FALSE(server.processContext().has_value());
  server.timeSource();
  server.mutexTracer();
  server.clusterManager();
  server.hotRestart();
  server.xdsManager();
  server.flushStats();
  server.statsConfig();
  server.transportSocketFactoryContext();
  server.shutdownAdmin();
  server.shutdown();

  server.admin()->addStreamingHandler("", "", nullptr, false, false);
  server.admin()->addListenerToHandler(nullptr);
  server.admin()->closeSocket();
  server.admin()->startHttpListener({}, nullptr, nullptr);
  AdminFilter filter(*server.admin());
  EXPECT_TRUE(server.admin()->makeRequest(filter) == nullptr);

  Network::MockTcpListenerCallbacks listener_callbacks;
  Network::MockListenerConfig listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;

  server.dnsResolver()->resolve("", Network::DnsLookupFamily::All, nullptr);

  ValidationListenerComponentFactory listener_component_factory(server);
  listener_component_factory.getTcpListenerConfigProviderManager();
}

// The LDS of the validation listener component factory names a nameless listener with the random
// generator of the server.
TEST(ValidationListenerComponentFactoryTest, LdsNamesListenersWithTheServerRandomGenerator) {
  testing::NiceMock<MockInstance> server;
  ValidationListenerComponentFactory listener_component_factory(server);
  envoy::config::core::v3::ConfigSource lds_config;
  lds_config.mutable_ads();
  LdsApiPtr lds_api = listener_component_factory.createLdsApi(lds_config, nullptr);
  ASSERT_NE(nullptr, lds_api);

  EXPECT_CALL(server.api_.random_, uuid()).WillOnce(Return("generated_name"));
  Protobuf::RepeatedPtrField<Protobuf::Any> resources;
  std::ignore = resources.Add()->PackFrom(envoy::config::listener::v3::Listener());
  absl::StatusOr<std::unique_ptr<Config::DecodedResourcesWrapper>> decoded_resources =
      Config::DecodedResourcesWrapper::create(
          *server.cluster_manager_.subscription_factory_.resource_decoder_, resources, "");
  ASSERT_OK(decoded_resources);
  EXPECT_EQ("generated_name", Protobuf::DynamicCastMessage<envoy::config::listener::v3::Listener>(
                                  (*decoded_resources)->refvec_[0].get().resource())
                                  .name());
}

TEST(ValidationListenerComponentFactoryTest, CreatesQuicListenerFilters) {
  testing::NiceMock<MockInstance> server;
  ValidationListenerComponentFactory listener_component_factory(server);
  testing::NiceMock<Configuration::MockListenerFactoryContext> context;
  absl::StatusOr<Filter::QuicListenerFilterFactoriesList> filter_factories =
      listener_component_factory.createQuicListenerFilterFactoryList({}, context);
  ASSERT_OK(filter_factories);
  EXPECT_TRUE(filter_factories->empty());
}

class TestObject : public ProcessObject {
public:
  void setFlag(bool value) { boolean_flag_ = value; }

  bool boolean_flag_ = true;
};

TEST_P(ValidationServerTest, NoProcessContext) {
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  ValidationInstance server(options_, time_system.timeSystem(),
                            Network::Address::InstanceConstSharedPtr(), stats_store,
                            access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                            Filesystem::fileSystemForTest());
  EXPECT_FALSE(server.processContext().has_value());
  server.shutdown();
}

TEST_P(ValidationServerTest, WithProcessContext) {
  TestObject object;
  ProcessContextImpl process_context(object);
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  ValidationInstance server(options_, time_system.timeSystem(),
                            Network::Address::InstanceConstSharedPtr(), stats_store,
                            access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                            Filesystem::fileSystemForTest(), process_context);
  EXPECT_TRUE(server.processContext().has_value());
  auto context = server.processContext();
  auto& object_from_context = dynamic_cast<TestObject&>(context->get());
  EXPECT_EQ(&object_from_context, &object);
  EXPECT_TRUE(object_from_context.boolean_flag_);

  object.boolean_flag_ = false;
  EXPECT_FALSE(object_from_context.boolean_flag_);
  server.shutdown();
}

// TODO(rlazarus): We'd like use this setup to replace //test/config_test (that is, run it against
// all the example configs) but can't until light validation is implemented, mocking out access to
// the filesystem for TLS certs, etc. In the meantime, these are the example configs that work
// as-is. (Note, /dev/stdout as an access log file is invalid on Windows, no equivalent /dev/
// exists.)

auto testing_values = ::testing::Values(
    "configs_front-proxy_envoy.yaml", "configs_envoyproxy_io_proxy.yaml",
#if defined(WIN32) && defined(SO_ORIGINAL_DST)
    "configs_original-dst-cluster_proxy_config.yaml",
#endif
    "configs_grpc-bridge_server_envoy-proxy.yaml", "configs_front-proxy_service-envoy.yaml");

INSTANTIATE_TEST_SUITE_P(ValidConfigs, ValidationServerTest, testing_values);

// Just make sure that all configs can be ingested without a crash. Processing of config files
// may not be successful, but there should be no crash.
TEST_P(ValidationServerTest1, RunWithoutCrash) {
  auto local_address = Network::Utility::getLocalAddress(options_.localAddressIpVersion());
  validateConfig(options_, local_address, component_factory_, Thread::threadFactoryForTest(),
                 Filesystem::fileSystemForTest());
  SUCCEED();
}

INSTANTIATE_TEST_SUITE_P(AllConfigs, ValidationServerTest1,
                         ::testing::ValuesIn(ValidationServerTest1::getAllConfigFiles()));

// A test to ensure that ENVOY_BUGs are handled when the component factory returns a nullptr for
// the drain manager.
TEST_P(RuntimeFeatureValidationServerTest, DrainManagerNullptrCheck) {
  // Setup the server instance with a component factory that returns a null DrainManager.
  NullptrComponentFactory component_factory;
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  EXPECT_ENVOY_BUG(ValidationInstance server(options_, time_system.timeSystem(),
                                             Network::Address::InstanceConstSharedPtr(),
                                             stats_store, access_log_lock, component_factory,
                                             Thread::threadFactoryForTest(),
                                             Filesystem::fileSystemForTest()),
                   "Component factory should not return nullptr from createDrainManager()");
}

TEST_P(RuntimeFeatureValidationServerTest, ValidRuntimeLoader) {
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  ValidationInstance server(options_, time_system.timeSystem(),
                            Network::Address::InstanceConstSharedPtr(), stats_store,
                            access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                            Filesystem::fileSystemForTest());
  EXPECT_TRUE(server.runtime().snapshot().getBoolean("test.runtime.loaded", false));
  server.registerCallback(ServerLifecycleNotifier::Stage::ShutdownExit, [] { FAIL(); });
  server.registerCallback(ServerLifecycleNotifier::Stage::ShutdownExit,
                          [](Event::PostCb) { FAIL(); });
  server.setSinkPredicates(std::make_unique<testing::NiceMock<Stats::MockSinkPredicates>>());
  server.shutdown();
}

TEST_P(RuntimeFeatureValidationServerTest, ValidExtensibleRuntime) {
  NiceMock<ExtensibleRuntime::MockProviderFactory> mock_factory;
  EXPECT_CALL(mock_factory, createEmptyConfigProto()).WillRepeatedly([]() {
    return std::make_unique<test::common::config::DummyConfig>();
  });
  EXPECT_CALL(mock_factory, name()).WillRepeatedly(Return("envoy.extensible_runtime.test"));

  EXPECT_CALL(mock_factory, createProvider(_)).WillOnce([](const Protobuf::Message& config) {
    const auto* proto =
        Envoy::Protobuf::DynamicCastMessage<test::common::config::DummyConfig>(&config);
    EXPECT_NE(nullptr, proto);
    EXPECT_EQ(proto->a(), "foo");
    auto mock_provider = std::make_unique<NiceMock<ExtensibleRuntime::MockProvider>>();
    EXPECT_CALL(*mock_provider,
                runtimeFeatureEnabled("envoy.reloadable_features.test_feature_false"))
        .WillOnce(Return(true));
    return mock_provider;
  });

  Registry::InjectFactory<ExtensibleRuntime::ProviderFactory> registered_factory(mock_factory);

  options_.config_yaml_ = R"EOF(
layered_runtime:
  extensible_runtime:
    name: envoy.extensible_runtime.test
    typed_config:
      "@type": type.googleapis.com/test.common.config.DummyConfig
      a: foo
  )EOF";

  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  ValidationInstance server(options_, time_system.timeSystem(),
                            Network::Address::InstanceConstSharedPtr(), stats_store,
                            access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                            Filesystem::fileSystemForTest());
  EXPECT_TRUE(
      ExtensibleRuntime::runtimeFeatureEnabled("envoy.reloadable_features.test_feature_false"));
  server.shutdown();
  EXPECT_EQ(nullptr, ExtensibleRuntime::ProviderSingleton::getExisting());
  EXPECT_FALSE(
      ExtensibleRuntime::runtimeFeatureEnabled("envoy.reloadable_features.test_feature_false"));
}

// Test the admin handler stubs used in validation
TEST(ValidationTest, Admin) {
  auto local_address =
      Network::Test::getCanonicalLoopbackAddress(TestEnvironment::getIpVersionsForTest()[0]);

  ValidationAdmin admin(local_address);
  std::string empty = "";
  Server::Admin::HandlerCb cb;
  EXPECT_TRUE(admin.addHandler(empty, empty, cb, false, false));
  EXPECT_TRUE(admin.removeHandler(empty));
  EXPECT_EQ(1, admin.concurrency());
  admin.socket();
}

INSTANTIATE_TEST_SUITE_P(
    AllConfigs, RuntimeFeatureValidationServerTest,
    ::testing::ValuesIn(RuntimeFeatureValidationServerTest::getAllConfigFiles()));

TEST_P(JsonApplicationLogsValidationServerTest, BootstrapApplicationLogsAndCLIThrows) {
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  EXPECT_CALL(options_, logFormatSet()).WillRepeatedly(Return(true));
  EXPECT_THROW_WITH_MESSAGE(
      ValidationInstance server(options_, time_system.timeSystem(),
                                Network::Address::InstanceConstSharedPtr(), stats_store,
                                access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                                Filesystem::fileSystemForTest()),
      EnvoyException,
      "Only one of ApplicationLogConfig.log_format or CLI option --log-format can be specified.");
}

TEST_P(JsonApplicationLogsValidationServerTest, JsonApplicationLogs) {
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  ValidationInstance server(options_, time_system.timeSystem(),
                            Network::Address::InstanceConstSharedPtr(), stats_store,
                            access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                            Filesystem::fileSystemForTest());

  Envoy::Logger::Registry::setLogLevel(Logger::Levels::info);
  MockLogSink sink(Envoy::Logger::Registry::getSink());
  EXPECT_CALL(sink, log(_, _)).WillOnce([](auto msg, auto& log) {
    EXPECT_THAT(msg, HasSubstr("{\"MessageFromProto\":\"hello\"}"));
    EXPECT_EQ(log.logger_name, "misc");
  });

  ENVOY_LOG_MISC(info, "hello");
  server.shutdown();
}

INSTANTIATE_TEST_SUITE_P(
    AllConfigs, JsonApplicationLogsValidationServerTest,
    ::testing::ValuesIn(JsonApplicationLogsValidationServerTest::getAllConfigFiles()));

TEST_P(JsonApplicationLogsValidationServerForbiddenFlagvTest, TestForbiddenFlag) {
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  EXPECT_THROW_WITH_MESSAGE(
      ValidationInstance server(options_, time_system.timeSystem(),
                                Network::Address::InstanceConstSharedPtr(), stats_store,
                                access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                                Filesystem::fileSystemForTest()),
      EnvoyException,
      "setJsonLogFormat error: INVALID_ARGUMENT: Usage of %v is unavailable for JSON log formats");
}

INSTANTIATE_TEST_SUITE_P(
    AllConfigs, JsonApplicationLogsValidationServerForbiddenFlagvTest,
    ::testing::ValuesIn(
        JsonApplicationLogsValidationServerForbiddenFlagvTest::getAllConfigFiles()));

TEST_P(JsonApplicationLogsValidationServerForbiddenFlagUnderscoreTest, TestForbiddenFlag) {
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  EXPECT_THROW_WITH_MESSAGE(
      ValidationInstance server(options_, time_system.timeSystem(),
                                Network::Address::InstanceConstSharedPtr(), stats_store,
                                access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                                Filesystem::fileSystemForTest()),
      EnvoyException,
      "setJsonLogFormat error: INVALID_ARGUMENT: Usage of %_ is unavailable for JSON log formats");
}

INSTANTIATE_TEST_SUITE_P(
    AllConfigs, JsonApplicationLogsValidationServerForbiddenFlagUnderscoreTest,
    ::testing::ValuesIn(
        JsonApplicationLogsValidationServerForbiddenFlagUnderscoreTest::getAllConfigFiles()));

TEST_P(TextApplicationLogsValidationServerTest, TextApplicationLogs) {
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  ValidationInstance server(options_, time_system.timeSystem(),
                            Network::Address::InstanceConstSharedPtr(), stats_store,
                            access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                            Filesystem::fileSystemForTest());

  Envoy::Logger::Registry::setLogLevel(Logger::Levels::info);
  MockLogSink sink(Envoy::Logger::Registry::getSink());
  EXPECT_CALL(sink, log(_, _)).WillOnce([](auto msg, auto& log) {
    EXPECT_THAT(msg, HasSubstr("[lvl: info][msg: hello]"));
    EXPECT_EQ(log.logger_name, "misc");
  });

  ENVOY_LOG_MISC(info, "hello");
  server.shutdown();
}

INSTANTIATE_TEST_SUITE_P(
    AllConfigs, TextApplicationLogsValidationServerTest,
    ::testing::ValuesIn(TextApplicationLogsValidationServerTest::getAllConfigFiles()));

class BootstrapExtensionValidationServerTest : public ValidationServerTest {
public:
  static void SetUpTestSuite() { // NOLINT(readability-identifier-naming)
    setupTestDirectory();
  }

  static void setupTestDirectory() {
    directory_ = TestEnvironment::runfilesPath("test/server/config_validation/test_data/");
  }

  static const std::vector<std::string> getAllConfigFiles() {
    setupTestDirectory();
    return {"bootstrap_extensions.yaml"};
  }
};

// Verify that bootstrap extensions are created during validation mode.
TEST_P(BootstrapExtensionValidationServerTest, BootstrapExtensionsCreatedDuringValidation) {
  testing::NiceMock<Configuration::MockBootstrapExtensionFactory> mock_factory;
  EXPECT_CALL(mock_factory, createEmptyConfigProto()).WillRepeatedly([]() {
    return std::make_unique<test::common::config::DummyConfig>();
  });
  EXPECT_CALL(mock_factory, name()).WillRepeatedly(Return("envoy_test.bootstrap.foo"));

  auto mock_extension = std::make_unique<MockBootstrapExtension>();
  // Lifecycle callbacks must NOT be invoked during validation.
  EXPECT_CALL(*mock_extension, onServerInitialized(_)).Times(0);
  EXPECT_CALL(*mock_extension, onWorkerThreadInitialized()).Times(0);

  EXPECT_CALL(mock_factory, createBootstrapExtension(_, _))
      .WillOnce([&](const Protobuf::Message& config,
                    Configuration::ServerFactoryContext&) -> BootstrapExtensionCreationResult {
        const auto* proto = dynamic_cast<const test::common::config::DummyConfig*>(&config);
        EXPECT_NE(nullptr, proto);
        EXPECT_EQ(proto->a(), "foo");
        return BootstrapExtensionPtr{std::move(mock_extension)};
      });

  Registry::InjectFactory<Configuration::BootstrapExtensionFactory> registered_factory(
      mock_factory);

  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  ValidationInstance server(options_, time_system.timeSystem(),
                            Network::Address::InstanceConstSharedPtr(), stats_store,
                            access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                            Filesystem::fileSystemForTest());
  server.shutdown();
}

// Verify that the runtime exists when bootstrap extensions are created, so that an extension can
// watch runtime keys while it is created.
TEST_P(BootstrapExtensionValidationServerTest, BootstrapExtensionCanUseRuntimeWhenCreated) {
  testing::NiceMock<Configuration::MockBootstrapExtensionFactory> mock_factory;
  EXPECT_CALL(mock_factory, createEmptyConfigProto()).WillRepeatedly([]() {
    return std::make_unique<test::common::config::DummyConfig>();
  });
  EXPECT_CALL(mock_factory, name()).WillRepeatedly(Return("envoy_test.bootstrap.foo"));

  Common::CallbackHandlePtr update_handle;
  EXPECT_CALL(mock_factory, createBootstrapExtension(_, _))
      .WillOnce(
          [&](const Protobuf::Message&,
              Configuration::ServerFactoryContext& context) -> BootstrapExtensionCreationResult {
            update_handle = context.runtime().addUpdateCallback([]() {});
            EXPECT_NE(nullptr, context.runtime().threadsafeSnapshot());
            return BootstrapExtensionPtr{std::make_unique<MockBootstrapExtension>()};
          });

  Registry::InjectFactory<Configuration::BootstrapExtensionFactory> registered_factory(
      mock_factory);

  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  ValidationInstance server(options_, time_system.timeSystem(),
                            Network::Address::InstanceConstSharedPtr(), stats_store,
                            access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                            Filesystem::fileSystemForTest());
  EXPECT_NE(nullptr, update_handle);
  server.shutdown();
}

// Verify that a bootstrap extension factory throwing an error causes validation to fail.
TEST_P(BootstrapExtensionValidationServerTest, BootstrapExtensionThrowingFailsValidation) {
  testing::NiceMock<Configuration::MockBootstrapExtensionFactory> mock_factory;
  EXPECT_CALL(mock_factory, createEmptyConfigProto()).WillRepeatedly([]() {
    return std::make_unique<test::common::config::DummyConfig>();
  });
  EXPECT_CALL(mock_factory, name()).WillRepeatedly(Return("envoy_test.bootstrap.foo"));
  EXPECT_CALL(mock_factory, createBootstrapExtension(_, _))
      .WillOnce([](const Protobuf::Message&,
                   Configuration::ServerFactoryContext&) -> BootstrapExtensionCreationResult {
        return absl::InvalidArgumentError("Unable to initiate mock_bootstrap_extension.");
      });

  Registry::InjectFactory<Configuration::BootstrapExtensionFactory> registered_factory(
      mock_factory);

  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  EXPECT_THROW_WITH_MESSAGE(
      ValidationInstance server(options_, time_system.timeSystem(),
                                Network::Address::InstanceConstSharedPtr(), stats_store,
                                access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                                Filesystem::fileSystemForTest()),
      EnvoyException, "Unable to initiate mock_bootstrap_extension.");
}

// Verify that an unknown bootstrap extension factory causes validation to fail.
TEST_P(BootstrapExtensionValidationServerTest, UnknownBootstrapExtensionFailsValidation) {
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  EXPECT_THROW_WITH_REGEX(
      ValidationInstance server(options_, time_system.timeSystem(),
                                Network::Address::InstanceConstSharedPtr(), stats_store,
                                access_log_lock, component_factory_, Thread::threadFactoryForTest(),
                                Filesystem::fileSystemForTest()),
      EnvoyException,
      "Didn't find a registered implementation for 'envoy_test.bootstrap.foo' "
      "with type URL: 'test.common.config.DummyConfig'");
}

// Verify that validateConfig returns false when a bootstrap extension factory is unknown.
TEST_P(BootstrapExtensionValidationServerTest, ValidateConfigReturnsFalseForBadExtension) {
  EXPECT_FALSE(validateConfig(options_, Network::Address::InstanceConstSharedPtr(),
                              component_factory_, Thread::threadFactoryForTest(),
                              Filesystem::fileSystemForTest()));
}

// Verify that validateConfig returns true when bootstrap extensions are valid.
TEST_P(BootstrapExtensionValidationServerTest, ValidateConfigReturnsTrueForValidExtension) {
  testing::NiceMock<Configuration::MockBootstrapExtensionFactory> mock_factory;
  EXPECT_CALL(mock_factory, createEmptyConfigProto()).WillRepeatedly([]() {
    return std::make_unique<test::common::config::DummyConfig>();
  });
  EXPECT_CALL(mock_factory, name()).WillRepeatedly(Return("envoy_test.bootstrap.foo"));
  EXPECT_CALL(mock_factory, createBootstrapExtension(_, _))
      .WillOnce([](const Protobuf::Message&,
                   Configuration::ServerFactoryContext&) -> BootstrapExtensionCreationResult {
        return BootstrapExtensionPtr{std::make_unique<MockBootstrapExtension>()};
      });

  Registry::InjectFactory<Configuration::BootstrapExtensionFactory> registered_factory(
      mock_factory);

  EXPECT_TRUE(validateConfig(options_, Network::Address::InstanceConstSharedPtr(),
                             component_factory_, Thread::threadFactoryForTest(),
                             Filesystem::fileSystemForTest()));
}

INSTANTIATE_TEST_SUITE_P(
    AllConfigs, BootstrapExtensionValidationServerTest,
    ::testing::ValuesIn(BootstrapExtensionValidationServerTest::getAllConfigFiles()));

class TrackingThreadLocalObject : public ThreadLocal::ThreadLocalObject {
public:
  explicit TrackingThreadLocalObject(bool& destroyed) : destroyed_(destroyed) {}
  ~TrackingThreadLocalObject() override { destroyed_ = true; }

private:
  bool& destroyed_;
};

class TrackingListenerManager : public ListenerManagerImpl {
public:
  TrackingListenerManager(Instance& server, WorkerFactory& worker_factory,
                          bool enable_dispatcher_stats, Quic::QuicStatNames& quic_stat_names,
                          std::function<void(Instance&)> on_destroy)
      : ListenerManagerImpl(server, std::make_unique<ValidationListenerComponentFactory>(server),
                            worker_factory, enable_dispatcher_stats, quic_stat_names),
        server_(server), on_destroy_(std::move(on_destroy)) {}

  ~TrackingListenerManager() override { on_destroy_(server_); }

private:
  Instance& server_;
  std::function<void(Instance&)> on_destroy_;
};

class TrackingListenerManagerFactory : public ValidationListenerManagerFactoryImpl {
public:
  explicit TrackingListenerManagerFactory(std::function<void(Instance&)> on_destroy)
      : on_destroy_(std::move(on_destroy)) {}

  std::unique_ptr<ListenerManager>
  createListenerManager(const Protobuf::Message&, Instance& server,
                        std::unique_ptr<ListenerComponentFactory>&& factory,
                        WorkerFactory& worker_factory, bool enable_dispatcher_stats,
                        Quic::QuicStatNames& quic_stat_names) override {
    ASSERT(!factory);
    return std::make_unique<TrackingListenerManager>(
        server, worker_factory, enable_dispatcher_stats, quic_stat_names, on_destroy_);
  }

private:
  std::function<void(Instance&)> on_destroy_;
};

// Verify that shutdown() destroys the listener manager before shutting down the cluster manager
// and thread-local storage, so listener-owned xDS subscriptions unsubscribe while gRPC muxes and
// thread-local gRPC streams are still alive.
TEST(ValidationInstanceShutdownTest, DestroysListenerManagerBeforeClusterManagerAndThreadLocal) {
  bool listener_manager_destroyed = false;
  bool tls_destroyed = false;
  bool cluster_manager_shutdown_at_destroy = false;
  bool tls_destroyed_at_destroy = false;

  TrackingListenerManagerFactory factory([&](Instance& server) {
    listener_manager_destroyed = true;
    cluster_manager_shutdown_at_destroy = server.clusterManager().isShutdown();
    tls_destroyed_at_destroy = tls_destroyed;
  });
  Registry::InjectFactory<ListenerManagerFactory> registered_factory(factory);

  testing::NiceMock<MockOptions> options;
  options.config_yaml_ = "node: {id: test}";
  TestComponentFactory component_factory;
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;
  DangerousDeprecatedTestTime time_system;
  ValidationInstance server(options, time_system.timeSystem(),
                            Network::Address::InstanceConstSharedPtr(), stats_store,
                            access_log_lock, component_factory, Thread::threadFactoryForTest(),
                            Filesystem::fileSystemForTest());

  ThreadLocal::SlotSharedPtr tls_slot = server.threadLocal().allocateSlot();
  tls_slot->set([&](Event::Dispatcher&) {
    return std::make_shared<TrackingThreadLocalObject>(tls_destroyed);
  });

  EXPECT_FALSE(listener_manager_destroyed);
  EXPECT_FALSE(tls_destroyed);

  server.shutdown();

  EXPECT_TRUE(listener_manager_destroyed);
  EXPECT_FALSE(cluster_manager_shutdown_at_destroy);
  EXPECT_FALSE(tls_destroyed_at_destroy);
  EXPECT_TRUE(server.clusterManager().isShutdown());
  EXPECT_TRUE(tls_destroyed);
}

#ifdef ENVOY_GOOGLE_GRPC
// Regression test for tearing down an inline route config with VHDS over Google gRPC, which starts
// its subscription synchronously during listener construction and unsubscribes on destruction.
TEST(ValidationInstanceShutdownTest, ValidateConfigWithVhdsOverGoogleGrpc) {
  testing::NiceMock<MockOptions> options;
  options.config_yaml_ = R"EOF(
node:
  id: test
  cluster: test
static_resources:
  listeners:
  - name: listener_0
    address:
      socket_address:
        address: 127.0.0.1
        port_value: 0
    filter_chains:
    - filters:
      - name: envoy.filters.network.http_connection_manager
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager
          stat_prefix: ingress_http
          route_config:
            name: test_route
            vhds:
              config_source:
                resource_api_version: V3
                api_config_source:
                  api_type: DELTA_GRPC
                  transport_api_version: V3
                  grpc_services:
                  - google_grpc:
                      target_uri: "127.0.0.1:0"
                      stat_prefix: vhds
          http_filters:
          - name: envoy.filters.http.router
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
)EOF";
  TestComponentFactory component_factory;
  EXPECT_TRUE(validateConfig(options, Network::Address::InstanceConstSharedPtr(), component_factory,
                             Thread::threadFactoryForTest(), Filesystem::fileSystemForTest()));
}
#endif

} // namespace
} // namespace Server
} // namespace Envoy

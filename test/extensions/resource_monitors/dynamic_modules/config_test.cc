#include <functional>
#include <memory>
#include <string>

#include "envoy/extensions/resource_monitors/dynamic_modules/v3/dynamic_modules.pb.h"
#include "envoy/registry/registry.h"

#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/resource_monitors/dynamic_modules/config.h"
#include "source/server/resource_monitor_config_impl.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/options.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace ResourceMonitors {
namespace DynamicModules {
namespace {

using ::Envoy::StatusHelpers::HasStatus;
using testing::HasSubstr;

using DynamicModuleResourceMonitorProto =
    envoy::extensions::resource_monitors::dynamic_modules::v3::DynamicModuleResourceMonitor;

class MockResourceUpdateCallbacks : public Server::ResourceUpdateCallbacks {
public:
  MOCK_METHOD(void, onSuccess, (const Server::ResourceUsage& usage));
  MOCK_METHOD(void, onFailure, (const absl::Status& error));
};

class DynamicModuleResourceMonitorFactoryTest : public testing::Test {
public:
  DynamicModuleResourceMonitorFactoryTest()
      : api_(Api::createApiForTest()),
        context_(dispatcher_, options_, *api_, ProtobufMessage::getStrictValidationVisitor(),
                 runtime_) {}

  static DynamicModuleResourceMonitorProto makeProto(const std::string& module_name,
                                                     const std::string& language,
                                                     const std::string& resource_monitor_name) {
    DynamicModuleResourceMonitorProto proto_config;
    proto_config.mutable_dynamic_module_config()->mutable_module()->mutable_local()->set_filename(
        Extensions::DynamicModules::testSharedObjectPath(module_name, language));
    proto_config.mutable_dynamic_module_config()->set_do_not_close(true);
    proto_config.set_resource_monitor_name(resource_monitor_name);
    return proto_config;
  }

  // Monitors the memory of the given C module, with no heap size.
  static DynamicModuleResourceMonitorProto makeMemoryProto(const std::string& module_name) {
    auto proto_config = makeProto(module_name, "c", "");
    proto_config.mutable_memory_usage();
    return proto_config;
  }

  // Sets the reserved bytes that the program_memory_usage C module reports.
  static void setReservedBytes(uint64_t reserved_bytes) {
    // The monitors and this load share one dlopen of the same path.
    auto module = Extensions::DynamicModules::newDynamicModule(
        Extensions::DynamicModules::testSharedObjectPath("program_memory_usage", "c"),
        /*do_not_close=*/true);
    ASSERT_OK(module.status());
    auto set_memory_usage =
        module.value()->getFunctionPointer<void (*)(bool, uint64_t, uint64_t)>("set_memory_usage");
    ASSERT_OK(set_memory_usage.status());
    set_memory_usage.value()(/*tracks=*/true, reserved_bytes, /*refused=*/0);
  }

  absl::StatusOr<Server::ResourceMonitorPtr>
  createMonitor(const DynamicModuleResourceMonitorProto& proto_config) {
    return factory_.createResourceMonitor(proto_config, context_);
  }

  // Returns a function that reads how often the destroy hook of a C module ran. The function holds
  // the module, which keeps the counter alive because the monitor and the function share one
  // dlopen of the same path.
  static std::function<int()> configDestroyCounter(const std::string& module_name) {
    using GetConfigDestroyCountFuncType = int (*)(void);
    auto module = Extensions::DynamicModules::newDynamicModule(
        Extensions::DynamicModules::testSharedObjectPath(module_name, "c"),
        /*do_not_close=*/true);
    EXPECT_TRUE(module.ok());
    auto destroy_count =
        module.value()->getFunctionPointer<GetConfigDestroyCountFuncType>("getConfigDestroyCount");
    EXPECT_TRUE(destroy_count.ok());
    return [module = std::shared_ptr(std::move(module.value())), count = destroy_count.value()]() {
      return count();
    };
  }

  DynamicModuleResourceMonitorFactory factory_;
  Api::ApiPtr api_;
  testing::StrictMock<Event::MockDispatcher> dispatcher_;
  testing::StrictMock<Server::MockOptions> options_;
  testing::StrictMock<Runtime::MockLoader> runtime_;
  Server::Configuration::ResourceMonitorFactoryContextImpl context_;
};

TEST_F(DynamicModuleResourceMonitorFactoryTest, FactoryIsRegistered) {
  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.dynamic_modules");
  ASSERT_NE(nullptr, factory);
  EXPECT_EQ("envoy.resource_monitors.dynamic_modules", factory->name());
  EXPECT_NE(nullptr, dynamic_cast<DynamicModuleResourceMonitorProto*>(
                         factory->createEmptyConfigProto().get()));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, CreatesMonitor) {
  auto proto_config = makeProto("resource_monitor_test", "rust", "runtime_pressure");
  Protobuf::StringValue runtime_key;
  runtime_key.set_value("test.pressure");
  ASSERT_TRUE(proto_config.mutable_resource_monitor_config()->PackFrom(runtime_key));

  auto monitor = createMonitor(proto_config);
  ASSERT_OK(monitor.status());
  ASSERT_NE(nullptr, monitor.value());
  EXPECT_EQ(nullptr, dynamic_cast<Server::SynchronousFeedbackResourceMonitor*>(monitor->get()));

  // The server runtime is not reachable here, so the module reports the default pressure.
  testing::StrictMock<MockResourceUpdateCallbacks> callbacks;
  EXPECT_CALL(callbacks, onSuccess(Server::ResourceUsage{0}));
  monitor.value()->updateResourceUsage(callbacks);
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, CreatesSynchronousFeedbackMonitor) {
  auto monitor = createMonitor(makeProto("resource_monitor_synchronous_feedback", "c", "monitor"));
  ASSERT_OK(monitor.status());
  auto* synchronous_feedback_monitor =
      dynamic_cast<Server::SynchronousFeedbackResourceMonitor*>(monitor->get());
  ASSERT_NE(nullptr, synchronous_feedback_monitor);
  EXPECT_EQ(Server::ResourceUsage{0.25}, synchronous_feedback_monitor->getResourceUsage());

  // The refresh reads the same pressure rather than calling the update hook of the module.
  testing::StrictMock<MockResourceUpdateCallbacks> callbacks;
  EXPECT_CALL(callbacks, onSuccess(Server::ResourceUsage{0.25}));
  synchronous_feedback_monitor->updateResourceUsage(callbacks);
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, SynchronousFeedbackMissingGetResourceUsage) {
  const std::string module_name =
      "resource_monitor_synchronous_feedback_missing_get_resource_usage";
  auto config_destroy_count = configDestroyCounter(module_name);
  const int destroyed_before = config_destroy_count();
  EXPECT_THAT(
      createMonitor(makeProto(module_name, "c", "monitor")).status().message(),
      HasSubstr(
          "Failed to resolve symbol envoy_dynamic_module_on_resource_monitor_get_resource_usage"));
  // Envoy rejects the configuration only after the module created its own, so it destroys it.
  EXPECT_EQ(destroyed_before + 1, config_destroy_count());
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, SynchronousFeedbackWithoutLoadAccepted) {
  auto monitor = createMonitor(
      makeProto("resource_monitor_synchronous_feedback_missing_load_accepted", "c", "monitor"));
  ASSERT_OK(monitor.status());
  EXPECT_NE(nullptr, dynamic_cast<Server::SynchronousFeedbackResourceMonitor*>(monitor->get()));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, PassesEmptyConfigWhenUnset) {
  // The module accepts the empty_config name only with an empty configuration.
  auto proto_config = makeProto("resource_monitor_test", "rust", "empty_config");
  EXPECT_OK(createMonitor(proto_config).status());

  Protobuf::StringValue config;
  config.set_value("x");
  ASSERT_TRUE(proto_config.mutable_resource_monitor_config()->PackFrom(config));
  EXPECT_THAT(createMonitor(proto_config).status(),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        "Failed to initialize dynamic module resource monitor config"));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, ModuleRejectsName) {
  EXPECT_THAT(createMonitor(makeProto("resource_monitor_test", "rust", "unknown")).status(),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        "Failed to initialize dynamic module resource monitor config"));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, ModulePanicsWhileCreatingConfig) {
  EXPECT_THAT(createMonitor(makeProto("resource_monitor_test", "rust", "panic")).status(),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        "Failed to initialize dynamic module resource monitor config"));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, ModuleNotFound) {
  DynamicModuleResourceMonitorProto proto_config;
  proto_config.mutable_dynamic_module_config()->set_name("does_not_exist");
  proto_config.set_resource_monitor_name("monitor");
  EXPECT_THAT(createMonitor(proto_config).status().message(),
              HasSubstr("Failed to load dynamic module"));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, RemoteModuleSourceRejected) {
  DynamicModuleResourceMonitorProto proto_config;
  auto* remote = proto_config.mutable_dynamic_module_config()->mutable_module()->mutable_remote();
  remote->mutable_http_uri()->set_uri("http://example.com/libresource_monitor_test.so");
  remote->mutable_http_uri()->set_cluster("cluster");
  remote->mutable_http_uri()->mutable_timeout()->set_seconds(1);
  remote->set_sha256("0123456789abcdef");
  proto_config.set_resource_monitor_name("monitor");
  EXPECT_THAT(createMonitor(proto_config).status(),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        "Remote module sources require a factory context"));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MissingConfigNew) {
  EXPECT_THAT(
      createMonitor(makeProto("resource_monitor_missing_config_new", "c", "monitor"))
          .status()
          .message(),
      HasSubstr("Failed to resolve symbol envoy_dynamic_module_on_resource_monitor_config_new"));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MissingConfigDestroy) {
  EXPECT_THAT(
      createMonitor(makeProto("resource_monitor_missing_config_destroy", "c", "monitor"))
          .status()
          .message(),
      HasSubstr(
          "Failed to resolve symbol envoy_dynamic_module_on_resource_monitor_config_destroy"));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MissingUpdateResourceUsage) {
  const std::string module_name = "resource_monitor_missing_update_resource_usage";
  auto config_destroy_count = configDestroyCounter(module_name);
  const int destroyed_before = config_destroy_count();
  EXPECT_THAT(createMonitor(makeProto(module_name, "c", "monitor")).status().message(),
              HasSubstr("Failed to resolve symbol "
                        "envoy_dynamic_module_on_resource_monitor_update_resource_usage"));
  // Envoy rejects the configuration only after the module created its own, so it destroys it.
  EXPECT_EQ(destroyed_before + 1, config_destroy_count());
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, InvalidResourceMonitorConfig) {
  auto proto_config = makeProto("resource_monitor_no_op", "c", "monitor");
  proto_config.mutable_resource_monitor_config()->set_type_url(
      "type.googleapis.com/google.protobuf.Struct");
  proto_config.mutable_resource_monitor_config()->set_value("\x0f");
  EXPECT_THAT(createMonitor(proto_config).status(),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        HasSubstr("Failed to parse resource monitor config: ")));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MissingResourceMonitorName) {
  auto proto_config = makeProto("resource_monitor_no_op", "c", "monitor");
  proto_config.clear_resource_monitor_name();
  EXPECT_THAT(createMonitor(proto_config).status(),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        "resource_monitor_name is required without memory_usage"));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, CreatesMemoryMonitor) {
  setReservedBytes(1024);
  auto proto_config = makeMemoryProto("program_memory_usage");
  proto_config.mutable_memory_usage()->mutable_max_heap_size_bytes()->set_value(8192);
  auto monitor = createMonitor(proto_config);
  ASSERT_OK(monitor.status());
  auto* synchronous_feedback_monitor =
      dynamic_cast<Server::SynchronousFeedbackResourceMonitor*>(monitor->get());
  ASSERT_NE(nullptr, synchronous_feedback_monitor);

  setReservedBytes(2048);
  EXPECT_EQ(Server::ResourceUsage{0.25}, synchronous_feedback_monitor->getResourceUsage());
  testing::StrictMock<MockResourceUpdateCallbacks> callbacks;
  EXPECT_CALL(callbacks, onSuccess(Server::ResourceUsage{0.25}));
  EXPECT_LOG_NOT_CONTAINS("warn", "does not report its memory usage",
                          synchronous_feedback_monitor->updateResourceUsage(callbacks));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MemoryMonitorDefaultsHeapSizeToMemoryLimit) {
  // The module accepts the limit and reports 4096 reserved bytes.
  auto proto_config = makeMemoryProto("program_memory_limit");
  proto_config.mutable_dynamic_module_config()->mutable_memory_limit_bytes()->set_value(16384);
  auto monitor = createMonitor(proto_config);
  ASSERT_OK(monitor.status());
  auto* synchronous_feedback_monitor =
      dynamic_cast<Server::SynchronousFeedbackResourceMonitor*>(monitor->get());
  ASSERT_NE(nullptr, synchronous_feedback_monitor);
  EXPECT_EQ(Server::ResourceUsage{0.25}, synchronous_feedback_monitor->getResourceUsage());

  // An explicit heap size takes precedence over the limit.
  proto_config.mutable_memory_usage()->mutable_max_heap_size_bytes()->set_value(8192);
  monitor = createMonitor(proto_config);
  ASSERT_OK(monitor.status());
  synchronous_feedback_monitor =
      dynamic_cast<Server::SynchronousFeedbackResourceMonitor*>(monitor->get());
  ASSERT_NE(nullptr, synchronous_feedback_monitor);
  EXPECT_EQ(Server::ResourceUsage{0.5}, synchronous_feedback_monitor->getResourceUsage());
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MemoryMonitorKeepsItsOwnLimitUnderStricterRequest) {
  auto proto_config = makeMemoryProto("program_memory_limit");
  proto_config.mutable_dynamic_module_config()->mutable_memory_limit_bytes()->set_value(16384);
  auto monitor = createMonitor(proto_config);
  ASSERT_OK(monitor.status());
  auto* synchronous_feedback_monitor =
      dynamic_cast<Server::SynchronousFeedbackResourceMonitor*>(monitor->get());
  ASSERT_NE(nullptr, synchronous_feedback_monitor);

  // Another configuration of the module requests a stricter limit, which the module enforces while
  // the pressure stays relative to the limit that the monitor requests.
  Extensions::DynamicModules::ProtoDynamicModuleConfig stricter_config =
      proto_config.dynamic_module_config();
  stricter_config.mutable_memory_limit_bytes()->set_value(8192);
  auto stricter = Extensions::DynamicModules::newDynamicModuleByConfig(stricter_config, "filter");
  ASSERT_OK(stricter.status());
  const auto get_limit =
      stricter->loaded->getFunctionPointer<uint64_t (*)()>("program_memory_limit_get_limit");
  ASSERT_OK(get_limit.status());
  EXPECT_EQ(8192U, get_limit.value()());
  EXPECT_EQ(Server::ResourceUsage{0.25}, synchronous_feedback_monitor->getResourceUsage());

  // Releasing the stricter configuration returns the module to the limit of the monitor.
  stricter->loaded.reset();
  EXPECT_EQ(16384U, get_limit.value()());
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MemoryMonitorRequiresHeapSizeOrMemoryLimit) {
  EXPECT_THAT(createMonitor(makeMemoryProto("program_memory_usage")).status(),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        "memory_usage requires max_heap_size_bytes or the memory_limit_bytes of "
                        "dynamic_module_config"));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MemoryMonitorRejectsResourceMonitorFields) {
  auto proto_config = makeMemoryProto("program_memory_usage");
  proto_config.mutable_memory_usage()->mutable_max_heap_size_bytes()->set_value(8192);
  proto_config.set_resource_monitor_name("monitor");
  EXPECT_THAT(createMonitor(proto_config).status(),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        "resource_monitor_name and resource_monitor_config must not be set with "
                        "memory_usage"));

  proto_config.clear_resource_monitor_name();
  Protobuf::StringValue config;
  config.set_value("x");
  ASSERT_TRUE(proto_config.mutable_resource_monitor_config()->PackFrom(config));
  EXPECT_THAT(createMonitor(proto_config).status(),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        "resource_monitor_name and resource_monitor_config must not be set with "
                        "memory_usage"));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MemoryMonitorRejectsModuleWithoutMemoryUsageHook) {
  auto proto_config = makeMemoryProto("resource_monitor_no_op");
  proto_config.mutable_memory_usage()->mutable_max_heap_size_bytes()->set_value(8192);
  EXPECT_THAT(createMonitor(proto_config).status(),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        "Failed to create the memory resource monitor: the dynamic module does "
                        "not export envoy_dynamic_module_on_program_get_memory_usage, so it does "
                        "not report its memory usage"));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MemoryMonitorModuleNotFound) {
  DynamicModuleResourceMonitorProto proto_config;
  proto_config.mutable_dynamic_module_config()->set_name("does_not_exist");
  proto_config.mutable_memory_usage()->mutable_max_heap_size_bytes()->set_value(8192);
  EXPECT_THAT(createMonitor(proto_config).status().message(),
              HasSubstr("Failed to load dynamic module"));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MemoryMonitorRemoteModuleSourceRejected) {
  DynamicModuleResourceMonitorProto proto_config;
  auto* remote = proto_config.mutable_dynamic_module_config()->mutable_module()->mutable_remote();
  remote->mutable_http_uri()->set_uri("http://example.com/libprogram_memory_usage.so");
  remote->mutable_http_uri()->set_cluster("cluster");
  remote->mutable_http_uri()->mutable_timeout()->set_seconds(1);
  remote->set_sha256("0123456789abcdef");
  proto_config.mutable_memory_usage()->mutable_max_heap_size_bytes()->set_value(8192);
  EXPECT_THAT(createMonitor(proto_config).status(),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        "Remote module sources require a factory context"));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MemoryMonitorRejectedMemoryLimit) {
  // The module rejects a limit below the 4096 bytes that it reserves.
  auto proto_config = makeMemoryProto("program_memory_limit");
  proto_config.mutable_dynamic_module_config()->mutable_memory_limit_bytes()->set_value(1024);
  EXPECT_THAT(createMonitor(proto_config).status(),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        HasSubstr("Failed to set the memory limit of 1024 bytes")));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MemoryMonitorRejectsZeroHeapSize) {
  auto proto_config = makeMemoryProto("program_memory_usage");
  proto_config.mutable_memory_usage()->mutable_max_heap_size_bytes()->set_value(0);
  EXPECT_THROW_WITH_REGEX(std::ignore = createMonitor(proto_config), EnvoyException,
                          "MaxHeapSizeBytes");
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MemoryMonitorCallsNoResourceMonitorHook) {
  // The module implements every resource monitor hook and counts their calls.
  auto module = Extensions::DynamicModules::newDynamicModule(
      Extensions::DynamicModules::testSharedObjectPath("resource_monitor_memory_usage", "c"),
      /*do_not_close=*/true);
  ASSERT_OK(module.status());
  const auto hook_calls =
      module.value()->getFunctionPointer<int (*)()>("get_resource_monitor_hook_calls");
  ASSERT_OK(hook_calls.status());
  const int hook_calls_before = hook_calls.value()();

  auto proto_config = makeMemoryProto("resource_monitor_memory_usage");
  proto_config.mutable_memory_usage()->mutable_max_heap_size_bytes()->set_value(8192);
  auto monitor = createMonitor(proto_config);
  ASSERT_OK(monitor.status());
  auto* synchronous_feedback_monitor =
      dynamic_cast<Server::SynchronousFeedbackResourceMonitor*>(monitor->get());
  ASSERT_NE(nullptr, synchronous_feedback_monitor);
  EXPECT_EQ(Server::ResourceUsage{0.25}, synchronous_feedback_monitor->getResourceUsage());
  testing::StrictMock<MockResourceUpdateCallbacks> callbacks;
  EXPECT_CALL(callbacks, onSuccess(Server::ResourceUsage{0.25}));
  synchronous_feedback_monitor->updateResourceUsage(callbacks);
  synchronous_feedback_monitor->onLoadAccepted("envoy.load_shed_points.tcp_listener_accept");
  monitor->reset();
  EXPECT_EQ(hook_calls_before, hook_calls.value()());
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MemoryMonitorWarnsWhenModuleDoesNotReport) {
  // A Rust module exports the memory usage hook, which reports nothing until the module passes a
  // source to memory::report_memory_usage, which this module never does.
  DynamicModuleResourceMonitorProto proto_config;
  proto_config.mutable_dynamic_module_config()->mutable_module()->mutable_local()->set_filename(
      Extensions::DynamicModules::testSharedObjectPath("resource_monitor_test", "rust"));
  proto_config.mutable_dynamic_module_config()->set_do_not_close(true);
  proto_config.mutable_memory_usage()->mutable_max_heap_size_bytes()->set_value(8192);
  auto monitor = createMonitor(proto_config);
  ASSERT_OK(monitor.status());

  testing::StrictMock<MockResourceUpdateCallbacks> callbacks;
  EXPECT_CALL(callbacks, onFailure(HasStatus(absl::StatusCode::kInternal,
                                             "the module does not report its memory usage")))
      .Times(2);
  EXPECT_LOG_CONTAINS("warn",
                      "The dynamic module of a memory resource monitor does not report its memory "
                      "usage",
                      monitor.value()->updateResourceUsage(callbacks));
  EXPECT_LOG_NOT_CONTAINS("warn", "does not report its memory usage",
                          monitor.value()->updateResourceUsage(callbacks));
}

TEST_F(DynamicModuleResourceMonitorFactoryTest, MissingDynamicModuleConfig) {
  auto proto_config = makeProto("resource_monitor_no_op", "c", "monitor");
  proto_config.clear_dynamic_module_config();
  EXPECT_THROW_WITH_REGEX(std::ignore = createMonitor(proto_config), EnvoyException,
                          "DynamicModuleConfig");
}

} // namespace
} // namespace DynamicModules
} // namespace ResourceMonitors
} // namespace Extensions
} // namespace Envoy

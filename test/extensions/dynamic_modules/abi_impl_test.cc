#include <thread>

#include "source/common/common/logger.h"
#include "source/extensions/dynamic_modules/abi/abi.h"

#include "test/mocks/server/overload_manager.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

using testing::Return;

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace {

// =============================================================================
// Validation Mode Tests
// =============================================================================

TEST(CommonAbiImplTest, IsValidationModeReturnsTrueInValidateMode) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context.options_, mode()).WillByDefault(Return(Server::Mode::Validate));

  ScopedThreadLocalServerContextSetter setter(context);
  EXPECT_TRUE(envoy_dynamic_module_callback_is_validation_mode());
}

TEST(CommonAbiImplTest, IsValidationModeReturnsFalseInServeMode) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context.options_, mode()).WillByDefault(Return(Server::Mode::Serve));

  ScopedThreadLocalServerContextSetter setter(context);
  EXPECT_FALSE(envoy_dynamic_module_callback_is_validation_mode());
}

TEST(CommonAbiImplTest, IsValidationModeReturnsFalseInInitOnlyMode) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context.options_, mode()).WillByDefault(Return(Server::Mode::InitOnly));

  ScopedThreadLocalServerContextSetter setter(context);
  EXPECT_FALSE(envoy_dynamic_module_callback_is_validation_mode());
}

// Verifies that `is_validation_mode` is fail-closed when called off the main thread.
TEST(CommonAbiImplTest, IsValidationModeOffMainThreadFailsClosed) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context.options_, mode()).WillByDefault(Return(Server::Mode::Validate));
  ScopedThreadLocalServerContextSetter setter(context);
  EXPECT_ENVOY_BUG(
      {
        std::thread t([] { EXPECT_FALSE(envoy_dynamic_module_callback_is_validation_mode()); });
        t.join();
      },
      "envoy_dynamic_module_callback_is_validation_mode must be called on the main thread");
}

// Verifies that `is_validation_mode` is fail-closed when called before the server context is
// installed.
TEST(CommonAbiImplTest, IsValidationModeBeforeServerContextFailsClosed) {
  EXPECT_ENVOY_BUG(EXPECT_FALSE(envoy_dynamic_module_callback_is_validation_mode()),
                   "envoy_dynamic_module_callback_is_validation_mode called before the server "
                   "context was initialized");
}

// =============================================================================
// Local Info Tests
// =============================================================================

TEST(CommonAbiImplTest, GetLocalInfoNodeName) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  context.local_info_.node_.set_id("node-1");
  ScopedThreadLocalServerContextSetter setter(context);
  envoy_dynamic_module_type_envoy_buffer buf;
  ASSERT_TRUE(envoy_dynamic_module_callback_get_local_info_node_name(&buf));
  EXPECT_EQ("node-1", std::string(buf.ptr, buf.length));
}

TEST(CommonAbiImplTest, GetLocalInfoNodeNameOffMainThreadFailsClosed) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ScopedThreadLocalServerContextSetter setter(context);
  EXPECT_ENVOY_BUG(
      {
        std::thread t([] {
          envoy_dynamic_module_type_envoy_buffer buf = {"stale", 5};
          EXPECT_FALSE(envoy_dynamic_module_callback_get_local_info_node_name(&buf));
          EXPECT_EQ(nullptr, buf.ptr);
          EXPECT_EQ(0, buf.length);
        });
        t.join();
      },
      "envoy_dynamic_module_callback_get_local_info_node_name must be called on the main thread");
}

TEST(CommonAbiImplTest, GetLocalInfoNodeNameBeforeServerContextFailsClosed) {
  envoy_dynamic_module_type_envoy_buffer buf = {"stale", 5};
  EXPECT_ENVOY_BUG(
      {
        EXPECT_FALSE(envoy_dynamic_module_callback_get_local_info_node_name(&buf));
        EXPECT_EQ(nullptr, buf.ptr);
        EXPECT_EQ(0, buf.length);
      },
      "envoy_dynamic_module_callback_get_local_info_node_name called before the server "
      "context was initialized");
}

TEST(CommonAbiImplTest, GetLocalInfoNodeClusterName) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  context.local_info_.node_.set_cluster("cluster-1");
  ScopedThreadLocalServerContextSetter setter(context);
  envoy_dynamic_module_type_envoy_buffer buf;
  ASSERT_TRUE(envoy_dynamic_module_callback_get_local_info_node_cluster_name(&buf));
  EXPECT_EQ("cluster-1", std::string(buf.ptr, buf.length));
}

TEST(CommonAbiImplTest, GetLocalInfoNodeClusterNameOffMainThreadFailsClosed) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ScopedThreadLocalServerContextSetter setter(context);
  EXPECT_ENVOY_BUG(
      {
        std::thread t([] {
          envoy_dynamic_module_type_envoy_buffer buf = {"stale", 5};
          EXPECT_FALSE(envoy_dynamic_module_callback_get_local_info_node_cluster_name(&buf));
          EXPECT_EQ(nullptr, buf.ptr);
          EXPECT_EQ(0, buf.length);
        });
        t.join();
      },
      "envoy_dynamic_module_callback_get_local_info_node_cluster_name must be called on the main "
      "thread");
}

TEST(CommonAbiImplTest, GetLocalInfoNodeClusterNameBeforeServerContextFailsClosed) {
  envoy_dynamic_module_type_envoy_buffer buf = {"stale", 5};
  EXPECT_ENVOY_BUG(
      {
        EXPECT_FALSE(envoy_dynamic_module_callback_get_local_info_node_cluster_name(&buf));
        EXPECT_EQ(nullptr, buf.ptr);
        EXPECT_EQ(0, buf.length);
      },
      "envoy_dynamic_module_callback_get_local_info_node_cluster_name called before the server "
      "context was initialized");
}

// =============================================================================
// Concurrency Tests
// =============================================================================

TEST(CommonAbiImplTest, GetConcurrencyReturnsConfiguredValue) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context.options_, concurrency()).WillByDefault(Return(4));

  ScopedThreadLocalServerContextSetter setter(context);
  EXPECT_EQ(4u, envoy_dynamic_module_callback_get_concurrency());
}

// Verifies that `get_concurrency` is fail-closed when called off the main thread.
TEST(CommonAbiImplTest, GetConcurrencyOffMainThreadFailsClosed) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context.options_, concurrency()).WillByDefault(Return(4));
  ScopedThreadLocalServerContextSetter setter(context);
  EXPECT_ENVOY_BUG(
      {
        std::thread t([] { EXPECT_EQ(0u, envoy_dynamic_module_callback_get_concurrency()); });
        t.join();
      },
      "envoy_dynamic_module_callback_get_concurrency must be called on the main thread");
}

// Verifies that `get_concurrency` is fail-closed when called before the server context is
// installed.
TEST(CommonAbiImplTest, GetConcurrencyBeforeServerContextFailsClosed) {
  EXPECT_ENVOY_BUG(EXPECT_EQ(0u, envoy_dynamic_module_callback_get_concurrency()),
                   "envoy_dynamic_module_callback_get_concurrency called before the server "
                   "context was initialized");
}

// =============================================================================
// Log Level Tests
// =============================================================================

// Verifies that `get_log_level` reflects the level configured on the dynamic modules logger for
// every level in the enum.
TEST(CommonAbiImplTest, GetLogLevelReflectsConfiguredLevel) {
  auto& logger = Logger::Registry::getLog(Logger::Id::dynamic_modules);
  const spdlog::level::level_enum original_level = logger.level();

  const std::pair<spdlog::level::level_enum, envoy_dynamic_module_type_log_level> cases[] = {
      {spdlog::level::trace, envoy_dynamic_module_type_log_level_Trace},
      {spdlog::level::debug, envoy_dynamic_module_type_log_level_Debug},
      {spdlog::level::info, envoy_dynamic_module_type_log_level_Info},
      {spdlog::level::warn, envoy_dynamic_module_type_log_level_Warn},
      {spdlog::level::err, envoy_dynamic_module_type_log_level_Error},
      {spdlog::level::critical, envoy_dynamic_module_type_log_level_Critical},
      {spdlog::level::off, envoy_dynamic_module_type_log_level_Off},
  };
  for (const auto& [spdlog_level, abi_level] : cases) {
    logger.set_level(spdlog_level);
    EXPECT_EQ(abi_level, envoy_dynamic_module_callback_get_log_level());
  }

  logger.set_level(original_level);
}

// Sink delegate that records the spdlog source location of the last dynamic modules log record so
// tests can assert the module-supplied location flows through to spdlog.
class SourceLocationCapturingSink : public Logger::SinkDelegate {
public:
  explicit SourceLocationCapturingSink(Logger::DelegatingLogSinkSharedPtr log_sink)
      : Logger::SinkDelegate(log_sink) {
    setDelegate();
  }
  ~SourceLocationCapturingSink() override { restoreDelegate(); }

  void log(absl::string_view msg, const spdlog::details::log_msg& log_msg) override {
    previousDelegate()->log(msg, log_msg);
    const absl::string_view logger_name(log_msg.logger_name.data(), log_msg.logger_name.size());
    if (logger_name != "dynamic_modules") {
      return;
    }
    captured_ = true;
    filename_ = log_msg.source.filename == nullptr ? "" : std::string(log_msg.source.filename);
    line_ = log_msg.source.line;
    level_ = log_msg.level;
    formatted_ = std::string(msg);
  }
  void flush() override { previousDelegate()->flush(); }

  bool captured_{false};
  std::string filename_;
  int line_{0};
  spdlog::level::level_enum level_{spdlog::level::off};
  std::string formatted_;
};

// Verifies that the module-supplied source file and line are forwarded to spdlog for every level.
TEST(CommonAbiImplTest, LogUsesModuleSuppliedSourceLocation) {
  auto& logger = Logger::Registry::getLog(Logger::Id::dynamic_modules);
  const spdlog::level::level_enum original_level = logger.level();
  logger.set_level(spdlog::level::trace);
  SourceLocationCapturingSink sink(Logger::Registry::getSink());

  const std::string message = "module log message";
  const std::string file = "my_module.rs";
  const std::pair<envoy_dynamic_module_type_log_level, spdlog::level::level_enum> cases[] = {
      {envoy_dynamic_module_type_log_level_Trace, spdlog::level::trace},
      {envoy_dynamic_module_type_log_level_Debug, spdlog::level::debug},
      {envoy_dynamic_module_type_log_level_Info, spdlog::level::info},
      {envoy_dynamic_module_type_log_level_Warn, spdlog::level::warn},
      {envoy_dynamic_module_type_log_level_Error, spdlog::level::err},
      {envoy_dynamic_module_type_log_level_Critical, spdlog::level::critical},
  };
  uint32_t line = 10;
  for (const auto& [abi_level, spdlog_level] : cases) {
    sink.captured_ = false;
    envoy_dynamic_module_callback_log_v2(abi_level, {message.data(), message.size()},
                                         {file.data(), file.size()}, line);
    EXPECT_TRUE(sink.captured_);
    EXPECT_EQ(file, sink.filename_);
    EXPECT_EQ(static_cast<int>(line), sink.line_);
    EXPECT_EQ(spdlog_level, sink.level_);
    EXPECT_NE(std::string::npos, sink.formatted_.find(message));
    ++line;
  }

  logger.set_level(original_level);
}

// Verifies that a missing source file is handled without crashing and yields an empty spdlog
// filename.
TEST(CommonAbiImplTest, LogHandlesEmptySourceFile) {
  auto& logger = Logger::Registry::getLog(Logger::Id::dynamic_modules);
  const spdlog::level::level_enum original_level = logger.level();
  logger.set_level(spdlog::level::trace);
  SourceLocationCapturingSink sink(Logger::Registry::getSink());

  const std::string message = "no source file";
  envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level_Info,
                                       {message.data(), message.size()}, {nullptr, 0}, 0);
  EXPECT_TRUE(sink.captured_);
  EXPECT_EQ("", sink.filename_);

  logger.set_level(original_level);
}

// Verifies that the reused source file buffer reflects only the bytes reported by each call, so a
// shorter path never inherits stale trailing bytes from a longer one and the module-supplied
// length is honored even when the module bytes are not null-terminated.
TEST(CommonAbiImplTest, LogHonorsSourceFileLengthAcrossReusedBuffer) {
  auto& logger = Logger::Registry::getLog(Logger::Id::dynamic_modules);
  const spdlog::level::level_enum original_level = logger.level();
  logger.set_level(spdlog::level::trace);
  SourceLocationCapturingSink sink(Logger::Registry::getSink());

  const std::string message = "reuse buffer";
  const std::string long_file = "a/very/long/module/source/path/handler.rs";
  const std::string short_file = "a.rs";
  // The trailing bytes past the reported length prove only the length is copied.
  const std::string backing = "prefix.rs_TRAILING";
  const std::pair<absl::string_view, absl::string_view> cases[] = {
      {long_file, long_file},
      {short_file, short_file},
      {absl::string_view(backing.data(), 9), "prefix.rs"},
      {absl::string_view(nullptr, 0), ""},
  };
  uint32_t line = 1;
  for (const auto& [source_file, expected_filename] : cases) {
    sink.captured_ = false;
    envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level_Info,
                                         {message.data(), message.size()},
                                         {source_file.data(), source_file.size()}, line);
    EXPECT_TRUE(sink.captured_);
    EXPECT_EQ(expected_filename, sink.filename_);
    EXPECT_EQ(static_cast<int>(line), sink.line_);
    ++line;
  }

  logger.set_level(original_level);
}

// Verifies that Off and out-of-range levels are dropped without reaching spdlog.
TEST(CommonAbiImplTest, LogIgnoresOffAndOutOfRangeLevels) {
  auto& logger = Logger::Registry::getLog(Logger::Id::dynamic_modules);
  const spdlog::level::level_enum original_level = logger.level();
  logger.set_level(spdlog::level::trace);
  SourceLocationCapturingSink sink(Logger::Registry::getSink());

  const std::string message = "ignored";
  const std::string file = "my_module.rs";
  envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level_Off,
                                       {message.data(), message.size()}, {file.data(), file.size()},
                                       1);
  EXPECT_FALSE(sink.captured_);
  // A value further outside the enum range would be undefined behavior to load, so use one past
  // Off.
  const auto out_of_range =
      static_cast<envoy_dynamic_module_type_log_level>(envoy_dynamic_module_type_log_level_Off + 1);
  envoy_dynamic_module_callback_log_v2(out_of_range, {message.data(), message.size()},
                                       {file.data(), file.size()}, 1);
  EXPECT_FALSE(sink.captured_);

  logger.set_level(original_level);
}

// Verifies that a message below the configured level is dropped while an enabled one is emitted
// with the module-supplied location.
TEST(CommonAbiImplTest, LogRespectsConfiguredLevel) {
  auto& logger = Logger::Registry::getLog(Logger::Id::dynamic_modules);
  const spdlog::level::level_enum original_level = logger.level();
  logger.set_level(spdlog::level::err);
  SourceLocationCapturingSink sink(Logger::Registry::getSink());

  const std::string message = "level gated";
  const std::string file = "my_module.rs";
  envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level_Info,
                                       {message.data(), message.size()}, {file.data(), file.size()},
                                       1);
  EXPECT_FALSE(sink.captured_);
  envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level_Error,
                                       {message.data(), message.size()}, {file.data(), file.size()},
                                       42);
  EXPECT_TRUE(sink.captured_);
  EXPECT_EQ(file, sink.filename_);
  EXPECT_EQ(42, sink.line_);

  logger.set_level(original_level);
}

// Verifies that the deprecated two-argument callback still logs at every level and reports an empty
// source location.
TEST(CommonAbiImplTest, LogDeprecatedOverloadReportsEmptySourceLocation) {
  auto& logger = Logger::Registry::getLog(Logger::Id::dynamic_modules);
  const spdlog::level::level_enum original_level = logger.level();
  logger.set_level(spdlog::level::trace);
  SourceLocationCapturingSink sink(Logger::Registry::getSink());

  const std::string message = "deprecated overload message";
  const std::pair<envoy_dynamic_module_type_log_level, spdlog::level::level_enum> cases[] = {
      {envoy_dynamic_module_type_log_level_Trace, spdlog::level::trace},
      {envoy_dynamic_module_type_log_level_Debug, spdlog::level::debug},
      {envoy_dynamic_module_type_log_level_Info, spdlog::level::info},
      {envoy_dynamic_module_type_log_level_Warn, spdlog::level::warn},
      {envoy_dynamic_module_type_log_level_Error, spdlog::level::err},
      {envoy_dynamic_module_type_log_level_Critical, spdlog::level::critical},
  };
  for (const auto& [abi_level, spdlog_level] : cases) {
    sink.captured_ = false;
    envoy_dynamic_module_callback_log(abi_level, {message.data(), message.size()});
    EXPECT_TRUE(sink.captured_);
    EXPECT_EQ("", sink.filename_);
    EXPECT_EQ(0, sink.line_);
    EXPECT_EQ(spdlog_level, sink.level_);
    EXPECT_NE(std::string::npos, sink.formatted_.find(message));
  }

  logger.set_level(original_level);
}

// =============================================================================
// Function Registry Tests
// =============================================================================

// Test registering and retrieving a function.
TEST(CommonAbiImplTest, FunctionRegistryRegisterAndGet) {
  auto fn = [](int x) { return x + 1; };
  envoy_dynamic_module_type_module_buffer key = {"fn_basic", 8};

  EXPECT_TRUE(envoy_dynamic_module_callback_register_function(key, reinterpret_cast<void*>(+fn)));

  void* fn_out = nullptr;
  EXPECT_TRUE(envoy_dynamic_module_callback_get_function(key, &fn_out));
  EXPECT_NE(fn_out, nullptr);

  // Cast back and call the function.
  auto resolved = reinterpret_cast<int (*)(int)>(fn_out);
  EXPECT_EQ(resolved(41), 42);
}

// Test that getting a non-existent key returns false.
TEST(CommonAbiImplTest, FunctionRegistryGetNonExistent) {
  envoy_dynamic_module_type_module_buffer key = {"fn_nonexistent", 14};
  void* fn_out = nullptr;
  EXPECT_FALSE(envoy_dynamic_module_callback_get_function(key, &fn_out));
  EXPECT_EQ(fn_out, nullptr);
}

// Test that registering nullptr returns false.
TEST(CommonAbiImplTest, FunctionRegistryRegisterNull) {
  envoy_dynamic_module_type_module_buffer key = {"fn_null", 7};
  EXPECT_FALSE(envoy_dynamic_module_callback_register_function(key, nullptr));

  // Key should not exist in the registry.
  void* fn_out = nullptr;
  EXPECT_FALSE(envoy_dynamic_module_callback_get_function(key, &fn_out));
}

// Test that duplicate registration returns false.
TEST(CommonAbiImplTest, FunctionRegistryDuplicateRegistration) {
  auto fn1 = [](int x) { return x; };
  auto fn2 = [](int x) { return x * 2; };
  envoy_dynamic_module_type_module_buffer key = {"fn_dup", 6};

  EXPECT_TRUE(envoy_dynamic_module_callback_register_function(key, reinterpret_cast<void*>(+fn1)));

  // Second registration under the same key should fail.
  EXPECT_FALSE(envoy_dynamic_module_callback_register_function(key, reinterpret_cast<void*>(+fn2)));

  // The original function should still be registered.
  void* fn_out = nullptr;
  EXPECT_TRUE(envoy_dynamic_module_callback_get_function(key, &fn_out));
  auto resolved = reinterpret_cast<int (*)(int)>(fn_out);
  EXPECT_EQ(resolved(5), 5);
}

// Test multiple independent keys.
TEST(CommonAbiImplTest, FunctionRegistryMultipleKeys) {
  auto fn_a = [](int x) { return x + 10; };
  auto fn_b = [](int x) { return x + 20; };
  envoy_dynamic_module_type_module_buffer key_a = {"fn_multi_a", 10};
  envoy_dynamic_module_type_module_buffer key_b = {"fn_multi_b", 10};

  EXPECT_TRUE(
      envoy_dynamic_module_callback_register_function(key_a, reinterpret_cast<void*>(+fn_a)));
  EXPECT_TRUE(
      envoy_dynamic_module_callback_register_function(key_b, reinterpret_cast<void*>(+fn_b)));

  void* out_a = nullptr;
  void* out_b = nullptr;
  EXPECT_TRUE(envoy_dynamic_module_callback_get_function(key_a, &out_a));
  EXPECT_TRUE(envoy_dynamic_module_callback_get_function(key_b, &out_b));

  auto resolved_a = reinterpret_cast<int (*)(int)>(out_a);
  auto resolved_b = reinterpret_cast<int (*)(int)>(out_b);
  EXPECT_EQ(resolved_a(0), 10);
  EXPECT_EQ(resolved_b(0), 20);
}

// =============================================================================
// Shared Data Registry Tests
// =============================================================================

// Test registering and retrieving shared data.
TEST(CommonAbiImplTest, SharedDataRegistryRegisterAndGet) {
  int data = 42;
  envoy_dynamic_module_type_module_buffer key = {"sd_basic", 8};

  EXPECT_TRUE(
      envoy_dynamic_module_callback_register_shared_data(key, reinterpret_cast<void*>(&data)));

  void* out = nullptr;
  EXPECT_TRUE(envoy_dynamic_module_callback_get_shared_data(key, &out));
  EXPECT_NE(out, nullptr);
  EXPECT_EQ(*reinterpret_cast<int*>(out), 42);
}

// Test that getting a non-existent key returns false.
TEST(CommonAbiImplTest, SharedDataRegistryGetNonExistent) {
  envoy_dynamic_module_type_module_buffer key = {"sd_nonexistent", 14};
  void* out = nullptr;
  EXPECT_FALSE(envoy_dynamic_module_callback_get_shared_data(key, &out));
  EXPECT_EQ(out, nullptr);
}

// Test that registering nullptr returns false.
TEST(CommonAbiImplTest, SharedDataRegistryRegisterNull) {
  envoy_dynamic_module_type_module_buffer key = {"sd_null", 7};
  EXPECT_FALSE(envoy_dynamic_module_callback_register_shared_data(key, nullptr));

  // Key should not exist in the registry.
  void* out = nullptr;
  EXPECT_FALSE(envoy_dynamic_module_callback_get_shared_data(key, &out));
}

// Test that overwriting an existing key succeeds and updates the pointer.
TEST(CommonAbiImplTest, SharedDataRegistryOverwrite) {
  int data1 = 100;
  int data2 = 200;
  envoy_dynamic_module_type_module_buffer key = {"sd_overwrite", 12};

  EXPECT_TRUE(
      envoy_dynamic_module_callback_register_shared_data(key, reinterpret_cast<void*>(&data1)));

  // Overwrite with a new pointer.
  EXPECT_TRUE(
      envoy_dynamic_module_callback_register_shared_data(key, reinterpret_cast<void*>(&data2)));

  // The new pointer should be returned.
  void* out = nullptr;
  EXPECT_TRUE(envoy_dynamic_module_callback_get_shared_data(key, &out));
  EXPECT_EQ(*reinterpret_cast<int*>(out), 200);
}

// Test multiple independent keys.
TEST(CommonAbiImplTest, SharedDataRegistryMultipleKeys) {
  int data_a = 10;
  int data_b = 20;
  envoy_dynamic_module_type_module_buffer key_a = {"sd_multi_a", 10};
  envoy_dynamic_module_type_module_buffer key_b = {"sd_multi_b", 10};

  EXPECT_TRUE(
      envoy_dynamic_module_callback_register_shared_data(key_a, reinterpret_cast<void*>(&data_a)));
  EXPECT_TRUE(
      envoy_dynamic_module_callback_register_shared_data(key_b, reinterpret_cast<void*>(&data_b)));

  void* out_a = nullptr;
  void* out_b = nullptr;
  EXPECT_TRUE(envoy_dynamic_module_callback_get_shared_data(key_a, &out_a));
  EXPECT_TRUE(envoy_dynamic_module_callback_get_shared_data(key_b, &out_b));

  EXPECT_EQ(*reinterpret_cast<int*>(out_a), 10);
  EXPECT_EQ(*reinterpret_cast<int*>(out_b), 20);
}

// =============================================================================
// Load Shed Point Tests
// =============================================================================

TEST(CommonAbiImplTest, LoadShedPointShouldShedLoad) {
  testing::StrictMock<Server::MockLoadShedPoint> load_shed_point;
  EXPECT_CALL(load_shed_point, shouldShedLoad()).WillOnce(Return(true)).WillOnce(Return(false));
  EXPECT_TRUE(envoy_dynamic_module_callback_load_shed_point_should_shed_load(&load_shed_point));
  EXPECT_FALSE(envoy_dynamic_module_callback_load_shed_point_should_shed_load(&load_shed_point));
}

TEST(CommonAbiImplTest, NullLoadShedPointNeverShedsLoad) {
  EXPECT_FALSE(envoy_dynamic_module_callback_load_shed_point_should_shed_load(nullptr));
}

// =============================================================================
// Runtime Tests
// =============================================================================

TEST(CommonAbiImplTest, RuntimeHandleIsUnavailableWithoutServerContext) {
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_get_runtime());
  std::thread([] { EXPECT_EQ(nullptr, envoy_dynamic_module_callback_get_runtime()); }).join();
}

TEST(CommonAbiImplTest, NullRuntimeHandleReturnsDefaults) {
  envoy_dynamic_module_type_module_buffer key{"missing", 7};
  EXPECT_TRUE(envoy_dynamic_module_callback_get_runtime_bool_v2(nullptr, key, true));
  EXPECT_FALSE(envoy_dynamic_module_callback_get_runtime_bool_v2(nullptr, key, false));
  EXPECT_EQ(99u, envoy_dynamic_module_callback_get_runtime_int_v2(nullptr, key, 99));
  EXPECT_DOUBLE_EQ(1.5, envoy_dynamic_module_callback_get_runtime_number_v2(nullptr, key, 1.5));
  envoy_dynamic_module_type_envoy_buffer result{"untouched", 9};
  EXPECT_FALSE(envoy_dynamic_module_callback_get_runtime_string(nullptr, key, &result));
  EXPECT_EQ("untouched", absl::string_view(result.ptr, result.length));
}

TEST(CommonAbiImplTest, RuntimeHandleDoesNotRequireAmbientServerContext) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  envoy_dynamic_module_type_runtime_envoy_ptr runtime;
  {
    ScopedThreadLocalServerContextSetter setter(context);
    runtime = envoy_dynamic_module_callback_get_runtime();
    EXPECT_EQ(&context.runtime_loader_, runtime);
  }
  // The loader is explicit: no server-context singleton is needed for subsequent reads.
  const std::string text = "value";
  EXPECT_CALL(context.runtime_loader_.snapshot_, getBoolean(absl::string_view("key"), false))
      .WillOnce(Return(true));
  EXPECT_CALL(context.runtime_loader_.snapshot_, getInteger(absl::string_view("key"), 0))
      .WillOnce(Return(42));
  EXPECT_CALL(context.runtime_loader_.snapshot_, getDouble(absl::string_view("key"), 0))
      .WillOnce(Return(-0.25));
  EXPECT_CALL(context.runtime_loader_.snapshot_, get(absl::string_view("key")))
      .WillOnce(Return(Envoy::Runtime::Snapshot::ConstStringOptRef(text)));
  envoy_dynamic_module_type_module_buffer key{"key.trailing bytes", 3};
  EXPECT_TRUE(envoy_dynamic_module_callback_get_runtime_bool_v2(runtime, key, false));
  EXPECT_EQ(42u, envoy_dynamic_module_callback_get_runtime_int_v2(runtime, key, 0));
  EXPECT_DOUBLE_EQ(-0.25, envoy_dynamic_module_callback_get_runtime_number_v2(runtime, key, 0));
  envoy_dynamic_module_type_envoy_buffer result{nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_get_runtime_string(runtime, key, &result));
  EXPECT_EQ(text, absl::string_view(result.ptr, result.length));
}

TEST(CommonAbiImplTest, GetRuntimeBoolReturnsConfiguredValue) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  EXPECT_CALL(context.runtime_loader_.snapshot_, getBoolean(absl::string_view("some.flag"), false))
      .WillOnce(Return(true));

  ScopedThreadLocalServerContextSetter setter(context);
  envoy_dynamic_module_type_module_buffer key = {"some.flag", 9};
  EXPECT_TRUE(envoy_dynamic_module_callback_get_runtime_bool(key, false));
}

TEST(CommonAbiImplTest, GetRuntimeIntReturnsConfiguredValue) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  EXPECT_CALL(context.runtime_loader_.snapshot_, getInteger(absl::string_view("some.limit"), 7))
      .WillOnce(Return(42));

  ScopedThreadLocalServerContextSetter setter(context);
  envoy_dynamic_module_type_module_buffer key = {"some.limit", 10};
  EXPECT_EQ(42u, envoy_dynamic_module_callback_get_runtime_int(key, 7));
}

TEST(CommonAbiImplTest, GetRuntimeNumberReturnsConfiguredValue) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  EXPECT_CALL(context.runtime_loader_.snapshot_, getDouble(absl::string_view("some.ratio"), 0.5))
      .WillOnce(Return(0.25));

  ScopedThreadLocalServerContextSetter setter(context);
  envoy_dynamic_module_type_module_buffer key = {"some.ratio", 10};
  EXPECT_DOUBLE_EQ(0.25, envoy_dynamic_module_callback_get_runtime_number(key, 0.5));
}

// Verifies that the number callback reads a negative value, which the integer callback stores no
// integer for and would therefore answer with its default. This is the reason it exists alongside
// the integer callback.
TEST(CommonAbiImplTest, GetRuntimeNumberReadsNegativeValue) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  EXPECT_CALL(context.runtime_loader_.snapshot_, getDouble(absl::string_view("some.ratio"), 0))
      .WillOnce(Return(-1.5));

  ScopedThreadLocalServerContextSetter setter(context);
  envoy_dynamic_module_type_module_buffer key = {"some.ratio", 10};
  EXPECT_DOUBLE_EQ(-1.5, envoy_dynamic_module_callback_get_runtime_number(key, 0));
}

// Verifies that the key buffer is forwarded using its explicit length rather than being treated as
// a null terminated string, since module buffers are not required to be null terminated.
TEST(CommonAbiImplTest, GetRuntimeKeyHonorsBufferLength) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  EXPECT_CALL(context.runtime_loader_.snapshot_, getBoolean(absl::string_view("some.flag"), false))
      .WillOnce(Return(true));
  EXPECT_CALL(context.runtime_loader_.snapshot_, getInteger(absl::string_view("some.flag"), 0))
      .WillOnce(Return(5));
  EXPECT_CALL(context.runtime_loader_.snapshot_, getDouble(absl::string_view("some.flag"), 0))
      .WillOnce(Return(1.5));

  ScopedThreadLocalServerContextSetter setter(context);
  // Only the first 9 bytes form the key; the trailing bytes must be ignored.
  envoy_dynamic_module_type_module_buffer key = {"some.flag.and.then.some", 9};
  EXPECT_TRUE(envoy_dynamic_module_callback_get_runtime_bool(key, false));
  EXPECT_EQ(5u, envoy_dynamic_module_callback_get_runtime_int(key, 0));
  EXPECT_DOUBLE_EQ(1.5, envoy_dynamic_module_callback_get_runtime_number(key, 0));
}

// Verifies that a key the runtime does not know about yields the caller supplied default, which
// the snapshot itself is responsible for returning.
TEST(CommonAbiImplTest, GetRuntimeMissingKeyReturnsDefault) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context.runtime_loader_.snapshot_, getBoolean(testing::_, testing::_))
      .WillByDefault(testing::ReturnArg<1>());
  ON_CALL(context.runtime_loader_.snapshot_, getInteger(testing::_, testing::_))
      .WillByDefault(testing::ReturnArg<1>());
  ON_CALL(context.runtime_loader_.snapshot_, getDouble(testing::_, testing::_))
      .WillByDefault(testing::ReturnArg<1>());

  ScopedThreadLocalServerContextSetter setter(context);
  envoy_dynamic_module_type_module_buffer key = {"missing.key", 11};
  EXPECT_TRUE(envoy_dynamic_module_callback_get_runtime_bool(key, true));
  EXPECT_FALSE(envoy_dynamic_module_callback_get_runtime_bool(key, false));
  EXPECT_EQ(1234u, envoy_dynamic_module_callback_get_runtime_int(key, 1234));
  EXPECT_DOUBLE_EQ(2.5, envoy_dynamic_module_callback_get_runtime_number(key, 2.5));
}

TEST(CommonAbiImplTest, GetRuntimeStringReturnsTheTextOfTheValue) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  const std::string text = "80:15100,8080:15101";
  EXPECT_CALL(context.runtime_loader_.snapshot_, get(absl::string_view("some.mapping")))
      .WillOnce(Return(Envoy::Runtime::Snapshot::ConstStringOptRef(text)));

  ScopedThreadLocalServerContextSetter setter(context);
  envoy_dynamic_module_type_module_buffer key = {"some.mapping", 12};
  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  ASSERT_TRUE(envoy_dynamic_module_callback_get_runtime_string(
      envoy_dynamic_module_callback_get_runtime(), key, &result));
  EXPECT_EQ(text, absl::string_view(result.ptr, result.length));
}

TEST(CommonAbiImplTest, GetRuntimeStringOfMissingKeyLeavesTheResult) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context.runtime_loader_.snapshot_, get(testing::_))
      .WillByDefault(Return(Envoy::Runtime::Snapshot::ConstStringOptRef()));

  ScopedThreadLocalServerContextSetter setter(context);
  envoy_dynamic_module_type_module_buffer key = {"missing.key", 11};
  envoy_dynamic_module_type_envoy_buffer result = {"untouched", 9};
  EXPECT_FALSE(envoy_dynamic_module_callback_get_runtime_string(
      envoy_dynamic_module_callback_get_runtime(), key, &result));
  EXPECT_EQ("untouched", absl::string_view(result.ptr, result.length));
}

TEST(CommonAbiImplTest, GetRuntimeStringHonorsBufferLength) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  const std::string text = "text";
  EXPECT_CALL(context.runtime_loader_.snapshot_, get(absl::string_view("some.key")))
      .WillOnce(Return(Envoy::Runtime::Snapshot::ConstStringOptRef(text)));

  ScopedThreadLocalServerContextSetter setter(context);
  // The key buffer is longer than the key: only its length counts.
  envoy_dynamic_module_type_module_buffer key = {"some.key.and more", 8};
  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_get_runtime_string(
      envoy_dynamic_module_callback_get_runtime(), key, &result));
}

// Verifies that the callbacks fall back to the caller supplied default, rather than failing
// closed on a fixed value, when the server context has not been installed.
TEST(CommonAbiImplTest, GetRuntimeBeforeServerContextReturnsDefault) {
  envoy_dynamic_module_type_module_buffer key = {"some.flag", 9};
  EXPECT_TRUE(envoy_dynamic_module_callback_get_runtime_bool(key, true));
  EXPECT_FALSE(envoy_dynamic_module_callback_get_runtime_bool(key, false));
  EXPECT_EQ(99u, envoy_dynamic_module_callback_get_runtime_int(key, 99));
  EXPECT_DOUBLE_EQ(9.5, envoy_dynamic_module_callback_get_runtime_number(key, 9.5));
  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  EXPECT_FALSE(envoy_dynamic_module_callback_get_runtime_string(
      envoy_dynamic_module_callback_get_runtime(), key, &result));
}

// Verifies that calling off the main thread is legal and simply yields the default. The server
// context is a thread local singleton installed only on the main thread, so a worker thread finds
// no context; unlike the main-thread-only callbacks this must not trip an ENVOY_BUG.
TEST(CommonAbiImplTest, GetRuntimeOffMainThreadReturnsDefaultWithoutEnvoyBug) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  EXPECT_CALL(context.runtime_loader_.snapshot_, getBoolean(testing::_, testing::_)).Times(0);
  EXPECT_CALL(context.runtime_loader_.snapshot_, getInteger(testing::_, testing::_)).Times(0);
  EXPECT_CALL(context.runtime_loader_.snapshot_, getDouble(testing::_, testing::_)).Times(0);
  EXPECT_CALL(context.runtime_loader_.snapshot_, get(testing::_)).Times(0);

  ScopedThreadLocalServerContextSetter setter(context);
  std::thread t([] {
    envoy_dynamic_module_type_module_buffer key = {"some.flag", 9};
    EXPECT_TRUE(envoy_dynamic_module_callback_get_runtime_bool(key, true));
    EXPECT_FALSE(envoy_dynamic_module_callback_get_runtime_bool(key, false));
    EXPECT_EQ(7u, envoy_dynamic_module_callback_get_runtime_int(key, 7));
    EXPECT_DOUBLE_EQ(3.5, envoy_dynamic_module_callback_get_runtime_number(key, 3.5));
    envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
    EXPECT_FALSE(envoy_dynamic_module_callback_get_runtime_string(
        envoy_dynamic_module_callback_get_runtime(), key, &result));
  });
  t.join();
}

// =============================================================================
// Weak symbol stub tests for network filter, listener filter, access logger, and
// UDP listener filter callbacks. These verify that the weak stubs installed in
// abi_impl.cc trigger ENVOY_BUG when called from a context that does not compile
// in the corresponding filter type.
// =============================================================================

// Macro to reduce copy-paste: verify each weak stub triggers ENVOY_BUG.
#define WEAK_STUB(TestSuffix, call)                                                                \
  TEST(CommonAbiImplTest, TestSuffix##EnvoyBug) {                                                  \
    EXPECT_ENVOY_BUG({ call; }, "not implemented in this context");                                \
  }

WEAK_STUB(BootstrapExtensionConfigSchedulerNew,
          envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_new(nullptr))
WEAK_STUB(BootstrapExtensionConfigSchedulerDelete,
          envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_delete(nullptr))
WEAK_STUB(BootstrapExtensionConfigSchedulerCommit,
          envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_commit(nullptr, 0))
WEAK_STUB(BootstrapExtensionConfigSignalInitComplete,
          envoy_dynamic_module_callback_bootstrap_extension_config_signal_init_complete(nullptr))

WEAK_STUB(BootstrapExtensionHttpCallout,
          envoy_dynamic_module_callback_bootstrap_extension_http_callout(nullptr, nullptr,
                                                                         {"cluster", 7}, nullptr, 0,
                                                                         {nullptr, 0}, 5000))

WEAK_STUB(BootstrapExtensionGetCounterValue,
          envoy_dynamic_module_callback_bootstrap_extension_get_counter_value(nullptr, {nullptr, 0},
                                                                              nullptr))
WEAK_STUB(BootstrapExtensionGetGaugeValue,
          envoy_dynamic_module_callback_bootstrap_extension_get_gauge_value(nullptr, {nullptr, 0},
                                                                            nullptr))
WEAK_STUB(BootstrapExtensionGetHistogramSummary,
          envoy_dynamic_module_callback_bootstrap_extension_get_histogram_summary(nullptr,
                                                                                  {nullptr, 0},
                                                                                  nullptr, nullptr))

WEAK_STUB(BootstrapExtensionIterateCounters,
          envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(nullptr, nullptr,
                                                                             nullptr))
WEAK_STUB(BootstrapExtensionIterateGauges,
          envoy_dynamic_module_callback_bootstrap_extension_iterate_gauges(nullptr, nullptr,
                                                                           nullptr))

WEAK_STUB(BootstrapExtensionTimerNew,
          envoy_dynamic_module_callback_bootstrap_extension_timer_new(nullptr))

WEAK_STUB(BootstrapExtensionTimerEnable,
          envoy_dynamic_module_callback_bootstrap_extension_timer_enable(nullptr, 100))
WEAK_STUB(BootstrapExtensionTimerDisable,
          envoy_dynamic_module_callback_bootstrap_extension_timer_disable(nullptr))

WEAK_STUB(BootstrapExtensionTimerEnabled,
          envoy_dynamic_module_callback_bootstrap_extension_timer_enabled(nullptr))

WEAK_STUB(BootstrapExtensionTimerDelete,
          envoy_dynamic_module_callback_bootstrap_extension_timer_delete(nullptr))
WEAK_STUB(BootstrapExtensionFileWatcherAddWatch,
          envoy_dynamic_module_callback_bootstrap_extension_file_watcher_add_watch(nullptr,
                                                                                   {nullptr, 0}, 0))
WEAK_STUB(BootstrapExtensionEnableClusterLifecycle,
          envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_lifecycle(nullptr))
WEAK_STUB(BootstrapExtensionSubscribeEcds,
          envoy_dynamic_module_callback_bootstrap_extension_subscribe_ecds(nullptr, {nullptr, 0},
                                                                           {nullptr, 0}))
WEAK_STUB(BootstrapExtensionConfigSnapshotNew,
          envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(nullptr, nullptr, 0,
                                                                                {nullptr, 0},
                                                                                nullptr))
WEAK_STUB(BootstrapExtensionConfigSnapshotSerialize,
          envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_serialize(nullptr,
                                                                                      nullptr,
                                                                                      nullptr))
WEAK_STUB(BootstrapExtensionConfigSnapshotDelete,
          envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_delete(nullptr))
WEAK_STUB(BootstrapExtensionEnableListenerLifecycle,
          envoy_dynamic_module_callback_bootstrap_extension_enable_listener_lifecycle(nullptr))
WEAK_STUB(BootstrapExtensionEnableSecretLifecycle,
          envoy_dynamic_module_callback_bootstrap_extension_enable_secret_lifecycle(nullptr))
WEAK_STUB(BootstrapExtensionSetXdsNotifications,
          envoy_dynamic_module_callback_bootstrap_extension_set_xds_notifications(nullptr, true))
WEAK_STUB(BootstrapExtensionEnableRuntimeUpdate,
          envoy_dynamic_module_callback_bootstrap_extension_enable_runtime_update(nullptr,
                                                                                  {nullptr, 0}))
WEAK_STUB(BootstrapExtensionRunOnAllWorkers,
          envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(nullptr, 1))
WEAK_STUB(BootstrapExtensionEnableClusterWriter,
          envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_writer(nullptr))
WEAK_STUB(BootstrapExtensionClusterWriterAddOrUpdate,
          envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_add_or_update(
              nullptr, {nullptr, 0}, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(BootstrapExtensionClusterWriterRemove,
          envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_remove(nullptr,
                                                                                  {nullptr, 0}))
WEAK_STUB(BootstrapExtensionEnableListenerWriter,
          envoy_dynamic_module_callback_bootstrap_extension_enable_listener_writer(nullptr))
WEAK_STUB(BootstrapExtensionListenerWriterAddOrUpdate,
          envoy_dynamic_module_callback_bootstrap_extension_listener_writer_add_or_update(
              nullptr, {nullptr, 0}, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(BootstrapExtensionListenerWriterRemove,
          envoy_dynamic_module_callback_bootstrap_extension_listener_writer_remove(nullptr,
                                                                                   {nullptr, 0}))
WEAK_STUB(
    BootstrapExtensionEnableFilterChainConfigWriter,
    envoy_dynamic_module_callback_bootstrap_extension_enable_filter_chain_config_writer(nullptr))
WEAK_STUB(
    BootstrapExtensionFilterChainConfigWriterAddOrUpdate,
    envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_add_or_update(
        nullptr, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(BootstrapExtensionFilterChainConfigWriterRemove,
          envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_remove(
              nullptr, {nullptr, 0}))

WEAK_STUB(BootstrapExtensionRegisterAdminHandler,
          envoy_dynamic_module_callback_bootstrap_extension_register_admin_handler(
              nullptr, {"/test", 5}, {"help", 4}, true, false))
WEAK_STUB(BootstrapExtensionRemoveAdminHandler,
          envoy_dynamic_module_callback_bootstrap_extension_remove_admin_handler(nullptr,
                                                                                 {"/test", 5}))

WEAK_STUB(BootstrapExtensionAdminSetResponse,
          envoy_dynamic_module_callback_bootstrap_extension_admin_set_response(nullptr,
                                                                               {nullptr, 0}))

WEAK_STUB(BootstrapExtensionConfigDefineCounter,
          envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
              nullptr, {"counter", 7}, nullptr, 0, nullptr))
WEAK_STUB(BootstrapExtensionConfigIncrementCounter,
          envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(nullptr, 0,
                                                                                     nullptr, 0, 1))

WEAK_STUB(BootstrapExtensionConfigDefineGauge,
          envoy_dynamic_module_callback_bootstrap_extension_config_define_gauge(
              nullptr, {"gauge", 5}, nullptr, 0, nullptr))

WEAK_STUB(BootstrapExtensionConfigSetGauge,
          envoy_dynamic_module_callback_bootstrap_extension_config_set_gauge(nullptr, 0, nullptr, 0,
                                                                             42))

WEAK_STUB(BootstrapExtensionConfigIncrementGauge,
          envoy_dynamic_module_callback_bootstrap_extension_config_increment_gauge(nullptr, 0,
                                                                                   nullptr, 0, 1))

WEAK_STUB(BootstrapExtensionConfigDecrementGauge,
          envoy_dynamic_module_callback_bootstrap_extension_config_decrement_gauge(nullptr, 0,
                                                                                   nullptr, 0, 1))

WEAK_STUB(BootstrapExtensionConfigDefineHistogram,
          envoy_dynamic_module_callback_bootstrap_extension_config_define_histogram(
              nullptr, {"histogram", 9}, nullptr, 0, nullptr))

WEAK_STUB(BootstrapExtensionConfigRecordHistogramValue,
          envoy_dynamic_module_callback_bootstrap_extension_config_record_histogram_value(
              nullptr, 0, nullptr, 0, 100))

WEAK_STUB(CertValidatorSetErrorDetails,
          envoy_dynamic_module_callback_cert_validator_set_error_details(nullptr, {nullptr, 0}))
WEAK_STUB(CertValidatorSetFilterState,
          envoy_dynamic_module_callback_cert_validator_set_filter_state(nullptr, {nullptr, 0},
                                                                        {nullptr, 0}))
WEAK_STUB(CertValidatorGetFilterState,
          envoy_dynamic_module_callback_cert_validator_get_filter_state(nullptr, {nullptr, 0},
                                                                        nullptr))

WEAK_STUB(TlsCertificateSelectorGetRequestedServerName,
          envoy_dynamic_module_callback_tls_certificate_selector_get_requested_server_name(nullptr,
                                                                                           nullptr))
WEAK_STUB(TlsCertificateSelectorGetClientHelloExtension,
          envoy_dynamic_module_callback_tls_certificate_selector_get_client_hello_extension(
              nullptr, 0, nullptr))
WEAK_STUB(TlsCertificateSelectorGetFilterState,
          envoy_dynamic_module_callback_tls_certificate_selector_get_filter_state(nullptr,
                                                                                  {nullptr, 0},
                                                                                  nullptr))
WEAK_STUB(TlsCertificateSelectorConfigSetCertificate,
          envoy_dynamic_module_callback_tls_certificate_selector_config_set_certificate(
              nullptr, {nullptr, 0}, {nullptr, 0}, {nullptr, 0}, {nullptr, 0}))
WEAK_STUB(TlsCertificateSelectorConfigRemoveCertificate,
          envoy_dynamic_module_callback_tls_certificate_selector_config_remove_certificate(nullptr,
                                                                                           {nullptr,
                                                                                            0}))
WEAK_STUB(
    TlsCertificateSelectorConfigSignalInitComplete,
    envoy_dynamic_module_callback_tls_certificate_selector_config_signal_init_complete(nullptr))
WEAK_STUB(TlsCertificateSelectorConfigDefineCounter,
          envoy_dynamic_module_callback_tls_certificate_selector_config_define_counter(
              nullptr, {nullptr, 0}, nullptr, 0, nullptr))
WEAK_STUB(TlsCertificateSelectorConfigIncrementCounter,
          envoy_dynamic_module_callback_tls_certificate_selector_config_increment_counter(
              nullptr, 0, nullptr, 0, 0))
WEAK_STUB(TlsCertificateSelectorConfigDefineGauge,
          envoy_dynamic_module_callback_tls_certificate_selector_config_define_gauge(
              nullptr, {nullptr, 0}, nullptr, 0, nullptr))
WEAK_STUB(TlsCertificateSelectorConfigSetGauge,
          envoy_dynamic_module_callback_tls_certificate_selector_config_set_gauge(nullptr, 0,
                                                                                  nullptr, 0, 0))
WEAK_STUB(TlsCertificateSelectorConfigIncrementGauge,
          envoy_dynamic_module_callback_tls_certificate_selector_config_increment_gauge(nullptr, 0,
                                                                                        nullptr, 0,
                                                                                        0))
WEAK_STUB(TlsCertificateSelectorConfigDecrementGauge,
          envoy_dynamic_module_callback_tls_certificate_selector_config_decrement_gauge(nullptr, 0,
                                                                                        nullptr, 0,
                                                                                        0))
WEAK_STUB(TlsCertificateSelectorConfigDefineHistogram,
          envoy_dynamic_module_callback_tls_certificate_selector_config_define_histogram(
              nullptr, {nullptr, 0}, nullptr, 0, nullptr))
WEAK_STUB(TlsCertificateSelectorConfigRecordHistogramValue,
          envoy_dynamic_module_callback_tls_certificate_selector_config_record_histogram_value(
              nullptr, 0, nullptr, 0, 0))
WEAK_STUB(TlsCertificateSelectorConfigSchedulerNew,
          envoy_dynamic_module_callback_tls_certificate_selector_config_scheduler_new(nullptr))
WEAK_STUB(TlsCertificateSelectorConfigSchedulerCommit,
          envoy_dynamic_module_callback_tls_certificate_selector_config_scheduler_commit(nullptr,
                                                                                         0))
WEAK_STUB(TlsCertificateSelectorConfigSchedulerDelete,
          envoy_dynamic_module_callback_tls_certificate_selector_config_scheduler_delete(nullptr))

WEAK_STUB(ConfigValidatorSetRejectionMessage,
          envoy_dynamic_module_callback_config_validator_set_rejection_message(nullptr,
                                                                               {nullptr, 0}))
WEAK_STUB(ConfigValidatorGetDynamicClusterCount,
          envoy_dynamic_module_callback_config_validator_get_dynamic_cluster_count(nullptr))

WEAK_STUB(ClusterAddHosts,
          envoy_dynamic_module_callback_cluster_add_hosts(nullptr, 0, nullptr, nullptr, nullptr,
                                                          nullptr, nullptr, nullptr, 0, 0, nullptr))
WEAK_STUB(ClusterAddHostsWithHostnames,
          envoy_dynamic_module_callback_cluster_add_hosts_with_hostnames(nullptr, 0, nullptr,
                                                                         nullptr, nullptr, nullptr,
                                                                         nullptr, nullptr, nullptr,
                                                                         0, 0, nullptr))
WEAK_STUB(ClusterRemoveHosts,
          envoy_dynamic_module_callback_cluster_remove_hosts(nullptr, nullptr, 0))
WEAK_STUB(ClusterPreInitComplete, envoy_dynamic_module_callback_cluster_pre_init_complete(nullptr))
WEAK_STUB(ClusterUsePersistentHostMap,
          envoy_dynamic_module_callback_cluster_use_persistent_host_map(nullptr))
WEAK_STUB(ClusterConfigUsePersistentHostPartitions,
          envoy_dynamic_module_callback_cluster_config_use_persistent_host_partitions(nullptr))
WEAK_STUB(ClusterLbGetHealthyHostCount,
          envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(nullptr, 0))
WEAK_STUB(ClusterLbGetHealthyHost,
          envoy_dynamic_module_callback_cluster_lb_get_healthy_host(nullptr, 0, 0))
WEAK_STUB(ClusterLbGetHealthyHosts,
          envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(nullptr, 0, nullptr, 0,
                                                                     nullptr))
WEAK_STUB(ClusterLbContextComputeHashKey,
          envoy_dynamic_module_callback_cluster_lb_context_compute_hash_key(nullptr, nullptr))
WEAK_STUB(ClusterLbContextGetDownstreamHeadersSize,
          envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers_size(nullptr))
WEAK_STUB(ClusterLbContextGetDownstreamHeaders,
          envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers(nullptr, nullptr))
WEAK_STUB(ClusterLbContextGetDownstreamHeader,
          envoy_dynamic_module_callback_cluster_lb_context_get_downstream_header(
              nullptr, {nullptr, 0}, nullptr, 0, nullptr))
WEAK_STUB(ClusterLbContextGetHostSelectionRetryCount,
          envoy_dynamic_module_callback_cluster_lb_context_get_host_selection_retry_count(nullptr))
WEAK_STUB(ClusterLbContextShouldSelectAnotherHost,
          envoy_dynamic_module_callback_cluster_lb_context_should_select_another_host(nullptr,
                                                                                      nullptr, 0,
                                                                                      0))
WEAK_STUB(ClusterLbContextGetOverrideHost,
          envoy_dynamic_module_callback_cluster_lb_context_get_override_host(nullptr, nullptr,
                                                                             nullptr))
WEAK_STUB(ClusterLbContextGetDownstreamConnectionSni,
          envoy_dynamic_module_callback_cluster_lb_context_get_downstream_connection_sni(nullptr,
                                                                                         nullptr))
WEAK_STUB(ClusterLbContextGetFilterStateBytes,
          envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes(nullptr,
                                                                                  {nullptr, 0},
                                                                                  nullptr))
WEAK_STUB(ClusterLbContextGetFilterStateTyped,
          envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(nullptr,
                                                                                  {nullptr, 0},
                                                                                  nullptr))
WEAK_STUB(ClusterLbContextSetFilterStateBytes,
          envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_bytes(nullptr,
                                                                                  {nullptr, 0},
                                                                                  {nullptr, 0}))
WEAK_STUB(ClusterLbContextSetFilterStateTyped,
          envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_typed(nullptr,
                                                                                  {nullptr, 0},
                                                                                  {nullptr, 0}))
WEAK_STUB(ClusterLbContextGetHostStat,
          envoy_dynamic_module_callback_cluster_lb_context_get_host_stat(
              nullptr, nullptr, envoy_dynamic_module_type_host_stat_RqTotal))
WEAK_STUB(ClusterLbContextSetDynamicMetadataNumber,
          envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_number(
              nullptr, {nullptr, 0}, {nullptr, 0}, 0))
WEAK_STUB(ClusterLbContextSetDynamicMetadataString,
          envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string(
              nullptr, {nullptr, 0}, {nullptr, 0}, {nullptr, 0}))
WEAK_STUB(ClusterLbContextSetDynamicMetadataStringBatch,
          envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string_batch(
              nullptr, {nullptr, 0}, nullptr, 0))
WEAK_STUB(ClusterLbContextSetDynamicMetadataStruct,
          envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_struct(
              nullptr, {nullptr, 0}, {nullptr, 0}))
WEAK_STUB(ClusterLbContextSetDynamicTypedMetadata,
          envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_typed_metadata(nullptr,
                                                                                      {nullptr, 0},
                                                                                      {nullptr, 0}))
WEAK_STUB(ClusterLbGetClusterName,
          envoy_dynamic_module_callback_cluster_lb_get_cluster_name(nullptr, nullptr))
WEAK_STUB(ClusterLbGetHostsCount,
          envoy_dynamic_module_callback_cluster_lb_get_hosts_count(nullptr, 0))
WEAK_STUB(ClusterLbGetDegradedHostsCount,
          envoy_dynamic_module_callback_cluster_lb_get_degraded_hosts_count(nullptr, 0))
WEAK_STUB(ClusterLbGetPrioritySetSize,
          envoy_dynamic_module_callback_cluster_lb_get_priority_set_size(nullptr))
WEAK_STUB(ClusterLbGetHealthyHostAddress,
          envoy_dynamic_module_callback_cluster_lb_get_healthy_host_address(nullptr, 0, 0, nullptr))
WEAK_STUB(ClusterLbGetHealthyHostWeight,
          envoy_dynamic_module_callback_cluster_lb_get_healthy_host_weight(nullptr, 0, 0))
WEAK_STUB(ClusterLbGetHostHealth,
          envoy_dynamic_module_callback_cluster_lb_get_host_health(nullptr, 0, 0))
WEAK_STUB(ClusterLbGetHostHealthByAddress,
          envoy_dynamic_module_callback_cluster_lb_get_host_health_by_address(nullptr, {nullptr, 0},
                                                                              nullptr))
WEAK_STUB(ClusterLbGetHostAddress,
          envoy_dynamic_module_callback_cluster_lb_get_host_address(nullptr, 0, 0, nullptr))
WEAK_STUB(ClusterLbGetHostWeight,
          envoy_dynamic_module_callback_cluster_lb_get_host_weight(nullptr, 0, 0))
WEAK_STUB(ClusterLbGetHostStat, envoy_dynamic_module_callback_cluster_lb_get_host_stat(
                                    nullptr, 0, 0, envoy_dynamic_module_type_host_stat_RqTotal))
WEAK_STUB(ClusterLbGetHostLocality,
          envoy_dynamic_module_callback_cluster_lb_get_host_locality(nullptr, 0, 0, nullptr,
                                                                     nullptr, nullptr))
WEAK_STUB(ClusterLbSetHostData,
          envoy_dynamic_module_callback_cluster_lb_set_host_data(nullptr, 0, 0, 0))
WEAK_STUB(ClusterLbGetHostData,
          envoy_dynamic_module_callback_cluster_lb_get_host_data(nullptr, 0, 0, nullptr))
WEAK_STUB(ClusterLbGetHostMetadataString,
          envoy_dynamic_module_callback_cluster_lb_get_host_metadata_string(nullptr, 0, 0,
                                                                            {nullptr, 0},
                                                                            {nullptr, 0}, nullptr))
WEAK_STUB(ClusterLbGetHostMetadataNumber,
          envoy_dynamic_module_callback_cluster_lb_get_host_metadata_number(nullptr, 0, 0,
                                                                            {nullptr, 0},
                                                                            {nullptr, 0}, nullptr))
WEAK_STUB(ClusterLbGetHostMetadataBool,
          envoy_dynamic_module_callback_cluster_lb_get_host_metadata_bool(nullptr, 0, 0,
                                                                          {nullptr, 0},
                                                                          {nullptr, 0}, nullptr))
WEAK_STUB(ClusterLbGetLocalityCount,
          envoy_dynamic_module_callback_cluster_lb_get_locality_count(nullptr, 0))
WEAK_STUB(ClusterLbGetLocalityHostCount,
          envoy_dynamic_module_callback_cluster_lb_get_locality_host_count(nullptr, 0, 0))
WEAK_STUB(ClusterLbGetLocalityHostAddress,
          envoy_dynamic_module_callback_cluster_lb_get_locality_host_address(nullptr, 0, 0, 0,
                                                                             nullptr))
WEAK_STUB(ClusterLbGetLocalityWeight,
          envoy_dynamic_module_callback_cluster_lb_get_locality_weight(nullptr, 0, 0))
WEAK_STUB(ClusterLbAsyncHostSelectionComplete,
          envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(nullptr, nullptr,
                                                                                 nullptr,
                                                                                 {nullptr, 0}))
WEAK_STUB(ClusterLbGetMemberUpdateHostAddress,
          envoy_dynamic_module_callback_cluster_lb_get_member_update_host_address(nullptr, 0, true,
                                                                                  nullptr))
WEAK_STUB(ClusterLbGetMemberUpdateHost,
          envoy_dynamic_module_callback_cluster_lb_get_member_update_host(nullptr, 0, true))
WEAK_STUB(ClusterLbGetMemberUpdateHostPackedAddress,
          envoy_dynamic_module_callback_cluster_lb_get_member_update_host_packed_address(nullptr, 0,
                                                                                         true,
                                                                                         nullptr))
WEAK_STUB(ClusterLbGetMemberUpdateHealthChangedHostCount,
          envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host_count(
              nullptr, nullptr))
WEAK_STUB(ClusterLbGetMemberUpdateHealthChangedHost,
          envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host(nullptr, 0,
                                                                                         nullptr,
                                                                                         nullptr))
WEAK_STUB(ClusterUpdateHostHealth,
          envoy_dynamic_module_callback_cluster_update_host_health(
              nullptr, nullptr, envoy_dynamic_module_type_host_health_Healthy))
WEAK_STUB(ClusterFindHostByAddress,
          envoy_dynamic_module_callback_cluster_find_host_by_address(nullptr, {nullptr, 0}))
WEAK_STUB(ClusterLbFindHostByAddress,
          envoy_dynamic_module_callback_cluster_lb_find_host_by_address(nullptr, {nullptr, 0}))
WEAK_STUB(ClusterLbGetHost, envoy_dynamic_module_callback_cluster_lb_get_host(nullptr, 0, 0))
WEAK_STUB(ClusterSchedulerNew, envoy_dynamic_module_callback_cluster_scheduler_new(nullptr))
WEAK_STUB(ClusterSchedulerDelete, envoy_dynamic_module_callback_cluster_scheduler_delete(nullptr))
WEAK_STUB(ClusterSchedulerCommit,
          envoy_dynamic_module_callback_cluster_scheduler_commit(nullptr, 0))
WEAK_STUB(ClusterRunOnAllWorkers,
          envoy_dynamic_module_callback_cluster_run_on_all_workers(nullptr, 0))
WEAK_STUB(ClusterWorkerSlotSet,
          envoy_dynamic_module_callback_cluster_worker_slot_set(nullptr, nullptr))
WEAK_STUB(ClusterWorkerSlotGet, envoy_dynamic_module_callback_cluster_worker_slot_get(nullptr))
WEAK_STUB(ClusterGetName, envoy_dynamic_module_callback_cluster_get_name(nullptr, nullptr))
WEAK_STUB(ClusterHttpCallout,
          envoy_dynamic_module_callback_cluster_http_callout(nullptr, nullptr, {nullptr, 0},
                                                             nullptr, 0, {nullptr, 0}, 0))
WEAK_STUB(ClusterConfigDefineCounter,
          envoy_dynamic_module_callback_cluster_config_define_counter(nullptr, {nullptr, 0},
                                                                      nullptr, 0, nullptr))
WEAK_STUB(ClusterConfigIncrementCounter,
          envoy_dynamic_module_callback_cluster_config_increment_counter(nullptr, 0, nullptr, 0, 0))
WEAK_STUB(ClusterConfigDefineGauge,
          envoy_dynamic_module_callback_cluster_config_define_gauge(nullptr, {nullptr, 0}, nullptr,
                                                                    0, nullptr))
WEAK_STUB(ClusterConfigSetGauge,
          envoy_dynamic_module_callback_cluster_config_set_gauge(nullptr, 0, nullptr, 0, 0))
WEAK_STUB(ClusterConfigIncrementGauge,
          envoy_dynamic_module_callback_cluster_config_increment_gauge(nullptr, 0, nullptr, 0, 0))
WEAK_STUB(ClusterConfigDecrementGauge,
          envoy_dynamic_module_callback_cluster_config_decrement_gauge(nullptr, 0, nullptr, 0, 0))
WEAK_STUB(ClusterConfigDefineHistogram,
          envoy_dynamic_module_callback_cluster_config_define_histogram(nullptr, {nullptr, 0},
                                                                        nullptr, 0, nullptr))
WEAK_STUB(ClusterConfigRecordHistogramValue,
          envoy_dynamic_module_callback_cluster_config_record_histogram_value(nullptr, 0, nullptr,
                                                                              0, 0))
WEAK_STUB(ClusterConfigResolveCounterVec,
          envoy_dynamic_module_callback_cluster_config_resolve_counter_vec(nullptr, 0, nullptr, 0,
                                                                           nullptr))
WEAK_STUB(ClusterConfigResolveGaugeVec,
          envoy_dynamic_module_callback_cluster_config_resolve_gauge_vec(nullptr, 0, nullptr, 0,
                                                                         nullptr))
WEAK_STUB(ClusterConfigResolveHistogramVec,
          envoy_dynamic_module_callback_cluster_config_resolve_histogram_vec(nullptr, 0, nullptr, 0,
                                                                             nullptr))
WEAK_STUB(ClusterMetricCounterAdd,
          envoy_dynamic_module_callback_cluster_metric_counter_add(nullptr, 0))
WEAK_STUB(ClusterMetricGaugeSet, envoy_dynamic_module_callback_cluster_metric_gauge_set(nullptr, 0))
WEAK_STUB(ClusterMetricGaugeAdd, envoy_dynamic_module_callback_cluster_metric_gauge_add(nullptr, 0))
WEAK_STUB(ClusterMetricGaugeSub, envoy_dynamic_module_callback_cluster_metric_gauge_sub(nullptr, 0))
WEAK_STUB(ClusterMetricHistogramRecord,
          envoy_dynamic_module_callback_cluster_metric_histogram_record(nullptr, 0))
WEAK_STUB(ClusterWorkerTimerNew, envoy_dynamic_module_callback_cluster_worker_timer_new(nullptr))
WEAK_STUB(ClusterWorkerTimerEnable,
          envoy_dynamic_module_callback_cluster_worker_timer_enable(nullptr, 0))
WEAK_STUB(ClusterWorkerTimerDisable,
          envoy_dynamic_module_callback_cluster_worker_timer_disable(nullptr))
WEAK_STUB(ClusterWorkerTimerEnabled,
          envoy_dynamic_module_callback_cluster_worker_timer_enabled(nullptr))
WEAK_STUB(ClusterWorkerTimerDelete,
          envoy_dynamic_module_callback_cluster_worker_timer_delete(nullptr))

WEAK_STUB(LbGetClusterName, envoy_dynamic_module_callback_lb_get_cluster_name(nullptr, nullptr))
WEAK_STUB(LbGetHostsCount, envoy_dynamic_module_callback_lb_get_hosts_count(nullptr, 0))
WEAK_STUB(LbGetHealthyHostsCount,
          envoy_dynamic_module_callback_lb_get_healthy_hosts_count(nullptr, 0))
WEAK_STUB(LbGetDegradedHostsCount,
          envoy_dynamic_module_callback_lb_get_degraded_hosts_count(nullptr, 0))
WEAK_STUB(LbGetPrioritySetSize, envoy_dynamic_module_callback_lb_get_priority_set_size(nullptr))
WEAK_STUB(LbGetHealthyHostAddress,
          envoy_dynamic_module_callback_lb_get_healthy_host_address(nullptr, 0, 0, nullptr))
WEAK_STUB(LbGetHealthyHostWeight,
          envoy_dynamic_module_callback_lb_get_healthy_host_weight(nullptr, 0, 0))
WEAK_STUB(LbGetHostHealth, envoy_dynamic_module_callback_lb_get_host_health(nullptr, 0, 0))
WEAK_STUB(LbGetHostHealthByAddress,
          envoy_dynamic_module_callback_lb_get_host_health_by_address(nullptr, {nullptr, 0},
                                                                      nullptr))
WEAK_STUB(LbGetHostAddress,
          envoy_dynamic_module_callback_lb_get_host_address(nullptr, 0, 0, nullptr))
WEAK_STUB(LbGetHostWeight, envoy_dynamic_module_callback_lb_get_host_weight(nullptr, 0, 0))
WEAK_STUB(LbGetHostLocality,
          envoy_dynamic_module_callback_lb_get_host_locality(nullptr, 0, 0, nullptr, nullptr,
                                                             nullptr))
WEAK_STUB(LbContextComputeHashKey,
          envoy_dynamic_module_callback_lb_context_compute_hash_key(nullptr, nullptr))
WEAK_STUB(LbContextGetDownstreamHeadersSize,
          envoy_dynamic_module_callback_lb_context_get_downstream_headers_size(nullptr))
WEAK_STUB(LbContextGetDownstreamHeaders,
          envoy_dynamic_module_callback_lb_context_get_downstream_headers(nullptr, nullptr))
WEAK_STUB(LbContextGetDownstreamHeader,
          envoy_dynamic_module_callback_lb_context_get_downstream_header(nullptr, {nullptr, 0},
                                                                         nullptr, 0, nullptr))
WEAK_STUB(LbContextGetHostSelectionRetryCount,
          envoy_dynamic_module_callback_lb_context_get_host_selection_retry_count(nullptr))
WEAK_STUB(LbContextShouldSelectAnotherHost,
          envoy_dynamic_module_callback_lb_context_should_select_another_host(nullptr, nullptr, 0,
                                                                              0))
WEAK_STUB(LbContextGetOverrideHost,
          envoy_dynamic_module_callback_lb_context_get_override_host(nullptr, nullptr, nullptr))
WEAK_STUB(LbSetHostData, envoy_dynamic_module_callback_lb_set_host_data(nullptr, 0, 0, 42))
WEAK_STUB(LbGetHostData, envoy_dynamic_module_callback_lb_get_host_data(nullptr, 0, 0, nullptr))
WEAK_STUB(LbGetHostMetadataString,
          envoy_dynamic_module_callback_lb_get_host_metadata_string(nullptr, 0, 0, {nullptr, 0},
                                                                    {nullptr, 0}, nullptr))
WEAK_STUB(LbGetHostMetadataNumber,
          envoy_dynamic_module_callback_lb_get_host_metadata_number(nullptr, 0, 0, {nullptr, 0},
                                                                    {nullptr, 0}, nullptr))
WEAK_STUB(LbGetHostMetadataBool,
          envoy_dynamic_module_callback_lb_get_host_metadata_bool(nullptr, 0, 0, {nullptr, 0},
                                                                  {nullptr, 0}, nullptr))
WEAK_STUB(LbGetLocalityCount, envoy_dynamic_module_callback_lb_get_locality_count(nullptr, 0))
WEAK_STUB(LbGetLocalityHostCount,
          envoy_dynamic_module_callback_lb_get_locality_host_count(nullptr, 0, 0))
WEAK_STUB(LbGetLocalityHostAddress,
          envoy_dynamic_module_callback_lb_get_locality_host_address(nullptr, 0, 0, 0, nullptr))
WEAK_STUB(LbGetLocalityWeight, envoy_dynamic_module_callback_lb_get_locality_weight(nullptr, 0, 0))
WEAK_STUB(LbGetMemberUpdateHostAddress,
          envoy_dynamic_module_callback_lb_get_member_update_host_address(nullptr, 0, true,
                                                                          nullptr))
WEAK_STUB(LbGetHostStat, envoy_dynamic_module_callback_lb_get_host_stat(
                             nullptr, 0, 0, envoy_dynamic_module_type_host_stat_RqTotal))
WEAK_STUB(LbGetHealthyHostStat, envoy_dynamic_module_callback_lb_get_healthy_host_stat(
                                    nullptr, 0, 0, envoy_dynamic_module_type_host_stat_RqTotal))

WEAK_STUB(LbConfigDefineCounter,
          envoy_dynamic_module_callback_lb_config_define_counter(nullptr, {"counter", 7}, nullptr,
                                                                 0, nullptr))
WEAK_STUB(LbConfigIncrementCounter,
          envoy_dynamic_module_callback_lb_config_increment_counter(nullptr, 0, nullptr, 0, 1))
WEAK_STUB(LbConfigDefineGauge,
          envoy_dynamic_module_callback_lb_config_define_gauge(nullptr, {"gauge", 5}, nullptr, 0,
                                                               nullptr))
WEAK_STUB(LbConfigSetGauge,
          envoy_dynamic_module_callback_lb_config_set_gauge(nullptr, 0, nullptr, 0, 42))
WEAK_STUB(LbConfigIncrementGauge,
          envoy_dynamic_module_callback_lb_config_increment_gauge(nullptr, 0, nullptr, 0, 1))
WEAK_STUB(LbConfigDecrementGauge,
          envoy_dynamic_module_callback_lb_config_decrement_gauge(nullptr, 0, nullptr, 0, 1))
WEAK_STUB(LbConfigDefineHistogram,
          envoy_dynamic_module_callback_lb_config_define_histogram(nullptr, {"histogram", 9},
                                                                   nullptr, 0, nullptr))
WEAK_STUB(LbConfigRecordHistogramValue,
          envoy_dynamic_module_callback_lb_config_record_histogram_value(nullptr, 0, nullptr, 0,
                                                                         100))
WEAK_STUB(LbConfigHttpCallout,
          envoy_dynamic_module_callback_lb_config_http_callout(nullptr, nullptr, {nullptr, 0},
                                                               nullptr, 0, {nullptr, 0}, 0))
WEAK_STUB(LbConfigTimerEnable, envoy_dynamic_module_callback_lb_config_timer_enable(nullptr, 0))
WEAK_STUB(LbConfigTimerDisable, envoy_dynamic_module_callback_lb_config_timer_disable(nullptr))
WEAK_STUB(LbConfigScheduleOnServerInitialized,
          envoy_dynamic_module_callback_lb_config_schedule_on_server_initialized(
              nullptr, envoy_dynamic_module_type_lb_config_init_mode_AsyncPending))
WEAK_STUB(LbConfigSignalInitComplete,
          envoy_dynamic_module_callback_lb_config_signal_init_complete(nullptr))

WEAK_STUB(MatcherGetHeadersSize,
          envoy_dynamic_module_callback_matcher_get_headers_size(
              nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader))
WEAK_STUB(MatcherGetHeaders,
          envoy_dynamic_module_callback_matcher_get_headers(
              nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader, nullptr))
WEAK_STUB(MatcherGetHeaderValue,
          envoy_dynamic_module_callback_matcher_get_header_value(
              nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader, {nullptr, 0},
              nullptr, 0, nullptr))
WEAK_STUB(MatcherSetError, envoy_dynamic_module_callback_matcher_set_error(nullptr))

WEAK_STUB(LocalAddressSelectorSetAddress,
          envoy_dynamic_module_callback_local_address_selector_set_address(nullptr, {nullptr, 0},
                                                                           0))
WEAK_STUB(MatcherDataInputGetHeaderValue,
          envoy_dynamic_module_callback_matcher_data_input_get_header_value(
              nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader, {nullptr, 0},
              nullptr, 0, nullptr))
WEAK_STUB(MatcherDataInputSetResult,
          envoy_dynamic_module_callback_matcher_data_input_set_result(nullptr, {nullptr, 0}))

WEAK_STUB(NetworkFilterWrite,
          envoy_dynamic_module_callback_network_filter_write(nullptr, {nullptr, 0}, false))
WEAK_STUB(NetworkFilterInjectReadData,
          envoy_dynamic_module_callback_network_filter_inject_read_data(nullptr, {nullptr, 0},
                                                                        false))
WEAK_STUB(NetworkFilterInjectWriteData,
          envoy_dynamic_module_callback_network_filter_inject_write_data(nullptr, {nullptr, 0},
                                                                         false))
WEAK_STUB(NetworkFilterContinueReading,
          envoy_dynamic_module_callback_network_filter_continue_reading(nullptr))
WEAK_STUB(NetworkFilterClose,
          envoy_dynamic_module_callback_network_filter_close(
              nullptr, envoy_dynamic_module_type_network_connection_close_type_FlushWrite))
WEAK_STUB(NetworkFilterDisableClose,
          envoy_dynamic_module_callback_network_filter_disable_close(nullptr, false))
WEAK_STUB(NetworkFilterCloseWithDetails,
          envoy_dynamic_module_callback_network_filter_close_with_details(
              nullptr, envoy_dynamic_module_type_network_connection_close_type_FlushWrite,
              {nullptr, 0}))
WEAK_STUB(NetworkSetDynamicMetadataString,
          envoy_dynamic_module_callback_network_set_dynamic_metadata_string(nullptr, {nullptr, 0},
                                                                            {nullptr, 0},
                                                                            {nullptr, 0}))
WEAK_STUB(NetworkSetDynamicMetadataNumber,
          envoy_dynamic_module_callback_network_set_dynamic_metadata_number(nullptr, {nullptr, 0},
                                                                            {nullptr, 0}, 0))
WEAK_STUB(NetworkFilterEnableHalfClose,
          envoy_dynamic_module_callback_network_filter_enable_half_close(nullptr, false))
WEAK_STUB(NetworkFilterSetBufferLimits,
          envoy_dynamic_module_callback_network_filter_set_buffer_limits(nullptr, 0))
WEAK_STUB(NetworkFilterConfigTimerNew,
          envoy_dynamic_module_callback_network_filter_config_timer_new(nullptr))
WEAK_STUB(NetworkFilterConfigTimerEnable,
          envoy_dynamic_module_callback_network_filter_config_timer_enable(nullptr, 0))
WEAK_STUB(NetworkFilterConfigTimerDisable,
          envoy_dynamic_module_callback_network_filter_config_timer_disable(nullptr))
WEAK_STUB(NetworkFilterConfigTimerEnabled,
          envoy_dynamic_module_callback_network_filter_config_timer_enabled(nullptr))
WEAK_STUB(NetworkFilterConfigTimerDelete,
          envoy_dynamic_module_callback_network_filter_config_timer_delete(nullptr))
WEAK_STUB(NetworkFilterTimerNew, envoy_dynamic_module_callback_network_filter_timer_new(nullptr))
WEAK_STUB(NetworkFilterTimerEnable,
          envoy_dynamic_module_callback_network_filter_timer_enable(nullptr, 0))
WEAK_STUB(NetworkFilterTimerDisable,
          envoy_dynamic_module_callback_network_filter_timer_disable(nullptr))
WEAK_STUB(NetworkFilterTimerEnabled,
          envoy_dynamic_module_callback_network_filter_timer_enabled(nullptr))
WEAK_STUB(NetworkFilterTimerDelete,
          envoy_dynamic_module_callback_network_filter_timer_delete(nullptr))
WEAK_STUB(NetworkFilterSchedulerCommit,
          envoy_dynamic_module_callback_network_filter_scheduler_commit(nullptr, 0))
WEAK_STUB(NetworkFilterSchedulerDelete,
          envoy_dynamic_module_callback_network_filter_scheduler_delete(nullptr))
WEAK_STUB(NetworkFilterConfigSchedulerDelete,
          envoy_dynamic_module_callback_network_filter_config_scheduler_delete(nullptr))
WEAK_STUB(NetworkFilterConfigSchedulerCommit,
          envoy_dynamic_module_callback_network_filter_config_scheduler_commit(nullptr, 0))
WEAK_STUB(NetworkFilterConfigGetLoadShedPoint,
          envoy_dynamic_module_callback_network_filter_config_get_load_shed_point(nullptr,
                                                                                  {nullptr, 0}))
WEAK_STUB(NetworkSetSocketOptionInt,
          envoy_dynamic_module_callback_network_set_socket_option_int(
              nullptr, 0, 0, envoy_dynamic_module_type_socket_option_state_Prebind, 0))
WEAK_STUB(NetworkSetSocketOptionBytes,
          envoy_dynamic_module_callback_network_set_socket_option_bytes(
              nullptr, 0, 0, envoy_dynamic_module_type_socket_option_state_Prebind, {nullptr, 0}))
WEAK_STUB(NetworkGetSocketOptions,
          envoy_dynamic_module_callback_network_get_socket_options(nullptr, nullptr))
WEAK_STUB(ListenerFilterSchedulerCommit,
          envoy_dynamic_module_callback_listener_filter_scheduler_commit(nullptr, 0))
WEAK_STUB(ListenerFilterSchedulerDelete,
          envoy_dynamic_module_callback_listener_filter_scheduler_delete(nullptr))
WEAK_STUB(ListenerFilterConfigSchedulerDelete,
          envoy_dynamic_module_callback_listener_filter_config_scheduler_delete(nullptr))
WEAK_STUB(ListenerFilterConfigSchedulerCommit,
          envoy_dynamic_module_callback_listener_filter_config_scheduler_commit(nullptr, 0))
WEAK_STUB(ListenerFilterConfigGetLoadShedPoint,
          envoy_dynamic_module_callback_listener_filter_config_get_load_shed_point(nullptr,
                                                                                   {nullptr, 0}))
WEAK_STUB(AccessLoggerGetBytesInfo,
          envoy_dynamic_module_callback_access_logger_get_bytes_info(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetDownstreamWireBytes,
          envoy_dynamic_module_callback_access_logger_get_downstream_wire_bytes(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetTimingInfo,
          envoy_dynamic_module_callback_access_logger_get_timing_info(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetTimingInfoV2,
          envoy_dynamic_module_callback_access_logger_get_timing_info_v2(nullptr, nullptr))
WEAK_STUB(ListenerFilterCloseSocket,
          envoy_dynamic_module_callback_listener_filter_close_socket(nullptr, {nullptr, 0}))
WEAK_STUB(ListenerFilterSetDownstreamTransportFailureReason,
          envoy_dynamic_module_callback_listener_filter_set_downstream_transport_failure_reason(
              nullptr, {nullptr, 0}))
WEAK_STUB(ListenerFilterSetDynamicMetadataString,
          envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_string(
              nullptr, {nullptr, 0}, {nullptr, 0}, {nullptr, 0}))
WEAK_STUB(ListenerFilterUseOriginalDst,
          envoy_dynamic_module_callback_listener_filter_use_original_dst(nullptr, false))

WEAK_STUB(NetworkFilterGetReadBufferChunks,
          envoy_dynamic_module_callback_network_filter_get_read_buffer_chunks(nullptr, nullptr))
WEAK_STUB(NetworkFilterGetWriteBufferChunks,
          envoy_dynamic_module_callback_network_filter_get_write_buffer_chunks(nullptr, nullptr))
WEAK_STUB(NetworkFilterDrainReadBuffer,
          envoy_dynamic_module_callback_network_filter_drain_read_buffer(nullptr, 0))
WEAK_STUB(NetworkFilterDrainWriteBuffer,
          envoy_dynamic_module_callback_network_filter_drain_write_buffer(nullptr, 0))
WEAK_STUB(NetworkFilterPrependReadBuffer,
          envoy_dynamic_module_callback_network_filter_prepend_read_buffer(nullptr, {nullptr, 0}))
WEAK_STUB(NetworkFilterAppendReadBuffer,
          envoy_dynamic_module_callback_network_filter_append_read_buffer(nullptr, {nullptr, 0}))
WEAK_STUB(NetworkFilterPrependWriteBuffer,
          envoy_dynamic_module_callback_network_filter_prepend_write_buffer(nullptr, {nullptr, 0}))
WEAK_STUB(NetworkFilterAppendWriteBuffer,
          envoy_dynamic_module_callback_network_filter_append_write_buffer(nullptr, {nullptr, 0}))
WEAK_STUB(NetworkFilterGetRemoteAddress,
          envoy_dynamic_module_callback_network_filter_get_remote_address(nullptr, nullptr,
                                                                          nullptr))
WEAK_STUB(NetworkFilterGetLocalAddress,
          envoy_dynamic_module_callback_network_filter_get_local_address(nullptr, nullptr, nullptr))
WEAK_STUB(NetworkFilterIsSsl, envoy_dynamic_module_callback_network_filter_is_ssl(nullptr))
WEAK_STUB(NetworkFilterGetRequestedServerName,
          envoy_dynamic_module_callback_network_filter_get_requested_server_name(nullptr, nullptr))
WEAK_STUB(NetworkFilterGetDirectRemoteAddress,
          envoy_dynamic_module_callback_network_filter_get_direct_remote_address(nullptr, nullptr,
                                                                                 nullptr))
WEAK_STUB(NetworkFilterGetSslUriSans,
          envoy_dynamic_module_callback_network_filter_get_ssl_uri_sans(nullptr, nullptr))
WEAK_STUB(NetworkFilterGetSslDnsSans,
          envoy_dynamic_module_callback_network_filter_get_ssl_dns_sans(nullptr, nullptr))
WEAK_STUB(NetworkFilterGetSslSubject,
          envoy_dynamic_module_callback_network_filter_get_ssl_subject(nullptr, nullptr))
WEAK_STUB(NetworkSetFilterStateBytes,
          envoy_dynamic_module_callback_network_set_filter_state_bytes(nullptr, {nullptr, 0},
                                                                       {nullptr, 0}))
WEAK_STUB(NetworkGetFilterStateBytes,
          envoy_dynamic_module_callback_network_get_filter_state_bytes(nullptr, {nullptr, 0},
                                                                       nullptr))
WEAK_STUB(NetworkSetFilterStateTyped,
          envoy_dynamic_module_callback_network_set_filter_state_typed(nullptr, {nullptr, 0},
                                                                       {nullptr, 0}))
WEAK_STUB(NetworkGetFilterStateTyped,
          envoy_dynamic_module_callback_network_get_filter_state_typed(nullptr, {nullptr, 0},
                                                                       nullptr))
WEAK_STUB(NetworkGetDynamicMetadataString,
          envoy_dynamic_module_callback_network_get_dynamic_metadata_string(nullptr, {nullptr, 0},
                                                                            {nullptr, 0}, nullptr))
WEAK_STUB(NetworkGetDynamicMetadataNumber,
          envoy_dynamic_module_callback_network_get_dynamic_metadata_number(nullptr, {nullptr, 0},
                                                                            {nullptr, 0}, nullptr))
WEAK_STUB(NetworkFilterGetClusterHostCount,
          envoy_dynamic_module_callback_network_filter_get_cluster_host_count(nullptr, {nullptr, 0},
                                                                              0, nullptr, nullptr,
                                                                              nullptr))
WEAK_STUB(NetworkFilterGetUpstreamHostAddress,
          envoy_dynamic_module_callback_network_filter_get_upstream_host_address(nullptr, nullptr,
                                                                                 nullptr))
WEAK_STUB(NetworkFilterGetUpstreamHostHostname,
          envoy_dynamic_module_callback_network_filter_get_upstream_host_hostname(nullptr, nullptr))
WEAK_STUB(NetworkFilterGetUpstreamHostCluster,
          envoy_dynamic_module_callback_network_filter_get_upstream_host_cluster(nullptr, nullptr))
WEAK_STUB(NetworkFilterHasUpstreamHost,
          envoy_dynamic_module_callback_network_filter_has_upstream_host(nullptr))
WEAK_STUB(NetworkFilterGetUpstreamConnectionId,
          envoy_dynamic_module_callback_network_filter_get_upstream_connection_id(nullptr))
WEAK_STUB(NetworkFilterSetUpstreamHost,
          envoy_dynamic_module_callback_network_filter_set_upstream_host(nullptr, {nullptr, 0},
                                                                         {nullptr, 0}, 0))
WEAK_STUB(NetworkFilterSetUpstreamCluster,
          envoy_dynamic_module_callback_network_filter_set_upstream_cluster(nullptr, {nullptr, 0}))
WEAK_STUB(NetworkFilterSetUpstreamLocalAddress,
          envoy_dynamic_module_callback_network_filter_set_upstream_local_address(nullptr,
                                                                                  {nullptr, 0}, 0))
WEAK_STUB(NetworkFilterSetUpstreamTransportFailureReason,
          envoy_dynamic_module_callback_network_filter_set_upstream_transport_failure_reason(
              nullptr, {nullptr, 0}))
WEAK_STUB(NetworkFilterSetUpstreamLocalCloseReason,
          envoy_dynamic_module_callback_network_filter_set_upstream_local_close_reason(nullptr,
                                                                                       {nullptr,
                                                                                        0}))
WEAK_STUB(NetworkFilterSetUpstreamDetectedCloseType,
          envoy_dynamic_module_callback_network_filter_set_upstream_detected_close_type(
              nullptr, envoy_dynamic_module_type_detected_close_type_Normal))
WEAK_STUB(NetworkFilterSetUpstreamRequestAttemptCount,
          envoy_dynamic_module_callback_network_filter_set_upstream_request_attempt_count(nullptr,
                                                                                          0))
WEAK_STUB(NetworkFilterRecordUpstreamTiming,
          envoy_dynamic_module_callback_network_filter_record_upstream_timing(
              nullptr, envoy_dynamic_module_type_upstream_timing_event_ConnectStart))
WEAK_STUB(NetworkFilterAddUpstreamWireBytes,
          envoy_dynamic_module_callback_network_filter_add_upstream_wire_bytes(nullptr, 0, 0))
WEAK_STUB(NetworkFilterAddDownstreamWireBytes,
          envoy_dynamic_module_callback_network_filter_add_downstream_wire_bytes(nullptr, 0, 0))
WEAK_STUB(NetworkFilterSetResponseFlag,
          envoy_dynamic_module_callback_network_filter_set_response_flag(
              nullptr, envoy_dynamic_module_type_response_flag_UpstreamConnectionFailure))
WEAK_STUB(NetworkFilterAddCustomFlag,
          envoy_dynamic_module_callback_network_filter_add_custom_flag(nullptr, {nullptr, 0}))
WEAK_STUB(NetworkFilterFlushAccessLog,
          envoy_dynamic_module_callback_network_filter_flush_access_log(
              nullptr, envoy_dynamic_module_type_access_log_type_TcpUpstreamConnected))
WEAK_STUB(NetworkFilterStartDownstreamSecureTransport,
          envoy_dynamic_module_callback_network_filter_start_downstream_secure_transport(nullptr))
WEAK_STUB(NetworkFilterStartUpstreamSecureTransport,
          envoy_dynamic_module_callback_network_filter_start_upstream_secure_transport(nullptr))
WEAK_STUB(NetworkFilterReadEnabled,
          envoy_dynamic_module_callback_network_filter_read_enabled(nullptr))
WEAK_STUB(NetworkFilterIsHalfCloseEnabled,
          envoy_dynamic_module_callback_network_filter_is_half_close_enabled(nullptr))
WEAK_STUB(NetworkFilterAboveHighWatermark,
          envoy_dynamic_module_callback_network_filter_above_high_watermark(nullptr))
WEAK_STUB(NetworkFilterGetConnectionWriteBufferLength,
          envoy_dynamic_module_callback_network_filter_get_connection_write_buffer_length(nullptr,
                                                                                          nullptr))
WEAK_STUB(NetworkFilterEnableWriteBufferDrainedEvents,
          envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events(nullptr))
WEAK_STUB(NetworkGetSocketOptionInt,
          envoy_dynamic_module_callback_network_get_socket_option_int(
              nullptr, 0, 0, envoy_dynamic_module_type_socket_option_state_Prebind, nullptr))
WEAK_STUB(NetworkGetSocketOptionBytes,
          envoy_dynamic_module_callback_network_get_socket_option_bytes(
              nullptr, 0, 0, envoy_dynamic_module_type_socket_option_state_Prebind, nullptr))
WEAK_STUB(ListenerFilterGetBufferChunk,
          envoy_dynamic_module_callback_listener_filter_get_buffer_chunk(nullptr, nullptr))
WEAK_STUB(ListenerFilterDrainBuffer,
          envoy_dynamic_module_callback_listener_filter_drain_buffer(nullptr, 0))
WEAK_STUB(ListenerFilterGetRemoteAddress,
          envoy_dynamic_module_callback_listener_filter_get_remote_address(nullptr, nullptr,
                                                                           nullptr))
WEAK_STUB(ListenerFilterGetDirectRemoteAddress,
          envoy_dynamic_module_callback_listener_filter_get_direct_remote_address(nullptr, nullptr,
                                                                                  nullptr))
WEAK_STUB(ListenerFilterGetLocalAddress,
          envoy_dynamic_module_callback_listener_filter_get_local_address(nullptr, nullptr,
                                                                          nullptr))
WEAK_STUB(ListenerFilterGetDirectLocalAddress,
          envoy_dynamic_module_callback_listener_filter_get_direct_local_address(nullptr, nullptr,
                                                                                 nullptr))
WEAK_STUB(AccessLoggerGetConnectionTerminationDetails,
          envoy_dynamic_module_callback_access_logger_get_connection_termination_details(nullptr,
                                                                                         nullptr))
WEAK_STUB(AccessLoggerGetDownstreamDirectLocalAddress,
          envoy_dynamic_module_callback_access_logger_get_downstream_direct_local_address(nullptr,
                                                                                          nullptr,
                                                                                          nullptr))
WEAK_STUB(AccessLoggerGetDownstreamDirectRemoteAddress,
          envoy_dynamic_module_callback_access_logger_get_downstream_direct_remote_address(nullptr,
                                                                                           nullptr,
                                                                                           nullptr))
WEAK_STUB(AccessLoggerGetDownstreamLocalAddress,
          envoy_dynamic_module_callback_access_logger_get_downstream_local_address(nullptr, nullptr,
                                                                                   nullptr))
WEAK_STUB(AccessLoggerGetDownstreamLocalDnsSan,
          envoy_dynamic_module_callback_access_logger_get_downstream_local_dns_san(nullptr,
                                                                                   nullptr))
WEAK_STUB(AccessLoggerGetDownstreamLocalSubject,
          envoy_dynamic_module_callback_access_logger_get_downstream_local_subject(nullptr,
                                                                                   nullptr))
WEAK_STUB(AccessLoggerGetDownstreamLocalUriSan,
          envoy_dynamic_module_callback_access_logger_get_downstream_local_uri_san(nullptr,
                                                                                   nullptr))
WEAK_STUB(AccessLoggerGetDownstreamPeerCertDigest,
          envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_digest(nullptr,
                                                                                      nullptr))
WEAK_STUB(AccessLoggerGetDownstreamPeerCertPresented,
          envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_presented(nullptr))
WEAK_STUB(AccessLoggerGetDownstreamPeerCertValidated,
          envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_validated(nullptr))
WEAK_STUB(AccessLoggerGetDownstreamPeerDnsSan,
          envoy_dynamic_module_callback_access_logger_get_downstream_peer_dns_san(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetDownstreamPeerFingerprint1,
          envoy_dynamic_module_callback_access_logger_get_downstream_peer_fingerprint_1(nullptr,
                                                                                        nullptr))
WEAK_STUB(AccessLoggerGetDownstreamPeerIssuer,
          envoy_dynamic_module_callback_access_logger_get_downstream_peer_issuer(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetDownstreamPeerSerial,
          envoy_dynamic_module_callback_access_logger_get_downstream_peer_serial(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetDownstreamPeerSubject,
          envoy_dynamic_module_callback_access_logger_get_downstream_peer_subject(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetDownstreamPeerUriSan,
          envoy_dynamic_module_callback_access_logger_get_downstream_peer_uri_san(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetDownstreamRemoteAddress,
          envoy_dynamic_module_callback_access_logger_get_downstream_remote_address(nullptr,
                                                                                    nullptr,
                                                                                    nullptr))
WEAK_STUB(AccessLoggerGetDownstreamTlsCipher,
          envoy_dynamic_module_callback_access_logger_get_downstream_tls_cipher(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetDownstreamTlsSessionId,
          envoy_dynamic_module_callback_access_logger_get_downstream_tls_session_id(nullptr,
                                                                                    nullptr))
WEAK_STUB(AccessLoggerGetDownstreamTlsVersion,
          envoy_dynamic_module_callback_access_logger_get_downstream_tls_version(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetDownstreamTransportFailureReason,
          envoy_dynamic_module_callback_access_logger_get_downstream_transport_failure_reason(
              nullptr, nullptr))
WEAK_STUB(AccessLoggerGetDynamicMetadata,
          envoy_dynamic_module_callback_access_logger_get_dynamic_metadata(nullptr, {nullptr, 0},
                                                                           {nullptr, 0}, nullptr))
WEAK_STUB(AccessLoggerGetDynamicMetadataNumber,
          envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_number(
              nullptr, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(AccessLoggerGetDynamicMetadataBool,
          envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_bool(
              nullptr, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(AccessLoggerGetFilterState,
          envoy_dynamic_module_callback_access_logger_get_filter_state(nullptr, {nullptr, 0},
                                                                       nullptr))
WEAK_STUB(AccessLoggerGetFilterStateFieldString,
          envoy_dynamic_module_callback_access_logger_get_filter_state_field_string(
              nullptr, envoy_dynamic_module_type_filter_state_source_Upstream, {nullptr, 0},
              {nullptr, 0}, nullptr))
WEAK_STUB(AccessLoggerGetFilterStateFieldInt,
          envoy_dynamic_module_callback_access_logger_get_filter_state_field_int(
              nullptr, envoy_dynamic_module_type_filter_state_source_Upstream, {nullptr, 0},
              {nullptr, 0}, nullptr))
WEAK_STUB(AccessLoggerGetHeaderValue,
          envoy_dynamic_module_callback_access_logger_get_header_value(
              nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader, {nullptr, 0},
              nullptr, 0, nullptr))
WEAK_STUB(AccessLoggerGetHeaders,
          envoy_dynamic_module_callback_access_logger_get_headers(
              nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader, nullptr))
WEAK_STUB(AccessLoggerGetJa3Hash,
          envoy_dynamic_module_callback_access_logger_get_ja3_hash(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetJa4Hash,
          envoy_dynamic_module_callback_access_logger_get_ja4_hash(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetLocalReplyBody,
          envoy_dynamic_module_callback_access_logger_get_local_reply_body(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetProtocol,
          envoy_dynamic_module_callback_access_logger_get_protocol(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetRequestId,
          envoy_dynamic_module_callback_access_logger_get_request_id(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetRequestedServerName,
          envoy_dynamic_module_callback_access_logger_get_requested_server_name(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetResponseCodeDetails,
          envoy_dynamic_module_callback_access_logger_get_response_code_details(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetRouteName,
          envoy_dynamic_module_callback_access_logger_get_route_name(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetSpanId,
          envoy_dynamic_module_callback_access_logger_get_span_id(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetTraceId,
          envoy_dynamic_module_callback_access_logger_get_trace_id(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamCluster,
          envoy_dynamic_module_callback_access_logger_get_upstream_cluster(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamHost,
          envoy_dynamic_module_callback_access_logger_get_upstream_host(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamLocalAddress,
          envoy_dynamic_module_callback_access_logger_get_upstream_local_address(nullptr, nullptr,
                                                                                 nullptr))
WEAK_STUB(AccessLoggerGetUpstreamLocalDnsSan,
          envoy_dynamic_module_callback_access_logger_get_upstream_local_dns_san(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamLocalSubject,
          envoy_dynamic_module_callback_access_logger_get_upstream_local_subject(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamLocalUriSan,
          envoy_dynamic_module_callback_access_logger_get_upstream_local_uri_san(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamPeerCertDigest,
          envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_digest(nullptr,
                                                                                    nullptr))
WEAK_STUB(AccessLoggerGetUpstreamPeerDnsSan,
          envoy_dynamic_module_callback_access_logger_get_upstream_peer_dns_san(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamPeerIssuer,
          envoy_dynamic_module_callback_access_logger_get_upstream_peer_issuer(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamPeerSubject,
          envoy_dynamic_module_callback_access_logger_get_upstream_peer_subject(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamPeerUriSan,
          envoy_dynamic_module_callback_access_logger_get_upstream_peer_uri_san(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamProtocol,
          envoy_dynamic_module_callback_access_logger_get_upstream_protocol(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamRemoteAddress,
          envoy_dynamic_module_callback_access_logger_get_upstream_remote_address(nullptr, nullptr,
                                                                                  nullptr))
WEAK_STUB(AccessLoggerGetUpstreamTlsCipher,
          envoy_dynamic_module_callback_access_logger_get_upstream_tls_cipher(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamTlsSessionId,
          envoy_dynamic_module_callback_access_logger_get_upstream_tls_session_id(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamTlsVersion,
          envoy_dynamic_module_callback_access_logger_get_upstream_tls_version(nullptr, nullptr))
WEAK_STUB(AccessLoggerGetUpstreamTransportFailureReason,
          envoy_dynamic_module_callback_access_logger_get_upstream_transport_failure_reason(
              nullptr, nullptr))
WEAK_STUB(AccessLoggerGetVirtualClusterName,
          envoy_dynamic_module_callback_access_logger_get_virtual_cluster_name(nullptr, nullptr))
WEAK_STUB(AccessLoggerHasResponseFlag,
          envoy_dynamic_module_callback_access_logger_has_response_flag(
              nullptr, envoy_dynamic_module_type_response_flag_FailedLocalHealthCheck))
WEAK_STUB(AccessLoggerIsHealthCheck,
          envoy_dynamic_module_callback_access_logger_is_health_check(nullptr))
WEAK_STUB(AccessLoggerIsMtls, envoy_dynamic_module_callback_access_logger_is_mtls(nullptr))
WEAK_STUB(AccessLoggerIsTraceSampled,
          envoy_dynamic_module_callback_access_logger_is_trace_sampled(nullptr))
WEAK_STUB(ListenerFilterGetDetectedTransportProtocol,
          envoy_dynamic_module_callback_listener_filter_get_detected_transport_protocol(nullptr,
                                                                                        nullptr))
WEAK_STUB(ListenerFilterGetDynamicMetadataString,
          envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_string(
              nullptr, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(ListenerFilterGetJa3Hash,
          envoy_dynamic_module_callback_listener_filter_get_ja3_hash(nullptr, nullptr))
WEAK_STUB(ListenerFilterGetJa4Hash,
          envoy_dynamic_module_callback_listener_filter_get_ja4_hash(nullptr, nullptr))
WEAK_STUB(ListenerFilterGetOriginalDst,
          envoy_dynamic_module_callback_listener_filter_get_original_dst(nullptr, nullptr, nullptr))
WEAK_STUB(ListenerFilterGetRequestedApplicationProtocols,
          envoy_dynamic_module_callback_listener_filter_get_requested_application_protocols(
              nullptr, nullptr))
WEAK_STUB(ListenerFilterGetRequestedServerName,
          envoy_dynamic_module_callback_listener_filter_get_requested_server_name(nullptr, nullptr))
WEAK_STUB(ListenerFilterGetSocketOptionBytes,
          envoy_dynamic_module_callback_listener_filter_get_socket_option_bytes(nullptr, 0, 0,
                                                                                nullptr, 0,
                                                                                nullptr))
WEAK_STUB(ListenerFilterGetSocketOptionInt,
          envoy_dynamic_module_callback_listener_filter_get_socket_option_int(nullptr, 0, 0,
                                                                              nullptr))
WEAK_STUB(ListenerFilterGetSslDnsSans,
          envoy_dynamic_module_callback_listener_filter_get_ssl_dns_sans(nullptr, nullptr))
WEAK_STUB(ListenerFilterGetSslSubject,
          envoy_dynamic_module_callback_listener_filter_get_ssl_subject(nullptr, nullptr))
WEAK_STUB(ListenerFilterGetSslUriSans,
          envoy_dynamic_module_callback_listener_filter_get_ssl_uri_sans(nullptr, nullptr))
WEAK_STUB(ListenerFilterIsLocalAddressRestored,
          envoy_dynamic_module_callback_listener_filter_is_local_address_restored(nullptr))
WEAK_STUB(ListenerFilterIsSsl, envoy_dynamic_module_callback_listener_filter_is_ssl(nullptr))
WEAK_STUB(ListenerFilterSetSocketOptionBytes,
          envoy_dynamic_module_callback_listener_filter_set_socket_option_bytes(nullptr, 0, 0,
                                                                                {nullptr, 0}))
WEAK_STUB(ListenerFilterSetSocketOptionInt,
          envoy_dynamic_module_callback_listener_filter_set_socket_option_int(nullptr, 0, 0, 0))
WEAK_STUB(UdpListenerFilterGetDatagramDataChunks,
          envoy_dynamic_module_callback_udp_listener_filter_get_datagram_data_chunks(nullptr,
                                                                                     nullptr))
WEAK_STUB(UdpListenerFilterGetLocalAddress,
          envoy_dynamic_module_callback_udp_listener_filter_get_local_address(nullptr, nullptr,
                                                                              nullptr))
WEAK_STUB(UdpListenerFilterGetPeerAddress,
          envoy_dynamic_module_callback_udp_listener_filter_get_peer_address(nullptr, nullptr,
                                                                             nullptr))
WEAK_STUB(UdpListenerFilterSendDatagram,
          envoy_dynamic_module_callback_udp_listener_filter_send_datagram(nullptr, {nullptr, 0},
                                                                          {nullptr, 0}, 0))
WEAK_STUB(UdpListenerFilterSetDatagramData,
          envoy_dynamic_module_callback_udp_listener_filter_set_datagram_data(nullptr,
                                                                              {nullptr, 0}))

WEAK_STUB(NetworkFilterGetReadBufferChunksSize,
          envoy_dynamic_module_callback_network_filter_get_read_buffer_chunks_size(nullptr))
WEAK_STUB(NetworkFilterGetReadBufferSize,
          envoy_dynamic_module_callback_network_filter_get_read_buffer_size(nullptr))
WEAK_STUB(NetworkFilterGetWriteBufferChunksSize,
          envoy_dynamic_module_callback_network_filter_get_write_buffer_chunks_size(nullptr))
WEAK_STUB(NetworkFilterGetWriteBufferSize,
          envoy_dynamic_module_callback_network_filter_get_write_buffer_size(nullptr))
WEAK_STUB(NetworkFilterGetConnectionId,
          envoy_dynamic_module_callback_network_filter_get_connection_id(nullptr))
WEAK_STUB(NetworkFilterGetSslUriSansSize,
          envoy_dynamic_module_callback_network_filter_get_ssl_uri_sans_size(nullptr))
WEAK_STUB(NetworkFilterGetSslDnsSansSize,
          envoy_dynamic_module_callback_network_filter_get_ssl_dns_sans_size(nullptr))
WEAK_STUB(NetworkFilterGetBufferLimit,
          envoy_dynamic_module_callback_network_filter_get_buffer_limit(nullptr))
WEAK_STUB(NetworkFilterGetWorkerIndex,
          envoy_dynamic_module_callback_network_filter_get_worker_index(nullptr))
WEAK_STUB(NetworkGetSocketOptionsSize,
          envoy_dynamic_module_callback_network_get_socket_options_size(nullptr))
WEAK_STUB(AccessLoggerGetAttemptCount,
          envoy_dynamic_module_callback_access_logger_get_attempt_count(nullptr))
WEAK_STUB(AccessLoggerGetAttributeBool,
          envoy_dynamic_module_callback_access_logger_get_attribute_bool(
              nullptr, envoy_dynamic_module_type_attribute_id_ConnectionMtls, nullptr))
WEAK_STUB(AccessLoggerGetAttributeInt,
          envoy_dynamic_module_callback_access_logger_get_attribute_int(
              nullptr, envoy_dynamic_module_type_attribute_id_ResponseCode, nullptr))
WEAK_STUB(AccessLoggerGetAttributeString,
          envoy_dynamic_module_callback_access_logger_get_attribute_string(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestProtocol, nullptr))
WEAK_STUB(AccessLoggerGetConnectionId,
          envoy_dynamic_module_callback_access_logger_get_connection_id(nullptr))
WEAK_STUB(AccessLoggerGetDownstreamLocalDnsSanSize,
          envoy_dynamic_module_callback_access_logger_get_downstream_local_dns_san_size(nullptr))
WEAK_STUB(AccessLoggerGetDownstreamLocalUriSanSize,
          envoy_dynamic_module_callback_access_logger_get_downstream_local_uri_san_size(nullptr))
WEAK_STUB(AccessLoggerGetDownstreamPeerCertVEnd,
          envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_v_end(nullptr))
WEAK_STUB(AccessLoggerGetDownstreamPeerCertVStart,
          envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_v_start(nullptr))
WEAK_STUB(AccessLoggerGetDownstreamPeerDnsSanSize,
          envoy_dynamic_module_callback_access_logger_get_downstream_peer_dns_san_size(nullptr))
WEAK_STUB(AccessLoggerGetDownstreamPeerUriSanSize,
          envoy_dynamic_module_callback_access_logger_get_downstream_peer_uri_san_size(nullptr))
WEAK_STUB(AccessLoggerGetHeadersSize,
          envoy_dynamic_module_callback_access_logger_get_headers_size(
              nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader))
WEAK_STUB(AccessLoggerGetRequestHeadersBytes,
          envoy_dynamic_module_callback_access_logger_get_request_headers_bytes(nullptr))
WEAK_STUB(AccessLoggerGetResponseCode,
          envoy_dynamic_module_callback_access_logger_get_response_code(nullptr))
WEAK_STUB(AccessLoggerGetResponseFlags,
          envoy_dynamic_module_callback_access_logger_get_response_flags(nullptr))
WEAK_STUB(AccessLoggerGetResponseHeadersBytes,
          envoy_dynamic_module_callback_access_logger_get_response_headers_bytes(nullptr))
WEAK_STUB(AccessLoggerGetResponseTrailersBytes,
          envoy_dynamic_module_callback_access_logger_get_response_trailers_bytes(nullptr))
WEAK_STUB(AccessLoggerGetUpstreamConnectionId,
          envoy_dynamic_module_callback_access_logger_get_upstream_connection_id(nullptr))
WEAK_STUB(AccessLoggerGetUpstreamLocalDnsSanSize,
          envoy_dynamic_module_callback_access_logger_get_upstream_local_dns_san_size(nullptr))
WEAK_STUB(AccessLoggerGetUpstreamLocalUriSanSize,
          envoy_dynamic_module_callback_access_logger_get_upstream_local_uri_san_size(nullptr))
WEAK_STUB(AccessLoggerGetUpstreamPeerCertVEnd,
          envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_v_end(nullptr))
WEAK_STUB(AccessLoggerGetUpstreamPeerCertVStart,
          envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_v_start(nullptr))
WEAK_STUB(AccessLoggerGetUpstreamPeerDnsSanSize,
          envoy_dynamic_module_callback_access_logger_get_upstream_peer_dns_san_size(nullptr))
WEAK_STUB(AccessLoggerGetUpstreamPeerUriSanSize,
          envoy_dynamic_module_callback_access_logger_get_upstream_peer_uri_san_size(nullptr))
WEAK_STUB(AccessLoggerGetUpstreamPoolReadyDurationNs,
          envoy_dynamic_module_callback_access_logger_get_upstream_pool_ready_duration_ns(nullptr))
WEAK_STUB(AccessLoggerGetWorkerIndex,
          envoy_dynamic_module_callback_access_logger_get_worker_index(nullptr))
WEAK_STUB(ListenerFilterGetConnectionStartTimeMs,
          envoy_dynamic_module_callback_listener_filter_get_connection_start_time_ms(nullptr))
WEAK_STUB(
    ListenerFilterGetRequestedApplicationProtocolsSize,
    envoy_dynamic_module_callback_listener_filter_get_requested_application_protocols_size(nullptr))
WEAK_STUB(ListenerFilterGetSocketFd,
          envoy_dynamic_module_callback_listener_filter_get_socket_fd(nullptr))
WEAK_STUB(ListenerFilterGetSslDnsSansSize,
          envoy_dynamic_module_callback_listener_filter_get_ssl_dns_sans_size(nullptr))
WEAK_STUB(ListenerFilterGetSslUriSansSize,
          envoy_dynamic_module_callback_listener_filter_get_ssl_uri_sans_size(nullptr))
WEAK_STUB(ListenerFilterGetWorkerIndex,
          envoy_dynamic_module_callback_listener_filter_get_worker_index(nullptr))
WEAK_STUB(ListenerFilterMaxReadBytes,
          envoy_dynamic_module_callback_listener_filter_max_read_bytes(nullptr))
WEAK_STUB(ListenerFilterWriteToSocket,
          envoy_dynamic_module_callback_listener_filter_write_to_socket(nullptr, {nullptr, 0}))
WEAK_STUB(UdpListenerFilterGetDatagramDataChunksSize,
          envoy_dynamic_module_callback_udp_listener_filter_get_datagram_data_chunks_size(nullptr))
WEAK_STUB(UdpListenerFilterGetDatagramDataSize,
          envoy_dynamic_module_callback_udp_listener_filter_get_datagram_data_size(nullptr))
WEAK_STUB(UdpListenerFilterGetWorkerIndex,
          envoy_dynamic_module_callback_udp_listener_filter_get_worker_index(nullptr))

WEAK_STUB(NetworkFilterSchedulerNew,
          envoy_dynamic_module_callback_network_filter_scheduler_new(nullptr))
WEAK_STUB(NetworkFilterConfigSchedulerNew,
          envoy_dynamic_module_callback_network_filter_config_scheduler_new(nullptr))
WEAK_STUB(ListenerFilterSchedulerNew,
          envoy_dynamic_module_callback_listener_filter_scheduler_new(nullptr))
WEAK_STUB(ListenerFilterConfigSchedulerNew,
          envoy_dynamic_module_callback_listener_filter_config_scheduler_new(nullptr))

WEAK_STUB(NetworkFilterConfigDefineCounter,
          envoy_dynamic_module_callback_network_filter_config_define_counter(nullptr, {nullptr, 0},
                                                                             nullptr))
WEAK_STUB(NetworkFilterIncrementCounter,
          envoy_dynamic_module_callback_network_filter_increment_counter(nullptr, 0, 0))
WEAK_STUB(NetworkFilterConfigDefineGauge,
          envoy_dynamic_module_callback_network_filter_config_define_gauge(nullptr, {nullptr, 0},
                                                                           nullptr))
WEAK_STUB(NetworkFilterSetGauge,
          envoy_dynamic_module_callback_network_filter_set_gauge(nullptr, 0, 0))
WEAK_STUB(NetworkFilterIncrementGauge,
          envoy_dynamic_module_callback_network_filter_increment_gauge(nullptr, 0, 0))
WEAK_STUB(NetworkFilterDecrementGauge,
          envoy_dynamic_module_callback_network_filter_decrement_gauge(nullptr, 0, 0))
WEAK_STUB(NetworkFilterConfigDefineHistogram,
          envoy_dynamic_module_callback_network_filter_config_define_histogram(nullptr,
                                                                               {nullptr, 0},
                                                                               nullptr))
WEAK_STUB(NetworkFilterRecordHistogramValue,
          envoy_dynamic_module_callback_network_filter_record_histogram_value(nullptr, 0, 0))
WEAK_STUB(NetworkFilterConfigIncrementCounter,
          envoy_dynamic_module_callback_network_filter_config_increment_counter(nullptr, 0, 0))
WEAK_STUB(NetworkFilterConfigIncrementGauge,
          envoy_dynamic_module_callback_network_filter_config_increment_gauge(nullptr, 0, 0))
WEAK_STUB(NetworkFilterConfigDecrementGauge,
          envoy_dynamic_module_callback_network_filter_config_decrement_gauge(nullptr, 0, 0))
WEAK_STUB(NetworkFilterConfigSetGauge,
          envoy_dynamic_module_callback_network_filter_config_set_gauge(nullptr, 0, 0))
WEAK_STUB(NetworkFilterConfigRecordHistogramValue,
          envoy_dynamic_module_callback_network_filter_config_record_histogram_value(nullptr, 0, 0))
WEAK_STUB(ListenerFilterConfigDefineCounter,
          envoy_dynamic_module_callback_listener_filter_config_define_counter(nullptr, {nullptr, 0},
                                                                              nullptr))
WEAK_STUB(ListenerFilterConfigDefineGauge,
          envoy_dynamic_module_callback_listener_filter_config_define_gauge(nullptr, {nullptr, 0},
                                                                            nullptr))
WEAK_STUB(ListenerFilterConfigDefineHistogram,
          envoy_dynamic_module_callback_listener_filter_config_define_histogram(nullptr,
                                                                                {nullptr, 0},
                                                                                nullptr))
WEAK_STUB(AccessLoggerConfigDefineCounter,
          envoy_dynamic_module_callback_access_logger_config_define_counter(nullptr, {nullptr, 0},
                                                                            nullptr))
WEAK_STUB(AccessLoggerConfigDefineGauge,
          envoy_dynamic_module_callback_access_logger_config_define_gauge(nullptr, {nullptr, 0},
                                                                          nullptr))
WEAK_STUB(AccessLoggerConfigDefineHistogram,
          envoy_dynamic_module_callback_access_logger_config_define_histogram(nullptr, {nullptr, 0},
                                                                              nullptr))
WEAK_STUB(AccessLoggerDecrementGauge,
          envoy_dynamic_module_callback_access_logger_decrement_gauge(nullptr, 0, 0))
WEAK_STUB(AccessLoggerIncrementCounter,
          envoy_dynamic_module_callback_access_logger_increment_counter(nullptr, 0, 0))
WEAK_STUB(AccessLoggerIncrementGauge,
          envoy_dynamic_module_callback_access_logger_increment_gauge(nullptr, 0, 0))
WEAK_STUB(AccessLoggerRecordHistogramValue,
          envoy_dynamic_module_callback_access_logger_record_histogram_value(nullptr, 0, 0))
WEAK_STUB(AccessLoggerSetGauge,
          envoy_dynamic_module_callback_access_logger_set_gauge(nullptr, 0, 0))
WEAK_STUB(ListenerFilterDecrementGauge,
          envoy_dynamic_module_callback_listener_filter_decrement_gauge(nullptr, 0, 0))
WEAK_STUB(ListenerFilterIncrementCounter,
          envoy_dynamic_module_callback_listener_filter_increment_counter(nullptr, 0, 0))
WEAK_STUB(ListenerFilterIncrementGauge,
          envoy_dynamic_module_callback_listener_filter_increment_gauge(nullptr, 0, 0))
WEAK_STUB(ListenerFilterRecordHistogramValue,
          envoy_dynamic_module_callback_listener_filter_record_histogram_value(nullptr, 0, 0))
WEAK_STUB(ListenerFilterSetGauge,
          envoy_dynamic_module_callback_listener_filter_set_gauge(nullptr, 0, 0))
WEAK_STUB(ListenerFilterConfigIncrementCounter,
          envoy_dynamic_module_callback_listener_filter_config_increment_counter(nullptr, 0, 0))
WEAK_STUB(ListenerFilterConfigIncrementGauge,
          envoy_dynamic_module_callback_listener_filter_config_increment_gauge(nullptr, 0, 0))
WEAK_STUB(ListenerFilterConfigDecrementGauge,
          envoy_dynamic_module_callback_listener_filter_config_decrement_gauge(nullptr, 0, 0))
WEAK_STUB(ListenerFilterConfigSetGauge,
          envoy_dynamic_module_callback_listener_filter_config_set_gauge(nullptr, 0, 0))
WEAK_STUB(ListenerFilterConfigRecordHistogramValue,
          envoy_dynamic_module_callback_listener_filter_config_record_histogram_value(nullptr, 0,
                                                                                      0))
WEAK_STUB(UdpListenerFilterConfigDefineCounter,
          envoy_dynamic_module_callback_udp_listener_filter_config_define_counter(nullptr,
                                                                                  {nullptr, 0},
                                                                                  nullptr))
WEAK_STUB(UdpListenerFilterConfigDefineGauge,
          envoy_dynamic_module_callback_udp_listener_filter_config_define_gauge(nullptr,
                                                                                {nullptr, 0},
                                                                                nullptr))
WEAK_STUB(UdpListenerFilterConfigDefineHistogram,
          envoy_dynamic_module_callback_udp_listener_filter_config_define_histogram(nullptr,
                                                                                    {nullptr, 0},
                                                                                    nullptr))
WEAK_STUB(UdpListenerFilterDecrementGauge,
          envoy_dynamic_module_callback_udp_listener_filter_decrement_gauge(nullptr, 0, 0))
WEAK_STUB(UdpListenerFilterIncrementCounter,
          envoy_dynamic_module_callback_udp_listener_filter_increment_counter(nullptr, 0, 0))
WEAK_STUB(UdpListenerFilterIncrementGauge,
          envoy_dynamic_module_callback_udp_listener_filter_increment_gauge(nullptr, 0, 0))
WEAK_STUB(UdpListenerFilterRecordHistogramValue,
          envoy_dynamic_module_callback_udp_listener_filter_record_histogram_value(nullptr, 0, 0))
WEAK_STUB(UdpListenerFilterSetGauge,
          envoy_dynamic_module_callback_udp_listener_filter_set_gauge(nullptr, 0, 0))
WEAK_STUB(UdpListenerFilterConfigIncrementCounter,
          envoy_dynamic_module_callback_udp_listener_filter_config_increment_counter(nullptr, 0, 0))
WEAK_STUB(UdpListenerFilterConfigIncrementGauge,
          envoy_dynamic_module_callback_udp_listener_filter_config_increment_gauge(nullptr, 0, 0))
WEAK_STUB(UdpListenerFilterConfigDecrementGauge,
          envoy_dynamic_module_callback_udp_listener_filter_config_decrement_gauge(nullptr, 0, 0))
WEAK_STUB(UdpListenerFilterConfigSetGauge,
          envoy_dynamic_module_callback_udp_listener_filter_config_set_gauge(nullptr, 0, 0))
WEAK_STUB(UdpListenerFilterConfigRecordHistogramValue,
          envoy_dynamic_module_callback_udp_listener_filter_config_record_histogram_value(nullptr,
                                                                                          0, 0))
WEAK_STUB(UdpListenerFilterConfigGetLoadShedPoint,
          envoy_dynamic_module_callback_udp_listener_filter_config_get_load_shed_point(nullptr,
                                                                                       {nullptr,
                                                                                        0}))

WEAK_STUB(NetworkFilterHttpCallout,
          envoy_dynamic_module_callback_network_filter_http_callout(nullptr, nullptr, {nullptr, 0},
                                                                    nullptr, 0, {nullptr, 0}, 0))
WEAK_STUB(ListenerFilterHttpCallout,
          envoy_dynamic_module_callback_listener_filter_http_callout(nullptr, nullptr, {nullptr, 0},
                                                                     nullptr, 0, {nullptr, 0}, 0))

WEAK_STUB(NetworkFilterGetConnectionState,
          envoy_dynamic_module_callback_network_filter_get_connection_state(nullptr))
WEAK_STUB(NetworkFilterReadDisable,
          envoy_dynamic_module_callback_network_filter_read_disable(nullptr, true))

WEAK_STUB(UpstreamBridgeGetRequestHeader,
          envoy_dynamic_module_callback_upstream_http_tcp_bridge_get_request_header(
              nullptr, {nullptr, 0}, nullptr, 0, nullptr))
WEAK_STUB(UpstreamBridgeGetRequestHeadersSize,
          envoy_dynamic_module_callback_upstream_http_tcp_bridge_get_request_headers_size(nullptr))
WEAK_STUB(UpstreamBridgeGetRequestHeaders,
          envoy_dynamic_module_callback_upstream_http_tcp_bridge_get_request_headers(nullptr,
                                                                                     nullptr))
WEAK_STUB(UpstreamBridgeGetRequestBuffer,
          envoy_dynamic_module_callback_upstream_http_tcp_bridge_get_request_buffer(nullptr,
                                                                                    nullptr,
                                                                                    nullptr))
WEAK_STUB(
    UpstreamBridgeGetRequestBufferChunksSize,
    envoy_dynamic_module_callback_upstream_http_tcp_bridge_get_request_buffer_chunks_size(nullptr))
WEAK_STUB(UpstreamBridgeGetResponseBuffer,
          envoy_dynamic_module_callback_upstream_http_tcp_bridge_get_response_buffer(nullptr,
                                                                                     nullptr,
                                                                                     nullptr))
WEAK_STUB(
    UpstreamBridgeGetResponseBufferChunksSize,
    envoy_dynamic_module_callback_upstream_http_tcp_bridge_get_response_buffer_chunks_size(nullptr))
WEAK_STUB(UpstreamBridgeSendUpstreamData,
          envoy_dynamic_module_callback_upstream_http_tcp_bridge_send_upstream_data(nullptr,
                                                                                    {nullptr, 0},
                                                                                    false))
WEAK_STUB(UpstreamBridgeSendResponse,
          envoy_dynamic_module_callback_upstream_http_tcp_bridge_send_response(nullptr, 0, nullptr,
                                                                               0, {nullptr, 0}))
WEAK_STUB(UpstreamBridgeSendResponseHeaders,
          envoy_dynamic_module_callback_upstream_http_tcp_bridge_send_response_headers(nullptr, 0,
                                                                                       nullptr, 0,
                                                                                       false))
WEAK_STUB(UpstreamBridgeSendResponseData,
          envoy_dynamic_module_callback_upstream_http_tcp_bridge_send_response_data(nullptr,
                                                                                    {nullptr, 0},
                                                                                    false))
WEAK_STUB(UpstreamBridgeSendResponseTrailers,
          envoy_dynamic_module_callback_upstream_http_tcp_bridge_send_response_trailers(nullptr,
                                                                                        nullptr, 0))
WEAK_STUB(UpstreamBridgeEnableUpstreamConnectionReuse,
          envoy_dynamic_module_callback_upstream_http_tcp_bridge_enable_upstream_connection_reuse(
              nullptr))

WEAK_STUB(NetworkSetDynamicMetadataBool,
          envoy_dynamic_module_callback_network_set_dynamic_metadata_bool(nullptr, {nullptr, 0},
                                                                          {nullptr, 0}, true))
WEAK_STUB(NetworkGetDynamicMetadataBool,
          envoy_dynamic_module_callback_network_get_dynamic_metadata_bool(nullptr, {nullptr, 0},
                                                                          {nullptr, 0}, nullptr))
WEAK_STUB(NetworkSetDynamicMetadataStringBatch,
          envoy_dynamic_module_callback_network_set_dynamic_metadata_string_batch(nullptr,
                                                                                  {nullptr, 0},
                                                                                  nullptr, 0))
WEAK_STUB(NetworkSetDynamicMetadataStruct,
          envoy_dynamic_module_callback_network_set_dynamic_metadata_struct(nullptr, {nullptr, 0},
                                                                            {nullptr, 0}))
WEAK_STUB(NetworkSetDynamicTypedMetadata,
          envoy_dynamic_module_callback_network_set_dynamic_typed_metadata(nullptr, {nullptr, 0},
                                                                           {nullptr, 0}))

WEAK_STUB(ListenerFilterGetAddressType,
          envoy_dynamic_module_callback_listener_filter_get_address_type(nullptr))

WEAK_STUB(ListenerFilterGetDynamicMetadataNumber,
          envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_number(
              nullptr, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(ListenerFilterSetDynamicMetadataNumber,
          envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_number(
              nullptr, {nullptr, 0}, {nullptr, 0}, 0))
WEAK_STUB(ListenerFilterSetDynamicMetadataStringBatch,
          envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_string_batch(
              nullptr, {nullptr, 0}, nullptr, 0))
WEAK_STUB(ListenerFilterSetDynamicMetadataStruct,
          envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_struct(nullptr,
                                                                                    {nullptr, 0},
                                                                                    {nullptr, 0}))
WEAK_STUB(ListenerFilterSetDynamicTypedMetadata,
          envoy_dynamic_module_callback_listener_filter_set_dynamic_typed_metadata(nullptr,
                                                                                   {nullptr, 0},
                                                                                   {nullptr, 0}))

WEAK_STUB(HttpAddDynamicMetadataListNumber,
          envoy_dynamic_module_callback_http_add_dynamic_metadata_list_number(nullptr, {nullptr, 0},
                                                                              {nullptr, 0}, 0))
WEAK_STUB(HttpAddDynamicMetadataListString,
          envoy_dynamic_module_callback_http_add_dynamic_metadata_list_string(nullptr, {nullptr, 0},
                                                                              {nullptr, 0},
                                                                              {nullptr, 0}))
WEAK_STUB(HttpAddDynamicMetadataListBool,
          envoy_dynamic_module_callback_http_add_dynamic_metadata_list_bool(nullptr, {nullptr, 0},
                                                                            {nullptr, 0}, true))
WEAK_STUB(HttpGetMetadataListSize, envoy_dynamic_module_callback_http_get_metadata_list_size(
                                       nullptr, envoy_dynamic_module_type_metadata_source_Dynamic,
                                       {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(HttpGetMetadataListNumber, envoy_dynamic_module_callback_http_get_metadata_list_number(
                                         nullptr, envoy_dynamic_module_type_metadata_source_Dynamic,
                                         {nullptr, 0}, {nullptr, 0}, 0, nullptr))
WEAK_STUB(HttpGetMetadataListString, envoy_dynamic_module_callback_http_get_metadata_list_string(
                                         nullptr, envoy_dynamic_module_type_metadata_source_Dynamic,
                                         {nullptr, 0}, {nullptr, 0}, 0, nullptr))
WEAK_STUB(HttpGetMetadataListBool, envoy_dynamic_module_callback_http_get_metadata_list_bool(
                                       nullptr, envoy_dynamic_module_type_metadata_source_Dynamic,
                                       {nullptr, 0}, {nullptr, 0}, 0, nullptr))

WEAK_STUB(HttpGetMetadataNestedString,
          envoy_dynamic_module_callback_http_get_metadata_nested_string(
              nullptr, envoy_dynamic_module_type_metadata_source_Dynamic, {nullptr, 0}, nullptr, 0,
              nullptr))
WEAK_STUB(HttpGetMetadataNestedNumber,
          envoy_dynamic_module_callback_http_get_metadata_nested_number(
              nullptr, envoy_dynamic_module_type_metadata_source_Dynamic, {nullptr, 0}, nullptr, 0,
              nullptr))
WEAK_STUB(HttpGetMetadataNestedBool, envoy_dynamic_module_callback_http_get_metadata_nested_bool(
                                         nullptr, envoy_dynamic_module_type_metadata_source_Dynamic,
                                         {nullptr, 0}, nullptr, 0, nullptr))
WEAK_STUB(HttpGetMetadataNestedListSize,
          envoy_dynamic_module_callback_http_get_metadata_nested_list_size(
              nullptr, envoy_dynamic_module_type_metadata_source_Dynamic, {nullptr, 0}, nullptr, 0,
              nullptr))

WEAK_STUB(TracerGetTraceContextValue,
          envoy_dynamic_module_callback_tracer_get_trace_context_value(nullptr, {nullptr, 0},
                                                                       nullptr))
WEAK_STUB(TracerSetTraceContextValue,
          envoy_dynamic_module_callback_tracer_set_trace_context_value(nullptr, {nullptr, 0},
                                                                       {nullptr, 0}))
WEAK_STUB(TracerRemoveTraceContextValue,
          envoy_dynamic_module_callback_tracer_remove_trace_context_value(nullptr, {nullptr, 0}))
WEAK_STUB(TracerGetTraceContextProtocol,
          envoy_dynamic_module_callback_tracer_get_trace_context_protocol(nullptr, nullptr))
WEAK_STUB(TracerGetTraceContextHost,
          envoy_dynamic_module_callback_tracer_get_trace_context_host(nullptr, nullptr))
WEAK_STUB(TracerGetTraceContextPath,
          envoy_dynamic_module_callback_tracer_get_trace_context_path(nullptr, nullptr))
WEAK_STUB(TracerGetTraceContextMethod,
          envoy_dynamic_module_callback_tracer_get_trace_context_method(nullptr, nullptr))
WEAK_STUB(TracerDefineCounter,
          envoy_dynamic_module_callback_tracer_define_counter(nullptr, {nullptr, 0}, nullptr, 0,
                                                              nullptr))
WEAK_STUB(TracerDefineGauge,
          envoy_dynamic_module_callback_tracer_define_gauge(nullptr, {nullptr, 0}, nullptr, 0,
                                                            nullptr))
WEAK_STUB(TracerDefineHistogram,
          envoy_dynamic_module_callback_tracer_define_histogram(nullptr, {nullptr, 0}, nullptr, 0,
                                                                nullptr))
WEAK_STUB(TracerIncrementCounter,
          envoy_dynamic_module_callback_tracer_increment_counter(nullptr, 0, nullptr, 0, 0))
WEAK_STUB(TracerRecordHistogramValue,
          envoy_dynamic_module_callback_tracer_record_histogram_value(nullptr, 0, nullptr, 0, 0))
WEAK_STUB(TracerSetGauge, envoy_dynamic_module_callback_tracer_set_gauge(nullptr, 0, nullptr, 0, 0))

WEAK_STUB(DnsResolveComplete,
          envoy_dynamic_module_callback_dns_resolve_complete(
              nullptr, 0, envoy_dynamic_module_type_dns_resolution_status_Completed, {nullptr, 0},
              nullptr, 0))
WEAK_STUB(DnsResolverConfigDefineCounter,
          envoy_dynamic_module_callback_dns_resolver_config_define_counter(nullptr, {nullptr, 0},
                                                                           nullptr, 0, nullptr))
WEAK_STUB(DnsResolverConfigIncrementCounter,
          envoy_dynamic_module_callback_dns_resolver_config_increment_counter(nullptr, 0, nullptr,
                                                                              0, 0))
WEAK_STUB(DnsResolverConfigDefineGauge,
          envoy_dynamic_module_callback_dns_resolver_config_define_gauge(nullptr, {nullptr, 0},
                                                                         nullptr, 0, nullptr))
WEAK_STUB(DnsResolverConfigSetGauge,
          envoy_dynamic_module_callback_dns_resolver_config_set_gauge(nullptr, 0, nullptr, 0, 0))
WEAK_STUB(DnsResolverConfigIncrementGauge,
          envoy_dynamic_module_callback_dns_resolver_config_increment_gauge(nullptr, 0, nullptr, 0,
                                                                            0))
WEAK_STUB(DnsResolverConfigDecrementGauge,
          envoy_dynamic_module_callback_dns_resolver_config_decrement_gauge(nullptr, 0, nullptr, 0,
                                                                            0))
WEAK_STUB(DnsResolverConfigDefineHistogram,
          envoy_dynamic_module_callback_dns_resolver_config_define_histogram(nullptr, {nullptr, 0},
                                                                             nullptr, 0, nullptr))
WEAK_STUB(DnsResolverConfigRecordHistogramValue,
          envoy_dynamic_module_callback_dns_resolver_config_record_histogram_value(nullptr, 0,
                                                                                   nullptr, 0, 0))

WEAK_STUB(TransportSocketIoRead,
          envoy_dynamic_module_callback_transport_socket_io_read(nullptr, nullptr, 0, nullptr))
WEAK_STUB(TransportSocketIoWrite,
          envoy_dynamic_module_callback_transport_socket_io_write(nullptr, nullptr, 0, nullptr))
WEAK_STUB(TransportSocketIoReadToReadBuffer,
          envoy_dynamic_module_callback_transport_socket_io_read_to_read_buffer(nullptr, 0,
                                                                                nullptr))
WEAK_STUB(TransportSocketIoWriteFromWriteBuffer,
          envoy_dynamic_module_callback_transport_socket_io_write_from_write_buffer(nullptr,
                                                                                    nullptr))
WEAK_STUB(TransportSocketIoShutdownWrite,
          envoy_dynamic_module_callback_transport_socket_io_shutdown_write(nullptr))
WEAK_STUB(TransportSocketGetFd, envoy_dynamic_module_callback_transport_socket_get_fd(nullptr))
WEAK_STUB(TransportSocketReadBufferAdd,
          envoy_dynamic_module_callback_transport_socket_read_buffer_add(nullptr, nullptr, 0))
WEAK_STUB(TransportSocketWriteBufferDrain,
          envoy_dynamic_module_callback_transport_socket_write_buffer_drain(nullptr, 0))
WEAK_STUB(TransportSocketWriteBufferGetSlices,
          envoy_dynamic_module_callback_transport_socket_write_buffer_get_slices(nullptr, nullptr,
                                                                                 nullptr))
WEAK_STUB(TransportSocketWriteBufferLength,
          envoy_dynamic_module_callback_transport_socket_write_buffer_length(nullptr))
WEAK_STUB(TransportSocketRaiseEvent,
          envoy_dynamic_module_callback_transport_socket_raise_event(
              nullptr, envoy_dynamic_module_type_network_connection_event_Connected))
WEAK_STUB(TransportSocketShouldDrainReadBuffer,
          envoy_dynamic_module_callback_transport_socket_should_drain_read_buffer(nullptr))
WEAK_STUB(TransportSocketSetIsReadable,
          envoy_dynamic_module_callback_transport_socket_set_is_readable(nullptr))
WEAK_STUB(TransportSocketSetIsWritable,
          envoy_dynamic_module_callback_transport_socket_set_is_writable(nullptr))
WEAK_STUB(TransportSocketStartSplice,
          envoy_dynamic_module_callback_transport_socket_start_splice(nullptr, nullptr))
WEAK_STUB(TransportSocketFlushWriteBuffer,
          envoy_dynamic_module_callback_transport_socket_flush_write_buffer(nullptr))
WEAK_STUB(TransportSocketGetRemoteAddress,
          envoy_dynamic_module_callback_transport_socket_get_remote_address(nullptr, nullptr,
                                                                            nullptr))
WEAK_STUB(TransportSocketGetLocalAddress,
          envoy_dynamic_module_callback_transport_socket_get_local_address(nullptr, nullptr,
                                                                           nullptr))
WEAK_STUB(TransportSocketGetConnectionId,
          envoy_dynamic_module_callback_transport_socket_get_connection_id(nullptr, nullptr))
WEAK_STUB(TransportSocketGetUpstreamConnectionId,
          envoy_dynamic_module_callback_transport_socket_get_upstream_connection_id(nullptr,
                                                                                    nullptr))
WEAK_STUB(TransportSocketAddWireBytes,
          envoy_dynamic_module_callback_transport_socket_add_wire_bytes(nullptr, 0, 0))

WEAK_STUB(StatSinkSnapshotGetCounterCount,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_count(nullptr))
WEAK_STUB(StatSinkSnapshotGetCounter,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_counter(nullptr, 0, nullptr, 0,
                                                                       nullptr, nullptr, nullptr))
WEAK_STUB(StatSinkSnapshotGetGaugeCount,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_count(nullptr))
WEAK_STUB(StatSinkSnapshotGetGauge,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge(nullptr, 0, nullptr, 0,
                                                                     nullptr, nullptr))
WEAK_STUB(StatSinkSnapshotGetHistogramCount,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_count(nullptr))
WEAK_STUB(StatSinkSnapshotGetHistogram,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram(nullptr, 0, nullptr, 0,
                                                                         nullptr, nullptr, nullptr))
WEAK_STUB(StatSinkSnapshotGetHistogramBucketCount,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket_count(nullptr, 0))
WEAK_STUB(StatSinkSnapshotGetHistogramBucket,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket(nullptr, 0, 0,
                                                                                nullptr, nullptr))
WEAK_STUB(StatSinkSnapshotGetTextReadoutCount,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_count(nullptr))
WEAK_STUB(StatSinkSnapshotGetTextReadout,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout(nullptr, 0, nullptr, 0,
                                                                            nullptr, nullptr, 0,
                                                                            nullptr))
WEAK_STUB(StatSinkSnapshotGetCounterTagExtractedName,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_extracted_name(
              nullptr, 0, nullptr, 0, nullptr))
WEAK_STUB(StatSinkSnapshotGetHistogramTagExtractedName,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_extracted_name(
              nullptr, 0, nullptr, 0, nullptr))
WEAK_STUB(StatSinkSnapshotGetHistogramTagCount,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_count(nullptr, 0,
                                                                                   nullptr))
WEAK_STUB(StatSinkSnapshotGetHistogramTag,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag(nullptr, 0, 0, nullptr,
                                                                             0, nullptr, nullptr, 0,
                                                                             nullptr))
WEAK_STUB(StatSinkSnapshotGetCounterTagCount,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(nullptr, 0,
                                                                                 nullptr))
WEAK_STUB(StatSinkSnapshotGetCounterTag,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag(nullptr, 0, 0, nullptr,
                                                                           0, nullptr, nullptr, 0,
                                                                           nullptr))
WEAK_STUB(StatSinkSnapshotGetGaugeTagExtractedName,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_tag_extracted_name(nullptr, 0,
                                                                                        nullptr, 0,
                                                                                        nullptr))
WEAK_STUB(StatSinkSnapshotGetGaugeTagCount,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_tag_count(nullptr, 0, nullptr))
WEAK_STUB(StatSinkSnapshotGetGaugeTag,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_tag(nullptr, 0, 0, nullptr, 0,
                                                                         nullptr, nullptr, 0,
                                                                         nullptr))
WEAK_STUB(StatSinkSnapshotGetTextReadoutTagExtractedName,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_tag_extracted_name(
              nullptr, 0, nullptr, 0, nullptr))
WEAK_STUB(StatSinkSnapshotGetTextReadoutTagCount,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_tag_count(nullptr, 0,
                                                                                      nullptr))
WEAK_STUB(StatSinkSnapshotGetTextReadoutTag,
          envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_tag(
              nullptr, 0, 0, nullptr, 0, nullptr, nullptr, 0, nullptr))
WEAK_STUB(StatSinkConfigDefineGauge,
          envoy_dynamic_module_callback_stat_sink_config_define_gauge(nullptr, {nullptr, 0},
                                                                      nullptr))
WEAK_STUB(StatSinkConfigSetGauge,
          envoy_dynamic_module_callback_stat_sink_config_set_gauge(nullptr, 0, 0))
WEAK_STUB(StatSinkConfigSchedulerNew,
          envoy_dynamic_module_callback_stat_sink_config_scheduler_new(nullptr))
WEAK_STUB(StatSinkConfigSchedulerCommit,
          envoy_dynamic_module_callback_stat_sink_config_scheduler_commit(nullptr, 0))
WEAK_STUB(StatSinkConfigSchedulerDelete,
          envoy_dynamic_module_callback_stat_sink_config_scheduler_delete(nullptr))

// Tests for the additional weak stubs added for ABI declarations missing from abi_impl.cc.
WEAK_STUB(HttpFilterConfigDefineCounter,
          envoy_dynamic_module_callback_http_filter_config_define_counter(nullptr, {nullptr, 0},
                                                                          nullptr, 0, nullptr))
WEAK_STUB(HttpFilterIncrementCounter,
          envoy_dynamic_module_callback_http_filter_increment_counter(nullptr, 0, nullptr, 0, 0))
WEAK_STUB(HttpFilterConfigDefineGauge,
          envoy_dynamic_module_callback_http_filter_config_define_gauge(nullptr, {nullptr, 0},
                                                                        nullptr, 0, nullptr))
WEAK_STUB(HttpFilterIncrementGauge,
          envoy_dynamic_module_callback_http_filter_increment_gauge(nullptr, 0, nullptr, 0, 0))
WEAK_STUB(HttpFilterDecrementGauge,
          envoy_dynamic_module_callback_http_filter_decrement_gauge(nullptr, 0, nullptr, 0, 0))
WEAK_STUB(HttpFilterSetGauge,
          envoy_dynamic_module_callback_http_filter_set_gauge(nullptr, 0, nullptr, 0, 0))
WEAK_STUB(HttpFilterConfigDefineHistogram,
          envoy_dynamic_module_callback_http_filter_config_define_histogram(nullptr, {nullptr, 0},
                                                                            nullptr, 0, nullptr))
WEAK_STUB(HttpFilterRecordHistogramValue,
          envoy_dynamic_module_callback_http_filter_record_histogram_value(nullptr, 0, nullptr, 0,
                                                                           0))
WEAK_STUB(HttpFilterConfigIncrementCounter,
          envoy_dynamic_module_callback_http_filter_config_increment_counter(nullptr, 0, nullptr, 0,
                                                                             0))
WEAK_STUB(HttpFilterConfigIncrementGauge,
          envoy_dynamic_module_callback_http_filter_config_increment_gauge(nullptr, 0, nullptr, 0,
                                                                           0))
WEAK_STUB(HttpFilterConfigDecrementGauge,
          envoy_dynamic_module_callback_http_filter_config_decrement_gauge(nullptr, 0, nullptr, 0,
                                                                           0))
WEAK_STUB(HttpFilterConfigSetGauge,
          envoy_dynamic_module_callback_http_filter_config_set_gauge(nullptr, 0, nullptr, 0, 0))
WEAK_STUB(HttpFilterConfigRecordHistogramValue,
          envoy_dynamic_module_callback_http_filter_config_record_histogram_value(nullptr, 0,
                                                                                  nullptr, 0, 0))
WEAK_STUB(HttpFilterConfigGetLoadShedPoint,
          envoy_dynamic_module_callback_http_filter_config_get_load_shed_point(nullptr,
                                                                               {nullptr, 0}))
WEAK_STUB(HttpFilterConfigDisableHooks,
          envoy_dynamic_module_callback_http_filter_config_disable_hooks(nullptr, 0))
WEAK_STUB(HttpFilterConfigSetRejectionMessage,
          envoy_dynamic_module_callback_http_filter_config_set_rejection_message(nullptr,
                                                                                 {nullptr, 0}))
WEAK_STUB(HttpGetHeader, envoy_dynamic_module_callback_http_get_header(
                             nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader,
                             {nullptr, 0}, nullptr, 0, nullptr))
WEAK_STUB(HttpGetHeaderValues,
          envoy_dynamic_module_callback_http_get_header_values(
              nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader, {nullptr, 0},
              nullptr))
WEAK_STUB(HttpGetHeadersSize,
          envoy_dynamic_module_callback_http_get_headers_size(
              nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader))
WEAK_STUB(HttpGetHeaders,
          envoy_dynamic_module_callback_http_get_headers(
              nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader, nullptr))
WEAK_STUB(HttpAddHeader, envoy_dynamic_module_callback_http_add_header(
                             nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader,
                             {nullptr, 0}, {nullptr, 0}))
WEAK_STUB(HttpSetHeader, envoy_dynamic_module_callback_http_set_header(
                             nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader,
                             {nullptr, 0}, {nullptr, 0}))
WEAK_STUB(HttpSendResponse,
          envoy_dynamic_module_callback_http_send_response(nullptr, 0, nullptr, 0, {nullptr, 0},
                                                           {nullptr, 0}))
WEAK_STUB(HttpSendResponseHeaders,
          envoy_dynamic_module_callback_http_send_response_headers(nullptr, nullptr, 0, false))
WEAK_STUB(HttpSendResponseData,
          envoy_dynamic_module_callback_http_send_response_data(nullptr, {nullptr, 0}, false))
WEAK_STUB(HttpSendResponseTrailers,
          envoy_dynamic_module_callback_http_send_response_trailers(nullptr, nullptr, 0))
WEAK_STUB(HttpGetBodySize,
          envoy_dynamic_module_callback_http_get_body_size(
              nullptr, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody))
WEAK_STUB(HttpGetBodyChunks,
          envoy_dynamic_module_callback_http_get_body_chunks(
              nullptr, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody, nullptr))
WEAK_STUB(HttpGetBodyChunksSize,
          envoy_dynamic_module_callback_http_get_body_chunks_size(
              nullptr, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody))
WEAK_STUB(HttpAppendBody,
          envoy_dynamic_module_callback_http_append_body(
              nullptr, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody, {nullptr, 0}))
WEAK_STUB(HttpDrainBody,
          envoy_dynamic_module_callback_http_drain_body(
              nullptr, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody, 0))
WEAK_STUB(HttpReceivedBufferedRequestBody,
          envoy_dynamic_module_callback_http_received_buffered_request_body(nullptr))
WEAK_STUB(HttpReceivedBufferedResponseBody,
          envoy_dynamic_module_callback_http_received_buffered_response_body(nullptr))
WEAK_STUB(HttpSetDynamicMetadataNumber,
          envoy_dynamic_module_callback_http_set_dynamic_metadata_number(nullptr, {nullptr, 0},
                                                                         {nullptr, 0}, 0))
WEAK_STUB(HttpGetMetadataNumber, envoy_dynamic_module_callback_http_get_metadata_number(
                                     nullptr, envoy_dynamic_module_type_metadata_source_Dynamic,
                                     {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(HttpSetDynamicMetadataString,
          envoy_dynamic_module_callback_http_set_dynamic_metadata_string(nullptr, {nullptr, 0},
                                                                         {nullptr, 0},
                                                                         {nullptr, 0}))
WEAK_STUB(HttpSetDynamicMetadataStringBatch,
          envoy_dynamic_module_callback_http_set_dynamic_metadata_string_batch(nullptr,
                                                                               {nullptr, 0},
                                                                               nullptr, 0))
WEAK_STUB(HttpSetDynamicMetadataStruct,
          envoy_dynamic_module_callback_http_set_dynamic_metadata_struct(nullptr, {nullptr, 0},
                                                                         {nullptr, 0}))
WEAK_STUB(HttpSetDynamicTypedMetadata,
          envoy_dynamic_module_callback_http_set_dynamic_typed_metadata(nullptr, {nullptr, 0},
                                                                        {nullptr, 0}))
WEAK_STUB(HttpGetTypedMetadata, envoy_dynamic_module_callback_http_get_typed_metadata(
                                    nullptr, envoy_dynamic_module_type_metadata_source_Dynamic,
                                    {nullptr, 0}, nullptr, nullptr))
WEAK_STUB(HttpGetMetadataString, envoy_dynamic_module_callback_http_get_metadata_string(
                                     nullptr, envoy_dynamic_module_type_metadata_source_Dynamic,
                                     {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(HttpSetDynamicMetadataBool,
          envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(nullptr, {nullptr, 0},
                                                                       {nullptr, 0}, false))
WEAK_STUB(HttpGetMetadataBool, envoy_dynamic_module_callback_http_get_metadata_bool(
                                   nullptr, envoy_dynamic_module_type_metadata_source_Dynamic,
                                   {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(HttpGetMetadataKeysCount,
          envoy_dynamic_module_callback_http_get_metadata_keys_count(
              nullptr, envoy_dynamic_module_type_metadata_source_Dynamic, {nullptr, 0}))
WEAK_STUB(HttpGetMetadataKeys,
          envoy_dynamic_module_callback_http_get_metadata_keys(
              nullptr, envoy_dynamic_module_type_metadata_source_Dynamic, {nullptr, 0}, nullptr))
WEAK_STUB(HttpGetMetadataNamespacesCount,
          envoy_dynamic_module_callback_http_get_metadata_namespaces_count(
              nullptr, envoy_dynamic_module_type_metadata_source_Dynamic))
WEAK_STUB(HttpGetMetadataNamespaces,
          envoy_dynamic_module_callback_http_get_metadata_namespaces(
              nullptr, envoy_dynamic_module_type_metadata_source_Dynamic, nullptr))
WEAK_STUB(HttpSetFilterStateBytes,
          envoy_dynamic_module_callback_http_set_filter_state_bytes(nullptr, {nullptr, 0},
                                                                    {nullptr, 0}))
WEAK_STUB(HttpSetFilterStateValue, envoy_dynamic_module_callback_http_set_filter_state_value(
                                       nullptr, {nullptr, 0}, {nullptr, 0},
                                       envoy_dynamic_module_type_filter_state_life_span_FilterChain,
                                       envoy_dynamic_module_type_filter_state_stream_sharing_None))
WEAK_STUB(HttpGetFilterStateBytes,
          envoy_dynamic_module_callback_http_get_filter_state_bytes(nullptr, {nullptr, 0}, nullptr))
WEAK_STUB(HttpSetFilterStateTyped,
          envoy_dynamic_module_callback_http_set_filter_state_typed(nullptr, {nullptr, 0},
                                                                    {nullptr, 0}))
WEAK_STUB(HttpGetFilterStateTyped,
          envoy_dynamic_module_callback_http_get_filter_state_typed(nullptr, {nullptr, 0}, nullptr))
WEAK_STUB(HttpGetFilterStateFieldString,
          envoy_dynamic_module_callback_http_get_filter_state_field_string(nullptr, {nullptr, 0},
                                                                           {nullptr, 0}, nullptr))
WEAK_STUB(HttpGetFilterStateFieldInt,
          envoy_dynamic_module_callback_http_get_filter_state_field_int(nullptr, {nullptr, 0},
                                                                        {nullptr, 0}, nullptr))
WEAK_STUB(HttpSetFilterStateObject,
          envoy_dynamic_module_callback_http_set_filter_state_object(
              nullptr, {nullptr, 0}, nullptr, nullptr,
              envoy_dynamic_module_type_filter_state_life_span_FilterChain))
WEAK_STUB(HttpGetFilterStateObject,
          envoy_dynamic_module_callback_http_get_filter_state_object(nullptr, {nullptr, 0}))
WEAK_STUB(HttpAddCustomFlag,
          envoy_dynamic_module_callback_http_add_custom_flag(nullptr, {nullptr, 0}))
WEAK_STUB(HttpFilterSchedulerNew, envoy_dynamic_module_callback_http_filter_scheduler_new(nullptr))
WEAK_STUB(HttpFilterSchedulerCommit,
          envoy_dynamic_module_callback_http_filter_scheduler_commit(nullptr, 0))
WEAK_STUB(HttpFilterSchedulerDelete,
          envoy_dynamic_module_callback_http_filter_scheduler_delete(nullptr))
WEAK_STUB(HttpFilterConfigSchedulerNew,
          envoy_dynamic_module_callback_http_filter_config_scheduler_new(nullptr))
WEAK_STUB(HttpFilterConfigSchedulerDelete,
          envoy_dynamic_module_callback_http_filter_config_scheduler_delete(nullptr))
WEAK_STUB(HttpFilterConfigSchedulerCommit,
          envoy_dynamic_module_callback_http_filter_config_scheduler_commit(nullptr, 0))
WEAK_STUB(HttpClearRouteCache, envoy_dynamic_module_callback_http_clear_route_cache(nullptr))
WEAK_STUB(HttpFilterGetAttributeString,
          envoy_dynamic_module_callback_http_filter_get_attribute_string(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestPath, nullptr))
WEAK_STUB(HttpFilterGetAttributeInt,
          envoy_dynamic_module_callback_http_filter_get_attribute_int(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestPath, nullptr))
WEAK_STUB(HttpFilterGetAttributeBool,
          envoy_dynamic_module_callback_http_filter_get_attribute_bool(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestPath, nullptr))
WEAK_STUB(HttpGetTimingInfo, envoy_dynamic_module_callback_http_get_timing_info(nullptr, nullptr))
WEAK_STUB(NetworkFilterGetAttributeString,
          envoy_dynamic_module_callback_network_filter_get_attribute_string(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestPath, nullptr))
WEAK_STUB(NetworkFilterGetAttributeInt,
          envoy_dynamic_module_callback_network_filter_get_attribute_int(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestPath, nullptr))
WEAK_STUB(NetworkFilterGetAttributeBool,
          envoy_dynamic_module_callback_network_filter_get_attribute_bool(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestPath, nullptr))
WEAK_STUB(ListenerFilterGetAttributeString,
          envoy_dynamic_module_callback_listener_filter_get_attribute_string(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestPath, nullptr))
WEAK_STUB(ListenerFilterGetAttributeInt,
          envoy_dynamic_module_callback_listener_filter_get_attribute_int(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestPath, nullptr))
WEAK_STUB(ListenerFilterGetAttributeBool,
          envoy_dynamic_module_callback_listener_filter_get_attribute_bool(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestPath, nullptr))
WEAK_STUB(HttpFilterHttpCallout,
          envoy_dynamic_module_callback_http_filter_http_callout(nullptr, nullptr, {nullptr, 0},
                                                                 nullptr, 0, {nullptr, 0}, 0))
WEAK_STUB(HttpFilterStartHttpStream,
          envoy_dynamic_module_callback_http_filter_start_http_stream(nullptr, nullptr,
                                                                      {nullptr, 0}, nullptr, 0,
                                                                      {nullptr, 0}, false, 0))
WEAK_STUB(HttpFilterResetHttpStream,
          envoy_dynamic_module_callback_http_filter_reset_http_stream(nullptr, 0))
WEAK_STUB(HttpStreamSendData,
          envoy_dynamic_module_callback_http_stream_send_data(nullptr, 0, {nullptr, 0}, false))
WEAK_STUB(HttpStreamSendTrailers,
          envoy_dynamic_module_callback_http_stream_send_trailers(nullptr, 0, nullptr, 0))
WEAK_STUB(HttpFilterConfigHttpCallout,
          envoy_dynamic_module_callback_http_filter_config_http_callout(nullptr, nullptr,
                                                                        {nullptr, 0}, nullptr, 0,
                                                                        {nullptr, 0}, 0))
WEAK_STUB(HttpFilterConfigStartHttpStream,
          envoy_dynamic_module_callback_http_filter_config_start_http_stream(
              nullptr, nullptr, {nullptr, 0}, nullptr, 0, {nullptr, 0}, false, 0))
WEAK_STUB(HttpFilterConfigResetHttpStream,
          envoy_dynamic_module_callback_http_filter_config_reset_http_stream(nullptr, 0))
WEAK_STUB(HttpFilterConfigStreamSendData,
          envoy_dynamic_module_callback_http_filter_config_stream_send_data(nullptr, 0,
                                                                            {nullptr, 0}, false))
WEAK_STUB(HttpFilterConfigStreamSendTrailers,
          envoy_dynamic_module_callback_http_filter_config_stream_send_trailers(nullptr, 0, nullptr,
                                                                                0))
WEAK_STUB(HttpFilterContinueDecoding,
          envoy_dynamic_module_callback_http_filter_continue_decoding(nullptr))
WEAK_STUB(HttpFilterContinueEncoding,
          envoy_dynamic_module_callback_http_filter_continue_encoding(nullptr))
WEAK_STUB(GetMostSpecificRouteConfig,
          envoy_dynamic_module_callback_get_most_specific_route_config(nullptr))
WEAK_STUB(HttpFilterGetWorkerIndex,
          envoy_dynamic_module_callback_http_filter_get_worker_index(nullptr))
WEAK_STUB(HttpSetSocketOptionInt,
          envoy_dynamic_module_callback_http_set_socket_option_int(
              nullptr, 0, 0, envoy_dynamic_module_type_socket_option_state_Prebind,
              envoy_dynamic_module_type_socket_direction_Downstream, 0))
WEAK_STUB(HttpSetSocketOptionBytes,
          envoy_dynamic_module_callback_http_set_socket_option_bytes(
              nullptr, 0, 0, envoy_dynamic_module_type_socket_option_state_Prebind,
              envoy_dynamic_module_type_socket_direction_Downstream, {nullptr, 0}))
WEAK_STUB(HttpGetSocketOptionInt,
          envoy_dynamic_module_callback_http_get_socket_option_int(
              nullptr, 0, 0, envoy_dynamic_module_type_socket_option_state_Prebind,
              envoy_dynamic_module_type_socket_direction_Downstream, nullptr))
WEAK_STUB(HttpGetSocketOptionBytes,
          envoy_dynamic_module_callback_http_get_socket_option_bytes(
              nullptr, 0, 0, envoy_dynamic_module_type_socket_option_state_Prebind,
              envoy_dynamic_module_type_socket_direction_Downstream, nullptr))
WEAK_STUB(HttpGetBufferLimit, envoy_dynamic_module_callback_http_get_buffer_limit(nullptr))
WEAK_STUB(HttpSetBufferLimit, envoy_dynamic_module_callback_http_set_buffer_limit(nullptr, 0))
WEAK_STUB(HttpGetActiveSpan, envoy_dynamic_module_callback_http_get_active_span(nullptr))
WEAK_STUB(HttpSpanSetTag,
          envoy_dynamic_module_callback_http_span_set_tag(nullptr, {nullptr, 0}, {nullptr, 0}))
WEAK_STUB(HttpSpanSetTagBatch,
          envoy_dynamic_module_callback_http_span_set_tag_batch(nullptr, nullptr, 0))
WEAK_STUB(HttpSpanSetOperation,
          envoy_dynamic_module_callback_http_span_set_operation(nullptr, {nullptr, 0}))
WEAK_STUB(HttpSpanLog, envoy_dynamic_module_callback_http_span_log(nullptr, nullptr, {nullptr, 0}))
WEAK_STUB(HttpSpanSetSampled, envoy_dynamic_module_callback_http_span_set_sampled(nullptr, false))
WEAK_STUB(HttpSpanDisableLocalDecision,
          envoy_dynamic_module_callback_http_span_disable_local_decision(nullptr))
WEAK_STUB(HttpSpanGetBaggage,
          envoy_dynamic_module_callback_http_span_get_baggage(nullptr, {nullptr, 0}, nullptr))
WEAK_STUB(HttpSpanSetBaggage,
          envoy_dynamic_module_callback_http_span_set_baggage(nullptr, {nullptr, 0}, {nullptr, 0}))
WEAK_STUB(HttpSpanGetTraceId,
          envoy_dynamic_module_callback_http_span_get_trace_id(nullptr, nullptr))
WEAK_STUB(HttpSpanGetSpanId, envoy_dynamic_module_callback_http_span_get_span_id(nullptr, nullptr))
WEAK_STUB(HttpSpanIsSampled, envoy_dynamic_module_callback_http_span_is_sampled(nullptr))
WEAK_STUB(HttpSpanSpawnChild,
          envoy_dynamic_module_callback_http_span_spawn_child(nullptr, nullptr, {nullptr, 0}))
WEAK_STUB(HttpChildSpanFinish, envoy_dynamic_module_callback_http_child_span_finish(nullptr))
WEAK_STUB(HttpGetClusterName, envoy_dynamic_module_callback_http_get_cluster_name(nullptr, nullptr))
WEAK_STUB(HttpGetClusterHostCount,
          envoy_dynamic_module_callback_http_get_cluster_host_count(nullptr, 0, nullptr, nullptr,
                                                                    nullptr))
WEAK_STUB(HttpSetUpstreamOverrideHost,
          envoy_dynamic_module_callback_http_set_upstream_override_host(nullptr, {nullptr, 0},
                                                                        false))
WEAK_STUB(HttpGetUpstreamConnectionId,
          envoy_dynamic_module_callback_http_get_upstream_connection_id(nullptr))
WEAK_STUB(HttpGetUpstreamRemoteAddress,
          envoy_dynamic_module_callback_http_get_upstream_remote_address(nullptr, nullptr))
WEAK_STUB(HttpGetDownstreamDirectRemoteAddress,
          envoy_dynamic_module_callback_http_get_downstream_direct_remote_address(nullptr, nullptr))
WEAK_STUB(HttpGetUpstreamHostsAttemptedSize,
          envoy_dynamic_module_callback_http_get_upstream_hosts_attempted_size(nullptr))
WEAK_STUB(HttpGetUpstreamHostsAttempted,
          envoy_dynamic_module_callback_http_get_upstream_hosts_attempted(nullptr, nullptr))
WEAK_STUB(HttpGetUpstreamConnectionIdsAttemptedSize,
          envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted_size(nullptr))
WEAK_STUB(HttpGetUpstreamConnectionIdsAttempted,
          envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted(nullptr,
                                                                                   nullptr))
WEAK_STUB(HttpFilterResetStream,
          envoy_dynamic_module_callback_http_filter_reset_stream(
              nullptr, envoy_dynamic_module_type_http_filter_stream_reset_reason_LocalReset,
              {nullptr, 0}))
WEAK_STUB(HttpFilterSendGoAwayAndClose,
          envoy_dynamic_module_callback_http_filter_send_go_away_and_close(nullptr, false))
WEAK_STUB(HttpFilterRecreateStream,
          envoy_dynamic_module_callback_http_filter_recreate_stream(nullptr, nullptr, 0))
WEAK_STUB(HttpClearRouteClusterCache,
          envoy_dynamic_module_callback_http_clear_route_cluster_cache(nullptr))
WEAK_STUB(HttpDrainConnectionUponCompletion,
          envoy_dynamic_module_callback_http_drain_connection_upon_completion(nullptr))
WEAK_STUB(ListenerFilterSetDetectedTransportProtocol,
          envoy_dynamic_module_callback_listener_filter_set_detected_transport_protocol(nullptr,
                                                                                        {nullptr,
                                                                                         0}))
WEAK_STUB(ListenerFilterSetRequestedServerName,
          envoy_dynamic_module_callback_listener_filter_set_requested_server_name(nullptr,
                                                                                  {nullptr, 0}))
WEAK_STUB(ListenerFilterSetRequestedApplicationProtocols,
          envoy_dynamic_module_callback_listener_filter_set_requested_application_protocols(nullptr,
                                                                                            nullptr,
                                                                                            0))
WEAK_STUB(ListenerFilterSetJa3Hash,
          envoy_dynamic_module_callback_listener_filter_set_ja3_hash(nullptr, {nullptr, 0}))
WEAK_STUB(ListenerFilterSetJa4Hash,
          envoy_dynamic_module_callback_listener_filter_set_ja4_hash(nullptr, {nullptr, 0}))
WEAK_STUB(ListenerFilterSetRemoteAddress,
          envoy_dynamic_module_callback_listener_filter_set_remote_address(nullptr, {nullptr, 0}, 0,
                                                                           false))
WEAK_STUB(ListenerFilterRestoreLocalAddress,
          envoy_dynamic_module_callback_listener_filter_restore_local_address(nullptr, {nullptr, 0},
                                                                              0, false))
WEAK_STUB(ListenerFilterContinueFilterChain,
          envoy_dynamic_module_callback_listener_filter_continue_filter_chain(nullptr, false))
WEAK_STUB(ListenerFilterSetFilterState,
          envoy_dynamic_module_callback_listener_filter_set_filter_state(nullptr, {nullptr, 0},
                                                                         {nullptr, 0}))
WEAK_STUB(ListenerFilterGetFilterState,
          envoy_dynamic_module_callback_listener_filter_get_filter_state(nullptr, {nullptr, 0},
                                                                         nullptr))
WEAK_STUB(ListenerFilterSetFilterStateTyped,
          envoy_dynamic_module_callback_listener_filter_set_filter_state_typed(nullptr,
                                                                               {nullptr, 0},
                                                                               {nullptr, 0}))
WEAK_STUB(ListenerFilterGetFilterStateTyped,
          envoy_dynamic_module_callback_listener_filter_get_filter_state_typed(nullptr,
                                                                               {nullptr, 0},
                                                                               nullptr))

WEAK_STUB(ClusterSpecifierGetAttributeBool,
          envoy_dynamic_module_callback_cluster_specifier_get_attribute_bool(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestProtocol, nullptr))
WEAK_STUB(ClusterSpecifierGetAttributeInt,
          envoy_dynamic_module_callback_cluster_specifier_get_attribute_int(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestProtocol, nullptr))
WEAK_STUB(ClusterSpecifierGetAttributeString,
          envoy_dynamic_module_callback_cluster_specifier_get_attribute_string(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestProtocol, nullptr))
WEAK_STUB(ClusterSpecifierGetDynamicMetadata,
          envoy_dynamic_module_callback_cluster_specifier_get_dynamic_metadata(
              nullptr, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(ClusterSpecifierGetDynamicMetadataBool,
          envoy_dynamic_module_callback_cluster_specifier_get_dynamic_metadata_bool(
              nullptr, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(ClusterSpecifierGetDynamicMetadataNumber,
          envoy_dynamic_module_callback_cluster_specifier_get_dynamic_metadata_number(
              nullptr, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(ClusterSpecifierGetRandomValue,
          envoy_dynamic_module_callback_cluster_specifier_get_random_value(nullptr))
WEAK_STUB(ClusterSpecifierGetClusterHostCount,
          envoy_dynamic_module_callback_cluster_specifier_get_cluster_host_count(
              nullptr, {nullptr, 0}, 0, nullptr, nullptr, nullptr))
WEAK_STUB(ClusterSpecifierGetRequestHeaderValue,
          envoy_dynamic_module_callback_cluster_specifier_get_request_header_value(
              nullptr, {nullptr, 0}, nullptr, 0, nullptr))
WEAK_STUB(ClusterSpecifierGetRequestHeaders,
          envoy_dynamic_module_callback_cluster_specifier_get_request_headers(nullptr, nullptr))
WEAK_STUB(ClusterSpecifierGetRequestHeadersSize,
          envoy_dynamic_module_callback_cluster_specifier_get_request_headers_size(nullptr))
WEAK_STUB(ClusterSpecifierGetRouteName,
          envoy_dynamic_module_callback_cluster_specifier_get_route_name(nullptr, nullptr))
WEAK_STUB(ClusterSpecifierSetClusterName,
          envoy_dynamic_module_callback_cluster_specifier_set_cluster_name(nullptr, {nullptr, 0}))
WEAK_STUB(ClusterSpecifierSetClusterNotFoundResponseCode,
          envoy_dynamic_module_callback_cluster_specifier_set_cluster_not_found_response_code(
              nullptr, 503))
WEAK_STUB(ClusterSpecifierSetIdleTimeout,
          envoy_dynamic_module_callback_cluster_specifier_set_idle_timeout(nullptr, 0))
WEAK_STUB(ClusterSpecifierSetPriority,
          envoy_dynamic_module_callback_cluster_specifier_set_priority(
              nullptr, envoy_dynamic_module_type_resource_priority_Default))
WEAK_STUB(ClusterSpecifierSetRequestBodyBufferLimit,
          envoy_dynamic_module_callback_cluster_specifier_set_request_body_buffer_limit(nullptr, 0))
WEAK_STUB(ClusterSpecifierSetRouteActionOverride,
          envoy_dynamic_module_callback_cluster_specifier_set_route_action_override(nullptr,
                                                                                    {nullptr, 0}))
WEAK_STUB(ClusterSpecifierSetRouteMetadataBool,
          envoy_dynamic_module_callback_cluster_specifier_set_route_metadata_bool(
              nullptr, {nullptr, 0}, {nullptr, 0}, false))
WEAK_STUB(ClusterSpecifierSetRouteMetadataNumber,
          envoy_dynamic_module_callback_cluster_specifier_set_route_metadata_number(
              nullptr, {nullptr, 0}, {nullptr, 0}, 0))
WEAK_STUB(ClusterSpecifierSetRouteMetadataString,
          envoy_dynamic_module_callback_cluster_specifier_set_route_metadata_string(
              nullptr, {nullptr, 0}, {nullptr, 0}, {nullptr, 0}))
WEAK_STUB(ClusterSpecifierSetRouteMetadataStruct,
          envoy_dynamic_module_callback_cluster_specifier_set_route_metadata_struct(nullptr,
                                                                                    {nullptr, 0},
                                                                                    {nullptr, 0}))
WEAK_STUB(ClusterSpecifierSetRouteTypedMetadata,
          envoy_dynamic_module_callback_cluster_specifier_set_route_typed_metadata(nullptr,
                                                                                   {nullptr, 0},
                                                                                   {nullptr, 0}))
WEAK_STUB(ClusterSpecifierSetTimeout,
          envoy_dynamic_module_callback_cluster_specifier_set_timeout(nullptr, 0))
WEAK_STUB(ClusterSpecifierConfigDefineCounter,
          envoy_dynamic_module_callback_cluster_specifier_config_define_counter(
              nullptr, {nullptr, 0}, nullptr, 0, nullptr))
WEAK_STUB(ClusterSpecifierConfigIncrementCounter,
          envoy_dynamic_module_callback_cluster_specifier_config_increment_counter(nullptr, 0,
                                                                                   nullptr, 0, 0))
WEAK_STUB(ClusterSpecifierConfigDefineGauge,
          envoy_dynamic_module_callback_cluster_specifier_config_define_gauge(nullptr, {nullptr, 0},
                                                                              nullptr, 0, nullptr))
WEAK_STUB(ClusterSpecifierConfigSetGauge,
          envoy_dynamic_module_callback_cluster_specifier_config_set_gauge(nullptr, 0, nullptr, 0,
                                                                           0))
WEAK_STUB(ClusterSpecifierConfigIncrementGauge,
          envoy_dynamic_module_callback_cluster_specifier_config_increment_gauge(nullptr, 0,
                                                                                 nullptr, 0, 0))
WEAK_STUB(ClusterSpecifierConfigDecrementGauge,
          envoy_dynamic_module_callback_cluster_specifier_config_decrement_gauge(nullptr, 0,
                                                                                 nullptr, 0, 0))
WEAK_STUB(ClusterSpecifierConfigDefineHistogram,
          envoy_dynamic_module_callback_cluster_specifier_config_define_histogram(
              nullptr, {nullptr, 0}, nullptr, 0, nullptr))
WEAK_STUB(ClusterSpecifierConfigRecordHistogramValue,
          envoy_dynamic_module_callback_cluster_specifier_config_record_histogram_value(nullptr, 0,
                                                                                        nullptr, 0,
                                                                                        0))

WEAK_STUB(EarlyHeaderMutationAddHeader,
          envoy_dynamic_module_callback_early_header_mutation_add_header(nullptr, {nullptr, 0},
                                                                         {nullptr, 0}))
WEAK_STUB(EarlyHeaderMutationGetAttributeBool,
          envoy_dynamic_module_callback_early_header_mutation_get_attribute_bool(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestProtocol, nullptr))
WEAK_STUB(EarlyHeaderMutationGetAttributeInt,
          envoy_dynamic_module_callback_early_header_mutation_get_attribute_int(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestProtocol, nullptr))
WEAK_STUB(EarlyHeaderMutationGetAttributeString,
          envoy_dynamic_module_callback_early_header_mutation_get_attribute_string(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestProtocol, nullptr))
WEAK_STUB(EarlyHeaderMutationGetDynamicMetadata,
          envoy_dynamic_module_callback_early_header_mutation_get_dynamic_metadata(
              nullptr, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(EarlyHeaderMutationGetDynamicMetadataBool,
          envoy_dynamic_module_callback_early_header_mutation_get_dynamic_metadata_bool(
              nullptr, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(EarlyHeaderMutationGetDynamicMetadataNumber,
          envoy_dynamic_module_callback_early_header_mutation_get_dynamic_metadata_number(
              nullptr, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(EarlyHeaderMutationGetFilterStateBytes,
          envoy_dynamic_module_callback_early_header_mutation_get_filter_state_bytes(nullptr,
                                                                                     {nullptr, 0},
                                                                                     nullptr))
WEAK_STUB(EarlyHeaderMutationGetHeaderValue,
          envoy_dynamic_module_callback_early_header_mutation_get_header_value(nullptr,
                                                                               {nullptr, 0},
                                                                               nullptr, 0, nullptr))
WEAK_STUB(EarlyHeaderMutationGetHeaders,
          envoy_dynamic_module_callback_early_header_mutation_get_headers(nullptr, nullptr))
WEAK_STUB(EarlyHeaderMutationGetHeadersSize,
          envoy_dynamic_module_callback_early_header_mutation_get_headers_size(nullptr))
WEAK_STUB(EarlyHeaderMutationRemoveHeader,
          envoy_dynamic_module_callback_early_header_mutation_remove_header(nullptr, {nullptr, 0}))
WEAK_STUB(EarlyHeaderMutationSetHeader,
          envoy_dynamic_module_callback_early_header_mutation_set_header(nullptr, {nullptr, 0},
                                                                         {nullptr, 0}))

WEAK_STUB(FormatterGetAccessLogType,
          envoy_dynamic_module_callback_formatter_get_access_log_type(nullptr))
WEAK_STUB(FormatterGetAttributeBool,
          envoy_dynamic_module_callback_formatter_get_attribute_bool(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestProtocol, nullptr))
WEAK_STUB(FormatterGetAttributeInt,
          envoy_dynamic_module_callback_formatter_get_attribute_int(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestProtocol, nullptr))
WEAK_STUB(FormatterGetAttributeString,
          envoy_dynamic_module_callback_formatter_get_attribute_string(
              nullptr, envoy_dynamic_module_type_attribute_id_RequestProtocol, nullptr))
WEAK_STUB(FormatterGetDynamicMetadata,
          envoy_dynamic_module_callback_formatter_get_dynamic_metadata(nullptr, {nullptr, 0},
                                                                       {nullptr, 0}, nullptr))
WEAK_STUB(FormatterGetHeaderValue,
          envoy_dynamic_module_callback_formatter_get_header_value(
              nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader, {nullptr, 0},
              nullptr, 0, nullptr))
WEAK_STUB(FormatterGetHeaders,
          envoy_dynamic_module_callback_formatter_get_headers(
              nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader, nullptr))
WEAK_STUB(FormatterGetHeadersSize,
          envoy_dynamic_module_callback_formatter_get_headers_size(
              nullptr, envoy_dynamic_module_type_http_header_type_RequestHeader))
WEAK_STUB(FormatterGetLocalReplyBody,
          envoy_dynamic_module_callback_formatter_get_local_reply_body(nullptr, nullptr))
WEAK_STUB(HealthCheckerSchedulerNew,
          envoy_dynamic_module_callback_health_checker_scheduler_new(nullptr))
WEAK_STUB(HealthCheckerSchedulerReport,
          envoy_dynamic_module_callback_health_checker_scheduler_report(
              nullptr, envoy_dynamic_module_type_host_health_Healthy))
WEAK_STUB(HealthCheckerSchedulerDelete,
          envoy_dynamic_module_callback_health_checker_scheduler_delete(nullptr))
WEAK_STUB(HealthCheckerGetHostAddress,
          envoy_dynamic_module_callback_health_checker_get_host_address(nullptr, nullptr))
WEAK_STUB(HealthCheckerGetHostMetadataString,
          envoy_dynamic_module_callback_health_checker_get_host_metadata_string(
              nullptr, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(HealthCheckerGetHostMetadataNumber,
          envoy_dynamic_module_callback_health_checker_get_host_metadata_number(
              nullptr, {nullptr, 0}, {nullptr, 0}, nullptr))
WEAK_STUB(HealthCheckerGetHostMetadataBool,
          envoy_dynamic_module_callback_health_checker_get_host_metadata_bool(nullptr, {nullptr, 0},
                                                                              {nullptr, 0},
                                                                              nullptr))
WEAK_STUB(HealthCheckerGetHostHealth,
          envoy_dynamic_module_callback_health_checker_get_host_health(nullptr))
WEAK_STUB(HealthCheckerSetHealthMetadata,
          envoy_dynamic_module_callback_health_checker_set_health_metadata(nullptr, {nullptr, 0},
                                                                           {nullptr, 0}))
WEAK_STUB(RouteSpecifierSetPrefixRewriteRule,
          envoy_dynamic_module_callback_route_specifier_set_prefix_rewrite_rule(
              nullptr, envoy_dynamic_module_type_route_specifier_rewrite_span_Literal, {nullptr, 0},
              {nullptr, 0}))
WEAK_STUB(RouteSpecifierLookupBuiltRoute,
          envoy_dynamic_module_callback_route_specifier_lookup_built_route(nullptr, 1))
WEAK_STUB(RouteSpecifierConfigHasBuiltRouteCache,
          envoy_dynamic_module_callback_route_specifier_config_has_built_route_cache(nullptr))
WEAK_STUB(RouteSpecifierSetVirtualCluster,
          envoy_dynamic_module_callback_route_specifier_set_virtual_cluster(nullptr, {nullptr, 0}))
WEAK_STUB(
    ResourceMonitorConfigEnableSynchronousFeedback,
    envoy_dynamic_module_callback_resource_monitor_config_enable_synchronous_feedback(nullptr))
WEAK_STUB(ResourceMonitorConfigSchedulerNew,
          envoy_dynamic_module_callback_resource_monitor_config_scheduler_new(nullptr))
WEAK_STUB(ResourceMonitorConfigSchedulerReportResourceUsage,
          envoy_dynamic_module_callback_resource_monitor_config_scheduler_report_resource_usage(
              nullptr, 0.5))
WEAK_STUB(ResourceMonitorConfigSchedulerReportFailure,
          envoy_dynamic_module_callback_resource_monitor_config_scheduler_report_failure(nullptr))
WEAK_STUB(ResourceMonitorConfigSchedulerDelete,
          envoy_dynamic_module_callback_resource_monitor_config_scheduler_delete(nullptr))
WEAK_STUB(SocketInterfaceIoReady,
          envoy_dynamic_module_callback_socket_interface_io_ready(nullptr, 0))
WEAK_STUB(SocketInterfaceIoReadyDelete,
          envoy_dynamic_module_callback_socket_interface_io_ready_delete(nullptr))

} // namespace
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy

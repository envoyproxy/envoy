#include <atomic>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "envoy/admin/v3/config_dump.pb.h"
#include "envoy/common/regex.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/listener/v3/listener.pb.h"

#include "source/common/common/thread.h"
#include "source/common/config/ecds_subscription_registry.h"
#include "source/common/config/xds_manager_impl.h"
#include "source/common/runtime/runtime_impl.h"
#include "source/common/stats/allocator.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/stats/thread_local_store.h"
#include "source/extensions/bootstrap/dynamic_modules/extension.h"
#include "source/extensions/bootstrap/dynamic_modules/extension_config.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/server/admin/config_tracker_impl.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/filesystem/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/init/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/secret/mocks.h"
#include "test/mocks/server/admin_stream.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/server/listener_manager.h"
#include "test/mocks/server/listener_update_callbacks_handle.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/tracing/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/cluster_update_callbacks_handle.h"
#include "test/mocks/upstream/thread_local_cluster.h"
#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace DynamicModules {

class BootstrapAbiImplTest : public testing::Test {
protected:
  std::string testDataDir() {
    return TestEnvironment::runfilesPath("test/extensions/dynamic_modules/test_data/c");
  }

  // Re-opens stat creation so tests can call `define_*` from the test thread.
  static void unfreezeStatCreation(DynamicModuleBootstrapExtensionConfig& config) {
    config.stat_creation_frozen_ = false;
  }

  // Creates a config backed by the bootstrap_optional_hooks module.
  DynamicModuleBootstrapExtensionConfigSharedPtr
  newOptionalHooksConfig(absl::string_view extension_config = "config") {
    auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
        testDataDir() + "/libbootstrap_optional_hooks.so", false);
    EXPECT_OK(dynamic_module);
    auto config = newDynamicModuleBootstrapExtensionConfig(
        "test", extension_config, DefaultMetricsNamespace, std::move(dynamic_module.value()),
        dispatcher_, context_, context_.store_);
    EXPECT_OK(config);
    return config.value();
  }

  // The thread local mock runs callbacks on the test thread. Run them on another thread first, the
  // way a worker does, and then on the test thread.
  void runThreadLocalCallbacksOnAWorker() {
    // Before the main loop runs, the main dispatcher reports every thread as thread safe.
    ON_CALL(dispatcher_, isThreadSafe()).WillByDefault(testing::Return(true));
    ON_CALL(context_.thread_local_, runOnAllThreads(_, _))
        .WillByDefault([](std::function<void()> cb, std::function<void()> main_callback) {
          std::thread worker(cb);
          worker.join();
          cb();
          main_callback();
        });
  }

  // Returns a test accessor exported by the bootstrap_optional_hooks module.
  template <class FunctionType> FunctionType optionalHooksFunction(const std::string& name) {
    if (optional_hooks_module_ == nullptr) {
      optional_hooks_module_ = Extensions::DynamicModules::newDynamicModule(
                                   testDataDir() + "/libbootstrap_optional_hooks.so", false)
                                   .value();
    }
    return optional_hooks_module_->getFunctionPointer<FunctionType>(name).value();
  }

  // Makes the runtime report a snapshot whose layers set the given values, bottom to top. The
  // values are parsed the way a static layer parses them: "true" and "false" as booleans and the
  // rest as strings, which can also hold numbers.
  void
  setRuntimeLayers(const std::vector<absl::flat_hash_map<std::string, std::string>>& layer_values) {
    auto snapshot = std::make_shared<TestRuntimeSnapshot>();
    for (const auto& values : layer_values) {
      snapshot->layers_.push_back(std::make_unique<TestRuntimeLayer>(values));
    }
    ON_CALL(context_.runtime_loader_, threadsafeSnapshot())
        .WillByDefault(testing::Return(snapshot));
  }

  // Simulates the runtime loading a new snapshot.
  void loadRuntimeSnapshot() { context_.runtime_loader_.update_callbacks_.runCallbacks(); }

  // Creates the extension of the config and notifies it that the server is initialized.
  std::unique_ptr<DynamicModuleBootstrapExtension>
  initializeExtension(DynamicModuleBootstrapExtensionConfigSharedPtr config) {
    auto extension = std::make_unique<DynamicModuleBootstrapExtension>(std::move(config));
    EXPECT_TRUE(extension->initializeInModuleExtension());
    extension->onServerInitialized(server_);
    return extension;
  }

  static bool enableRuntimeUpdate(DynamicModuleBootstrapExtension& extension,
                                  absl::string_view key) {
    return envoy_dynamic_module_callback_bootstrap_extension_enable_runtime_update(
        static_cast<void*>(&extension), {key.data(), key.size()});
  }

  // Returns whether Envoy accepted each key that the module watched from on_server_initialized.
  std::string runtimeWatchResults() {
    return optionalHooksFunction<const char* (*)()>(
        "bootstrap_optional_hooks_test_runtime_watch_results")();
  }

  std::string runtimeUpdates() {
    return optionalHooksFunction<const char* (*)()>(
        "bootstrap_optional_hooks_test_runtime_updates")();
  }

  // Creates an extension of the bootstrap_no_op module that reads stats from `store`.
  std::unique_ptr<DynamicModuleBootstrapExtension> newNoOpExtension(Stats::Store& store) {
    return newNoOpExtension(store, dispatcher_);
  }

  std::unique_ptr<DynamicModuleBootstrapExtension> newNoOpExtension(Stats::Store& store,
                                                                    Event::Dispatcher& dispatcher) {
    auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
        testDataDir() + "/libbootstrap_no_op.so", false);
    EXPECT_OK(dynamic_module);
    auto config = newDynamicModuleBootstrapExtensionConfig(
        "test", "config", DefaultMetricsNamespace, std::move(dynamic_module.value()), dispatcher,
        context_, store);
    EXPECT_OK(config);
    auto extension = std::make_unique<DynamicModuleBootstrapExtension>(config.value());
    extension->initializeInModuleExtension();
    return extension;
  }

  // A stats iteration callback that records the name and value of each stat it visits in the
  // `NameValueMap` that `user_data` points to.
  using NameValueMap = std::map<std::string, uint64_t>;
  static envoy_dynamic_module_type_stats_iteration_action
  recordNameAndValue(envoy_dynamic_module_type_envoy_buffer name, uint64_t value, void* user_data) {
    (*static_cast<NameValueMap*>(user_data))[std::string(name.ptr, name.length)] = value;
    return envoy_dynamic_module_type_stats_iteration_action_Continue;
  }

  testing::NiceMock<Event::MockDispatcher> dispatcher_;
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  testing::NiceMock<Server::MockInstance> server_;
  Extensions::DynamicModules::DynamicModulePtr optional_hooks_module_;

private:
  class TestRuntimeLayer : public Runtime::Snapshot::OverrideLayer {
  public:
    explicit TestRuntimeLayer(const absl::flat_hash_map<std::string, std::string>& values) {
      for (const auto& [key, value] : values) {
        Protobuf::Value proto_value;
        if (value == "true" || value == "false") {
          proto_value.set_bool_value(value == "true");
        } else {
          proto_value.set_string_value(value);
        }
        values_[key] = Runtime::SnapshotImpl::createEntry(proto_value, "");
      }
    }
    const std::string& name() const override { return name_; }
    const Runtime::Snapshot::EntryMap& values() const override { return values_; }

  private:
    const std::string name_{"test"};
    Runtime::Snapshot::EntryMap values_;
  };

  class TestRuntimeSnapshot : public testing::NiceMock<Runtime::MockSnapshot> {
  public:
    TestRuntimeSnapshot() {
      ON_CALL(*this, getLayers()).WillByDefault(testing::ReturnRef(layers_));
    }
    std::vector<Runtime::Snapshot::OverrideLayerConstPtr> layers_;
  };
};

// Test that the scheduler can be created, used, and deleted.
TEST_F(BootstrapAbiImplTest, SchedulerLifecycle) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Create a scheduler via the ABI callback.
  auto* scheduler_ptr = envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_new(
      config.value()->thisAsVoidPtr());
  EXPECT_NE(scheduler_ptr, nullptr);

  // Delete the scheduler via the ABI callback.
  envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_delete(scheduler_ptr);
}

// Test that the scheduler commit posts to the dispatcher.
TEST_F(BootstrapAbiImplTest, SchedulerCommit) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Create a scheduler via the ABI callback.
  auto* scheduler_ptr = envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_new(
      config.value()->thisAsVoidPtr());
  EXPECT_NE(scheduler_ptr, nullptr);

  // Expect the dispatcher to receive a post call when commit is called.
  Event::PostCb captured_cb;
  EXPECT_CALL(dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  // Commit an event via the ABI callback.
  envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_commit(scheduler_ptr, 42);

  // Execute the callback to complete the flow.
  captured_cb();

  // Clean up.
  envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_delete(scheduler_ptr);
}

// Test that onScheduled is called when the posted callback executes.
TEST_F(BootstrapAbiImplTest, OnScheduledCallback) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Create a scheduler via the ABI callback.
  auto* scheduler_ptr = envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_new(
      config.value()->thisAsVoidPtr());
  EXPECT_NE(scheduler_ptr, nullptr);

  // Capture the posted callback.
  Event::PostCb captured_cb;
  EXPECT_CALL(dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  // Commit an event via the ABI callback.
  envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_commit(scheduler_ptr, 123);

  // Execute the captured callback to trigger onScheduled.
  captured_cb();

  // Clean up.
  envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_delete(scheduler_ptr);
}

TEST_F(BootstrapAbiImplTest, OnScheduledAfterConfigDestroyed) {
  Event::PostCb captured_cb;
  std::weak_ptr<DynamicModuleBootstrapExtensionConfig> weak_config;

  {
    auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
        testDataDir() + "/libbootstrap_no_op.so", false);
    ASSERT_OK(dynamic_module);

    auto config = newDynamicModuleBootstrapExtensionConfig(
        "test", "config", DefaultMetricsNamespace, std::move(dynamic_module.value()), dispatcher_,
        context_, context_.store_);
    ASSERT_OK(config);
    weak_config = config.value();
    auto* scheduler_ptr = envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_new(
        config.value()->thisAsVoidPtr());
    EXPECT_NE(scheduler_ptr, nullptr);

    EXPECT_CALL(dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
      captured_cb = std::move(cb);
    });

    envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_commit(scheduler_ptr, 456);
    envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_delete(scheduler_ptr);
  }

  // The pending event does not keep the config alive, and is dropped when it runs.
  EXPECT_TRUE(weak_config.expired());
  captured_cb();
}

TEST_F(BootstrapAbiImplTest, SchedulerDoesNotExtendConfigLifetime) {
  auto config = newOptionalHooksConfig();
  std::weak_ptr<DynamicModuleBootstrapExtensionConfig> weak_config = config;
  auto* scheduler_ptr = envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_new(
      config->thisAsVoidPtr());

  Event::PostCb captured_cb;
  EXPECT_CALL(dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });
  std::thread module_thread([&]() {
    envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_commit(scheduler_ptr, 1);
  });
  module_thread.join();
  ASSERT_TRUE(captured_cb);

  // The config is destroyed on this thread as soon as its last reference is dropped.
  config.reset();
  EXPECT_TRUE(weak_config.expired());

  EXPECT_CALL(dispatcher_, post(_)).Times(0);
  envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_commit(scheduler_ptr, 2);
  captured_cb();
  envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_delete(scheduler_ptr);
}

TEST_F(BootstrapAbiImplTest, SchedulerCommitRacesConfigDestruction) {
  auto config = newOptionalHooksConfig();
  std::weak_ptr<DynamicModuleBootstrapExtensionConfig> weak_config = config;
  auto* scheduler_ptr = envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_new(
      config->thisAsVoidPtr());

  absl::Mutex mutex;
  std::vector<Event::PostCb> posted;
  EXPECT_CALL(dispatcher_, post(_)).WillRepeatedly([&](Event::PostCb cb) {
    absl::MutexLock lock(mutex);
    posted.push_back(std::move(cb));
  });
  std::atomic<bool> started{false};
  std::thread module_thread([&]() {
    for (uint64_t i = 0; i < 1000; ++i) {
      envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_commit(scheduler_ptr, i);
      started.store(true);
    }
  });
  while (!started.load()) {
  }
  config.reset();
  EXPECT_TRUE(weak_config.expired());
  module_thread.join();
  envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_delete(scheduler_ptr);

  // Every event posted before the config was destroyed is dropped when it runs.
  absl::MutexLock lock(mutex);
  for (Event::PostCb& cb : posted) {
    cb();
  }
}

// `commit` must not touch the dispatcher once the owning config has been destroyed. Exercises
// the validate-mode teardown race where a background thread may call `commit` after the main
// thread dispatcher has already been released.
TEST_F(BootstrapAbiImplTest, CommitAfterConfigDestroyedDoesNotTouchDispatcher) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  auto* scheduler_ptr = envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_new(
      config.value()->thisAsVoidPtr());
  EXPECT_NE(scheduler_ptr, nullptr);

  config.value().reset();

  EXPECT_CALL(dispatcher_, post(testing::_)).Times(0);

  envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_commit(scheduler_ptr, 42);

  envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_delete(scheduler_ptr);
}

// Test calling onScheduled directly.
TEST_F(BootstrapAbiImplTest, OnScheduledDirect) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Call onScheduled directly - this should call the in-module hook.
  config.value()->onScheduled(789);
}

// -----------------------------------------------------------------------------
// Init Manager Tests
// -----------------------------------------------------------------------------

// Test that an init target is automatically registered during config creation. The C no-op module
// calls signal_init_complete during its constructor. Calling it again here verifies idempotency.
TEST_F(BootstrapAbiImplTest, InitTargetAutoRegisteredAndSignal) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  // The init manager should receive an add call during config creation.
  EXPECT_CALL(context_.init_manager_, add(_));

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // The C no-op module already called signal_init_complete during config creation.
  // Calling it again verifies that duplicate calls are safe.
  envoy_dynamic_module_callback_bootstrap_extension_config_signal_init_complete(
      config.value()->thisAsVoidPtr());
}

// -----------------------------------------------------------------------------
// HTTP Callout Tests
// -----------------------------------------------------------------------------

// Test HTTP callout returns ClusterNotFound when cluster does not exist.
TEST_F(BootstrapAbiImplTest, HttpCalloutClusterNotFound) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Simulate server initialization by setting the listener manager.
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);
  // Setup mock to return nullptr for the cluster lookup.
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("nonexistent_cluster"))
      .WillOnce(testing::Return(nullptr));

  // Build headers.
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"nonexistent_cluster", 19};
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};

  auto result = envoy_dynamic_module_callback_bootstrap_extension_http_callout(
      config.value()->thisAsVoidPtr(), &callout_id, cluster_name, headers.data(), headers.size(),
      body, 5000);

  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound);
}

// Test HTTP callout returns MissingRequiredHeaders when headers are missing.
TEST_F(BootstrapAbiImplTest, HttpCalloutMissingHeaders) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Headers missing :method, :path, and host.
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {"x-custom", 8, "value", 5},
  };

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};

  auto result = envoy_dynamic_module_callback_bootstrap_extension_http_callout(
      config.value()->thisAsVoidPtr(), &callout_id, cluster_name, headers.data(), headers.size(),
      body, 5000);

  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders);
}

// Test HTTP callout success path with response headers and body.
TEST_F(BootstrapAbiImplTest, HttpCalloutSuccess) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Simulate server initialization by setting the listener manager.
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);
  // Setup mock cluster manager to return a valid cluster.
  testing::NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  // Setup mock async client to capture the callback and return a request.
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_captured = &callbacks;
        return &request;
      });

  // Build headers.
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};

  auto result = envoy_dynamic_module_callback_bootstrap_extension_http_callout(
      config.value()->thisAsVoidPtr(), &callout_id, cluster_name, headers.data(), headers.size(),
      body, 5000);

  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_Success);
  EXPECT_NE(callbacks_captured, nullptr);

  // Create a response with headers and body.
  Http::ResponseHeaderMapPtr resp_headers(
      new Http::TestResponseHeaderMapImpl({{":status", "200"}, {"content-type", "text/plain"}}));
  Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(std::move(resp_headers)));
  response->body().add("Hello, World!");

  // Trigger the onBeforeFinalizeUpstreamSpan callback to exercise the no-op override.
  Envoy::Tracing::MockSpan span;
  callbacks_captured->onBeforeFinalizeUpstreamSpan(span, nullptr);

  // Trigger the success callback.
  callbacks_captured->onSuccess(request, std::move(response));
}

// Test HTTP callout failure with Reset reason.
TEST_F(BootstrapAbiImplTest, HttpCalloutFailureReset) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Simulate server initialization by setting the listener manager.
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);
  // Setup mock cluster manager to return a valid cluster.
  testing::NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  // Setup mock async client to capture the callback and return a request.
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_captured = &callbacks;
        return &request;
      });

  // Build headers.
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};

  auto result = envoy_dynamic_module_callback_bootstrap_extension_http_callout(
      config.value()->thisAsVoidPtr(), &callout_id, cluster_name, headers.data(), headers.size(),
      body, 5000);

  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_Success);
  EXPECT_NE(callbacks_captured, nullptr);

  // Trigger the failure callback with Reset reason.
  callbacks_captured->onFailure(request, Http::AsyncClient::FailureReason::Reset);
}

// Test HTTP callout failure with ExceedResponseBufferLimit reason.
TEST_F(BootstrapAbiImplTest, HttpCalloutFailureExceedBufferLimit) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Simulate server initialization by setting the listener manager.
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);
  // Setup mock cluster manager to return a valid cluster.
  testing::NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  // Setup mock async client to capture the callback and return a request.
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_captured = &callbacks;
        return &request;
      });

  // Build headers.
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};

  auto result = envoy_dynamic_module_callback_bootstrap_extension_http_callout(
      config.value()->thisAsVoidPtr(), &callout_id, cluster_name, headers.data(), headers.size(),
      body, 5000);

  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_Success);
  EXPECT_NE(callbacks_captured, nullptr);

  // Trigger the failure callback with ExceedResponseBufferLimit reason.
  callbacks_captured->onFailure(request,
                                Http::AsyncClient::FailureReason::ExceedResponseBufferLimit);
}

// Test HTTP callout returns CannotCreateRequest when async client returns nullptr.
TEST_F(BootstrapAbiImplTest, HttpCalloutCannotCreateRequest) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Simulate server initialization by setting the listener manager.
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);
  // Setup mock cluster manager to return a valid cluster.
  testing::NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  // Setup mock async client to return nullptr (simulating request creation failure).
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce(testing::Return(nullptr));

  // Build headers.
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};

  auto result = envoy_dynamic_module_callback_bootstrap_extension_http_callout(
      config.value()->thisAsVoidPtr(), &callout_id, cluster_name, headers.data(), headers.size(),
      body, 5000);

  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);
}

// Test that a callout that the async client completes inside send does not call back into the
// module, which learns about it from the return value.
TEST_F(BootstrapAbiImplTest, HttpCalloutCompletedInsideSendDoesNotReachTheModule) {
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  testing::NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks.onSuccess(request,
                            std::make_unique<Http::ResponseMessageImpl>(Http::ResponseHeaderMapPtr{
                                new Http::TestResponseHeaderMapImpl{{":status", "503"}}}));
        return nullptr;
      });
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3}, {":path", 5, "/test", 5}, {"host", 4, "example.com", 11}};
  uint64_t callout_id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest,
            envoy_dynamic_module_callback_bootstrap_extension_http_callout(
                config->thisAsVoidPtr(), &callout_id, {"test_cluster", 12}, headers.data(),
                headers.size(), {nullptr, 0}, 5000));
  EXPECT_EQ(0, optionalHooksFunction<size_t (*)()>(
                   "bootstrap_optional_hooks_test_http_callout_done_count")());
}

// Test HTTP callout success when in_module_config is cleared before callback.
TEST_F(BootstrapAbiImplTest, HttpCalloutSuccessAfterInModuleConfigCleared) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Simulate server initialization by setting the listener manager.
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);
  // Setup mock cluster manager to return a valid cluster.
  testing::NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  // Setup mock async client to capture the callback and return a request.
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_captured = &callbacks;
        return &request;
      });

  // Build headers.
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};

  auto result = envoy_dynamic_module_callback_bootstrap_extension_http_callout(
      config.value()->thisAsVoidPtr(), &callout_id, cluster_name, headers.data(), headers.size(),
      body, 5000);

  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_Success);
  EXPECT_NE(callbacks_captured, nullptr);

  // Clear the in_module_config to simulate the module being destroyed.
  config.value()->in_module_config_ = nullptr;

  // Create a response.
  Http::ResponseHeaderMapPtr resp_headers(
      new Http::TestResponseHeaderMapImpl({{":status", "200"}}));
  Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(std::move(resp_headers)));

  // Trigger the success callback. This should not crash and should just clean up.
  callbacks_captured->onSuccess(request, std::move(response));
}

// Test HTTP callout failure when in_module_config is cleared before callback.
TEST_F(BootstrapAbiImplTest, HttpCalloutFailureAfterInModuleConfigCleared) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Simulate server initialization by setting the listener manager.
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);
  // Setup mock cluster manager to return a valid cluster.
  testing::NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  // Setup mock async client to capture the callback and return a request.
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_captured = &callbacks;
        return &request;
      });

  // Build headers.
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3},
      {":path", 5, "/test", 5},
      {"host", 4, "example.com", 11},
  };

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  envoy_dynamic_module_type_module_buffer body = {nullptr, 0};

  auto result = envoy_dynamic_module_callback_bootstrap_extension_http_callout(
      config.value()->thisAsVoidPtr(), &callout_id, cluster_name, headers.data(), headers.size(),
      body, 5000);

  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_Success);
  EXPECT_NE(callbacks_captured, nullptr);

  // Clear the in_module_config to simulate the module being destroyed.
  config.value()->in_module_config_ = nullptr;

  // Trigger the failure callback. This should not crash and should just clean up.
  callbacks_captured->onFailure(request, Http::AsyncClient::FailureReason::Reset);
}

// Test HTTP callout with body in request.
TEST_F(BootstrapAbiImplTest, HttpCalloutWithBody) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Simulate server initialization by setting the listener manager.
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);
  // Setup mock cluster manager to return a valid cluster.
  testing::NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&thread_local_cluster));

  // Setup mock async client to verify the body is passed correctly.
  Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
  std::string captured_body;
  Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
  EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        captured_body = message->body().toString();
        callbacks_captured = &callbacks;
        return &request;
      });

  // Build headers.
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "POST", 4},
      {":path", 5, "/api/v1", 7},
      {"host", 4, "api.example.com", 15},
      {"content-type", 12, "application/json", 16},
  };

  uint64_t callout_id = 0;
  envoy_dynamic_module_type_module_buffer cluster_name = {"test_cluster", 12};
  std::string body_str = R"({"key": "value", "number": 42})";
  envoy_dynamic_module_type_module_buffer body = {body_str.data(),
                                                  static_cast<size_t>(body_str.size())};

  auto result = envoy_dynamic_module_callback_bootstrap_extension_http_callout(
      config.value()->thisAsVoidPtr(), &callout_id, cluster_name, headers.data(), headers.size(),
      body, 10000);

  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_Success);
  EXPECT_EQ(captured_body, body_str);
  EXPECT_NE(callbacks_captured, nullptr);

  // Complete the request to properly clean up.
  Http::ResponseHeaderMapPtr resp_headers(
      new Http::TestResponseHeaderMapImpl({{":status", "200"}}));
  Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(std::move(resp_headers)));
  callbacks_captured->onSuccess(request, std::move(response));
}

// -----------------------------------------------------------------------------
// Stats Access Tests
// -----------------------------------------------------------------------------

// Test get_counter_value callback with an existing counter.
TEST_F(BootstrapAbiImplTest, GetCounterValueExisting) {
  // Create a counter in the stats store.
  context_.store_.counterFromString("test.counter").add(42);

  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  auto extension = std::make_unique<DynamicModuleBootstrapExtension>(config.value());
  extension->initializeInModuleExtension();

  // Test getting a counter value.
  uint64_t value = 0;
  envoy_dynamic_module_type_module_buffer name{"test.counter", 12};
  bool found = envoy_dynamic_module_callback_bootstrap_extension_get_counter_value(
      static_cast<void*>(extension.get()), name, &value);

  EXPECT_TRUE(found);
  EXPECT_EQ(value, 42u);
}

// Test get_counter_value callback with a non-existent counter.
TEST_F(BootstrapAbiImplTest, GetCounterValueNonExistent) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  auto extension = std::make_unique<DynamicModuleBootstrapExtension>(config.value());
  extension->initializeInModuleExtension();

  // Test getting a non-existent counter.
  uint64_t value = 0;
  envoy_dynamic_module_type_module_buffer name{"non.existent", 12};
  bool found = envoy_dynamic_module_callback_bootstrap_extension_get_counter_value(
      static_cast<void*>(extension.get()), name, &value);

  EXPECT_FALSE(found);
}

// Test get_gauge_value callback with an existing gauge.
TEST_F(BootstrapAbiImplTest, GetGaugeValueExisting) {
  // Create a gauge in the stats store.
  context_.store_.gaugeFromString("test.gauge", Stats::Gauge::ImportMode::Accumulate).set(123);

  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  auto extension = std::make_unique<DynamicModuleBootstrapExtension>(config.value());
  extension->initializeInModuleExtension();

  // Test getting a gauge value.
  uint64_t value = 0;
  envoy_dynamic_module_type_module_buffer name{"test.gauge", 10};
  bool found = envoy_dynamic_module_callback_bootstrap_extension_get_gauge_value(
      static_cast<void*>(extension.get()), name, &value);

  EXPECT_TRUE(found);
  EXPECT_EQ(value, 123u);
}

// Test get_gauge_value callback with a non-existent gauge.
TEST_F(BootstrapAbiImplTest, GetGaugeValueNonExistent) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  auto extension = std::make_unique<DynamicModuleBootstrapExtension>(config.value());
  extension->initializeInModuleExtension();

  // Test getting a non-existent gauge.
  uint64_t value = 0;
  envoy_dynamic_module_type_module_buffer name{"non.existent", 12};
  bool found = envoy_dynamic_module_callback_bootstrap_extension_get_gauge_value(
      static_cast<void*>(extension.get()), name, &value);

  EXPECT_FALSE(found);
}

// Test iterate_counters callback.
TEST_F(BootstrapAbiImplTest, IterateCounters) {
  // Create some counters in the stats store.
  context_.store_.counterFromString("counter.one").add(1);
  context_.store_.counterFromString("counter.two").add(2);
  context_.store_.counterFromString("counter.three").add(3);

  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  auto extension = std::make_unique<DynamicModuleBootstrapExtension>(config.value());
  extension->initializeInModuleExtension();

  // Track visited counters.
  struct VisitorData {
    int count;
  };
  VisitorData data{0};

  auto iterator = [](envoy_dynamic_module_type_envoy_buffer, uint64_t,
                     void* user_data) -> envoy_dynamic_module_type_stats_iteration_action {
    auto* d = static_cast<VisitorData*>(user_data);
    d->count++;
    return envoy_dynamic_module_type_stats_iteration_action_Continue;
  };

  envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
      static_cast<void*>(extension.get()), iterator, &data);

  EXPECT_EQ(data.count, 3);
}

// Test iterate_gauges callback.
TEST_F(BootstrapAbiImplTest, IterateGauges) {
  // Create some gauges in the stats store.
  context_.store_.gaugeFromString("gauge.one", Stats::Gauge::ImportMode::Accumulate).set(1);
  context_.store_.gaugeFromString("gauge.two", Stats::Gauge::ImportMode::Accumulate).set(2);

  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  auto extension = std::make_unique<DynamicModuleBootstrapExtension>(config.value());
  extension->initializeInModuleExtension();

  // Track visited gauges.
  struct VisitorData {
    int count;
  };
  VisitorData data{0};

  auto iterator = [](envoy_dynamic_module_type_envoy_buffer, uint64_t,
                     void* user_data) -> envoy_dynamic_module_type_stats_iteration_action {
    auto* d = static_cast<VisitorData*>(user_data);
    d->count++;
    return envoy_dynamic_module_type_stats_iteration_action_Continue;
  };

  envoy_dynamic_module_callback_bootstrap_extension_iterate_gauges(
      static_cast<void*>(extension.get()), iterator, &data);

  EXPECT_EQ(data.count, 2);
}

// iterate_counters honors a Stop return by ending iteration immediately.
TEST_F(BootstrapAbiImplTest, IterateCountersHonorsStop) {
  context_.store_.counterFromString("counter.one").add(1);
  context_.store_.counterFromString("counter.two").add(2);
  context_.store_.counterFromString("counter.three").add(3);

  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);
  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  auto extension = std::make_unique<DynamicModuleBootstrapExtension>(config.value());
  extension->initializeInModuleExtension();

  struct VisitorData {
    int count;
  };
  VisitorData data{0};
  auto iterator = [](envoy_dynamic_module_type_envoy_buffer, uint64_t,
                     void* user_data) -> envoy_dynamic_module_type_stats_iteration_action {
    auto* d = static_cast<VisitorData*>(user_data);
    d->count++;
    return d->count == 2 ? envoy_dynamic_module_type_stats_iteration_action_Stop
                         : envoy_dynamic_module_type_stats_iteration_action_Continue;
  };
  envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
      static_cast<void*>(extension.get()), iterator, &data);

  EXPECT_EQ(data.count, 2);
}

// iterate_gauges honors a Stop return by ending iteration immediately.
TEST_F(BootstrapAbiImplTest, IterateGaugesHonorsStop) {
  context_.store_.gaugeFromString("gauge.one", Stats::Gauge::ImportMode::Accumulate).set(1);
  context_.store_.gaugeFromString("gauge.two", Stats::Gauge::ImportMode::Accumulate).set(2);

  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);
  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  auto extension = std::make_unique<DynamicModuleBootstrapExtension>(config.value());
  extension->initializeInModuleExtension();

  struct VisitorData {
    int count;
  };
  VisitorData data{0};
  auto iterator = [](envoy_dynamic_module_type_envoy_buffer, uint64_t,
                     void* user_data) -> envoy_dynamic_module_type_stats_iteration_action {
    auto* d = static_cast<VisitorData*>(user_data);
    d->count++;
    return envoy_dynamic_module_type_stats_iteration_action_Stop;
  };
  envoy_dynamic_module_callback_bootstrap_extension_iterate_gauges(
      static_cast<void*>(extension.get()), iterator, &data);

  EXPECT_EQ(data.count, 1);
}

// Iteration walks a snapshot taken before any callback runs, so a reentrant stats operation from
// the callback completes and a counter it creates is not visited. `Snapshotting` is what avoids the
// production deadlock.
TEST_F(BootstrapAbiImplTest, IterateCountersSnapshotAllowsReentrantStatsCall) {
  context_.store_.counterFromString("counter.one").add(1);
  context_.store_.counterFromString("counter.two").add(2);

  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);
  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  auto extension = std::make_unique<DynamicModuleBootstrapExtension>(config.value());
  extension->initializeInModuleExtension();

  struct VisitorData {
    Stats::Store* store;
    int count;
  };
  VisitorData data{&context_.store_, 0};
  auto iterator = [](envoy_dynamic_module_type_envoy_buffer, uint64_t,
                     void* user_data) -> envoy_dynamic_module_type_stats_iteration_action {
    auto* d = static_cast<VisitorData*>(user_data);
    d->count++;
    d->store->counterFromString("counter.created_during_iteration").inc();
    return envoy_dynamic_module_type_stats_iteration_action_Continue;
  };
  envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
      static_cast<void*>(extension.get()), iterator, &data);

  // Only the two counters present when iteration began are visited.
  EXPECT_EQ(data.count, 2);
  // The reentrant stats call took effect, so the store now holds the counter created during
  // iteration.
  EXPECT_EQ(context_.store_.counters().size(), 3);
}

// Iteration walks a snapshot taken before any callback runs, so a reentrant stats operation from
// the callback completes and a gauge it creates is not visited. `Snapshotting` is what avoids the
// production deadlock.
TEST_F(BootstrapAbiImplTest, IterateGaugesSnapshotAllowsReentrantStatsCall) {
  context_.store_.gaugeFromString("gauge.one", Stats::Gauge::ImportMode::Accumulate).set(1);
  context_.store_.gaugeFromString("gauge.two", Stats::Gauge::ImportMode::Accumulate).set(2);

  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);
  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  auto extension = std::make_unique<DynamicModuleBootstrapExtension>(config.value());
  extension->initializeInModuleExtension();

  struct VisitorData {
    Stats::Store* store;
    int count;
  };
  VisitorData data{&context_.store_, 0};
  auto iterator = [](envoy_dynamic_module_type_envoy_buffer, uint64_t,
                     void* user_data) -> envoy_dynamic_module_type_stats_iteration_action {
    auto* d = static_cast<VisitorData*>(user_data);
    d->count++;
    d->store
        ->gaugeFromString("gauge.created_during_iteration", Stats::Gauge::ImportMode::Accumulate)
        .set(1);
    return envoy_dynamic_module_type_stats_iteration_action_Continue;
  };
  envoy_dynamic_module_callback_bootstrap_extension_iterate_gauges(
      static_cast<void*>(extension.get()), iterator, &data);

  // Only the two gauges present when iteration began are visited.
  EXPECT_EQ(data.count, 2);
  // The reentrant stats call took effect, so the store now holds the gauge created during
  // iteration.
  EXPECT_EQ(context_.store_.gauges().size(), 3);
}

// Iteration reports each stat's exact name and value. Multiple distinct lengths exercise growing
// the name buffer and serializing shorter names after longer ones without stale bytes.
TEST_F(BootstrapAbiImplTest, IterateReportsNamesAndValues) {
  const std::vector<std::pair<std::string, uint64_t>> expected_counters = {
      {"a", 1U},
      {"b.c", 2U},
      {std::string(8, 'c'), 3U},
      {std::string(19, 'd'), 4U},
      {std::string(35, 'e'), 5U},
      {std::string(64, 'f'), 6U},
      {std::string(96, 'g'), 7U},
      {std::string(128, 'h'), 8U},
      {std::string(160, 'i'), 9U},
      {std::string(200, 'x'), 10U},
  };
  const std::vector<std::pair<std::string, uint64_t>> expected_gauges = {
      {"d", 11U},
      {"e.f", 12U},
      {std::string(9, 'j'), 13U},
      {std::string(21, 'k'), 14U},
      {std::string(40, 'l'), 15U},
      {std::string(68, 'm'), 16U},
      {std::string(100, 'n'), 17U},
      {std::string(132, 'o'), 18U},
      {std::string(164, 'p'), 19U},
      {std::string(190, 'z'), 20U},
  };
  for (const auto& [name, value] : expected_counters) {
    context_.store_.counterFromString(name).add(value);
  }
  for (const auto& [name, value] : expected_gauges) {
    context_.store_.gaugeFromString(name, Stats::Gauge::ImportMode::Accumulate).set(value);
  }
  auto extension = newNoOpExtension(context_.store_);

  NameValueMap counters;
  envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
      static_cast<void*>(extension.get()), recordNameAndValue, &counters);
  EXPECT_EQ(counters, NameValueMap(expected_counters.begin(), expected_counters.end()));

  NameValueMap gauges;
  envoy_dynamic_module_callback_bootstrap_extension_iterate_gauges(
      static_cast<void*>(extension.get()), recordNameAndValue, &gauges);
  EXPECT_EQ(gauges, NameValueMap(expected_gauges.begin(), expected_gauges.end()));
}

// A module may iterate again from an iteration callback. The nested iteration serializes names into
// its own buffer, leaving the outer callback's name intact.
TEST_F(BootstrapAbiImplTest, NestedIterationKeepsOuterName) {
  const std::string long_name(200, 'x');
  context_.store_.counterFromString("a");
  context_.store_.counterFromString(long_name);
  auto extension = newNoOpExtension(context_.store_);

  struct Iteration {
    void* extension;
    std::vector<std::string> names_before_nested;
    std::vector<std::string> names_after_nested;
    NameValueMap nested;
  } iteration{static_cast<void*>(extension.get()), {}, {}, {}};
  auto outer = [](envoy_dynamic_module_type_envoy_buffer name, uint64_t,
                  void* user_data) -> envoy_dynamic_module_type_stats_iteration_action {
    auto* iteration = static_cast<Iteration*>(user_data);
    iteration->names_before_nested.emplace_back(name.ptr, name.length);
    envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
        iteration->extension, recordNameAndValue, &iteration->nested);
    iteration->names_after_nested.emplace_back(name.ptr, name.length);
    return envoy_dynamic_module_type_stats_iteration_action_Continue;
  };
  envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
      static_cast<void*>(extension.get()), outer, &iteration);

  EXPECT_THAT(iteration.names_before_nested, testing::UnorderedElementsAre("a", long_name));
  EXPECT_EQ(iteration.names_before_nested, iteration.names_after_nested);
  EXPECT_THAT(iteration.nested,
              testing::ElementsAre(testing::Pair("a", 0U), testing::Pair(long_name, 0U)));
}

// Iteration reads each value when it visits the stat, so it reports a change that an earlier
// callback made.
TEST_F(BootstrapAbiImplTest, IterateReadsValuesWhenVisited) {
  Stats::Counter& counter_one = context_.store_.counterFromString("counter.one");
  Stats::Counter& counter_two = context_.store_.counterFromString("counter.two");
  Stats::Gauge& gauge_one =
      context_.store_.gaugeFromString("gauge.one", Stats::Gauge::ImportMode::Accumulate);
  Stats::Gauge& gauge_two =
      context_.store_.gaugeFromString("gauge.two", Stats::Gauge::ImportMode::Accumulate);
  auto extension = newNoOpExtension(context_.store_);

  // Each callback records the value it is given, then adds 10 to every counter and gauge.
  struct Iteration {
    std::vector<Stats::Counter*> counters;
    std::vector<Stats::Gauge*> gauges;
    std::vector<uint64_t> values;
  } iteration{{&counter_one, &counter_two}, {&gauge_one, &gauge_two}, {}};
  auto add_to_all = [](envoy_dynamic_module_type_envoy_buffer, uint64_t value,
                       void* user_data) -> envoy_dynamic_module_type_stats_iteration_action {
    auto* iteration = static_cast<Iteration*>(user_data);
    iteration->values.push_back(value);
    for (Stats::Counter* counter : iteration->counters) {
      counter->add(10);
    }
    for (Stats::Gauge* gauge : iteration->gauges) {
      gauge->add(10);
    }
    return envoy_dynamic_module_type_stats_iteration_action_Continue;
  };

  envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
      static_cast<void*>(extension.get()), add_to_all, &iteration);
  // The second counter visited has the 10 that the first callback added.
  EXPECT_THAT(iteration.values, testing::ElementsAre(0U, 10U));

  iteration.values.clear();
  envoy_dynamic_module_callback_bootstrap_extension_iterate_gauges(
      static_cast<void*>(extension.get()), add_to_all, &iteration);
  // The two counter callbacks added 20 to each gauge, and the first gauge callback 10 more.
  EXPECT_THAT(iteration.values, testing::ElementsAre(20U, 30U));
}

// A module may iterate on any thread. Off the main thread, each snapshot reference that is not the
// last one to its stat is dropped right away; only the last references, to stats whose scopes were
// removed during the iteration, are released on the main thread. The store holds these stats, so
// nothing is posted to the main thread, however many iterations run.
TEST_F(BootstrapAbiImplTest, IterateOffMainThreadDropsSnapshotReferences) {
  Stats::Counter& counter = context_.store_.counterFromString("counter.one");
  Stats::Gauge& gauge =
      context_.store_.gaugeFromString("gauge.one", Stats::Gauge::ImportMode::Accumulate);
  auto extension = newNoOpExtension(context_.store_);

  const uint32_t counter_refs = counter.use_count();
  const uint32_t gauge_refs = gauge.use_count();
  EXPECT_CALL(dispatcher_, post(_)).Times(0);
  auto count = [](envoy_dynamic_module_type_envoy_buffer, uint64_t,
                  void* user_data) -> envoy_dynamic_module_type_stats_iteration_action {
    ++*static_cast<int*>(user_data);
    return envoy_dynamic_module_type_stats_iteration_action_Continue;
  };
  int counters_seen = 0;
  int gauges_seen = 0;
  std::thread thread([&]() {
    for (int i = 0; i < 2; ++i) {
      envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
          static_cast<void*>(extension.get()), count, &counters_seen);
      envoy_dynamic_module_callback_bootstrap_extension_iterate_gauges(
          static_cast<void*>(extension.get()), count, &gauges_seen);
    }
  });
  thread.join();
  EXPECT_EQ(2, counters_seen);
  EXPECT_EQ(2, gauges_seen);
  EXPECT_EQ(counter_refs, counter.use_count());
  EXPECT_EQ(gauge_refs, gauge.use_count());
}

// With a real store, removing a scope while a module iterates off the main thread leaves the
// iteration holding the last reference to the scope's counter and gauge. Releasing the iteration's
// snapshot posts each last reference to the main thread, which keeps it alive until the main thread
// runs the post.
TEST_F(BootstrapAbiImplTest, IterateOffMainThreadPostsLastReferences) {
  Stats::SymbolTableImpl symbol_table;
  Stats::Allocator alloc(symbol_table);
  Stats::ThreadLocalStoreImpl store(alloc);
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_main");
  store.rootScope()->counterFromString("root.counter");
  store.rootScope()->gaugeFromString("root.gauge", Stats::Gauge::ImportMode::Accumulate);
  Stats::ScopeSharedPtr counter_scope = store.createScope("scope.");
  counter_scope->counterFromString("counter");
  Stats::ScopeSharedPtr gauge_scope = store.createScope("gscope.");
  gauge_scope->gaugeFromString("gauge", Stats::Gauge::ImportMode::Accumulate);
  auto extension = newNoOpExtension(store, *dispatcher);
  auto counter_names = [&store]() {
    std::vector<std::string> names;
    store.forEachCounter(nullptr,
                         [&names](Stats::Counter& counter) { names.push_back(counter.name()); });
    return names;
  };
  auto gauge_names = [&store]() {
    std::vector<std::string> names;
    store.forEachGauge(nullptr, [&names](Stats::Gauge& gauge) { names.push_back(gauge.name()); });
    return names;
  };
  ASSERT_THAT(counter_names(), testing::UnorderedElementsAre("root.counter", "scope.counter"));
  ASSERT_THAT(gauge_names(), testing::UnorderedElementsAre("root.gauge", "gscope.gauge"));

  struct Iteration {
    absl::Notification first_seen;
    absl::Notification scope_removed;
    size_t seen = 0;
  };
  auto on_stat = [](envoy_dynamic_module_type_envoy_buffer, uint64_t,
                    void* user_data) -> envoy_dynamic_module_type_stats_iteration_action {
    auto* iteration = static_cast<Iteration*>(user_data);
    if (iteration->seen++ == 0) {
      iteration->first_seen.Notify();
      iteration->scope_removed.WaitForNotification();
    }
    return envoy_dynamic_module_type_stats_iteration_action_Continue;
  };

  {
    Iteration iteration;
    std::thread thread([&]() {
      envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
          static_cast<void*>(extension.get()), on_stat, &iteration);
    });
    iteration.first_seen.WaitForNotification();
    counter_scope.reset();
    iteration.scope_removed.Notify();
    thread.join();

    EXPECT_EQ(2, iteration.seen);
    EXPECT_THAT(counter_names(), testing::UnorderedElementsAre("root.counter", "scope.counter"));
    dispatcher->run(Event::Dispatcher::RunType::NonBlock);
    EXPECT_THAT(counter_names(), testing::ElementsAre("root.counter"));
  }

  {
    Iteration iteration;
    std::thread thread([&]() {
      envoy_dynamic_module_callback_bootstrap_extension_iterate_gauges(
          static_cast<void*>(extension.get()), on_stat, &iteration);
    });
    iteration.first_seen.WaitForNotification();
    gauge_scope.reset();
    iteration.scope_removed.Notify();
    thread.join();

    EXPECT_EQ(2, iteration.seen);
    EXPECT_THAT(gauge_names(), testing::UnorderedElementsAre("root.gauge", "gscope.gauge"));
    dispatcher->run(Event::Dispatcher::RunType::NonBlock);
    EXPECT_THAT(gauge_names(), testing::ElementsAre("root.gauge"));
  }
}

// When Envoy runs embedded with its `MainThread` on a spawned thread, the process's initial OS
// thread is NOT Envoy's main thread even though `TestThread::isTestThread()` returns true there.
// Iterating from the initial thread must still post last references to Envoy's main dispatcher.
TEST_F(BootstrapAbiImplTest, IterateFromInitialThreadWhileMainThreadIsSpawned) {
  Stats::SymbolTableImpl symbol_table;
  Stats::Allocator alloc(symbol_table);
  Stats::ThreadLocalStoreImpl store(alloc);
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_main");
  store.rootScope()->counterFromString("root.counter");
  Stats::ScopeSharedPtr scope = store.createScope("scope.");
  scope->counterFromString("counter");
  auto extension = newNoOpExtension(store, *dispatcher);
  auto counter_names = [&store]() {
    std::vector<std::string> names;
    store.forEachCounter(nullptr,
                         [&names](Stats::Counter& counter) { names.push_back(counter.name()); });
    return names;
  };

  absl::Notification main_thread_ready;
  absl::Notification test_done;
  std::thread envoy_main_thread([&]() {
    Thread::MainThread main_thread;
    main_thread_ready.Notify();
    test_done.WaitForNotification();
  });
  main_thread_ready.WaitForNotification();

  ASSERT_TRUE(Thread::MainThread::isMainThreadActive());
  ASSERT_FALSE(Thread::MainThread::isMainThread());

  auto drop_scope_on_first =
      [](envoy_dynamic_module_type_envoy_buffer, uint64_t,
         void* user_data) -> envoy_dynamic_module_type_stats_iteration_action {
    auto* scope_ptr = static_cast<Stats::ScopeSharedPtr*>(user_data);
    scope_ptr->reset();
    return envoy_dynamic_module_type_stats_iteration_action_Continue;
  };
  envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
      static_cast<void*>(extension.get()), drop_scope_on_first, &scope);

  test_done.Notify();
  envoy_main_thread.join();

  EXPECT_THAT(counter_names(), testing::UnorderedElementsAre("root.counter", "scope.counter"));
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_THAT(counter_names(), testing::ElementsAre("root.counter"));
}

// With multiple embedded Envoy instances, `MainThread::isMainThread()` is true on any instance's
// main thread. Iterating an extension's stats must still hand off potentially last references to
// that extension's owning dispatcher rather than destroying them inline on the calling thread.
TEST_F(BootstrapAbiImplTest, IterateFromAnotherMainThreadPostsLastReferences) {
  Stats::SymbolTableImpl symbol_table;
  Stats::Allocator alloc(symbol_table);
  Stats::ThreadLocalStoreImpl store(alloc);
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_main");
  store.rootScope()->counterFromString("root.counter");
  Stats::ScopeSharedPtr scope = store.createScope("scope.");
  scope->counterFromString("counter");
  auto extension = newNoOpExtension(store, *dispatcher);
  auto counter_names = [&store]() {
    std::vector<std::string> names;
    store.forEachCounter(nullptr,
                         [&names](Stats::Counter& counter) { names.push_back(counter.name()); });
    return names;
  };

  Thread::MainThread other_instance_main_thread;
  ASSERT_TRUE(Thread::MainThread::isMainThread());

  auto drop_scope_on_first =
      [](envoy_dynamic_module_type_envoy_buffer, uint64_t,
         void* user_data) -> envoy_dynamic_module_type_stats_iteration_action {
    auto* scope_ptr = static_cast<Stats::ScopeSharedPtr*>(user_data);
    scope_ptr->reset();
    return envoy_dynamic_module_type_stats_iteration_action_Continue;
  };
  envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
      static_cast<void*>(extension.get()), drop_scope_on_first, &scope);

  EXPECT_THAT(counter_names(), testing::UnorderedElementsAre("root.counter", "scope.counter"));
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_THAT(counter_names(), testing::ElementsAre("root.counter"));
}

// -----------------------------------------------------------------------------
// Stats Definition and Update Tests
// -----------------------------------------------------------------------------

// Test defining and incrementing a counter without labels.
TEST_F(BootstrapAbiImplTest, DefineAndIncrementCounter) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  unfreezeStatCreation(*config.value());

  // Define a counter without labels.
  size_t counter_id = 0;
  envoy_dynamic_module_type_module_buffer name = {"my_counter", 10};
  auto result = envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
      config.value()->thisAsVoidPtr(), name, nullptr, 0, &counter_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(counter_id, 1u);

  // Increment the counter.
  result = envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
      config.value()->thisAsVoidPtr(), counter_id, nullptr, 0, 5);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  // Increment again.
  result = envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
      config.value()->thisAsVoidPtr(), counter_id, nullptr, 0, 3);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  // Verify the counter was defined and is accessible.
  EXPECT_TRUE(config.value()->metrics().getCounterById(counter_id).has_value());
  EXPECT_FALSE(config.value()->metrics().getCounterById(counter_id + 1).has_value());
}

// Test incrementing a counter with an invalid ID.
TEST_F(BootstrapAbiImplTest, IncrementCounterInvalidId) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Try to increment a counter with an invalid ID.
  auto result = envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
      config.value()->thisAsVoidPtr(), 999, nullptr, 0, 1);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_MetricNotFound);
}

// Test defining and manipulating a gauge without labels.
TEST_F(BootstrapAbiImplTest, DefineAndManipulateGauge) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  unfreezeStatCreation(*config.value());

  // Define a gauge without labels.
  size_t gauge_id = 0;
  envoy_dynamic_module_type_module_buffer name = {"my_gauge", 8};
  auto result = envoy_dynamic_module_callback_bootstrap_extension_config_define_gauge(
      config.value()->thisAsVoidPtr(), name, nullptr, 0, &gauge_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(gauge_id, 1u);

  // Set the gauge.
  result = envoy_dynamic_module_callback_bootstrap_extension_config_set_gauge(
      config.value()->thisAsVoidPtr(), gauge_id, nullptr, 0, 100);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  // Increment the gauge.
  result = envoy_dynamic_module_callback_bootstrap_extension_config_increment_gauge(
      config.value()->thisAsVoidPtr(), gauge_id, nullptr, 0, 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  // Decrement the gauge.
  result = envoy_dynamic_module_callback_bootstrap_extension_config_decrement_gauge(
      config.value()->thisAsVoidPtr(), gauge_id, nullptr, 0, 30);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  // Verify the gauge was defined and is accessible.
  EXPECT_TRUE(config.value()->metrics().getGaugeById(gauge_id).has_value());
  EXPECT_FALSE(config.value()->metrics().getGaugeById(gauge_id + 1).has_value());
}

// Test gauge operations with an invalid ID.
TEST_F(BootstrapAbiImplTest, GaugeOperationsInvalidId) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Try to set, increment, and decrement a gauge with an invalid ID.
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_set_gauge(
                config.value()->thisAsVoidPtr(), 999, nullptr, 0, 1),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_increment_gauge(
                config.value()->thisAsVoidPtr(), 999, nullptr, 0, 1),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_decrement_gauge(
                config.value()->thisAsVoidPtr(), 999, nullptr, 0, 1),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
}

// Test defining and recording a histogram value without labels.
TEST_F(BootstrapAbiImplTest, DefineAndRecordHistogram) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  unfreezeStatCreation(*config.value());

  // Define a histogram without labels.
  size_t histogram_id = 0;
  envoy_dynamic_module_type_module_buffer name = {"my_histogram", 12};
  auto result = envoy_dynamic_module_callback_bootstrap_extension_config_define_histogram(
      config.value()->thisAsVoidPtr(), name, nullptr, 0, &histogram_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(histogram_id, 1u);

  // Record a value.
  result = envoy_dynamic_module_callback_bootstrap_extension_config_record_histogram_value(
      config.value()->thisAsVoidPtr(), histogram_id, nullptr, 0, 42);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  // Record another value.
  result = envoy_dynamic_module_callback_bootstrap_extension_config_record_histogram_value(
      config.value()->thisAsVoidPtr(), histogram_id, nullptr, 0, 100);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
}

// Test recording a histogram value with an invalid ID.
TEST_F(BootstrapAbiImplTest, RecordHistogramInvalidId) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Try to record a histogram value with an invalid ID.
  auto result = envoy_dynamic_module_callback_bootstrap_extension_config_record_histogram_value(
      config.value()->thisAsVoidPtr(), 999, nullptr, 0, 42);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_MetricNotFound);
}

// Test defining multiple metrics with sequential IDs.
TEST_F(BootstrapAbiImplTest, DefineMultipleMetrics) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  unfreezeStatCreation(*config.value());

  // Define multiple counters.
  size_t counter_id_0 = 0;
  size_t counter_id_1 = 0;
  envoy_dynamic_module_type_module_buffer name_0 = {"counter_a", 9};
  envoy_dynamic_module_type_module_buffer name_1 = {"counter_b", 9};
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
                config.value()->thisAsVoidPtr(), name_0, nullptr, 0, &counter_id_0),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
                config.value()->thisAsVoidPtr(), name_1, nullptr, 0, &counter_id_1),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(counter_id_0, 1u);
  EXPECT_EQ(counter_id_1, 2u);

  // Define multiple gauges.
  size_t gauge_id_0 = 0;
  size_t gauge_id_1 = 0;
  envoy_dynamic_module_type_module_buffer gauge_name_0 = {"gauge_a", 7};
  envoy_dynamic_module_type_module_buffer gauge_name_1 = {"gauge_b", 7};
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_define_gauge(
                config.value()->thisAsVoidPtr(), gauge_name_0, nullptr, 0, &gauge_id_0),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_define_gauge(
                config.value()->thisAsVoidPtr(), gauge_name_1, nullptr, 0, &gauge_id_1),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(gauge_id_0, 3u);
  EXPECT_EQ(gauge_id_1, 4u);

  // Increment each counter independently.
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
                config.value()->thisAsVoidPtr(), counter_id_0, nullptr, 0, 10),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
                config.value()->thisAsVoidPtr(), counter_id_1, nullptr, 0, 20),
            envoy_dynamic_module_type_metrics_result_Success);

  // Verify all counters and gauges are accessible by their IDs.
  EXPECT_TRUE(config.value()->metrics().getCounterById(counter_id_0).has_value());
  EXPECT_TRUE(config.value()->metrics().getCounterById(counter_id_1).has_value());
  EXPECT_TRUE(config.value()->metrics().getGaugeById(gauge_id_0).has_value());
  EXPECT_TRUE(config.value()->metrics().getGaugeById(gauge_id_1).has_value());
}

// -----------------------------------------------------------------------------
// Stats Definition and Update Tests (with labels / vec variants)
// -----------------------------------------------------------------------------

// Test defining and incrementing a counter vec with labels.
TEST_F(BootstrapAbiImplTest, DefineAndIncrementCounterVec) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  unfreezeStatCreation(*config.value());

  // Define a counter vec with labels.
  size_t counter_vec_id = 0;
  envoy_dynamic_module_type_module_buffer name = {"my_counter_vec", 14};
  envoy_dynamic_module_type_module_buffer label_names[] = {{"method", 6}, {"status", 6}};
  auto result = envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
      config.value()->thisAsVoidPtr(), name, label_names, 2, &counter_vec_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(counter_vec_id, 1u);

  // Increment the counter vec with matching labels.
  envoy_dynamic_module_type_module_buffer label_values[] = {{"GET", 3}, {"200", 3}};
  result = envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
      config.value()->thisAsVoidPtr(), counter_vec_id, label_values, 2, 5);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  // Verify the counter vec was defined and is accessible.
  EXPECT_TRUE(config.value()->metrics().getCounterVecById(counter_vec_id).has_value());
  EXPECT_FALSE(config.value()->metrics().getCounterVecById(counter_vec_id + 1).has_value());
}

// Test incrementing a counter vec with mismatched label count.
TEST_F(BootstrapAbiImplTest, IncrementCounterVecInvalidLabels) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  unfreezeStatCreation(*config.value());

  // Define a counter vec with 2 labels.
  size_t counter_vec_id = 0;
  envoy_dynamic_module_type_module_buffer name = {"my_counter_vec", 14};
  envoy_dynamic_module_type_module_buffer label_names[] = {{"method", 6}, {"status", 6}};
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
                config.value()->thisAsVoidPtr(), name, label_names, 2, &counter_vec_id),
            envoy_dynamic_module_type_metrics_result_Success);

  // Try to increment with only 1 label value (mismatched).
  envoy_dynamic_module_type_module_buffer label_values[] = {{"GET", 3}};
  auto result = envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
      config.value()->thisAsVoidPtr(), counter_vec_id, label_values, 1, 5);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_InvalidLabels);
}

// Test defining and manipulating a gauge vec with labels.
TEST_F(BootstrapAbiImplTest, DefineAndManipulateGaugeVec) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  unfreezeStatCreation(*config.value());

  // Define a gauge vec with labels.
  size_t gauge_vec_id = 0;
  envoy_dynamic_module_type_module_buffer name = {"my_gauge_vec", 12};
  envoy_dynamic_module_type_module_buffer label_names[] = {{"host", 4}};
  auto result = envoy_dynamic_module_callback_bootstrap_extension_config_define_gauge(
      config.value()->thisAsVoidPtr(), name, label_names, 1, &gauge_vec_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(gauge_vec_id, 1u);

  // Set, increment, and decrement the gauge vec with matching labels.
  envoy_dynamic_module_type_module_buffer label_values[] = {{"upstream_a", 10}};
  result = envoy_dynamic_module_callback_bootstrap_extension_config_set_gauge(
      config.value()->thisAsVoidPtr(), gauge_vec_id, label_values, 1, 100);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  result = envoy_dynamic_module_callback_bootstrap_extension_config_increment_gauge(
      config.value()->thisAsVoidPtr(), gauge_vec_id, label_values, 1, 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  result = envoy_dynamic_module_callback_bootstrap_extension_config_decrement_gauge(
      config.value()->thisAsVoidPtr(), gauge_vec_id, label_values, 1, 5);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  // Verify the gauge vec was defined and is accessible.
  EXPECT_TRUE(config.value()->metrics().getGaugeVecById(gauge_vec_id).has_value());
}

// Test defining and recording a histogram vec with labels.
TEST_F(BootstrapAbiImplTest, DefineAndRecordHistogramVec) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  unfreezeStatCreation(*config.value());

  // Define a histogram vec with labels.
  size_t histogram_vec_id = 0;
  envoy_dynamic_module_type_module_buffer name = {"my_histogram_vec", 16};
  envoy_dynamic_module_type_module_buffer label_names[] = {{"endpoint", 8}};
  auto result = envoy_dynamic_module_callback_bootstrap_extension_config_define_histogram(
      config.value()->thisAsVoidPtr(), name, label_names, 1, &histogram_vec_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(histogram_vec_id, 1u);

  // Record values with matching labels.
  envoy_dynamic_module_type_module_buffer label_values[] = {{"svc_a", 5}};
  result = envoy_dynamic_module_callback_bootstrap_extension_config_record_histogram_value(
      config.value()->thisAsVoidPtr(), histogram_vec_id, label_values, 1, 42);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  // Verify the histogram vec was defined and is accessible.
  EXPECT_TRUE(config.value()->metrics().getHistogramVecById(histogram_vec_id).has_value());
}

// Test vec metric operations with an invalid vec ID and mismatched label count.
// This covers the vec code paths for all metric types.
TEST_F(BootstrapAbiImplTest, VecMetricsInvalidIdAndLabels) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  unfreezeStatCreation(*config.value());

  // Define vec metrics with a single label each.
  size_t counter_vec_id = 0;
  size_t gauge_vec_id = 0;
  size_t histogram_vec_id = 0;
  envoy_dynamic_module_type_module_buffer counter_name = {"cv", 2};
  envoy_dynamic_module_type_module_buffer gauge_name = {"gv", 2};
  envoy_dynamic_module_type_module_buffer histogram_name = {"hv", 2};
  envoy_dynamic_module_type_module_buffer label_names[] = {{"lbl", 3}};
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
                config.value()->thisAsVoidPtr(), counter_name, label_names, 1, &counter_vec_id),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_define_gauge(
                config.value()->thisAsVoidPtr(), gauge_name, label_names, 1, &gauge_vec_id),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_define_histogram(
                config.value()->thisAsVoidPtr(), histogram_name, label_names, 1, &histogram_vec_id),
            envoy_dynamic_module_type_metrics_result_Success);

  // Use a valid label value for MetricNotFound tests.
  envoy_dynamic_module_type_module_buffer one_label[] = {{"val", 3}};
  size_t invalid_id = 999;

  // Test MetricNotFound for all vec update operations with an invalid vec ID.
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
                config.value()->thisAsVoidPtr(), invalid_id, one_label, 1, 1),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_set_gauge(
                config.value()->thisAsVoidPtr(), invalid_id, one_label, 1, 1),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_increment_gauge(
                config.value()->thisAsVoidPtr(), invalid_id, one_label, 1, 1),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_decrement_gauge(
                config.value()->thisAsVoidPtr(), invalid_id, one_label, 1, 1),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_record_histogram_value(
                config.value()->thisAsVoidPtr(), invalid_id, one_label, 1, 1),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);

  // Use two label values to trigger InvalidLabels (defined with 1 label, passing 2).
  envoy_dynamic_module_type_module_buffer two_labels[] = {{"a", 1}, {"b", 1}};

  // Test InvalidLabels for all vec update operations with mismatched label count.
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
                config.value()->thisAsVoidPtr(), counter_vec_id, two_labels, 2, 1),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_set_gauge(
                config.value()->thisAsVoidPtr(), gauge_vec_id, two_labels, 2, 1),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_increment_gauge(
                config.value()->thisAsVoidPtr(), gauge_vec_id, two_labels, 2, 1),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_decrement_gauge(
                config.value()->thisAsVoidPtr(), gauge_vec_id, two_labels, 2, 1),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);
  EXPECT_EQ(envoy_dynamic_module_callback_bootstrap_extension_config_record_histogram_value(
                config.value()->thisAsVoidPtr(), histogram_vec_id, two_labels, 2, 1),
            envoy_dynamic_module_type_metrics_result_InvalidLabels);
}

// -----------------------------------------------------------------------------
// Timer Tests
// -----------------------------------------------------------------------------

// Test that a timer can be created, enabled, checked, disabled, and deleted.
TEST_F(BootstrapAbiImplTest, TimerLifecycle) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  // The MockDispatcher's createTimer_ returns a NiceMock<MockTimer> by default.
  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Create a timer via the ABI callback.
  auto* timer_ptr =
      envoy_dynamic_module_callback_bootstrap_extension_timer_new(config.value()->thisAsVoidPtr());
  EXPECT_NE(timer_ptr, nullptr);

  // The timer should not be enabled initially.
  EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_timer_enabled(timer_ptr));

  // Enable the timer with a 100ms delay.
  envoy_dynamic_module_callback_bootstrap_extension_timer_enable(timer_ptr, 100);
  EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_timer_enabled(timer_ptr));

  // Disable the timer.
  envoy_dynamic_module_callback_bootstrap_extension_timer_disable(timer_ptr);
  EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_timer_enabled(timer_ptr));

  // Delete the timer via the ABI callback.
  envoy_dynamic_module_callback_bootstrap_extension_timer_delete(timer_ptr);
}

// Test that the timer fires and invokes the on_timer_fired event hook.
TEST_F(BootstrapAbiImplTest, TimerFired) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  // Use MockTimer to capture the timer callback.
  Event::MockTimer* mock_timer = new Event::MockTimer(&dispatcher_);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Create a timer via the ABI callback. This will use the MockTimer we set up.
  auto* timer_ptr =
      envoy_dynamic_module_callback_bootstrap_extension_timer_new(config.value()->thisAsVoidPtr());
  EXPECT_NE(timer_ptr, nullptr);

  // Enable the timer.
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(50), _));
  envoy_dynamic_module_callback_bootstrap_extension_timer_enable(timer_ptr, 50);

  // Invoke the timer callback (simulating timer firing).
  mock_timer->invokeCallback();

  // Clean up.
  envoy_dynamic_module_callback_bootstrap_extension_timer_delete(timer_ptr);
}

// Verifies that `bootstrap_extension_timer_delete` is a safe no-op when called off the main
// thread. The guard short-circuits before any pointer dereference, so passing a null timer is
// safe here.
TEST_F(BootstrapAbiImplTest, TimerDeleteOffMainThreadFailsClosed) {
  EXPECT_ENVOY_BUG(
      {
        std::thread t(
            [] { envoy_dynamic_module_callback_bootstrap_extension_timer_delete(nullptr); });
        t.join();
      },
      "envoy_dynamic_module_callback_bootstrap_extension_timer_delete must be called on the main "
      "thread");
}

// Test that the timer callback safely handles a destroyed config via weak_ptr.
TEST_F(BootstrapAbiImplTest, TimerFiredAfterConfigDestroyed) {
  Event::TimerCb captured_timer_cb;

  // Use a raw pointer so we can control when the config is destroyed.
  void* timer_ptr = nullptr;

  {
    auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
        testDataDir() + "/libbootstrap_no_op.so", false);
    ASSERT_OK(dynamic_module);

    // Capture the timer callback from createTimer.
    EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce([&](Event::TimerCb cb) {
      captured_timer_cb = std::move(cb);
      return new testing::NiceMock<Event::MockTimer>();
    });

    auto config = newDynamicModuleBootstrapExtensionConfig(
        "test", "config", DefaultMetricsNamespace, std::move(dynamic_module.value()), dispatcher_,
        context_, context_.store_);
    ASSERT_OK(config);
    // Create a timer via the ABI callback.
    timer_ptr = envoy_dynamic_module_callback_bootstrap_extension_timer_new(
        config.value()->thisAsVoidPtr());
    EXPECT_NE(timer_ptr, nullptr);

    // Config goes out of scope here and is destroyed.
  }

  // Execute the captured timer callback after config is destroyed.
  // This should not crash - the weak_ptr should be expired.
  ASSERT_NE(captured_timer_cb, nullptr);
  captured_timer_cb();

  // Clean up the timer.
  envoy_dynamic_module_callback_bootstrap_extension_timer_delete(timer_ptr);
}

// -----------------------------------------------------------------------------
// File Watcher Tests
// -----------------------------------------------------------------------------

// Test that add_watch creates a watcher and succeeds.
TEST_F(BootstrapAbiImplTest, FileWatcherAddWatch) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  // Set up MockWatcher to be returned by createFilesystemWatcher.
  auto* mock_watcher = new testing::NiceMock<Filesystem::MockWatcher>();
  EXPECT_CALL(dispatcher_, createFilesystemWatcher_()).WillOnce(testing::Return(mock_watcher));
  EXPECT_CALL(*mock_watcher, addWatch(_, _, _)).WillOnce(testing::Return(absl::OkStatus()));

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Add a watch for a specific path and events.
  envoy_dynamic_module_type_module_buffer path_buf = {"/tmp/test_file", 14};
  bool added = envoy_dynamic_module_callback_bootstrap_extension_file_watcher_add_watch(
      config.value()->thisAsVoidPtr(), path_buf, 0x3);
  EXPECT_TRUE(added);
}

// Test that the watcher callback invokes the on_file_changed event hook.
TEST_F(BootstrapAbiImplTest, FileWatcherFired) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  // Capture the watcher callback from addWatch.
  Filesystem::Watcher::OnChangedCb captured_cb;
  auto* mock_watcher = new testing::NiceMock<Filesystem::MockWatcher>();
  EXPECT_CALL(dispatcher_, createFilesystemWatcher_()).WillOnce(testing::Return(mock_watcher));
  EXPECT_CALL(*mock_watcher, addWatch(_, _, _))
      .WillOnce(
          [&](absl::string_view, uint32_t, Filesystem::Watcher::OnChangedCb cb) -> absl::Status {
            captured_cb = std::move(cb);
            return absl::OkStatus();
          });

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Add a watch to capture the callback.
  envoy_dynamic_module_type_module_buffer path_buf = {"/tmp/test_file", 14};
  bool added = envoy_dynamic_module_callback_bootstrap_extension_file_watcher_add_watch(
      config.value()->thisAsVoidPtr(), path_buf, 0x3);
  EXPECT_TRUE(added);

  // Invoke the captured callback (simulating file change with Modified event).
  ASSERT_NE(captured_cb, nullptr);
  EXPECT_OK(captured_cb(0x2));
}

// Test that the watcher callback safely handles a destroyed config via weak_ptr.
TEST_F(BootstrapAbiImplTest, FileWatcherFiredAfterConfigDestroyed) {
  Filesystem::Watcher::OnChangedCb captured_cb;

  {
    auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
        testDataDir() + "/libbootstrap_no_op.so", false);
    ASSERT_OK(dynamic_module);

    // Capture the watcher callback from addWatch.
    EXPECT_CALL(dispatcher_, createFilesystemWatcher_()).WillOnce([&]() -> Filesystem::Watcher* {
      auto* mock_watcher = new testing::NiceMock<Filesystem::MockWatcher>();
      EXPECT_CALL(*mock_watcher, addWatch(_, _, _))
          .WillOnce([&](absl::string_view, uint32_t,
                        Filesystem::Watcher::OnChangedCb cb) -> absl::Status {
            captured_cb = std::move(cb);
            return absl::OkStatus();
          });
      return mock_watcher;
    });

    auto config = newDynamicModuleBootstrapExtensionConfig(
        "test", "config", DefaultMetricsNamespace, std::move(dynamic_module.value()), dispatcher_,
        context_, context_.store_);
    ASSERT_OK(config);
    // Add a watch to capture the callback.
    envoy_dynamic_module_type_module_buffer path_buf = {"/tmp/test_file", 14};
    bool added = envoy_dynamic_module_callback_bootstrap_extension_file_watcher_add_watch(
        config.value()->thisAsVoidPtr(), path_buf, 0x3);
    EXPECT_TRUE(added);

    // Config goes out of scope here and is destroyed.
  }

  // Execute the captured watcher callback after config is destroyed.
  // This should not crash - the weak_ptr should be expired.
  ASSERT_NE(captured_cb, nullptr);
  EXPECT_OK(captured_cb(0x2));
}

// Test that file_watcher_add_watch returns false when addWatch fails.
TEST_F(BootstrapAbiImplTest, FileWatcherAddWatchFails) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  // Set up MockWatcher where addWatch returns an error.
  auto* mock_watcher = new testing::NiceMock<Filesystem::MockWatcher>();
  EXPECT_CALL(dispatcher_, createFilesystemWatcher_()).WillOnce(testing::Return(mock_watcher));
  EXPECT_CALL(*mock_watcher, addWatch(_, _, _))
      .WillOnce(testing::Return(absl::InvalidArgumentError("watch failed")));

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Add a watch - should fail and return false.
  envoy_dynamic_module_type_module_buffer path_buf = {"/tmp/test_file", 14};
  bool added = envoy_dynamic_module_callback_bootstrap_extension_file_watcher_add_watch(
      config.value()->thisAsVoidPtr(), path_buf, 0x3);
  EXPECT_FALSE(added);
}

// -----------------------------------------------------------------------------
// Admin Handler Tests
// -----------------------------------------------------------------------------

// Test that registering an admin handler succeeds when admin is available.
TEST_F(BootstrapAbiImplTest, RegisterAdminHandler) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Expect the admin handler to be registered.
  EXPECT_CALL(context_.admin_, addHandler("/test_prefix", "Test help text", _, true, false, _))
      .WillOnce(testing::Return(true));

  envoy_dynamic_module_type_module_buffer path_prefix = {"/test_prefix", 12};
  envoy_dynamic_module_type_module_buffer help_text = {"Test help text", 14};
  bool result = envoy_dynamic_module_callback_bootstrap_extension_register_admin_handler(
      config.value()->thisAsVoidPtr(), path_prefix, help_text, true, false);
  EXPECT_TRUE(result);
}

// Test that registering an admin handler fails when addHandler returns false.
TEST_F(BootstrapAbiImplTest, RegisterAdminHandlerFails) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Expect the admin handler registration to fail.
  EXPECT_CALL(context_.admin_, addHandler("/duplicate", "Duplicate handler", _, false, true, _))
      .WillOnce(testing::Return(false));

  envoy_dynamic_module_type_module_buffer path_prefix = {"/duplicate", 10};
  envoy_dynamic_module_type_module_buffer help_text = {"Duplicate handler", 17};
  bool result = envoy_dynamic_module_callback_bootstrap_extension_register_admin_handler(
      config.value()->thisAsVoidPtr(), path_prefix, help_text, false, true);
  EXPECT_FALSE(result);
}

// Test that registering an admin handler fails when admin is not available.
TEST_F(BootstrapAbiImplTest, RegisterAdminHandlerNoAdmin) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  // Override admin() to return nullopt.
  EXPECT_CALL(context_, admin()).WillRepeatedly(testing::Return(OptRef<Server::Admin>{}));

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  envoy_dynamic_module_type_module_buffer path_prefix = {"/no_admin", 9};
  envoy_dynamic_module_type_module_buffer help_text = {"No admin", 8};
  bool result = envoy_dynamic_module_callback_bootstrap_extension_register_admin_handler(
      config.value()->thisAsVoidPtr(), path_prefix, help_text, true, false);
  EXPECT_FALSE(result);
}

// Test that removing an admin handler succeeds.
TEST_F(BootstrapAbiImplTest, RemoveAdminHandler) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  EXPECT_CALL(context_.admin_, removeHandler("/test_prefix")).WillOnce(testing::Return(true));

  envoy_dynamic_module_type_module_buffer path_prefix = {"/test_prefix", 12};
  bool result = envoy_dynamic_module_callback_bootstrap_extension_remove_admin_handler(
      config.value()->thisAsVoidPtr(), path_prefix);
  EXPECT_TRUE(result);
}

// Test that removing an admin handler fails when handler is not found.
TEST_F(BootstrapAbiImplTest, RemoveAdminHandlerNotFound) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  EXPECT_CALL(context_.admin_, removeHandler("/nonexistent")).WillOnce(testing::Return(false));

  envoy_dynamic_module_type_module_buffer path_prefix = {"/nonexistent", 12};
  bool result = envoy_dynamic_module_callback_bootstrap_extension_remove_admin_handler(
      config.value()->thisAsVoidPtr(), path_prefix);
  EXPECT_FALSE(result);
}

// Test that removing an admin handler fails when admin is not available.
TEST_F(BootstrapAbiImplTest, RemoveAdminHandlerNoAdmin) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  // Override admin() to return nullopt.
  EXPECT_CALL(context_, admin()).WillRepeatedly(testing::Return(OptRef<Server::Admin>{}));

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  envoy_dynamic_module_type_module_buffer path_prefix = {"/no_admin", 9};
  bool result = envoy_dynamic_module_callback_bootstrap_extension_remove_admin_handler(
      config.value()->thisAsVoidPtr(), path_prefix);
  EXPECT_FALSE(result);
}

// Test that the admin handler callback invokes the module's on_admin_request event hook.
TEST_F(BootstrapAbiImplTest, AdminHandlerCallbackInvokesEventHook) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Capture the handler callback when addHandler is called.
  Server::Admin::HandlerCb captured_handler;
  EXPECT_CALL(context_.admin_, addHandler("/test_admin", "Test admin handler", _, true, false, _))
      .WillOnce([&](const std::string&, const std::string&, Server::Admin::HandlerCb cb, bool, bool,
                    const Server::Admin::ParamDescriptorVec&) -> bool {
        captured_handler = std::move(cb);
        return true;
      });

  envoy_dynamic_module_type_module_buffer path_prefix = {"/test_admin", 11};
  envoy_dynamic_module_type_module_buffer help_text = {"Test admin handler", 18};
  bool result = envoy_dynamic_module_callback_bootstrap_extension_register_admin_handler(
      config.value()->thisAsVoidPtr(), path_prefix, help_text, true, false);
  EXPECT_TRUE(result);
  EXPECT_NE(captured_handler, nullptr);

  // Invoke the captured handler to simulate an admin request.
  Http::TestResponseHeaderMapImpl response_headers;
  Buffer::OwnedImpl response_body;
  testing::NiceMock<Server::MockAdminStream> admin_stream;

  Http::TestRequestHeaderMapImpl request_headers;
  request_headers.setMethod("GET");
  request_headers.setPath("/test_admin?param=value");
  EXPECT_CALL(admin_stream, getRequestHeaders())
      .WillRepeatedly(testing::ReturnRef(request_headers));
  EXPECT_CALL(admin_stream, getRequestBody()).WillRepeatedly(testing::Return(nullptr));

  auto code = captured_handler(response_headers, response_body, admin_stream);

  // The no_op module's admin_request hook returns 200.
  EXPECT_EQ(code, Http::Code::OK);
}

// Test that an admin handler does not keep the configuration alive, since the admin server outlives
// the bootstrap extensions.
TEST_F(BootstrapAbiImplTest, AdminHandlerDoesNotKeepTheConfigAlive) {
  auto config = newOptionalHooksConfig();
  Server::Admin::HandlerCb captured_handler;
  EXPECT_CALL(context_.admin_, addHandler("/test_admin", "help", _, true, false, _))
      .WillOnce([&](const std::string&, const std::string&, Server::Admin::HandlerCb cb, bool, bool,
                    const Server::Admin::ParamDescriptorVec&) -> bool {
        captured_handler = std::move(cb);
        return true;
      });
  EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_register_admin_handler(
      config->thisAsVoidPtr(), {"/test_admin", 11}, {"help", 4}, true, false));

  std::weak_ptr<DynamicModuleBootstrapExtensionConfig> weak_config = config;
  config.reset();
  EXPECT_TRUE(weak_config.expired());
  Http::TestResponseHeaderMapImpl response_headers;
  Buffer::OwnedImpl response_body;
  testing::NiceMock<Server::MockAdminStream> admin_stream;
  EXPECT_EQ(Http::Code::NotFound, captured_handler(response_headers, response_body, admin_stream));
}

// Test that re-enabling the timer resets it.
TEST_F(BootstrapAbiImplTest, TimerReEnable) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  Event::MockTimer* mock_timer = new Event::MockTimer(&dispatcher_);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Create a timer via the ABI callback.
  auto* timer_ptr =
      envoy_dynamic_module_callback_bootstrap_extension_timer_new(config.value()->thisAsVoidPtr());
  EXPECT_NE(timer_ptr, nullptr);

  // Enable with 100ms.
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(100), _));
  envoy_dynamic_module_callback_bootstrap_extension_timer_enable(timer_ptr, 100);

  // Re-enable with 200ms - this should reset the timer.
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(200), _));
  envoy_dynamic_module_callback_bootstrap_extension_timer_enable(timer_ptr, 200);

  // Clean up.
  envoy_dynamic_module_callback_bootstrap_extension_timer_delete(timer_ptr);
}

TEST_F(BootstrapAbiImplTest, ExtensionConfigSubscriptionValidatesLifecycleAndReleasesOnShutdown) {
  auto config = newOptionalHooksConfig();
  const std::string source =
      R"({"config_source":{"ads":{},"resource_api_version":"V3"},"type_urls":["type.googleapis.com/test.Config"]})";
  const auto hook = [](auto, auto, auto, auto, auto, auto, bool, auto) { return true; };
  config->on_bootstrap_extension_ecds_update_ = hook;
  auto subscribe = [&]() {
    return envoy_dynamic_module_callback_bootstrap_extension_subscribe_ecds(
        config->thisAsVoidPtr(), {"test-config", 11}, {source.data(), source.size()});
  };
  EXPECT_CALL(
      context_.xds_manager_,
      subscribeToSingletonResource(_, _, _, _, testing::A<Config::SubscriptionCallbacks&>(), _, _))
      .Times(0);
  EXPECT_FALSE(subscribe());
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  config->on_bootstrap_extension_ecds_update_ = nullptr;
  EXPECT_FALSE(subscribe());
  config->on_bootstrap_extension_ecds_update_ = hook;
  ON_CALL(context_.options_, mode()).WillByDefault(testing::Return(Server::Mode::InitOnly));
  EXPECT_FALSE(subscribe());
  ON_CALL(context_.options_, mode()).WillByDefault(testing::Return(Server::Mode::Serve));
  EXPECT_FALSE(config->subscribeEcds("test-config", "invalid-json"));
  EXPECT_FALSE(config->subscribeEcds("test-config", R"({"unknown":true})"));
  EXPECT_FALSE(config->subscribeEcds("test-config", "{}"));
  EXPECT_FALSE(config->subscribeEcds(
      "test-config",
      R"({"config_source":{"ads":{},"resource_api_version":99},"type_urls":["test.Config"]})"));
  testing::Mock::VerifyAndClearExpectations(&context_.xds_manager_);
  EXPECT_CALL(context_.xds_manager_,
              subscribeToSingletonResource("test-config", _, _, _,
                                           testing::A<Config::SubscriptionCallbacks&>(), _, _))
      .WillOnce(testing::Return(absl::UnavailableError("subscription unavailable")))
      .WillOnce(testing::Throw(EnvoyException("invalid source")));
  EXPECT_FALSE(subscribe());
  EXPECT_FALSE(subscribe());
  struct TrackedSubscription : testing::StrictMock<Config::MockSubscription> {
    explicit TrackedSubscription(bool& destroyed) : destroyed_(destroyed) {}
    ~TrackedSubscription() override { destroyed_ = true; }
    bool& destroyed_;
  };
  bool destroyed = false;
  auto transport = std::make_unique<TrackedSubscription>(destroyed);
  EXPECT_CALL(*transport, start(testing::ElementsAre("test-config")));
  EXPECT_CALL(context_.xds_manager_,
              subscribeToSingletonResource("test-config", _, _, _,
                                           testing::A<Config::SubscriptionCallbacks&>(), _, _))
      .WillOnce([&](auto, auto, auto, auto&, auto&, auto, auto) -> Config::SubscriptionPtr {
        return std::move(transport);
      });
  EXPECT_CALL(context_, admin()).WillOnce(testing::Return(OptRef<Server::Admin>{}));
  EXPECT_TRUE(subscribe());
  testing::Mock::VerifyAndClearExpectations(&context_.xds_manager_);
  EXPECT_CALL(
      context_.xds_manager_,
      subscribeToSingletonResource(_, _, _, _, testing::A<Config::SubscriptionCallbacks&>(), _, _))
      .Times(0);
  EXPECT_FALSE(subscribe());
  EXPECT_FALSE(destroyed);
  config->onShutdown();
  EXPECT_TRUE(destroyed);
  EXPECT_FALSE(subscribe());
}

TEST_F(BootstrapAbiImplTest, EcdsStartFailureReleasesSubscriptionAndName) {
  auto config = newOptionalHooksConfig();
  EXPECT_CALL(context_, admin()).WillOnce(testing::Return(OptRef<Server::Admin>{}));
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  config->on_bootstrap_extension_ecds_update_ = [](auto, auto, auto, auto, auto, auto, bool, auto) {
    return true;
  };
  auto transport = std::make_unique<testing::StrictMock<Config::MockSubscription>>();
  EXPECT_CALL(*transport, start(testing::ElementsAre("test-config")))
      .WillOnce(testing::Throw(EnvoyException("ADS is not configured")));
  EXPECT_CALL(
      context_.xds_manager_,
      subscribeToSingletonResource(_, _, _, _, testing::A<Config::SubscriptionCallbacks&>(), _, _))
      .WillOnce(testing::Return(testing::ByMove(std::move(transport))));
  EXPECT_FALSE(config->subscribeEcds(
      "test-config",
      R"({"config_source":{"ads":{},"resource_api_version":"V3"},"type_urls":["test.Config"]})"));
  EXPECT_OK(Config::EcdsSubscriptionRegistry::get(context_.singletonManager())
                ->reserve("test-config", Config::EcdsSubscriptionRegistry::Sharing::Exclusive));
  EXPECT_CALL(
      context_.xds_manager_,
      subscribeToSingletonResource(_, _, _, _, testing::A<Config::SubscriptionCallbacks&>(), _, _))
      .WillOnce(testing::Return(absl::UnavailableError("subscription unavailable")));
  EXPECT_FALSE(config->subscribeEcds(
      "test-config",
      R"({"config_source":{"ads":{},"resource_api_version":"V3"},"type_urls":["test.Config"]})"));
}

TEST_F(BootstrapAbiImplTest, EcdsHookPreservesArgumentsAndRefusesSynchronousResubscribe) {
  struct Update {
    std::string name;
    std::string version;
    std::string type_url;
    envoy_dynamic_module_type_bootstrap_ecds_config_encoding encoding;
    bool has_config;
    std::string config;
  };
  std::vector<Update> updates;
  struct Hook {
    std::vector<Update>& updates;
  } hook{updates};
  auto config = newOptionalHooksConfig();
  EXPECT_CALL(context_, admin()).WillOnce(testing::Return(OptRef<Server::Admin>{}));
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  const auto original_module_config = config->in_module_config_;
  Cleanup restore_config([&] { config->in_module_config_ = original_module_config; });
  config->in_module_config_ = &hook;
  config->on_bootstrap_extension_ecds_update_ = [](auto envoy, auto module, auto name, auto version,
                                                   auto type_url, auto encoding, bool has_config,
                                                   auto payload) {
    auto& updates = static_cast<const Hook*>(module)->updates;
    updates.push_back({std::string(name.ptr, name.length), std::string(version.ptr, version.length),
                       std::string(type_url.ptr, type_url.length), encoding, has_config,
                       payload.length == 0 ? "" : std::string(payload.ptr, payload.length)});
    envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot = envoy;
    EXPECT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_NotAllowed,
              envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                  envoy, nullptr, 0, {nullptr, 0}, &snapshot));
    EXPECT_EQ(snapshot, nullptr);
    const std::string source =
        R"({"config_source":{"path":"unused.yaml"},"type_urls":["google.protobuf.StringValue"]})";
    EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_subscribe_ecds(
        envoy, {"test-config", 11}, {source.data(), source.size()}));
    return true;
  };
  Config::SubscriptionCallbacks* callbacks = nullptr;
  auto transport = std::make_unique<testing::StrictMock<Config::MockSubscription>>();
  EXPECT_CALL(*transport, start(testing::ElementsAre("test-config"))).WillOnce([&] {
    envoy::config::core::v3::TypedExtensionConfig resource;
    resource.set_name("test-config");
    Protobuf::StringValue payload;
    payload.set_value("enabled");
    MessageUtil::packFrom(*resource.mutable_typed_config(), payload);
    auto decoded = TestUtility::decodeResources({resource});
    EXPECT_OK(callbacks->onConfigUpdate(decoded.refvec_, "v1"));
  });
  EXPECT_CALL(
      context_.xds_manager_,
      subscribeToSingletonResource(_, _, _, _, testing::A<Config::SubscriptionCallbacks&>(), _, _))
      .WillOnce(
          [&](auto, auto, auto, auto&, auto& callback, auto, auto) -> Config::SubscriptionPtr {
            callbacks = &callback;
            return std::move(transport);
          });
  ASSERT_TRUE(config->subscribeEcds(
      "test-config",
      R"({"config_source":{"path":"unused.yaml"},"type_urls":["google.protobuf.StringValue"]})"));
  Protobuf::RepeatedPtrField<std::string> removed;
  removed.Add("test-config");
  EXPECT_OK(callbacks->onConfigUpdate({}, removed, "v2"));
  ASSERT_EQ(updates.size(), 2);
  EXPECT_EQ(updates[0].name, "test-config");
  EXPECT_EQ(updates[0].version, "v1");
  EXPECT_EQ(updates[0].type_url, "type.googleapis.com/google.protobuf.StringValue");
  EXPECT_EQ(updates[0].encoding, envoy_dynamic_module_type_bootstrap_ecds_config_encoding_Bytes);
  EXPECT_TRUE(updates[0].has_config);
  EXPECT_EQ(updates[0].config, "enabled");
  EXPECT_EQ(updates[1].name, "test-config");
  EXPECT_TRUE(updates[1].version.empty());
  EXPECT_TRUE(updates[1].type_url.empty());
  EXPECT_FALSE(updates[1].has_config);
  EXPECT_TRUE(updates[1].config.empty());

  Server::ConfigTrackerImpl tracker;
  EXPECT_CALL(context_, admin()).WillOnce(testing::Return(OptRef<Server::Admin>{context_.admin_}));
  EXPECT_CALL(context_.admin_, getConfigTracker()).WillOnce(testing::ReturnRef(tracker));
  envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot = nullptr;
  ASSERT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_Success,
            envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                config->thisAsVoidPtr(), nullptr, 0, {nullptr, 0}, &snapshot));
  ASSERT_NE(snapshot, nullptr);
  envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_delete(snapshot);
}

TEST_F(BootstrapAbiImplTest, ConfigSnapshotLifecycleAndUnavailableStates) {
  auto config = newOptionalHooksConfig();
  const envoy_dynamic_module_type_module_buffer providers[] = {{"bootstrap", 9}};
  envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot =
      config->thisAsVoidPtr();
  auto collect = [&]() {
    return envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
        config->thisAsVoidPtr(), providers, 1, {nullptr, 0}, &snapshot);
  };
  EXPECT_EQ(collect(), envoy_dynamic_module_type_bootstrap_config_snapshot_result_NotAllowed);
  EXPECT_EQ(snapshot, nullptr);
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  EXPECT_CALL(context_, admin()).WillOnce(testing::Return(OptRef<Server::Admin>{}));
  EXPECT_EQ(collect(), envoy_dynamic_module_type_bootstrap_config_snapshot_result_Unavailable);
  EXPECT_EQ(snapshot, nullptr);
  Server::ConfigTrackerImpl tracker;
  auto provider = tracker.add("bootstrap", [](const Matchers::StringMatcher&) {
    auto dump = std::make_unique<envoy::admin::v3::BootstrapConfigDump>();
    dump->mutable_bootstrap()->mutable_node()->set_id("test-node");
    return dump;
  });
  EXPECT_CALL(context_, admin()).WillOnce(testing::Return(OptRef<Server::Admin>{context_.admin_}));
  EXPECT_CALL(context_.admin_, getConfigTracker()).WillOnce(testing::ReturnRef(tracker));
  ASSERT_EQ(collect(), envoy_dynamic_module_type_bootstrap_config_snapshot_result_Success);
  ASSERT_NE(snapshot, nullptr);
  auto retained_snapshot = snapshot;
  config->onShutdown();
  EXPECT_EQ(collect(), envoy_dynamic_module_type_bootstrap_config_snapshot_result_NotAllowed);
  EXPECT_EQ(snapshot, nullptr);
  std::string json;
  std::thread worker([&]() {
    EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_serialize(
        retained_snapshot,
        [](envoy_dynamic_module_type_envoy_buffer buffer, void* result) {
          static_cast<std::string*>(result)->assign(buffer.ptr, buffer.length);
        },
        &json));
    envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_delete(retained_snapshot);
  });
  worker.join();
  EXPECT_THAT(json, testing::HasSubstr("test-node"));
  config->onExtensionDestroyed();
  EXPECT_EQ(collect(), envoy_dynamic_module_type_bootstrap_config_snapshot_result_NotAllowed);
  EXPECT_EQ(snapshot, nullptr);
  config.reset();
}

TEST_F(BootstrapAbiImplTest, ConfigSnapshotUnavailableDuringResourceLifecycleHooks) {
  auto config = newOptionalHooksConfig();
  auto other_config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  other_config->setListenerManager(listener_manager);
  auto check_unavailable = [](void* envoy, const void* module,
                              envoy_dynamic_module_type_envoy_buffer) {
    envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot = envoy;
    EXPECT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_NotAllowed,
              envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                  envoy, nullptr, 0, {nullptr, 0}, &snapshot));
    EXPECT_EQ(snapshot, nullptr);
    EXPECT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_NotAllowed,
              envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                  const_cast<void*>(module), nullptr, 0, {nullptr, 0}, &snapshot));
    EXPECT_EQ(snapshot, nullptr);
  };
  config->on_bootstrap_extension_cluster_add_or_update_ = check_unavailable;
  config->on_bootstrap_extension_cluster_removal_ = check_unavailable;
  config->on_bootstrap_extension_listener_add_or_update_ = check_unavailable;
  config->on_bootstrap_extension_secret_add_or_update_ = check_unavailable;
  config->on_bootstrap_extension_secret_removal_ = check_unavailable;
  config->on_bootstrap_extension_listener_removal_ = [](void* envoy, const void*,
                                                        envoy_dynamic_module_type_envoy_buffer) {
    static_cast<DynamicModuleBootstrapExtensionConfig*>(envoy)->onClusterRemoval("nested");
    envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot = envoy;
    EXPECT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_NotAllowed,
              envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                  envoy, nullptr, 0, {nullptr, 0}, &snapshot));
    EXPECT_EQ(snapshot, nullptr);
  };
  Upstream::ThreadLocalClusterCommand get_cluster = []() -> Upstream::ThreadLocalCluster& {
    PANIC("should not be called");
  };
  auto original_module_config = config->in_module_config_;
  config->in_module_config_ = other_config->thisAsVoidPtr();
  config->onClusterAddOrUpdate("cluster", get_cluster);
  config->onClusterRemoval("cluster");
  testing::NiceMock<Network::MockListenerConfig> listener;
  config->onListenerAddOrUpdate("listener", listener);
  config->onListenerRemoval("listener");
  config->onSecretAddOrUpdate("secret");
  config->onSecretRemoval("secret");
  config->in_module_config_ = original_module_config;

  Server::ConfigTrackerImpl tracker;
  EXPECT_CALL(context_, admin()).WillOnce(testing::Return(OptRef<Server::Admin>{context_.admin_}));
  EXPECT_CALL(context_.admin_, getConfigTracker()).WillOnce(testing::ReturnRef(tracker));
  envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot = nullptr;
  ASSERT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_Success,
            envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                config->thisAsVoidPtr(), nullptr, 0, {nullptr, 0}, &snapshot));
  ASSERT_NE(snapshot, nullptr);
  envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_delete(snapshot);
}

TEST_F(BootstrapAbiImplTest, ConfigSnapshotUnavailableDuringXdsUpdates) {
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  Server::ConfigTrackerImpl tracker;
  EXPECT_CALL(context_, admin()).WillOnce(testing::Return(OptRef<Server::Admin>{context_.admin_}));
  EXPECT_CALL(context_.admin_, getConfigTracker()).WillOnce(testing::ReturnRef(tracker));
  config->on_bootstrap_extension_xds_update_ = [](auto envoy, auto, auto, auto status, auto, auto,
                                                  auto, auto) {
    envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot = envoy;
    const auto result = envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
        envoy, nullptr, 0, {nullptr, 0}, &snapshot);
    if (status == envoy_dynamic_module_type_bootstrap_xds_update_status_Unsubscribed) {
      EXPECT_EQ(result, envoy_dynamic_module_type_bootstrap_config_snapshot_result_Success);
      ASSERT_NE(snapshot, nullptr);
      envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_delete(snapshot);
    } else {
      EXPECT_EQ(result, envoy_dynamic_module_type_bootstrap_config_snapshot_result_NotAllowed);
      EXPECT_EQ(snapshot, nullptr);
    }
  };
  Config::XdsConfigTrackers trackers;
  EXPECT_CALL(context_.xds_manager_, addXdsConfigTracker(_))
      .WillOnce([&](Config::XdsConfigTracker& tracker) { return trackers.add(tracker); });
  ASSERT_TRUE(config->setXdsNotifications(true));
  envoy::service::discovery::v3::DiscoveryResponse sotw;
  trackers.onConfigAcceptedWithResponse(sotw, {});
  trackers.onConfigRejected(sotw, "rejected");
  envoy::service::discovery::v3::DeltaDiscoveryResponse delta;
  trackers.onConfigAcceptedWithResponse(delta, {}, {});
  trackers.onConfigRejected(delta, "rejected");
  trackers.onConfigAccepted("test-type", {});
  trackers.onConfigAccepted("test-type", {}, {});

  Event::PostCb post;
  EXPECT_CALL(dispatcher_, post(_)).WillOnce([&](Event::PostCb callback) {
    post = std::move(callback);
  });
  trackers.onResourceUnsubscribed("test-type", "resource");
  ASSERT_TRUE(post);
  post();
}

TEST_F(BootstrapAbiImplTest, ConfigSnapshotRejectsReentryAndRecoversAfterProviderFailure) {
  auto config = newOptionalHooksConfig();
  auto other_config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  other_config->setListenerManager(listener_manager);
  Server::ConfigTrackerImpl tracker;
  int calls = 0;
  auto provider =
      tracker.add("bootstrap", [&](const Matchers::StringMatcher&) -> ProtobufTypes::MessagePtr {
        if (++calls == 1) {
          envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot =
              nullptr;
          EXPECT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_NotAllowed,
                    envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                        other_config->thisAsVoidPtr(), nullptr, 0, {nullptr, 0}, &snapshot));
          EXPECT_EQ(snapshot, nullptr);
          throw EnvoyException("provider failed");
        }
        return std::make_unique<envoy::admin::v3::BootstrapConfigDump>();
      });
  EXPECT_CALL(context_, admin())
      .Times(2)
      .WillRepeatedly(testing::Return(OptRef<Server::Admin>{context_.admin_}));
  EXPECT_CALL(context_.admin_, getConfigTracker())
      .Times(2)
      .WillRepeatedly(testing::ReturnRef(tracker));
  const envoy_dynamic_module_type_module_buffer providers[] = {{"bootstrap", 9}};
  envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot = nullptr;
  EXPECT_LOG_CONTAINS(
      "[dynamic_modules]", "config snapshot collection failed: INTERNAL: provider failed", {
        EXPECT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_CollectionFailed,
                  envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                      config->thisAsVoidPtr(), providers, 1, {nullptr, 0}, &snapshot));
      });
  EXPECT_EQ(snapshot, nullptr);
  ASSERT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_Success,
            envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                other_config->thisAsVoidPtr(), providers, 1, {nullptr, 0}, &snapshot));
  ASSERT_NE(snapshot, nullptr);
  EXPECT_EQ(calls, 2);
  envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_delete(snapshot);
}

TEST_F(BootstrapAbiImplTest, ConfigSnapshotNameRegexAndLengthAwareProviders) {
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  Server::ConfigTrackerImpl tracker;
  const std::string provider_name("custom\0provider", 15);
  const std::string resource_name("resource\0name", 13);
  auto provider =
      tracker.add(provider_name, [&resource_name](const Matchers::StringMatcher& matcher) {
        EXPECT_TRUE(matcher.match(resource_name));
        EXPECT_FALSE(matcher.match("resource"));
        return std::make_unique<envoy::admin::v3::BootstrapConfigDump>();
      });
  ON_CALL(context_, admin()).WillByDefault(testing::Return(OptRef<Server::Admin>{context_.admin_}));
  ON_CALL(context_.admin_, getConfigTracker()).WillByDefault(testing::ReturnRef(tracker));
  const envoy_dynamic_module_type_module_buffer providers[] = {
      {provider_name.data(), provider_name.size()}};
  envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot = nullptr;
  ASSERT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_Success,
            envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                config->thisAsVoidPtr(), providers, 1, {resource_name.data(), resource_name.size()},
                &snapshot));
  ASSERT_NE(snapshot, nullptr);
  std::string json;
  EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_serialize(
      snapshot,
      [](envoy_dynamic_module_type_envoy_buffer buffer, void* output) {
        static_cast<std::string*>(output)->assign(buffer.ptr, buffer.length);
      },
      &json));
  EXPECT_THAT(json, testing::HasSubstr("BootstrapConfigDump"));
  envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_delete(snapshot);
  EXPECT_LOG_CONTAINS("debug", "config snapshot collection failed", {
    EXPECT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_InvalidRegex,
              envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                  config->thisAsVoidPtr(), providers, 1, {"[", 1}, &snapshot));
  });
  EXPECT_EQ(snapshot, nullptr);
}

TEST_F(BootstrapAbiImplTest, ConfigSnapshotReportsJsonEncodingFailure) {
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  Server::ConfigTrackerImpl tracker;
  auto provider = tracker.add("bootstrap", [](const Matchers::StringMatcher&) {
    auto dump = std::make_unique<envoy::admin::v3::BootstrapConfigDump>();
    auto* extension = dump->mutable_bootstrap()->add_bootstrap_extensions();
    extension->set_name("unknown");
    extension->mutable_typed_config()->set_type_url("type.googleapis.com/unknown.Config");
    return dump;
  });
  EXPECT_CALL(context_, admin()).WillOnce(testing::Return(OptRef<Server::Admin>{context_.admin_}));
  EXPECT_CALL(context_.admin_, getConfigTracker()).WillOnce(testing::ReturnRef(tracker));
  const envoy_dynamic_module_type_module_buffer providers[] = {{"bootstrap", 9}};
  envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot = nullptr;
  ASSERT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_Success,
            envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                config->thisAsVoidPtr(), providers, 1, {nullptr, 0}, &snapshot));
  ASSERT_NE(snapshot, nullptr);
  EXPECT_LOG_CONTAINS("debug", "dynamic modules: config snapshot encoding failed:", {
    EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_serialize(
        snapshot,
        [](envoy_dynamic_module_type_envoy_buffer, void*) {
          ADD_FAILURE() << "JSON callback invoked after encoding failure";
        },
        nullptr));
  });
  envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_delete(snapshot);
}

TEST_F(BootstrapAbiImplTest, ConfigSnapshotUsesRe2RegardlessOfServerRegexEngine) {
  class RegexContext : public Server::Configuration::MockServerFactoryContext {
  public:
    MOCK_METHOD(Regex::Engine&, regexEngine, (), (override));
  };
  class ThrowingRegexEngine : public Regex::Engine {
  public:
    absl::StatusOr<Regex::CompiledMatcherPtr> matcher(const std::string&) const override {
      throw EnvoyException("server regex engine must not be used");
    }
  } engine;
  testing::NiceMock<RegexContext> context;
  ON_CALL(context, regexEngine()).WillByDefault(testing::ReturnRef(engine));
  auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
      testDataDir() + "/libbootstrap_optional_hooks.so", false);
  ASSERT_OK(dynamic_module);
  auto config_or_error = newDynamicModuleBootstrapExtensionConfig(
      "test", "config", DefaultMetricsNamespace, std::move(dynamic_module.value()), dispatcher_,
      context, context.store_);
  ASSERT_OK(config_or_error);
  auto config = std::move(config_or_error.value());
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  Server::ConfigTrackerImpl tracker;
  bool match_all = false;
  auto provider = tracker.add("bootstrap", [&](const Matchers::StringMatcher& matcher) {
    EXPECT_TRUE(matcher.match("resource"));
    EXPECT_EQ(matcher.match("prefix-resource"), match_all);
    EXPECT_EQ(matcher.match("resource-suffix"), match_all);
    EXPECT_EQ(matcher.match(""), match_all);
    return std::make_unique<envoy::admin::v3::BootstrapConfigDump>();
  });
  ON_CALL(context, admin()).WillByDefault(testing::Return(OptRef<Server::Admin>{context.admin_}));
  ON_CALL(context.admin_, getConfigTracker()).WillByDefault(testing::ReturnRef(tracker));
  const envoy_dynamic_module_type_module_buffer providers[] = {{"bootstrap", 9}};
  envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot = nullptr;
  auto check_filter = [&](absl::string_view pattern, bool all_names) {
    match_all = all_names;
    ASSERT_EQ(
        envoy_dynamic_module_type_bootstrap_config_snapshot_result_Success,
        envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
            config->thisAsVoidPtr(), providers, 1, {pattern.data(), pattern.size()}, &snapshot));
    ASSERT_NE(snapshot, nullptr);
    envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_delete(snapshot);
  };
  check_filter("resource", false);
  check_filter(".*", true);
  check_filter("", true);
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_InvalidRegex,
            envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                config->thisAsVoidPtr(), providers, 1, {"[", 1}, &snapshot));
  EXPECT_EQ(snapshot, nullptr);
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"re2.max_program_size.error_level", "1"}});
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_InvalidRegex,
            envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                config->thisAsVoidPtr(), providers, 1, {"resource", 8}, &snapshot));
  EXPECT_EQ(snapshot, nullptr);
}

// Test that enabling cluster lifecycle registers callbacks with ClusterManager.
TEST_F(BootstrapAbiImplTest, EnableClusterLifecycle) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Simulate server initialization by setting the listener manager.
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);
  // Expect the callback registration to go through ClusterManager.
  EXPECT_CALL(context_.cluster_manager_, addThreadLocalClusterUpdateCallbacks_(_))
      .WillOnce(testing::ReturnNew<Upstream::MockClusterUpdateCallbacksHandle>());

  bool result = envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_lifecycle(
      config.value()->thisAsVoidPtr());
  EXPECT_TRUE(result);

  // Second call should be a no-op and return false.
  bool result2 = envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_lifecycle(
      config.value()->thisAsVoidPtr());
  EXPECT_FALSE(result2);
}

// Test that cluster add/update events are forwarded to the module.
TEST_F(BootstrapAbiImplTest, ClusterAddOrUpdateCallback) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Invoke onClusterAddOrUpdate directly on the config to test the callback forwarding.
  Upstream::ThreadLocalClusterCommand get_cluster = []() -> Upstream::ThreadLocalCluster& {
    PANIC("should not be called");
  };
  config.value()->onClusterAddOrUpdate("test_cluster", get_cluster);
}

// Test that cluster removal events are forwarded to the module.
TEST_F(BootstrapAbiImplTest, ClusterRemovalCallback) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Invoke onClusterRemoval directly on the config.
  config.value()->onClusterRemoval("test_cluster");
}

// Test that enabling listener lifecycle registers callbacks with ListenerManager.
TEST_F(BootstrapAbiImplTest, EnableListenerLifecycle) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Simulate server initialization by setting the listener manager.
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);

  EXPECT_CALL(listener_manager, addListenerUpdateCallbacks_(_))
      .WillOnce(testing::ReturnNew<Server::MockListenerUpdateCallbacksHandle>());

  bool result = envoy_dynamic_module_callback_bootstrap_extension_enable_listener_lifecycle(
      config.value()->thisAsVoidPtr());
  EXPECT_TRUE(result);

  // Second call should be a no-op and return false.
  bool result2 = envoy_dynamic_module_callback_bootstrap_extension_enable_listener_lifecycle(
      config.value()->thisAsVoidPtr());
  EXPECT_FALSE(result2);
}

// Test that enabling listener lifecycle before server initialization fails.
TEST_F(BootstrapAbiImplTest, EnableListenerLifecycleBeforeServerInit) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Do not set listener manager - simulate calling before server init.
  EXPECT_LOG_CONTAINS("error", "cannot enable listener lifecycle before server is initialized", {
    bool result = envoy_dynamic_module_callback_bootstrap_extension_enable_listener_lifecycle(
        config.value()->thisAsVoidPtr());
    EXPECT_FALSE(result);
  });
}

// Test that cluster and listener lifecycle are refused once shutdown started and in init only mode,
// since nothing would release the registrations before the server frees what they refer to.
TEST_F(BootstrapAbiImplTest, LifecycleRefusedOnceShutdownStartedAndInInitOnlyMode) {
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  testing::NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context_, secretManager()).WillByDefault(testing::ReturnRef(secret_manager));
  EXPECT_CALL(context_.cluster_manager_, addThreadLocalClusterUpdateCallbacks_(_)).Times(0);
  EXPECT_CALL(listener_manager, addListenerUpdateCallbacks_(_)).Times(0);
  EXPECT_CALL(secret_manager, addSecretLifecycleCallbacks(_)).Times(0);
  for (const bool init_only : {false, true}) {
    ON_CALL(context_.options_, mode())
        .WillByDefault(testing::Return(init_only ? Server::Mode::InitOnly : Server::Mode::Serve));
    auto config = newOptionalHooksConfig();
    config->setListenerManager(listener_manager);
    if (!init_only) {
      config->onShutdown();
    }
    EXPECT_LOG_CONTAINS(
        "error", "cannot enable cluster lifecycle once shutdown started or in init only mode", {
          EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_lifecycle(
              config->thisAsVoidPtr()));
        });
    EXPECT_LOG_CONTAINS(
        "error", "cannot enable listener lifecycle once shutdown started or in init only mode", {
          EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_enable_listener_lifecycle(
              config->thisAsVoidPtr()));
        });
    EXPECT_LOG_CONTAINS(
        "error", "cannot enable secret lifecycle once shutdown started or in init only mode", {
          EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_enable_secret_lifecycle(
              config->thisAsVoidPtr()));
        });
  }
}

// Test that the extension is told about every watched runtime key that was added, changed or
// removed, in key order, and only about the changes made after it started watching the key.
TEST_F(BootstrapAbiImplTest, RuntimeUpdateReportsWatchedKeys) {
  setRuntimeLayers({{{"a", "1"}, {"b", "2"}, {"c", "3"}}, {}});
  auto extension = initializeExtension(newOptionalHooksConfig("watch_runtime_keys:d,c,b,e"));
  EXPECT_EQ("+d;+c;+b;+e;", runtimeWatchResults());
  EXPECT_EQ(1, context_.runtime_loader_.update_callbacks_.size());
  EXPECT_EQ("", runtimeUpdates());

  // A key set by a higher layer reports the value of the highest layer. The unwatched key "a" is
  // not reported, and a removed key reports its previous value.
  setRuntimeLayers({{{"a", "10"}, {"b", "2"}}, {{"b", "20"}, {"d", "4"}}});
  loadRuntimeSnapshot();
  EXPECT_EQ("b=i:20;c!i:3;d=i:4;", runtimeUpdates());

  // A snapshot that changes no watched key reports nothing.
  setRuntimeLayers({{{"a", "11"}}, {{"b", "20"}, {"d", "4.0"}}});
  loadRuntimeSnapshot();
  EXPECT_EQ("b=i:20;c!i:3;d=i:4;", runtimeUpdates());

  // Removing the override of a key that a lower layer sets reports the value of the lower layer.
  setRuntimeLayers({{{"a", "1"}, {"b", "2"}}, {{"d", "4"}, {"e", "true"}}});
  loadRuntimeSnapshot();
  EXPECT_EQ("b=i:20;c!i:3;d=i:4;b=i:2;e=b:true;", runtimeUpdates());
}

// Test that a value is reported through the hook of its type, that a change of type is a change,
// that a NaN that stays NaN is not reported, that a string that is neither a boolean nor a number
// is reported as a string, and that an empty string counts as unset.
TEST_F(BootstrapAbiImplTest, RuntimeUpdateReportsTypedValues) {
  setRuntimeLayers({{}});
  auto extension = initializeExtension(newOptionalHooksConfig("watch_runtime_keys:k"));
  std::string expected;
  for (const auto& [value, update] : std::vector<std::pair<std::string, std::string>>{
           {"1.5", "k=n:1.5;"},
           {"1000000", "k=i:1000000;"},
           {"1000001", "k=i:1000001;"},
           {"1000001.0", ""},
           {"-1", "k=n:-1;"},
           {"0", "k=i:0;"},
           {"false", "k=b:false;"},
           {"nan", "k=n:nan;"},
           {"nan", ""},
           {"text", "k=s:text;"},
           {"text", ""},
           {"other text", "k=s:other text;"},
           {"", "k!s:other text;"},
           {"80:15100,8080:15101", "k=s:80:15100,8080:15101;"},
           {"true", "k=b:true;"},
       }) {
    setRuntimeLayers({{{"k", value}}});
    loadRuntimeSnapshot();
    expected += update;
    EXPECT_EQ(expected, runtimeUpdates()) << value;
  }
}

// Test that the changes of a type are not reported when the module does not implement its hook.
TEST_F(BootstrapAbiImplTest, RuntimeUpdateSkipsTypesWithoutAHook) {
  setRuntimeLayers({{}});
  auto config = newOptionalHooksConfig("watch_runtime_keys:k");
  config->on_bootstrap_extension_runtime_bool_update_ = nullptr;
  config->on_bootstrap_extension_runtime_int_update_ = nullptr;
  config->on_bootstrap_extension_runtime_string_update_ = nullptr;
  auto extension = initializeExtension(config);
  EXPECT_EQ("+k;", runtimeWatchResults());
  for (absl::string_view value : {"true", "1", "text", "1.5", "more text"}) {
    setRuntimeLayers({{{"k", std::string(value)}}});
    loadRuntimeSnapshot();
  }
  EXPECT_EQ("k=n:1.5;", runtimeUpdates());
}

// Test that the extension cannot watch a key outside of on_server_initialized.
TEST_F(BootstrapAbiImplTest, WatchRuntimeKeyOutsideServerInitialized) {
  setRuntimeLayers({{}});
  auto extension = std::make_unique<DynamicModuleBootstrapExtension>(newOptionalHooksConfig());
  EXPECT_TRUE(extension->initializeInModuleExtension());
  EXPECT_CALL(context_.runtime_loader_, addUpdateCallback(_)).Times(0);
  const std::string error = "cannot enable runtime update outside of "
                            "envoy_dynamic_module_on_bootstrap_extension_server_initialized";
  EXPECT_LOG_CONTAINS("error", error, { EXPECT_FALSE(enableRuntimeUpdate(*extension, "a")); });
  extension->onServerInitialized(server_);
  EXPECT_LOG_CONTAINS("error", error, { EXPECT_FALSE(enableRuntimeUpdate(*extension, "a")); });
}

// Test that the extension cannot watch a key from the runtime update hook.
TEST_F(BootstrapAbiImplTest, WatchRuntimeKeyFromTheHook) {
  setRuntimeLayers({{}});
  auto extension = initializeExtension(newOptionalHooksConfig("watch_runtime_keys:watch_more"));
  EXPECT_EQ("+watch_more;", runtimeWatchResults());

  setRuntimeLayers({{{"more", "1"}, {"watch_more", "1"}}});
  EXPECT_LOG_CONTAINS("error",
                      "cannot enable runtime update outside of "
                      "envoy_dynamic_module_on_bootstrap_extension_server_initialized",
                      { loadRuntimeSnapshot(); });
  EXPECT_EQ("watch_more=i:1;", runtimeUpdates());

  setRuntimeLayers({{{"more", "2"}, {"watch_more", "1"}}});
  loadRuntimeSnapshot();
  EXPECT_EQ("watch_more=i:1;", runtimeUpdates());
}

// Test that watching a key twice fails, and that every watched key shares a single registration.
TEST_F(BootstrapAbiImplTest, WatchRuntimeKeyTwice) {
  setRuntimeLayers({{}});
  EXPECT_CALL(context_.runtime_loader_, addUpdateCallback(_));
  auto extension = initializeExtension(newOptionalHooksConfig("watch_runtime_keys:a,a,b"));
  EXPECT_EQ("+a;-a;+b;", runtimeWatchResults());
  EXPECT_EQ(1, context_.runtime_loader_.update_callbacks_.size());
}

// Test that an empty key cannot be watched.
TEST_F(BootstrapAbiImplTest, WatchEmptyRuntimeKey) {
  setRuntimeLayers({{}});
  EXPECT_CALL(context_.runtime_loader_, addUpdateCallback(_)).Times(0);
  std::unique_ptr<DynamicModuleBootstrapExtension> extension;
  EXPECT_LOG_CONTAINS("error", "cannot enable runtime update for an empty key", {
    extension = initializeExtension(newOptionalHooksConfig("watch_runtime_keys:"));
  });
  EXPECT_EQ("-;", runtimeWatchResults());
}

// Test that enabling runtime updates fails when the module implements none of the hooks.
TEST_F(BootstrapAbiImplTest, EnableRuntimeUpdateWithoutHook) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);
  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  auto extension = initializeExtension(config.value());
  EXPECT_CALL(context_.runtime_loader_, addUpdateCallback(_)).Times(0);
  EXPECT_LOG_CONTAINS("error",
                      "cannot enable runtime update since the module implements none of the "
                      "envoy_dynamic_module_on_bootstrap_extension_runtime_*_update hooks",
                      { EXPECT_FALSE(enableRuntimeUpdate(*extension, "a")); });
}

// Test that the extension cannot watch a key when the server shut down before it initialized its
// extensions.
TEST_F(BootstrapAbiImplTest, WatchRuntimeKeyOnceShutdownStarted) {
  setRuntimeLayers({{}});
  ON_CALL(server_, isShutdown()).WillByDefault(testing::Return(true));
  EXPECT_CALL(context_.runtime_loader_, addUpdateCallback(_)).Times(0);
  std::unique_ptr<DynamicModuleBootstrapExtension> extension;
  EXPECT_LOG_CONTAINS("error", "cannot enable runtime update once shutdown started", {
    extension = initializeExtension(newOptionalHooksConfig("watch_runtime_keys:a"));
  });
  EXPECT_EQ("-a;", runtimeWatchResults());
}

// Test that runtime updates stop once shutdown started.
TEST_F(BootstrapAbiImplTest, RuntimeUpdateStopsOnceShutdownStarted) {
  setRuntimeLayers({{{"a", "1"}}});
  auto config = newOptionalHooksConfig("watch_runtime_keys:a");
  auto extension = initializeExtension(config);
  EXPECT_EQ("+a;", runtimeWatchResults());
  config->onShutdown();
  setRuntimeLayers({{{"a", "2"}}});
  loadRuntimeSnapshot();
  EXPECT_EQ("", runtimeUpdates());
}

// Test that destroying the extension removes its runtime update registration.
TEST_F(BootstrapAbiImplTest, RuntimeUpdateRemovedWithTheExtension) {
  setRuntimeLayers({{}});
  auto extension = initializeExtension(newOptionalHooksConfig("watch_runtime_keys:a"));
  EXPECT_EQ(1, context_.runtime_loader_.update_callbacks_.size());
  extension.reset();
  EXPECT_EQ(0, context_.runtime_loader_.update_callbacks_.size());
}

// Test that listener add/update events are forwarded to the module.
TEST_F(BootstrapAbiImplTest, ListenerAddOrUpdateCallback) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Invoke onListenerAddOrUpdate directly on the config to test the callback forwarding.
  NiceMock<Network::MockListenerConfig> mock_listener_config;
  config.value()->onListenerAddOrUpdate("test_listener", mock_listener_config);
}

// Test that listener removal events are forwarded to the module.
TEST_F(BootstrapAbiImplTest, ListenerRemovalCallback) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);

  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  // Invoke onListenerRemoval directly on the config.
  config.value()->onListenerRemoval("test_listener");
}

TEST_F(BootstrapAbiImplTest, XdsNotificationsRequireOptInAndReleaseOnDisableAndShutdown) {
  auto config = newOptionalHooksConfig();
  Config::XdsConfigTrackers trackers;
  struct ObservedUpdates {
    mutable std::vector<envoy_dynamic_module_type_bootstrap_xds_update_status> values;
    mutable std::vector<std::string> versions;
  };
  ObservedUpdates outcomes;
  config->in_module_config_ = &outcomes;
  config->on_bootstrap_extension_xds_update_ =
      [](auto, auto module, envoy_dynamic_module_type_envoy_buffer type_url, auto status,
         envoy_dynamic_module_type_envoy_buffer error_details,
         envoy_dynamic_module_type_envoy_buffer version,
         envoy_dynamic_module_type_envoy_buffer nonce,
         envoy_dynamic_module_type_envoy_buffer resource_name) {
        EXPECT_EQ(absl::string_view(type_url.ptr, type_url.length), "test-type");
        EXPECT_EQ(absl::string_view(error_details.ptr, error_details.length),
                  status == envoy_dynamic_module_type_bootstrap_xds_update_status_Rejected
                      ? "rejected"
                      : "");
        const auto version_view = absl::string_view(version.ptr, version.length);
        const bool unsubscribed =
            status == envoy_dynamic_module_type_bootstrap_xds_update_status_Unsubscribed;
        EXPECT_EQ(absl::string_view(nonce.ptr, nonce.length),
                  version_view.empty() ? "" : absl::StrCat(version_view, "-nonce"));
        EXPECT_EQ(absl::string_view(resource_name.ptr, resource_name.length),
                  unsubscribed ? "resource" : "");
        const auto* outcomes = static_cast<const ObservedUpdates*>(module);
        outcomes->values.push_back(status);
        outcomes->versions.emplace_back(version_view);
      };
  EXPECT_CALL(context_.xds_manager_, addXdsConfigTracker(_))
      .Times(2)
      .WillRepeatedly([&](Config::XdsConfigTracker& tracker) {
        EXPECT_EQ(&tracker, static_cast<Config::XdsConfigTracker*>(config.get()));
        return trackers.add(tracker);
      });
  EXPECT_LOG_CONTAINS(
      "error", "cannot enable xDS notifications before server is initialized",
      EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_set_xds_notifications(
          config->thisAsVoidPtr(), true)));
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  envoy::service::discovery::v3::DiscoveryResponse sotw;
  sotw.set_type_url("test-type");
  sotw.set_version_info("sotw-version");
  sotw.set_nonce("sotw-version-nonce");
  envoy::service::discovery::v3::DeltaDiscoveryResponse delta;
  delta.set_type_url("test-type");
  delta.set_system_version_info("delta-version");
  delta.set_nonce("delta-version-nonce");
  trackers.onConfigAcceptedWithResponse(sotw, {});
  EXPECT_TRUE(outcomes.values.empty());
  EXPECT_TRUE(config->setXdsNotifications(true));
  EXPECT_TRUE(config->setXdsNotifications(true));
  trackers.onConfigAcceptedWithResponse(sotw, {});
  trackers.onConfigAcceptedWithResponse(delta, {}, {});
  trackers.onConfigRejected(sotw, "rejected");
  trackers.onConfigRejected(delta, "rejected");
  trackers.onResourceUnsubscribed("test-type", "resource");
  trackers.onConfigAccepted("test-type", {});
  trackers.onConfigAccepted("test-type", {}, {});
  EXPECT_THAT(
      outcomes.values,
      testing::ElementsAre(envoy_dynamic_module_type_bootstrap_xds_update_status_Accepted,
                           envoy_dynamic_module_type_bootstrap_xds_update_status_Accepted,
                           envoy_dynamic_module_type_bootstrap_xds_update_status_Rejected,
                           envoy_dynamic_module_type_bootstrap_xds_update_status_Rejected,
                           envoy_dynamic_module_type_bootstrap_xds_update_status_Unsubscribed,
                           envoy_dynamic_module_type_bootstrap_xds_update_status_Accepted,
                           envoy_dynamic_module_type_bootstrap_xds_update_status_Accepted));
  EXPECT_THAT(outcomes.versions, testing::ElementsAre("sotw-version", "delta-version",
                                                      "sotw-version", "delta-version", "", "", ""));
  EXPECT_TRUE(config->setXdsNotifications(false));
  trackers.onConfigAcceptedWithResponse(sotw, {});
  EXPECT_EQ(outcomes.values.size(), 7);
  EXPECT_TRUE(config->setXdsNotifications(true));
  config->onShutdown();
  trackers.onConfigAcceptedWithResponse(sotw, {});
  EXPECT_EQ(outcomes.values.size(), 7);
  EXPECT_LOG_CONTAINS("error",
                      "cannot enable xDS notifications once shutdown started or in init only mode",
                      EXPECT_FALSE(config->setXdsNotifications(true)));
}

TEST_F(BootstrapAbiImplTest, XdsNotificationsRefusedWithoutHookOrInInitOnlyMode) {
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  EXPECT_CALL(context_.xds_manager_, addXdsConfigTracker(_)).Times(0);
  config->on_bootstrap_extension_xds_update_ = [](auto, auto, auto, auto, auto, auto, auto, auto) {
  };
  ON_CALL(context_.options_, mode()).WillByDefault(testing::Return(Server::Mode::InitOnly));
  EXPECT_LOG_CONTAINS("error",
                      "cannot enable xDS notifications once shutdown started or in init only mode",
                      EXPECT_FALSE(config->setXdsNotifications(true)));
  ON_CALL(context_.options_, mode()).WillByDefault(testing::Return(Server::Mode::Serve));
  config->on_bootstrap_extension_xds_update_ = nullptr;
  EXPECT_LOG_CONTAINS("error", "cannot enable xDS notifications without the xDS update hook",
                      EXPECT_FALSE(config->setXdsNotifications(true)));
  EXPECT_TRUE(config->setXdsNotifications(false));
}

TEST_F(BootstrapAbiImplTest, XdsUnsubscriptionsArePostedAndCancelledWhenDisabled) {
  auto config = newOptionalHooksConfig();
  Config::XdsConfigTrackers trackers;
  std::vector<Event::PostCb> posts;
  EXPECT_CALL(dispatcher_, post(_)).WillRepeatedly([&](Event::PostCb callback) {
    posts.push_back(std::move(callback));
  });
  struct ObservedUpdates {
    mutable uint64_t count = 0;
  } outcomes;
  config->in_module_config_ = &outcomes;
  config->on_bootstrap_extension_xds_update_ =
      [](auto envoy, auto module, envoy_dynamic_module_type_envoy_buffer type_url, auto status,
         envoy_dynamic_module_type_envoy_buffer error_details,
         envoy_dynamic_module_type_envoy_buffer version,
         envoy_dynamic_module_type_envoy_buffer nonce,
         envoy_dynamic_module_type_envoy_buffer resource_name) {
        EXPECT_NE(envoy, nullptr);
        EXPECT_EQ(absl::string_view(type_url.ptr, type_url.length), "test-type");
        EXPECT_EQ(status, envoy_dynamic_module_type_bootstrap_xds_update_status_Unsubscribed);
        EXPECT_EQ(error_details.length, 0);
        EXPECT_EQ(version.length, 0);
        EXPECT_EQ(nonce.length, 0);
        EXPECT_EQ(absl::string_view(resource_name.ptr, resource_name.length), "resource");
        ++static_cast<const ObservedUpdates*>(module)->count;
      };
  EXPECT_CALL(context_.xds_manager_, addXdsConfigTracker(_))
      .Times(3)
      .WillRepeatedly([&](Config::XdsConfigTracker& tracker) { return trackers.add(tracker); });
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  ASSERT_TRUE(config->setXdsNotifications(true));
  {
    const std::string type_url = "test-type";
    const std::string resource_name = "resource";
    trackers.onResourceUnsubscribed(type_url, resource_name);
  }
  EXPECT_EQ(outcomes.count, 0);
  ASSERT_EQ(posts.size(), 1);
  posts[0]();
  EXPECT_EQ(outcomes.count, 1);

  trackers.onResourceUnsubscribed("test-type", "resource");
  ASSERT_TRUE(config->setXdsNotifications(false));
  ASSERT_EQ(posts.size(), 2);
  posts[1]();
  EXPECT_EQ(outcomes.count, 1);

  ASSERT_TRUE(config->setXdsNotifications(true));
  trackers.onResourceUnsubscribed("test-type", "resource");
  ASSERT_TRUE(config->setXdsNotifications(false));
  ASSERT_TRUE(config->setXdsNotifications(true));
  ASSERT_EQ(posts.size(), 3);
  posts[2]();
  EXPECT_EQ(outcomes.count, 1);

  trackers.onResourceUnsubscribed("test-type", "resource");
  config->onShutdown();
  ASSERT_EQ(posts.size(), 4);
  posts[3]();
  EXPECT_EQ(outcomes.count, 1);
}

TEST_F(BootstrapAbiImplTest, XdsUnsubscriptionsAreDroppedAfterConfigDestruction) {
  Config::XdsConfigTrackers trackers;
  auto config = newOptionalHooksConfig();
  Event::PostCb post;
  EXPECT_CALL(dispatcher_, post(_)).WillOnce([&](Event::PostCb callback) {
    post = std::move(callback);
  });
  config->on_bootstrap_extension_xds_update_ = [](auto, auto, auto, auto, auto, auto, auto, auto) {
    ADD_FAILURE() << "xDS callback invoked after module config destruction";
  };
  EXPECT_CALL(context_.xds_manager_, addXdsConfigTracker(_))
      .WillOnce([&](Config::XdsConfigTracker& tracker) { return trackers.add(tracker); });
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  ASSERT_TRUE(config->setXdsNotifications(true));
  trackers.onResourceUnsubscribed("test-type", "resource");
  ASSERT_TRUE(post);
  config.reset();
  post();
}

TEST_F(BootstrapAbiImplTest, XdsNotificationsReleaseBeforeModuleConfigDestruction) {
  Config::XdsConfigTrackers trackers;
  auto config = newOptionalHooksConfig();
  config->in_module_config_ = &trackers;
  config->on_bootstrap_extension_xds_update_ = [](auto, auto, auto, auto, auto, auto, auto, auto) {
    ADD_FAILURE() << "xDS callback invoked during module config destruction";
  };
  config->on_bootstrap_extension_config_destroy_ = [](auto module) {
    auto* trackers = static_cast<Config::XdsConfigTrackers*>(const_cast<void*>(module));
    trackers->onConfigAccepted("test-type", std::vector<Config::DecodedResourcePtr>{});
  };
  EXPECT_CALL(context_.xds_manager_, addXdsConfigTracker(_))
      .WillOnce([&](Config::XdsConfigTracker& tracker) {
        EXPECT_EQ(&tracker, static_cast<Config::XdsConfigTracker*>(config.get()));
        return trackers.add(tracker);
      });
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  EXPECT_TRUE(config->setXdsNotifications(true));
  config.reset();
}

// Verifies the factory auto-freezes stat creation so `define_*` returns `Frozen` after init.
TEST_F(BootstrapAbiImplTest, MetricsFrozenAfterInit) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);
  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  EXPECT_TRUE(config.value()->stat_creation_frozen_);

  envoy_dynamic_module_type_module_buffer name = {"frozen_counter", 14};
  envoy_dynamic_module_type_module_buffer label = {"label", 5};
  size_t out_id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
                config.value()->thisAsVoidPtr(), name, nullptr, 0, &out_id));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
                config.value()->thisAsVoidPtr(), name, &label, 1, &out_id));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_bootstrap_extension_config_define_gauge(
                config.value()->thisAsVoidPtr(), name, nullptr, 0, &out_id));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_bootstrap_extension_config_define_histogram(
                config.value()->thisAsVoidPtr(), name, nullptr, 0, &out_id));
}

// Drives concurrent labeled increments from multiple threads to verify no data race in the
// registry's shared stat name pool. Run under `--config=tsan` to verify.
TEST_F(BootstrapAbiImplTest, MetricsConcurrentIncrementCounterVecNoRace) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);
  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  unfreezeStatCreation(*config.value());

  envoy_dynamic_module_type_module_buffer name = {"race_counter", 12};
  envoy_dynamic_module_type_module_buffer label_names = {"status", 6};
  size_t counter_id = 0;
  ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
                config.value()->thisAsVoidPtr(), name, &label_names, 1, &counter_id));

  constexpr int kNumThreads = 8;
  constexpr int kIncrementsPerThread = 2000;

  // Pre-warm the test scope's counter cache so workers only hit the cache. `TestScope` uses an
  // unsynchronized map for counter caching that would otherwise race independently of the path
  // under test.
  for (int t = 0; t < kNumThreads; ++t) {
    const std::string label_value_str = absl::StrCat("worker_", t);
    envoy_dynamic_module_type_module_buffer label_value = {
        const_cast<char*>(label_value_str.data()), label_value_str.size()};
    ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success,
              envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
                  config.value()->thisAsVoidPtr(), counter_id, &label_value, 1, 0));
  }

  std::vector<std::thread> threads;
  threads.reserve(kNumThreads);
  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  for (int t = 0; t < kNumThreads; ++t) {
    threads.emplace_back([&, t]() {
      const std::string label_value_str = absl::StrCat("worker_", t);
      envoy_dynamic_module_type_module_buffer label_value = {
          const_cast<char*>(label_value_str.data()), label_value_str.size()};
      ready.fetch_add(1, std::memory_order_relaxed);
      while (!go.load(std::memory_order_acquire)) {
      }
      for (int i = 0; i < kIncrementsPerThread; ++i) {
        ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success,
                  envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
                      config.value()->thisAsVoidPtr(), counter_id, &label_value, 1, 1));
      }
    });
  }
  while (ready.load(std::memory_order_acquire) < kNumThreads) {
  }
  go.store(true, std::memory_order_release);
  for (auto& th : threads) {
    th.join();
  }
}

// A transport socket match is observed only when present in every cluster that has matches, so a
// match is reported only once it appears in all the clusters that carry per-endpoint matches.
TEST_F(BootstrapAbiImplTest, TransportSocketMatchIntersection) {
  using Config = DynamicModuleBootstrapExtensionConfig;
  EXPECT_THAT(Config::transportSocketMatchIntersection({}), testing::IsEmpty());
  EXPECT_THAT(Config::transportSocketMatchIntersection({{"a", "b"}}),
              testing::UnorderedElementsAre("a", "b"));
  EXPECT_THAT(Config::transportSocketMatchIntersection({{"a", "b", "c"}, {"b", "c"}, {"b", "d"}}),
              testing::UnorderedElementsAre("b"));
  // Clusters with no matches are skipped and do not zero the intersection.
  EXPECT_THAT(Config::transportSocketMatchIntersection({{"a", "b"}, {}, {"a"}}),
              testing::UnorderedElementsAre("a"));
  EXPECT_THAT(Config::transportSocketMatchIntersection({{}, {}}), testing::IsEmpty());
}

// With the server initialized but no active objects, every valid resource kind emits nothing and
// does not crash.
TEST_F(BootstrapAbiImplTest, GetActiveResourceNamesEmptyEmitsNothing) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);
  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);

  // Mark the server initialized so the accessor proceeds past its guard to the kind switch.
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);

  struct Recorder {
    int calls = 0;
  } recorder;
  auto name_fn = [](envoy_dynamic_module_type_envoy_buffer, void* user_data) {
    ++static_cast<Recorder*>(user_data)->calls;
  };

  for (auto kind : {envoy_dynamic_module_type_bootstrap_active_resource_kind_FilterChain,
                    envoy_dynamic_module_type_bootstrap_active_resource_kind_Cluster,
                    envoy_dynamic_module_type_bootstrap_active_resource_kind_TransportSocketMatch,
                    envoy_dynamic_module_type_bootstrap_active_resource_kind_Secret}) {
    envoy_dynamic_module_callback_bootstrap_extension_get_active_resource_names(
        config.value()->thisAsVoidPtr(), kind, name_fn, &recorder);
  }
  EXPECT_EQ(recorder.calls, 0);
}

// A name reported more than once by the underlying manager is emitted once.
TEST_F(BootstrapAbiImplTest, GetActiveResourceNamesEmitsEachNameOnce) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);
  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);

  testing::NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context_, secretManager()).WillByDefault(testing::ReturnRef(secret_manager));
  EXPECT_CALL(secret_manager, dynamicActiveSecretNames())
      .WillOnce(testing::Return(std::vector<absl::string_view>{"a", "b", "a"}));

  std::vector<std::string> names;
  auto name_fn = [](envoy_dynamic_module_type_envoy_buffer name, void* user_data) {
    static_cast<std::vector<std::string>*>(user_data)->emplace_back(name.ptr, name.length);
  };
  envoy_dynamic_module_callback_bootstrap_extension_get_active_resource_names(
      config.value()->thisAsVoidPtr(),
      envoy_dynamic_module_type_bootstrap_active_resource_kind_Secret, name_fn, &names);
  EXPECT_THAT(names, testing::ElementsAre("a", "b"));
}

// Calling the accessor off the main thread is an ENVOY_BUG and emits nothing. The guard
// short-circuits before any pointer dereference, so passing a null config is safe here.
TEST_F(BootstrapAbiImplTest, GetActiveResourceNamesOffMainThreadFailsClosed) {
  EXPECT_ENVOY_BUG(
      {
        std::thread t([] {
          envoy_dynamic_module_callback_bootstrap_extension_get_active_resource_names(
              nullptr, envoy_dynamic_module_type_bootstrap_active_resource_kind_Cluster,
              [](envoy_dynamic_module_type_envoy_buffer, void*) { FAIL(); }, nullptr);
        });
        t.join();
      },
      "envoy_dynamic_module_callback_bootstrap_extension_get_active_resource_names must be called "
      "on the main thread");
}

// Test that the main thread only callbacks report an Envoy bug and do nothing off the main thread.
// The guards return before they touch the config, so a null config is safe here.
TEST_F(BootstrapAbiImplTest, MainThreadCallbacksOffMainThreadFailClosed) {
  const std::vector<std::pair<std::string, std::function<void()>>> calls = {
      {"envoy_dynamic_module_callback_bootstrap_extension_http_callout",
       [] {
         uint64_t callout_id = 0;
         EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest,
                   envoy_dynamic_module_callback_bootstrap_extension_http_callout(
                       nullptr, &callout_id, {"cluster", 7}, nullptr, 0, {nullptr, 0}, 100));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_timer_enable",
       [] { envoy_dynamic_module_callback_bootstrap_extension_timer_enable(nullptr, 100); }},
      {"envoy_dynamic_module_callback_bootstrap_extension_timer_disable",
       [] { envoy_dynamic_module_callback_bootstrap_extension_timer_disable(nullptr); }},
      {"envoy_dynamic_module_callback_bootstrap_extension_timer_enabled",
       [] {
         EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_timer_enabled(nullptr));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_file_watcher_add_watch",
       [] {
         EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_file_watcher_add_watch(
             nullptr, {"/tmp", 4}, 0));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_admin_set_response",
       [] {
         envoy_dynamic_module_callback_bootstrap_extension_admin_set_response(nullptr, {"body", 4});
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_register_admin_handler",
       [] {
         EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_register_admin_handler(
             nullptr, {"/test", 5}, {"help", 4}, true, false));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_remove_admin_handler",
       [] {
         EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_remove_admin_handler(
             nullptr, {"/test", 5}));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_lifecycle",
       [] {
         EXPECT_FALSE(
             envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_lifecycle(nullptr));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_enable_listener_lifecycle",
       [] {
         EXPECT_FALSE(
             envoy_dynamic_module_callback_bootstrap_extension_enable_listener_lifecycle(nullptr));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_enable_secret_lifecycle",
       [] {
         EXPECT_FALSE(
             envoy_dynamic_module_callback_bootstrap_extension_enable_secret_lifecycle(nullptr));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_set_xds_notifications",
       [] {
         EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_set_xds_notifications(
             nullptr, true));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_subscribe_ecds",
       [] {
         EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_subscribe_ecds(
             nullptr, {nullptr, 0}, {nullptr, 0}));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new",
       [] {
         int sentinel = 0;
         envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot =
             &sentinel;
         EXPECT_EQ(envoy_dynamic_module_type_bootstrap_config_snapshot_result_NotAllowed,
                   envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
                       nullptr, nullptr, 0, {nullptr, 0}, &snapshot));
         EXPECT_EQ(snapshot, nullptr);
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_enable_runtime_update",
       [] {
         EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_enable_runtime_update(
             nullptr, {"a", 1}));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers",
       [] {
         EXPECT_FALSE(
             envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(nullptr, 1));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_writer",
       [] {
         EXPECT_FALSE(
             envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_writer(nullptr));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_add_or_update",
       [] {
         uint64_t update_id = 1;
         EXPECT_EQ(envoy_dynamic_module_type_bootstrap_cluster_writer_update_result_NotAllowed,
                   envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_add_or_update(
                       nullptr, {"cluster", 7}, {nullptr, 0}, {nullptr, 0}, &update_id));
         EXPECT_EQ(0, update_id);
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_remove",
       [] {
         EXPECT_EQ(envoy_dynamic_module_type_bootstrap_cluster_writer_removal_result_NotAllowed,
                   envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_remove(
                       nullptr, {"cluster", 7}));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_enable_listener_writer",
       [] {
         EXPECT_FALSE(
             envoy_dynamic_module_callback_bootstrap_extension_enable_listener_writer(nullptr));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_listener_writer_add_or_update",
       [] {
         uint64_t update_id = 1;
         EXPECT_EQ(envoy_dynamic_module_type_bootstrap_listener_writer_update_result_NotAllowed,
                   envoy_dynamic_module_callback_bootstrap_extension_listener_writer_add_or_update(
                       nullptr, {"listener", 8}, {nullptr, 0}, {nullptr, 0}, &update_id));
         EXPECT_EQ(0, update_id);
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_listener_writer_remove",
       [] {
         EXPECT_EQ(envoy_dynamic_module_type_bootstrap_listener_writer_removal_result_NotAllowed,
                   envoy_dynamic_module_callback_bootstrap_extension_listener_writer_remove(
                       nullptr, {"listener", 8}));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_enable_filter_chain_config_writer",
       [] {
         EXPECT_FALSE(
             envoy_dynamic_module_callback_bootstrap_extension_enable_filter_chain_config_writer(
                 nullptr));
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_add_or_update",
       [] {
         uint64_t update_id = 1;
         EXPECT_EQ(
             envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_result_NotAllowed,
             envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_add_or_update(
                 nullptr, {"chain", 5}, {nullptr, 0}, &update_id));
         EXPECT_EQ(0, update_id);
       }},
      {"envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_remove",
       [] {
         EXPECT_EQ(
             envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_removal_result_NotAllowed,
             envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_remove(
                 nullptr, {"chain", 5}));
       }},
  };
  for (const auto& [callback_name, call] : calls) {
    EXPECT_ENVOY_BUG(
        {
          std::thread thread(call);
          thread.join();
        },
        absl::StrCat(callback_name, " must be called on the main thread"));
  }
}

// Test that signal_init_complete off the main thread reports an Envoy bug and still signals, since
// Envoy cannot finish initializing without it.
TEST_F(BootstrapAbiImplTest, SignalInitCompleteOffMainThreadStillSignals) {
  std::vector<Init::TargetHandlePtr> init_target_handles;
  ON_CALL(context_.init_manager_, add(_)).WillByDefault([&](const Init::Target& target) {
    init_target_handles.push_back(target.createHandle("test"));
  });
  // The module does not signal from config_new with this configuration.
  auto config = newOptionalHooksConfig("run_on_all_workers_at_startup");
  ASSERT_EQ(1, init_target_handles.size());
  testing::StrictMock<Init::ExpectableWatcherImpl> init_watcher;
  init_target_handles[0]->initialize(init_watcher);
  void* config_ptr = config->thisAsVoidPtr();
  Event::PostCb posted;
#if defined(NDEBUG) || defined(ENVOY_CONFIG_COVERAGE)
  // Builds that keep running after an Envoy bug post the signal to the main thread.
  EXPECT_CALL(dispatcher_, post(_)).WillOnce([&posted](Event::PostCb cb) {
    posted = std::move(cb);
  });
#endif
  EXPECT_ENVOY_BUG(
      {
        std::thread thread([config_ptr] {
          envoy_dynamic_module_callback_bootstrap_extension_config_signal_init_complete(config_ptr);
        });
        thread.join();
      },
      "envoy_dynamic_module_callback_bootstrap_extension_config_signal_init_complete must be "
      "called on the main thread");
#if defined(NDEBUG) || defined(ENVOY_CONFIG_COVERAGE)
  ASSERT_NE(nullptr, posted);
  EXPECT_CALL(init_watcher, ready());
  posted();
#endif
}

// Test that a posted signal reaches a live configuration and does nothing once it is destroyed.
TEST_F(BootstrapAbiImplTest, PostedSignalInitCompleteReachesOnlyALiveConfiguration) {
  std::vector<Init::TargetHandlePtr> init_target_handles;
  ON_CALL(context_.init_manager_, add(_)).WillByDefault([&](const Init::Target& target) {
    init_target_handles.push_back(target.createHandle("test"));
  });
  for (const bool live : {true, false}) {
    // The module does not signal from config_new with this configuration.
    auto config = newOptionalHooksConfig("run_on_all_workers_at_startup");
    testing::StrictMock<Init::ExpectableWatcherImpl> init_watcher;
    init_target_handles.back()->initialize(init_watcher);
    Event::PostCb posted;
    EXPECT_CALL(dispatcher_, post(_)).WillOnce([&posted](Event::PostCb cb) {
      posted = std::move(cb);
    });
    config->postSignalInitComplete();
    if (live) {
      EXPECT_CALL(init_watcher, ready());
    } else {
      config.reset();
    }
    posted();
  }
}

// Test that timer_new off the main thread returns a timer without an Envoy timer behind it.
TEST_F(BootstrapAbiImplTest, TimerNewOffMainThreadFailsClosed) {
  auto config = newOptionalHooksConfig();
  void* config_ptr = config->thisAsVoidPtr();
  EXPECT_CALL(dispatcher_, createTimer_(_)).Times(0);
  EXPECT_ENVOY_BUG(
      {
        void* timer_ptr = nullptr;
        std::thread thread([&] {
          timer_ptr = envoy_dynamic_module_callback_bootstrap_extension_timer_new(config_ptr);
        });
        thread.join();
        EXPECT_NE(nullptr, timer_ptr);
        envoy_dynamic_module_callback_bootstrap_extension_timer_delete(timer_ptr);
      },
      "envoy_dynamic_module_callback_bootstrap_extension_timer_new must be called on the main "
      "thread");
}

// Test that the operations of a timer without an Envoy timer behind it do nothing.
TEST_F(BootstrapAbiImplTest, TimerWithoutEnvoyTimerDoesNothing) {
  auto config = newOptionalHooksConfig();
  auto* timer = new DynamicModuleBootstrapExtensionTimer(config->weak_from_this());
  envoy_dynamic_module_callback_bootstrap_extension_timer_enable(timer, 100);
  EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_timer_enabled(timer));
  envoy_dynamic_module_callback_bootstrap_extension_timer_disable(timer);
  envoy_dynamic_module_callback_bootstrap_extension_timer_delete(timer);
}

// Test that a callout failure reaches the module from a posted callback, and only while the config
// is alive.
TEST_F(BootstrapAbiImplTest, HttpCalloutFailureIsReportedFromAPostedCallback) {
  for (const bool destroy_config : {false, true}) {
    auto config = newOptionalHooksConfig();
    testing::NiceMock<Server::MockListenerManager> listener_manager;
    config->setListenerManager(listener_manager);
    testing::NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
    EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("test_cluster"))
        .WillOnce(testing::Return(&thread_local_cluster));
    Http::MockAsyncClientRequest request(&thread_local_cluster.async_client_);
    Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
    EXPECT_CALL(thread_local_cluster.async_client_, send_(_, _, _))
        .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                      const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
          callbacks_captured = &callbacks;
          return &request;
        });
    std::vector<envoy_dynamic_module_type_module_http_header> headers = {
        {":method", 7, "GET", 3},
        {":path", 5, "/test", 5},
        {"host", 4, "example.com", 11},
    };
    uint64_t callout_id = 0;
    EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success,
              envoy_dynamic_module_callback_bootstrap_extension_http_callout(
                  config->thisAsVoidPtr(), &callout_id, {"test_cluster", 12}, headers.data(),
                  headers.size(), {nullptr, 0}, 5000));
    ASSERT_NE(callbacks_captured, nullptr);

    Event::PostCb posted_cb;
    EXPECT_CALL(dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
      posted_cb = std::move(cb);
    });
    callbacks_captured->onFailure(request, Http::AsyncClient::FailureReason::Reset);
    const auto callout_done_count = optionalHooksFunction<size_t (*)()>(
        "bootstrap_optional_hooks_test_http_callout_done_count");
    EXPECT_EQ(0, callout_done_count());

    if (destroy_config) {
      config.reset();
    }
    posted_cb();
    EXPECT_EQ(destroy_config ? 0 : 1, callout_done_count());
    if (!destroy_config) {
      EXPECT_EQ(envoy_dynamic_module_type_http_callout_result_Reset,
                optionalHooksFunction<int (*)()>(
                    "bootstrap_optional_hooks_test_last_http_callout_result")());
    }
  }
}

// Test that the worker event runs on every worker thread, and that the done hook follows on the
// main thread.
TEST_F(BootstrapAbiImplTest, RunOnAllWorkersRunsTheWorkerAndDoneHooks) {
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  runThreadLocalCallbacksOnAWorker();

  EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(
      config->thisAsVoidPtr(), 7));
  EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(
      config->thisAsVoidPtr(), 8));
  EXPECT_EQ(
      2, optionalHooksFunction<size_t (*)()>("bootstrap_optional_hooks_test_worker_event_count")());
  EXPECT_EQ(8, optionalHooksFunction<uint64_t (*)()>(
                   "bootstrap_optional_hooks_test_last_worker_event_id")());
  EXPECT_EQ(2, optionalHooksFunction<size_t (*)()>("bootstrap_optional_hooks_test_done_count")());
  EXPECT_EQ(8, optionalHooksFunction<uint64_t (*)()>(
                   "bootstrap_optional_hooks_test_last_done_event_id")());
}

// Test that the done hook follows even when the module does not implement the worker event hook.
TEST_F(BootstrapAbiImplTest, RunOnAllWorkersRunsTheDoneHookWithoutAWorkerHook) {
  auto config = newOptionalHooksConfig();
  config->on_bootstrap_extension_worker_event_ = nullptr;
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  runThreadLocalCallbacksOnAWorker();
  EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(
      config->thisAsVoidPtr(), 5));
  EXPECT_EQ(
      0, optionalHooksFunction<size_t (*)()>("bootstrap_optional_hooks_test_worker_event_count")());
  EXPECT_EQ(1, optionalHooksFunction<size_t (*)()>("bootstrap_optional_hooks_test_done_count")());
  EXPECT_EQ(5, optionalHooksFunction<uint64_t (*)()>(
                   "bootstrap_optional_hooks_test_last_done_event_id")());
}

// Test that the main thread does not run the worker event.
TEST_F(BootstrapAbiImplTest, RunOnAllWorkersSkipsTheMainThread) {
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);

  EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(
      config->thisAsVoidPtr(), 7));
  EXPECT_EQ(
      0, optionalHooksFunction<size_t (*)()>("bootstrap_optional_hooks_test_worker_event_count")());
  EXPECT_EQ(1, optionalHooksFunction<size_t (*)()>("bootstrap_optional_hooks_test_done_count")());
}

// Test that a module without the optional hooks can still post events.
TEST_F(BootstrapAbiImplTest, RunOnAllWorkersWithoutHooks) {
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);
  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);
  runThreadLocalCallbacksOnAWorker();
  EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(
      config.value()->thisAsVoidPtr(), 1));
}

// Test that events are refused before the server is initialized and after shutdown began, and that
// a worker still runs an event in flight after shutdown began but the done hook does not.
TEST_F(BootstrapAbiImplTest, RunOnAllWorkersRefusedOutsideTheServerLifetime) {
  auto config = newOptionalHooksConfig();
  void* config_ptr = config->thisAsVoidPtr();
  EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(config_ptr, 1));

  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  std::function<void()> worker_cb;
  std::function<void()> done_cb;
  EXPECT_CALL(context_.thread_local_, runOnAllThreads(_, _))
      .WillOnce([&](std::function<void()> cb, std::function<void()> main_callback) {
        worker_cb = std::move(cb);
        done_cb = std::move(main_callback);
      });
  EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(config_ptr, 2));
  config->onShutdown();
  std::thread worker(worker_cb);
  worker.join();
  done_cb();
  EXPECT_EQ(
      1, optionalHooksFunction<size_t (*)()>("bootstrap_optional_hooks_test_worker_event_count")());
  EXPECT_EQ(0, optionalHooksFunction<size_t (*)()>("bootstrap_optional_hooks_test_done_count")());
  EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(config_ptr, 3));
}

// Test that an event in flight does not complete once the configuration is destroyed.
TEST_F(BootstrapAbiImplTest, RunOnAllWorkersDoneDoesNotRunOnceTheConfigIsDestroyed) {
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  std::function<void()> done_cb;
  EXPECT_CALL(context_.thread_local_, runOnAllThreads(_, _))
      .WillOnce([&](std::function<void()>, std::function<void()> main_callback) {
        done_cb = std::move(main_callback);
      });
  EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(
      config->thisAsVoidPtr(), 1));
  // Load the accessor first so that the module stays loaded once the configuration is gone.
  const auto done_count =
      optionalHooksFunction<size_t (*)()>("bootstrap_optional_hooks_test_done_count");
  config.reset();
  done_cb();
  EXPECT_EQ(0, done_count());
}

// Test that the callbacks that use the server context are refused once the extension is destroyed,
// for example from the module's destroy hooks, since the server destroys its context before its
// bootstrap extensions.
TEST_F(BootstrapAbiImplTest, ServerCallbacksRefusedOnceTheExtensionIsDestroyed) {
  auto config = newOptionalHooksConfig();
  auto extension = std::make_unique<DynamicModuleBootstrapExtension>(config);
  ASSERT_TRUE(extension->initializeInModuleExtension());
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  extension.reset();

  EXPECT_CALL(context_, clusterManager()).Times(0);
  EXPECT_CALL(context_, admin()).Times(0);
  EXPECT_CALL(context_, options()).Times(0);
  void* config_ptr = config->thisAsVoidPtr();
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {":method", 7, "GET", 3}, {":path", 5, "/", 1}, {"host", 4, "example.com", 11}};
  uint64_t callout_id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound,
            envoy_dynamic_module_callback_bootstrap_extension_http_callout(
                config_ptr, &callout_id, {"cluster", 7}, headers.data(), headers.size(),
                {nullptr, 0}, 1000));
  envoy_dynamic_module_callback_bootstrap_extension_get_active_resource_names(
      config_ptr, envoy_dynamic_module_type_bootstrap_active_resource_kind_Cluster,
      [](envoy_dynamic_module_type_envoy_buffer, void*) { FAIL(); }, nullptr);
  EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_register_admin_handler(
      config_ptr, {"/test_admin", 11}, {"help", 4}, true, false));
  EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_remove_admin_handler(
      config_ptr, {"/test_admin", 11}));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_lifecycle(config_ptr));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_bootstrap_extension_enable_listener_lifecycle(config_ptr));
}

// Test that the cluster writer callbacks are refused until the module enables the cluster writer.
TEST_F(BootstrapAbiImplTest, ClusterWriterNotAllowedUntilEnabled) {
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  uint64_t update_id = 1;
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_cluster_writer_update_result_NotAllowed,
            envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_add_or_update(
                config->thisAsVoidPtr(), {"writer.a", 8}, {nullptr, 0}, {nullptr, 0}, &update_id));
  EXPECT_EQ(0, update_id);
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_cluster_writer_removal_result_NotAllowed,
            envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_remove(
                config->thisAsVoidPtr(), {"writer.a", 8}));
  EXPECT_EQ(nullptr, config->cluster_writer_);
}

// Test that the module enables the cluster writer at most once and not once shutdown began, and
// that a writer enabled before the server is initialized adds its init target then.
TEST_F(BootstrapAbiImplTest, EnableClusterWriter) {
  std::vector<std::string> init_target_names;
  ON_CALL(context_.init_manager_, add(_)).WillByDefault([&](const Init::Target& target) {
    init_target_names.emplace_back(target.name());
  });
  auto config = newOptionalHooksConfig();
  // The writer creates its schedulable callbacks when the module enables it.
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_writer(
      config->thisAsVoidPtr()));
  EXPECT_NE(nullptr, config->cluster_writer_);
  EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_writer(
      config->thisAsVoidPtr()));
  EXPECT_THAT(init_target_names, testing::ElementsAre("target dynamic_modules_bootstrap"));
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  EXPECT_THAT(init_target_names,
              testing::ElementsAre("target dynamic_modules_bootstrap",
                                   "target dynamic_modules_bootstrap_cluster_writer:test"));

  auto shut_down_config = newOptionalHooksConfig();
  shut_down_config->onShutdown();
  EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_writer(
      shut_down_config->thisAsVoidPtr()));
  EXPECT_EQ(nullptr, shut_down_config->cluster_writer_);
}

// Test that a write through the callbacks is applied once Envoy initialized its clusters, that its
// outcome reaches the done hook of the module, and that shutdown stops the writer.
TEST_F(BootstrapAbiImplTest, ClusterWriterReportsOutcomesToTheModule) {
  std::vector<Init::TargetHandlePtr> init_target_handles;
  ON_CALL(context_.init_manager_, add(_)).WillByDefault([&](const Init::Target& target) {
    init_target_handles.push_back(target.createHandle("test"));
  });
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  // The writer creates its apply callback first, and the newest expectation matches first.
  auto* deliver_callback =
      new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  auto* apply_callback =
      new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  ASSERT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_writer(
      config->thisAsVoidPtr()));

  envoy::config::cluster::v3::Cluster cluster;
  cluster.set_name("writer.a");
  std::string serialized_cluster;
  ASSERT_TRUE(cluster.SerializeToString(&serialized_cluster));
  uint64_t update_id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_cluster_writer_update_result_Success,
            envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_add_or_update(
                config->thisAsVoidPtr(), {"writer.a", 8},
                {serialized_cluster.data(), serialized_cluster.size()}, {"v1", 2}, &update_id));
  EXPECT_EQ(1, update_id);

  // The writer registers its init target after the one of the extension.
  ASSERT_EQ(2, init_target_handles.size());
  testing::NiceMock<Init::ExpectableWatcherImpl> init_watcher;
  init_target_handles[1]->initialize(init_watcher);
  EXPECT_CALL(context_.cluster_manager_, addOrUpdateCluster(_, "v1", true))
      .WillOnce(testing::Return(false));
  apply_callback->invokeCallback();
  deliver_callback->invokeCallback();

  EXPECT_EQ(
      1, optionalHooksFunction<size_t (*)()>("bootstrap_optional_hooks_test_update_done_count")());
  EXPECT_EQ(
      1, optionalHooksFunction<uint64_t (*)()>("bootstrap_optional_hooks_test_last_update_id")());
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_cluster_writer_update_status_Active,
            optionalHooksFunction<int (*)()>("bootstrap_optional_hooks_test_last_update_status")());
  EXPECT_STREQ("writer.a", optionalHooksFunction<const char* (*)()>(
                               "bootstrap_optional_hooks_test_last_update_cluster_name")());
  EXPECT_STREQ("", optionalHooksFunction<const char* (*)()>(
                       "bootstrap_optional_hooks_test_last_update_error_details")());
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_cluster_writer_removal_result_Success,
            envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_remove(
                config->thisAsVoidPtr(), {"writer.a", 8}));

  config->onShutdown();
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_cluster_writer_update_result_NotAllowed,
            envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_add_or_update(
                config->thisAsVoidPtr(), {"writer.a", 8},
                {serialized_cluster.data(), serialized_cluster.size()}, {"v1", 2}, &update_id));
}

// Test that the listener writer callbacks are refused until the module enables the listener
// writer.
TEST_F(BootstrapAbiImplTest, ListenerWriterNotAllowedUntilEnabled) {
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  uint64_t update_id = 1;
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_listener_writer_update_result_NotAllowed,
            envoy_dynamic_module_callback_bootstrap_extension_listener_writer_add_or_update(
                config->thisAsVoidPtr(), {"writer.a", 8}, {nullptr, 0}, {nullptr, 0}, &update_id));
  EXPECT_EQ(0, update_id);
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_listener_writer_removal_result_NotAllowed,
            envoy_dynamic_module_callback_bootstrap_extension_listener_writer_remove(
                config->thisAsVoidPtr(), {"writer.a", 8}));
  EXPECT_EQ(nullptr, config->listener_writer_);
}

// Test that the module enables the listener writer at most once and not once shutdown began, and
// that a writer enabled before the server is initialized adds its init target then.
TEST_F(BootstrapAbiImplTest, EnableListenerWriter) {
  std::vector<std::string> init_target_names;
  ON_CALL(context_.init_manager_, add(_)).WillByDefault([&](const Init::Target& target) {
    init_target_names.emplace_back(target.name());
  });
  auto config = newOptionalHooksConfig();
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_enable_listener_writer(
      config->thisAsVoidPtr()));
  EXPECT_NE(nullptr, config->listener_writer_);
  EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_enable_listener_writer(
      config->thisAsVoidPtr()));
  EXPECT_THAT(init_target_names, testing::ElementsAre("target dynamic_modules_bootstrap"));
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  EXPECT_THAT(init_target_names,
              testing::ElementsAre("target dynamic_modules_bootstrap",
                                   "target dynamic_modules_bootstrap_listener_writer:test"));

  auto shut_down_config = newOptionalHooksConfig();
  shut_down_config->onShutdown();
  EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_enable_listener_writer(
      shut_down_config->thisAsVoidPtr()));
  EXPECT_EQ(nullptr, shut_down_config->listener_writer_);
}

// Test that the init target of the listener writer waits for the module to signal that its
// initialization is complete.
TEST_F(BootstrapAbiImplTest, ListenerWriterInitTargetWaitsForTheModule) {
  std::vector<Init::TargetHandlePtr> init_target_handles;
  ON_CALL(context_.init_manager_, add(_)).WillByDefault([&](const Init::Target& target) {
    init_target_handles.push_back(target.createHandle("test"));
  });
  // The module does not signal from config_new with this configuration.
  auto config = newOptionalHooksConfig("run_on_all_workers_at_startup");
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  ASSERT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_enable_listener_writer(
      config->thisAsVoidPtr()));
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  ASSERT_EQ(2, init_target_handles.size());
  testing::StrictMock<Init::ExpectableWatcherImpl> init_watcher;
  init_target_handles[1]->initialize(init_watcher);
  EXPECT_CALL(init_watcher, ready());
  config->signalInitComplete();
}

// Test that a write through the callbacks is applied once Envoy initializes its listeners, that its
// outcome reaches the done hook of the module, and that shutdown stops the writer.
TEST_F(BootstrapAbiImplTest, ListenerWriterReportsOutcomesToTheModule) {
  std::vector<Init::TargetHandlePtr> init_target_handles;
  ON_CALL(context_.init_manager_, add(_)).WillByDefault([&](const Init::Target& target) {
    init_target_handles.push_back(target.createHandle("test"));
  });
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  ON_CALL(listener_manager, isWorkerStarted()).WillByDefault(testing::Return(true));
  Server::ListenerUpdateCallbacks* listener_update_callbacks = nullptr;
  ON_CALL(listener_manager, addListenerUpdateCallbacks_(_))
      .WillByDefault([&](Server::ListenerUpdateCallbacks& callbacks) {
        listener_update_callbacks = &callbacks;
        return nullptr;
      });
  config->setListenerManager(listener_manager);
  // The writer creates its apply callback first, and the newest expectation matches first.
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  auto* deliver_callback =
      new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  auto* apply_callback =
      new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  ASSERT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_enable_listener_writer(
      config->thisAsVoidPtr()));

  envoy::config::listener::v3::Listener listener;
  listener.set_name("writer.a");
  envoy::config::core::v3::SocketAddress* socket_address =
      listener.mutable_address()->mutable_socket_address();
  socket_address->set_address("127.0.0.1");
  socket_address->set_port_value(0);
  std::string serialized_listener;
  ASSERT_TRUE(listener.SerializeToString(&serialized_listener));
  uint64_t update_id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_listener_writer_update_result_Success,
            envoy_dynamic_module_callback_bootstrap_extension_listener_writer_add_or_update(
                config->thisAsVoidPtr(), {"writer.a", 8},
                {serialized_listener.data(), serialized_listener.size()}, {"v1", 2}, &update_id));
  EXPECT_EQ(1, update_id);

  // The writer registers its init target after the one of the extension. The module signaled
  // before it wrote the listener, so the write does not hold back Envoy.
  ASSERT_EQ(2, init_target_handles.size());
  testing::StrictMock<Init::ExpectableWatcherImpl> init_watcher;
  EXPECT_CALL(init_watcher, ready());
  init_target_handles[1]->initialize(init_watcher);
  ASSERT_NE(nullptr, listener_update_callbacks);
  testing::NiceMock<Network::MockListenerConfig> listener_config;
  EXPECT_CALL(listener_manager, addOrUpdateListener(_, "v1", true))
      .WillOnce([&](const envoy::config::listener::v3::Listener& written_listener,
                    const std::string&, bool) -> absl::StatusOr<bool> {
        listener_update_callbacks->onListenerAddOrUpdate(written_listener.name(), listener_config);
        return true;
      });
  apply_callback->invokeCallback();
  deliver_callback->invokeCallback();

  EXPECT_EQ(1, optionalHooksFunction<size_t (*)()>(
                   "bootstrap_optional_hooks_test_listener_update_done_count")());
  EXPECT_EQ(1, optionalHooksFunction<uint64_t (*)()>(
                   "bootstrap_optional_hooks_test_last_listener_update_id")());
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_listener_writer_update_status_Active,
            optionalHooksFunction<int (*)()>(
                "bootstrap_optional_hooks_test_last_listener_update_status")());
  EXPECT_STREQ("writer.a", optionalHooksFunction<const char* (*)()>(
                               "bootstrap_optional_hooks_test_last_listener_update_name")());
  EXPECT_STREQ("", optionalHooksFunction<const char* (*)()>(
                       "bootstrap_optional_hooks_test_last_listener_update_error_details")());
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_listener_writer_removal_result_Success,
            envoy_dynamic_module_callback_bootstrap_extension_listener_writer_remove(
                config->thisAsVoidPtr(), {"writer.a", 8}));

  config->onShutdown();
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_listener_writer_update_result_NotAllowed,
            envoy_dynamic_module_callback_bootstrap_extension_listener_writer_add_or_update(
                config->thisAsVoidPtr(), {"writer.a", 8},
                {serialized_listener.data(), serialized_listener.size()}, {"v1", 2}, &update_id));
}

// Test that the listener writer of a module without the done hook applies writes and keeps no
// outcomes.
TEST_F(BootstrapAbiImplTest, ListenerWriterWithoutTheDoneHookKeepsNoOutcomes) {
  std::vector<Init::TargetHandlePtr> init_target_handles;
  ON_CALL(context_.init_manager_, add(_)).WillByDefault([&](const Init::Target& target) {
    init_target_handles.push_back(target.createHandle("test"));
  });
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);
  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);
  // The writer creates its apply callback first, and the newest expectation matches first.
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  auto* deliver_callback =
      new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  auto* apply_callback =
      new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  ASSERT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_enable_listener_writer(
      config.value()->thisAsVoidPtr()));

  // The empty listener is not named writer.a, so the write fails when it is applied.
  uint64_t update_id = 0;
  EXPECT_EQ(
      envoy_dynamic_module_type_bootstrap_listener_writer_update_result_Success,
      envoy_dynamic_module_callback_bootstrap_extension_listener_writer_add_or_update(
          config.value()->thisAsVoidPtr(), {"writer.a", 8}, {nullptr, 0}, {"v1", 2}, &update_id));
  EXPECT_EQ(1, update_id);
  ASSERT_EQ(2, init_target_handles.size());
  testing::NiceMock<Init::ExpectableWatcherImpl> init_watcher;
  init_target_handles[1]->initialize(init_watcher);
  apply_callback->invokeCallback();
  EXPECT_FALSE(deliver_callback->enabled_);
  config.value()->onShutdown();
}

// Test that the filter chain config writer callbacks are refused until the module enables the
// filter chain config writer.
TEST_F(BootstrapAbiImplTest, FilterChainConfigWriterNotAllowedUntilEnabled) {
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  uint64_t update_id = 1;
  EXPECT_EQ(
      envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_result_NotAllowed,
      envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_add_or_update(
          config->thisAsVoidPtr(), {"writer.a", 8}, {nullptr, 0}, &update_id));
  EXPECT_EQ(0, update_id);
  EXPECT_EQ(
      envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_removal_result_NotAllowed,
      envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_remove(
          config->thisAsVoidPtr(), {"writer.a", 8}));
  EXPECT_EQ(nullptr, config->filter_chain_config_writer_);
}

// Test that the module enables the filter chain config writer at most once and not once shutdown
// began, and that a writer enabled before the server is initialized adds its init target then.
TEST_F(BootstrapAbiImplTest, EnableFilterChainConfigWriter) {
  std::vector<std::string> init_target_names;
  ON_CALL(context_.init_manager_, add(_)).WillByDefault([&](const Init::Target& target) {
    init_target_names.emplace_back(target.name());
  });
  auto config = newOptionalHooksConfig();
  // The writer creates its schedulable callbacks when the module enables it.
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  EXPECT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_enable_filter_chain_config_writer(
      config->thisAsVoidPtr()));
  EXPECT_NE(nullptr, config->filter_chain_config_writer_);
  EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_enable_filter_chain_config_writer(
      config->thisAsVoidPtr()));
  EXPECT_THAT(init_target_names, testing::ElementsAre("target dynamic_modules_bootstrap"));
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  EXPECT_THAT(
      init_target_names,
      testing::ElementsAre("target dynamic_modules_bootstrap",
                           "target dynamic_modules_bootstrap_filter_chain_config_writer:test"));

  auto shut_down_config = newOptionalHooksConfig();
  shut_down_config->onShutdown();
  EXPECT_FALSE(envoy_dynamic_module_callback_bootstrap_extension_enable_filter_chain_config_writer(
      shut_down_config->thisAsVoidPtr()));
  EXPECT_EQ(nullptr, shut_down_config->filter_chain_config_writer_);
}

// Test that a write through the callbacks is applied once Envoy initialized its clusters, that its
// outcome reaches the done hook of the module, and that shutdown stops the writer.
TEST_F(BootstrapAbiImplTest, FilterChainConfigWriterReportsOutcomesToTheModule) {
  std::vector<Init::TargetHandlePtr> init_target_handles;
  ON_CALL(context_.init_manager_, add(_)).WillByDefault([&](const Init::Target& target) {
    init_target_handles.push_back(target.createHandle("test"));
  });
  auto config = newOptionalHooksConfig();
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config->setListenerManager(listener_manager);
  // The writer creates its apply callback first, and the newest expectation matches first.
  auto* deliver_callback =
      new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  auto* apply_callback =
      new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  ASSERT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_enable_filter_chain_config_writer(
      config->thisAsVoidPtr()));

  envoy::config::listener::v3::FilterChain filter_chain;
  filter_chain.set_name("writer.a");
  std::string serialized_filter_chain;
  ASSERT_TRUE(filter_chain.SerializeToString(&serialized_filter_chain));
  uint64_t update_id = 0;
  EXPECT_EQ(
      envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_result_Success,
      envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_add_or_update(
          config->thisAsVoidPtr(), {"writer.a", 8},
          {serialized_filter_chain.data(), serialized_filter_chain.size()}, &update_id));
  EXPECT_EQ(1, update_id);

  // The writer registers its init target after the one of the extension.
  ASSERT_EQ(2, init_target_handles.size());
  testing::NiceMock<Init::ExpectableWatcherImpl> init_watcher;
  init_target_handles[1]->initialize(init_watcher);
  EXPECT_CALL(listener_manager, addOrUpdateFilterChain(_)).WillOnce(testing::Return(false));
  apply_callback->invokeCallback();
  deliver_callback->invokeCallback();

  EXPECT_EQ(1, optionalHooksFunction<size_t (*)()>(
                   "bootstrap_optional_hooks_test_filter_chain_update_done_count")());
  EXPECT_EQ(1, optionalHooksFunction<uint64_t (*)()>(
                   "bootstrap_optional_hooks_test_last_filter_chain_update_id")());
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_status_Active,
            optionalHooksFunction<int (*)()>(
                "bootstrap_optional_hooks_test_last_filter_chain_update_status")());
  EXPECT_STREQ("writer.a", optionalHooksFunction<const char* (*)()>(
                               "bootstrap_optional_hooks_test_last_filter_chain_update_name")());
  EXPECT_STREQ("", optionalHooksFunction<const char* (*)()>(
                       "bootstrap_optional_hooks_test_last_filter_chain_update_error_details")());
  EXPECT_EQ(envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_removal_result_Success,
            envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_remove(
                config->thisAsVoidPtr(), {"writer.a", 8}));

  config->onShutdown();
  EXPECT_EQ(
      envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_result_NotAllowed,
      envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_add_or_update(
          config->thisAsVoidPtr(), {"writer.a", 8},
          {serialized_filter_chain.data(), serialized_filter_chain.size()}, &update_id));
}

// Test that the filter chain config writer of a module without the done hook applies writes and
// keeps no outcomes.
TEST_F(BootstrapAbiImplTest, FilterChainConfigWriterWithoutTheDoneHookKeepsNoOutcomes) {
  std::vector<Init::TargetHandlePtr> init_target_handles;
  ON_CALL(context_.init_manager_, add(_)).WillByDefault([&](const Init::Target& target) {
    init_target_handles.push_back(target.createHandle("test"));
  });
  auto dynamic_module =
      Extensions::DynamicModules::newDynamicModule(testDataDir() + "/libbootstrap_no_op.so", false);
  ASSERT_OK(dynamic_module);
  auto config = newDynamicModuleBootstrapExtensionConfig("test", "config", DefaultMetricsNamespace,
                                                         std::move(dynamic_module.value()),
                                                         dispatcher_, context_, context_.store_);
  ASSERT_OK(config);
  testing::NiceMock<Server::MockListenerManager> listener_manager;
  config.value()->setListenerManager(listener_manager);
  // The writer creates its apply callback first, and the newest expectation matches first.
  auto* deliver_callback =
      new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  auto* apply_callback =
      new testing::NiceMock<Event::MockSchedulableCallback>(&context_.dispatcher_);
  ASSERT_TRUE(envoy_dynamic_module_callback_bootstrap_extension_enable_filter_chain_config_writer(
      config.value()->thisAsVoidPtr()));

  // The empty filter chain is not named writer.a, so the write fails when it is applied.
  uint64_t update_id = 0;
  EXPECT_EQ(
      envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_result_Success,
      envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_add_or_update(
          config.value()->thisAsVoidPtr(), {"writer.a", 8}, {nullptr, 0}, &update_id));
  EXPECT_EQ(1, update_id);
  ASSERT_EQ(2, init_target_handles.size());
  testing::NiceMock<Init::ExpectableWatcherImpl> init_watcher;
  init_target_handles[1]->initialize(init_watcher);
  apply_callback->invokeCallback();
  EXPECT_FALSE(deliver_callback->enabled_);
  config.value()->onShutdown();
}

} // namespace DynamicModules
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy

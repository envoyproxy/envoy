#include <atomic>
#include <thread>
#include <vector>

#include "source/extensions/bootstrap/dynamic_modules/extension.h"
#include "source/extensions/bootstrap/dynamic_modules/extension_config.h"
#include "source/extensions/dynamic_modules/abi/abi.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/filesystem/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/secret/mocks.h"
#include "test/mocks/server/admin_stream.h"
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
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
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

  DynamicModuleBootstrapExtensionConfigSharedPtr newOptionalHooksConfig() {
    auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
        testDataDir() + "/libbootstrap_no_op.so", false);
    EXPECT_TRUE(dynamic_module.ok());
    auto config = newDynamicModuleBootstrapExtensionConfig(
        "test", "config", DefaultMetricsNamespace, std::move(dynamic_module.value()), dispatcher_,
        context_, context_.store_);
    EXPECT_TRUE(config.ok());
    return config.value();
  }

  testing::NiceMock<Event::MockDispatcher> dispatcher_;
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context_;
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
  EXPECT_CALL(dispatcher_, post(_)).WillOnce(testing::Invoke([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  }));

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
  EXPECT_CALL(dispatcher_, post(_)).WillOnce(testing::Invoke([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  }));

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
      .WillOnce(testing::Invoke(
          [&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
              const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
            callbacks_captured = &callbacks;
            return &request;
          }));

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
      .WillOnce(testing::Invoke(
          [&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
              const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
            callbacks_captured = &callbacks;
            return &request;
          }));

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
      .WillOnce(testing::Invoke(
          [&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
              const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
            callbacks_captured = &callbacks;
            return &request;
          }));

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
      .WillOnce(testing::Invoke(
          [&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
              const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
            callbacks_captured = &callbacks;
            return &request;
          }));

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
      .WillOnce(testing::Invoke(
          [&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
              const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
            callbacks_captured = &callbacks;
            return &request;
          }));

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
      .WillOnce(testing::Invoke(
          [&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& callbacks,
              const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
            captured_body = message->body().toString();
            callbacks_captured = &callbacks;
            return &request;
          }));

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
  EXPECT_EQ(gauge_id_0, 1u);
  EXPECT_EQ(gauge_id_1, 2u);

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
    EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(testing::Invoke([&](Event::TimerCb cb) {
      captured_timer_cb = std::move(cb);
      return new testing::NiceMock<Event::MockTimer>();
    }));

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
      .WillOnce(testing::Invoke(
          [&](absl::string_view, uint32_t, Filesystem::Watcher::OnChangedCb cb) -> absl::Status {
            captured_cb = std::move(cb);
            return absl::OkStatus();
          }));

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
    EXPECT_CALL(dispatcher_, createFilesystemWatcher_())
        .WillOnce(testing::Invoke([&]() -> Filesystem::Watcher* {
          auto* mock_watcher = new testing::NiceMock<Filesystem::MockWatcher>();
          EXPECT_CALL(*mock_watcher, addWatch(_, _, _))
              .WillOnce(testing::Invoke([&](absl::string_view, uint32_t,
                                            Filesystem::Watcher::OnChangedCb cb) -> absl::Status {
                captured_cb = std::move(cb);
                return absl::OkStatus();
              }));
          return mock_watcher;
        }));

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
      .WillOnce(
          testing::Invoke([&](const std::string&, const std::string&, Server::Admin::HandlerCb cb,
                              bool, bool, const Server::Admin::ParamDescriptorVec&) -> bool {
            captured_handler = std::move(cb);
            return true;
          }));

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

} // namespace DynamicModules
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy

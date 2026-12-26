#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>

#include "envoy/api/api.h"
#include "envoy/event/dispatcher.h"
#include "envoy/event/dispatcher_thread_deletable.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/filters/network/dynamic_modules/filter.h"
#include "source/extensions/filters/network/dynamic_modules/filter_config.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace NetworkFilters {

class DynamicModuleNetworkFilterTest : public Event::TestUsingSimulatedTime, public testing::Test {
public:
  void SetUp() override {
    auto dynamic_module = newDynamicModule(testSharedObjectPath("network_no_op", "c"), false);
    EXPECT_OK(dynamic_module);

    auto filter_config_or_status = newDynamicModuleNetworkFilterConfig(
        "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
        cluster_manager_, *stats_.rootScope(), main_thread_dispatcher_);
    EXPECT_OK(filter_config_or_status);
    filter_config_ = filter_config_or_status.value();

    ON_CALL(connection_, dispatcher()).WillByDefault(testing::ReturnRef(worker_thread_dispatcher_));
    ON_CALL(read_callbacks_, connection()).WillByDefault(testing::ReturnRef(connection_));
    ON_CALL(read_callbacks_, readBuffer())
        .WillByDefault(testing::Return(makeOptRef<Buffer::Instance>(connection_read_buffer_)));
  }

  Stats::IsolatedStoreImpl stats_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  DynamicModuleNetworkFilterConfigSharedPtr filter_config_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  NiceMock<Event::MockDispatcher> worker_thread_dispatcher_{"worker_0"};
  NiceMock<Network::MockReadFilterCallbacks> read_callbacks_;
  NiceMock<Network::MockConnection> connection_;
  Buffer::OwnedImpl connection_read_buffer_;
};

namespace {
struct TimerFiredCall {
  void* filter_envoy_ptr;
  const void* filter_module_ptr;
  void* timer_ptr;
};
std::vector<TimerFiredCall> g_timer_fired_calls;

void recordTimerFired(envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
                      envoy_dynamic_module_type_network_filter_module_ptr filter_module_ptr,
                      envoy_dynamic_module_type_network_filter_timer_module_ptr timer_ptr) {
  g_timer_fired_calls.push_back({filter_envoy_ptr, filter_module_ptr, timer_ptr});
}
} // namespace

TEST_F(DynamicModuleNetworkFilterTest, TimerFiresModuleHook) {
  g_timer_fired_calls.clear();
  filter_config_->on_network_filter_timer_fired_ = recordTimerFired;
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter->initializeReadFilterCallbacks(read_callbacks_);
  EXPECT_EQ(Network::FilterStatus::Continue, filter->onNewConnection());

  auto* mock_timer = new NiceMock<Event::MockTimer>(&worker_thread_dispatcher_);
  auto* timer = envoy_dynamic_module_callback_network_filter_timer_new(filter.get());
  ASSERT_NE(nullptr, timer);

  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_timer_enabled(timer));
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(25), testing::_));
  envoy_dynamic_module_callback_network_filter_timer_enable(timer, 25);
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_timer_enabled(timer));

  mock_timer->invokeCallback();
  ASSERT_EQ(1, g_timer_fired_calls.size());
  EXPECT_EQ(filter.get(), g_timer_fired_calls[0].filter_envoy_ptr);
  EXPECT_NE(nullptr, g_timer_fired_calls[0].filter_module_ptr);
  EXPECT_EQ(timer, g_timer_fired_calls[0].timer_ptr);

  // One-shot semantics: firing leaves the timer disarmed until the module re-arms it.
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_timer_enabled(timer));

  EXPECT_CALL(*mock_timer, disableTimer());
  envoy_dynamic_module_callback_network_filter_timer_disable(timer);

  // The test thread is treated as the main thread, so release the wrapper directly.
  delete static_cast<DynamicModuleNetworkFilterTimer*>(timer);
}

TEST_F(DynamicModuleNetworkFilterTest, TimerFiredWithoutModuleHookIsNoOp) {
  g_timer_fired_calls.clear();
  filter_config_->on_network_filter_timer_fired_ = nullptr;
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter->initializeReadFilterCallbacks(read_callbacks_);
  EXPECT_EQ(Network::FilterStatus::Continue, filter->onNewConnection());

  auto* mock_timer = new NiceMock<Event::MockTimer>(&worker_thread_dispatcher_);
  auto* timer = envoy_dynamic_module_callback_network_filter_timer_new(filter.get());
  ASSERT_NE(nullptr, timer);
  mock_timer->enabled_ = true;
  mock_timer->invokeCallback();
  EXPECT_TRUE(g_timer_fired_calls.empty());
  delete static_cast<DynamicModuleNetworkFilterTimer*>(timer);
}

TEST_F(DynamicModuleNetworkFilterTest, TimerNewReturnsNullBeforeCallbacksAreSet) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_network_filter_timer_new(filter.get()));
}

// A module may delete a timer after the filter is gone. The filter disarms and detaches it on
// destruction so that neither the deletion nor a late fire touches the freed filter.
TEST_F(DynamicModuleNetworkFilterTest, TimerOutlivingFilterIsDisarmedAndDetached) {
  g_timer_fired_calls.clear();
  filter_config_->on_network_filter_timer_fired_ = recordTimerFired;
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter->initializeReadFilterCallbacks(read_callbacks_);
  EXPECT_EQ(Network::FilterStatus::Continue, filter->onNewConnection());

  auto* mock_timer = new NiceMock<Event::MockTimer>(&worker_thread_dispatcher_);
  auto* timer = envoy_dynamic_module_callback_network_filter_timer_new(filter.get());
  ASSERT_NE(nullptr, timer);
  envoy_dynamic_module_callback_network_filter_timer_enable(timer, 25);

  EXPECT_CALL(*mock_timer, disableTimer());
  filter.reset();

  // A fire that was already queued is dropped.
  mock_timer->enabled_ = true;
  mock_timer->invokeCallback();
  EXPECT_TRUE(g_timer_fired_calls.empty());

  // The timer of a destroyed filter stays disarmed.
  EXPECT_CALL(*mock_timer, enableTimer(testing::_, testing::_)).Times(0);
  envoy_dynamic_module_callback_network_filter_timer_enable(timer, 25);
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_timer_enabled(timer));
  delete static_cast<DynamicModuleNetworkFilterTimer*>(timer);
}

TEST_F(DynamicModuleNetworkFilterTest, TimerEnableClampsHugeDelay) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter->initializeReadFilterCallbacks(read_callbacks_);
  auto* mock_timer = new NiceMock<Event::MockTimer>(&worker_thread_dispatcher_);
  auto* timer = envoy_dynamic_module_callback_network_filter_timer_new(filter.get());
  ASSERT_NE(nullptr, timer);
  EXPECT_CALL(*mock_timer,
              enableTimer(std::chrono::milliseconds(std::chrono::hours(24 * 365)), testing::_));
  envoy_dynamic_module_callback_network_filter_timer_enable(timer, UINT64_MAX);
  delete static_cast<DynamicModuleNetworkFilterTimer*>(timer);
}

// A real worker thread, unlike the test thread, may delete a timer through the ABI.
TEST_F(DynamicModuleNetworkFilterTest, TimerCreateArmAndDeleteOnWorkerThread) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter->initializeReadFilterCallbacks(read_callbacks_);
  auto* mock_timer = new NiceMock<Event::MockTimer>(&worker_thread_dispatcher_);
  bool timer_destroyed = false;
  mock_timer->timer_destroyed_ = &timer_destroyed;

  auto thread = Thread::threadFactoryForTest().createThread([&]() {
    auto* timer = envoy_dynamic_module_callback_network_filter_timer_new(filter.get());
    ASSERT_NE(nullptr, timer);
    envoy_dynamic_module_callback_network_filter_timer_enable(timer, 25);
    EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_timer_enabled(timer));
    envoy_dynamic_module_callback_network_filter_timer_disable(timer);
    EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_timer_enabled(timer));
    EXPECT_FALSE(timer_destroyed);
    envoy_dynamic_module_callback_network_filter_timer_delete(timer);
  });
  thread->join();
  EXPECT_TRUE(timer_destroyed);
  // The filter no longer tracks the deleted timer, so destroying it has nothing left to detach.
  filter.reset();
}

// A timer that has fired is deleted through the ABI like any other. This catches a firing flag that
// is never reset, which would defer that deletion forever and leak the timer.
TEST_F(DynamicModuleNetworkFilterTest, TimerDeletedAfterItFiredIsDestroyed) {
  g_timer_fired_calls.clear();
  filter_config_->on_network_filter_timer_fired_ = recordTimerFired;
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter->initializeReadFilterCallbacks(read_callbacks_);
  EXPECT_EQ(Network::FilterStatus::Continue, filter->onNewConnection());
  auto* mock_timer = new NiceMock<Event::MockTimer>(&worker_thread_dispatcher_);
  bool timer_destroyed = false;
  mock_timer->timer_destroyed_ = &timer_destroyed;
  auto* timer = envoy_dynamic_module_callback_network_filter_timer_new(filter.get());
  ASSERT_NE(nullptr, timer);

  mock_timer->enabled_ = true;
  mock_timer->invokeCallback();
  ASSERT_EQ(1, g_timer_fired_calls.size());
  EXPECT_FALSE(timer_destroyed);

  auto thread = Thread::threadFactoryForTest().createThread(
      [&]() { envoy_dynamic_module_callback_network_filter_timer_delete(timer); });
  thread->join();
  EXPECT_TRUE(timer_destroyed);
}

namespace {
bool* g_hook_timer_destroyed = nullptr;
bool g_timer_destroyed_inside_hook = true;
bool g_timer_usable_after_delete_in_hook = false;

void deleteTimerInsideHook(envoy_dynamic_module_type_network_filter_envoy_ptr,
                           envoy_dynamic_module_type_network_filter_module_ptr,
                           envoy_dynamic_module_type_network_filter_timer_module_ptr timer_ptr) {
  envoy_dynamic_module_callback_network_filter_timer_delete(timer_ptr);
  // The module still holds the reference the hook received, so it must stay valid until return.
  envoy_dynamic_module_callback_network_filter_timer_enable(timer_ptr, 40);
  g_timer_usable_after_delete_in_hook =
      envoy_dynamic_module_callback_network_filter_timer_enabled(timer_ptr);
  g_timer_destroyed_inside_hook = *g_hook_timer_destroyed;
}
} // namespace

TEST_F(DynamicModuleNetworkFilterTest, TimerDeletedInsideFiredHookIsDeferredUntilItReturns) {
  filter_config_->on_network_filter_timer_fired_ = deleteTimerInsideHook;
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter->initializeReadFilterCallbacks(read_callbacks_);
  EXPECT_EQ(Network::FilterStatus::Continue, filter->onNewConnection());
  auto* mock_timer = new NiceMock<Event::MockTimer>(&worker_thread_dispatcher_);
  bool timer_destroyed = false;
  mock_timer->timer_destroyed_ = &timer_destroyed;
  g_hook_timer_destroyed = &timer_destroyed;
  g_timer_destroyed_inside_hook = true;
  g_timer_usable_after_delete_in_hook = false;

  auto thread = Thread::threadFactoryForTest().createThread([&]() {
    ASSERT_NE(nullptr, envoy_dynamic_module_callback_network_filter_timer_new(filter.get()));
    mock_timer->enabled_ = true;
    mock_timer->invokeCallback();
  });
  thread->join();
  EXPECT_TRUE(g_timer_usable_after_delete_in_hook);
  EXPECT_FALSE(g_timer_destroyed_inside_hook);
  EXPECT_TRUE(timer_destroyed);
  g_hook_timer_destroyed = nullptr;
}

// Deleting a timer off a worker thread (here, the test thread) trips an Envoy bug and skips the
// deletion, since the underlying timer may only be destroyed on its worker dispatcher thread.
TEST_F(DynamicModuleNetworkFilterTest, TimerDeleteOffWorkerThreadIsEnvoyBug) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter->initializeReadFilterCallbacks(read_callbacks_);
  new NiceMock<Event::MockTimer>(&worker_thread_dispatcher_);
  auto* timer = envoy_dynamic_module_callback_network_filter_timer_new(filter.get());
  ASSERT_NE(nullptr, timer);
  EXPECT_ENVOY_BUG(envoy_dynamic_module_callback_network_filter_timer_delete(timer),
                   "must be called on a worker thread");
  delete static_cast<DynamicModuleNetworkFilterTimer*>(timer);
}

namespace {
struct ConfigTimerFiredCall {
  void* config_envoy_ptr;
  const void* config_module_ptr;
  void* timer_ptr;
};
std::vector<ConfigTimerFiredCall> g_config_timer_fired_calls;
bool* g_config_timer_destroyed = nullptr;
bool g_config_timer_destroyed_inside_hook = true;
bool g_config_timer_usable_after_delete_in_hook = false;

void recordConfigTimerFired(
    envoy_dynamic_module_type_network_filter_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_network_filter_config_module_ptr config_module_ptr,
    envoy_dynamic_module_type_network_filter_config_timer_module_ptr timer_ptr) {
  g_config_timer_fired_calls.push_back({config_envoy_ptr, config_module_ptr, timer_ptr});
}

void deleteConfigTimerInsideHook(
    envoy_dynamic_module_type_network_filter_config_envoy_ptr,
    envoy_dynamic_module_type_network_filter_config_module_ptr,
    envoy_dynamic_module_type_network_filter_config_timer_module_ptr timer_ptr) {
  envoy_dynamic_module_callback_network_filter_config_timer_delete(timer_ptr);
  // The module still holds the reference the hook received, so it must stay valid until return.
  envoy_dynamic_module_callback_network_filter_config_timer_enable(timer_ptr, 40);
  g_config_timer_usable_after_delete_in_hook =
      envoy_dynamic_module_callback_network_filter_config_timer_enabled(timer_ptr);
  g_config_timer_destroyed_inside_hook = *g_config_timer_destroyed;
}

DynamicModuleNetworkFilterConfigSharedPtr* g_config_to_release = nullptr;
envoy_dynamic_module_type_network_filter_config_timer_module_ptr g_config_timer_to_delete = nullptr;
bool g_config_destroy_ran = false;
bool g_config_destroyed_inside_fired_hook = true;
bool g_config_timer_destroyed_before_config_destroy = true;

void releaseConfigInsideHook(envoy_dynamic_module_type_network_filter_config_envoy_ptr,
                             envoy_dynamic_module_type_network_filter_config_module_ptr,
                             envoy_dynamic_module_type_network_filter_config_timer_module_ptr) {
  g_config_to_release->reset();
  g_config_destroyed_inside_fired_hook = g_config_destroy_ran;
}

void deleteConfigTimerOnConfigDestroy(envoy_dynamic_module_type_network_filter_config_module_ptr) {
  g_config_destroy_ran = true;
  g_config_timer_destroyed_before_config_destroy = *g_config_timer_destroyed;
  envoy_dynamic_module_callback_network_filter_config_timer_delete(g_config_timer_to_delete);
}
} // namespace

TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerFiresModuleHook) {
  g_config_timer_fired_calls.clear();
  filter_config_->on_network_filter_config_timer_fired_ = recordConfigTimerFired;
  auto* mock_timer = new testing::StrictMock<Event::MockTimer>(&main_thread_dispatcher_);
  auto* timer = envoy_dynamic_module_callback_network_filter_config_timer_new(filter_config_.get());
  ASSERT_NE(nullptr, timer);

  EXPECT_CALL(*mock_timer, enabled()).Times(3);
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_config_timer_enabled(timer));
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(25), testing::_));
  envoy_dynamic_module_callback_network_filter_config_timer_enable(timer, 25);
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_config_timer_enabled(timer));

  mock_timer->invokeCallback();
  ASSERT_EQ(1, g_config_timer_fired_calls.size());
  EXPECT_EQ(filter_config_.get(), g_config_timer_fired_calls[0].config_envoy_ptr);
  EXPECT_EQ(filter_config_->in_module_config_, g_config_timer_fired_calls[0].config_module_ptr);
  EXPECT_EQ(timer, g_config_timer_fired_calls[0].timer_ptr);
  // One-shot semantics: firing leaves the timer disarmed until the module re-arms it.
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_config_timer_enabled(timer));

  EXPECT_CALL(*mock_timer, disableTimer());
  envoy_dynamic_module_callback_network_filter_config_timer_disable(timer);
  envoy_dynamic_module_callback_network_filter_config_timer_delete(timer);
}

TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerFiredWithoutModuleHookIsNoOp) {
  g_config_timer_fired_calls.clear();
  filter_config_->on_network_filter_config_timer_fired_ = nullptr;
  auto* mock_timer = new testing::StrictMock<Event::MockTimer>(&main_thread_dispatcher_);
  auto* timer = envoy_dynamic_module_callback_network_filter_config_timer_new(filter_config_.get());
  mock_timer->enabled_ = true;
  mock_timer->invokeCallback();
  EXPECT_TRUE(g_config_timer_fired_calls.empty());
  envoy_dynamic_module_callback_network_filter_config_timer_delete(timer);
}

// A module may delete a timer after its config is gone. The timer only holds a weak reference, so a
// fire that was already queued is dropped and the timer can't be armed again.
TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerOfDestroyedConfigStaysDisarmed) {
  g_config_timer_fired_calls.clear();
  filter_config_->on_network_filter_config_timer_fired_ = recordConfigTimerFired;
  auto* mock_timer = new testing::StrictMock<Event::MockTimer>(&main_thread_dispatcher_);
  auto* timer = envoy_dynamic_module_callback_network_filter_config_timer_new(filter_config_.get());
  ASSERT_NE(nullptr, timer);
  filter_config_.reset();

  mock_timer->enabled_ = true;
  mock_timer->invokeCallback();
  EXPECT_TRUE(g_config_timer_fired_calls.empty());

  // The strict mock fails the test if either call reaches the timer.
  envoy_dynamic_module_callback_network_filter_config_timer_enable(timer, 25);
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_config_timer_enabled(timer));
  envoy_dynamic_module_callback_network_filter_config_timer_delete(timer);
}

TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerEnableClampsHugeDelay) {
  auto* mock_timer = new testing::StrictMock<Event::MockTimer>(&main_thread_dispatcher_);
  auto* timer = envoy_dynamic_module_callback_network_filter_config_timer_new(filter_config_.get());
  EXPECT_CALL(*mock_timer,
              enableTimer(std::chrono::milliseconds(std::chrono::hours(24 * 365)), testing::_));
  envoy_dynamic_module_callback_network_filter_config_timer_enable(timer, UINT64_MAX);
  envoy_dynamic_module_callback_network_filter_config_timer_delete(timer);
}

TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerDeletedInsideFiredHookIsDeferred) {
  filter_config_->on_network_filter_config_timer_fired_ = deleteConfigTimerInsideHook;
  auto* mock_timer = new testing::StrictMock<Event::MockTimer>(&main_thread_dispatcher_);
  bool timer_destroyed = false;
  mock_timer->timer_destroyed_ = &timer_destroyed;
  g_config_timer_destroyed = &timer_destroyed;
  g_config_timer_destroyed_inside_hook = true;
  g_config_timer_usable_after_delete_in_hook = false;
  ASSERT_NE(nullptr,
            envoy_dynamic_module_callback_network_filter_config_timer_new(filter_config_.get()));

  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(40), testing::_));
  EXPECT_CALL(*mock_timer, enabled());
  mock_timer->enabled_ = true;
  mock_timer->invokeCallback();
  EXPECT_TRUE(g_config_timer_usable_after_delete_in_hook);
  EXPECT_FALSE(g_config_timer_destroyed_inside_hook);
  EXPECT_TRUE(timer_destroyed);
  g_config_timer_destroyed = nullptr;
}

// A timer that has fired is deleted like any other. This catches a firing flag that is never reset.
TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerDeletedAfterItFiredIsDestroyed) {
  g_config_timer_fired_calls.clear();
  filter_config_->on_network_filter_config_timer_fired_ = recordConfigTimerFired;
  auto* mock_timer = new testing::StrictMock<Event::MockTimer>(&main_thread_dispatcher_);
  bool timer_destroyed = false;
  mock_timer->timer_destroyed_ = &timer_destroyed;
  auto* timer = envoy_dynamic_module_callback_network_filter_config_timer_new(filter_config_.get());
  mock_timer->enabled_ = true;
  mock_timer->invokeCallback();
  ASSERT_EQ(1, g_config_timer_fired_calls.size());
  EXPECT_FALSE(timer_destroyed);
  envoy_dynamic_module_callback_network_filter_config_timer_delete(timer);
  EXPECT_TRUE(timer_destroyed);
}

// The fired hook can drop every other reference to its config. The timer callback's own reference
// keeps the config alive until the hook has returned, and the config's destroy hook then deletes
// the timer that fired.
TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerFiredHookReleasingTheConfigDeletesTimerAfterIt) {
  filter_config_->on_network_filter_config_timer_fired_ = releaseConfigInsideHook;
  filter_config_->on_network_filter_config_destroy_ = deleteConfigTimerOnConfigDestroy;
  auto* mock_timer = new testing::StrictMock<Event::MockTimer>(&main_thread_dispatcher_);
  bool timer_destroyed = false;
  mock_timer->timer_destroyed_ = &timer_destroyed;
  g_config_timer_destroyed = &timer_destroyed;
  g_config_to_release = &filter_config_;
  g_config_timer_to_delete =
      envoy_dynamic_module_callback_network_filter_config_timer_new(filter_config_.get());
  g_config_destroy_ran = false;
  g_config_destroyed_inside_fired_hook = true;
  g_config_timer_destroyed_before_config_destroy = true;

  mock_timer->enabled_ = true;
  mock_timer->invokeCallback();
  EXPECT_EQ(nullptr, filter_config_);
  EXPECT_FALSE(g_config_destroyed_inside_fired_hook);
  EXPECT_TRUE(g_config_destroy_ran);
  EXPECT_FALSE(g_config_timer_destroyed_before_config_destroy);
  EXPECT_TRUE(timer_destroyed);
  g_config_timer_destroyed = nullptr;
  g_config_to_release = nullptr;
  g_config_timer_to_delete = nullptr;
}

// A worker thread can release the last reference to a config and so delete its timers. The
// deletion is handed to the main thread dispatcher, which destroys the timer on the main thread.
TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerDeletedOnWorkerThreadIsHandedToMainThread) {
  auto* mock_timer = new testing::StrictMock<Event::MockTimer>(&main_thread_dispatcher_);
  bool timer_destroyed = false;
  mock_timer->timer_destroyed_ = &timer_destroyed;
  auto* timer = envoy_dynamic_module_callback_network_filter_config_timer_new(filter_config_.get());

  Event::DispatcherThreadDeletableConstPtr deletion;
  EXPECT_CALL(main_thread_dispatcher_, deleteInDispatcherThread(testing::_))
      .WillOnce([&](Event::DispatcherThreadDeletableConstPtr deletable) {
        deletion = std::move(deletable);
      });
  auto thread = Thread::threadFactoryForTest().createThread(
      [&]() { envoy_dynamic_module_callback_network_filter_config_timer_delete(timer); });
  thread->join();
  EXPECT_FALSE(timer_destroyed);
  ASSERT_NE(nullptr, deletion);
  deletion.reset();
  EXPECT_TRUE(timer_destroyed);
}

// A timer that a worker thread deleted no longer fires, and can't be armed, while its deletion is
// still pending on the main thread.
TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerDeletedOnWorkerThreadStopsBeforeItIsDestroyed) {
  g_config_timer_fired_calls.clear();
  filter_config_->on_network_filter_config_timer_fired_ = recordConfigTimerFired;
  auto* mock_timer = new testing::StrictMock<Event::MockTimer>(&main_thread_dispatcher_);
  bool timer_destroyed = false;
  mock_timer->timer_destroyed_ = &timer_destroyed;
  auto* timer = envoy_dynamic_module_callback_network_filter_config_timer_new(filter_config_.get());
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(25), testing::_));
  envoy_dynamic_module_callback_network_filter_config_timer_enable(timer, 25);

  Event::DispatcherThreadDeletableConstPtr deletion;
  EXPECT_CALL(main_thread_dispatcher_, deleteInDispatcherThread(testing::_))
      .WillOnce([&](Event::DispatcherThreadDeletableConstPtr deletable) {
        deletion = std::move(deletable);
      });
  auto thread = Thread::threadFactoryForTest().createThread(
      [&]() { envoy_dynamic_module_callback_network_filter_config_timer_delete(timer); });
  thread->join();

  // The timer was already due, so it fires before the main thread destroys it.
  mock_timer->invokeCallback();
  EXPECT_TRUE(g_config_timer_fired_calls.empty());
  // The strict mock fails the test if either call reaches the timer.
  envoy_dynamic_module_callback_network_filter_config_timer_enable(timer, 25);
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_config_timer_enabled(timer));

  EXPECT_FALSE(timer_destroyed);
  ASSERT_NE(nullptr, deletion);
  deletion.reset();
  EXPECT_TRUE(timer_destroyed);
}

// A worker thread can release the last reference to a config after the main loop has exited, for
// example a config that ECDS replaced. The main dispatcher never runs its loop again, but its
// shutdown still frees the timer.
TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerDeletedOnWorkerThreadIsFreedAtShutdown) {
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("main_thread");
  auto timer_callback_state = std::make_shared<bool>();
  std::weak_ptr<bool> timer_callback_alive = timer_callback_state;
  auto* timer = new DynamicModuleNetworkFilterConfigTimer(filter_config_, *dispatcher);
  timer->setTimer(dispatcher->createTimer([state = std::move(timer_callback_state)]() {}));

  auto thread = Thread::threadFactoryForTest().createThread(
      [&]() { envoy_dynamic_module_callback_network_filter_config_timer_delete(timer); });
  thread->join();
  EXPECT_FALSE(timer_callback_alive.expired());
  dispatcher->shutdown();
  EXPECT_TRUE(timer_callback_alive.expired());
}

TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerFiredWithoutModuleConfigIsNoOp) {
  g_config_timer_fired_calls.clear();
  filter_config_->on_network_filter_config_timer_fired_ = recordConfigTimerFired;
  auto* mock_timer = new testing::StrictMock<Event::MockTimer>(&main_thread_dispatcher_);
  auto* timer = envoy_dynamic_module_callback_network_filter_config_timer_new(filter_config_.get());
  auto in_module_config = filter_config_->in_module_config_;
  filter_config_->in_module_config_ = nullptr;
  mock_timer->enabled_ = true;
  mock_timer->invokeCallback();
  filter_config_->in_module_config_ = in_module_config;
  EXPECT_TRUE(g_config_timer_fired_calls.empty());
  envoy_dynamic_module_callback_network_filter_config_timer_delete(timer);
}

TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerCallbacksOffMainThreadAreEnvoyBugs) {
  const auto run_off_main = [](std::function<void()> fn) {
    auto thread = Thread::threadFactoryForTest().createThread(std::move(fn));
    thread->join();
  };
  auto* mock_timer = new testing::StrictMock<Event::MockTimer>(&main_thread_dispatcher_);
  auto* timer = envoy_dynamic_module_callback_network_filter_config_timer_new(filter_config_.get());

  // The strict mock fails the test if any of these reaches the timer.
  EXPECT_ENVOY_BUG(run_off_main([&] {
                     envoy_dynamic_module_callback_network_filter_config_timer_enable(timer, 25);
                   }),
                   "must be called on the main thread");
  EXPECT_ENVOY_BUG(run_off_main([&] {
                     envoy_dynamic_module_callback_network_filter_config_timer_disable(timer);
                   }),
                   "must be called on the main thread");
  EXPECT_ENVOY_BUG(run_off_main([&] {
                     EXPECT_FALSE(
                         envoy_dynamic_module_callback_network_filter_config_timer_enabled(timer));
                   }),
                   "must be called on the main thread");
  EXPECT_FALSE(mock_timer->enabled_);
  envoy_dynamic_module_callback_network_filter_config_timer_delete(timer);
}

// A timer requested off the main thread is an Envoy bug and gets no underlying Envoy timer.
TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerNewOffMainThreadIsEnvoyBug) {
  EXPECT_CALL(main_thread_dispatcher_, createTimer_(testing::_)).Times(0);
  EXPECT_ENVOY_BUG(
      {
        auto thread = Thread::threadFactoryForTest().createThread([&] {
          delete static_cast<DynamicModuleNetworkFilterConfigTimer*>(
              envoy_dynamic_module_callback_network_filter_config_timer_new(filter_config_.get()));
        });
        thread->join();
      },
      "must be called on the main thread");
}

// Such a timer can't be armed, but it can still be deleted.
TEST_F(DynamicModuleNetworkFilterTest, ConfigTimerWithoutEnvoyTimerCannotBeArmed) {
  auto* timer = new DynamicModuleNetworkFilterConfigTimer(filter_config_, main_thread_dispatcher_);
  envoy_dynamic_module_callback_network_filter_config_timer_enable(timer, 25);
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_config_timer_enabled(timer));
  envoy_dynamic_module_callback_network_filter_config_timer_disable(timer);
  envoy_dynamic_module_callback_network_filter_config_timer_delete(timer);
}

} // namespace NetworkFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy

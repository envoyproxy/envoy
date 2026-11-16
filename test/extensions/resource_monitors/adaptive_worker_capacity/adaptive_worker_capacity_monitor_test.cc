#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "envoy/common/time.h"

#include "source/common/event/libevent.h"
#include "source/common/thread_local/thread_local_impl.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/adaptive_worker_capacity_monitor.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/refill_rate_controller.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/worker_utilization_tracker.h"

#include "test/test_common/simulated_time_system.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace ResourceMonitors {
namespace AdaptiveWorkerCapacity {
namespace {

class MockCallbacks : public Server::ResourceUpdateCallbacks {
public:
  MOCK_METHOD(void, onSuccess, (const Server::ResourceUsage&), (override));
  MOCK_METHOD(void, onFailure, (const absl::Status&), (override));
};

class FakeWorkerUtilizationTracker : public WorkerUtilizationTrackerInterface {
public:
  FakeWorkerUtilizationTracker(std::shared_ptr<std::atomic<double>> util,
                               std::shared_ptr<std::atomic<int>> sample_count)
      : util_(std::move(util)), sample_count_(std::move(sample_count)) {}

  double sampleUtilization(MonotonicTime /*now*/) override {
    sample_count_->fetch_add(1, std::memory_order_relaxed);
    return util_->load(std::memory_order_relaxed);
  }

private:
  std::shared_ptr<std::atomic<double>> util_;
  std::shared_ptr<std::atomic<int>> sample_count_;
};

class FakeTrackerFactory {
public:
  AdaptiveWorkerCapacityMonitor::UtilizationTrackerFactory factory() {
    return [this](Event::Dispatcher&) -> std::unique_ptr<WorkerUtilizationTrackerInterface> {
      auto util = std::make_shared<std::atomic<double>>(0.0);
      absl::MutexLock lock(mu_);
      utils_.push_back(util);
      return std::make_unique<FakeWorkerUtilizationTracker>(std::move(util), sample_count_);
    };
  }

  size_t trackerCount() {
    absl::MutexLock lock(mu_);
    return utils_.size();
  }

  int sampleCount() const { return sample_count_->load(std::memory_order_relaxed); }

  void setAllUtilizations(double util) {
    absl::MutexLock lock(mu_);
    for (const auto& u : utils_) {
      u->store(util, std::memory_order_relaxed);
    }
  }

private:
  absl::Mutex mu_;
  std::vector<std::shared_ptr<std::atomic<double>>> utils_ ABSL_GUARDED_BY(mu_);
  std::shared_ptr<std::atomic<int>> sample_count_{std::make_shared<std::atomic<int>>(0)};
};

RefillRateControllerOptions defaultTestConfig() {
  RefillRateControllerOptions config;
  config.refill_rate_adaptation_time = absl::Seconds(1);
  config.target_worker_utilization = 0.80;
  config.min_bucket_utilization_for_rate_increase = 0.05;
  return config;
}

TEST(AdaptiveWorkerCapacityMonitorTest, SingleWorkerHotPathAndColdPath) {
  Event::Libevent::Global::initialize();
  Event::SimulatedTimeSystem time_system;
  Api::ApiPtr api = Api::createApiForTest(time_system);
  Event::DispatcherPtr worker_dispatcher = api->allocateDispatcher("worker_0");

  ThreadLocal::InstanceImpl tls;
  tls.registerThread(*worker_dispatcher, true);

  FakeTrackerFactory factory;
  AdaptiveWorkerCapacityMonitor monitor(tls, absl::Seconds(1), defaultTestConfig(),
                                        factory.factory());

  worker_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(factory.trackerCount(), 1);

  // Initial pressure is 0.0.
  EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);

  // In InitializeLimit mode, pressure remains 0.0 as load is accepted.
  for (int i = 0; i < 30; ++i) {
    monitor.onLoadAccepted("test_lsp");
  }
  EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);

  // Cold path updateResourceUsage synchronously triggers callback with 0.0 (dummy pressure).
  MockCallbacks callbacks;
  EXPECT_CALL(callbacks, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                  testing::DoubleEq(0.0))));

  monitor.updateResourceUsage(callbacks);
  testing::Mock::VerifyAndClearExpectations(&callbacks);
  worker_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  tls.shutdownGlobalThreading();
  tls.shutdownThread();
}

TEST(AdaptiveWorkerCapacityMonitorTest, MainThreadDoesNotCreateTracker) {
  Event::Libevent::Global::initialize();
  Event::SimulatedTimeSystem time_system;
  Api::ApiPtr api = Api::createApiForTest(time_system);
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("main_thread");

  ThreadLocal::InstanceImpl tls;
  tls.registerThread(*main_dispatcher, true);

  FakeTrackerFactory factory;
  AdaptiveWorkerCapacityMonitor monitor(tls, absl::Seconds(1), defaultTestConfig(),
                                        factory.factory());

  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(factory.trackerCount(), 0);

  // Non-worker threads have no data plane context; onLoadAccepted and getResourceUsage safely
  // no-op/return 0.0 pressure.
  monitor.onLoadAccepted("test_lsp");
  EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);

  MockCallbacks callbacks;
  EXPECT_CALL(callbacks, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                  testing::DoubleEq(0.0))));
  monitor.updateResourceUsage(callbacks);
  testing::Mock::VerifyAndClearExpectations(&callbacks);
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(factory.trackerCount(), 0);
  EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);

  tls.shutdownGlobalThreading();
  tls.shutdownThread();
}

TEST(AdaptiveWorkerCapacityMonitorTest, MultiWorkerIsolationAndColdPathUpdate) {
  Event::Libevent::Global::initialize();
  Event::SimulatedTimeSystem time_system;
  Api::ApiPtr api = Api::createApiForTest(time_system);

  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("main_thread");
  Event::DispatcherPtr worker1 = api->allocateDispatcher("worker_0");
  Event::DispatcherPtr worker2 = api->allocateDispatcher("worker_1");

  ThreadLocal::InstanceImpl tls;
  tls.registerThread(*main_dispatcher, true);
  tls.registerThread(*worker1, false);
  tls.registerThread(*worker2, false);

  FakeTrackerFactory factory;
  AdaptiveWorkerCapacityMonitor monitor(tls, absl::Seconds(1), defaultTestConfig(),
                                        factory.factory());

  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(factory.trackerCount(), 0);

  // Main thread has no worker context and reports 0.0.
  monitor.onLoadAccepted("test_lsp");
  EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);

  auto& thread_factory = Thread::threadFactoryForTest();
  Thread::ThreadPtr worker1_thread = thread_factory.createThread([&worker1, &tls]() {
    worker1->run(Event::Dispatcher::RunType::RunUntilExit);
    tls.shutdownThread();
  });
  Thread::ThreadPtr worker2_thread = thread_factory.createThread([&worker2, &tls]() {
    worker2->run(Event::Dispatcher::RunType::RunUntilExit);
    tls.shutdownThread();
  });

  // Worker 1 consumes 40 tokens -> pressure 0.0 in InitializeLimit mode.
  absl::Notification worker1_done;
  worker1->post([&monitor, &worker1_done]() {
    for (int i = 0; i < 40; ++i) {
      monitor.onLoadAccepted("test_lsp");
    }
    EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);
    worker1_done.Notify();
  });
  worker1_done.WaitForNotification();

  // Worker 2 consumes 80 tokens -> pressure 0.0 in InitializeLimit mode.
  absl::Notification worker2_done;
  worker2->post([&monitor, &worker2_done]() {
    for (int i = 0; i < 80; ++i) {
      monitor.onLoadAccepted("test_lsp");
    }
    EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);
    worker2_done.Notify();
  });
  worker2_done.WaitForNotification();

  EXPECT_EQ(factory.trackerCount(), 2);

  // Advance simulated time and set worker utilization above target (0.80) so the cold-path update
  // transitions both workers to Mode::Normal with refill_rate = 40.0 (max_tokens = 40.0) on
  // worker1 and refill_rate = 80.0 (max_tokens = 80.0) on worker2.
  factory.setAllUtilizations(0.90);
  time_system.advanceTimeWait(std::chrono::seconds(1));

  // Cold path reports 0.0 synchronously and dispatches controller updates across worker threads.
  MockCallbacks callbacks;
  EXPECT_CALL(callbacks, onFailure(testing::_)).Times(0);
  EXPECT_CALL(callbacks, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                  testing::DoubleEq(0.0))));

  monitor.updateResourceUsage(callbacks);
  testing::Mock::VerifyAndClearExpectations(&callbacks);

  // Worker 1 consumes 20 out of 40 max_tokens -> pressure 0.50.
  absl::Notification worker1_normal_done;
  worker1->post([&monitor, &worker1_normal_done]() {
    for (int i = 0; i < 20; ++i) {
      monitor.onLoadAccepted("test_lsp");
    }
    EXPECT_NEAR(0.50, monitor.getResourceUsage().resource_pressure_, 1e-5);
    worker1_normal_done.Notify();
  });
  worker1_normal_done.WaitForNotification();

  // Worker 2 is isolated from Worker 1's consumption (initially 0.0 pressure), and consuming 20
  // out of 80 max_tokens produces pressure 0.25.
  absl::Notification worker2_normal_done;
  worker2->post([&monitor, &worker2_normal_done]() {
    EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);
    for (int i = 0; i < 20; ++i) {
      monitor.onLoadAccepted("test_lsp");
    }
    EXPECT_NEAR(0.25, monitor.getResourceUsage().resource_pressure_, 1e-5);
    worker2_normal_done.Notify();
  });
  worker2_normal_done.WaitForNotification();

  tls.shutdownGlobalThreading();
  worker1->post([&worker1]() { worker1->exit(); });
  worker2->post([&worker2]() { worker2->exit(); });
  worker1_thread->join();
  worker2_thread->join();
  tls.shutdownThread();
}

TEST(AdaptiveWorkerCapacityMonitorTest, DefaultTrackerCleanWorkerShutdown) {
  Event::Libevent::Global::initialize();
  Event::SimulatedTimeSystem time_system;
  Api::ApiPtr api = Api::createApiForTest(time_system);

  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("main_thread");
  Event::DispatcherPtr worker = api->allocateDispatcher("worker_0");

  ThreadLocal::InstanceImpl tls;
  tls.registerThread(*main_dispatcher, true);
  tls.registerThread(*worker, false);

  AdaptiveWorkerCapacityMonitor monitor(tls, absl::Seconds(1), defaultTestConfig());

  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  auto& thread_factory = Thread::threadFactoryForTest();
  Thread::ThreadPtr worker_thread = thread_factory.createThread([&worker, &tls]() {
    worker->run(Event::Dispatcher::RunType::RunUntilExit);
    // Mirrors WorkerImpl::threadRoutine(): thread-local state is shut down on the worker thread
    // before the thread exits, while the worker Dispatcher is still alive.
    tls.shutdownThread();
  });

  absl::Notification done;
  worker->post([&monitor, &done]() {
    for (int i = 0; i < 10; ++i) {
      monitor.onLoadAccepted("test_lsp");
    }
    EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);
    done.Notify();
  });
  done.WaitForNotification();

  // Exercise the default WorkerUtilizationTracker::sampleUtilization path on the live worker loop
  // before shutting down.
  time_system.advanceTimeWait(std::chrono::seconds(1));
  MockCallbacks callbacks;
  EXPECT_CALL(callbacks, onFailure(testing::_)).Times(0);
  EXPECT_CALL(callbacks, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                  testing::DoubleEq(0.0))));
  monitor.updateResourceUsage(callbacks);
  testing::Mock::VerifyAndClearExpectations(&callbacks);

  // Wait for the FIFO runOnAllThreads() update callback to execute on the worker thread.
  absl::Notification update_ran;
  worker->post([&update_ran]() { update_ran.Notify(); });
  update_ran.WaitForNotification();

  tls.shutdownGlobalThreading();
  worker->post([&worker]() { worker->exit(); });
  worker_thread->join();

  // Main thread destroys the worker Dispatcher after joining the worker thread (matching
  // WorkerImpl::stop() + ~WorkerImpl() lifecycle).
  worker.reset();

  tls.shutdownThread();
}

TEST(AdaptiveWorkerCapacityMonitorTest, ShutdownTlsReportsZeroPressure) {
  Event::Libevent::Global::initialize();
  Event::SimulatedTimeSystem time_system;
  Api::ApiPtr api = Api::createApiForTest(time_system);
  Event::DispatcherPtr worker_dispatcher = api->allocateDispatcher("worker_0");

  ThreadLocal::InstanceImpl tls;
  tls.registerThread(*worker_dispatcher, true);

  FakeTrackerFactory factory;
  AdaptiveWorkerCapacityMonitor monitor(tls, absl::Seconds(1), defaultTestConfig(),
                                        factory.factory());

  worker_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(factory.trackerCount(), 1);

  for (int i = 0; i < 50; ++i) {
    monitor.onLoadAccepted("test_lsp");
  }

  // Transition into Mode::Normal with refill_rate = 50.0 (max_tokens = 50.0).
  factory.setAllUtilizations(0.90);
  time_system.advanceTimeWait(std::chrono::seconds(1));

  MockCallbacks callbacks1;
  EXPECT_CALL(callbacks1, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                   testing::DoubleEq(0.0))));
  monitor.updateResourceUsage(callbacks1);
  worker_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  // Consume 25 out of 50 max_tokens -> non-zero pressure (0.50) before TLS shutdown.
  for (int i = 0; i < 25; ++i) {
    monitor.onLoadAccepted("test_lsp");
  }
  EXPECT_GT(monitor.getResourceUsage().resource_pressure_, 0.0);
  EXPECT_NEAR(0.50, monitor.getResourceUsage().resource_pressure_, 1e-5);

  tls.shutdownGlobalThreading();

  MockCallbacks callbacks2;
  EXPECT_CALL(callbacks2, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                   testing::DoubleEq(0.0))));
  monitor.updateResourceUsage(callbacks2);

  tls.shutdownThread();

  // After shutdownThread() clears thread-local storage, unregistered-thread calls must safely
  // no-op and return 0.0 without asserting.
  monitor.onLoadAccepted("test_lsp");
  EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);
}

TEST(AdaptiveWorkerCapacityMonitorTest,
     UpdateResourceUsageInvokesCallbackSynchronouslyBeforeWorkerExecution) {
  Event::Libevent::Global::initialize();
  Event::SimulatedTimeSystem time_system;
  Api::ApiPtr api = Api::createApiForTest(time_system);
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("main_thread");
  Event::DispatcherPtr worker_dispatcher = api->allocateDispatcher("worker_0");

  ThreadLocal::InstanceImpl tls;
  tls.registerThread(*main_dispatcher, true);
  tls.registerThread(*worker_dispatcher, false);

  FakeTrackerFactory factory;
  AdaptiveWorkerCapacityMonitor monitor(tls, absl::Seconds(1), defaultTestConfig(),
                                        factory.factory());

  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  auto& thread_factory = Thread::threadFactoryForTest();
  Thread::ThreadPtr worker_thread = thread_factory.createThread([&worker_dispatcher, &tls]() {
    worker_dispatcher->run(Event::Dispatcher::RunType::RunUntilExit);
    tls.shutdownThread();
  });

  absl::Notification worker_setup_done;
  worker_dispatcher->post([&monitor, &worker_setup_done]() {
    for (int i = 0; i < 50; ++i) {
      monitor.onLoadAccepted("test_lsp");
    }
    worker_setup_done.Notify();
  });
  worker_setup_done.WaitForNotification();
  ASSERT_EQ(factory.trackerCount(), 1);

  factory.setAllUtilizations(0.90);
  time_system.advanceTimeWait(std::chrono::seconds(1));

  // Hold the worker event loop in a prior callback so queued runOnAllThreads() work cannot
  // execute yet. updateResourceUsage() must still invoke callbacks synchronously with zero
  // head-of-line blocking.
  absl::Notification worker_blocked;
  absl::Notification unblock_worker;
  worker_dispatcher->post([&worker_blocked, &unblock_worker]() {
    worker_blocked.Notify();
    unblock_worker.WaitForNotification();
  });
  worker_blocked.WaitForNotification();

  MockCallbacks callbacks;
  EXPECT_CALL(callbacks, onFailure(testing::_)).Times(0);
  EXPECT_CALL(callbacks, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                  testing::DoubleEq(0.0))));

  monitor.updateResourceUsage(callbacks);
  testing::Mock::VerifyAndClearExpectations(&callbacks);
  EXPECT_EQ(0, factory.sampleCount());

  // Release the worker loop and wait for the FIFO runOnAllThreads() updateRefillRate() callback
  // to execute on worker_0, snapping refill_rate = 50.0 (max_tokens = 50.0).
  unblock_worker.Notify();
  absl::Notification worker_update_done;
  worker_dispatcher->post([&monitor, &worker_update_done]() {
    for (int i = 0; i < 25; ++i) {
      monitor.onLoadAccepted("test_lsp");
    }
    EXPECT_NEAR(0.50, monitor.getResourceUsage().resource_pressure_, 1e-5);
    worker_update_done.Notify();
  });
  worker_update_done.WaitForNotification();
  EXPECT_EQ(1, factory.sampleCount());

  tls.shutdownGlobalThreading();
  worker_dispatcher->post([&worker_dispatcher]() { worker_dispatcher->exit(); });
  worker_thread->join();
  tls.shutdownThread();
}

TEST(AdaptiveWorkerCapacityMonitorTest,
     DestroyingMonitorAndCallbacksAfterUpdateAndShutdownTlsIsSafe) {
  Event::Libevent::Global::initialize();
  Event::SimulatedTimeSystem time_system;
  Api::ApiPtr api = Api::createApiForTest(time_system);
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("main_thread");
  Event::DispatcherPtr worker_dispatcher = api->allocateDispatcher("worker_0");

  ThreadLocal::InstanceImpl tls;
  tls.registerThread(*main_dispatcher, true);
  tls.registerThread(*worker_dispatcher, false);

  auto& thread_factory = Thread::threadFactoryForTest();
  Thread::ThreadPtr worker_thread = thread_factory.createThread([&worker_dispatcher, &tls]() {
    worker_dispatcher->run(Event::Dispatcher::RunType::RunUntilExit);
    tls.shutdownThread();
  });

  {
    auto monitor =
        std::make_unique<AdaptiveWorkerCapacityMonitor>(tls, absl::Seconds(1), defaultTestConfig());
    main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

    // Wait for worker_0 to start and initialize its TLS slot before blocking it.
    absl::Notification worker_tls_initialized;
    worker_dispatcher->post([&worker_tls_initialized]() { worker_tls_initialized.Notify(); });
    worker_tls_initialized.WaitForNotification();

    // Hold worker_0 blocked so the runOnAllThreads() update queued by updateResourceUsage()
    // cannot execute until after callbacks and monitor are destroyed on the main thread.
    absl::Notification worker_blocked;
    absl::Notification unblock_worker;
    worker_dispatcher->post([&worker_blocked, &unblock_worker]() {
      worker_blocked.Notify();
      unblock_worker.WaitForNotification();
    });
    worker_blocked.WaitForNotification();

    auto callbacks = std::make_unique<testing::StrictMock<MockCallbacks>>();
    EXPECT_CALL(*callbacks, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                     testing::DoubleEq(0.0))));

    // Because callbacks runs synchronously and runOnAllThreads carries no completion callback,
    // immediately destroying callbacks and monitor while worker updates are queued is safe.
    monitor->updateResourceUsage(*callbacks);
    testing::Mock::VerifyAndClearExpectations(callbacks.get());
    callbacks.reset();
    monitor.reset();

    unblock_worker.Notify();
    absl::Notification worker_drained;
    worker_dispatcher->post([&worker_drained]() { worker_drained.Notify(); });
    worker_drained.WaitForNotification();
    main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  }

  // Calling updateResourceUsage after tls.shutdownGlobalThreading() still invokes callbacks
  // synchronously and exits cleanly when callbacks and monitor are destroyed afterward.
  auto monitor2 =
      std::make_unique<AdaptiveWorkerCapacityMonitor>(tls, absl::Seconds(1), defaultTestConfig());
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  absl::Notification worker_monitor2_synced;
  worker_dispatcher->post([&worker_monitor2_synced]() { worker_monitor2_synced.Notify(); });
  worker_monitor2_synced.WaitForNotification();
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  tls.shutdownGlobalThreading();

  auto callbacks2 = std::make_unique<testing::StrictMock<MockCallbacks>>();
  EXPECT_CALL(*callbacks2, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                    testing::DoubleEq(0.0))));
  monitor2->updateResourceUsage(*callbacks2);
  testing::Mock::VerifyAndClearExpectations(callbacks2.get());
  callbacks2.reset();
  monitor2.reset();

  worker_dispatcher->post([&worker_dispatcher]() { worker_dispatcher->exit(); });
  worker_thread->join();
  tls.shutdownThread();
}

} // namespace
} // namespace AdaptiveWorkerCapacity
} // namespace ResourceMonitors
} // namespace Extensions
} // namespace Envoy

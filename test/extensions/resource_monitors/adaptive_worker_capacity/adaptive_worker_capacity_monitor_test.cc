#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "envoy/common/time.h"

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

class AdaptiveWorkerCapacityMonitorTest : public testing::Test {
protected:
  AdaptiveWorkerCapacityMonitorTest() : api_(Api::createApiForTest(time_system_)) {}

  Thread::ThreadPtr startWorkerThread(Event::Dispatcher& dispatcher) {
    return Thread::threadFactoryForTest().createThread([this, &dispatcher]() {
      dispatcher.run(Event::Dispatcher::RunType::RunUntilExit);
      // Mirrors WorkerImpl::threadRoutine(): thread-local state is shut down on the worker
      // thread before it exits while its Dispatcher is still alive.
      tls_.shutdownThread();
    });
  }

  Event::SimulatedTimeSystem time_system_;
  Api::ApiPtr api_;
  ThreadLocal::InstanceImpl tls_;
};

TEST_F(AdaptiveWorkerCapacityMonitorTest, InvalidOptionsAssertOnConstructionWithoutWorkers) {
  Event::DispatcherPtr main_dispatcher = api_->allocateDispatcher("main_thread");
  tls_.registerThread(*main_dispatcher, true);

  EXPECT_DEBUG_DEATH(
      { AdaptiveWorkerCapacityMonitor monitor(tls_, absl::ZeroDuration(), defaultTestConfig()); },
      "bucket_size > absl::ZeroDuration");

  RefillRateControllerOptions invalid_target = defaultTestConfig();
  invalid_target.target_worker_utilization = 1.0;
  EXPECT_DEBUG_DEATH(
      { AdaptiveWorkerCapacityMonitor monitor(tls_, absl::Seconds(1), invalid_target); },
      "target_worker_utilization > 0.0");

  EXPECT_DEBUG_DEATH(
      {
        AdaptiveWorkerCapacityMonitor monitor(
            tls_, absl::Seconds(1), defaultTestConfig(),
            AdaptiveWorkerCapacityMonitor::UtilizationTrackerFactory{});
      },
      "tracker_factory != nullptr");

  tls_.shutdownGlobalThreading();
  tls_.shutdownThread();
}

TEST_F(AdaptiveWorkerCapacityMonitorTest, MainThreadDoesNotCreateTracker) {
  Event::DispatcherPtr main_dispatcher = api_->allocateDispatcher("main_thread");
  tls_.registerThread(*main_dispatcher, true);

  FakeTrackerFactory factory;
  AdaptiveWorkerCapacityMonitor monitor(tls_, absl::Seconds(1), defaultTestConfig(),
                                        factory.factory());

  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(factory.trackerCount(), 0);

  // Non-worker threads have no data plane context; onLoadAccepted and getResourceUsage safely
  // no-op/return 0.0 pressure.
  monitor.onLoadAccepted("test_lsp");
  EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);

  testing::StrictMock<MockCallbacks> callbacks;
  EXPECT_CALL(callbacks, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                  testing::DoubleEq(0.0))));
  monitor.updateResourceUsage(callbacks);
  testing::Mock::VerifyAndClearExpectations(&callbacks);
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(factory.trackerCount(), 0);
  EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);

  tls_.shutdownGlobalThreading();
  tls_.shutdownThread();
}

TEST_F(AdaptiveWorkerCapacityMonitorTest, MultiWorkerIsolationAndColdPathUpdate) {
  Event::DispatcherPtr main_dispatcher = api_->allocateDispatcher("main_thread");
  Event::DispatcherPtr worker1 = api_->allocateDispatcher("worker_0");
  Event::DispatcherPtr worker2 = api_->allocateDispatcher("worker_1");

  tls_.registerThread(*main_dispatcher, true);
  tls_.registerThread(*worker1, false);

  FakeTrackerFactory factory;
  AdaptiveWorkerCapacityMonitor monitor(tls_, absl::Milliseconds(500), defaultTestConfig(),
                                        factory.factory());

  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(factory.trackerCount(), 0);

  // Main thread has no worker context and reports 0.0.
  monitor.onLoadAccepted("test_lsp");
  EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);

  // Register worker2 after monitor construction to verify late worker registration ordering.
  tls_.registerThread(*worker2, false);

  Thread::ThreadPtr worker1_thread = startWorkerThread(*worker1);
  Thread::ThreadPtr worker2_thread = startWorkerThread(*worker2);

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
  // transitions both workers to Mode::Normal with refill_rate = 40.0 (max_tokens = 20.0) on
  // worker1 and refill_rate = 80.0 (max_tokens = 40.0) on worker2.
  factory.setAllUtilizations(0.90);
  time_system_.advanceTimeWait(std::chrono::seconds(1));

  // Cold path reports 0.0 synchronously and dispatches controller updates across worker threads.
  testing::StrictMock<MockCallbacks> callbacks;
  EXPECT_CALL(callbacks, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                  testing::DoubleEq(0.0))));

  monitor.updateResourceUsage(callbacks);
  testing::Mock::VerifyAndClearExpectations(&callbacks);

  // Worker 1 consumes 10 out of 20 max_tokens -> pressure 0.50.
  absl::Notification worker1_normal_done;
  worker1->post([&monitor, &worker1_normal_done]() {
    for (int i = 0; i < 10; ++i) {
      monitor.onLoadAccepted("test_lsp");
    }
    EXPECT_NEAR(0.50, monitor.getResourceUsage().resource_pressure_, 1e-5);
    worker1_normal_done.Notify();
  });
  worker1_normal_done.WaitForNotification();

  // Worker 2 is isolated from Worker 1's consumption (initially 0.0 pressure), and consuming 10
  // out of 40 max_tokens produces pressure 0.25.
  absl::Notification worker2_normal_done;
  worker2->post([&monitor, &worker2_normal_done]() {
    EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);
    for (int i = 0; i < 10; ++i) {
      monitor.onLoadAccepted("test_lsp");
    }
    EXPECT_NEAR(0.25, monitor.getResourceUsage().resource_pressure_, 1e-5);
    worker2_normal_done.Notify();
  });
  worker2_normal_done.WaitForNotification();

  tls_.shutdownGlobalThreading();
  worker1->post([&worker1]() { worker1->exit(); });
  worker2->post([&worker2]() { worker2->exit(); });
  worker1_thread->join();
  worker2_thread->join();
  tls_.shutdownThread();
}

TEST_F(AdaptiveWorkerCapacityMonitorTest, DefaultTrackerCleanWorkerShutdown) {
  Event::DispatcherPtr main_dispatcher = api_->allocateDispatcher("main_thread");
  Event::DispatcherPtr worker = api_->allocateDispatcher("worker_0");

  tls_.registerThread(*main_dispatcher, true);
  tls_.registerThread(*worker, false);

  AdaptiveWorkerCapacityMonitor monitor(tls_, absl::Seconds(1), defaultTestConfig());

  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  Thread::ThreadPtr worker_thread = startWorkerThread(*worker);

  absl::Notification done;
  worker->post([&monitor, &done]() {
    for (int i = 0; i < 10; ++i) {
      monitor.onLoadAccepted("test_lsp");
    }
    EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);
    done.Notify();
  });
  done.WaitForNotification();

  // Hold worker_0 busy inside a posted callback while simulated time advances by 1s so the
  // default WorkerUtilizationTracker deterministically measures 0ms idle (1.0 utilization).
  absl::Notification worker_busy;
  absl::Notification release_worker;
  worker->post([&worker_busy, &release_worker]() {
    worker_busy.Notify();
    release_worker.WaitForNotification();
  });
  worker_busy.WaitForNotification();

  time_system_.advanceTimeWait(std::chrono::seconds(1));
  release_worker.Notify();

  testing::StrictMock<MockCallbacks> callbacks;
  EXPECT_CALL(callbacks, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                  testing::DoubleEq(0.0))));
  monitor.updateResourceUsage(callbacks);
  testing::Mock::VerifyAndClearExpectations(&callbacks);

  // Worker_0 snapped to Normal mode with refill_rate = 10.0 (max_tokens = 10.0); consuming 5
  // tokens produces pressure 0.50.
  absl::Notification update_ran;
  worker->post([&monitor, &update_ran]() {
    for (int i = 0; i < 5; ++i) {
      monitor.onLoadAccepted("test_lsp");
    }
    EXPECT_NEAR(0.50, monitor.getResourceUsage().resource_pressure_, 1e-5);
    update_ran.Notify();
  });
  update_ran.WaitForNotification();

  tls_.shutdownGlobalThreading();
  worker->post([&worker]() { worker->exit(); });
  worker_thread->join();

  // Main thread destroys the worker Dispatcher after joining the worker thread (matching
  // WorkerImpl::stop() + ~WorkerImpl() lifecycle).
  worker.reset();

  tls_.shutdownThread();
}

TEST_F(AdaptiveWorkerCapacityMonitorTest, ShutdownTlsReportsZeroPressure) {
  Event::DispatcherPtr worker_dispatcher = api_->allocateDispatcher("worker_0");
  tls_.registerThread(*worker_dispatcher, true);

  FakeTrackerFactory factory;
  AdaptiveWorkerCapacityMonitor monitor(tls_, absl::Seconds(1), defaultTestConfig(),
                                        factory.factory());

  worker_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(factory.trackerCount(), 1);

  for (int i = 0; i < 50; ++i) {
    monitor.onLoadAccepted("test_lsp");
  }

  // Transition into Mode::Normal with refill_rate = 50.0 (max_tokens = 50.0).
  factory.setAllUtilizations(0.90);
  time_system_.advanceTimeWait(std::chrono::seconds(1));

  testing::StrictMock<MockCallbacks> callbacks1;
  EXPECT_CALL(callbacks1, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                   testing::DoubleEq(0.0))));
  monitor.updateResourceUsage(callbacks1);
  worker_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(1, factory.sampleCount());

  // Consume 25 out of 50 max_tokens -> non-zero pressure (0.50) before TLS shutdown.
  for (int i = 0; i < 25; ++i) {
    monitor.onLoadAccepted("test_lsp");
  }
  EXPECT_GT(monitor.getResourceUsage().resource_pressure_, 0.0);
  EXPECT_NEAR(0.50, monitor.getResourceUsage().resource_pressure_, 1e-5);

  tls_.shutdownGlobalThreading();
  time_system_.advanceTimeWait(std::chrono::seconds(1));

  testing::StrictMock<MockCallbacks> callbacks2;
  EXPECT_CALL(callbacks2, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                   testing::DoubleEq(0.0))));
  monitor.updateResourceUsage(callbacks2);
  EXPECT_EQ(1, factory.sampleCount());

  tls_.shutdownThread();

  // After shutdownThread() clears thread-local storage, unregistered-thread calls must safely
  // no-op and return 0.0 without asserting.
  monitor.onLoadAccepted("test_lsp");
  EXPECT_DOUBLE_EQ(0.0, monitor.getResourceUsage().resource_pressure_);
}

TEST_F(AdaptiveWorkerCapacityMonitorTest,
       UpdateResourceUsageInvokesCallbackSynchronouslyBeforeWorkerExecution) {
  Event::DispatcherPtr main_dispatcher = api_->allocateDispatcher("main_thread");
  Event::DispatcherPtr worker_dispatcher = api_->allocateDispatcher("worker_0");

  tls_.registerThread(*main_dispatcher, true);
  tls_.registerThread(*worker_dispatcher, false);

  FakeTrackerFactory factory;
  AdaptiveWorkerCapacityMonitor monitor(tls_, absl::Seconds(1), defaultTestConfig(),
                                        factory.factory());

  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  Thread::ThreadPtr worker_thread = startWorkerThread(*worker_dispatcher);

  absl::Notification worker_setup_done;
  worker_dispatcher->post([&monitor, &worker_setup_done]() {
    for (int i = 0; i < 50; ++i) {
      monitor.onLoadAccepted("test_lsp");
    }
    worker_setup_done.Notify();
  });
  worker_setup_done.WaitForNotification();
  EXPECT_EQ(factory.trackerCount(), 1);

  factory.setAllUtilizations(0.90);
  time_system_.advanceTimeWait(std::chrono::seconds(1));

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

  testing::StrictMock<MockCallbacks> callbacks;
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

  tls_.shutdownGlobalThreading();
  worker_dispatcher->post([&worker_dispatcher]() { worker_dispatcher->exit(); });
  worker_thread->join();
  tls_.shutdownThread();
}

TEST_F(AdaptiveWorkerCapacityMonitorTest,
       DestroyingMonitorAndCallbacksAfterUpdateAndShutdownTlsIsSafe) {
  Event::DispatcherPtr main_dispatcher = api_->allocateDispatcher("main_thread");
  Event::DispatcherPtr worker_dispatcher = api_->allocateDispatcher("worker_0");

  tls_.registerThread(*main_dispatcher, true);
  tls_.registerThread(*worker_dispatcher, false);

  Thread::ThreadPtr worker_thread = startWorkerThread(*worker_dispatcher);

  {
    auto monitor = std::make_unique<AdaptiveWorkerCapacityMonitor>(tls_, absl::Seconds(1),
                                                                   defaultTestConfig());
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
                                                     testing::DoubleEq(0.0))))
        .WillOnce([&monitor](const Server::ResourceUsage&) { monitor.reset(); });

    // Destroying the monitor reentrantly inside onSuccess and immediately destroying callbacks
    // while queued worker updates drain is safe.
    monitor->updateResourceUsage(*callbacks);
    EXPECT_EQ(nullptr, monitor);
    testing::Mock::VerifyAndClearExpectations(callbacks.get());
    callbacks.reset();

    unblock_worker.Notify();
    absl::Notification worker_drained;
    worker_dispatcher->post([&worker_drained]() { worker_drained.Notify(); });
    worker_drained.WaitForNotification();
    main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  }

  // Calling updateResourceUsage after tls_.shutdownGlobalThreading() still invokes callbacks
  // synchronously and exits cleanly when callbacks and monitor are destroyed afterward.
  auto monitor2 =
      std::make_unique<AdaptiveWorkerCapacityMonitor>(tls_, absl::Seconds(1), defaultTestConfig());
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  absl::Notification worker_monitor2_synced;
  worker_dispatcher->post([&worker_monitor2_synced]() { worker_monitor2_synced.Notify(); });
  worker_monitor2_synced.WaitForNotification();
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  tls_.shutdownGlobalThreading();

  auto callbacks2 = std::make_unique<testing::StrictMock<MockCallbacks>>();
  EXPECT_CALL(*callbacks2, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                    testing::DoubleEq(0.0))));
  monitor2->updateResourceUsage(*callbacks2);
  testing::Mock::VerifyAndClearExpectations(callbacks2.get());
  callbacks2.reset();
  monitor2.reset();

  worker_dispatcher->post([&worker_dispatcher]() { worker_dispatcher->exit(); });
  worker_thread->join();
  tls_.shutdownThread();
}

} // namespace
} // namespace AdaptiveWorkerCapacity
} // namespace ResourceMonitors
} // namespace Extensions
} // namespace Envoy

#include <atomic>
#include <ctime>
#include <functional>

#include "envoy/common/scope_tracker.h"
#include "envoy/thread/thread.h"

#include "source/common/api/api_impl.h"
#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/common/lock_guard.h"
#include "source/common/common/scope_tracker.h"
#include "source/common/common/utility.h"
#include "source/common/event/deferred_task.h"
#include "source/common/event/dispatcher_impl.h"
#include "source/common/event/timer_impl.h"
#include "source/common/event/worker_id.h"
#include "source/common/network/address_impl.h"
#include "source/common/stats/isolated_store_impl.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/server/watch_dog.h"
#include "test/mocks/stats/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::ByMove;
using testing::InSequence;
using testing::MockFunction;
using testing::NiceMock;
using testing::Return;

namespace Envoy {
namespace Event {
namespace {

class RunOnDelete {
public:
  RunOnDelete(std::function<void()> on_destroy) : on_destroy_(on_destroy) {}
  ~RunOnDelete() { on_destroy_(); }

private:
  std::function<void()> on_destroy_;
};

void callPrepareCallback(evwatch*, const evwatch_prepare_cb_info*, void* arg) {
  // `arg` contains the MockFunction passed in from evwatch_prepare_new.
  auto callback = static_cast<MockFunction<void()>*>(arg);
  callback->Call();
}

class SchedulableCallbackImplTest : public testing::Test {
protected:
  SchedulableCallbackImplTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test_thread")) {}

  void createCallback(std::function<void()> cb) {
    callbacks_.emplace_back(dispatcher_->createSchedulableCallback(cb));
  }

  Api::ApiPtr api_;
  DispatcherPtr dispatcher_;
  std::vector<SchedulableCallbackPtr> callbacks_;
};

TEST_F(SchedulableCallbackImplTest, ScheduleCurrentAndCancel) {
  MockFunction<void()> callback;

  auto cb = dispatcher_->createSchedulableCallback(callback.AsStdFunction());

  // Cancel is a no-op if not scheduled.
  cb->cancel();
  dispatcher_->run(Dispatcher::RunType::Block);

  // Callback is not invoked if cancelled before it executes.
  cb->scheduleCallbackCurrentIteration();
  EXPECT_TRUE(cb->enabled());
  cb->cancel();
  EXPECT_FALSE(cb->enabled());
  dispatcher_->run(Dispatcher::RunType::Block);

  // Scheduled callback executes.
  cb->scheduleCallbackCurrentIteration();
  EXPECT_CALL(callback, Call);
  dispatcher_->run(Dispatcher::RunType::Block);

  // Callbacks implicitly cancelled if runner is deleted.
  cb->scheduleCallbackCurrentIteration();
  cb.reset();
  dispatcher_->run(Dispatcher::RunType::Block);
}

TEST_F(SchedulableCallbackImplTest, ScheduleNextAndCancel) {
  MockFunction<void()> callback;

  auto cb = dispatcher_->createSchedulableCallback(callback.AsStdFunction());

  // Cancel is a no-op if not scheduled.
  cb->cancel();
  dispatcher_->run(Dispatcher::RunType::Block);

  // Callback is not invoked if cancelled before it executes.
  cb->scheduleCallbackNextIteration();
  EXPECT_TRUE(cb->enabled());
  cb->cancel();
  EXPECT_FALSE(cb->enabled());
  dispatcher_->run(Dispatcher::RunType::Block);

  // Scheduled callback executes.
  cb->scheduleCallbackNextIteration();
  EXPECT_CALL(callback, Call);
  dispatcher_->run(Dispatcher::RunType::Block);

  // Callbacks implicitly cancelled if runner is deleted.
  cb->scheduleCallbackNextIteration();
  cb.reset();
  dispatcher_->run(Dispatcher::RunType::Block);
}

TEST_F(SchedulableCallbackImplTest, ScheduleOrder) {
  MockFunction<void()> callback0;
  createCallback(callback0.AsStdFunction());
  MockFunction<void()> callback1;
  createCallback(callback1.AsStdFunction());
  MockFunction<void()> callback2;
  createCallback(callback2.AsStdFunction());

  // Current iteration callbacks run in the order they are scheduled. Next iteration callbacks run
  // after current iteration callbacks.
  callbacks_[0]->scheduleCallbackNextIteration();
  callbacks_[1]->scheduleCallbackCurrentIteration();
  callbacks_[2]->scheduleCallbackCurrentIteration();
  InSequence s;
  EXPECT_CALL(callback1, Call);
  EXPECT_CALL(callback2, Call);
  EXPECT_CALL(callback0, Call);
  dispatcher_->run(Dispatcher::RunType::Block);
}

TEST_F(SchedulableCallbackImplTest, ScheduleChainingAndCancellation) {
  DispatcherImpl* dispatcher_impl = static_cast<DispatcherImpl*>(dispatcher_.get());
  MockFunction<void()> prepare_callback;
  evwatch_prepare_new(&dispatcher_impl->base(), callPrepareCallback, &prepare_callback);

  MockFunction<void()> callback0, callback1, callback2, callback3, callback4, callback5;
  createCallback(callback0.AsStdFunction());
  createCallback(callback1.AsStdFunction());
  createCallback(callback2.AsStdFunction());
  createCallback(callback3.AsStdFunction());
  createCallback(callback4.AsStdFunction());
  createCallback(callback5.AsStdFunction());

  // Chained callbacks run in the same event loop iteration, as signaled by a single call to
  // prepare_callback. callback3 and callback4 are not invoked because cb2 cancels
  // cb3 and deletes cb4 as part of its execution. cb5 runs after a second call to the
  // prepare callback since it's scheduled for the next iteration.
  callbacks_[0]->scheduleCallbackCurrentIteration();
  InSequence s;
  EXPECT_CALL(prepare_callback, Call);
  EXPECT_CALL(callback0, Call).WillOnce([this]() {
    callbacks_[1]->scheduleCallbackCurrentIteration();
  });
  EXPECT_CALL(callback1, Call).WillOnce([this]() {
    callbacks_[2]->scheduleCallbackCurrentIteration();
    callbacks_[3]->scheduleCallbackCurrentIteration();
    callbacks_[4]->scheduleCallbackCurrentIteration();
    callbacks_[5]->scheduleCallbackNextIteration();
  });
  EXPECT_CALL(callback2, Call).WillOnce([this]() {
    EXPECT_TRUE(callbacks_[3]->enabled());
    callbacks_[3]->cancel();
    EXPECT_TRUE(callbacks_[4]->enabled());
    callbacks_[4].reset();
  });
  EXPECT_CALL(prepare_callback, Call);
  EXPECT_CALL(callback5, Call);
  dispatcher_->run(Dispatcher::RunType::Block);
}

TEST_F(SchedulableCallbackImplTest, RescheduleNext) {
  DispatcherImpl* dispatcher_impl = static_cast<DispatcherImpl*>(dispatcher_.get());
  MockFunction<void()> prepare_callback;
  evwatch_prepare_new(&dispatcher_impl->base(), callPrepareCallback, &prepare_callback);

  MockFunction<void()> callback0, callback1, callback2, callback3;
  createCallback(callback0.AsStdFunction());
  createCallback(callback1.AsStdFunction());
  createCallback(callback2.AsStdFunction());
  createCallback(callback3.AsStdFunction());

  // Schedule callbacks 0 and 1 outside the loop, both will run in the same iteration of the event
  // loop.
  callbacks_[0]->scheduleCallbackCurrentIteration();
  callbacks_[1]->scheduleCallbackNextIteration();

  InSequence s;
  EXPECT_CALL(prepare_callback, Call);
  EXPECT_CALL(callback0, Call).WillOnce([this]() {
    // Callback 1 was scheduled from the previous iteration, expect it to fire in the current
    // iteration despite the attempt to reschedule.
    callbacks_[1]->scheduleCallbackNextIteration();
    // Callback 2 expected to execute next iteration because current called before next.
    callbacks_[2]->scheduleCallbackCurrentIteration();
    callbacks_[2]->scheduleCallbackNextIteration();
    // Callback 3 expected to execute next iteration because next was called before current.
    callbacks_[3]->scheduleCallbackNextIteration();
    callbacks_[3]->scheduleCallbackCurrentIteration();
  });
  EXPECT_CALL(callback1, Call);
  EXPECT_CALL(callback2, Call);
  EXPECT_CALL(prepare_callback, Call);
  EXPECT_CALL(callback3, Call);
  dispatcher_->run(Dispatcher::RunType::Block);
}

class TestDeferredDeletable : public DeferredDeletable {
public:
  TestDeferredDeletable(std::function<void()> on_destroy) : on_destroy_(on_destroy) {}
  ~TestDeferredDeletable() override { on_destroy_(); }

private:
  std::function<void()> on_destroy_;
};

class TestDispatcherThreadDeletable : public DispatcherThreadDeletable {
public:
  TestDispatcherThreadDeletable(std::function<void()> on_destroy) : on_destroy_(on_destroy) {}
  ~TestDispatcherThreadDeletable() override { on_destroy_(); }

private:
  std::function<void()> on_destroy_;
};

TEST(DeferredDeleteTest, DeferredDelete) {
  InSequence s;
  Api::ApiPtr api = Api::createApiForTest();
  DispatcherPtr dispatcher(api->allocateDispatcher("test_thread"));
  MockFunction<void()> callback1;

  dispatcher->deferredDelete(
      DeferredDeletablePtr{new TestDeferredDeletable(callback1.AsStdFunction())});

  // The first one will get deleted inline.
  EXPECT_CALL(callback1, Call);
  dispatcher->clearDeferredDeleteList();

  // This one does a nested deferred delete. We should need two clear calls to actually get
  // rid of it with the vector swapping. We also test that inline clear() call does nothing.
  MockFunction<void()> callback2, callback3;
  dispatcher->deferredDelete(
      DeferredDeletablePtr{new TestDeferredDeletable(callback2.AsStdFunction())});

  EXPECT_CALL(callback2, Call).WillOnce([&]() {
    dispatcher->deferredDelete(
        DeferredDeletablePtr{new TestDeferredDeletable(callback3.AsStdFunction())});
    dispatcher->clearDeferredDeleteList();
  });
  dispatcher->clearDeferredDeleteList();

  EXPECT_CALL(callback3, Call);
  dispatcher->clearDeferredDeleteList();
}

TEST(DeferredTaskTest, DeferredTask) {
  InSequence s;
  Api::ApiPtr api = Api::createApiForTest();
  DispatcherPtr dispatcher(api->allocateDispatcher("test_thread"));
  MockFunction<void()> callback1;

  DeferredTaskUtil::deferredRun(*dispatcher, callback1.AsStdFunction());
  // The first one will get deleted inline.
  EXPECT_CALL(callback1, Call);
  dispatcher->clearDeferredDeleteList();

  // Deferred task is scheduled FIFO.
  MockFunction<void()> callback2, callback3;
  DeferredTaskUtil::deferredRun(*dispatcher, callback2.AsStdFunction());
  DeferredTaskUtil::deferredRun(*dispatcher, callback3.AsStdFunction());
  EXPECT_CALL(callback2, Call);
  EXPECT_CALL(callback3, Call);
  dispatcher->clearDeferredDeleteList();
}

TEST(DeferredDeleteTest, DeferredDeleteAndPostOrdering) {
  InSequence s;

  Api::ApiPtr api = Api::createApiForTest();
  DispatcherPtr dispatcher(api->allocateDispatcher("test_thread"));
  MockFunction<void()> post_callback, delete_callback;

  // DeferredDelete should always run before post callbacks.
  EXPECT_CALL(delete_callback, Call);
  EXPECT_CALL(post_callback, Call);

  dispatcher->post(post_callback.AsStdFunction());
  dispatcher->deferredDelete(
      std::make_unique<TestDeferredDeletable>(delete_callback.AsStdFunction()));
  dispatcher->run(Dispatcher::RunType::NonBlock);
}

class DispatcherImplTest : public testing::Test {
protected:
  DispatcherImplTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test_thread")) {
    dispatcher_thread_ = api_->threadFactory().createThread([this]() {
      // Must create a keepalive timer to keep the dispatcher from exiting.
      std::chrono::milliseconds time_interval(500);
      keepalive_timer_ = dispatcher_->createTimer(
          [this, time_interval]() { keepalive_timer_->enableTimer(time_interval); });
      keepalive_timer_->enableTimer(time_interval);

      dispatcher_->run(Dispatcher::RunType::Block);
    });
  }

  ~DispatcherImplTest() override {
    dispatcher_->exit();
    dispatcher_thread_->join();
  }

  void timerTest(std::function<void(Timer&)> enable_timer_delegate) {
    {
      Thread::LockGuard lock(mu_);
      work_finished_ = false;
    }
    TimerPtr timer;
    dispatcher_->post([this, &timer, enable_timer_delegate]() {
      {
        Thread::LockGuard lock(mu_);
        timer = dispatcher_->createTimer([this]() {
          {
            Thread::LockGuard lock(mu_);
            ASSERT(!work_finished_);
            work_finished_ = true;
          }
          cv_.notifyOne();
        });
        EXPECT_FALSE(timer->enabled());
        enable_timer_delegate(*timer);
        EXPECT_TRUE(timer->enabled());
      }
    });

    Thread::LockGuard lock(mu_);
    while (!work_finished_) {
      cv_.wait(mu_);
    }
  }

  NiceMock<Stats::MockStore> store_; // Used in InitializeStats, must outlive dispatcher_->exit().
  Stats::Scope& scope_{*store_.rootScope()};
  Api::ApiPtr api_;
  Thread::ThreadPtr dispatcher_thread_;
  DispatcherPtr dispatcher_;
  Thread::MutexBasicLockable mu_;
  Thread::CondVar cv_;

  bool work_finished_{false};
  TimerPtr keepalive_timer_;
};

// TODO(mergeconflict): We also need integration testing to validate that the expected histograms
// are written when `enable_dispatcher_stats` is true. See issue #6582.
TEST_F(DispatcherImplTest, InitializeStats) {
  EXPECT_CALL(store_,
              histogram("test.dispatcher.loop_duration_us", Stats::Histogram::Unit::Microseconds));
  EXPECT_CALL(store_,
              histogram("test.dispatcher.poll_delay_us", Stats::Histogram::Unit::Microseconds));
  dispatcher_->initializeStats(scope_, "test.");
}

// With the restart feature on, the dispatcher also creates loop_cpu_time.
TEST_F(DispatcherImplTest, InitializeStatsWithLoopCpuTime) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.restart_features.dispatcher_loop_cpu_time", "true"}});
  EXPECT_CALL(store_,
              histogram("test.dispatcher.loop_duration_us", Stats::Histogram::Unit::Microseconds));
  EXPECT_CALL(store_,
              histogram("test.dispatcher.poll_delay_us", Stats::Histogram::Unit::Microseconds));
  EXPECT_CALL(store_,
              histogram("test.dispatcher.loop_cpu_time", Stats::Histogram::Unit::Microseconds));
  dispatcher_->initializeStats(scope_, "test.");
  // initializeStats reads the feature in a posted callback, so wait for the posts to run before the
  // scoped runtime goes away.
  dispatcher_->post([this]() {
    {
      Thread::LockGuard lock(mu_);
      work_finished_ = true;
    }
    cv_.notifyOne();
  });
  Thread::LockGuard lock(mu_);
  while (!work_finished_) {
    cv_.wait(mu_);
  }
}

#ifdef CLOCK_THREAD_CPUTIME_ID
// What the dispatcher's loop_duration_us and loop_cpu_time histograms recorded, written on the
// dispatcher thread and read on the test thread.
struct LoopSamples {
  Thread::MutexBasicLockable mu;
  uint64_t durations ABSL_GUARDED_BY(mu){0};
  // Pairs of (loop_duration_us, loop_cpu_time) recorded for one event loop iteration.
  std::vector<std::pair<uint64_t, uint64_t>> iterations ABSL_GUARDED_BY(mu);
  // A loop_cpu_time sample with no loop_duration_us sample of its own iteration before it.
  uint64_t unpaired_cpu ABSL_GUARDED_BY(mu){0};
  // A loop_duration_us sample that the next one followed with no loop_cpu_time sample between.
  uint64_t unpaired_durations ABSL_GUARDED_BY(mu){0};
  bool duration_pending ABSL_GUARDED_BY(mu){false};
  uint64_t last_duration ABSL_GUARDED_BY(mu){0};
};

class DispatcherLoopCpuTimeTest : public DispatcherImplTest {
protected:
  // The dispatcher thread records until the fixture joins it, so the samples outlive the test body.
  std::shared_ptr<LoopSamples> recordSamples() {
    auto samples = std::make_shared<LoopSamples>();
    ON_CALL(store_, deliverHistogramToSinks(_, _))
        .WillByDefault([samples](const Stats::Histogram& histogram, uint64_t value) {
          Thread::LockGuard lock(samples->mu);
          if (histogram.name() == "test.dispatcher.loop_duration_us") {
            ++samples->durations;
            if (samples->duration_pending) {
              ++samples->unpaired_durations;
            }
            samples->duration_pending = true;
            samples->last_duration = value;
          } else if (histogram.name() == "test.dispatcher.loop_cpu_time") {
            if (!samples->duration_pending) {
              ++samples->unpaired_cpu;
            }
            samples->duration_pending = false;
            samples->iterations.emplace_back(samples->last_duration, value);
          }
        });
    return samples;
  }

  // Waits up to ten seconds for the samples to satisfy `done`.
  static bool waitFor(LoopSamples& samples, const std::function<bool(LoopSamples&)>& done) {
    for (int attempt = 0; attempt < 1000; ++attempt) {
      {
        Thread::LockGuard lock(samples.mu);
        if (done(samples)) {
          return true;
        }
      }
      absl::SleepFor(absl::Milliseconds(10));
    }
    return false;
  }

  static bool waitForIteration(LoopSamples& samples,
                               const std::function<bool(uint64_t, uint64_t)>& matches) {
    return waitFor(samples, [&matches](LoopSamples& s) ABSL_NO_THREAD_SAFETY_ANALYSIS {
      for (const auto& [duration, cpu] : s.iterations) {
        if (matches(duration, cpu)) {
          return true;
        }
      }
      return false;
    });
  }
};

// With the restart feature on, loop_cpu_time reads the thread CPU clock inside the span
// loop_duration_us measures, so an iteration that sleeps shows a long loop duration with little CPU
// time, while one that computes shows CPU time close to its loop duration.
TEST_F(DispatcherLoopCpuTimeTest, SeparatesWaitingFromComputing) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.restart_features.dispatcher_loop_cpu_time", "true"}});
  auto samples = recordSamples();
  dispatcher_->initializeStats(scope_, "test.");
  // The iteration that runs the posted initializeStats is never recorded, so wait for a recorded
  // one before posting the work to measure.
  ASSERT_TRUE(waitFor(*samples, [](LoopSamples& s) ABSL_NO_THREAD_SAFETY_ANALYSIS {
    return !s.iterations.empty();
  }));

  // An iteration that sleeps for 100 ms uses almost no CPU of its own, while another thread of the
  // process spins, so a process CPU clock in place of the thread clock would read about 100 ms.
  std::atomic<bool> spin{true};
  Thread::ThreadPtr spinner = api_->threadFactory().createThread([&spin]() {
    while (spin.load()) {
    }
  });
  dispatcher_->post([]() { absl::SleepFor(absl::Milliseconds(100)); });
  EXPECT_TRUE(waitForIteration(
      *samples, [](uint64_t duration, uint64_t cpu) { return duration >= 100000 && cpu < 20000; }));
  spin = false;
  spinner->join();

  // An iteration that spins until the thread has used 50 ms of CPU records at least that much, and
  // no more than its loop duration.
  dispatcher_->post([]() {
    timespec start, now;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &start);
    do {
      clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    } while ((now.tv_sec - start.tv_sec) * 1000000000L + (now.tv_nsec - start.tv_nsec) < 50000000L);
  });
  EXPECT_TRUE(waitForIteration(*samples, [](uint64_t duration, uint64_t cpu) {
    return cpu >= 50000 && cpu <= duration + 1000;
  }));

  // Every loop_cpu_time sample follows the loop_duration_us sample of its own iteration, and every
  // recorded iteration has both.
  Thread::LockGuard lock(samples->mu);
  EXPECT_EQ(0U, samples->unpaired_cpu);
  EXPECT_EQ(0U, samples->unpaired_durations);
}

// With the restart feature at its default, loop_duration_us records and loop_cpu_time does not.
TEST_F(DispatcherLoopCpuTimeTest, OffByDefault) {
  auto samples = recordSamples();
  dispatcher_->initializeStats(scope_, "test.");
  dispatcher_->post([]() { absl::SleepFor(absl::Milliseconds(10)); });
  ASSERT_TRUE(waitFor(*samples, [](LoopSamples& s)
                                    ABSL_NO_THREAD_SAFETY_ANALYSIS { return s.durations >= 2; }));
  Thread::LockGuard lock(samples->mu);
  EXPECT_TRUE(samples->iterations.empty());
  EXPECT_EQ(0U, samples->unpaired_cpu);
}
#endif

TEST_F(DispatcherImplTest, Post) {
  dispatcher_->post([this]() {
    {
      Thread::LockGuard lock(mu_);
      ASSERT(!work_finished_);
      work_finished_ = true;
    }
    cv_.notifyOne();
  });

  Thread::LockGuard lock(mu_);
  while (!work_finished_) {
    cv_.wait(mu_);
  }
}

TEST_F(DispatcherImplTest, PostExecuteAndDestructOrder) {
  MockFunction<void()> parent_callback, deferred_delete_callback, run_callback1, delete_callback1,
      run_callback2, delete_callback2;

  // Expect the following events to happen in order. The destructor of the post callback should run
  // before execution of the next post callback starts. The post callback runner should yield after
  // running each group of callbacks in a chain, so the deferred deletion should run before the
  // post callbacks that are also scheduled by the parent post callback.
  InSequence s;
  EXPECT_CALL(parent_callback, Call);
  EXPECT_CALL(deferred_delete_callback, Call);
  EXPECT_CALL(run_callback1, Call);
  EXPECT_CALL(delete_callback1, Call);
  EXPECT_CALL(run_callback2, Call);
  EXPECT_CALL(delete_callback2, Call);

  dispatcher_->post([&]() {
    parent_callback.Call();
    auto on_delete_task1 = std::make_shared<RunOnDelete>(delete_callback1.AsStdFunction());
    dispatcher_->post([&run_callback1, on_delete_task1]() { run_callback1.Call(); });
    auto on_delete_task2 = std::make_shared<RunOnDelete>(delete_callback2.AsStdFunction());
    dispatcher_->post([&run_callback2, on_delete_task2]() { run_callback2.Call(); });
    dispatcher_->post([this]() {
      {
        Thread::LockGuard lock(mu_);
        ASSERT(!work_finished_);
        work_finished_ = true;
      }
      cv_.notifyOne();
    });
    dispatcher_->deferredDelete(
        std::make_unique<TestDeferredDeletable>(deferred_delete_callback.AsStdFunction()));
  });

  Thread::LockGuard lock(mu_);
  while (!work_finished_) {
    cv_.wait(mu_);
  }
}

// Ensure that there is no deadlock related to calling a posted callback, or
// destructing a closure when finished calling it.
TEST_F(DispatcherImplTest, RunPostCallbacksLocking) {
  class PostOnDestruct {
  public:
    PostOnDestruct(Dispatcher& dispatcher) : dispatcher_(dispatcher) {}
    ~PostOnDestruct() {
      dispatcher_.post([]() {});
    }
    void method() {}
    Dispatcher& dispatcher_;
  };

  {
    // Block dispatcher first to ensure that both posted events below are handled
    // by a single call to runPostCallbacks().
    //
    // This also ensures that the post_lock_ is not held while callbacks are called,
    // or else this would deadlock.
    Thread::LockGuard lock(mu_);
    dispatcher_->post([this]() { Thread::LockGuard lock(mu_); });

    auto post_on_destruct = std::make_shared<PostOnDestruct>(*dispatcher_);
    dispatcher_->post([=]() { post_on_destruct->method(); });
    dispatcher_->post([this]() {
      {
        Thread::LockGuard lock(mu_);
        ASSERT(!work_finished_);
        work_finished_ = true;
      }
      cv_.notifyOne();
    });
  }

  Thread::LockGuard lock(mu_);
  while (!work_finished_) {
    cv_.wait(mu_);
  }
}

TEST_F(DispatcherImplTest, DispatcherThreadDeleted) {
  dispatcher_->deleteInDispatcherThread(std::make_unique<TestDispatcherThreadDeletable>(
      [this, id = api_->threadFactory().currentThreadId()]() {
        ASSERT(id != api_->threadFactory().currentThreadId());
        {
          Thread::LockGuard lock(mu_);
          ASSERT(!work_finished_);
          work_finished_ = true;
        }
        cv_.notifyOne();
      }));

  Thread::LockGuard lock(mu_);
  while (!work_finished_) {
    cv_.wait(mu_);
  }
}

TEST(DispatcherThreadDeletedImplTest, DispatcherThreadDeletedAtNextCycle) {
  Api::ApiPtr api_(Api::createApiForTest());
  DispatcherPtr dispatcher(api_->allocateDispatcher("test_thread"));
  std::vector<MockFunction<void()>> callbacks(3);
  dispatcher->deleteInDispatcherThread(
      std::make_unique<TestDispatcherThreadDeletable>(callbacks[0].AsStdFunction()));
  EXPECT_CALL(callbacks[0], Call);
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  dispatcher->deleteInDispatcherThread(
      std::make_unique<TestDispatcherThreadDeletable>(callbacks[1].AsStdFunction()));
  dispatcher->deleteInDispatcherThread(
      std::make_unique<TestDispatcherThreadDeletable>(callbacks[2].AsStdFunction()));
  EXPECT_CALL(callbacks[1], Call);
  EXPECT_CALL(callbacks[2], Call);
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);
}

class DispatcherShutdownTest : public testing::Test {
protected:
  DispatcherShutdownTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test_thread")) {}

  Api::ApiPtr api_;
  DispatcherPtr dispatcher_;
};

TEST_F(DispatcherShutdownTest, ShutdownClearThreadLocalDeletables) {
  MockFunction<void()> callback;

  dispatcher_->deleteInDispatcherThread(
      std::make_unique<TestDispatcherThreadDeletable>(callback.AsStdFunction()));
  EXPECT_CALL(callback, Call);
  dispatcher_->shutdown();
}

TEST_F(DispatcherShutdownTest, ShutdownDoesnotClearDeferredListOrPostCallback) {
  MockFunction<void()> callback, deferred_callback, post_callback;

  {
    InSequence s;

    dispatcher_->deferredDelete(
        std::make_unique<TestDeferredDeletable>(deferred_callback.AsStdFunction()));
    dispatcher_->post(post_callback.AsStdFunction());
    dispatcher_->deleteInDispatcherThread(
        std::make_unique<TestDispatcherThreadDeletable>(callback.AsStdFunction()));
    EXPECT_CALL(callback, Call);
    dispatcher_->shutdown();

    ::testing::Mock::VerifyAndClearExpectations(&callback);
    EXPECT_CALL(deferred_callback, Call);
    dispatcher_.reset();
  }
}

TEST_F(DispatcherShutdownTest, DestroyClearAllList) {
  MockFunction<void()> callback, deferred_callback;
  dispatcher_->deferredDelete(
      std::make_unique<TestDeferredDeletable>(deferred_callback.AsStdFunction()));
  dispatcher_->deleteInDispatcherThread(
      std::make_unique<TestDispatcherThreadDeletable>(callback.AsStdFunction()));
  {
    InSequence s;
    EXPECT_CALL(deferred_callback, Call);
    EXPECT_CALL(callback, Call);
    dispatcher_.reset();
  }
}

TEST_F(DispatcherImplTest, Timer) {
  timerTest([](Timer& timer) { timer.enableTimer(std::chrono::milliseconds(0)); });
  timerTest([](Timer& timer) { timer.enableTimer(std::chrono::milliseconds(50)); });
  timerTest([](Timer& timer) { timer.enableHRTimer(std::chrono::microseconds(50)); });
}

TEST_F(DispatcherImplTest, TimerWithScope) {
  TimerPtr timer;
  MockScopeTrackedObject scope;
  dispatcher_->post([this, &timer, &scope]() {
    {
      // Expect a call to dumpState. The timer will call onFatalError during
      // the alarm interval, and if the scope is tracked correctly this will
      // result in a dumpState call.
      EXPECT_CALL(scope, dumpState(_, _));
      Thread::LockGuard lock(mu_);
      timer = dispatcher_->createTimer([this]() {
        {
          Thread::LockGuard lock(mu_);
          static_cast<DispatcherImpl*>(dispatcher_.get())->onFatalError(std::cerr);
          ASSERT(!work_finished_);
          work_finished_ = true;
        }
        cv_.notifyOne();
      });
      EXPECT_FALSE(timer->enabled());
      timer->enableTimer(std::chrono::milliseconds(50), &scope);
      EXPECT_TRUE(timer->enabled());
    }
  });

  Thread::LockGuard lock(mu_);
  while (!work_finished_) {
    cv_.wait(mu_);
  }
}

TEST_F(DispatcherImplTest, IsThreadSafe) {
  dispatcher_->post([this]() {
    {
      Thread::LockGuard lock(mu_);
      // Thread safe because it is called within the dispatcher thread's context.
      EXPECT_TRUE(dispatcher_->isThreadSafe());
      ASSERT(!work_finished_);
      work_finished_ = true;
    }
    cv_.notifyOne();
  });

  Thread::LockGuard lock(mu_);
  while (!work_finished_) {
    cv_.wait(mu_);
  }
  // Not thread safe because it is not called within the dispatcher thread's context.
  EXPECT_FALSE(dispatcher_->isThreadSafe());
}

TEST_F(DispatcherImplTest, ShouldDumpNothingIfNoTrackedObjects) {
  std::array<char, 1024> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};

  // Call on FatalError to trigger dumps of tracked objects.
  dispatcher_->post([this, &ostream]() {
    Thread::LockGuard lock(mu_);
    static_cast<DispatcherImpl*>(dispatcher_.get())->onFatalError(ostream);
    work_finished_ = true;
    cv_.notifyOne();
  });

  Thread::LockGuard lock(mu_);
  while (!work_finished_) {
    cv_.wait(mu_);
  }

  // Check ostream still empty.
  EXPECT_EQ(ostream.contents(), "");
}

TEST_F(DispatcherImplTest, ShouldDumpTrackedObjectsInFILO) {
  std::array<char, 1024> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};

  // Call on FatalError to trigger dumps of tracked objects.
  dispatcher_->post([this, &ostream]() {
    Thread::LockGuard lock(mu_);

    // Add several tracked objects to the dispatcher
    MessageTrackedObject first{"first"};
    ScopeTrackerScopeState first_state{&first, *dispatcher_};
    MessageTrackedObject second{"second"};
    ScopeTrackerScopeState second_state{&second, *dispatcher_};
    MessageTrackedObject third{"third"};
    ScopeTrackerScopeState third_state{&third, *dispatcher_};

    static_cast<DispatcherImpl*>(dispatcher_.get())->onFatalError(ostream);
    work_finished_ = true;
    cv_.notifyOne();
  });

  Thread::LockGuard lock(mu_);
  while (!work_finished_) {
    cv_.wait(mu_);
  }

  // Check the dump includes and registered objects in a FILO order.
  EXPECT_EQ(ostream.contents(), "thirdsecondfirst");
}

TEST_F(DispatcherImplTest, TracksIfTrackedObjectStackEmpty) {
  // Post on the dispatcher thread.
  dispatcher_->post([this]() {
    Thread::LockGuard lock(mu_);

    // Initially should be empty
    ASSERT_TRUE(dispatcher_->trackedObjectStackIsEmpty());

    // Add Tracked Object
    {
      MessageTrackedObject first{"first"};
      ScopeTrackerScopeState first_state{&first, *dispatcher_};

      EXPECT_FALSE(dispatcher_->trackedObjectStackIsEmpty());
    }

    // Should be empty now
    EXPECT_TRUE(dispatcher_->trackedObjectStackIsEmpty());

    work_finished_ = true;
    cv_.notifyOne();
  });

  Thread::LockGuard lock(mu_);
  while (!work_finished_) {
    cv_.wait(mu_);
  }
}

class TestFatalAction : public Server::Configuration::FatalAction {
public:
  void run(absl::Span<const ScopeTrackedObject* const> /*tracked_objects*/) override {
    ++times_ran_;
  }
  bool isAsyncSignalSafe() const override { return true; }
  int getNumTimesRan() { return times_ran_; }

private:
  int times_ran_ = 0;
};

TEST_F(DispatcherImplTest, OnlyRunsFatalActionsIfRunningOnSameThread) {
  FatalAction::FatalActionPtrList actions;
  actions.emplace_back(std::make_unique<TestFatalAction>());
  auto* action = dynamic_cast<TestFatalAction*>(actions.front().get());

  ASSERT_EQ(action->getNumTimesRan(), 0);

  // Should not run as dispatcher isn't running yet
  auto non_running_dispatcher = api_->allocateDispatcher("non_running_thread");
  static_cast<DispatcherImpl*>(non_running_dispatcher.get())
      ->runFatalActionsOnTrackedObject(actions);
  ASSERT_EQ(action->getNumTimesRan(), 0);

  // Make sure the test_thread has called dispatcher_.run().
  dispatcher_->post([this]() {
    {
      Thread::LockGuard lock(mu_);
      ASSERT(!work_finished_);
      work_finished_ = true;
    }
    cv_.notifyOne();
  });

  {
    Thread::LockGuard lock(mu_);
    while (!work_finished_) {
      cv_.wait(mu_);
    }
  }
  // Should not run when not on same thread
  static_cast<DispatcherImpl*>(dispatcher_.get())->runFatalActionsOnTrackedObject(actions);
  ASSERT_EQ(action->getNumTimesRan(), 0);

  // Should run since on same thread as dispatcher
  work_finished_ = false;
  dispatcher_->post([this, &actions]() {
    {
      Thread::LockGuard lock(mu_);
      static_cast<DispatcherImpl*>(dispatcher_.get())->runFatalActionsOnTrackedObject(actions);
      ASSERT(!work_finished_);
      work_finished_ = true;
    }
    cv_.notifyOne();
  });

  Thread::LockGuard lock(mu_);
  while (!work_finished_) {
    cv_.wait(mu_);
  }

  EXPECT_EQ(action->getNumTimesRan(), 1);
}

class NotStartedDispatcherImplTest : public testing::Test {
protected:
  NotStartedDispatcherImplTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test_thread")) {}

  Api::ApiPtr api_;
  DispatcherPtr dispatcher_;
};

TEST_F(NotStartedDispatcherImplTest, IsThreadSafe) {
  // Thread safe because the dispatcher has not started.
  // Therefore, no thread id has been assigned.
  EXPECT_TRUE(dispatcher_->isThreadSafe());
}

class DispatcherMonotonicTimeTest : public testing::Test {
protected:
  DispatcherMonotonicTimeTest() : api_(Api::createApiForTest()) {
    dispatcher_ = api_->allocateDispatcher("test_thread");
    dispatcher_->initializeStats(scope_);
  }
  ~DispatcherMonotonicTimeTest() override = default;

  NiceMock<Stats::MockStore> store_; // Used in InitializeStats, must outlive dispatcher_->exit().
  Stats::Scope& scope_{*store_.rootScope()};
  TestScopedRuntime runtime_;
  Api::ApiPtr api_;
  DispatcherPtr dispatcher_;
  MonotonicTime time_;
};

TEST_F(DispatcherMonotonicTimeTest, UpdateApproximateMonotonicTime) {
  dispatcher_->updateApproximateMonotonicTime();
  MonotonicTime time1 = dispatcher_->approximateMonotonicTime();
  Event::TimerPtr timer = dispatcher_->createTimer([&] {
    // Approximate time should have been updated in this loop to 1s later.
    MonotonicTime time2 = dispatcher_->approximateMonotonicTime();
    EXPECT_LT(time1, time2);
    // Time2 should be updated roughly 2000ms later than time1.
    EXPECT_NEAR(2000, std::chrono::duration_cast<std::chrono::milliseconds>(time2 - time1).count(),
                100);
  });
  timer->enableTimer(std::chrono::seconds(2));

  dispatcher_->run(Dispatcher::RunType::Block);
}

TEST_F(DispatcherMonotonicTimeTest, ApproximateMonotonicTime) {
  // approximateMonotonicTime is constant within one event loop run.
  dispatcher_->post([this]() {
    {
      time_ = dispatcher_->approximateMonotonicTime();
      EXPECT_EQ(time_, dispatcher_->approximateMonotonicTime());
    }
  });

  dispatcher_->run(Dispatcher::RunType::Block);

  // approximateMonotonicTime is increasing between event loop runs.
  dispatcher_->post([this]() {
    {
      EXPECT_LT(time_, dispatcher_->approximateMonotonicTime());
    }
  });

  dispatcher_->run(Dispatcher::RunType::Block);
}

class TimerImplTest : public testing::Test {
protected:
  TimerImplTest() {
    // Hook into event loop prepare and check events.
    evwatch_prepare_new(&libevent_base_, callPrepareCallback, &prepare_callback_);
    evwatch_check_new(&libevent_base_, onCheck, this);
  }
  ~TimerImplTest() override { ASSERT(check_callbacks_.empty()); }

  // Run a callback inside the event loop. The libevent monotonic time used for timer registration
  // is frozen while within this callback, so timers enabled within this callback end up with the
  // requested relative registration times. The callback can invoke advanceLibeventTime() to force
  // the libevent monotonic time forward before libevent determines the list of triggered timers.
  void runInEventLoop(std::function<void()> cb) {
    check_callbacks_.emplace_back(cb);

    // Add a callback to the event loop to force it to run at least once despite there being no
    // registered timers yet.
    auto callback = dispatcher_->createSchedulableCallback([]() {});
    callback->scheduleCallbackCurrentIteration();

    in_event_loop_ = true;
    dispatcher_->run(Dispatcher::RunType::NonBlock);
    in_event_loop_ = false;
  }

  // Advance time forward while updating the libevent's time cache and monotonic time reference.
  // Pushing the monotonic time reference forward eliminates the possibility of time moving
  // backwards and breaking the overly picky TimerImpl tests below.
  void advanceLibeventTime(absl::Duration duration) {
    ASSERT(in_event_loop_);
    requested_advance_ += duration;
    adjustCachedTime();
  }

  // Similar to advanceLibeventTime, but for use in mock callback actions. Monotonic time will be
  // moved forward at the start of the next event loop iteration.
  void advanceLibeventTimeNextIteration(absl::Duration duration) {
    ASSERT(in_event_loop_);
    requested_advance_ += duration;
  }

  Api::ApiPtr api_{Api::createApiForTest()};
  DispatcherPtr dispatcher_{api_->allocateDispatcher("test_thread")};
  event_base& libevent_base_{static_cast<DispatcherImpl&>(*dispatcher_).base()};
  MockFunction<void()> prepare_callback_;
  std::vector<SchedulableCallbackPtr> callbacks_;

private:
  static void onCheck(evwatch*, const evwatch_check_cb_info*, void* arg) {
    // `arg` contains the TimerImplTest passed in from evwatch_check_new.
    auto self = static_cast<TimerImplTest*>(arg);
    auto check_callbacks = self->check_callbacks_;
    self->check_callbacks_.clear();
    for (const auto& cb : check_callbacks) {
      cb();
    }
    self->adjustCachedTime();
  }

  absl::Duration cachedTimeAsDuration() const {
    timeval tv;
    int ret = event_base_gettimeofday_cached(&libevent_base_, &tv);
    RELEASE_ASSERT(ret == 0, "event_base_gettimeofday_cached failed");
    return absl::DurationFromTimeval(tv);
  }

  void adjustCachedTime() {
    auto start = cachedTimeAsDuration();
    // Sanity check: ensure that cache time is in use.
    EXPECT_EQ(start, cachedTimeAsDuration());

    while (cachedTimeAsDuration() - start < requested_advance_) {
      absl::SleepFor(absl::Milliseconds(1));
      event_base_update_cache_time(&libevent_base_);
    }
    requested_advance_ = absl::ZeroDuration();
  }

  absl::Duration requested_advance_ = absl::ZeroDuration();
  std::vector<std::function<void()>> check_callbacks_;
  bool in_event_loop_{};
};

TEST_F(TimerImplTest, TimerEnabledDisabled) {
  InSequence s;

  Event::TimerPtr timer = dispatcher_->createTimer([] {});
  EXPECT_FALSE(timer->enabled());
  timer->enableTimer(std::chrono::milliseconds(0));
  EXPECT_TRUE(timer->enabled());
  EXPECT_CALL(prepare_callback_, Call);
  dispatcher_->run(Dispatcher::RunType::NonBlock);
  EXPECT_FALSE(timer->enabled());
  timer->enableHRTimer(std::chrono::milliseconds(0));
  EXPECT_TRUE(timer->enabled());
  EXPECT_CALL(prepare_callback_, Call);
  dispatcher_->run(Dispatcher::RunType::NonBlock);
  EXPECT_FALSE(timer->enabled());
}

TEST_F(TimerImplTest, ChangeTimerBackwardsBeforeRun) {
  MockFunction<void()> callback1, callback2, callback3;
  Event::TimerPtr timer1 = dispatcher_->createTimer(callback1.AsStdFunction());
  Event::TimerPtr timer2 = dispatcher_->createTimer(callback2.AsStdFunction());
  Event::TimerPtr timer3 = dispatcher_->createTimer(callback3.AsStdFunction());

  // Expect callback3 to trigger first because the deadlines for timers 1 and 2 was moved backwards.
  InSequence s;
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback3, Call);
  EXPECT_CALL(callback2, Call);
  EXPECT_CALL(callback1, Call);
  runInEventLoop([&]() {
    timer1->enableTimer(std::chrono::milliseconds(0));
    timer2->enableTimer(std::chrono::milliseconds(1));
    timer3->enableTimer(std::chrono::milliseconds(2));
    timer2->enableTimer(std::chrono::milliseconds(3));
    timer1->enableTimer(std::chrono::milliseconds(4));

    // Advance time by 10ms so timers above all trigger in the same loop iteration.
    advanceLibeventTime(absl::Milliseconds(10));
  });
}

TEST_F(TimerImplTest, ChangeTimerForwardsToZeroBeforeRun) {
  MockFunction<void()> callback1, callback2;
  Event::TimerPtr timer1 = dispatcher_->createTimer(callback1.AsStdFunction());
  Event::TimerPtr timer2 = dispatcher_->createTimer(callback2.AsStdFunction());

  // Expect callback1 to trigger first because timer1's deadline was moved forward.
  InSequence s;
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback1, Call);
  EXPECT_CALL(callback2, Call);
  runInEventLoop([&]() {
    timer1->enableTimer(std::chrono::milliseconds(2));
    timer2->enableTimer(std::chrono::milliseconds(1));
    timer1->enableTimer(std::chrono::milliseconds(0));

    // Advance time by 10ms so timers above all trigger in the same loop iteration.
    advanceLibeventTime(absl::Milliseconds(10));
  });
}

TEST_F(TimerImplTest, ChangeTimerForwardsToNonZeroBeforeRun) {
  MockFunction<void()> callback1, callback2;
  Event::TimerPtr timer1 = dispatcher_->createTimer(callback1.AsStdFunction());
  Event::TimerPtr timer2 = dispatcher_->createTimer(callback2.AsStdFunction());

  // Expect callback1 to trigger first because timer1's deadline was moved forward.
  InSequence s;
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback1, Call);
  EXPECT_CALL(callback2, Call);
  runInEventLoop([&]() {
    timer1->enableTimer(std::chrono::milliseconds(3));
    timer2->enableTimer(std::chrono::milliseconds(2));
    timer1->enableTimer(std::chrono::milliseconds(1));

    // Advance time by 10ms so timers above all trigger in the same loop iteration.
    advanceLibeventTime(absl::Milliseconds(10));
  });
}

TEST_F(TimerImplTest, ChangeLargeTimerForwardToZeroBeforeRun) {
  MockFunction<void()> callback1, callback2;
  Event::TimerPtr timer1 = dispatcher_->createTimer(callback1.AsStdFunction());
  Event::TimerPtr timer2 = dispatcher_->createTimer(callback2.AsStdFunction());

  // Expect callback1 to trigger because timer1's deadline was moved forward.
  InSequence s;
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback1, Call);
  EXPECT_CALL(prepare_callback_, Call);
  runInEventLoop([&]() {
    timer1->enableTimer(std::chrono::seconds(2000));
    timer2->enableTimer(std::chrono::seconds(1000));
    timer1->enableTimer(std::chrono::seconds(0));
  });
}

TEST_F(TimerImplTest, ChangeLargeTimerForwardToNonZeroBeforeRun) {
  MockFunction<void()> callback1, callback2;
  Event::TimerPtr timer1 = dispatcher_->createTimer(callback1.AsStdFunction());
  Event::TimerPtr timer2 = dispatcher_->createTimer(callback2.AsStdFunction());

  // Expect callback1 to trigger because timer1's deadline was moved forward.
  InSequence s;
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback1, Call);
  EXPECT_CALL(prepare_callback_, Call);
  runInEventLoop([&]() {
    timer1->enableTimer(std::chrono::seconds(2000));
    timer2->enableTimer(std::chrono::seconds(1000));
    timer1->enableTimer(std::chrono::milliseconds(1));

    // Advance time by 10ms so timers above all trigger in the same loop iteration.
    advanceLibeventTime(absl::Milliseconds(10));
  });
}

// Timers scheduled at different times execute in order.
TEST_F(TimerImplTest, TimerOrdering) {
  MockFunction<void()> callback1, callback2, callback3;
  Event::TimerPtr timer1 = dispatcher_->createTimer(callback1.AsStdFunction());
  Event::TimerPtr timer2 = dispatcher_->createTimer(callback2.AsStdFunction());
  Event::TimerPtr timer3 = dispatcher_->createTimer(callback3.AsStdFunction());

  // Expect callback calls to happen in order since timers have different times.
  InSequence s;
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback1, Call);
  EXPECT_CALL(callback2, Call);
  EXPECT_CALL(callback3, Call);

  runInEventLoop([&]() {
    timer1->enableTimer(std::chrono::milliseconds(0));
    timer2->enableTimer(std::chrono::milliseconds(1));
    timer3->enableTimer(std::chrono::milliseconds(2));

    // Advance time by 10ms so timers above all trigger in the same loop iteration.
    advanceLibeventTime(absl::Milliseconds(10));

    EXPECT_TRUE(timer1->enabled());
    EXPECT_TRUE(timer2->enabled());
    EXPECT_TRUE(timer3->enabled());
  });
}

// Alarms that are scheduled to execute and are cancelled do not trigger.
TEST_F(TimerImplTest, TimerOrderAndDisableAlarm) {
  MockFunction<void()> callback1, callback2, callback3;
  Event::TimerPtr timer3 = dispatcher_->createTimer(callback3.AsStdFunction());
  Event::TimerPtr timer2 = dispatcher_->createTimer(callback2.AsStdFunction());
  Event::TimerPtr timer1 = dispatcher_->createTimer(callback1.AsStdFunction());

  // Expect callback calls to happen in order since timers have different times.
  InSequence s;
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback1, Call).WillOnce([&]() { timer2->disableTimer(); });
  EXPECT_CALL(callback3, Call);
  runInEventLoop([&]() {
    timer1->enableTimer(std::chrono::milliseconds(0));
    timer2->enableTimer(std::chrono::milliseconds(1));
    timer3->enableTimer(std::chrono::milliseconds(2));

    // Advance time by 10ms so timers above all trigger in the same loop iteration.
    advanceLibeventTime(absl::Milliseconds(10));

    EXPECT_TRUE(timer1->enabled());
    EXPECT_TRUE(timer2->enabled());
    EXPECT_TRUE(timer3->enabled());
  });
}

// Change the registration time for a timer that is already activated by disabling and re-enabling
// the timer. Verify that execution is delayed.
TEST_F(TimerImplTest, TimerOrderDisableAndReschedule) {
  MockFunction<void()> callback1, callback2, callback3, callback4;
  Event::TimerPtr timer4 = dispatcher_->createTimer(callback4.AsStdFunction());
  Event::TimerPtr timer3 = dispatcher_->createTimer(callback3.AsStdFunction());
  Event::TimerPtr timer2 = dispatcher_->createTimer(callback2.AsStdFunction());
  Event::TimerPtr timer1 = dispatcher_->createTimer(callback1.AsStdFunction());

  // timer1 is expected to run first and reschedule timers 2 and 3. timer4 should fire before
  // timer2 and timer3 since timer4's registration is unaffected.
  InSequence s;
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback1, Call).WillOnce([&]() {
    timer2->disableTimer();
    timer2->enableTimer(std::chrono::milliseconds(0));
    timer3->disableTimer();
    timer3->enableTimer(std::chrono::milliseconds(1));
  });
  EXPECT_CALL(callback4, Call);
  // Sleep during prepare to ensure that enough time has elapsed before timer evaluation to ensure
  // that timers 2 and 3 are picked up by the same loop iteration. Without the sleep the two
  // timers could execute in different loop iterations.
  EXPECT_CALL(prepare_callback_, Call).WillOnce([this]() {
    advanceLibeventTimeNextIteration(absl::Milliseconds(10));
  });
  EXPECT_CALL(callback2, Call);
  EXPECT_CALL(callback3, Call);
  runInEventLoop([&]() {
    timer1->enableTimer(std::chrono::milliseconds(0));
    timer2->enableTimer(std::chrono::milliseconds(1));
    timer3->enableTimer(std::chrono::milliseconds(2));
    timer4->enableTimer(std::chrono::milliseconds(3));

    // Advance time by 10ms so timers above all trigger in the same loop iteration.
    advanceLibeventTime(absl::Milliseconds(10));

    EXPECT_TRUE(timer1->enabled());
    EXPECT_TRUE(timer2->enabled());
    EXPECT_TRUE(timer3->enabled());
    EXPECT_TRUE(timer4->enabled());
  });
}

// Change the registration time for a timer that is already activated by re-enabling the timer
// without calling disableTimer first.
TEST_F(TimerImplTest, TimerOrderAndReschedule) {
  MockFunction<void()> callback1, callback2, callback3, callback4;
  Event::TimerPtr timer4 = dispatcher_->createTimer(callback4.AsStdFunction());
  Event::TimerPtr timer3 = dispatcher_->createTimer(callback3.AsStdFunction());
  Event::TimerPtr timer2 = dispatcher_->createTimer(callback2.AsStdFunction());
  Event::TimerPtr timer1 = dispatcher_->createTimer(callback1.AsStdFunction());

  // Rescheduling timers that are already scheduled to run in the current event loop iteration has
  // no effect if the time delta is 0. Expect timers 1, 2 and 4 to execute in the original order.
  // Timer 3 is delayed since it is rescheduled with a non-zero delta.
  InSequence s;
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback1, Call).WillOnce([&]() {
    timer2->enableTimer(std::chrono::milliseconds(0));
    timer3->enableTimer(std::chrono::milliseconds(1));
  });
  EXPECT_CALL(callback4, Call);
  // Sleep during prepare to ensure that enough time has elapsed before timer evaluation to ensure
  // that timers 2 and 3 are picked up by the same loop iteration. Without the sleep the two
  // timers could execute in different loop iterations.
  EXPECT_CALL(prepare_callback_, Call).WillOnce([this]() {
    advanceLibeventTimeNextIteration(absl::Milliseconds(10));
  });
  EXPECT_CALL(callback2, Call);
  EXPECT_CALL(callback3, Call);
  runInEventLoop([&]() {
    timer1->enableTimer(std::chrono::milliseconds(0));
    timer2->enableTimer(std::chrono::milliseconds(1));
    timer3->enableTimer(std::chrono::milliseconds(2));
    timer4->enableTimer(std::chrono::milliseconds(3));

    // Advance time by 10ms so timers above all trigger in the same loop iteration.
    advanceLibeventTime(absl::Milliseconds(10));

    EXPECT_TRUE(timer1->enabled());
    EXPECT_TRUE(timer2->enabled());
    EXPECT_TRUE(timer3->enabled());
    EXPECT_TRUE(timer4->enabled());
  });
}

TEST_F(TimerImplTest, TimerChaining) {
  MockFunction<void()> callback1, callback2, callback3, callback4;
  Event::TimerPtr timer4 = dispatcher_->createTimer(callback4.AsStdFunction());
  Event::TimerPtr timer3 = dispatcher_->createTimer(callback3.AsStdFunction());
  Event::TimerPtr timer2 = dispatcher_->createTimer(callback2.AsStdFunction());
  Event::TimerPtr timer1 = dispatcher_->createTimer(callback1.AsStdFunction());

  timer4->enableTimer(std::chrono::milliseconds(0));

  EXPECT_FALSE(timer1->enabled());
  EXPECT_FALSE(timer2->enabled());
  EXPECT_FALSE(timer3->enabled());
  EXPECT_TRUE(timer4->enabled());
  InSequence s;
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback4, Call).WillOnce([&]() {
    timer3->enableTimer(std::chrono::milliseconds(0));
  });
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback3, Call).WillOnce([&]() {
    timer2->enableTimer(std::chrono::milliseconds(0));
  });
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback2, Call).WillOnce([&]() {
    timer1->enableTimer(std::chrono::milliseconds(0));
  });
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback1, Call);
  dispatcher_->run(Dispatcher::RunType::NonBlock);

  EXPECT_FALSE(timer1->enabled());
  EXPECT_FALSE(timer2->enabled());
  EXPECT_FALSE(timer3->enabled());
  EXPECT_FALSE(timer4->enabled());
}

TEST_F(TimerImplTest, TimerChainDisable) {
  MockFunction<void()> callback;
  Event::TimerPtr timer1;
  Event::TimerPtr timer2;
  Event::TimerPtr timer3;

  timer1 = dispatcher_->createTimer(callback.AsStdFunction());
  timer2 = dispatcher_->createTimer(callback.AsStdFunction());
  timer3 = dispatcher_->createTimer(callback.AsStdFunction());

  timer3->enableTimer(std::chrono::milliseconds(0));
  timer2->enableTimer(std::chrono::milliseconds(0));
  timer1->enableTimer(std::chrono::milliseconds(0));

  EXPECT_TRUE(timer1->enabled());
  EXPECT_TRUE(timer2->enabled());
  EXPECT_TRUE(timer3->enabled());
  InSequence s;
  // Only 1 call to callback since the other 2 timers were disabled by the first timer.
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback, Call).WillOnce([&]() {
    timer1->disableTimer();
    timer2->disableTimer();
    timer3->disableTimer();
  });
  dispatcher_->run(Dispatcher::RunType::NonBlock);
}

TEST_F(TimerImplTest, TimerChainDelete) {
  MockFunction<void()> callback;
  Event::TimerPtr timer1;
  Event::TimerPtr timer2;
  Event::TimerPtr timer3;

  timer1 = dispatcher_->createTimer(callback.AsStdFunction());
  timer2 = dispatcher_->createTimer(callback.AsStdFunction());
  timer3 = dispatcher_->createTimer(callback.AsStdFunction());

  timer3->enableTimer(std::chrono::milliseconds(0));
  timer2->enableTimer(std::chrono::milliseconds(0));
  timer1->enableTimer(std::chrono::milliseconds(0));

  EXPECT_TRUE(timer1->enabled());
  EXPECT_TRUE(timer2->enabled());
  EXPECT_TRUE(timer3->enabled());
  InSequence s;
  // Only 1 call to callback since the other 2 timers were deleted by the first timer.
  EXPECT_CALL(prepare_callback_, Call);
  EXPECT_CALL(callback, Call).WillOnce([&]() {
    timer1.reset();
    timer2.reset();
    timer3.reset();
  });
  dispatcher_->run(Dispatcher::RunType::NonBlock);
}

class TimerImplTimingTest : public testing::Test {
public:
  std::chrono::nanoseconds getTimerTiming(Event::SimulatedTimeSystem& time_system,
                                          Dispatcher& dispatcher, Event::Timer& timer) {
    const auto start = time_system.monotonicTime();
    EXPECT_TRUE(timer.enabled());
    dispatcher.run(Dispatcher::RunType::NonBlock);
    while (timer.enabled()) {
      time_system.advanceTimeAndRun(std::chrono::microseconds(1), dispatcher,
                                    Dispatcher::RunType::NonBlock);
    }
    return time_system.monotonicTime() - start;
  }
};

// Test the timer with a series of timings and measure they fire accurately
// using simulated time. enableTimer() should be precise at the millisecond
// level, whereas enableHRTimer should be precise at the microsecond level.
// For good measure, also check that '0'/immediate does what it says on the tin.
TEST_F(TimerImplTimingTest, TheoreticalTimerTiming) {
  Event::SimulatedTimeSystem time_system;
  Api::ApiPtr api = Api::createApiForTest(time_system);
  DispatcherPtr dispatcher(api->allocateDispatcher("test_thread"));
  Event::TimerPtr timer = dispatcher->createTimer([&dispatcher] { dispatcher->exit(); });

  const uint64_t timings[] = {0, 10, 50, 1234};
  for (const uint64_t timing : timings) {
    std::chrono::milliseconds ms(timing);
    timer->enableTimer(ms);
    EXPECT_EQ(std::chrono::duration_cast<std::chrono::milliseconds>(
                  getTimerTiming(time_system, *dispatcher, *timer))
                  .count(),
              timing);

    std::chrono::microseconds us(timing);
    timer->enableHRTimer(us);
    EXPECT_EQ(std::chrono::duration_cast<std::chrono::microseconds>(
                  getTimerTiming(time_system, *dispatcher, *timer))
                  .count(),
              timing);
  }
}

class TimerUtilsTest : public testing::Test {
public:
  template <typename Duration>
  void checkConversion(const Duration& duration, const uint64_t expected_secs,
                       const uint64_t expected_usecs) {
    timeval tv;
    TimerUtils::durationToTimeval(duration, tv);
    EXPECT_EQ(tv.tv_sec, expected_secs);
    EXPECT_EQ(tv.tv_usec, expected_usecs);
  }
};

TEST_F(TimerUtilsTest, TimerNegativeValueThrows) {
  timeval tv;
  const int negative_sample = -1;
  EXPECT_ENVOY_BUG(
      TimerUtils::durationToTimeval(std::chrono::seconds(negative_sample), tv),
      fmt::format("Negative duration passed to durationToTimeval(): {}", negative_sample));
}

TEST_F(TimerUtilsTest, TimerValueConversion) {
  // Check input is bounded.
  checkConversion(std::chrono::nanoseconds::duration::max(), INT32_MAX, 0);
  checkConversion(std::chrono::microseconds::duration::max(), INT32_MAX, 0);
  checkConversion(std::chrono::milliseconds::duration::max(), INT32_MAX, 0);
  checkConversion(std::chrono::seconds::duration::max(), INT32_MAX, 0);

  // Test the clipping boundary
  checkConversion(std::chrono::seconds(INT32_MAX) - std::chrono::seconds(1), INT32_MAX - 1, 0);
  checkConversion(std::chrono::seconds(INT32_MAX) - std::chrono::nanoseconds(1), INT32_MAX - 1,
                  999999);

  // Basic test with zero milliseconds.
  checkConversion(std::chrono::milliseconds(0), 0, 0);

  // 2050 milliseconds is 2 seconds and 50000 microseconds.
  checkConversion(std::chrono::milliseconds(2050), 2, 50000);

  // Some arbitrary tests for good measure.
  checkConversion(std::chrono::microseconds(233), 0, 233);

  // Some arbitrary tests for good measure.
  checkConversion(std::chrono::milliseconds(600014), 600, 14000);
}

TEST(DispatcherWithScaledTimerFactoryTest, CreatesScaledTimerManager) {
  Api::ApiPtr api = Api::createApiForTest();
  MockFunction<ScaledRangeTimerManagerFactory> scaled_timer_manager_factory;

  MockScaledRangeTimerManager* manager = new MockScaledRangeTimerManager();
  EXPECT_CALL(scaled_timer_manager_factory, Call)
      .WillOnce(Return(ByMove(ScaledRangeTimerManagerPtr(manager))));

  DispatcherPtr dispatcher =
      api->allocateDispatcher("test_thread", scaled_timer_manager_factory.AsStdFunction());
}

TEST(DispatcherWithScaledTimerFactoryTest, CreateScaledTimerWithMinimum) {
  Api::ApiPtr api = Api::createApiForTest();
  MockFunction<ScaledRangeTimerManagerFactory> scaled_timer_manager_factory;

  MockScaledRangeTimerManager* manager = new MockScaledRangeTimerManager();
  EXPECT_CALL(scaled_timer_manager_factory, Call)
      .WillOnce(Return(ByMove(ScaledRangeTimerManagerPtr(manager))));

  DispatcherPtr dispatcher =
      api->allocateDispatcher("test_thread", scaled_timer_manager_factory.AsStdFunction());

  EXPECT_CALL(*manager, createTimer_(ScaledTimerMinimum(ScaledMinimum(UnitFloat(0.8f))), _));
  dispatcher->createScaledTimer(ScaledTimerMinimum(ScaledMinimum(UnitFloat(0.8f))), []() {});
}

TEST(DispatcherWithScaledTimerFactoryTest, CreateScaledTimerWithTimerType) {
  Api::ApiPtr api = Api::createApiForTest();
  MockFunction<ScaledRangeTimerManagerFactory> scaled_timer_manager_factory;

  MockScaledRangeTimerManager* manager = new MockScaledRangeTimerManager();
  EXPECT_CALL(scaled_timer_manager_factory, Call)
      .WillOnce(Return(ByMove(ScaledRangeTimerManagerPtr(manager))));

  DispatcherPtr dispatcher =
      api->allocateDispatcher("test_thread", scaled_timer_manager_factory.AsStdFunction());

  EXPECT_CALL(*manager, createTypedTimer_(ScaledTimerType::UnscaledRealTimerForTest, _));
  dispatcher->createScaledTimer(ScaledTimerType::UnscaledRealTimerForTest, []() {});
}

class DispatcherWithWatchdogTest : public testing::Test {
protected:
  DispatcherWithWatchdogTest()
      : api_(Api::createApiForTest(time_system_)),
        dispatcher_(api_->allocateDispatcher("test_thread")),
        os_sys_calls_(Api::OsSysCallsSingleton::get()) {
    dispatcher_->registerWatchdog(watchdog_, min_touch_interval_);
  }

  Event::SimulatedTimeSystem time_system_;
  Api::ApiPtr api_;
  DispatcherPtr dispatcher_;
  Api::OsSysCalls& os_sys_calls_;
  std::shared_ptr<Server::MockWatchDog> watchdog_ = std::make_shared<Server::MockWatchDog>();
  std::chrono::milliseconds min_touch_interval_ = std::chrono::seconds(10);
};

// The dispatcher creates a periodic touch timer for each registered watchdog.
TEST_F(DispatcherWithWatchdogTest, PeriodicTouchTimer) {
  // Advance by min_touch_interval_, verify that watchdog_ is touched.
  EXPECT_CALL(*watchdog_, touch());
  time_system_.advanceTimeAndRun(min_touch_interval_, *dispatcher_, Dispatcher::RunType::NonBlock);

  // Advance by min_touch_interval_ again, verify that watchdog_ is touched.
  EXPECT_CALL(*watchdog_, touch());
  time_system_.advanceTimeAndRun(min_touch_interval_, *dispatcher_, Dispatcher::RunType::NonBlock);
}

TEST_F(DispatcherWithWatchdogTest, TouchBeforeEachPostCallback) {
  MockFunction<void()> callback1;
  MockFunction<void()> callback2;
  MockFunction<void()> callback3;
  dispatcher_->post(callback1.AsStdFunction());
  dispatcher_->post(callback2.AsStdFunction());
  dispatcher_->post(callback3.AsStdFunction());

  InSequence s;
  EXPECT_CALL(*watchdog_, touch());
  EXPECT_CALL(callback1, Call);
  EXPECT_CALL(*watchdog_, touch());
  EXPECT_CALL(callback2, Call);
  EXPECT_CALL(*watchdog_, touch());
  EXPECT_CALL(callback3, Call);
  dispatcher_->run(Dispatcher::RunType::NonBlock);
}

TEST_F(DispatcherWithWatchdogTest, TouchBeforeDeferredDelete) {
  MockFunction<void()> callback1;
  MockFunction<void()> callback2;
  MockFunction<void()> callback3;

  DeferredTaskUtil::deferredRun(*dispatcher_, callback1.AsStdFunction());
  DeferredTaskUtil::deferredRun(*dispatcher_, callback2.AsStdFunction());
  DeferredTaskUtil::deferredRun(*dispatcher_, callback3.AsStdFunction());

  InSequence s;
  EXPECT_CALL(*watchdog_, touch());
  EXPECT_CALL(callback1, Call);
  EXPECT_CALL(callback2, Call);
  EXPECT_CALL(callback3, Call);
  dispatcher_->run(Dispatcher::RunType::NonBlock);
}

TEST_F(DispatcherWithWatchdogTest, TouchBeforeSchedulableCallback) {
  MockFunction<void()> callback;

  auto cb = dispatcher_->createSchedulableCallback(callback.AsStdFunction());
  cb->scheduleCallbackCurrentIteration();

  InSequence s;
  EXPECT_CALL(*watchdog_, touch());
  EXPECT_CALL(callback, Call);
  dispatcher_->run(Dispatcher::RunType::NonBlock);
}

TEST_F(DispatcherWithWatchdogTest, TouchBeforeTimer) {
  MockFunction<void()> callback;

  auto timer = dispatcher_->createTimer(callback.AsStdFunction());
  timer->enableTimer(std::chrono::milliseconds(0));

  InSequence s;
  EXPECT_CALL(*watchdog_, touch());
  EXPECT_CALL(callback, Call);
  dispatcher_->run(Dispatcher::RunType::NonBlock);
}

TEST_F(DispatcherWithWatchdogTest, TouchBeforeFdEvent) {
  os_fd_t fd = os_sys_calls_.socket(AF_INET6, SOCK_DGRAM, 0).return_value_;
  ASSERT_TRUE(SOCKET_VALID(fd));

  MockFunction<absl::Status(uint32_t)> callback;

  const FileTriggerType trigger = Event::PlatformDefaultTriggerType;
  Event::FileEventPtr file_event =
      dispatcher_->createFileEvent(fd, callback.AsStdFunction(), trigger, FileReadyType::Read);
  file_event->activate(FileReadyType::Read);

  InSequence s;
  EXPECT_CALL(*watchdog_, touch()).Times(2);
  EXPECT_CALL(callback, Call).WillOnce(Return(absl::OkStatus()));
  dispatcher_->run(Dispatcher::RunType::NonBlock);
}

class DispatcherConnectionTest : public testing::Test {
protected:
  DispatcherConnectionTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test_thread")) {}

  Api::ApiPtr api_;
  DispatcherPtr dispatcher_;
};

TEST_F(DispatcherConnectionTest, CreateTcpConnection) {
  for (auto ip_version : TestEnvironment::getIpVersionsForTest()) {
    SCOPED_TRACE(Network::Test::addressVersionAsString(ip_version));
    auto client_addr_port = Network::Utility::parseInternetAddressAndPortNoThrow(
        fmt::format("{}:{}", Network::Test::getLoopbackAddressUrlString(ip_version), 10911));
    auto client_conn = dispatcher_->createClientConnection(
        client_addr_port, Network::Address::InstanceConstSharedPtr(),
        Network::Test::createRawBufferSocket(), nullptr, nullptr);
    EXPECT_NE(nullptr, client_conn);
    client_conn->close(Network::ConnectionCloseType::NoFlush);
  }
}

// If the internal connection factory is not linked, envoy will be dead when creating connection to
// internal address.
TEST_F(DispatcherConnectionTest, CreateEnvoyInternalConnectionWhenFactoryNotExist) {
  EXPECT_DEATH(
      dispatcher_->createClientConnection(
          std::make_shared<Network::Address::EnvoyInternalInstance>("listener_internal_address"),
          Network::Address::InstanceConstSharedPtr(), Network::Test::createRawBufferSocket(),
          nullptr, nullptr),
      "");
}

TEST(EvwatchObserverTest, RegisterEvwatchObserver) {
  class MockEvwatchObserver : public Evwatch::Observer {
  public:
    MOCK_METHOD(void, onPrepare,
                (MonotonicTime prepare_time, std::optional<MonotonicTime::duration> timeout));
    MOCK_METHOD(void, onCheck, (MonotonicTime check_time));
    MOCK_METHOD(void, onClose, ());
  };

  Api::ApiPtr api = Api::createApiForTest();
  DispatcherPtr dispatcher = api->allocateDispatcher("test_thread");

  NiceMock<MockEvwatchObserver> observer;

  EXPECT_CALL(observer, onPrepare(_, _)).Times(testing::AtLeast(1));
  EXPECT_CALL(observer, onCheck(_)).Times(testing::AtLeast(1));
  EXPECT_CALL(observer, onClose());

  dispatcher->registerEvwatchObserver(observer);

  auto cb = dispatcher->createSchedulableCallback([]() {});
  cb->scheduleCallbackCurrentIteration();
  dispatcher->run(Dispatcher::RunType::NonBlock);

  dispatcher->unregisterEvwatchObserver(observer);
}

TEST(WorkerIdFromThreadNameTest, All) {
  EXPECT_EQ(workerIdFromThreadName("worker_0"), 0);
  EXPECT_EQ(workerIdFromThreadName("worker_12"), 12);
  EXPECT_FALSE(workerIdFromThreadName("worker_").has_value());
  EXPECT_FALSE(workerIdFromThreadName("worker_1a").has_value());
  EXPECT_FALSE(workerIdFromThreadName("worker_-1").has_value());
  // Out of uint32_t range.
  EXPECT_FALSE(workerIdFromThreadName("worker_4294967296").has_value());
  EXPECT_FALSE(workerIdFromThreadName("main_thread").has_value());
  EXPECT_FALSE(workerIdFromThreadName("").has_value());
}

TEST(DispatcherWorkerIdTest, ParsedFromNameOnce) {
  Api::ApiPtr api = Api::createApiForTest();
  EXPECT_EQ(api->allocateDispatcher("worker_3")->workerId(), 3);
  EXPECT_FALSE(api->allocateDispatcher("main_thread")->workerId().has_value());
}

TEST(DispatcherImplStatsTest, WorkerStatsAreTagged) {
  const auto tags_of = [](const Stats::Metric& metric) {
    std::vector<std::pair<std::string, std::string>> tags;
    for (const Stats::Tag& tag : metric.tags()) {
      tags.emplace_back(tag.name_, tag.value_);
    }
    return tags;
  };

  Api::ApiPtr api = Api::createApiForTest();
  Stats::TestUtil::TestStore store;
  Stats::Scope& scope = *store.rootScope();
  // The stats are created on the dispatcher's thread: run each dispatcher once to get there.
  auto initialize = [&](Dispatcher& dispatcher, const std::optional<std::string>& prefix) {
    dispatcher.initializeStats(scope, prefix);
    dispatcher.run(Dispatcher::RunType::NonBlock);
  };
  // Looks a histogram up by its flat name without creating it.
  auto histogram = [&](const std::string& name) -> const Stats::Histogram* {
    return store.findHistogramByString(name).ptr();
  };

  DispatcherPtr worker = api->allocateDispatcher("worker_3");
  initialize(*worker, std::nullopt);
  const Stats::Histogram* worker_loop = histogram("worker_3.dispatcher.loop_duration_us");
  ASSERT_NE(worker_loop, nullptr);
  EXPECT_EQ("worker.dispatcher.loop_duration_us", worker_loop->tagExtractedName());
  EXPECT_THAT(tags_of(*worker_loop),
              testing::UnorderedElementsAre(testing::Pair("envoy.worker_id", "3")));
  const Stats::Histogram* worker_poll = histogram("worker_3.dispatcher.poll_delay_us");
  ASSERT_NE(worker_poll, nullptr);
  EXPECT_EQ("worker.dispatcher.poll_delay_us", worker_poll->tagExtractedName());

  // An explicit prefix replaces the dispatcher's name entirely.
  DispatcherPtr main_thread = api->allocateDispatcher("main_thread");
  initialize(*main_thread, "server.");
  const Stats::Histogram* main_loop = histogram("server.dispatcher.loop_duration_us");
  ASSERT_NE(main_loop, nullptr);
  EXPECT_EQ("server.dispatcher.loop_duration_us", main_loop->tagExtractedName());
  EXPECT_TRUE(main_loop->tags().empty());

  DispatcherPtr other = api->allocateDispatcher("test_thread");
  initialize(*other, std::nullopt);
  const Stats::Histogram* other_loop = histogram("test_thread.dispatcher.loop_duration_us");
  ASSERT_NE(other_loop, nullptr);
  EXPECT_EQ("test_thread.dispatcher.loop_duration_us", other_loop->tagExtractedName());
  EXPECT_TRUE(other_loop->tags().empty());
}

} // namespace
} // namespace Event
} // namespace Envoy

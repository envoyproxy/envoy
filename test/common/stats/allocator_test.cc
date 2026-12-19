#include <cmath>
#include <memory>
#include <string>

#include "envoy/stats/sink.h"

#include "source/common/common/thread.h"
#include "source/common/stats/allocator.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/test_common/logging.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "absl/synchronization/notification.h"
#include "gmock/gmock-matchers.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::Contains;

namespace Envoy {
namespace Stats {
namespace {

class AllocatorTest : public testing::Test {
protected:
  AllocatorTest() : pool_(symbol_table_), alloc_(symbol_table_) {}
  ~AllocatorTest() override { clearStorage(); }

  StatNameStorage makeStatStorage(absl::string_view name) { return {name, symbol_table_}; }

  StatName makeStat(absl::string_view name) { return pool_.add(name); }

  void clearStorage() {
    pool_.clear();
    // If stats have been marked for deletion, they are not cleared until the
    // destructor of alloc_ is called, and hence the symbol_table_.numSymbols()
    // will be greater than zero at this point.
    if (!are_stats_marked_for_deletion_) {
      EXPECT_EQ(num_base_symbols_, symbol_table_.numSymbols());
    }
  }

  SymbolTableImpl symbol_table_;
  // Symbols pre-encoded by the table itself (the well-known stat names).
  const uint64_t num_base_symbols_{symbol_table_.numSymbols()};
  // Declare the pool before the allocator because the allocator could contain
  // a TestSinkPredicates object whose lifetime should be bounded by that of the pool.
  StatNamePool pool_;
  Allocator alloc_;
  bool are_stats_marked_for_deletion_ = false;
};

TEST_F(AllocatorTest, FindStats) {
  const StatName counter_name = makeStat("counter");
  const StatName gauge_name = makeStat("gauge");
  const StatName text_name = makeStat("text");
  EXPECT_EQ(nullptr, alloc_.findCounter(counter_name));
  EXPECT_EQ(nullptr, alloc_.findGauge(gauge_name));
  EXPECT_EQ(nullptr, alloc_.findTextReadout(text_name));

  auto counter = alloc_.makeCounter(counter_name, counter_name, {});
  auto gauge = alloc_.makeGauge(gauge_name, gauge_name, {}, Gauge::ImportMode::Uninitialized);
  auto text = alloc_.makeTextReadout(text_name, text_name, {});
  auto found_counter = alloc_.findCounter(counter_name);
  auto found_gauge = alloc_.findGauge(gauge_name);
  auto found_text = alloc_.findTextReadout(text_name);
  EXPECT_EQ(counter.get(), found_counter.get());
  EXPECT_EQ(gauge.get(), found_gauge.get());
  EXPECT_EQ(text.get(), found_text.get());
  EXPECT_EQ(2, counter->use_count());
  EXPECT_EQ(2, gauge->use_count());
  EXPECT_EQ(2, text->use_count());
  counter.reset();
  gauge.reset();
  text.reset();
  found_counter->inc();
  found_gauge->set(7);
  found_text->set("value");
  EXPECT_EQ(1, alloc_.findCounter(counter_name)->value());
  EXPECT_EQ(7, alloc_.findGauge(gauge_name)->value());
  EXPECT_EQ("value", alloc_.findTextReadout(text_name)->value());
  found_counter.reset();
  found_gauge.reset();
  found_text.reset();
  EXPECT_EQ(nullptr, alloc_.findCounter(counter_name));
  EXPECT_EQ(nullptr, alloc_.findGauge(gauge_name));
  EXPECT_EQ(nullptr, alloc_.findTextReadout(text_name));
}

// Allocate 2 counters of the same name, and you'll get the same object.
TEST_F(AllocatorTest, CountersWithSameName) {
  StatName counter_name = makeStat("counter.name");
  CounterSharedPtr c1 = alloc_.makeCounter(counter_name, StatName(), {});
  EXPECT_EQ(1, c1->use_count());
  CounterSharedPtr c2 = alloc_.makeCounter(counter_name, StatName(), {});
  EXPECT_EQ(2, c1->use_count());
  EXPECT_EQ(2, c2->use_count());
  EXPECT_EQ(c1.get(), c2.get());
  EXPECT_FALSE(c1->used());
  EXPECT_FALSE(c2->used());
  c1->inc();
  EXPECT_TRUE(c1->used());
  EXPECT_TRUE(c2->used());
  c2->inc();
  EXPECT_EQ(2, c1->value());
  EXPECT_EQ(2, c2->value());
}

TEST_F(AllocatorTest, GaugesWithSameName) {
  StatName gauge_name = makeStat("gauges.name");
  GaugeSharedPtr g1 = alloc_.makeGauge(gauge_name, StatName(), {}, Gauge::ImportMode::Accumulate);
  EXPECT_EQ(1, g1->use_count());
  GaugeSharedPtr g2 = alloc_.makeGauge(gauge_name, StatName(), {}, Gauge::ImportMode::Accumulate);
  EXPECT_EQ(2, g1->use_count());
  EXPECT_EQ(2, g2->use_count());
  EXPECT_EQ(g1.get(), g2.get());
  EXPECT_FALSE(g1->used());
  EXPECT_FALSE(g2->used());
  g1->inc();
  EXPECT_TRUE(g1->used());
  EXPECT_TRUE(g2->used());
  EXPECT_EQ(1, g1->value());
  EXPECT_EQ(1, g2->value());
  g2->dec();
  EXPECT_EQ(0, g1->value());
  EXPECT_EQ(0, g2->value());
}

// Test for a race-condition where we may decrement the ref-count of a stat to
// zero at the same time as we are allocating another instance of that
// stat. This test reproduces that race organically by having a 12 threads each
// iterate 10k times.
TEST_F(AllocatorTest, RefCountDecAllocRaceOrganic) {
  StatName counter_name = makeStat("counter.name");
  StatName gauge_name = makeStat("gauge.name");
  StatName text_name = makeStat("text.name");
  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();

  const uint32_t num_threads = 12;
  const uint32_t iters = 10000;
  std::vector<Thread::ThreadPtr> threads;
  absl::Notification go;
  for (uint32_t i = 0; i < num_threads; ++i) {
    threads.push_back(thread_factory.createThread([&]() {
      go.WaitForNotification();
      for (uint32_t i = 0; i < iters; ++i) {
        alloc_.makeCounter(counter_name, StatName(), {});
        alloc_.makeGauge(gauge_name, StatName(), {}, Gauge::ImportMode::NeverImport);
        alloc_.makeTextReadout(text_name, StatName(), {});
        alloc_.findCounter(counter_name);
        alloc_.findGauge(gauge_name);
        alloc_.findTextReadout(text_name);
      }
    }));
  }
  go.Notify();
  for (uint32_t i = 0; i < num_threads; ++i) {
    threads[i]->join();
  }
}

// Tests the same scenario as RefCountDecAllocRaceOrganic, but using just two
// threads and the ThreadSynchronizer, in one iteration. Note that if the code
// has the bug in it, this test fails fast as expected. However, if the bug is
// fixed, the allocator's mutex will cause the second thread to block in
// makeCounter() until the first thread finishes destructing the object. Thus
// the test gives thread2 5 seconds to complete before releasing thread 1 to
// complete its destruction of the counter.
TEST_F(AllocatorTest, RefCountDecAllocRaceSynchronized) {
  StatName counter_name = makeStat("counter.name");
  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  alloc_.sync().enable();
  alloc_.sync().waitOn(Allocator::DecrementToZeroSyncPoint);
  Thread::ThreadPtr thread = thread_factory.createThread([&]() {
    CounterSharedPtr counter = alloc_.makeCounter(counter_name, StatName(), {});
    counter->inc();
    counter->reset(); // Blocks in thread synchronizer waiting on DecrementToZeroSyncPoint
  });

  alloc_.sync().barrierOn(Allocator::DecrementToZeroSyncPoint);
  EXPECT_TRUE(alloc_.isMutexLockedForTest());
  alloc_.sync().signal(Allocator::DecrementToZeroSyncPoint);
  thread->join();
  EXPECT_FALSE(alloc_.isMutexLockedForTest());
}

// Hammers non-final ref-count releases, which drop their reference without
// taking the allocator's lock: half the threads copy and drop a reference
// that the main thread holds throughout (so all of their releases are
// non-final), while the other half re-acquire the same name'd counter through
// the allocator, which takes the lock. Verifies the ref-count, the stat's
// value, and that the final release still destroys the stat. The case where
// the final release itself races the fast-path releases across threads is
// covered by RefCountCrossThreadFinalRelease below.
TEST_F(AllocatorTest, RefCountNonFinalReleaseChurn) {
  StatName counter_name = makeStat("counter.name");
  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();

  CounterSharedPtr counter = alloc_.makeCounter(counter_name, StatName(), {});

  const uint32_t num_threads = 12;
  const uint32_t iters = 10000;
  std::vector<Thread::ThreadPtr> threads;
  absl::Notification go;
  for (uint32_t i = 0; i < num_threads; ++i) {
    threads.push_back(thread_factory.createThread([&, i]() {
      go.WaitForNotification();
      for (uint32_t iter = 0; iter < iters; ++iter) {
        if (i % 2 == 0) {
          CounterSharedPtr copy(counter);
          copy->inc();
        } else {
          alloc_.makeCounter(counter_name, StatName(), {})->inc();
        }
      }
    }));
  }
  go.Notify();
  for (uint32_t i = 0; i < num_threads; ++i) {
    threads[i]->join();
  }

  EXPECT_EQ(1, counter->use_count());
  EXPECT_EQ(num_threads * iters, counter->value());

  // Dropping the last reference destroys the stat; allocating the same name
  // again must yield a fresh counter.
  counter.reset();
  CounterSharedPtr fresh = alloc_.makeCounter(counter_name, StatName(), {});
  EXPECT_EQ(1, fresh->use_count());
  EXPECT_EQ(0, fresh->value());
}

// The final release races the fast-path releases across worker threads: the
// main thread drops its reference before releasing the workers, so whichever
// worker drops last performs the locked final release and destroys the stat
// while the other workers are releasing through the lock-free fast path.
// Under TSAN this validates that every worker's accesses to the stat
// happen-before its destruction.
TEST_F(AllocatorTest, RefCountCrossThreadFinalRelease) {
  StatName counter_name = makeStat("counter.name");
  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();

  const uint32_t num_threads = 12;
  const uint32_t iters = 200;
  for (uint32_t iter = 0; iter < iters; ++iter) {
    CounterSharedPtr counter = alloc_.makeCounter(counter_name, StatName(), {});
    absl::Notification go;
    std::vector<Thread::ThreadPtr> threads;
    for (uint32_t i = 0; i < num_threads; ++i) {
      threads.push_back(thread_factory.createThread([copy = counter, &go]() mutable {
        go.WaitForNotification();
        copy->inc();
        copy.reset(); // One of these releases is the final one.
      }));
    }
    counter.reset(); // The main thread no longer holds a reference.
    go.Notify();
    for (uint32_t i = 0; i < num_threads; ++i) {
      threads[i]->join();
    }
    // The stat was destroyed by whichever worker released last; the same name
    // must now yield a fresh counter.
    EXPECT_EQ(0, alloc_.makeCounter(counter_name, StatName(), {})->value());
  }
}

// While main-thread deletion is required, debug builds assert when the last reference to a stat
// is released on another thread.
TEST_F(AllocatorTest, RequireMainThreadDeletion) {
  const StatName counter_name = makeStat("counter.name");
  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
#ifndef NDEBUG
  EXPECT_FALSE(alloc_.requireMainThreadDeletion());
  alloc_.setRequireMainThreadDeletion(true);
  EXPECT_TRUE(alloc_.requireMainThreadDeletion());
#endif

  CounterSharedPtr counter = alloc_.makeCounter(counter_name, StatName(), {});
#if TEST_THREAD_SUPPORTED
  // Elsewhere the thread assertions are compiled out.
  EXPECT_DEBUG_DEATH(thread_factory.createThread([&counter]() { counter.reset(); })->join(),
                     "isMainThread");
#endif
  counter.reset(); // Releasing the stat on the main or test thread is allowed.

#ifndef NDEBUG
  alloc_.setRequireMainThreadDeletion(false);
#endif
  counter = alloc_.makeCounter(counter_name, StatName(), {});
  thread_factory.createThread([&counter]() { counter.reset(); })->join();
  EXPECT_EQ(nullptr, alloc_.findCounter(counter_name));
}

// Stats are deleted inline only on the thread that initialized threading, which runs the main
// thread dispatcher. Another thread defers, even one that `Thread::MainThread` considers the main
// or test thread, such as the process's first thread when Envoy runs its main thread on another
// one, as Envoy Mobile does.
TEST_F(AllocatorTest, DefersDeletionOffThreadThatInitializedThreading) {
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr main_thread_dispatcher = api->allocateDispatcher("main_thread");
  Thread::threadFactoryForTest()
      .createThread([&]() { alloc_.initializeThreading(*main_thread_dispatcher); })
      ->join();

  const StatName counter_name = makeStat("counter");
  CounterSharedPtr counter = alloc_.makeCounter(counter_name, StatName(), {});
  counter.reset();
  EXPECT_EQ(nullptr, alloc_.findCounter(counter_name));
  EXPECT_TRUE(alloc_.hasDeferredDeletionsForTest());

  alloc_.shutdownThreading();
  EXPECT_FALSE(alloc_.hasDeferredDeletionsForTest());
}

// The allocator holds the stats marked for deletion until it is destroyed. Releasing one then
// consults the deferred deleter, which must still be alive. MSAN builds, which check for use after
// destruction, catch a deleter destroyed first.
TEST_F(AllocatorTest, DestroyWithStatMarkedForDeletion) {
  auto alloc = std::make_unique<Allocator>(symbol_table_);
  CounterSharedPtr counter = alloc->makeCounter(makeStat("counter"), StatName(), {});
  alloc->markCounterForDeletion(counter);
  counter.reset();
  alloc.reset();
}

// A reference that is not the last one to a stat can be dropped without taking the allocator's
// lock or freeing the stat; the last one is left alone.
TEST_F(AllocatorTest, ResetIfNotLast) {
  const StatName counter_name = makeStat("counter");
  CounterSharedPtr counter = alloc_.makeCounter(counter_name, StatName(), {});
  CounterSharedPtr counter_copy = counter;
  EXPECT_TRUE(counter_copy.resetIfNotLast());
  EXPECT_EQ(nullptr, counter_copy);
  EXPECT_EQ(1, counter->use_count());
  EXPECT_FALSE(counter.resetIfNotLast());
  EXPECT_EQ(1, counter->use_count());
  EXPECT_EQ(counter.get(), alloc_.findCounter(counter_name).get());

  GaugeSharedPtr gauge =
      alloc_.makeGauge(makeStat("gauge"), StatName(), {}, Gauge::ImportMode::Accumulate);
  GaugeSharedPtr gauge_copy = gauge;
  EXPECT_TRUE(gauge_copy.resetIfNotLast());
  EXPECT_FALSE(gauge.resetIfNotLast());
  EXPECT_EQ(1, gauge->use_count());

  TextReadoutSharedPtr text_readout =
      alloc_.makeTextReadout(makeStat("text_readout"), StatName(), {});
  TextReadoutSharedPtr text_readout_copy = text_readout;
  EXPECT_TRUE(text_readout_copy.resetIfNotLast());
  EXPECT_FALSE(text_readout.resetIfNotLast());
  EXPECT_EQ(1, text_readout->use_count());
}

TEST_F(AllocatorTest, HiddenGauge) {
  GaugeSharedPtr uninitialized_gauge =
      alloc_.makeGauge(makeStat("uninitialized"), StatName(), {}, Gauge::ImportMode::Uninitialized);
  EXPECT_EQ(uninitialized_gauge->importMode(), Gauge::ImportMode::Uninitialized);
  EXPECT_FALSE(uninitialized_gauge->hidden());

  GaugeSharedPtr hidden_gauge =
      alloc_.makeGauge(makeStat("hidden"), StatName(), {}, Gauge::ImportMode::HiddenAccumulate);
  EXPECT_EQ(hidden_gauge->importMode(), Gauge::ImportMode::HiddenAccumulate);
  EXPECT_TRUE(hidden_gauge->hidden());

  GaugeSharedPtr non_hidden_gauge =
      alloc_.makeGauge(makeStat("non_hidden"), StatName(), {}, Gauge::ImportMode::Accumulate);
  EXPECT_NE(non_hidden_gauge->importMode(), Gauge::ImportMode::HiddenAccumulate);
  EXPECT_FALSE(non_hidden_gauge->hidden());

  GaugeSharedPtr never_import_hidden_gauge = alloc_.makeGauge(
      makeStat("never_import_hidden"), StatName(), {}, Gauge::ImportMode::NeverImport);
  EXPECT_NE(never_import_hidden_gauge->importMode(), Gauge::ImportMode::HiddenAccumulate);
  EXPECT_FALSE(never_import_hidden_gauge->hidden());
}

TEST_F(AllocatorTest, ForEachCounter) {
  StatNameHashSet stat_names;
  std::vector<CounterSharedPtr> counters;

  const size_t num_stats = 11;

  for (size_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = makeStat(absl::StrCat("counter.", idx));
    stat_names.insert(stat_name);
    counters.emplace_back(alloc_.makeCounter(stat_name, StatName(), {}));
  }

  size_t num_counters = 0;
  size_t num_iterations = 0;
  alloc_.forEachCounter([&num_counters](std::size_t size) { num_counters = size; },
                        [&num_iterations, &stat_names](Counter& counter) {
                          EXPECT_THAT(stat_names, Contains(counter.statName()));
                          ++num_iterations;
                        });
  EXPECT_EQ(num_counters, 11);
  EXPECT_EQ(num_iterations, 11);

  // Reject a stat and remove it from "scope".
  StatName rejected_stat_name = counters[4]->statName();
  alloc_.markCounterForDeletion(counters[4]);
  are_stats_marked_for_deletion_ = true;
  // Save a local reference to rejected stat.
  Counter& rejected_counter = *counters[4];
  counters.erase(counters.begin() + 4);

  // Verify that the rejected stat does not show up during iteration.
  num_iterations = 0;
  num_counters = 0;
  alloc_.forEachCounter([&num_counters](std::size_t size) { num_counters = size; },
                        [&num_iterations, &rejected_stat_name](Counter& counter) {
                          EXPECT_THAT(counter.statName(), ::testing::Ne(rejected_stat_name));
                          ++num_iterations;
                        });
  EXPECT_EQ(num_iterations, 10);
  EXPECT_EQ(num_counters, 10);

  // Verify that we can access the local reference without a crash.
  rejected_counter.inc();

  // Erase all stats.
  counters.clear();
  num_iterations = 0;
  alloc_.forEachCounter([&num_counters](std::size_t size) { num_counters = size; },
                        [&num_iterations](Counter&) { ++num_iterations; });
  EXPECT_EQ(num_counters, 0);
  EXPECT_EQ(num_iterations, 0);
}

TEST_F(AllocatorTest, ForEachGauge) {
  StatNameHashSet stat_names;
  std::vector<GaugeSharedPtr> gauges;

  const size_t num_stats = 11;

  for (size_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = makeStat(absl::StrCat("gauge.", idx));
    stat_names.insert(stat_name);
    gauges.emplace_back(alloc_.makeGauge(stat_name, StatName(), {}, Gauge::ImportMode::Accumulate));
  }

  size_t num_gauges = 0;
  size_t num_iterations = 0;
  alloc_.forEachGauge([&num_gauges](std::size_t size) { num_gauges = size; },
                      [&num_iterations, &stat_names](Gauge& gauge) {
                        EXPECT_THAT(stat_names, Contains(gauge.statName()));
                        ++num_iterations;
                      });
  EXPECT_EQ(num_gauges, 11);
  EXPECT_EQ(num_iterations, 11);

  // Reject a stat and remove it from "scope".
  StatName rejected_stat_name = gauges[3]->statName();
  alloc_.markGaugeForDeletion(gauges[3]);
  are_stats_marked_for_deletion_ = true;
  // Save a local reference to rejected stat.
  Gauge& rejected_gauge = *gauges[3];
  gauges.erase(gauges.begin() + 3);

  // Verify that the rejected stat does not show up during iteration.
  num_iterations = 0;
  num_gauges = 0;
  alloc_.forEachGauge([&num_gauges](std::size_t size) { num_gauges = size; },
                      [&num_iterations, &rejected_stat_name](Gauge& gauge) {
                        EXPECT_THAT(gauge.statName(), ::testing::Ne(rejected_stat_name));
                        ++num_iterations;
                      });
  EXPECT_EQ(num_iterations, 10);
  EXPECT_EQ(num_gauges, 10);

  // Verify that we can access the local reference without a crash.
  rejected_gauge.inc();

  // Erase all stats.
  gauges.clear();
  num_iterations = 0;
  alloc_.forEachGauge([&num_gauges](std::size_t size) { num_gauges = size; },
                      [&num_iterations](Gauge&) { ++num_iterations; });
  EXPECT_EQ(num_gauges, 0);
  EXPECT_EQ(num_iterations, 0);
}

TEST_F(AllocatorTest, ForEachTextReadout) {
  StatNameHashSet stat_names;
  std::vector<TextReadoutSharedPtr> text_readouts;

  const size_t num_stats = 11;

  for (size_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = makeStat(absl::StrCat("text_readout.", idx));
    stat_names.insert(stat_name);
    text_readouts.emplace_back(alloc_.makeTextReadout(stat_name, StatName(), {}));
  }

  size_t num_text_readouts = 0;
  size_t num_iterations = 0;
  alloc_.forEachTextReadout([&num_text_readouts](std::size_t size) { num_text_readouts = size; },
                            [&num_iterations, &stat_names](TextReadout& text_readout) {
                              EXPECT_THAT(stat_names, Contains(text_readout.statName()));
                              ++num_iterations;
                            });
  EXPECT_EQ(num_text_readouts, 11);
  EXPECT_EQ(num_iterations, 11);

  // Reject a stat and remove it from "scope".
  StatName rejected_stat_name = text_readouts[4]->statName();
  alloc_.markTextReadoutForDeletion(text_readouts[4]);
  are_stats_marked_for_deletion_ = true;
  // Save a local reference to rejected stat.
  TextReadout& rejected_text_readout = *text_readouts[4];
  text_readouts.erase(text_readouts.begin() + 4);

  // Verify that the rejected stat does not show up during iteration.
  num_iterations = 0;
  num_text_readouts = 0;
  alloc_.forEachTextReadout([&num_text_readouts](std::size_t size) { num_text_readouts = size; },
                            [&num_iterations, &rejected_stat_name](TextReadout& text_readout) {
                              EXPECT_THAT(text_readout.statName(),
                                          ::testing::Ne(rejected_stat_name));
                              ++num_iterations;
                            });
  EXPECT_EQ(num_iterations, 10);
  EXPECT_EQ(num_text_readouts, 10);

  // Verify that we can access the local reference without a crash.
  rejected_text_readout.set("no crash");

  // Erase all stats.
  text_readouts.clear();
  num_iterations = 0;
  alloc_.forEachTextReadout([&num_text_readouts](std::size_t size) { num_text_readouts = size; },
                            [&num_iterations](TextReadout&) { ++num_iterations; });
  EXPECT_EQ(num_text_readouts, 0);
  EXPECT_EQ(num_iterations, 0);
}

// Verify that we don't crash if a nullptr is passed in for the size lambda for
// the for each stat methods.
TEST_F(AllocatorTest, ForEachWithNullSizeLambda) {
  std::vector<CounterSharedPtr> counters;
  std::vector<TextReadoutSharedPtr> text_readouts;
  std::vector<GaugeSharedPtr> gauges;

  const size_t num_stats = 3;

  // For each counter.
  for (size_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = makeStat(absl::StrCat("counter.", idx));
    counters.emplace_back(alloc_.makeCounter(stat_name, StatName(), {}));
  }
  size_t num_iterations = 0;
  alloc_.forEachCounter(nullptr, [&num_iterations](Counter& counter) {
    UNREFERENCED_PARAMETER(counter);
    ++num_iterations;
  });
  EXPECT_EQ(num_iterations, num_stats);

  // For each gauge.
  for (size_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = makeStat(absl::StrCat("gauge.", idx));
    gauges.emplace_back(alloc_.makeGauge(stat_name, StatName(), {}, Gauge::ImportMode::Accumulate));
  }
  num_iterations = 0;
  alloc_.forEachGauge(nullptr, [&num_iterations](Gauge& gauge) {
    UNREFERENCED_PARAMETER(gauge);
    ++num_iterations;
  });
  EXPECT_EQ(num_iterations, num_stats);

  // For each text readout.
  for (size_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = makeStat(absl::StrCat("text_readout.", idx));
    text_readouts.emplace_back(alloc_.makeTextReadout(stat_name, StatName(), {}));
  }
  num_iterations = 0;
  alloc_.forEachTextReadout(nullptr, [&num_iterations](TextReadout& text_readout) {
    UNREFERENCED_PARAMETER(text_readout);
    ++num_iterations;
  });
  EXPECT_EQ(num_iterations, num_stats);
}

// Currently, if we ask for a stat from the Allocator that has already been
// marked for deletion (i.e. rejected) we get a new stat with the same name.
// This test documents this behavior.
TEST_F(AllocatorTest, AskForDeletedStat) {
  const size_t num_stats = 10;
  are_stats_marked_for_deletion_ = true;

  std::vector<CounterSharedPtr> counters;
  for (size_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = makeStat(absl::StrCat("counter.", idx));
    counters.emplace_back(alloc_.makeCounter(stat_name, StatName(), {}));
  }
  // Reject a stat and remove it from "scope".
  StatName const rejected_counter_name = counters[4]->statName();
  alloc_.markCounterForDeletion(counters[4]);
  EXPECT_EQ(nullptr, alloc_.findCounter(rejected_counter_name));
  // Save a local reference to rejected stat.
  Counter& rejected_counter = *counters[4];
  counters.erase(counters.begin() + 4);

  rejected_counter.inc();
  rejected_counter.inc();

  // Make the deleted stat again.
  CounterSharedPtr deleted_counter = alloc_.makeCounter(rejected_counter_name, StatName(), {});
  EXPECT_EQ(deleted_counter.get(), alloc_.findCounter(rejected_counter_name).get());

  EXPECT_EQ(deleted_counter->value(), 0);
  EXPECT_EQ(rejected_counter.value(), 2);

  std::vector<GaugeSharedPtr> gauges;
  for (size_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = makeStat(absl::StrCat("gauge.", idx));
    gauges.emplace_back(alloc_.makeGauge(stat_name, StatName(), {}, Gauge::ImportMode::Accumulate));
  }
  // Reject a stat and remove it from "scope".
  StatName const rejected_gauge_name = gauges[4]->statName();
  alloc_.markGaugeForDeletion(gauges[4]);
  EXPECT_EQ(nullptr, alloc_.findGauge(rejected_gauge_name));
  // Save a local reference to rejected stat.
  Gauge& rejected_gauge = *gauges[4];
  gauges.erase(gauges.begin() + 4);

  rejected_gauge.set(10);

  // Make the deleted stat again.
  GaugeSharedPtr deleted_gauge =
      alloc_.makeGauge(rejected_gauge_name, StatName(), {}, Gauge::ImportMode::Accumulate);
  EXPECT_EQ(deleted_gauge.get(), alloc_.findGauge(rejected_gauge_name).get());

  EXPECT_EQ(deleted_gauge->value(), 0);
  EXPECT_EQ(rejected_gauge.value(), 10);

  std::vector<TextReadoutSharedPtr> text_readouts;
  for (size_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = makeStat(absl::StrCat("text_readout.", idx));
    text_readouts.emplace_back(alloc_.makeTextReadout(stat_name, StatName(), {}));
  }
  // Reject a stat and remove it from "scope".
  StatName const rejected_text_readout_name = text_readouts[4]->statName();
  alloc_.markTextReadoutForDeletion(text_readouts[4]);
  EXPECT_EQ(nullptr, alloc_.findTextReadout(rejected_text_readout_name));
  // Save a local reference to rejected stat.
  TextReadout& rejected_text_readout = *text_readouts[4];
  text_readouts.erase(text_readouts.begin() + 4);

  rejected_text_readout.set("deleted value");

  // Make the deleted stat again.
  TextReadoutSharedPtr deleted_text_readout =
      alloc_.makeTextReadout(rejected_text_readout_name, StatName(), {});
  EXPECT_EQ(deleted_text_readout.get(), alloc_.findTextReadout(rejected_text_readout_name).get());

  EXPECT_EQ(deleted_text_readout->value(), "");
  EXPECT_EQ(rejected_text_readout.value(), "deleted value");
}

TEST_F(AllocatorTest, ForEachSinkedCounter) {
  std::unique_ptr<TestUtil::TestSinkPredicates> moved_sink_predicates =
      std::make_unique<TestUtil::TestSinkPredicates>();
  TestUtil::TestSinkPredicates* sink_predicates = moved_sink_predicates.get();
  std::vector<CounterSharedPtr> sinked_counters;
  std::vector<CounterSharedPtr> unsinked_counters;

  alloc_.setSinkPredicates(std::move(moved_sink_predicates));

  const size_t num_stats = 11;

  for (size_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = makeStat(absl::StrCat("counter.", idx));
    // sink every 3rd stat
    if ((idx + 1) % 3 == 0) {
      sink_predicates->add(stat_name);
      sinked_counters.emplace_back(alloc_.makeCounter(stat_name, StatName(), {}));
    } else {
      unsinked_counters.emplace_back(alloc_.makeCounter(stat_name, StatName(), {}));
    }
  }

  EXPECT_EQ(sinked_counters.size(), 3);
  EXPECT_EQ(unsinked_counters.size(), 8);

  size_t num_sinked_counters = 0;
  size_t num_iterations = 0;
  alloc_.forEachSinkedCounter(
      [&num_sinked_counters](std::size_t size) { num_sinked_counters = size; },
      [&num_iterations, sink_predicates](Counter& counter) {
        EXPECT_TRUE(sink_predicates->has(counter.statName()));
        ++num_iterations;
      });
  EXPECT_EQ(num_sinked_counters, 3);
  EXPECT_EQ(num_iterations, 3);

  // Erase all sinked stats.
  sinked_counters.clear();
  num_iterations = 0;
  alloc_.forEachSinkedCounter(
      [&num_sinked_counters](std::size_t size) { num_sinked_counters = size; },
      [&num_iterations](Counter&) { ++num_iterations; });
  EXPECT_EQ(num_sinked_counters, 0);
  EXPECT_EQ(num_iterations, 0);
}

TEST_F(AllocatorTest, ForEachSinkedGauge) {
  std::unique_ptr<TestUtil::TestSinkPredicates> moved_sink_predicates =
      std::make_unique<TestUtil::TestSinkPredicates>();
  TestUtil::TestSinkPredicates* sink_predicates = moved_sink_predicates.get();
  std::vector<GaugeSharedPtr> sinked_gauges;
  std::vector<GaugeSharedPtr> unsinked_gauges;

  alloc_.setSinkPredicates(std::move(moved_sink_predicates));
  const size_t num_stats = 11;

  for (size_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = makeStat(absl::StrCat("gauge.", idx));
    // sink every 5th stat
    if ((idx + 1) % 5 == 0) {
      sink_predicates->add(stat_name);
      sinked_gauges.emplace_back(
          alloc_.makeGauge(stat_name, StatName(), {}, Gauge::ImportMode::Accumulate));
    } else {
      unsinked_gauges.emplace_back(
          alloc_.makeGauge(stat_name, StatName(), {}, Gauge::ImportMode::Accumulate));
    }
  }

  EXPECT_EQ(sinked_gauges.size(), 2);
  EXPECT_EQ(unsinked_gauges.size(), 9);

  size_t num_sinked_gauges = 0;
  size_t num_iterations = 0;
  alloc_.forEachSinkedGauge([&num_sinked_gauges](std::size_t size) { num_sinked_gauges = size; },
                            [&num_iterations, sink_predicates](Gauge& gauge) {
                              EXPECT_TRUE(sink_predicates->has(gauge.statName()));
                              ++num_iterations;
                            });
  EXPECT_EQ(num_sinked_gauges, 2);
  EXPECT_EQ(num_iterations, 2);

  // Erase all sinked stats.
  sinked_gauges.clear();
  num_iterations = 0;
  alloc_.forEachSinkedGauge([&num_sinked_gauges](std::size_t size) { num_sinked_gauges = size; },
                            [&num_iterations](Gauge&) { ++num_iterations; });
  EXPECT_EQ(num_sinked_gauges, 0);
  EXPECT_EQ(num_iterations, 0);
}

TEST_F(AllocatorTest, ForEachSinkedGaugeHidden) {
  GaugeSharedPtr unhidden_gauge;
  GaugeSharedPtr hidden_gauge;

  auto unhidden_stat_name = makeStat(absl::StrCat("unhidden.gauge"));
  auto hidden_stat_name = makeStat(absl::StrCat("hidden.gauge"));

  size_t num_gauges = 0;
  size_t num_iterations = 0;

  unhidden_gauge =
      alloc_.makeGauge(unhidden_stat_name, StatName(), {}, Gauge::ImportMode::Accumulate);

  hidden_gauge =
      alloc_.makeGauge(hidden_stat_name, StatName(), {}, Gauge::ImportMode::HiddenAccumulate);

  alloc_.forEachSinkedGauge([&num_gauges](std::size_t size) { num_gauges = size; },
                            [&num_iterations, unhidden_stat_name](Gauge& gauge) {
                              EXPECT_EQ(unhidden_stat_name, gauge.statName());
                              num_iterations++;
                            });
  EXPECT_EQ(num_gauges, 2);
  EXPECT_EQ(num_iterations, 1);
}

TEST_F(AllocatorTest, ForEachSinkedGaugeHiddenPredicate) {
  std::unique_ptr<TestUtil::TestSinkPredicates> moved_sink_predicates =
      std::make_unique<TestUtil::TestSinkPredicates>();
  TestUtil::TestSinkPredicates* sink_predicates = moved_sink_predicates.get();
  GaugeSharedPtr unhidden_gauge;
  GaugeSharedPtr hidden_gauge;

  alloc_.setSinkPredicates(std::move(moved_sink_predicates));

  auto unhidden_stat_name = makeStat(absl::StrCat("unhidden.gauge"));
  auto hidden_stat_name = makeStat(absl::StrCat("hidden.gauge"));

  sink_predicates->add(unhidden_stat_name);
  sink_predicates->add(hidden_stat_name);

  size_t num_gauges = 0;
  size_t num_iterations = 0;

  unhidden_gauge =
      alloc_.makeGauge(unhidden_stat_name, StatName(), {}, Gauge::ImportMode::Accumulate);

  hidden_gauge =
      alloc_.makeGauge(hidden_stat_name, StatName(), {}, Gauge::ImportMode::HiddenAccumulate);

  alloc_.forEachSinkedGauge([&num_gauges](std::size_t size) { num_gauges = size; },
                            [&num_iterations, &sink_predicates](Gauge& gauge) {
                              ++num_iterations;
                              EXPECT_TRUE(sink_predicates->has(gauge.statName()));
                            });

  EXPECT_EQ(num_gauges, 2);
  EXPECT_EQ(num_iterations, 2);
}

TEST_F(AllocatorTest, ForEachSinkedTextReadout) {
  std::unique_ptr<TestUtil::TestSinkPredicates> moved_sink_predicates =
      std::make_unique<TestUtil::TestSinkPredicates>();
  TestUtil::TestSinkPredicates* sink_predicates = moved_sink_predicates.get();
  std::vector<TextReadoutSharedPtr> sinked_text_readouts;
  std::vector<TextReadoutSharedPtr> unsinked_text_readouts;

  alloc_.setSinkPredicates(std::move(moved_sink_predicates));
  const size_t num_stats = 11;

  for (size_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = makeStat(absl::StrCat("text_readout.", idx));
    // sink every 2nd stat
    if ((idx + 1) % 2 == 0) {
      sink_predicates->add(stat_name);
      sinked_text_readouts.emplace_back(alloc_.makeTextReadout(stat_name, StatName(), {}));
    } else {
      unsinked_text_readouts.emplace_back(alloc_.makeTextReadout(stat_name, StatName(), {}));
    }
  }

  EXPECT_EQ(sinked_text_readouts.size(), 5);
  EXPECT_EQ(unsinked_text_readouts.size(), 6);

  size_t num_sinked_text_readouts = 0;
  size_t num_iterations = 0;
  alloc_.forEachSinkedTextReadout(
      [&num_sinked_text_readouts](std::size_t size) { num_sinked_text_readouts = size; },
      [&num_iterations, sink_predicates](TextReadout& text_readout) {
        EXPECT_TRUE(sink_predicates->has(text_readout.statName()));
        ++num_iterations;
      });
  EXPECT_EQ(num_sinked_text_readouts, 5);
  EXPECT_EQ(num_iterations, 5);

  // Erase all sinked stats.
  sinked_text_readouts.clear();
  num_iterations = 0;
  alloc_.forEachSinkedTextReadout(
      [&num_sinked_text_readouts](std::size_t size) { num_sinked_text_readouts = size; },
      [&num_iterations](TextReadout&) { ++num_iterations; });
  EXPECT_EQ(num_sinked_text_readouts, 0);
  EXPECT_EQ(num_iterations, 0);
}

} // namespace
} // namespace Stats
} // namespace Envoy

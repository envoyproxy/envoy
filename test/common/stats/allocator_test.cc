#include <cmath>
#include <deque>
#include <memory>
#include <string>
#include <thread>

#include "envoy/stats/sink.h"

#include "source/common/stats/allocator.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/event/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "absl/synchronization/notification.h"
#include "gmock/gmock-matchers.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Contains;
using testing::NiceMock;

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

// Wrapper Counter subclass mirroring test/integration/server.h's NotifyingCounter,
// verifying that deferred deletion destroys the outer wrapper pointer rather than
// the inner CounterImpl, and recording which thread ran the destructor.
class TrackingCounter : public Counter {
public:
  TrackingCounter(Counter* inner, std::atomic<uint32_t>& destroyed_count,
                  std::atomic<std::thread::id>& destroyed_thread,
                  std::vector<std::string>* destroyed_names = nullptr)
      : inner_(inner), destroyed_count_(destroyed_count), destroyed_thread_(destroyed_thread),
        destroyed_names_(destroyed_names) {}
  ~TrackingCounter() override {
    if (destroyed_names_ != nullptr) {
      destroyed_names_->push_back(inner_->name());
    }
    destroyed_thread_.store(std::this_thread::get_id());
    destroyed_count_.fetch_add(1);
  }

  std::string name() const override { return inner_->name(); }
  StatName statName() const override { return inner_->statName(); }
  TagVector tags() const override { return inner_->tags(); }
  std::string tagExtractedName() const override { return inner_->tagExtractedName(); }
  StatName tagExtractedStatName() const override { return inner_->tagExtractedStatName(); }
  void iterateTagStatNames(const TagStatNameIterFn& fn) const override {
    inner_->iterateTagStatNames(fn);
  }
  bool used() const override { return inner_->used(); }
  void markUnused() override { inner_->markUnused(); }
  bool hidden() const override { return inner_->hidden(); }
  bool noTagExtraction() const override { return inner_->noTagExtraction(); }
  void markAsNoTagExtraction() override { inner_->markAsNoTagExtraction(); }
  SymbolTable& symbolTable() override { return inner_->symbolTable(); }
  const SymbolTable& constSymbolTable() const override { return inner_->constSymbolTable(); }
  void incRefCount() override { inner_->incRefCount(); }
  bool decRefCount() override { return inner_->decRefCount(); }
  uint32_t use_count() const override { return inner_->use_count(); }
  void add(uint64_t amount) override { inner_->add(amount); }
  void inc() override { inner_->inc(); }
  uint64_t latch() override { return inner_->latch(); }
  void reset() override { inner_->reset(); }
  uint64_t value() const override { return inner_->value(); }

private:
  std::unique_ptr<Counter> inner_;
  std::atomic<uint32_t>& destroyed_count_;
  std::atomic<std::thread::id>& destroyed_thread_;
  std::vector<std::string>* destroyed_names_;
};

class TrackingAllocator : public Allocator {
public:
  TrackingAllocator(SymbolTable& symbol_table, std::atomic<uint32_t>& destroyed_count,
                    std::atomic<std::thread::id>& destroyed_thread,
                    std::vector<std::string>* destroyed_names = nullptr)
      : Allocator(symbol_table), destroyed_count_(destroyed_count),
        destroyed_thread_(destroyed_thread), destroyed_names_(destroyed_names) {}

protected:
  Counter* makeCounterInternal(StatName name, StatName tag_extracted_name,
                               StatNameTagSpan stat_name_tags) override {
    return new TrackingCounter(
        Allocator::makeCounterInternal(name, tag_extracted_name, stat_name_tags), destroyed_count_,
        destroyed_thread_, destroyed_names_);
  }

private:
  std::atomic<uint32_t>& destroyed_count_;
  std::atomic<std::thread::id>& destroyed_thread_;
  std::vector<std::string>* destroyed_names_;
};

TEST_F(AllocatorTest, DeferredDeleteBasicAndSameNameRecreation) {
  NiceMock<Event::MockDispatcher> dispatcher;
  std::deque<Event::PostCb> posted_callbacks;
  ON_CALL(dispatcher, post(_)).WillByDefault([&](Event::PostCb cb) {
    posted_callbacks.push_back(std::move(cb));
  });

  alloc_.initializeThreading(dispatcher);

  StatNameManagedStorage c_name("deferred.counter", symbol_table_);
  StatNameManagedStorage g_name("deferred.gauge", symbol_table_);
  StatNameManagedStorage t_name("deferred.text", symbol_table_);
  const uint64_t symbols_before_stats = symbol_table_.numSymbols();

  CounterSharedPtr c1 = alloc_.makeCounter(c_name.statName(), c_name.statName(), {});
  GaugeSharedPtr g1 =
      alloc_.makeGauge(g_name.statName(), g_name.statName(), {}, Gauge::ImportMode::Accumulate);
  TextReadoutSharedPtr t1 = alloc_.makeTextReadout(t_name.statName(), t_name.statName(), {});
  c1->add(42);
  g1->set(7);
  t1->set("hello");

  const Counter* c1_raw = c1.get();
  const Gauge* g1_raw = g1.get();
  const TextReadout* t1_raw = t1.get();

  c1.reset();
  g1.reset();
  t1.reset();

  // All three drops coalesce into a single posted main-thread drain callback.
  EXPECT_EQ(1, posted_callbacks.size());
  EXPECT_EQ(nullptr, alloc_.findCounter(c_name.statName()));
  EXPECT_EQ(nullptr, alloc_.findGauge(g_name.statName()));
  EXPECT_EQ(nullptr, alloc_.findTextReadout(t_name.statName()));

  // Raw pointers remain valid and readable until the main-thread drain runs.
  EXPECT_EQ(42, c1_raw->value());
  EXPECT_EQ(7, g1_raw->value());
  EXPECT_EQ("hello", t1_raw->value());

  // Re-creating a counter with the same StatName while c1 is queued yields a fresh object.
  CounterSharedPtr c2 = alloc_.makeCounter(c_name.statName(), c_name.statName(), {});
  EXPECT_NE(c1_raw, c2.get());
  EXPECT_EQ(0, c2->value());
  c2->add(99);

  // Run the posted drain: c1, g1, t1 are deleted; c2 remains alive.
  ASSERT_EQ(1, posted_callbacks.size());
  auto cb = std::move(posted_callbacks.front());
  posted_callbacks.pop_front();
  cb();
  EXPECT_TRUE(posted_callbacks.empty());
  EXPECT_EQ(99, c2->value());

  // Drop c2 and drain; all stat-owned symbol references are freed.
  c2.reset();
  ASSERT_EQ(1, posted_callbacks.size());
  cb = std::move(posted_callbacks.front());
  posted_callbacks.pop_front();
  cb();
  EXPECT_TRUE(posted_callbacks.empty());
  EXPECT_EQ(symbols_before_stats, symbol_table_.numSymbols());

  alloc_.shutdownThreading();
}

TEST_F(AllocatorTest, DeferredDeleteChunkedAndShutdown) {
  NiceMock<Event::MockDispatcher> dispatcher;
  std::deque<Event::PostCb> posted_callbacks;
  ON_CALL(dispatcher, post(_)).WillByDefault([&](Event::PostCb cb) {
    posted_callbacks.push_back(std::move(cb));
  });

  std::atomic<uint32_t> destroyed_count{0};
  std::atomic<std::thread::id> destroyed_thread{};
  TrackingAllocator tracking_alloc(symbol_table_, destroyed_count, destroyed_thread);
  tracking_alloc.initializeThreading(dispatcher);

  constexpr size_t TotalStats = Allocator::MaxDeletesPerChunk * 2 + 500;
  std::vector<CounterSharedPtr> counters;
  counters.reserve(TotalStats);
  for (size_t i = 0; i < TotalStats; ++i) {
    StatName name = makeStat(absl::StrCat("chunked.counter.", i));
    counters.push_back(tracking_alloc.makeCounter(name, name, {}));
  }
  counters.clear();

  // All 2,500 deletions coalesce into one post; none are destroyed yet.
  ASSERT_EQ(1, posted_callbacks.size());
  EXPECT_EQ(0, destroyed_count.load());

  // First tick deletes exactly MaxDeletesPerChunk (1,000) stats and schedules
  // the continuation for the next event-loop iteration rather than posting.
  auto* next_drain_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher);
  EXPECT_CALL(*next_drain_cb, scheduleCallbackNextIteration()).Times(2);
  auto drain_cb = std::move(posted_callbacks.front());
  posted_callbacks.pop_front();
  drain_cb();
  EXPECT_EQ(Allocator::MaxDeletesPerChunk, destroyed_count.load());
  EXPECT_EQ(std::this_thread::get_id(), destroyed_thread.load());
  EXPECT_TRUE(posted_callbacks.empty());
  EXPECT_TRUE(next_drain_cb->enabled_);

  // Second tick runs the continuation callback, deletes another 1,000 stats,
  // and schedules one more next-iteration continuation for the last 500.
  next_drain_cb->invokeCallback();
  EXPECT_EQ(Allocator::MaxDeletesPerChunk * 2, destroyed_count.load());
  EXPECT_TRUE(posted_callbacks.empty());
  EXPECT_TRUE(next_drain_cb->enabled_);

  // Enqueue 100 more stats while 500 remain in main_thread_delete_queue_, so both
  // stats_to_delete_ and main_thread_delete_queue_ are non-empty at shutdownThreading().
  // Because drain_posted_ stays true while yielding, no same-iteration post is issued.
  constexpr size_t ExtraStats = 100;
  for (size_t i = 0; i < ExtraStats; ++i) {
    StatName name = makeStat(absl::StrCat("chunked.extra.", i));
    tracking_alloc.makeCounter(name, name, {});
  }
  EXPECT_TRUE(posted_callbacks.empty());

  // shutdownThreading() cancels/destroys the schedulable callback and
  // synchronously deletes all remaining 600 stats.
  tracking_alloc.shutdownThreading();
  EXPECT_EQ(TotalStats + ExtraStats, destroyed_count.load());

  // Running a stale posted callback after shutdownThreading() must be a safe no-op.
  drain_cb();
  EXPECT_EQ(TotalStats + ExtraStats, destroyed_count.load());
}

TEST_F(AllocatorTest, DeferredDeleteChunkedFifoOrder) {
  NiceMock<Event::MockDispatcher> dispatcher;
  std::deque<Event::PostCb> posted_callbacks;
  ON_CALL(dispatcher, post(_)).WillByDefault([&](Event::PostCb cb) {
    posted_callbacks.push_back(std::move(cb));
  });

  std::atomic<uint32_t> destroyed_count{0};
  std::atomic<std::thread::id> destroyed_thread{};
  std::vector<std::string> destroyed_names;
  TrackingAllocator tracking_alloc(symbol_table_, destroyed_count, destroyed_thread,
                                   &destroyed_names);
  tracking_alloc.initializeThreading(dispatcher);

  // Enqueue 1,500 stats in batch 1 (MaxDeletesPerChunk + 500) in ascending index order.
  constexpr size_t Batch1Size = Allocator::MaxDeletesPerChunk + 500;
  for (size_t i = 0; i < Batch1Size; ++i) {
    StatName name = makeStat(absl::StrCat("batch1.", i));
    tracking_alloc.makeCounter(name, name, {});
  }
  ASSERT_EQ(1, posted_callbacks.size());

  auto* next_drain_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher);
  auto drain_cb = std::move(posted_callbacks.front());
  posted_callbacks.pop_front();

  // Tick 1 deletes the oldest 1,000 entries (batch1.0 .. batch1.999).
  drain_cb();
  ASSERT_EQ(Allocator::MaxDeletesPerChunk, destroyed_names.size());
  EXPECT_EQ("batch1.0", destroyed_names.front());
  EXPECT_EQ(absl::StrCat("batch1.", Allocator::MaxDeletesPerChunk - 1), destroyed_names.back());

  // Enqueue 1,200 newer stats (> MaxDeletesPerChunk) while 500 batch1 stats remain.
  constexpr size_t Batch2Size = Allocator::MaxDeletesPerChunk + 200;
  for (size_t i = 0; i < Batch2Size; ++i) {
    StatName name = makeStat(absl::StrCat("batch2.", i));
    tracking_alloc.makeCounter(name, name, {});
  }

  // Tick 2 must drain the remaining 500 batch1 stats first (FIFO), followed by the
  // oldest 500 batch2 stats, rather than starving batch1 behind batch2.
  next_drain_cb->invokeCallback();
  ASSERT_EQ(Allocator::MaxDeletesPerChunk * 2, destroyed_names.size());
  EXPECT_EQ(absl::StrCat("batch1.", Allocator::MaxDeletesPerChunk),
            destroyed_names[Allocator::MaxDeletesPerChunk]);
  EXPECT_EQ(absl::StrCat("batch1.", Batch1Size - 1), destroyed_names[Batch1Size - 1]);
  EXPECT_EQ("batch2.0", destroyed_names[Batch1Size]);

  tracking_alloc.shutdownThreading();
  EXPECT_EQ(Batch1Size + Batch2Size, destroyed_count.load());
}

TEST_F(AllocatorTest, DeferredDeleteChunkedYieldsToEventLoop) {
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("test_main");

  std::atomic<uint32_t> destroyed_count{0};
  std::atomic<std::thread::id> destroyed_thread{};
  TrackingAllocator tracking_alloc(symbol_table_, destroyed_count, destroyed_thread);
  tracking_alloc.initializeThreading(*main_dispatcher);

  constexpr size_t TotalStats = Allocator::MaxDeletesPerChunk * 3 + 500;
  std::vector<CounterSharedPtr> counters;
  counters.reserve(TotalStats);
  for (size_t i = 0; i < TotalStats; ++i) {
    StatName name = makeStat(absl::StrCat("yield.counter.", i));
    counters.push_back(tracking_alloc.makeCounter(name, name, {}));
  }
  counters.clear();

  // Enable a 0ms timer during iteration 1's post() phase. Because continuation
  // chunks use scheduleCallbackNextIteration() rather than post(), the timer
  // must fire on iteration 2 (after at most 2 chunks) instead of being starved
  // until all 3,500 stats are deleted in iteration 1.
  uint32_t destroyed_when_timer_fired = 0;
  bool timer_fired = false;
  Event::TimerPtr timer = main_dispatcher->createTimer([&]() {
    timer_fired = true;
    destroyed_when_timer_fired = destroyed_count.load();
  });
  main_dispatcher->post([&]() { timer->enableTimer(std::chrono::milliseconds(0)); });

  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_TRUE(timer_fired);
  EXPECT_LE(destroyed_when_timer_fired, Allocator::MaxDeletesPerChunk * 2);
  EXPECT_EQ(TotalStats, destroyed_count.load());

  tracking_alloc.shutdownThreading();
}

TEST_F(AllocatorTest, DeferredDeleteShutdownInterleaving) {
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("test_main");
  alloc_.initializeThreading(*main_dispatcher);

  StatName name = makeStat("shutdown_race.counter");
  CounterSharedPtr worker_counter = alloc_.makeCounter(name, name, {});

  alloc_.sync().enable();
  alloc_.sync().waitOn(Allocator::PostDrainSyncPoint);

  // Pass by reference (rather than capturing CounterSharedPtr by value in a
  // copyable std::function) so ref_count_ stays strictly 1 and the worker
  // deterministically performs the 1->0 release.
  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  Thread::ThreadPtr worker = thread_factory.createThread([&]() { worker_counter.reset(); });

  // Wait until the worker has enqueued the stat and released alloc_.mutex_,
  // right before posting the drain callback.
  alloc_.sync().barrierOn(Allocator::PostDrainSyncPoint);

  // Main thread shuts down and frees the enqueued stat while the worker is
  // preempted before postDrainStatsToDelete().
  alloc_.shutdownThreading();
  alloc_.sync().signal(Allocator::PostDrainSyncPoint);
  worker->join();

  // Pumping the stale callback posted after shutdownThreading() must be a no-op.
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
}

TEST_F(AllocatorTest, DeferredDeleteRunsOnMainThreadAndKeepsRawPtrValid) {
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("test_main");
  const std::thread::id main_thread_id = std::this_thread::get_id();

  std::atomic<uint32_t> destroyed_count{0};
  std::atomic<std::thread::id> destroyed_thread{};
  TrackingAllocator tracking_alloc(symbol_table_, destroyed_count, destroyed_thread);
  tracking_alloc.initializeThreading(*main_dispatcher);

  StatName name = makeStat("cross_thread.counter");
  CounterSharedPtr worker_counter = tracking_alloc.makeCounter(name, name, {});
  worker_counter->add(123);

  const Counter* raw_counter = nullptr;
  tracking_alloc.forEachCounter(nullptr, [&](Counter& c) { raw_counter = &c; });
  ASSERT_NE(nullptr, raw_counter);

  // Hand the sole reference to a worker thread and wait for the worker to drop it.
  // Capture by reference so std::function copying does not bump ref_count_.
  absl::Notification worker_dropped;
  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  Thread::ThreadPtr worker = thread_factory.createThread([&]() {
    worker_counter.reset();
    worker_dropped.Notify();
  });
  worker_dropped.WaitForNotification();
  worker->join();

  // The stat is already gone from the allocator map, but has not been deleted yet
  // because the main dispatcher has not yielded to run posted callbacks.
  EXPECT_EQ(nullptr, tracking_alloc.findCounter(name));
  EXPECT_EQ(0, destroyed_count.load());
  EXPECT_EQ(123, raw_counter->value());

  // Pumping the main dispatcher executes the destructor on the main thread.
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(1, destroyed_count.load());
  EXPECT_EQ(main_thread_id, destroyed_thread.load());

  tracking_alloc.shutdownThreading();
}

TEST_F(AllocatorTest, DeferredDeleteCrossThreadChurn) {
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("test_main");
  alloc_.initializeThreading(*main_dispatcher);

  constexpr uint32_t NumThreads = 8;
  constexpr uint32_t Iters = 1000;
  std::vector<StatName> counter_names;
  std::vector<StatName> gauge_names;
  std::vector<StatName> text_names;
  for (uint32_t i = 0; i < 16; ++i) {
    counter_names.push_back(makeStat(absl::StrCat("churn.counter.", i)));
    gauge_names.push_back(makeStat(absl::StrCat("churn.gauge.", i)));
    text_names.push_back(makeStat(absl::StrCat("churn.text.", i)));
  }

  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  std::atomic<uint32_t> finished_threads{0};
  absl::Notification go;
  std::vector<Thread::ThreadPtr> threads;
  for (uint32_t t = 0; t < NumThreads; ++t) {
    threads.push_back(thread_factory.createThread([&, t]() {
      go.WaitForNotification();
      for (uint32_t i = 0; i < Iters; ++i) {
        const size_t idx = (i + t) % counter_names.size();
        auto c = alloc_.makeCounter(counter_names[idx], counter_names[idx], {});
        c->inc();
        auto g =
            alloc_.makeGauge(gauge_names[idx], gauge_names[idx], {}, Gauge::ImportMode::Accumulate);
        g->set(i);
        auto tr = alloc_.makeTextReadout(text_names[idx], text_names[idx], {});
        tr->set("v");
      }
      finished_threads.fetch_add(1, std::memory_order_release);
    }));
  }

  go.Notify();
  while (finished_threads.load(std::memory_order_acquire) < NumThreads) {
    // Capture raw pointers in a non-yielding main-thread frame and read them
    // without taking RefcountPtrs; deferred deletion keeps them valid until
    // main_dispatcher->run() executes below.
    std::vector<const Counter*> raw_counters;
    alloc_.forEachCounter(nullptr, [&](Counter& c) { raw_counters.push_back(&c); });
    for (const Counter* c : raw_counters) {
      EXPECT_GE(c->value(), 0);
    }
    main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  }

  for (auto& thread : threads) {
    thread->join();
  }
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  alloc_.shutdownThreading();
}

} // namespace
} // namespace Stats
} // namespace Envoy

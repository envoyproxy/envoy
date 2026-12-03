#include <cmath>
#include <memory>
#include <string>

#include "envoy/stats/sink.h"

#include "source/common/stats/allocator.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/test_common/logging.h"
#include "test/test_common/thread_factory_for_test.h"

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

TEST_F(AllocatorTest, TagExtractedNameInterningSharedAcrossMetrics) {
  const StatName tag_extracted = makeStat("cluster.upstream_rq_total");
  const StatName tag_key = makeStat("cluster_name");
  const StatName tag_val_a = makeStat("a");
  const StatName tag_val_b = makeStat("b");
  const StatName tag_val_c = makeStat("c");

  CounterSharedPtr c1 = alloc_.makeCounter(makeStat("cluster.a.upstream_rq_total"), tag_extracted,
                                           {{tag_key, tag_val_a}});
  EXPECT_EQ(1, alloc_.internedTagExtractedNameCountForTest());

  CounterSharedPtr c2 = alloc_.makeCounter(makeStat("cluster.b.upstream_rq_total"), tag_extracted,
                                           {{tag_key, tag_val_b}});
  GaugeSharedPtr g = alloc_.makeGauge(makeStat("cluster.c.upstream_rq_total"), tag_extracted,
                                      {{tag_key, tag_val_c}}, Gauge::ImportMode::Accumulate);
  TextReadoutSharedPtr t = alloc_.makeTextReadout(makeStat("cluster.d.upstream_rq_total"),
                                                  tag_extracted, {{tag_key, tag_val_a}});
  EXPECT_EQ(1, alloc_.internedTagExtractedNameCountForTest());

  // All metrics sharing the interned tag-extracted name resolve to the exact same canonical bytes.
  EXPECT_EQ(tag_extracted, c1->tagExtractedStatName());
  EXPECT_EQ(c1->tagExtractedStatName().dataIncludingSize(),
            c2->tagExtractedStatName().dataIncludingSize());
  EXPECT_EQ(c1->tagExtractedStatName().dataIncludingSize(),
            g->tagExtractedStatName().dataIncludingSize());
  EXPECT_EQ(c1->tagExtractedStatName().dataIncludingSize(),
            t->tagExtractedStatName().dataIncludingSize());
  EXPECT_EQ("cluster.upstream_rq_total", c1->tagExtractedName());
  EXPECT_EQ("cluster.upstream_rq_total", g->tagExtractedName());
  EXPECT_EQ("cluster.upstream_rq_total", t->tagExtractedName());

  // Tags are still preserved in each metric's StatNameList.
  ASSERT_EQ(1, c1->tags().size());
  EXPECT_EQ("cluster_name", c1->tags()[0].name_);
  EXPECT_EQ("a", c1->tags()[0].value_);
  ASSERT_EQ(1, c2->tags().size());
  EXPECT_EQ("b", c2->tags()[0].value_);

  // Dropping some metrics keeps the interned slot alive for the remaining ones.
  c1.reset();
  g.reset();
  t.reset();
  EXPECT_EQ(1, alloc_.internedTagExtractedNameCountForTest());
  EXPECT_EQ(tag_extracted, c2->tagExtractedStatName());
  EXPECT_EQ("cluster.upstream_rq_total", c2->tagExtractedName());

  // Dropping the last metric frees the slot and its symbol references.
  c2.reset();
  EXPECT_EQ(0, alloc_.internedTagExtractedNameCountForTest());

  // A subsequent metric with a different tag-extracted name reuses the freed slot.
  const StatName other_tag_extracted = makeStat("http.downstream_rq_total");
  CounterSharedPtr c3 =
      alloc_.makeCounter(makeStat("http.ingress.downstream_rq_total"), other_tag_extracted, {});
  EXPECT_EQ(1, alloc_.internedTagExtractedNameCountForTest());
  EXPECT_EQ(other_tag_extracted, c3->tagExtractedStatName());
  EXPECT_EQ("http.downstream_rq_total", c3->tagExtractedName());
  c3.reset();
  EXPECT_EQ(0, alloc_.internedTagExtractedNameCountForTest());
}

TEST_F(AllocatorTest, TagExtractedNameSentinels) {
  // Empty tag-extracted name does not consume an intern slot.
  CounterSharedPtr empty_counter = alloc_.makeCounter(makeStat("empty.counter"), StatName(), {});
  EXPECT_EQ(0, alloc_.internedTagExtractedNameCountForTest());
  EXPECT_TRUE(empty_counter->tagExtractedStatName().empty());
  EXPECT_EQ("", empty_counter->tagExtractedName());

  // When tag_extracted_name == name, the metric reuses its own statName() without interning.
  const StatName same_counter_name = makeStat("server.uptime");
  const StatName same_gauge_name = makeStat("server.live");
  const StatName same_text_name = makeStat("server.version");
  const StatName tag_key = makeStat("env");
  const StatName tag_val = makeStat("prod");

  CounterSharedPtr same_counter =
      alloc_.makeCounter(same_counter_name, same_counter_name, {{tag_key, tag_val}});
  GaugeSharedPtr same_gauge =
      alloc_.makeGauge(same_gauge_name, same_gauge_name, {}, Gauge::ImportMode::Accumulate);
  TextReadoutSharedPtr same_text = alloc_.makeTextReadout(same_text_name, same_text_name, {});
  EXPECT_EQ(0, alloc_.internedTagExtractedNameCountForTest());

  EXPECT_EQ(same_counter->statName().dataIncludingSize(),
            same_counter->tagExtractedStatName().dataIncludingSize());
  EXPECT_EQ("server.uptime", same_counter->tagExtractedName());
  ASSERT_EQ(1, same_counter->tags().size());
  EXPECT_EQ("env", same_counter->tags()[0].name_);
  EXPECT_EQ("prod", same_counter->tags()[0].value_);

  EXPECT_EQ(same_gauge->statName().dataIncludingSize(),
            same_gauge->tagExtractedStatName().dataIncludingSize());
  EXPECT_EQ("server.live", same_gauge->tagExtractedName());

  EXPECT_EQ(same_text->statName().dataIncludingSize(),
            same_text->tagExtractedStatName().dataIncludingSize());
  EXPECT_EQ("server.version", same_text->tagExtractedName());
}

TEST_F(AllocatorTest, TagExtractedNameInterningDynamicAndLongNames) {
  StatNameDynamicPool dynamic_pool(symbol_table_);
  const StatName dynamic_tag_extracted = dynamic_pool.add("dynamic.tag.extracted");
  CounterSharedPtr c1 = alloc_.makeCounter(makeStat("stat.1"), dynamic_tag_extracted, {});
  CounterSharedPtr c2 = alloc_.makeCounter(makeStat("stat.2"), dynamic_tag_extracted, {});
  EXPECT_EQ(1, alloc_.internedTagExtractedNameCountForTest());
  EXPECT_EQ(c1->tagExtractedStatName().dataIncludingSize(),
            c2->tagExtractedStatName().dataIncludingSize());
  EXPECT_EQ("dynamic.tag.extracted", c1->tagExtractedName());

  // Multi-byte varint length prefix (> 127 bytes).
  const std::string long_name(200, 'x');
  const StatName long_tag_extracted = dynamic_pool.add(long_name);
  CounterSharedPtr c3 = alloc_.makeCounter(makeStat("stat.3"), long_tag_extracted, {});
  CounterSharedPtr c4 = alloc_.makeCounter(makeStat("stat.4"), long_tag_extracted, {});
  EXPECT_EQ(2, alloc_.internedTagExtractedNameCountForTest());
  EXPECT_EQ(c3->tagExtractedStatName().dataIncludingSize(),
            c4->tagExtractedStatName().dataIncludingSize());
  EXPECT_EQ(long_name, c3->tagExtractedName());
  EXPECT_EQ(long_name, c4->tagExtractedName());
}

TEST_F(AllocatorTest, TagExtractedNameInterningOverflowAndReclamation) {
  StatNameDynamicPool dynamic_pool(symbol_table_);
  std::vector<CounterSharedPtr> counters;
  counters.reserve(Allocator::MaxInternedTagExtractedNames);

  for (uint32_t i = 0; i < Allocator::MaxInternedTagExtractedNames; ++i) {
    const StatName full_name = dynamic_pool.add(absl::StrCat("full.", i));
    const StatName tag_extracted = dynamic_pool.add(absl::StrCat("base.", i));
    counters.push_back(alloc_.makeCounter(full_name, tag_extracted, {}));
  }
  EXPECT_EQ(Allocator::MaxInternedTagExtractedNames, alloc_.internedTagExtractedNameCountForTest());

  // Spot-check entries across multiple chunks.
  EXPECT_EQ("base.0", counters.front()->tagExtractedName());
  EXPECT_EQ("base.256", counters[256]->tagExtractedName());
  EXPECT_EQ(absl::StrCat("base.", Allocator::MaxInternedTagExtractedNames - 1),
            counters.back()->tagExtractedName());

  // Once the table is full, new tag-extracted names fall back to MetricImpl storage.
  const StatName overflow_tag_extracted = makeStat("overflow.base");
  const StatName tag_key = makeStat("k");
  const StatName tag_val = makeStat("v");
  CounterSharedPtr overflow1 =
      alloc_.makeCounter(makeStat("overflow.1"), overflow_tag_extracted, {{tag_key, tag_val}});
  CounterSharedPtr overflow2 =
      alloc_.makeCounter(makeStat("overflow.2"), overflow_tag_extracted, {{tag_key, tag_val}});
  EXPECT_EQ(Allocator::MaxInternedTagExtractedNames, alloc_.internedTagExtractedNameCountForTest());
  EXPECT_EQ(overflow_tag_extracted, overflow1->tagExtractedStatName());
  EXPECT_EQ(overflow_tag_extracted, overflow2->tagExtractedStatName());
  EXPECT_EQ("overflow.base", overflow1->tagExtractedName());
  EXPECT_NE(overflow1->tagExtractedStatName().dataIncludingSize(),
            overflow2->tagExtractedStatName().dataIncludingSize());
  ASSERT_EQ(1, overflow1->tags().size());
  EXPECT_EQ("k", overflow1->tags()[0].name_);
  EXPECT_EQ("v", overflow1->tags()[0].value_);

  // Freeing an interned stat makes a slot available for subsequent stats.
  counters[0].reset();
  EXPECT_EQ(Allocator::MaxInternedTagExtractedNames - 1,
            alloc_.internedTagExtractedNameCountForTest());

  const StatName reclaimed_tag_extracted = makeStat("reclaimed.base");
  CounterSharedPtr reclaimed1 =
      alloc_.makeCounter(makeStat("reclaimed.1"), reclaimed_tag_extracted, {});
  CounterSharedPtr reclaimed2 =
      alloc_.makeCounter(makeStat("reclaimed.2"), reclaimed_tag_extracted, {});
  EXPECT_EQ(Allocator::MaxInternedTagExtractedNames, alloc_.internedTagExtractedNameCountForTest());
  EXPECT_EQ(reclaimed_tag_extracted, reclaimed1->tagExtractedStatName());
  EXPECT_EQ(reclaimed1->tagExtractedStatName().dataIncludingSize(),
            reclaimed2->tagExtractedStatName().dataIncludingSize());

  overflow1.reset();
  overflow2.reset();
  reclaimed1.reset();
  reclaimed2.reset();
  counters.clear();
  EXPECT_EQ(0, alloc_.internedTagExtractedNameCountForTest());
}

TEST_F(AllocatorTest, TagExtractedNameInterningMarkedForDeletion) {
  are_stats_marked_for_deletion_ = true;
  const StatName tag_extracted = makeStat("deleted.base");

  CounterSharedPtr c = alloc_.makeCounter(makeStat("deleted.c"), tag_extracted, {});
  GaugeSharedPtr g =
      alloc_.makeGauge(makeStat("deleted.g"), tag_extracted, {}, Gauge::ImportMode::Accumulate);
  TextReadoutSharedPtr t = alloc_.makeTextReadout(makeStat("deleted.t"), tag_extracted, {});
  EXPECT_EQ(1, alloc_.internedTagExtractedNameCountForTest());

  Counter& c_ref = *c;
  Gauge& g_ref = *g;
  TextReadout& t_ref = *t;
  alloc_.markCounterForDeletion(c);
  alloc_.markGaugeForDeletion(g);
  alloc_.markTextReadoutForDeletion(t);
  c.reset();
  g.reset();
  t.reset();

  // Deleted stats retained by Allocator still resolve their interned tag-extracted name cleanly
  // until ~Allocator() releases them before destroying the intern table.
  EXPECT_EQ(1, alloc_.internedTagExtractedNameCountForTest());
  EXPECT_EQ(tag_extracted, c_ref.tagExtractedStatName());
  EXPECT_EQ(c_ref.tagExtractedStatName().dataIncludingSize(),
            g_ref.tagExtractedStatName().dataIncludingSize());
  EXPECT_EQ(c_ref.tagExtractedStatName().dataIncludingSize(),
            t_ref.tagExtractedStatName().dataIncludingSize());
}

TEST_F(AllocatorTest, TagExtractedNameInterningConcurrent) {
  const uint32_t num_threads = 8;
  const uint32_t num_bases = 16;
  const uint32_t iters = 2000;

  std::vector<StatName> bases;
  bases.reserve(num_bases);
  for (uint32_t b = 0; b < num_bases; ++b) {
    bases.push_back(makeStat(absl::StrCat("concurrent.base.", b)));
  }

  std::vector<std::vector<StatName>> per_thread_names(num_threads);
  for (uint32_t t = 0; t < num_threads; ++t) {
    per_thread_names[t].reserve(num_bases);
    for (uint32_t b = 0; b < num_bases; ++b) {
      per_thread_names[t].push_back(makeStat(absl::StrCat("concurrent.t", t, ".b", b)));
    }
  }

  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  std::vector<Thread::ThreadPtr> threads;
  absl::Notification go;
  for (uint32_t t = 0; t < num_threads; ++t) {
    threads.push_back(thread_factory.createThread([&, t]() {
      go.WaitForNotification();
      for (uint32_t i = 0; i < iters; ++i) {
        const uint32_t b = (i + t) % num_bases;
        const StatName full_name = per_thread_names[t][b];
        const StatName base = bases[b];
        if (i % 3 == 0) {
          CounterSharedPtr c = alloc_.makeCounter(full_name, base, {});
          EXPECT_EQ(base, c->tagExtractedStatName());
        } else if (i % 3 == 1) {
          GaugeSharedPtr g = alloc_.makeGauge(full_name, base, {}, Gauge::ImportMode::Accumulate);
          EXPECT_EQ(base, g->tagExtractedStatName());
        } else {
          TextReadoutSharedPtr tr = alloc_.makeTextReadout(full_name, base, {});
          EXPECT_EQ(base, tr->tagExtractedStatName());
        }
      }
    }));
  }
  go.Notify();
  for (auto& thread : threads) {
    thread->join();
  }
  EXPECT_EQ(0, alloc_.internedTagExtractedNameCountForTest());
}

} // namespace
} // namespace Stats
} // namespace Envoy

#include <atomic>
#include <thread>
#include <vector>

#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/stat_sinks/dynamic_modules/flush_context.h"
#include "source/extensions/stat_sinks/dynamic_modules/sink.h"
#include "source/extensions/stat_sinks/dynamic_modules/sink_config.h"

#include "test/extensions/dynamic_modules/pending_task.h"
#include "test/extensions/dynamic_modules/stat_sink/test_util.h"
#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "absl/synchronization/mutex.h"
#include "gmock/gmock.h"

namespace Envoy {
namespace Extensions {
namespace StatSinks {
namespace DynamicModules {
namespace {

using ::Envoy::StatusHelpers::HasStatusMessage;
using testing::_;
using testing::NiceMock;
using testing::ReturnRef;

// Tracks what the module was asked to do so individual tests can verify the
// wrapper's behavior without needing a separate mock module per assertion.
struct CallRecorder {
  int config_new_calls = 0;
  int config_destroy_calls = 0;
  int flush_calls = 0;
  int histogram_complete_calls = 0;
  std::vector<std::string> histogram_names;
  std::vector<uint64_t> histogram_values;
  // Used by the `re-entrancy` test so the outer histogram callback can record a nested histogram.
  DynamicModuleStatsSink* sink = nullptr;
  Stats::Histogram* reentrant_histogram = nullptr;
};

// Globally-addressable recorder so our test-time lambda-style hook
// replacements can reach it. One test at a time.
thread_local CallRecorder* g_recorder = nullptr;

class DynamicModuleStatsSinkTest : public testing::Test {
public:
  void SetUp() override {
    auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
        Extensions::DynamicModules::testSharedObjectPath("stat_sink_no_op", "c"),
        /*do_not_close=*/false);
    ASSERT_OK(dynamic_module);

    auto config = newDynamicModuleStatsSinkConfig("test_sink", "test_config",
                                                  std::move(dynamic_module.value()), context_);
    ASSERT_OK(config);
    config_ = std::move(config.value());
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  DynamicModuleStatsSinkConfigSharedPtr config_;
};

TEST_F(DynamicModuleStatsSinkTest, ConfigHasInModuleConfig) {
  // The no_op module returns a non-null config pointer.
  EXPECT_NE(nullptr, config_->in_module_config_);
}

TEST_F(DynamicModuleStatsSinkTest, ConfigHasAllFunctionPointers) {
  EXPECT_NE(nullptr, config_->on_config_destroy_);
  EXPECT_NE(nullptr, config_->on_flush_);
  EXPECT_NE(nullptr, config_->on_histogram_complete_);
  // The no_op module does not export the optional scheduled hook, so it stays null.
  EXPECT_EQ(nullptr, config_->on_config_scheduled_);
}

// Verifies that creating the sink and destroying it triggers the module's
// on_stat_sink_config_destroy exactly once. We substitute the resolved
// function pointers with lambdas that record into a test-local recorder.
TEST_F(DynamicModuleStatsSinkTest, DestructorCallsConfigDestroy) {
  CallRecorder recorder;
  g_recorder = &recorder;

  // Swap in our own hooks for this test so we observe the call. This is safe
  // because the underlying module's own destroy is a no-op.
  config_->on_config_destroy_ = [](envoy_dynamic_module_type_stat_sink_config_module_ptr) {
    g_recorder->config_destroy_calls++;
  };

  {
    DynamicModuleStatsSink sink(config_);
    // No flush or histogram, just verifying the teardown path.
  }

  // Sink destruction releases config_, but config_ is still held by the test
  // fixture (shared_ptr). Destroy the fixture's reference too.
  config_.reset();
  EXPECT_EQ(1, recorder.config_destroy_calls);
  g_recorder = nullptr;
}

TEST_F(DynamicModuleStatsSinkTest, GoTasksThatNeverRunAreReleased) {
  ON_CALL(context_.dispatcher_, post(_)).WillByDefault([](Event::PostCb) {});
  const Extensions::DynamicModules::PendingTaskModule module(
      Extensions::DynamicModules::testSharedObjectPath("stat_sink_integration_test", "go"));

  for (const std::string mode : {"before_destroy", "in_destroy", "throw_in_destroy"}) {
    SCOPED_TRACE(mode);
    auto config = newDynamicModuleStatsSinkConfig("pending_task", mode, module.load(), context_);
    ASSERT_OK(config);
    const std::weak_ptr<void> target = config.value()->scheduler_target_;
    config.value().reset();
    module.expectReleased("sink", target);
  }

  EXPECT_FALSE(
      newDynamicModuleStatsSinkConfig("pending_task", "no_config", module.load(), context_).ok());
  module.expectReleased("failed sink", {});
}

// Verify flush() calls the module with a non-null snapshot context.
TEST_F(DynamicModuleStatsSinkTest, FlushCallsModule) {
  CallRecorder recorder;
  g_recorder = &recorder;

  // Swap in a recording hook.
  config_->on_flush_ = [](envoy_dynamic_module_type_stat_sink_config_module_ptr config_ptr,
                          envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr snapshot_ptr) {
    g_recorder->flush_calls++;
    EXPECT_NE(nullptr, config_ptr);
    EXPECT_NE(nullptr, snapshot_ptr);
  };

  DynamicModuleStatsSink sink(config_);
  NiceMock<Stats::MockMetricSnapshot> snapshot;
  // MockMetricSnapshot's default constructor wires every accessor except
  // textReadouts(), so set it up explicitly.
  ON_CALL(snapshot, textReadouts()).WillByDefault(ReturnRef(snapshot.text_readouts_));
  sink.flush(snapshot, {});

  EXPECT_EQ(1, recorder.flush_calls);
  g_recorder = nullptr;
}

// Flush on an empty snapshot still calls the module with a valid empty context.
TEST_F(DynamicModuleStatsSinkTest, FlushWithEmptySnapshot) {
  CallRecorder recorder;
  g_recorder = &recorder;
  config_->on_flush_ = [](envoy_dynamic_module_type_stat_sink_config_module_ptr,
                          envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr) {
    g_recorder->flush_calls++;
  };

  DynamicModuleStatsSink sink(config_);
  NiceMock<Stats::MockMetricSnapshot> snapshot;
  // textReadouts() is not wired in MockMetricSnapshot's default constructor.
  ON_CALL(snapshot, textReadouts()).WillByDefault(ReturnRef(snapshot.text_readouts_));

  sink.flush(snapshot, {});
  EXPECT_EQ(1, recorder.flush_calls);
  g_recorder = nullptr;
}

// Flush hands the module a snapshot handle wrapping the live snapshot. Verify
// the module can read counters, gauges, and text readouts through it.
TEST_F(DynamicModuleStatsSinkTest, FlushPassesSnapshotContext) {
  CallRecorder recorder;
  g_recorder = &recorder;

  config_->on_flush_ = [](envoy_dynamic_module_type_stat_sink_config_module_ptr,
                          envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr snapshot_ptr) {
    g_recorder->flush_calls++;
    auto* context = static_cast<DynamicModuleStatsSinkFlushContext*>(snapshot_ptr);
    ASSERT_NE(nullptr, context);
    EXPECT_EQ(2u, context->snapshot_.counters().size());
    EXPECT_EQ(1u, context->snapshot_.gauges().size());
    EXPECT_EQ(1u, context->snapshot_.textReadouts().size());
  };

  DynamicModuleStatsSink sink(config_);
  NiceMock<Stats::MockMetricSnapshot> snapshot;

  NiceMock<Stats::MockCounter> c0, c1;
  c0.name_ = "c0";
  c0.value_ = 10;
  c1.name_ = "c1";
  c1.value_ = 20;
  snapshot.counters_.push_back({/*delta=*/5, c0});
  snapshot.counters_.push_back({/*delta=*/0, c1});

  NiceMock<Stats::MockGauge> g0;
  g0.name_ = "g0";
  g0.value_ = 42;
  snapshot.gauges_.push_back(g0);

  ConcreteMockTextReadout t0;
  t0.name_ = "t0";
  t0.value_ = "v0";
  snapshot.text_readouts_.push_back(t0);
  ON_CALL(snapshot, textReadouts()).WillByDefault(ReturnRef(snapshot.text_readouts_));

  sink.flush(snapshot, {});
  EXPECT_EQ(1, recorder.flush_calls);
  g_recorder = nullptr;
}

TEST_F(DynamicModuleStatsSinkTest, FlushReportsFixedTags) {
  CallRecorder recorder;
  g_recorder = &recorder;

  config_->on_flush_ = [](envoy_dynamic_module_type_stat_sink_config_module_ptr,
                          envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr snapshot_ptr) {
    g_recorder->flush_calls++;
    std::vector<Stats::Tag> tags;
    size_t tag_count = 0;
    ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(
        snapshot_ptr, 0, &tag_count));
    for (size_t i = 0; i < tag_count; i++) {
      char name[64];
      char value[64];
      size_t name_size = 0;
      size_t value_size = 0;
      ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag(
          snapshot_ptr, 0, i, name, sizeof(name), &name_size, value, sizeof(value), &value_size));
      tags.push_back({std::string(name, name_size), std::string(value, value_size)});
    }
    // The counter's own envoy.cluster_name tag wins over the fixed tag with the same name.
    EXPECT_EQ((std::vector<Stats::Tag>{{"zone", "a"}, {"envoy.cluster_name", "foo"}}), tags);
  };

  DynamicModuleStatsSink sink(config_);
  NiceMock<Stats::MockMetricSnapshot> snapshot;
  ON_CALL(snapshot, textReadouts()).WillByDefault(ReturnRef(snapshot.text_readouts_));
  NiceMock<Stats::MockCounter> c0;
  c0.name_ = "cluster.foo.rq_total";
  c0.setTags({{"envoy.cluster_name", "foo"}});
  snapshot.counters_.push_back({/*delta=*/1, c0});

  const Stats::TagVector fixed_tags{{"envoy.cluster_name", "fixed"}, {"zone", "a"}};
  sink.flush(snapshot, fixed_tags);
  EXPECT_EQ(1, recorder.flush_calls);
  g_recorder = nullptr;
}

// onHistogramComplete serializes the histogram name into a thread-local buffer before handing it
// to the module, so repeated calls reuse the buffer and still report the full name.
TEST_F(DynamicModuleStatsSinkTest, OnHistogramCompletePassesNameAndValue) {
  CallRecorder recorder;
  g_recorder = &recorder;

  config_->on_histogram_complete_ = [](envoy_dynamic_module_type_stat_sink_config_module_ptr,
                                       envoy_dynamic_module_type_envoy_buffer name,
                                       uint64_t value) {
    g_recorder->histogram_complete_calls++;
    g_recorder->histogram_names.emplace_back(name.ptr, name.length);
    g_recorder->histogram_values.push_back(value);
  };

  DynamicModuleStatsSink sink(config_);
  NiceMock<Stats::MockHistogram> h;
  h.name_ = "my_histogram";

  sink.onHistogramComplete(h, 123, {});
  sink.onHistogramComplete(h, 456, {});

  ASSERT_EQ(2, recorder.histogram_complete_calls);
  EXPECT_EQ("my_histogram", recorder.histogram_names[0]);
  EXPECT_EQ("my_histogram", recorder.histogram_names[1]);
  EXPECT_EQ(123u, recorder.histogram_values[0]);
  EXPECT_EQ(456u, recorder.histogram_values[1]);
  g_recorder = nullptr;
}

// The reused name buffer grows when a longer name is serialized and reports the exact length for a
// shorter name afterwards, so no stale bytes leak from a previous sample.
TEST_F(DynamicModuleStatsSinkTest, OnHistogramCompleteReusesAndGrowsNameBuffer) {
  CallRecorder recorder;
  g_recorder = &recorder;

  config_->on_histogram_complete_ = [](envoy_dynamic_module_type_stat_sink_config_module_ptr,
                                       envoy_dynamic_module_type_envoy_buffer name,
                                       uint64_t value) {
    g_recorder->histogram_complete_calls++;
    g_recorder->histogram_names.emplace_back(name.ptr, name.length);
    g_recorder->histogram_values.push_back(value);
  };

  DynamicModuleStatsSink sink(config_);
  NiceMock<Stats::MockHistogram> short_histogram;
  short_histogram.name_ = "hh";
  NiceMock<Stats::MockHistogram> long_histogram;
  long_histogram.name_ = "a_much_longer_histogram_name_than_before";

  sink.onHistogramComplete(short_histogram, 1, {});
  sink.onHistogramComplete(long_histogram, 2, {});
  sink.onHistogramComplete(short_histogram, 3, {});

  ASSERT_EQ(3, recorder.histogram_names.size());
  EXPECT_EQ("hh", recorder.histogram_names[0]);
  EXPECT_EQ("a_much_longer_histogram_name_than_before", recorder.histogram_names[1]);
  EXPECT_EQ("hh", recorder.histogram_names[2]);
  g_recorder = nullptr;
}

// A module that records a histogram from inside on_histogram_complete re-enters onHistogramComplete
// on the same thread. The nested call must not clobber the name the outer callback still reads.
TEST_F(DynamicModuleStatsSinkTest, OnHistogramCompleteReentrantCallKeepsOuterName) {
  CallRecorder recorder;
  g_recorder = &recorder;

  DynamicModuleStatsSink sink(config_);
  NiceMock<Stats::MockHistogram> outer_histogram;
  outer_histogram.name_ = "outer_histogram_name";
  NiceMock<Stats::MockHistogram> inner_histogram;
  inner_histogram.name_ = "inner";
  recorder.sink = &sink;
  recorder.reentrant_histogram = &inner_histogram;

  config_->on_histogram_complete_ = [](envoy_dynamic_module_type_stat_sink_config_module_ptr,
                                       envoy_dynamic_module_type_envoy_buffer name,
                                       uint64_t value) {
    // The outer call records a nested histogram before reading its own name back, so a shared
    // buffer would clobber the outer name here.
    if (g_recorder->reentrant_histogram != nullptr) {
      Stats::Histogram* nested = g_recorder->reentrant_histogram;
      g_recorder->reentrant_histogram = nullptr;
      g_recorder->sink->onHistogramComplete(*nested, 999, {});
    }
    g_recorder->histogram_complete_calls++;
    g_recorder->histogram_names.emplace_back(name.ptr, name.length);
    g_recorder->histogram_values.push_back(value);
  };

  sink.onHistogramComplete(outer_histogram, 123, {});

  ASSERT_EQ(2, recorder.histogram_complete_calls);
  // The nested call is recorded first, and the outer name survives it intact.
  EXPECT_EQ("inner", recorder.histogram_names[0]);
  EXPECT_EQ("outer_histogram_name", recorder.histogram_names[1]);
  EXPECT_EQ(999u, recorder.histogram_values[0]);
  EXPECT_EQ(123u, recorder.histogram_values[1]);
  g_recorder = nullptr;
}

// =============================================================================
// Gauge and scheduler config tests
// =============================================================================

// Fixture that builds a config directly so stat creation is not yet frozen, allowing gauge
// definition to be exercised the way a module does during on_stat_sink_config_new.
class DynamicModuleStatsSinkGaugeTest : public testing::Test {
public:
  DynamicModuleStatsSinkConfigSharedPtr makeConfig() {
    auto config = std::make_shared<DynamicModuleStatsSinkConfig>(
        "test_sink", "test_config", /*dynamic_module=*/nullptr, context_);
    // newDynamicModuleStatsSinkConfig does this for a config the module creates.
    config->scheduler_target_->initialize(context_.dispatcher_, config);
    return config;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
};

// Gauges defined before freezing get sequential 1-based ids and are created in the scope.
TEST_F(DynamicModuleStatsSinkGaugeTest, DefineGaugeAssignsSequentialIds) {
  auto config = makeConfig();

  size_t id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success, config->defineGauge("gauge_a", &id));
  EXPECT_EQ(1u, id);
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success, config->defineGauge("gauge_b", &id));
  EXPECT_EQ(2u, id);

  EXPECT_NE(nullptr, TestUtility::findGauge(context_.store_, "gauge_a"));
  EXPECT_NE(nullptr, TestUtility::findGauge(context_.store_, "gauge_b"));
}

// Defining a gauge after the configuration is created (and stat creation frozen) is rejected.
TEST_F(DynamicModuleStatsSinkGaugeTest, DefineGaugeAfterFrozenIsRejected) {
  auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
      Extensions::DynamicModules::testSharedObjectPath("stat_sink_no_op", "c"),
      /*do_not_close=*/false);
  ASSERT_OK(dynamic_module);
  auto config = newDynamicModuleStatsSinkConfig("test_sink", "test_config",
                                                std::move(dynamic_module.value()), context_);
  ASSERT_OK(config);

  size_t id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            config.value()->defineGauge("too_late", &id));
}

// setGauge publishes the value to the underlying scope gauge.
TEST_F(DynamicModuleStatsSinkGaugeTest, SetGaugePublishesValue) {
  auto config = makeConfig();
  size_t id = 0;
  ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            config->defineGauge("in_flight", &id));

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success, config->setGauge(id, 123));
  auto gauge = TestUtility::findGauge(context_.store_, "in_flight");
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(123u, gauge->value());
}

// An unknown gauge id (zero or out of range) is rejected.
TEST_F(DynamicModuleStatsSinkGaugeTest, SetGaugeInvalidIdIsRejected) {
  auto config = makeConfig();
  size_t id = 0;
  ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success, config->defineGauge("only", &id));

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound, config->setGauge(0, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound, config->setGauge(2, 1));
}

// defineGauge fails closed when invoked off the main thread, so a misbehaving module cannot mutate
// the gauge storage from a worker thread.
TEST_F(DynamicModuleStatsSinkGaugeTest, DefineGaugeOffMainThreadFailsClosed) {
  auto config = makeConfig();
  EXPECT_ENVOY_BUG(
      {
        std::thread t([&] {
          size_t id = 0;
          EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
                    config->defineGauge("off_thread", &id));
        });
        t.join();
      },
      "envoy_dynamic_module_callback_stat_sink_config_define_gauge must be called on the main "
      "thread");
  EXPECT_EQ(nullptr, TestUtility::findGauge(context_.store_, "off_thread"));
}

// setGauge fails closed when invoked off the main thread, leaving the gauge value untouched.
TEST_F(DynamicModuleStatsSinkGaugeTest, SetGaugeOffMainThreadFailsClosed) {
  auto config = makeConfig();
  size_t id = 0;
  ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success, config->defineGauge("g", &id));

  EXPECT_ENVOY_BUG(
      {
        std::thread t([&] {
          EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
                    config->setGauge(id, 99));
        });
        t.join();
      },
      "envoy_dynamic_module_callback_stat_sink_config_set_gauge must be called on the main thread");
  auto gauge = TestUtility::findGauge(context_.store_, "g");
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(0u, gauge->value());
}

// onScheduled is a no-op when the module does not implement the scheduled hook.
TEST_F(DynamicModuleStatsSinkGaugeTest, OnScheduledWithoutHookIsNoop) {
  auto config = makeConfig();
  ASSERT_EQ(nullptr, config->on_config_scheduled_);
  config->onScheduled(7); // Must not crash.
}

// onScheduled forwards the Envoy config pointer and the event id to the module hook, which can use
// them to publish a gauge.
TEST_F(DynamicModuleStatsSinkGaugeTest, OnScheduledInvokesHook) {
  auto config = makeConfig();
  size_t id = 0;
  ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            config->defineGauge("published", &id));

  // The hook receives the Envoy config pointer and publishes the event id as the gauge value, just
  // like a module aggregating off the main thread would.
  config->on_config_scheduled_ =
      [](envoy_dynamic_module_type_stat_sink_config_envoy_ptr config_envoy_ptr,
         envoy_dynamic_module_type_stat_sink_config_module_ptr, uint64_t event_id) {
        static_cast<DynamicModuleStatsSinkConfig*>(config_envoy_ptr)->setGauge(1, event_id);
      };
  config->onScheduled(55);

  auto gauge = TestUtility::findGauge(context_.store_, "published");
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(55u, gauge->value());
}

// commit() posts to the main thread dispatcher, and the posted callback runs the scheduled hook.
TEST_F(DynamicModuleStatsSinkGaugeTest, SchedulerCommitPostsAndRunsHook) {
  auto config = makeConfig();
  size_t id = 0;
  ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success, config->defineGauge("g", &id));
  config->on_config_scheduled_ =
      [](envoy_dynamic_module_type_stat_sink_config_envoy_ptr config_envoy_ptr,
         envoy_dynamic_module_type_stat_sink_config_module_ptr, uint64_t event_id) {
        static_cast<DynamicModuleStatsSinkConfig*>(config_envoy_ptr)->setGauge(1, event_id);
      };

  // Run the posted callback inline to model the main thread dispatching the event.
  EXPECT_CALL(context_.dispatcher_, post(_)).WillOnce([](Event::PostCb cb) { cb(); });

  DynamicModuleStatsSinkConfigScheduler scheduler(config->scheduler_target_);
  scheduler.commit(42);

  auto gauge = TestUtility::findGauge(context_.store_, "g");
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(42u, gauge->value());
}

TEST_F(DynamicModuleStatsSinkGaugeTest, SchedulerCommitAfterConfigDestroyedDoesNotPost) {
  auto config = makeConfig();
  DynamicModuleStatsSinkConfigScheduler scheduler(config->scheduler_target_);
  config.reset();

  EXPECT_CALL(context_.dispatcher_, post(_)).Times(0);
  scheduler.commit(1);
}

TEST_F(DynamicModuleStatsSinkGaugeTest, SchedulerPostedEventDoesNotKeepConfigAlive) {
  // The hook is a C function pointer, so it reaches the flag through a static.
  static bool hook_ran = false;
  hook_ran = false;

  Event::PostCb posted_cb;
  EXPECT_CALL(context_.dispatcher_, post(_)).WillOnce([&posted_cb](Event::PostCb cb) {
    posted_cb = std::move(cb);
  });

  auto config = makeConfig();
  config->on_config_scheduled_ = [](envoy_dynamic_module_type_stat_sink_config_envoy_ptr,
                                    envoy_dynamic_module_type_stat_sink_config_module_ptr,
                                    uint64_t) { hook_ran = true; };

  DynamicModuleStatsSinkConfigScheduler scheduler(config->scheduler_target_);
  scheduler.commit(99);
  ASSERT_TRUE(posted_cb);

  std::weak_ptr<DynamicModuleStatsSinkConfig> weak_config = config;
  config.reset();
  // Neither the scheduler nor the pending event holds the config.
  EXPECT_TRUE(weak_config.expired());
  posted_cb();
  EXPECT_FALSE(hook_ran);
}

TEST_F(DynamicModuleStatsSinkGaugeTest, SchedulerCommitRacesConfigDestruction) {
  absl::Mutex mutex;
  std::vector<Event::PostCb> posted;
  EXPECT_CALL(context_.dispatcher_, post(_)).WillRepeatedly([&](Event::PostCb cb) {
    absl::MutexLock lock(mutex);
    posted.push_back(std::move(cb));
  });

  auto config = makeConfig();
  std::weak_ptr<DynamicModuleStatsSinkConfig> weak_config = config;
  DynamicModuleStatsSinkConfigScheduler scheduler(config->scheduler_target_);
  std::atomic<bool> started{false};
  std::thread module_thread([&]() {
    for (uint64_t i = 0; i < 1000; ++i) {
      scheduler.commit(i);
      started.store(true);
    }
  });
  while (!started.load()) {
  }
  config.reset();
  EXPECT_TRUE(weak_config.expired());
  module_thread.join();

  // Every event posted before the config was destroyed is dropped when it runs.
  absl::MutexLock lock(mutex);
  for (Event::PostCb& cb : posted) {
    cb();
  }
}

// When a module is missing its config_new symbol, newDynamicModuleStatsSinkConfig
// must surface a clear error rather than construct a half-built config.
TEST(DynamicModuleStatsSinkConfigTest, FactoryFunctionMissingSymbol) {
  auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
      Extensions::DynamicModules::testSharedObjectPath("stat_sink_missing_config_new", "c"),
      /*do_not_close=*/false);
  ASSERT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto config_or_error = newDynamicModuleStatsSinkConfig(
      "test_sink", "test_config", std::move(dynamic_module.value()), context);
  EXPECT_THAT(config_or_error, HasStatusMessage(testing::ContainsRegex("config_new")));
}

// When on_stat_sink_config_new returns null, newDynamicModuleStatsSinkConfig
// must surface InvalidArgument rather than wrap a null pointer.
TEST(DynamicModuleStatsSinkConfigTest, FactoryFunctionModuleReturnsNull) {
  auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
      Extensions::DynamicModules::testSharedObjectPath("stat_sink_config_new_fail", "c"),
      /*do_not_close=*/false);
  ASSERT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto config_or_error = newDynamicModuleStatsSinkConfig(
      "test_sink", "test_config", std::move(dynamic_module.value()), context);
  EXPECT_THAT(config_or_error, HasStatusMessage(testing::HasSubstr(
                                   "Failed to initialize dynamic module stats sink config")));
}

} // namespace
} // namespace DynamicModules
} // namespace StatSinks
} // namespace Extensions
} // namespace Envoy

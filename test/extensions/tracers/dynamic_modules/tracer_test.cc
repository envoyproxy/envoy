#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/tracers/dynamic_modules/tracer_config.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/tracing/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::Envoy::StatusHelpers::HasStatusMessage;
using ::Envoy::StatusHelpers::IsOk;
using testing::NiceMock;
using ::testing::Not;

namespace Envoy {
namespace Extensions {
namespace Tracers {
namespace DynamicModules {
namespace {

void setTestModulesSearchPath() {
  TestEnvironment::setEnvVar(
      "ENVOY_DYNAMIC_MODULES_SEARCH_PATH",
      TestEnvironment::substitute("{{ test_rundir }}/test/extensions/dynamic_modules/test_data/c"),
      1);
}

DynamicModuleTracerConfigSharedPtr createTracerConfig(const std::string& module_name,
                                                      Stats::Scope& scope) {
  auto module =
      Envoy::Extensions::DynamicModules::newDynamicModuleByName(module_name, false, false);
  EXPECT_OK(module);
  auto config_or =
      newDynamicModuleTracerConfig("test_tracer", "", "test_ns", std::move(module.value()), scope);
  EXPECT_OK(config_or);
  return config_or.value();
}

// =============================================================================
// DynamicModuleTracerConfig tests.
// =============================================================================

class TracerConfigTest : public ::testing::Test {
public:
  TracerConfigTest() { setTestModulesSearchPath(); }
};

TEST_F(TracerConfigTest, CreateSuccess) {
  auto module =
      Envoy::Extensions::DynamicModules::newDynamicModuleByName("tracer_no_op", false, false);
  ASSERT_OK(module);

  Stats::IsolatedStoreImpl store;
  auto config = newDynamicModuleTracerConfig("test_tracer", "test_config", "test_ns",
                                             std::move(module.value()), *store.rootScope());
  ASSERT_OK(config);
  EXPECT_NE(config.value()->in_module_config_, nullptr);
  EXPECT_NE(config.value()->on_span_reserve_tags_, nullptr);
}

// A module built before reserve_tags was added still loads because the hook is now optional.
TEST_F(TracerConfigTest, CreateSuccessWithoutReserveTags) {
  auto module = Envoy::Extensions::DynamicModules::newDynamicModuleByName(
      "tracer_no_op_no_reserve_tags", false, false);
  ASSERT_OK(module);

  Stats::IsolatedStoreImpl store;
  auto config = newDynamicModuleTracerConfig("test_tracer", "", "test_ns",
                                             std::move(module.value()), *store.rootScope());
  ASSERT_OK(config);
  EXPECT_EQ(config.value()->on_span_reserve_tags_, nullptr);
}

TEST_F(TracerConfigTest, CreateFailMissingSymbol) {
  auto module = Envoy::Extensions::DynamicModules::newDynamicModuleByName("no_op", false, false);
  ASSERT_OK(module);

  Stats::IsolatedStoreImpl store;
  auto config = newDynamicModuleTracerConfig("test_tracer", "", "test_ns",
                                             std::move(module.value()), *store.rootScope());
  ASSERT_THAT(config, Not(IsOk()));
}

TEST_F(TracerConfigTest, CreateFailConfigInitReturnsNull) {
  auto module =
      Envoy::Extensions::DynamicModules::newDynamicModuleByName("tracer_config_fail", false, false);
  ASSERT_OK(module);

  Stats::IsolatedStoreImpl store;
  auto config = newDynamicModuleTracerConfig("test_tracer", "", "test_ns",
                                             std::move(module.value()), *store.rootScope());
  ASSERT_THAT(config, HasStatusMessage("Failed to initialize dynamic module tracer config"));
}

// =============================================================================
// DynamicModuleDriver tests.
// =============================================================================

class DriverTest : public ::testing::Test {
public:
  DriverTest() {
    setTestModulesSearchPath();
    config_ = createTracerConfig("tracer_no_op", *store_.rootScope());
    driver_ = std::make_shared<DynamicModuleDriver>(config_);
  }

  Stats::IsolatedStoreImpl store_;
  DynamicModuleTracerConfigSharedPtr config_;
  std::shared_ptr<DynamicModuleDriver> driver_;
  NiceMock<Tracing::MockConfig> tracing_config_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
};

TEST_F(DriverTest, StartSpanSuccess) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  EXPECT_NE(span, nullptr);
}

TEST_F(DriverTest, SpanSetOperation) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  span->setOperation("new_operation");
}

TEST_F(DriverTest, SpanSetTag) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  span->setTag("component", "proxy");
}

TEST_F(DriverTest, SpanSetTagBatch) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  span->reserveTags(2);
  span->setTag("batch.key1", "batch.value1");
  span->setTag("batch.key2", "batch.value2");
}

// A span from a module without reserve_tags treats reserveTags as a no-op instead of crashing.
TEST_F(DriverTest, SpanReserveTagsNoOpWhenHookAbsent) {
  auto config = createTracerConfig("tracer_no_op_no_reserve_tags", *store_.rootScope());
  ASSERT_EQ(config->on_span_reserve_tags_, nullptr);
  auto driver = std::make_shared<DynamicModuleDriver>(config);
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};
  auto span =
      driver->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  ASSERT_NE(span, nullptr);
  span->reserveTags(2);
}

TEST_F(DriverTest, SpanLog) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  span->log(SystemTime{}, "test_event");
}

TEST_F(DriverTest, SpanFinish) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  span->finishSpan();
}

TEST_F(DriverTest, SpanInjectContext) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  Tracing::TestTraceContextImpl outgoing_context{};
  span->injectContext(outgoing_context, Tracing::UpstreamContext{});
}

TEST_F(DriverTest, SpanSpawnChild) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  auto child = span->spawnChild(tracing_config_, "child_operation", SystemTime{});
  EXPECT_NE(child, nullptr);
}

TEST_F(DriverTest, SpanSetSampled) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  // A span defaults to exported until the sampling decision is set, then reports that decision.
  EXPECT_TRUE(span->exportedSpan());
  span->setSampled(false);
  EXPECT_FALSE(span->exportedSpan());
  span->setSampled(true);
  EXPECT_TRUE(span->exportedSpan());
}

TEST_F(DriverTest, SpanUseLocalDecision) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  EXPECT_TRUE(span->useLocalDecision());
}

TEST_F(DriverTest, SpanBaggage) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  span->setBaggage("key", "value");
  auto baggage = span->getBaggage("key");
  EXPECT_TRUE(baggage.empty());
}

TEST_F(DriverTest, SpanGetTraceId) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  auto trace_id = span->getTraceId();
  EXPECT_TRUE(trace_id.empty());
}

TEST_F(DriverTest, SpanGetSpanId) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  auto span_id = span->getSpanId();
  EXPECT_TRUE(span_id.empty());
}

// =============================================================================
// Tests using the tracer_with_values module for edge case coverage.
// =============================================================================

class DriverWithValuesTest : public ::testing::Test {
public:
  DriverWithValuesTest() {
    setTestModulesSearchPath();
    config_ = createTracerConfig("tracer_with_values", *store_.rootScope());
    driver_ = std::make_shared<DynamicModuleDriver>(config_);
  }

  Stats::IsolatedStoreImpl store_;
  DynamicModuleTracerConfigSharedPtr config_;
  std::shared_ptr<DynamicModuleDriver> driver_;
  NiceMock<Tracing::MockConfig> tracing_config_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
};

TEST_F(DriverWithValuesTest, StartSpanReturnsNullSpan) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "null_span", decision);
  EXPECT_NE(span, nullptr);
  // The returned span should be a NullSpan since the module returned nullptr.
  span->finishSpan();
}

TEST_F(DriverWithValuesTest, SpawnChildReturnsNullSpan) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  auto child = span->spawnChild(tracing_config_, "child_operation", SystemTime{});
  EXPECT_NE(child, nullptr);
  // The returned child should be a NullSpan since the module returned nullptr.
  child->finishSpan();
}

TEST_F(DriverWithValuesTest, GetBaggageReturnsValue) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  auto baggage = span->getBaggage("test_key");
  EXPECT_EQ(baggage, "test_baggage_value");
}

TEST_F(DriverWithValuesTest, GetBaggageReturnsEmptyForUnknownKey) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  auto baggage = span->getBaggage("unknown_key");
  EXPECT_TRUE(baggage.empty());
}

TEST_F(DriverWithValuesTest, GetTraceIdReturnsValue) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  auto trace_id = span->getTraceId();
  EXPECT_EQ(trace_id, "abc123trace");
}

TEST_F(DriverWithValuesTest, GetSpanIdReturnsValue) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  auto span_id = span->getSpanId();
  EXPECT_EQ(span_id, "def456span");
}

TEST_F(DriverTest, AllTraceReasons) {
  Tracing::TestTraceContextImpl trace_context{};

  const std::vector<Tracing::Reason> reasons = {
      Tracing::Reason::NotTraceable, Tracing::Reason::HealthCheck, Tracing::Reason::Sampling,
      Tracing::Reason::ServiceForced, Tracing::Reason::ClientForced};

  for (auto reason : reasons) {
    Tracing::Decision decision{reason, true};
    auto span = driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation",
                                   decision);
    EXPECT_NE(span, nullptr);
  }
}

// =============================================================================
// Drives each SDK's integration-test module through the Driver/Span API.
// =============================================================================

class DriverWithSdkTest : public Envoy::Extensions::DynamicModules::DynamicModuleTestLanguages {
public:
  void SetUp() override {
    auto module = Envoy::Extensions::DynamicModules::newDynamicModule(
        Envoy::Extensions::DynamicModules::testSharedObjectPath("tracer_integration_test",
                                                                GetParam()),
        false);
    ASSERT_OK(module);
    auto config_or = newDynamicModuleTracerConfig("test_tracer", "", "test_ns",
                                                  std::move(module.value()), *store_.rootScope());
    ASSERT_OK(config_or);
    config_ = config_or.value();
    driver_ = std::make_shared<DynamicModuleDriver>(config_);
  }

  Stats::IsolatedStoreImpl store_;
  DynamicModuleTracerConfigSharedPtr config_;
  std::shared_ptr<DynamicModuleDriver> driver_;
  NiceMock<Tracing::MockConfig> tracing_config_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
};

auto DriverWithSdkTestValues = testing::Values("rust", "go");

INSTANTIATE_TEST_SUITE_P(
    Languages, DriverWithSdkTest, DriverWithSdkTestValues,
    Envoy::Extensions::DynamicModules::DynamicModuleTestLanguages::languageParamToTestName);

TEST_P(DriverWithSdkTest, CreateFailUnknownTracerName) {
  auto module = Envoy::Extensions::DynamicModules::newDynamicModule(
      Envoy::Extensions::DynamicModules::testSharedObjectPath("tracer_integration_test",
                                                              GetParam()),
      false);
  ASSERT_OK(module);
  auto config = newDynamicModuleTracerConfig("unknown_tracer", "", "test_ns",
                                             std::move(module.value()), *store_.rootScope());
  ASSERT_THAT(config, HasStatusMessage("Failed to initialize dynamic module tracer config"));
}

TEST_P(DriverWithSdkTest, StartSpanReturnsNullSpan) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "null_span", decision);
  ASSERT_NE(span, nullptr);
  // The module returned no span, so the host falls back to a NullSpan.
  EXPECT_EQ(dynamic_cast<DynamicModuleSpan*>(span.get()), nullptr);
  span->finishSpan();
}

TEST_P(DriverWithSdkTest, SpawnChildReturnsNullSpan) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  ASSERT_NE(span, nullptr);
  ASSERT_NE(dynamic_cast<DynamicModuleSpan*>(span.get()), nullptr);

  auto child = span->spawnChild(tracing_config_, "null_span", SystemTime{});
  ASSERT_NE(child, nullptr);
  // The module returned no child, so the host falls back to a NullSpan.
  EXPECT_EQ(dynamic_cast<DynamicModuleSpan*>(child.get()), nullptr);
  child->finishSpan();
}

TEST_P(DriverWithSdkTest, StartSpanIncrementsSpansStartedCounter) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  EXPECT_NE(span, nullptr);

  auto counter = TestUtility::findCounter(store_, "test_ns.spans_started");
  ASSERT_NE(counter, nullptr);
  EXPECT_EQ(counter->value(), 1);
}

TEST_P(DriverWithSdkTest, StartSpanRecordsReasonForEveryReason) {
  Tracing::TestTraceContextImpl trace_context{};
  const std::vector<std::pair<Tracing::Reason, std::string>> reasons = {
      {Tracing::Reason::NotTraceable, "NotTraceable"},
      {Tracing::Reason::HealthCheck, "HealthCheck"},
      {Tracing::Reason::Sampling, "Sampling"},
      {Tracing::Reason::ServiceForced, "ServiceForced"},
      {Tracing::Reason::ClientForced, "ClientForced"},
  };
  for (const auto& [reason, expected] : reasons) {
    Tracing::Decision decision{reason, true};
    auto span = driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation",
                                   decision);
    ASSERT_NE(span, nullptr);
    EXPECT_EQ(span->getBaggage("reason"), expected);
  }
}

TEST_P(DriverWithSdkTest, StartSpanRecordsUntraced) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, false};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  ASSERT_NE(span, nullptr);
  EXPECT_EQ(span->getBaggage("traced"), "false");
}

TEST_P(DriverWithSdkTest, StartSpanRecordsTraced) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  ASSERT_NE(span, nullptr);
  EXPECT_EQ(span->getBaggage("traced"), "true");
}

TEST_P(DriverWithSdkTest, StartSpanRecordsOperationName) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span = driver_->startSpan(tracing_config_, trace_context, stream_info_, "operation_abc123",
                                 decision);
  ASSERT_NE(span, nullptr);
  EXPECT_EQ(span->getBaggage("operation_name"), "operation_abc123");
}

TEST_P(DriverWithSdkTest, StartSpanRecordsIncomingHeader) {
  Tracing::TestTraceContextImpl trace_context{{"x-test-header", "test-value"}};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  ASSERT_NE(span, nullptr);
  EXPECT_EQ(span->getBaggage("x-test-header"), "test-value");
}

TEST_P(DriverWithSdkTest, SpanSetOperationRecordsOperation) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  ASSERT_NE(span, nullptr);
  span->setOperation("new_operation");
  EXPECT_EQ(span->getBaggage("operation"), "new_operation");
}

TEST_P(DriverWithSdkTest, SpanSpawnChildIncrementsChildrenSpawnedCounter) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  auto child = span->spawnChild(tracing_config_, "child_operation", SystemTime{});
  ASSERT_NE(child, nullptr);

  auto counter = TestUtility::findCounter(store_, "test_ns.children_spawned");
  ASSERT_NE(counter, nullptr);
  EXPECT_EQ(counter->value(), 1);
}

TEST_P(DriverWithSdkTest, SpanSetTagIncrementsTagsSetCounter) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  span->setTag("component", "proxy");
  span->setTag("http.status_code", "200");

  auto counter = TestUtility::findCounter(store_, "test_ns.tags_set");
  ASSERT_NE(counter, nullptr);
  EXPECT_EQ(counter->value(), 2);
}

TEST_P(DriverWithSdkTest, SpanSetTagRecordsKeyAndValue) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  ASSERT_NE(span, nullptr);
  span->setTag("component", "proxy");
  EXPECT_EQ(span->getBaggage("component"), "proxy");
  span->setTag(Tracing::WellKnownTagName::HttpStatusCode, "200");
  EXPECT_EQ(span->getBaggage("http.status_code"), "200");
}

TEST_P(DriverWithSdkTest, SpanReserveTagsRecordsSize) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  ASSERT_NE(span, nullptr);
  span->reserveTags(2);
  EXPECT_EQ(span->getBaggage("size"), "2");
}

TEST_P(DriverWithSdkTest, SpanLogRecordsTimestampAndEvent) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  ASSERT_NE(span, nullptr);

  span->log(SystemTime(std::chrono::seconds(5)), "test_event");
  EXPECT_EQ(span->getBaggage("timestamp_ns"), "5000000000");
  EXPECT_EQ(span->getBaggage("event"), "test_event");
}

TEST_P(DriverWithSdkTest, SpanFinishIncrementsSpansFinishedCounter) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  span->finishSpan();

  auto counter = TestUtility::findCounter(store_, "test_ns.spans_finished");
  ASSERT_NE(counter, nullptr);
  EXPECT_EQ(counter->value(), 1);
}

TEST_P(DriverWithSdkTest, SpanBaggageRoundTrips) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  span->setBaggage("key", "value");
  EXPECT_EQ(span->getBaggage("key"), "value");
  EXPECT_TRUE(span->getBaggage("unset_key").empty());

  // Ensures setBaggage wasn't routed to the tag hook instead, since the fixture writes both to
  // one map.
  auto counter = TestUtility::findCounter(store_, "test_ns.tags_set");
  ASSERT_NE(counter, nullptr);
  EXPECT_EQ(counter->value(), 0);
}

TEST_P(DriverWithSdkTest, SpanGetTraceIdAndSpanIdAreUniquePerSpan) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  EXPECT_EQ(span->getTraceId(), "trace-0");
  EXPECT_EQ(span->getSpanId(), "span-0");

  auto other_span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  EXPECT_NE(other_span->getTraceId(), span->getTraceId());
  EXPECT_NE(other_span->getSpanId(), span->getSpanId());
}

TEST_P(DriverWithSdkTest, SpawnChildSharesTraceIdAndGetsNewSpanId) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  auto child = span->spawnChild(tracing_config_, "child_operation", SystemTime{});

  ASSERT_NE(child, nullptr);
  EXPECT_EQ(child->getTraceId(), "trace-0");
  EXPECT_NE(child->getSpanId(), span->getSpanId());
}

TEST_P(DriverWithSdkTest, SpawnChildRecordsNameAndStartTime) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  auto child =
      span->spawnChild(tracing_config_, "child_operation", SystemTime(std::chrono::seconds(5)));

  ASSERT_NE(child, nullptr);
  EXPECT_EQ(child->getBaggage("name"), "child_operation");
  EXPECT_EQ(child->getBaggage("start_time_ns"), "5000000000");
}

TEST_P(DriverWithSdkTest, SpanSetSampledRecordsSampled) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  ASSERT_NE(span, nullptr);
  span->setSampled(false);
  EXPECT_EQ(span->getBaggage("sampled"), "false");
  span->setSampled(true);
  EXPECT_EQ(span->getBaggage("sampled"), "true");
}

TEST_P(DriverWithSdkTest, SpanUseLocalDecisionIsFalse) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);

  // NullSpan::useLocalDecision() also returns false, so the cast below rules out a NullSpan
  // fallback before the assertion after it trusts the result.
  ASSERT_NE(dynamic_cast<DynamicModuleSpan*>(span.get()), nullptr);
  EXPECT_FALSE(span->useLocalDecision());
}

TEST_P(DriverWithSdkTest, SpanInjectContextWritesToOutgoingContext) {
  Tracing::TestTraceContextImpl trace_context{};
  Tracing::Decision decision{Tracing::Reason::Sampling, true};

  auto span =
      driver_->startSpan(tracing_config_, trace_context, stream_info_, "test_operation", decision);
  Tracing::TestTraceContextImpl outgoing_context{};
  span->injectContext(outgoing_context, Tracing::UpstreamContext{});

  auto value = outgoing_context.get("x-test-trace-id");
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(*value, "trace-0");
}

} // namespace
} // namespace DynamicModules
} // namespace Tracers
} // namespace Extensions
} // namespace Envoy

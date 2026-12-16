#include <string>
#include <thread>

#include "source/common/stats/histogram_impl.h"
#include "source/common/stats/thread_local_store.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/stat_sinks/dynamic_modules/flush_context.h"
#include "source/extensions/stat_sinks/dynamic_modules/sink_config.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/extensions/dynamic_modules/stat_sink/test_util.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "circllhist.h"
#include "gmock/gmock.h"

namespace Envoy {
namespace Extensions {
namespace StatSinks {
namespace DynamicModules {
namespace {

using testing::_;
using testing::NiceMock;
using testing::ReturnRef;

// Exercises the C ABI snapshot callbacks the module uses to read counters, gauges, and text
// readouts through the per-flush snapshot handle. Names and values are decoded straight into
// module-provided buffers, so the tests pass their own buffers and read back the reported size.
class DynamicModuleStatsSinkAbiTest : public testing::Test {
public:
  void SetUp() override {
    ON_CALL(snapshot_, textReadouts()).WillByDefault(ReturnRef(snapshot_.text_readouts_));
  }

  // Returns the bytes actually written into a module buffer, clamped to its capacity so a
  // truncated result is observable.
  static std::string written(const char* buffer, size_t size, size_t capacity) {
    return std::string(buffer, std::min(size, capacity));
  }

  // The snapshot callbacks take the opaque per-flush handle, so wrap the mock snapshot in a flush
  // context and pass its address.
  envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr snapshotHandle() { return &context_; }

  NiceMock<Stats::MockMetricSnapshot> snapshot_;
  Stats::TagVector fixed_tags_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  DynamicModuleStatsSinkFlushContext context_{snapshot_, fixed_tags_, dispatcher_};

  NiceMock<Stats::MockCounter> c0_, c1_, c2_;
  NiceMock<Stats::MockGauge> g0_, g1_;
  ConcreteMockTextReadout t0_, t1_;
};

// =============================================================================
// Counter callbacks
// =============================================================================

TEST_F(DynamicModuleStatsSinkAbiTest, GetCounterCountEmpty) {
  EXPECT_EQ(0u,
            envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_count(snapshotHandle()));
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetCounterCount) {
  c0_.name_ = "requests_total";
  c0_.value_ = 10;
  c1_.name_ = "errors_total";
  c1_.value_ = 2;
  snapshot_.counters_.push_back({/*delta=*/5, c0_});
  snapshot_.counters_.push_back({/*delta=*/1, c1_});

  EXPECT_EQ(2u,
            envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_count(snapshotHandle()));
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetCounterValid) {
  c0_.name_ = "requests_total";
  c0_.value_ = 100;
  snapshot_.counters_.push_back({/*delta=*/7, c0_});

  char name_buffer[256];
  size_t name_size = 0;
  uint64_t value_out = 0;
  uint64_t delta_out = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter(
      snapshotHandle(), 0, name_buffer, sizeof(name_buffer), &name_size, &value_out, &delta_out));
  EXPECT_EQ("requests_total", written(name_buffer, name_size, sizeof(name_buffer)));
  EXPECT_EQ(100u, value_out);
  EXPECT_EQ(7u, delta_out);
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetCounterIndexMany) {
  c0_.name_ = "a";
  c0_.value_ = 1;
  c1_.name_ = "b";
  c1_.value_ = 2;
  c2_.name_ = "c";
  c2_.value_ = 3;
  snapshot_.counters_.push_back({10, c0_});
  snapshot_.counters_.push_back({20, c1_});
  snapshot_.counters_.push_back({30, c2_});

  struct Expected {
    const char* name;
    uint64_t value;
    uint64_t delta;
  } expected[] = {{"a", 1, 10}, {"b", 2, 20}, {"c", 3, 30}};

  for (size_t i = 0; i < 3; i++) {
    char name_buffer[256];
    size_t name_size = 0;
    uint64_t value_out = 0;
    uint64_t delta_out = 0;
    ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter(
        snapshotHandle(), i, name_buffer, sizeof(name_buffer), &name_size, &value_out, &delta_out));
    EXPECT_EQ(expected[i].name, written(name_buffer, name_size, sizeof(name_buffer)));
    EXPECT_EQ(expected[i].value, value_out);
    EXPECT_EQ(expected[i].delta, delta_out);
  }
}

// A buffer smaller than the name receives a truncated prefix, but name_size reports the full
// length so the module can retry with a large enough buffer.
TEST_F(DynamicModuleStatsSinkAbiTest, GetCounterNameTruncatedThenRetry) {
  c0_.name_ = "requests_total"; // 14 bytes.
  c0_.value_ = 1;
  snapshot_.counters_.push_back({/*delta=*/2, c0_});

  char small[5];
  size_t name_size = 0;
  uint64_t value_out = 0;
  uint64_t delta_out = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter(
      snapshotHandle(), 0, small, sizeof(small), &name_size, &value_out, &delta_out));
  EXPECT_EQ(14u, name_size);
  EXPECT_EQ("reque", written(small, name_size, sizeof(small)));
  EXPECT_EQ(1u, value_out);
  EXPECT_EQ(2u, delta_out);

  std::string retry(name_size, '\0');
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter(
      snapshotHandle(), 0, retry.data(), retry.size(), &name_size, &value_out, &delta_out));
  EXPECT_EQ(14u, name_size);
  EXPECT_EQ("requests_total", written(retry.data(), name_size, retry.size()));
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetCounterOutOfRange) {
  c0_.name_ = "only";
  c0_.value_ = 1;
  snapshot_.counters_.push_back({1, c0_});

  // The ABI contract is that no outputs are written when the index is out of range, so seed the
  // outputs (including the first buffer byte) with sentinels and verify they survive the false
  // return.
  char name_buffer[256] = {'Z'};
  size_t name_size = 12345;
  uint64_t value_out = 999;
  uint64_t delta_out = 888;
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter(
      snapshotHandle(), 1, name_buffer, sizeof(name_buffer), &name_size, &value_out, &delta_out));
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter(
      snapshotHandle(), 42, name_buffer, sizeof(name_buffer), &name_size, &value_out, &delta_out));
  EXPECT_EQ(12345u, name_size);
  EXPECT_EQ(999u, value_out);
  EXPECT_EQ(888u, delta_out);
  EXPECT_EQ('Z', name_buffer[0]);
}

// =============================================================================
// Tag callbacks
// =============================================================================

TEST_F(DynamicModuleStatsSinkAbiTest, GetHistogramTagExtractedNameAndTags) {
  NiceMock<Stats::MockParentHistogram> h0, h1;
  Stats::MockParentHistogram* histograms[] = {&h0, &h1};
  const std::string prefixes[] = {"ingress_http", "egress_http"};
  for (size_t i = 0; i < 2; ++i) {
    auto& histogram = *histograms[i];
    histogram.name_ = "http." + prefixes[i] + ".downstream_rq_time";
    histogram.setTagExtractedName("http.downstream_rq_time");
    // Include a fixed/custom tag that cannot be recovered from the raw name.
    histogram.setTags({{"envoy.http_conn_manager_prefix", prefixes[i]}, {"region", "us-east-4"}});
    snapshot_.histograms_.push_back(histogram);
    // The new callbacks must only read metadata, never statistics or samples.
    EXPECT_CALL(histogram, intervalStatistics()).Times(0);
    EXPECT_CALL(histogram, cumulativeStatistics()).Times(0);
    EXPECT_CALL(histogram, recordValue(_)).Times(0);
  }

  for (size_t i = 0; i < 2; ++i) {
    char name_buffer[256];
    size_t name_size = 0;
    ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_extracted_name(
        snapshotHandle(), i, name_buffer, sizeof(name_buffer), &name_size));
    EXPECT_EQ("http.downstream_rq_time", written(name_buffer, name_size, sizeof(name_buffer)));

    size_t tag_count = 0;
    ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_count(
        snapshotHandle(), i, &tag_count));
    ASSERT_EQ(2u, tag_count);
    const Stats::TagVector expected = {{"envoy.http_conn_manager_prefix", prefixes[i]},
                                       {"region", "us-east-4"}};
    for (size_t t = 0; t < tag_count; ++t) {
      char value_buffer[256];
      size_t value_size = 0;
      ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag(
          snapshotHandle(), i, t, name_buffer, sizeof(name_buffer), &name_size, value_buffer,
          sizeof(value_buffer), &value_size));
      EXPECT_EQ(expected[t].name_, written(name_buffer, name_size, sizeof(name_buffer)));
      EXPECT_EQ(expected[t].value_, written(value_buffer, value_size, sizeof(value_buffer)));
    }
  }
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetHistogramTagCountZero) {
  NiceMock<Stats::MockParentHistogram> histogram;
  histogram.name_ = "server.initialization_time_ms";
  histogram.setTagExtractedName(histogram.name());
  snapshot_.histograms_.push_back(histogram);

  size_t tag_count = 12345;
  ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_count(
      snapshotHandle(), 0, &tag_count));
  EXPECT_EQ(0u, tag_count);

  char name_buffer[64];
  size_t name_size = 0;
  ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_extracted_name(
      snapshotHandle(), 0, name_buffer, sizeof(name_buffer), &name_size));
  EXPECT_EQ(histogram.name(), written(name_buffer, name_size, sizeof(name_buffer)));

  char value_buffer[64];
  size_t value_size = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag(
      snapshotHandle(), 0, 0, name_buffer, sizeof(name_buffer), &name_size, value_buffer,
      sizeof(value_buffer), &value_size));
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetHistogramTagOutOfRange) {
  char name_buffer[16] = {'N'};
  char value_buffer[16] = {'V'};
  size_t name_size = 12345;
  size_t value_size = 6789;
  size_t tag_count = 42;
  auto check_invalid_histogram = [&](size_t index) {
    EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_extracted_name(
        snapshotHandle(), index, name_buffer, sizeof(name_buffer), &name_size));
    EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_count(
        snapshotHandle(), index, &tag_count));
    EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag(
        snapshotHandle(), index, 0, name_buffer, sizeof(name_buffer), &name_size, value_buffer,
        sizeof(value_buffer), &value_size));
  };
  check_invalid_histogram(0); // Empty snapshot.

  NiceMock<Stats::MockParentHistogram> histogram;
  histogram.setTags({{"envoy.cluster_name", "foo"}});
  snapshot_.histograms_.push_back(histogram);
  check_invalid_histogram(1);
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag(
      snapshotHandle(), 0, 1, name_buffer, sizeof(name_buffer), &name_size, value_buffer,
      sizeof(value_buffer), &value_size));
  EXPECT_EQ(12345u, name_size);
  EXPECT_EQ(6789u, value_size);
  EXPECT_EQ(42u, tag_count);
  EXPECT_EQ('N', name_buffer[0]);
  EXPECT_EQ('V', value_buffer[0]);
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetHistogramTagExtractedNameTruncatedThenRetry) {
  NiceMock<Stats::MockParentHistogram> histogram;
  histogram.setTagExtractedName("http.downstream_rq_time");
  snapshot_.histograms_.push_back(histogram);

  size_t name_size = 0;
  ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_extracted_name(
      snapshotHandle(), 0, nullptr, 0, &name_size));
  EXPECT_EQ(std::string("http.downstream_rq_time").size(), name_size);

  char small[5] = {'Z', 'Z', 'Z', 'Z', 'Z'};
  ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_extracted_name(
      snapshotHandle(), 0, small, 4, &name_size));
  EXPECT_EQ("http", written(small, name_size, 4));
  EXPECT_EQ('Z', small[4]); // No terminator or write beyond the supplied capacity.

  std::string retry(name_size, '\0');
  ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_extracted_name(
      snapshotHandle(), 0, retry.data(), retry.size(), &name_size));
  EXPECT_EQ("http.downstream_rq_time", retry);
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetHistogramTagTruncatedThenRetry) {
  NiceMock<Stats::MockParentHistogram> histogram;
  const std::string tag_name = "custom.tag";
  const std::string tag_value = std::string(300, 'x') + "\"\\\n";
  histogram.setTags({{tag_name, tag_value}});
  snapshot_.histograms_.push_back(histogram);

  size_t name_size = 0;
  size_t value_size = 0;
  ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag(
      snapshotHandle(), 0, 0, nullptr, 0, &name_size, nullptr, 0, &value_size));
  EXPECT_EQ(tag_name.size(), name_size);
  EXPECT_EQ(tag_value.size(), value_size);

  char name_small[4];
  char value_small[3];
  ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag(
      snapshotHandle(), 0, 0, name_small, sizeof(name_small), &name_size, value_small,
      sizeof(value_small), &value_size));
  EXPECT_EQ("cust", written(name_small, name_size, sizeof(name_small)));
  EXPECT_EQ("xxx", written(value_small, value_size, sizeof(value_small)));

  std::string name_retry(name_size, '\0');
  std::string value_retry(value_size, '\0');
  ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag(
      snapshotHandle(), 0, 0, name_retry.data(), name_retry.size(), &name_size, value_retry.data(),
      value_retry.size(), &value_size));
  EXPECT_EQ(tag_name, name_retry);   // Keys are not sanitized by the ABI.
  EXPECT_EQ(tag_value, value_retry); // Values are not escaped by the ABI.
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetCounterTagExtractedNameAndTags) {
  c0_.name_ = "cluster.foo.rq_total";
  c0_.setTagExtractedName("cluster.rq_total");
  c0_.setTags({{"envoy.cluster_name", "foo"}, {"envoy.response_code", "200"}});
  snapshot_.counters_.push_back({/*delta=*/1, c0_});

  char name_buffer[256];
  size_t name_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_extracted_name(
      snapshotHandle(), 0, name_buffer, sizeof(name_buffer), &name_size));
  EXPECT_EQ("cluster.rq_total", written(name_buffer, name_size, sizeof(name_buffer)));

  size_t tag_count = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(
      snapshotHandle(), 0, &tag_count));
  EXPECT_EQ(2u, tag_count);

  struct Expected {
    const char* name;
    const char* value;
  } expected[] = {{"envoy.cluster_name", "foo"}, {"envoy.response_code", "200"}};
  for (size_t i = 0; i < 2; i++) {
    char tag_name[256];
    char tag_value[256];
    size_t tag_name_size = 0;
    size_t tag_value_size = 0;
    ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag(
        snapshotHandle(), 0, i, tag_name, sizeof(tag_name), &tag_name_size, tag_value,
        sizeof(tag_value), &tag_value_size));
    EXPECT_EQ(expected[i].name, written(tag_name, tag_name_size, sizeof(tag_name)));
    EXPECT_EQ(expected[i].value, written(tag_value, tag_value_size, sizeof(tag_value)));
  }
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetCounterTagsIncludeFixedTags) {
  fixed_tags_ = {{"envoy.cluster_name", "fixed"}, {"zone", "a"}};
  context_.fixed_tags_ = fixed_tags_;
  c0_.name_ = "cluster.foo.rq_total";
  c0_.setTags({{"envoy.cluster_name", "foo"}});
  snapshot_.counters_.push_back({/*delta=*/1, c0_});

  size_t tag_count = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(
      snapshotHandle(), 0, &tag_count));
  EXPECT_EQ(2u, tag_count);

  // The counter's own envoy.cluster_name tag wins over the fixed tag with the same name.
  struct Expected {
    const char* name;
    const char* value;
  } expected[] = {{"zone", "a"}, {"envoy.cluster_name", "foo"}};
  for (size_t i = 0; i < 2; i++) {
    char tag_name[256];
    char tag_value[256];
    size_t tag_name_size = 0;
    size_t tag_value_size = 0;
    ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag(
        snapshotHandle(), 0, i, tag_name, sizeof(tag_name), &tag_name_size, tag_value,
        sizeof(tag_value), &tag_value_size));
    EXPECT_EQ(expected[i].name, written(tag_name, tag_name_size, sizeof(tag_name)));
    EXPECT_EQ(expected[i].value, written(tag_value, tag_value_size, sizeof(tag_value)));
  }
}

TEST_F(DynamicModuleStatsSinkAbiTest, FixedTagMatchCachedPerTagName) {
  fixed_tags_ = {{"envoy.cluster_name", "fixed"}, {"zone", "a"}};
  context_.fixed_tags_ = fixed_tags_;
  c0_.name_ = "cluster.foo.rq_total";
  c0_.setTags({{"envoy.cluster_name", "foo"}, {"envoy.response_code", "200"}});
  c1_.name_ = "cluster.bar.rq_total";
  c1_.setTags({{"envoy.cluster_name", "bar"}});
  c2_.name_ = "rq_total";
  snapshot_.counters_.push_back({/*delta=*/1, c0_});
  snapshot_.counters_.push_back({/*delta=*/1, c1_});
  snapshot_.counters_.push_back({/*delta=*/1, c2_});

  size_t tag_count = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(
      snapshotHandle(), 0, &tag_count));
  EXPECT_EQ(3u, tag_count);
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(
      snapshotHandle(), 1, &tag_count));
  EXPECT_EQ(2u, tag_count);
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(
      snapshotHandle(), 2, &tag_count));
  EXPECT_EQ(2u, tag_count);

  // Each distinct own tag name is resolved once for the snapshot.
  ASSERT_EQ(2u, context_.tag_name_to_fixed_index_.size());
  for (const auto& [name, index] : context_.tag_name_to_fixed_index_) {
    if (c0_.constSymbolTable().toString(name) == "envoy.cluster_name") {
      EXPECT_EQ(0u, index);
    } else {
      EXPECT_EQ(DynamicModuleStatsSinkFlushContext::kNoFixedTagMatch, index);
    }
  }

  // The second counter's own envoy.cluster_name tag still overrides the fixed one.
  char tag_name[256];
  char tag_value[256];
  size_t tag_name_size = 0;
  size_t tag_value_size = 0;
  ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag(
      snapshotHandle(), 1, 0, tag_name, sizeof(tag_name), &tag_name_size, tag_value,
      sizeof(tag_value), &tag_value_size));
  EXPECT_EQ("zone", written(tag_name, tag_name_size, sizeof(tag_name)));
  EXPECT_EQ("a", written(tag_value, tag_value_size, sizeof(tag_value)));
}

// A counter with no tags reports zero and no tag is readable.
TEST_F(DynamicModuleStatsSinkAbiTest, GetCounterTagCountZero) {
  c0_.name_ = "no_tags";
  snapshot_.counters_.push_back({/*delta=*/1, c0_});

  size_t tag_count = 12345;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(
      snapshotHandle(), 0, &tag_count));
  EXPECT_EQ(0u, tag_count);

  char name_buffer[16];
  char value_buffer[16];
  size_t name_size = 0;
  size_t value_size = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag(
      snapshotHandle(), 0, 0, name_buffer, sizeof(name_buffer), &name_size, value_buffer,
      sizeof(value_buffer), &value_size));
}

// Out-of-range metric and tag indices return false without writing outputs.
TEST_F(DynamicModuleStatsSinkAbiTest, GetCounterTagOutOfRange) {
  c0_.name_ = "cluster.foo.rq_total";
  c0_.setTags({{"envoy.cluster_name", "foo"}});
  snapshot_.counters_.push_back({/*delta=*/1, c0_});

  char name_buffer[256] = {'Z'};
  char value_buffer[256] = {'Z'};
  size_t name_size = 12345;
  size_t value_size = 6789;
  // Tag index past the end.
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag(
      snapshotHandle(), 0, 1, name_buffer, sizeof(name_buffer), &name_size, value_buffer,
      sizeof(value_buffer), &value_size));
  // Metric index past the end.
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag(
      snapshotHandle(), 5, 0, name_buffer, sizeof(name_buffer), &name_size, value_buffer,
      sizeof(value_buffer), &value_size));
  size_t tag_count = 42;
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(
      snapshotHandle(), 5, &tag_count));
  EXPECT_EQ(12345u, name_size);
  EXPECT_EQ(6789u, value_size);
  EXPECT_EQ(42u, tag_count);
  EXPECT_EQ('Z', name_buffer[0]);
}

// Reading a second metric and then returning to the first must not serve stale cached tags. This
// exercises the per-flush tag cache invalidating when the metric changes.
TEST_F(DynamicModuleStatsSinkAbiTest, GetCounterTagCachesPerMetric) {
  c0_.name_ = "cluster.foo.rq_total";
  c0_.setTags({{"envoy.cluster_name", "foo"}});
  c1_.name_ = "cluster.bar.rq_total";
  c1_.setTags({{"envoy.cluster_name", "bar"}, {"envoy.response_code", "200"}});
  snapshot_.counters_.push_back({/*delta=*/1, c0_});
  snapshot_.counters_.push_back({/*delta=*/1, c1_});

  auto read_tag = [&](size_t index, size_t tag_index, std::string& name, std::string& value) {
    char tag_name[256];
    char tag_value[256];
    size_t tag_name_size = 0;
    size_t tag_value_size = 0;
    bool ok = envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag(
        snapshotHandle(), index, tag_index, tag_name, sizeof(tag_name), &tag_name_size, tag_value,
        sizeof(tag_value), &tag_value_size);
    name = written(tag_name, tag_name_size, sizeof(tag_name));
    value = written(tag_value, tag_value_size, sizeof(tag_value));
    return ok;
  };

  // Read the first metric, then the second, then the first again so the cache switches metrics
  // between reads and must refill each time.
  std::string name;
  std::string value;
  ASSERT_TRUE(read_tag(0, 0, name, value));
  EXPECT_EQ("envoy.cluster_name", name);
  EXPECT_EQ("foo", value);

  ASSERT_TRUE(read_tag(1, 1, name, value));
  EXPECT_EQ("envoy.response_code", name);
  EXPECT_EQ("200", value);

  ASSERT_TRUE(read_tag(0, 0, name, value));
  EXPECT_EQ("envoy.cluster_name", name);
  EXPECT_EQ("foo", value);

  // The counts must track the active metric rather than a stale cached one.
  size_t tag_count = 0;
  ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(
      snapshotHandle(), 1, &tag_count));
  EXPECT_EQ(2u, tag_count);
  ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(
      snapshotHandle(), 0, &tag_count));
  EXPECT_EQ(1u, tag_count);
}

// Gauge and text-readout tag callbacks share the counter code path; a gauge spot check confirms
// the wiring reaches the right snapshot collection.
TEST_F(DynamicModuleStatsSinkAbiTest, GetGaugeTagExtractedNameAndTags) {
  g0_.name_ = "cluster.bar.cx_active";
  g0_.setTagExtractedName("cluster.cx_active");
  g0_.setTags({{"envoy.cluster_name", "bar"}});
  snapshot_.gauges_.push_back(g0_);

  char name_buffer[256];
  size_t name_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_tag_extracted_name(
      snapshotHandle(), 0, name_buffer, sizeof(name_buffer), &name_size));
  EXPECT_EQ("cluster.cx_active", written(name_buffer, name_size, sizeof(name_buffer)));

  size_t tag_count = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_tag_count(snapshotHandle(),
                                                                                   0, &tag_count));
  EXPECT_EQ(1u, tag_count);

  char tag_name[256];
  char tag_value[256];
  size_t tag_name_size = 0;
  size_t tag_value_size = 0;
  ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_tag(
      snapshotHandle(), 0, 0, tag_name, sizeof(tag_name), &tag_name_size, tag_value,
      sizeof(tag_value), &tag_value_size));
  EXPECT_EQ("envoy.cluster_name", written(tag_name, tag_name_size, sizeof(tag_name)));
  EXPECT_EQ("bar", written(tag_value, tag_value_size, sizeof(tag_value)));
}

// The text-readout tag callbacks reach the third snapshot collection; a spot check confirms the
// wiring, mirroring the gauge check above.
TEST_F(DynamicModuleStatsSinkAbiTest, GetTextReadoutTagExtractedNameAndTags) {
  t0_.name_ = "control_plane.foo.identifier";
  t0_.setTagExtractedName("control_plane.identifier");
  t0_.setTags({{"envoy.control_plane", "foo"}});
  snapshot_.text_readouts_.push_back(t0_);

  char name_buffer[256];
  size_t name_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_tag_extracted_name(
      snapshotHandle(), 0, name_buffer, sizeof(name_buffer), &name_size));
  EXPECT_EQ("control_plane.identifier", written(name_buffer, name_size, sizeof(name_buffer)));

  size_t tag_count = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_tag_count(
      snapshotHandle(), 0, &tag_count));
  EXPECT_EQ(1u, tag_count);

  char tag_name[256];
  char tag_value[256];
  size_t tag_name_size = 0;
  size_t tag_value_size = 0;
  ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_tag(
      snapshotHandle(), 0, 0, tag_name, sizeof(tag_name), &tag_name_size, tag_value,
      sizeof(tag_value), &tag_value_size));
  EXPECT_EQ("envoy.control_plane", written(tag_name, tag_name_size, sizeof(tag_name)));
  EXPECT_EQ("foo", written(tag_value, tag_value_size, sizeof(tag_value)));
}

// =============================================================================
// Gauge callbacks
// =============================================================================

TEST_F(DynamicModuleStatsSinkAbiTest, GetGaugeCountEmpty) {
  EXPECT_EQ(0u, envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_count(snapshotHandle()));
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetGaugeCount) {
  g0_.name_ = "in_flight";
  g0_.value_ = 3;
  g1_.name_ = "memory_bytes";
  g1_.value_ = 12345;
  snapshot_.gauges_.push_back(g0_);
  snapshot_.gauges_.push_back(g1_);

  EXPECT_EQ(2u, envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_count(snapshotHandle()));
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetGaugeValid) {
  g0_.name_ = "in_flight";
  g0_.value_ = 7;
  snapshot_.gauges_.push_back(g0_);

  char name_buffer[256];
  size_t name_size = 0;
  uint64_t value_out = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge(
      snapshotHandle(), 0, name_buffer, sizeof(name_buffer), &name_size, &value_out));
  EXPECT_EQ("in_flight", written(name_buffer, name_size, sizeof(name_buffer)));
  EXPECT_EQ(7u, value_out);
}

// A buffer smaller than the gauge name receives a truncated prefix, but name_size reports the full
// length so the module can retry with a large enough buffer.
TEST_F(DynamicModuleStatsSinkAbiTest, GetGaugeNameTruncatedThenRetry) {
  g0_.name_ = "memory_allocated"; // 16 bytes.
  g0_.value_ = 42;
  snapshot_.gauges_.push_back(g0_);

  char small[5];
  size_t name_size = 0;
  uint64_t value_out = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge(
      snapshotHandle(), 0, small, sizeof(small), &name_size, &value_out));
  EXPECT_EQ(16u, name_size);
  EXPECT_EQ("memor", written(small, name_size, sizeof(small)));
  EXPECT_EQ(42u, value_out);

  std::string retry(name_size, '\0');
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge(
      snapshotHandle(), 0, retry.data(), retry.size(), &name_size, &value_out));
  EXPECT_EQ(16u, name_size);
  EXPECT_EQ("memory_allocated", written(retry.data(), name_size, retry.size()));
  EXPECT_EQ(42u, value_out);
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetGaugeOutOfRange) {
  g0_.name_ = "only";
  g0_.value_ = 1;
  snapshot_.gauges_.push_back(g0_);

  // No outputs may be written on a false return, so seed the size and the first buffer byte with
  // sentinels and verify they survive.
  char name_buffer[256] = {'Z'};
  size_t name_size = 12345;
  uint64_t value_out = 999;
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge(
      snapshotHandle(), 1, name_buffer, sizeof(name_buffer), &name_size, &value_out));
  EXPECT_EQ(12345u, name_size);
  EXPECT_EQ(999u, value_out);
  EXPECT_EQ('Z', name_buffer[0]);
}

// =============================================================================
// Text readout callbacks
// =============================================================================

TEST_F(DynamicModuleStatsSinkAbiTest, GetTextReadoutCountEmpty) {
  EXPECT_EQ(0u, envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_count(
                    snapshotHandle()));
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetTextReadoutCount) {
  t0_.name_ = "version";
  t0_.value_ = "1.0.0";
  t1_.name_ = "control_plane";
  t1_.value_ = "pilot-1";
  snapshot_.text_readouts_.push_back(t0_);
  snapshot_.text_readouts_.push_back(t1_);

  EXPECT_EQ(2u, envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_count(
                    snapshotHandle()));
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetTextReadoutValid) {
  t0_.name_ = "version";
  t0_.value_ = "1.28.0";
  snapshot_.text_readouts_.push_back(t0_);

  char name_buffer[256];
  size_t name_size = 0;
  char value_buffer[256];
  size_t value_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout(
      snapshotHandle(), 0, name_buffer, sizeof(name_buffer), &name_size, value_buffer,
      sizeof(value_buffer), &value_size));
  EXPECT_EQ("version", written(name_buffer, name_size, sizeof(name_buffer)));
  EXPECT_EQ("1.28.0", written(value_buffer, value_size, sizeof(value_buffer)));
}

// An empty value reports size 0 and writes nothing, while the name still decodes normally.
TEST_F(DynamicModuleStatsSinkAbiTest, GetTextReadoutEmptyValue) {
  t0_.name_ = "version";
  t0_.value_ = "";
  snapshot_.text_readouts_.push_back(t0_);

  char name_buffer[256];
  size_t name_size = 0;
  char value_buffer[256] = {'Y'};
  size_t value_size = 999;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout(
      snapshotHandle(), 0, name_buffer, sizeof(name_buffer), &name_size, value_buffer,
      sizeof(value_buffer), &value_size));
  EXPECT_EQ("version", written(name_buffer, name_size, sizeof(name_buffer)));
  EXPECT_EQ(0u, value_size);
  EXPECT_EQ('Y', value_buffer[0]);
}

// A zero-capacity value buffer is a length query, so the full value size is reported and nothing is
// written even when the value is non-empty. This is the first call a module makes before sizing its
// buffer, so the null buffer must not be de-referenced.
TEST_F(DynamicModuleStatsSinkAbiTest, GetTextReadoutValueLengthQuery) {
  t0_.name_ = "version";
  t0_.value_ = "1.28.0"; // 6 bytes.
  snapshot_.text_readouts_.push_back(t0_);

  char name_buffer[256];
  size_t name_size = 0;
  size_t value_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout(
      snapshotHandle(), 0, name_buffer, sizeof(name_buffer), &name_size, nullptr, 0, &value_size));
  EXPECT_EQ("version", written(name_buffer, name_size, sizeof(name_buffer)));
  EXPECT_EQ(6u, value_size);
}

// Both the name and value honor the truncation-and-retry contract independently.
TEST_F(DynamicModuleStatsSinkAbiTest, GetTextReadoutValueTruncated) {
  t0_.name_ = "control_plane";
  t0_.value_ = "pilot-1.28.0"; // 12 bytes.
  snapshot_.text_readouts_.push_back(t0_);

  char name_buffer[256];
  size_t name_size = 0;
  char small_value[4];
  size_t value_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout(
      snapshotHandle(), 0, name_buffer, sizeof(name_buffer), &name_size, small_value,
      sizeof(small_value), &value_size));
  EXPECT_EQ("control_plane", written(name_buffer, name_size, sizeof(name_buffer)));
  EXPECT_EQ(12u, value_size);
  EXPECT_EQ("pilo", written(small_value, value_size, sizeof(small_value)));
}

// The name and value can both be truncated in one call, and name_size and value_size report the
// full lengths so the module can grow both buffers and retry to recover the complete strings.
TEST_F(DynamicModuleStatsSinkAbiTest, GetTextReadoutNameAndValueTruncatedThenRetry) {
  t0_.name_ = "control_plane"; // 13 bytes.
  t0_.value_ = "pilot-1.28.0"; // 12 bytes.
  snapshot_.text_readouts_.push_back(t0_);

  char small_name[5];
  size_t name_size = 0;
  char small_value[4];
  size_t value_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout(
      snapshotHandle(), 0, small_name, sizeof(small_name), &name_size, small_value,
      sizeof(small_value), &value_size));
  EXPECT_EQ(13u, name_size);
  EXPECT_EQ("contr", written(small_name, name_size, sizeof(small_name)));
  EXPECT_EQ(12u, value_size);
  EXPECT_EQ("pilo", written(small_value, value_size, sizeof(small_value)));

  std::string name_retry(name_size, '\0');
  std::string value_retry(value_size, '\0');
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout(
      snapshotHandle(), 0, name_retry.data(), name_retry.size(), &name_size, value_retry.data(),
      value_retry.size(), &value_size));
  EXPECT_EQ("control_plane", written(name_retry.data(), name_size, name_retry.size()));
  EXPECT_EQ("pilot-1.28.0", written(value_retry.data(), value_size, value_retry.size()));
}

TEST_F(DynamicModuleStatsSinkAbiTest, GetTextReadoutOutOfRange) {
  t0_.name_ = "only";
  t0_.value_ = "x";
  snapshot_.text_readouts_.push_back(t0_);

  // No outputs may be written on a false return, so seed both sizes and the first buffer bytes
  // with sentinels and verify they survive.
  char name_buffer[256] = {'Z'};
  size_t name_size = 12345;
  char value_buffer[256] = {'Y'};
  size_t value_size = 54321;
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout(
      snapshotHandle(), 1, name_buffer, sizeof(name_buffer), &name_size, value_buffer,
      sizeof(value_buffer), &value_size));
  EXPECT_EQ(12345u, name_size);
  EXPECT_EQ(54321u, value_size);
  EXPECT_EQ('Z', name_buffer[0]);
  EXPECT_EQ('Y', value_buffer[0]);
}

// =============================================================================
// Histogram callbacks
// =============================================================================

// Fixture that builds a histogram with known samples so its cumulative statistics (buckets, sum,
// count) are populated the same way Envoy computes them for a flush.
class DynamicModuleStatsSinkHistogramAbiTest : public DynamicModuleStatsSinkAbiTest {
public:
  ~DynamicModuleStatsSinkHistogramAbiTest() override {
    for (histogram_t* histogram : histograms_) {
      hist_free(histogram);
    }
  }

  // Records samples into a circllhist of the histogram's own, points the mock parent histogram's
  // cumulative statistics at it, then adds it to the snapshot under the given name. stats_ is the
  // most recently added histogram's statistics.
  void addHistogram(NiceMock<Stats::MockParentHistogram>& h, const std::string& name,
                    const std::vector<uint64_t>& samples) {
    histograms_.push_back(hist_alloc());
    for (uint64_t sample : samples) {
      hist_insert_intscale(histograms_.back(), sample, 0, 1);
    }
    statistics_.push_back(std::make_unique<Stats::HistogramStatisticsImpl>(histograms_.back()));
    stats_ = statistics_.back().get();
    h.name_ = name;
    ON_CALL(h, cumulativeStatistics()).WillByDefault(ReturnRef(*stats_));
    snapshot_.histograms_.push_back(h);
  }

  // Records more samples into the histogram added at index and refreshes its statistics, as the
  // main thread does when it merges a histogram.
  void recordSamples(size_t index, const std::vector<uint64_t>& samples) {
    for (uint64_t sample : samples) {
      hist_insert_intscale(histograms_[index], sample, 0, 1);
    }
    statistics_[index]->refresh(histograms_[index]);
  }

  std::vector<histogram_t*> histograms_;
  std::vector<std::unique_ptr<Stats::HistogramStatisticsImpl>> statistics_;
  Stats::HistogramStatisticsImpl* stats_ = nullptr;
  NiceMock<Stats::MockParentHistogram> h0_;
};

TEST_F(DynamicModuleStatsSinkHistogramAbiTest, GetHistogramCountEmpty) {
  EXPECT_EQ(0u,
            envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_count(snapshotHandle()));
}

TEST_F(DynamicModuleStatsSinkHistogramAbiTest, GetHistogramValid) {
  addHistogram(h0_, "latency", {1, 1, 3, 8});

  EXPECT_EQ(1u,
            envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_count(snapshotHandle()));

  char name_buffer[256];
  size_t name_size = 0;
  uint64_t sample_count = 0;
  double sample_sum = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram(
      snapshotHandle(), 0, name_buffer, sizeof(name_buffer), &name_size, &sample_count,
      &sample_sum));
  EXPECT_EQ("latency", written(name_buffer, name_size, sizeof(name_buffer)));
  EXPECT_EQ(4u, sample_count);
  // circllhist returns an approximate sum, so allow a small relative tolerance around 1+1+3+8.
  EXPECT_NEAR(13.0, sample_sum, 0.5);
}

TEST_F(DynamicModuleStatsSinkHistogramAbiTest, GetHistogramBucketsAreCumulative) {
  addHistogram(h0_, "latency", {1, 1, 3, 8});

  const size_t bucket_count =
      envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket_count(snapshotHandle(),
                                                                                  0);
  EXPECT_EQ(Stats::HistogramSettingsImpl::defaultBuckets().size(), bucket_count);

  // Cumulative counts are monotonic non-decreasing and the last bucket holds every sample.
  uint64_t previous = 0;
  uint64_t last = 0;
  for (size_t i = 0; i < bucket_count; i++) {
    double upper_bound = -1;
    uint64_t cumulative_count = 0;
    ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket(
        snapshotHandle(), 0, i, &upper_bound, &cumulative_count));
    EXPECT_EQ(Stats::HistogramSettingsImpl::defaultBuckets()[i], upper_bound);
    EXPECT_GE(cumulative_count, previous);
    previous = cumulative_count;
    last = cumulative_count;
  }
  EXPECT_EQ(4u, last);
}

TEST_F(DynamicModuleStatsSinkHistogramAbiTest, GetHistogramOutOfRange) {
  addHistogram(h0_, "latency", {1});

  char name_buffer[256] = {'Z'};
  size_t name_size = 12345;
  uint64_t sample_count = 999;
  double sample_sum = 9.0;
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram(
      snapshotHandle(), 1, name_buffer, sizeof(name_buffer), &name_size, &sample_count,
      &sample_sum));
  EXPECT_EQ(12345u, name_size);

  // An out-of-range histogram index yields no buckets, and a bucket read fails without writing.
  EXPECT_EQ(0u, envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket_count(
                    snapshotHandle(), 1));
  double upper_bound = -1;
  uint64_t cumulative_count = 42;
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket(
      snapshotHandle(), 0, 99999, &upper_bound, &cumulative_count));
  EXPECT_EQ(-1, upper_bound);
  EXPECT_EQ(42u, cumulative_count);
}

// =============================================================================
// Retained snapshot callbacks
// =============================================================================

// A counter that records its own deletion, so a test can observe when its last reference drops.
class DeletionTrackingCounter : public Stats::MockCounter {
public:
  explicit DeletionTrackingCounter(bool& deleted) : deleted_(deleted) {}
  ~DeletionTrackingCounter() override { deleted_ = true; }

private:
  bool& deleted_;
};

// Exercises retain and release. A retained handle stays readable after the flush snapshot is gone,
// reports the values copied at retain time, and holds a reference on every stat it covers.
class DynamicModuleStatsSinkRetainAbiTest : public DynamicModuleStatsSinkHistogramAbiTest {
public:
  DynamicModuleStatsSinkRetainAbiTest() {
    // The fixture stats live on the stack and start with no references. Hold one for the whole test
    // so dropping the references a retained handle took never frees them.
    c0_.incRefCount();
    g0_.incRefCount();
    h0_.incRefCount();
    h1_.incRefCount();
  }

  // Fills the flush snapshot with one stat of each kind, plus a second histogram.
  void populateSnapshot() {
    c0_.name_ = "cluster.foo.rq_total";
    c0_.value_ = 100;
    c0_.setTagExtractedName("cluster.rq_total");
    c0_.setTags({{"envoy.cluster_name", "foo"}});
    snapshot_.counters_.push_back({/*delta=*/7, c0_});
    g0_.name_ = "server.uptime";
    g0_.value_ = 42;
    snapshot_.gauges_.push_back(g0_);
    t0_.name_ = "server.version";
    t0_.value_ = "1.38.0";
    snapshot_.text_readouts_.push_back(t0_);
    addHistogram(h0_, "latency", {1, 1, 3, 8});
    addHistogram(h1_, "upstream_latency", {2, 50});
  }

  // Models the next flush: the live values move on, both histograms record more samples, and the
  // previous flush snapshot is gone.
  void advanceLiveStats() {
    c0_.value_ = 1;
    g0_.value_ = 2;
    t0_.value_ = "changed";
    recordSamples(0, {5, 500});
    recordSamples(1, {7, 7, 1000});
    snapshot_.counters_.clear();
    snapshot_.gauges_.clear();
    snapshot_.text_readouts_.clear();
    snapshot_.histograms_.clear();
  }

  // Reads the counter at index 0 of the handle and returns its name.
  static std::string counterName(envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr handle,
                                 uint64_t* value_out, uint64_t* delta_out) {
    char name_buffer[256];
    size_t name_size = 0;
    if (!envoy_dynamic_module_callback_stat_sink_snapshot_get_counter(
            handle, 0, name_buffer, sizeof(name_buffer), &name_size, value_out, delta_out)) {
      return "";
    }
    return written(name_buffer, name_size, sizeof(name_buffer));
  }

  NiceMock<Stats::MockParentHistogram> h1_;
};

TEST_F(DynamicModuleStatsSinkRetainAbiTest, RetainedHandleKeepsFixedTags) {
  fixed_tags_ = {{"envoy.cluster_name", "fixed"}, {"zone", "a"}};
  context_.fixed_tags_ = fixed_tags_;
  populateSnapshot();

  auto* retained = envoy_dynamic_module_callback_stat_sink_snapshot_retain(snapshotHandle());
  ASSERT_NE(nullptr, retained);
  // The store's fixed tags are only valid during the flush, so the retained handle has its copy.
  fixed_tags_ = {{"other", "x"}};
  context_.fixed_tags_ = {};
  advanceLiveStats();

  size_t tag_count = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(retained, 0,
                                                                                     &tag_count));
  EXPECT_EQ(2u, tag_count);
  const std::vector<Stats::Tag> expected{{"zone", "a"}, {"envoy.cluster_name", "foo"}};
  for (size_t i = 0; i < expected.size(); i++) {
    char tag_name[256];
    char tag_value[256];
    size_t tag_name_size = 0;
    size_t tag_value_size = 0;
    ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag(
        retained, 0, i, tag_name, sizeof(tag_name), &tag_name_size, tag_value, sizeof(tag_value),
        &tag_value_size));
    EXPECT_EQ(expected[i].name_, written(tag_name, tag_name_size, sizeof(tag_name)));
    EXPECT_EQ(expected[i].value_, written(tag_value, tag_value_size, sizeof(tag_value)));
  }

  envoy_dynamic_module_callback_stat_sink_snapshot_release(retained);
}

TEST_F(DynamicModuleStatsSinkRetainAbiTest, RetainedHandleReportsValuesAtRetainTime) {
  populateSnapshot();
  // Each histogram's values at retain time. advanceLiveStats changes both afterwards, so a handle
  // that read the live statistics instead of its copy would report different values.
  struct HistogramExpectation {
    std::string name;
    uint64_t sample_count;
    double sample_sum;
    std::vector<double> upper_bounds;
    std::vector<uint64_t> cumulative_counts;
  };
  std::vector<HistogramExpectation> expected_histograms;
  for (size_t i = 0; i < statistics_.size(); i++) {
    const Stats::HistogramStatisticsImpl& stats = *statistics_[i];
    expected_histograms.push_back({i == 0 ? "latency" : "upstream_latency", stats.sampleCount(),
                                   stats.sampleSum(), stats.supportedBuckets(),
                                   stats.computedBuckets()});
  }
  ASSERT_EQ(2u, expected_histograms.size());

  auto* retained = envoy_dynamic_module_callback_stat_sink_snapshot_retain(snapshotHandle());
  ASSERT_NE(nullptr, retained);
  EXPECT_NE(snapshotHandle(), retained);
  // Reads through the retained handle never touch the live histogram statistics, which only the
  // main thread may read.
  EXPECT_CALL(h0_, cumulativeStatistics()).Times(0);
  EXPECT_CALL(h1_, cumulativeStatistics()).Times(0);
  advanceLiveStats();
  // The live statistics really moved on, so matching values below can only come from the copy.
  EXPECT_NE(expected_histograms[0].sample_count, statistics_[0]->sampleCount());
  EXPECT_NE(expected_histograms[1].sample_count, statistics_[1]->sampleCount());
  EXPECT_NE(expected_histograms[0].cumulative_counts, statistics_[0]->computedBuckets());
  EXPECT_NE(expected_histograms[1].cumulative_counts, statistics_[1]->computedBuckets());
  EXPECT_EQ(0u,
            envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_count(snapshotHandle()));

  ASSERT_EQ(1u, envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_count(retained));
  uint64_t value = 0;
  uint64_t delta = 0;
  EXPECT_EQ("cluster.foo.rq_total", counterName(retained, &value, &delta));
  EXPECT_EQ(100u, value);
  EXPECT_EQ(7u, delta);

  // Names and tags are still read on demand from the referenced stat.
  char name_buffer[256];
  size_t name_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_extracted_name(
      retained, 0, name_buffer, sizeof(name_buffer), &name_size));
  EXPECT_EQ("cluster.rq_total", written(name_buffer, name_size, sizeof(name_buffer)));
  char tag_value[256];
  size_t tag_value_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag(
      retained, 0, 0, name_buffer, sizeof(name_buffer), &name_size, tag_value, sizeof(tag_value),
      &tag_value_size));
  EXPECT_EQ("envoy.cluster_name", written(name_buffer, name_size, sizeof(name_buffer)));
  EXPECT_EQ("foo", written(tag_value, tag_value_size, sizeof(tag_value)));

  ASSERT_EQ(1u, envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_count(retained));
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge(
      retained, 0, name_buffer, sizeof(name_buffer), &name_size, &value));
  EXPECT_EQ("server.uptime", written(name_buffer, name_size, sizeof(name_buffer)));
  EXPECT_EQ(42u, value);

  ASSERT_EQ(1u, envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_count(retained));
  char text_value[256];
  size_t text_value_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout(
      retained, 0, name_buffer, sizeof(name_buffer), &name_size, text_value, sizeof(text_value),
      &text_value_size));
  EXPECT_EQ("server.version", written(name_buffer, name_size, sizeof(name_buffer)));
  EXPECT_EQ("1.38.0", written(text_value, text_value_size, sizeof(text_value)));

  ASSERT_EQ(2u, envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_count(retained));
  uint64_t retained_sample_count = 0;
  double retained_sample_sum = 0;
  for (size_t h = 0; h < expected_histograms.size(); h++) {
    const HistogramExpectation& expected = expected_histograms[h];
    SCOPED_TRACE(expected.name);
    EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram(
        retained, h, name_buffer, sizeof(name_buffer), &name_size, &retained_sample_count,
        &retained_sample_sum));
    EXPECT_EQ(expected.name, written(name_buffer, name_size, sizeof(name_buffer)));
    EXPECT_EQ(expected.sample_count, retained_sample_count);
    EXPECT_EQ(expected.sample_sum, retained_sample_sum);
    ASSERT_EQ(
        expected.upper_bounds.size(),
        envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket_count(retained, h));
    for (size_t i = 0; i < expected.upper_bounds.size(); i++) {
      double upper_bound = -1;
      uint64_t cumulative_count = 0;
      ASSERT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket(
          retained, h, i, &upper_bound, &cumulative_count));
      EXPECT_EQ(expected.upper_bounds[i], upper_bound);
      EXPECT_EQ(expected.cumulative_counts[i], cumulative_count);
    }
  }
  const size_t bucket_count = expected_histograms[0].upper_bounds.size();

  // Out-of-range reads fail the same way they do on the flush handle.
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_counter(
      retained, 1, name_buffer, sizeof(name_buffer), &name_size, &value, &delta));
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout(
      retained, 1, name_buffer, sizeof(name_buffer), &name_size, text_value, sizeof(text_value),
      &text_value_size));
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram(
      retained, 2, name_buffer, sizeof(name_buffer), &name_size, &retained_sample_count,
      &retained_sample_sum));
  EXPECT_EQ(
      0u, envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket_count(retained, 2));
  double upper_bound = -1;
  uint64_t cumulative_count = 42;
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket(
      retained, 0, bucket_count, &upper_bound, &cumulative_count));
  EXPECT_FALSE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket(
      retained, 2, 0, &upper_bound, &cumulative_count));
  EXPECT_EQ(-1, upper_bound);
  EXPECT_EQ(42u, cumulative_count);

  envoy_dynamic_module_callback_stat_sink_snapshot_release(retained);
}

// Each retained handle holds its own reference on every stat, so a handle retained from another
// retained handle outlives it, and releasing a handle drops exactly its references.
TEST_F(DynamicModuleStatsSinkRetainAbiTest, RetainAndReleaseManageStatReferences) {
  populateSnapshot();
  const auto expect_use_count = [this](uint32_t expected) {
    EXPECT_EQ(expected, c0_.use_count());
    EXPECT_EQ(expected, g0_.use_count());
    EXPECT_EQ(expected, t0_.use_count());
    EXPECT_EQ(expected, h0_.use_count());
    EXPECT_EQ(expected, h1_.use_count());
  };
  expect_use_count(1);

  auto* first = envoy_dynamic_module_callback_stat_sink_snapshot_retain(snapshotHandle());
  expect_use_count(2);
  auto* second = envoy_dynamic_module_callback_stat_sink_snapshot_retain(first);
  EXPECT_NE(first, second);
  expect_use_count(3);

  envoy_dynamic_module_callback_stat_sink_snapshot_release(first);
  expect_use_count(2);
  advanceLiveStats();
  uint64_t value = 0;
  uint64_t delta = 0;
  EXPECT_EQ("cluster.foo.rq_total", counterName(second, &value, &delta));
  EXPECT_EQ(100u, value);
  EXPECT_EQ(7u, delta);

  envoy_dynamic_module_callback_stat_sink_snapshot_release(second);
  expect_use_count(1);
}

// A stat whose other references go away while a handle is retained, as when its scope is removed,
// stays readable until the handle is released, and is freed by that release.
TEST_F(DynamicModuleStatsSinkRetainAbiTest, RetainedHandleKeepsRemovedStatAlive) {
  bool deleted = false;
  auto* counter = new NiceMock<DeletionTrackingCounter>(deleted);
  counter->name_ = "cluster.removed.rq_total";
  counter->value_ = 3;
  Stats::CounterSharedPtr owner(counter);
  snapshot_.counters_.push_back({/*delta=*/1, *counter});

  auto* retained = envoy_dynamic_module_callback_stat_sink_snapshot_retain(snapshotHandle());
  snapshot_.counters_.clear();
  owner.reset();
  EXPECT_FALSE(deleted);

  uint64_t value = 0;
  uint64_t delta = 0;
  EXPECT_EQ("cluster.removed.rq_total", counterName(retained, &value, &delta));
  EXPECT_EQ(3u, value);
  EXPECT_EQ(1u, delta);

  envoy_dynamic_module_callback_stat_sink_snapshot_release(retained);
  EXPECT_TRUE(deleted);
}

// A retained handle is read and released on a thread other than the one that retained it, which is
// how a module hands a flush to a background runtime. The release hands the snapshot to the main
// thread, which drops its references.
TEST_F(DynamicModuleStatsSinkRetainAbiTest, RetainedHandleReadAndReleasedOnAnotherThread) {
  populateSnapshot();
  auto* retained = envoy_dynamic_module_callback_stat_sink_snapshot_retain(snapshotHandle());
  advanceLiveStats();

  Event::PostCb release_on_main_thread;
  EXPECT_CALL(dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    release_on_main_thread = std::move(cb);
  });
  std::string name;
  uint64_t value = 0;
  uint64_t delta = 0;
  Thread::ThreadPtr thread = Thread::threadFactoryForTest().createThread([&]() {
    name = counterName(retained, &value, &delta);
    envoy_dynamic_module_callback_stat_sink_snapshot_release(retained);
  });
  thread->join();

  EXPECT_EQ("cluster.foo.rq_total", name);
  EXPECT_EQ(100u, value);
  EXPECT_EQ(7u, delta);
  EXPECT_EQ(2u, c0_.use_count());
  ASSERT_NE(nullptr, release_on_main_thread);
  release_on_main_thread();
  EXPECT_EQ(1u, c0_.use_count());
  EXPECT_EQ(1u, h0_.use_count());
  EXPECT_EQ(1u, h1_.use_count());
}

// A retained handle can itself be retained off the main thread, as a worker that fans a flush out
// to several consumers does. The new handle reports the values copied by the first retain and holds
// its own references.
TEST_F(DynamicModuleStatsSinkRetainAbiTest, RetainedHandleRetainedOnAnotherThread) {
  populateSnapshot();
  const uint64_t expected_sample_count = statistics_[0]->sampleCount();
  auto* first = envoy_dynamic_module_callback_stat_sink_snapshot_retain(snapshotHandle());
  advanceLiveStats();
  // Retaining from a retained handle reads only its copied values, never the live histograms.
  EXPECT_CALL(h0_, cumulativeStatistics()).Times(0);
  EXPECT_CALL(h1_, cumulativeStatistics()).Times(0);

  envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr second = nullptr;
  uint32_t use_count_after_retain = 0;
  std::string name;
  uint64_t value = 0;
  uint64_t delta = 0;
  uint64_t sample_count = 0;
  Event::PostCb release_first_on_main_thread;
  EXPECT_CALL(dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    release_first_on_main_thread = std::move(cb);
  });
  Thread::ThreadPtr thread = Thread::threadFactoryForTest().createThread([&]() {
    second = envoy_dynamic_module_callback_stat_sink_snapshot_retain(first);
    use_count_after_retain = c0_.use_count();
    envoy_dynamic_module_callback_stat_sink_snapshot_release(first);
    name = counterName(second, &value, &delta);
    char name_buffer[256];
    size_t name_size = 0;
    double sample_sum = 0;
    EXPECT_TRUE(envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram(
        second, 0, name_buffer, sizeof(name_buffer), &name_size, &sample_count, &sample_sum));
  });
  thread->join();

  ASSERT_NE(nullptr, second);
  EXPECT_NE(first, second);
  EXPECT_EQ(3u, use_count_after_retain);
  EXPECT_EQ(3u, c0_.use_count());
  ASSERT_NE(nullptr, release_first_on_main_thread);
  release_first_on_main_thread();
  EXPECT_EQ(2u, c0_.use_count());
  EXPECT_EQ("cluster.foo.rq_total", name);
  EXPECT_EQ(100u, value);
  EXPECT_EQ(7u, delta);
  EXPECT_EQ(expected_sample_count, sample_count);

  envoy_dynamic_module_callback_stat_sink_snapshot_release(second);
  EXPECT_EQ(1u, c0_.use_count());
  EXPECT_EQ(1u, h0_.use_count());
  EXPECT_EQ(1u, h1_.use_count());
}

// Retains stats from a real store, whose stats must be destroyed on the main thread, which here is
// the test thread. The allocator records the thread that destroys each counter, so the check also
// holds in release builds, which compile out the store's assertions.
class DynamicModuleStatsSinkRetainStoreTest : public DynamicModuleStatsSinkAbiTest {
public:
  DynamicModuleStatsSinkRetainStoreTest() { store_->initializeThreading(dispatcher_, tls_); }

  ~DynamicModuleStatsSinkRetainStoreTest() override {
    tls_.shutdownGlobalThreading();
    store_->shutdownThreading();
    tls_.shutdownThread();
  }

  const std::thread::id main_thread_id_{std::this_thread::get_id()};
  std::thread::id counter_destroyed_on_;
  Stats::SymbolTableImpl symbol_table_;
  NiceMock<ThreadLocal::MockInstance> tls_;
  Stats::TestUtil::HookedCounterAllocator alloc_{
      symbol_table_, [this]() { counter_destroyed_on_ = std::this_thread::get_id(); }};
  Stats::ThreadLocalStoreImplPtr store_{std::make_unique<Stats::ThreadLocalStoreImpl>(alloc_)};
};

// A retained handle can hold the last reference to a stat whose scope was removed. Releasing the
// handle on another thread must still destroy that stat on the main thread.
TEST_F(DynamicModuleStatsSinkRetainStoreTest, ReleaseOnAnotherThreadDestroysStatsOnMainThread) {
  Stats::ScopeSharedPtr scope = store_->createScope("scope.");
  snapshot_.counters_.push_back({/*delta=*/1, scope->counterFromString("c")});
  auto* retained = envoy_dynamic_module_callback_stat_sink_snapshot_retain(snapshotHandle());
  snapshot_.counters_.clear();
  scope.reset();
  EXPECT_NE(nullptr, TestUtility::findCounter(*store_, "scope.c"));

  Event::PostCb release_on_main_thread;
  EXPECT_CALL(dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    release_on_main_thread = std::move(cb);
  });
  Thread::ThreadPtr thread = Thread::threadFactoryForTest().createThread(
      [retained]() { envoy_dynamic_module_callback_stat_sink_snapshot_release(retained); });
  thread->join();
  EXPECT_EQ(std::thread::id(), counter_destroyed_on_);

  ASSERT_NE(nullptr, release_on_main_thread);
  release_on_main_thread();
  EXPECT_EQ(main_thread_id_, counter_destroyed_on_);
}

// Likewise when the main thread dispatcher has not run yet, as when Envoy flushes stats while
// shutting down without having entered its event loop. Until it first runs, a dispatcher reports
// that every thread may use it.
TEST_F(DynamicModuleStatsSinkRetainStoreTest, ReleaseOnAnotherThreadBeforeDispatcherRuns) {
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr main_thread_dispatcher = api->allocateDispatcher("main_thread");
  DynamicModuleStatsSinkFlushContext context(snapshot_, fixed_tags_, *main_thread_dispatcher);
  Stats::ScopeSharedPtr scope = store_->createScope("scope.");
  snapshot_.counters_.push_back({/*delta=*/1, scope->counterFromString("c")});
  auto* retained = envoy_dynamic_module_callback_stat_sink_snapshot_retain(&context);
  snapshot_.counters_.clear();
  scope.reset();

  Thread::ThreadPtr thread = Thread::threadFactoryForTest().createThread(
      [retained]() { envoy_dynamic_module_callback_stat_sink_snapshot_release(retained); });
  thread->join();
  EXPECT_EQ(std::thread::id(), counter_destroyed_on_);

  main_thread_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(main_thread_id_, counter_destroyed_on_);
}

// =============================================================================
// Config gauge and scheduler callbacks
// =============================================================================

// Exercises the C ABI callbacks the module uses to define and publish gauges and to schedule events
// back to the main thread, driving them through a real configuration object.
class DynamicModuleStatsSinkConfigAbiTest : public testing::Test {
public:
  envoy_dynamic_module_type_stat_sink_config_envoy_ptr configHandle() { return config_.get(); }

  static envoy_dynamic_module_type_module_buffer buffer(absl::string_view value) {
    return {value.data(), value.size()};
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  DynamicModuleStatsSinkConfigSharedPtr config_{std::make_shared<DynamicModuleStatsSinkConfig>(
      "test_sink", "test_config", /*dynamic_module=*/nullptr, context_)};
};

TEST_F(DynamicModuleStatsSinkConfigAbiTest, DefineAndSetGauge) {
  size_t id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_stat_sink_config_define_gauge(configHandle(), buffer("g"),
                                                                        &id));
  EXPECT_EQ(1u, id);
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_stat_sink_config_set_gauge(configHandle(), id, 99));

  auto gauge = TestUtility::findGauge(context_.store_, "g");
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(99u, gauge->value());
}

TEST_F(DynamicModuleStatsSinkConfigAbiTest, SetGaugeInvalidIdReturnsMetricNotFound) {
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_stat_sink_config_set_gauge(configHandle(), 1, 1));
}

// The scheduler created, committed, and deleted through the ABI runs the scheduled hook on the main
// thread, which publishes the committed event id into the gauge via the set_gauge ABI callback.
TEST_F(DynamicModuleStatsSinkConfigAbiTest, SchedulerNewCommitDelete) {
  size_t id = 0;
  ASSERT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_stat_sink_config_define_gauge(configHandle(), buffer("g"),
                                                                        &id));
  config_->on_config_scheduled_ =
      [](envoy_dynamic_module_type_stat_sink_config_envoy_ptr config_envoy_ptr,
         envoy_dynamic_module_type_stat_sink_config_module_ptr, uint64_t event_id) {
        envoy_dynamic_module_callback_stat_sink_config_set_gauge(config_envoy_ptr, 1, event_id);
      };

  // newDynamicModuleStatsSinkConfig does this for a config the module creates.
  config_->scheduler_target_->initialize(context_.dispatcher_, config_);
  auto* scheduler = envoy_dynamic_module_callback_stat_sink_config_scheduler_new(configHandle());
  ASSERT_NE(nullptr, scheduler);
  EXPECT_CALL(context_.dispatcher_, post(_)).WillOnce([](Event::PostCb cb) { cb(); });
  envoy_dynamic_module_callback_stat_sink_config_scheduler_commit(scheduler, 77);
  envoy_dynamic_module_callback_stat_sink_config_scheduler_delete(scheduler);

  auto gauge = TestUtility::findGauge(context_.store_, "g");
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(77u, gauge->value());
}

} // namespace
} // namespace DynamicModules
} // namespace StatSinks
} // namespace Extensions
} // namespace Envoy

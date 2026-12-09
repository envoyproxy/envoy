#include "envoy/config/metrics/v3/stats.pb.h"

#include "source/common/stats/histogram_impl.h"

#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Stats {

class HistogramSettingsImplTest : public testing::Test {
public:
  void initialize() {
    envoy::config::metrics::v3::StatsConfig config;
    auto& bucket_settings = *config.mutable_histogram_bucket_settings();
    for (auto& item : buckets_configs_) {
      bucket_settings.Add(std::move(item));
    }
    settings_ = std::make_unique<HistogramSettingsImpl>(config, context_);
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  std::vector<envoy::config::metrics::v3::HistogramBucketSettings> buckets_configs_;
  std::unique_ptr<HistogramSettingsImpl> settings_;
};

// Test that a matching stat returns the configured buckets, and a non-matching
// stat returns the defaults.
TEST_F(HistogramSettingsImplTest, Basic) {
  envoy::config::metrics::v3::HistogramBucketSettings setting;
  setting.mutable_match()->set_prefix("a");
  setting.mutable_buckets()->Add(0.1);
  setting.mutable_buckets()->Add(2);
  buckets_configs_.push_back(setting);

  initialize();
  EXPECT_EQ(settings_->buckets("test"), settings_->defaultBuckets());
  EXPECT_EQ(settings_->buckets("abcd"), ConstSupportedBuckets({0.1, 2}));
}

// Test that buckets are correctly sorted.
TEST_F(HistogramSettingsImplTest, Sorted) {
  envoy::config::metrics::v3::HistogramBucketSettings setting;
  setting.mutable_match()->set_exact("a");
  setting.mutable_buckets()->Add(0.1);
  setting.mutable_buckets()->Add(2);
  setting.mutable_buckets()->Add(1); // Out-of-order
  buckets_configs_.push_back(setting);

  initialize();
  EXPECT_EQ(settings_->buckets("a"), ConstSupportedBuckets({0.1, 1, 2}));
}

// Test that only matching configurations are applied.
TEST_F(HistogramSettingsImplTest, Matching) {
  {
    envoy::config::metrics::v3::HistogramBucketSettings setting;
    setting.mutable_match()->set_prefix("a");
    setting.mutable_bins()->set_value(5);
    buckets_configs_.push_back(setting);
  }
  {
    envoy::config::metrics::v3::HistogramBucketSettings setting;
    setting.mutable_match()->set_prefix("a");
    setting.mutable_buckets()->Add(1);
    setting.mutable_buckets()->Add(2);
    buckets_configs_.push_back(setting);
  }

  {
    envoy::config::metrics::v3::HistogramBucketSettings setting;
    setting.mutable_match()->set_prefix("b");
    setting.mutable_buckets()->Add(3);
    setting.mutable_buckets()->Add(4);
    buckets_configs_.push_back(setting);
  }

  initialize();
  EXPECT_EQ(settings_->buckets("abcd"), ConstSupportedBuckets({1, 2}));
  EXPECT_EQ(settings_->buckets("bcde"), ConstSupportedBuckets({3, 4}));
  EXPECT_EQ(settings_->bins("ab"), 5);
  EXPECT_EQ(settings_->bins("ba"), std::nullopt);
}

// Test that earlier configs take precedence over later configs when both match.
TEST_F(HistogramSettingsImplTest, Priority) {
  {
    envoy::config::metrics::v3::HistogramBucketSettings setting;
    setting.mutable_match()->set_prefix("a");
    setting.mutable_buckets()->Add(1);
    setting.mutable_buckets()->Add(2);
    setting.mutable_bins()->set_value(1);
    buckets_configs_.push_back(setting);
  }

  {
    envoy::config::metrics::v3::HistogramBucketSettings setting;
    setting.mutable_match()->set_prefix("ab");
    setting.mutable_buckets()->Add(3);
    setting.mutable_buckets()->Add(4);
    setting.mutable_bins()->set_value(2);
    buckets_configs_.push_back(setting);
  }

  initialize();
  EXPECT_EQ(settings_->buckets("abcd"), ConstSupportedBuckets({1, 2}));
  EXPECT_EQ(settings_->bins("abcd"), 1);
}

TEST_F(HistogramSettingsImplTest, ScaledPercent) {
  envoy::config::metrics::v3::HistogramBucketSettings setting;
  setting.mutable_match()->set_prefix("a");
  setting.mutable_buckets()->Add(0.1);
  setting.mutable_buckets()->Add(2);
  buckets_configs_.push_back(setting);

  initialize();
  EXPECT_EQ(settings_->buckets("test"), settings_->defaultBuckets());
  EXPECT_EQ(settings_->buckets("abcd"), ConstSupportedBuckets({0.1, 2}));
}

// The min and the max are the bounds of the lowest and the highest non-empty bins.
TEST(HistogramStatisticsImplTest, MinMax) {
  histogram_t* histogram = hist_alloc();

  HistogramStatisticsImpl statistics(histogram);
  EXPECT_EQ(0, statistics.sampleMin());
  EXPECT_EQ(0, statistics.sampleMax());

  for (int64_t value : {52, 7, 850}) {
    hist_insert_intscale(histogram, value, 0, 1);
  }
  statistics.refresh(histogram);
  EXPECT_DOUBLE_EQ(7, statistics.sampleMin());   // Bin [7, 7.1).
  EXPECT_DOUBLE_EQ(859, statistics.sampleMax()); // Bin [850, 860).

  hist_clear(histogram);
  hist_insert_intscale(histogram, 20, 0, 1);
  statistics.refresh(histogram);
  EXPECT_DOUBLE_EQ(20, statistics.sampleMin()); // Bin [20, 21).
  EXPECT_DOUBLE_EQ(20, statistics.sampleMax());

  hist_clear(histogram);
  hist_insert_intscale(histogram, 3, 0, 1);
  statistics.refresh(histogram);
  EXPECT_DOUBLE_EQ(3, statistics.sampleMin()); // Bin [3, 3.1).
  EXPECT_DOUBLE_EQ(3, statistics.sampleMax());

  hist_clear(histogram);
  hist_insert_intscale(histogram, 0, 0, 1);
  statistics.refresh(histogram);
  EXPECT_EQ(0, statistics.sampleMin()); // The zero bin.
  EXPECT_EQ(0, statistics.sampleMax());

  hist_free(histogram);
}

// The min and the max of a percent histogram are scaled like its other statistics.
TEST(HistogramStatisticsImplTest, MinMaxPercent) {
  histogram_t* histogram = hist_alloc();
  hist_insert_intscale(histogram, Histogram::PercentScale / 2, 0, 1);

  HistogramStatisticsImpl statistics(histogram, Histogram::Unit::Percent);
  EXPECT_DOUBLE_EQ(0.5, statistics.sampleMin()); // Bin [0.5, 0.51).
  EXPECT_DOUBLE_EQ(0.509999, statistics.sampleMax());

  hist_free(histogram);
}

TEST(HistogramImplTest, OutOfBoundCount) {
  struct {
    const char* name;
    Histogram::Unit unit;
    std::vector<double> bounds;
    std::vector<uint64_t> samples;
    uint64_t expected_out_of_bound_count;
  } cases[] = {
      {
          "at_final_bound",
          Histogram::Unit::Bytes,
          {100},
          {100},
          0,
      },
      {
          "at_bound_and_not_at_bound",
          Histogram::Unit::Bytes,
          {100},
          {50, 100, 110},
          1,
      },
      {
          "percent_unit",
          Histogram::Unit::Percent,
          {0.5},
          {100000, 700000},
          1,
      },
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(c.name);
    std::unique_ptr<histogram_t, decltype(&hist_free)> histogram(hist_alloc(), hist_free);
    for (const auto& sample : c.samples) {
      hist_insert(histogram.get(), sample, 1);
    }
    HistogramStatisticsImpl histogram_stats(histogram.get(), c.unit, c.bounds);

    EXPECT_EQ(c.expected_out_of_bound_count, histogram_stats.outOfBoundCount());
  }
}

} // namespace Stats
} // namespace Envoy

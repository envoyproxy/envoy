#include "source/server/admin/prometheus_stats.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <type_traits>

#include "source/common/common/empty_string.h"
#include "source/common/common/macros.h"
#include "source/common/common/regex.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/stats/histogram_impl.h"
#include "source/common/upstream/host_utility.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "io/prometheus/client/metrics.pb.h"

namespace Envoy {
namespace Server {

namespace {

constexpr absl::string_view kCounter = "counter";
constexpr absl::string_view kGauge = "gauge";

const Regex::CompiledGoogleReMatcher& promRegex() {
  CONSTRUCT_ON_FIRST_USE(Regex::CompiledGoogleReMatcherNoSafetyChecks, "[^a-zA-Z0-9_]");
}

/**
 * Take a string and sanitize it according to Prometheus conventions.
 */
std::string sanitizeName(const absl::string_view name) {
  // The name must match the regex [a-zA-Z_][a-zA-Z0-9_]* as required by
  // prometheus. Refer to https://prometheus.io/docs/concepts/data_model/.
  // The initial [a-zA-Z_] constraint is always satisfied by the namespace prefix.
  return promRegex().replaceAll(name, "_");
}

// same logic as above, but does it in place (no allocations)
void sanitizeNameInPlace(std::string& name) {
  for (char& c : name) {
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
      c = '_';
    }
  }
}

/**
 * Take tag values and sanitize it for text serialization, according to
 * Prometheus conventions.
 */
std::string sanitizeValue(const absl::string_view value) {
  // Removes problematic characters from Prometheus tag values to prevent
  // text serialization issues. This matches the prometheus text formatting code:
  // https://github.com/prometheus/common/blob/88f1636b699ae4fb949d292ffb904c205bf542c9/expfmt/text_create.go#L419-L420.
  // The goal is to replace '\' with "\\", newline with "\n", and '"' with "\"".
  return absl::StrReplaceAll(value, {
                                        {R"(\)", R"(\\)"},
                                        {"\n", R"(\n)"},
                                        {R"(")", R"(\")"},
                                    });
}

/*
 * Comparator for Stats::Metric that does not require a string representation
 * to make the comparison, for memory efficiency.
 */
struct MetricLessThan {
  bool operator()(const Stats::Metric* a, const Stats::Metric* b) const {
    ASSERT(&a->constSymbolTable() == &b->constSymbolTable());
    return a->constSymbolTable().lessThan(a->statName(), b->statName());
  }
};

struct PrimitiveMetricSnapshotLessThan {
  bool operator()(const Stats::PrimitiveMetricMetadata* a,
                  const Stats::PrimitiveMetricMetadata* b) {
    return a->name() < b->name();
  }
};

class TextFormat : public PrometheusStatsFormatter::OutputFormat {
public:
  void generateOutput(Buffer::Instance& output, const std::vector<CapturedCounter>& counters,
                      const std::string& prefixed_tag_extracted_name) const override {
    generateNumericOutput(output, counters, prefixed_tag_extracted_name);
  }

  void generateOutput(Buffer::Instance& output,
                      std::vector<Stats::PrimitiveCounterSnapshot*>&& counters,
                      const std::string& prefixed_tag_extracted_name) const override {
    generateNumericOutput(output, std::move(counters), prefixed_tag_extracted_name);
  }

  void generateOutput(Buffer::Instance& output, const std::vector<CapturedGauge>& gauges,
                      const std::string& prefixed_tag_extracted_name) const override {
    generateNumericOutput(output, gauges, prefixed_tag_extracted_name);
  }

  void generateOutput(Buffer::Instance& output,
                      std::vector<Stats::PrimitiveGaugeSnapshot*>&& gauges,
                      const std::string& prefixed_tag_extracted_name) const override {
    generateNumericOutput(output, std::move(gauges), prefixed_tag_extracted_name);
  }

  void generateOutput(Buffer::Instance& output,
                      const std::vector<const Stats::ParentHistogram*>& histograms,
                      const std::string& prefixed_tag_extracted_name) const override {
    switch (histogramType()) {
    case HistogramType::Summary:
      generateSummaryOutput(output, histograms, prefixed_tag_extracted_name);
      break;
    case HistogramType::ClassicHistogram:
      generateHistogramOutput(output, histograms, prefixed_tag_extracted_name);
      break;
    case HistogramType::NativeHistogram:
      IS_ENVOY_BUG("invalid type");
      break;
    }
  }

  /*
   * Returns the prometheus output for a group of TextReadouts in gauge format.
   * It is a workaround of a limitation of prometheus which stores only numeric metrics.
   * The output is a gauge named the same as a given text-readout. The value of returned gauge is
   * always equal to 0. Returned gauge contains all tags of a given text-readout and one additional
   * tag {"text_value":"textReadout.value"}.
   */
  void generateOutput(Buffer::Instance& output,
                      const std::vector<const Stats::TextReadout*>& text_readouts,
                      const std::string& prefixed_tag_extracted_name) const override {
    // TextReadout stats are returned in gauge format, so "gauge" type is set intentionally.
    generateTypeOutput(output, "gauge", prefixed_tag_extracted_name);

    for (const auto* text_readout : text_readouts) {
      auto tags = text_readout->tags();
      // Added before formatting, so text_value also takes precedence over a fixed tag.
      tags.push_back(Stats::Tag{"text_value", text_readout->value()});
      const std::string formattedTags =
          PrometheusStatsFormatter::formattedTags(std::move(tags), sanitizedFixedTags());
      output.add(fmt::format("{0}{{{1}}} 0\n", prefixed_tag_extracted_name, formattedTags));
    }
  }

private:
  void generateTypeOutput(Buffer::Instance& output, absl::string_view type,
                          const std::string& prefixed_tag_extracted_name) const {
    output.add(fmt::format("# TYPE {0} {1}\n", prefixed_tag_extracted_name, type));
  }

  template <class StatType>
  void generateNumericOutput(Buffer::Instance& output,
                             const std::vector<CapturedMetric<StatType>>& metrics,
                             const std::string& prefixed_tag_extracted_name) const {
    absl::string_view type;
    if constexpr (std::is_same_v<Stats::Counter, StatType>) {
      type = kCounter;
    } else if constexpr (std::is_same_v<Stats::Gauge, StatType>) {
      type = kGauge;
    } else {
      static_assert(false, "Unexpected StatsType");
    }

    generateTypeOutput(output, type, prefixed_tag_extracted_name);
    for (const auto& captured : metrics) {
      const std::string formatted_tags =
          PrometheusStatsFormatter::formattedTags(captured.metric_->tags(), sanitizedFixedTags());
      output.add(fmt::format("{0}{{{1}}} {2}\n", prefixed_tag_extracted_name, formatted_tags,
                             captured.value_));
    }
  }

  template <class StatType>
  void generateNumericOutput(Buffer::Instance& output, std::vector<StatType*>&& metrics,
                             const std::string& prefixed_tag_extracted_name) const {
    absl::string_view type;
    if constexpr (std::is_same_v<Stats::PrimitiveCounterSnapshot, StatType>) {
      type = kCounter;
    } else if constexpr (std::is_same_v<Stats::PrimitiveGaugeSnapshot, StatType>) {
      type = kGauge;
    } else {
      static_assert(false, "Unexpected StatsType");
    }

    generateTypeOutput(output, type, prefixed_tag_extracted_name);
    for (auto* metric : metrics) {
      const std::string formatted_tags =
          PrometheusStatsFormatter::formattedTags(metric->getAndClearTags(), sanitizedFixedTags());
      output.add(fmt::format("{0}{{{1}}} {2}\n", prefixed_tag_extracted_name, formatted_tags,
                             metric->value()));
    }
  }

  /*
   * Returns the prometheus output for a histogram. The output is a multi-line string (with embedded
   * newlines) that contains all the individual bucket counts and sum/count for a single histogram
   * (metric_name plus all tags).
   */
  void generateHistogramOutput(Buffer::Instance& output,
                               const std::vector<const Stats::ParentHistogram*>& histograms,
                               const std::string& prefixed_tag_extracted_name) const {
    generateTypeOutput(output, "histogram", prefixed_tag_extracted_name);

    for (const auto* histogram : histograms) {
      const std::string tags =
          PrometheusStatsFormatter::formattedTags(histogram->tags(), sanitizedFixedTags());
      const std::string hist_tags = tags.empty() ? EMPTY_STRING : (tags + ",");

      const Stats::HistogramStatistics& stats = histogram->cumulativeStatistics();
      Stats::ConstSupportedBuckets& supported_buckets = stats.supportedBuckets();
      const std::vector<uint64_t>& computed_buckets = stats.computedBuckets();
      for (size_t i = 0; i < supported_buckets.size(); ++i) {
        double bucket = supported_buckets[i];
        uint64_t value = computed_buckets[i];
        // We want to print the bucket in a fixed point (non-scientific) format. The fmt library
        // doesn't have a specific modifier to format as a fixed-point value only so we use the
        // 'g' operator which prints the number in general fixed point format or scientific format
        // with precision 50 to round the number up to 32 significant digits in fixed point format
        // which should cover pretty much all cases
        output.add(fmt::format("{0}_bucket{{{1}le=\"{2:.32g}\"}} {3}\n",
                               prefixed_tag_extracted_name, hist_tags, bucket, value));
      }

      output.add(fmt::format("{0}_bucket{{{1}le=\"+Inf\"}} {2}\n", prefixed_tag_extracted_name,
                             hist_tags, stats.sampleCount()));
      output.add(fmt::format("{0}_sum{{{1}}} {2:.32g}\n", prefixed_tag_extracted_name, tags,
                             stats.sampleSum()));
      output.add(fmt::format("{0}_count{{{1}}} {2}\n", prefixed_tag_extracted_name, tags,
                             stats.sampleCount()));
    }
  }

  /*
   * Returns the prometheus output for a summary. The output is a multi-line string (with embedded
   * newlines) that contains all the individual quantile values and sum/count for a single histogram
   * (metric_name plus all tags).
   */
  void generateSummaryOutput(Buffer::Instance& output,
                             const std::vector<const Stats::ParentHistogram*>& histograms,
                             const std::string& prefixed_tag_extracted_name) const {
    generateTypeOutput(output, "summary", prefixed_tag_extracted_name);

    for (const auto* histogram : histograms) {
      const std::string tags =
          PrometheusStatsFormatter::formattedTags(histogram->tags(), sanitizedFixedTags());
      const std::string hist_tags = tags.empty() ? EMPTY_STRING : (tags + ",");

      const Stats::HistogramStatistics& stats = histogram->intervalStatistics();
      Stats::ConstSupportedBuckets& supported_quantiles = stats.supportedQuantiles();
      const std::vector<double>& computed_quantiles = stats.computedQuantiles();
      for (size_t i = 0; i < supported_quantiles.size(); ++i) {
        double quantile = supported_quantiles[i];
        double value = computed_quantiles[i];
        output.add(fmt::format("{0}{{{1}quantile=\"{2}\"}} {3:.32g}\n", prefixed_tag_extracted_name,
                               hist_tags, quantile, value));
      }

      output.add(fmt::format("{0}_sum{{{1}}} {2:.32g}\n", prefixed_tag_extracted_name, tags,
                             stats.sampleSum()));
      output.add(fmt::format("{0}_count{{{1}}} {2}\n", prefixed_tag_extracted_name, tags,
                             stats.sampleCount()));
    }
  }
};

class ProtobufFormat : public PrometheusStatsFormatter::OutputFormat {
public:
  static constexpr uint32_t kDefaultMaxNativeHistogramBuckets = 20;

  ProtobufFormat(std::optional<uint32_t> native_histogram_max_buckets)
      : native_histogram_max_buckets_(
            native_histogram_max_buckets.value_or(kDefaultMaxNativeHistogramBuckets)) {}

  void generateOutput(Buffer::Instance& output, const std::vector<CapturedCounter>& counters,
                      const std::string& prefixed_tag_extracted_name) const override {
    generateNumericOutput(output, counters, prefixed_tag_extracted_name,
                          io::prometheus::client::MetricType::COUNTER);
  }

  // Return the prometheus output for a group of PrimitiveCounters.
  void generateOutput(Buffer::Instance& output,
                      std::vector<Stats::PrimitiveCounterSnapshot*>&& counters,
                      const std::string& prefixed_tag_extracted_name) const override {
    generateNumericOutput(output, std::move(counters), prefixed_tag_extracted_name,
                          io::prometheus::client::MetricType::COUNTER);
  }

  // Return the prometheus output for a group of Gauges.
  void generateOutput(Buffer::Instance& output, const std::vector<CapturedGauge>& gauges,
                      const std::string& prefixed_tag_extracted_name) const override {
    generateNumericOutput(output, gauges, prefixed_tag_extracted_name,
                          io::prometheus::client::MetricType::GAUGE);
  }

  // Returns the prometheus output for a group of TextReadouts.
  void generateOutput(Buffer::Instance& output,
                      const std::vector<const Stats::TextReadout*>& text_readouts,
                      const std::string& prefixed_tag_extracted_name) const override {
    ASSERT(!text_readouts.empty());

    io::prometheus::client::MetricFamily metric_family;
    metric_family.set_name(prefixed_tag_extracted_name);
    metric_family.set_type(io::prometheus::client::MetricType::GAUGE);
    metric_family.mutable_metric()->Reserve(text_readouts.size());

    for (const auto* text_readout : text_readouts) {
      auto* metric = metric_family.add_metric();
      // Add the text_value tag with the metric's tags, so it also takes precedence over a fixed
      // tag.
      auto tags = text_readout->tags();
      tags.push_back(Stats::Tag{"text_value", text_readout->value()});
      addLabelsToMetric(metric, std::move(tags));

      // Set gauge value to 0
      auto* gauge = metric->mutable_gauge();
      gauge->set_value(0);
    }

    writeDelimitedMessage(metric_family, output);
  }

  // Return the prometheus output for a group of PrimitiveGauges.
  void generateOutput(Buffer::Instance& output,
                      std::vector<Stats::PrimitiveGaugeSnapshot*>&& gauges,
                      const std::string& prefixed_tag_extracted_name) const override {
    generateNumericOutput(output, std::move(gauges), prefixed_tag_extracted_name,
                          io::prometheus::client::MetricType::GAUGE);
  }

  // Return the prometheus output for a group of Histograms.
  void generateOutput(Buffer::Instance& output,
                      const std::vector<const Stats::ParentHistogram*>& histograms,
                      const std::string& prefixed_tag_extracted_name) const override {
    ASSERT(!histograms.empty());

    io::prometheus::client::MetricFamily metric_family;
    metric_family.set_name(prefixed_tag_extracted_name);

    switch (histogramType()) {
    case HistogramType::Summary:
      generateSummaryOutput(metric_family, histograms);
      break;
    case HistogramType::ClassicHistogram:
      generateHistogramOutput(metric_family, histograms);
      break;
    case HistogramType::NativeHistogram:
      generateNativeHistogramOutput(metric_family, histograms);
      break;
    }

    writeDelimitedMessage(metric_family, output);
  }

private:
  // Helper method to add labels to a metric from the fixed tags that the metric does not
  // override, followed by the metric's own tags.
  void addLabelsToMetric(io::prometheus::client::Metric* metric,
                         std::vector<Stats::Tag>&& tags) const {
    for (auto& tag : tags) {
      sanitizeNameInPlace(tag.name_);
    }
    const Stats::TagSpan fixed_tags = sanitizedFixedTags();
    metric->mutable_label()->Reserve(fixed_tags.size() + tags.size());
    for (const Stats::Tag& fixed_tag : fixed_tags) {
      if (!Stats::hasTag(tags, fixed_tag.name_)) {
        auto* label = metric->add_label();
        label->set_name(fixed_tag.name_);
        label->set_value(sanitizeValue(fixed_tag.value_));
      }
    }
    for (auto& tag : tags) {
      auto* label = metric->add_label();
      label->set_name(std::move(tag.name_));
      label->set_value(sanitizeValue(tag.value_));
    }
  }

  template <class StatType>
  void generateNumericOutput(Buffer::Instance& output,
                             const std::vector<CapturedMetric<StatType>>& metrics,
                             const std::string& prefixed_tag_extracted_name,
                             io::prometheus::client::MetricType type) const {
    ASSERT(!metrics.empty());

    io::prometheus::client::MetricFamily metric_family;
    metric_family.set_name(prefixed_tag_extracted_name);
    metric_family.set_type(type);
    metric_family.mutable_metric()->Reserve(metrics.size());

    for (const auto& captured : metrics) {
      auto* prom_metric = metric_family.add_metric();
      addLabelsToMetric(prom_metric, captured.metric_->tags());

      // Set value based on type
      if (type == io::prometheus::client::MetricType::COUNTER) {
        auto* counter = prom_metric->mutable_counter();
        counter->set_value(captured.value_);
      } else {
        auto* gauge = prom_metric->mutable_gauge();
        gauge->set_value(captured.value_);
      }
    }

    writeDelimitedMessage(metric_family, output);
  }

  template <class StatType>
  void generateNumericOutput(Buffer::Instance& output, std::vector<StatType*>&& metrics,
                             const std::string& prefixed_tag_extracted_name,
                             io::prometheus::client::MetricType type) const {
    ASSERT(!metrics.empty());

    io::prometheus::client::MetricFamily metric_family;
    metric_family.set_name(prefixed_tag_extracted_name);
    metric_family.set_type(type);
    metric_family.mutable_metric()->Reserve(metrics.size());

    for (auto* metric : metrics) {
      auto* prom_metric = metric_family.add_metric();

      uint64_t value = metric->value();
      addLabelsToMetric(prom_metric, metric->getAndClearTags());

      // Set value based on type
      if (type == io::prometheus::client::MetricType::COUNTER) {
        auto* counter = prom_metric->mutable_counter();
        counter->set_value(value);
      } else {
        auto* gauge = prom_metric->mutable_gauge();
        gauge->set_value(value);
      }
    }

    writeDelimitedMessage(metric_family, output);
  }

  void generateHistogramOutput(io::prometheus::client::MetricFamily& metric_family,
                               const std::vector<const Stats::ParentHistogram*>& histograms) const {
    metric_family.set_type(io::prometheus::client::MetricType::HISTOGRAM);
    metric_family.mutable_metric()->Reserve(histograms.size());

    for (const auto* histogram : histograms) {
      auto* metric = metric_family.add_metric();
      addLabelsToMetric(metric, histogram->tags());

      const Stats::HistogramStatistics& stats = histogram->cumulativeStatistics();
      Stats::ConstSupportedBuckets& supported_buckets = stats.supportedBuckets();
      const std::vector<uint64_t>& computed_buckets = stats.computedBuckets();

      auto* prom_histogram = metric->mutable_histogram();
      prom_histogram->set_sample_count(stats.sampleCount());
      prom_histogram->set_sample_sum(stats.sampleSum());

      prom_histogram->mutable_bucket()->Reserve(supported_buckets.size());
      for (size_t i = 0; i < supported_buckets.size(); ++i) {
        auto* bucket = prom_histogram->add_bucket();
        bucket->set_upper_bound(supported_buckets[i]);
        bucket->set_cumulative_count(computed_buckets[i]);
      }
    }
  }

  void generateSummaryOutput(io::prometheus::client::MetricFamily& metric_family,
                             const std::vector<const Stats::ParentHistogram*>& histograms) const {
    metric_family.set_type(io::prometheus::client::MetricType::SUMMARY);
    metric_family.mutable_metric()->Reserve(histograms.size());

    for (const auto* histogram : histograms) {
      auto* metric = metric_family.add_metric();
      addLabelsToMetric(metric, histogram->tags());

      const Stats::HistogramStatistics& stats = histogram->intervalStatistics();
      Stats::ConstSupportedBuckets& supported_quantiles = stats.supportedQuantiles();
      const std::vector<double>& computed_quantiles = stats.computedQuantiles();

      auto* summary = metric->mutable_summary();
      summary->set_sample_count(stats.sampleCount());
      summary->set_sample_sum(stats.sampleSum());

      summary->mutable_quantile()->Reserve(supported_quantiles.size());
      for (size_t i = 0; i < supported_quantiles.size(); ++i) {
        auto* quantile = summary->add_quantile();
        quantile->set_quantile(supported_quantiles[i]);
        quantile->set_value(computed_quantiles[i]);
      }
    }
  }

  // Set zero threshold - values below this go in zero bucket.
  // Since Histogram::recordValue() only accepts integers, the minimum non-zero value is 1.
  // Setting threshold to 0.5 ensures:
  // - Zeros go to zero bucket (0 < 0.5)
  // - Values >= 1 get positive bucket indices (1 > 0.5).
  // Using 0.5 avoids interpolation issues at bucket boundaries that occur with 1.0.
  // For Percent unit histograms, values are scaled by 1/PercentScale, so the threshold
  // must also be scaled accordingly.
  static constexpr double kNativeHistogramZeroThreshold = 0.5;

  static constexpr double nativeHistogramZeroThreshold(Stats::Histogram::Unit unit) {
    return (unit == Stats::Histogram::Unit::Percent)
               ? (kNativeHistogramZeroThreshold / Stats::Histogram::PercentScale)
               : kNativeHistogramZeroThreshold;
  }

  /**
   * Generates Prometheus native histogram output from Envoy's circllhist histograms.
   *
   * References for Prometheus native histogram format:
   *
   * https://prometheus.io/docs/specs/native_histograms/
   * https://docs.google.com/document/d/1VhtB_cGnuO2q_zqEMgtoaLDvJ_kFSXRXoE0Wo74JlSY/edit?tab=t.0
   *
   * Envoy uses circllhist (a log-linear histogram library) internally, which provides ~90 buckets
   * per order of magnitude with very high precision. Prometheus native histograms use exponential
   * buckets with base = 2^(2^(-schema)), where schema ranges from -4 (coarsest, 16x per bucket)
   * to 8 (finest, ~0.27% width per bucket).
   *
   * This code tries to map as accurately as possible from one format to the other.
   */
  void generateNativeHistogramOutput(
      io::prometheus::client::MetricFamily& metric_family,
      const std::vector<const Stats::ParentHistogram*>& histograms) const {
    metric_family.set_type(io::prometheus::client::MetricType::HISTOGRAM);

    for (const auto* histogram : histograms) {
      const Stats::HistogramStatistics& stats = histogram->cumulativeStatistics();

      auto* metric = metric_family.add_metric();
      addLabelsToMetric(metric, histogram->tags());

      auto* proto_histogram = metric->mutable_histogram();

      // Handle empty histogram case early to avoid unnecessary work.
      // Add a no-op span (offset 0, length 0) to distinguish from classic histograms.
      if (stats.sampleCount() == 0) {
        proto_histogram->set_schema(3); // Default schema
        proto_histogram->set_zero_count(0);
        auto* span = proto_histogram->add_positive_span();
        span->set_offset(0);
        span->set_length(0);
        continue;
      }

      proto_histogram->set_sample_count(stats.sampleCount());
      proto_histogram->set_sample_sum(stats.sampleSum());

      const double zero_threshold = nativeHistogramZeroThreshold(histogram->unit());
      proto_histogram->set_zero_threshold(zero_threshold);

      const auto detailed_buckets = histogram->detailedTotalBuckets();
      const auto [schema, needed_indices] = chooseNativeHistogramSchema(
          detailed_buckets, native_histogram_max_buckets_, zero_threshold);
      proto_histogram->set_schema(schema);

      // Count samples below zero_threshold as zero bucket
      const uint64_t zero_count = histogram->cumulativeCountLessThanOrEqualToValue(zero_threshold);
      proto_histogram->set_zero_count(zero_count);
      uint64_t prev_cumulative = zero_count;

      // Process needed indices and encode directly to protobuf spans and deltas.
      // We iterate over needed_indices, query cumulative counts, and build the
      // span/delta encoding.
      int32_t prev_nonzero_index = 0;
      int64_t prev_count = 0;
      bool first_nonzero = true;
      io::prometheus::client::BucketSpan* current_span = nullptr;
      uint32_t span_length = 0;

      proto_histogram->mutable_positive_delta()->Reserve(needed_indices.size());
      for (int32_t idx : needed_indices) {
        // The upper bound of bucket idx is base^idx = 2^(idx * 2^-schema). `ldexp()` is exact and
        // exp2() of an integer is an exact power of two, so bounds that are powers of two are
        // exact. std::pow(base, idx) can land just below them, putting a value on the bound in the
        // next bucket.
        const double upper_bound = std::exp2(std::ldexp(static_cast<double>(idx), -schema));
        uint64_t cumulative = histogram->cumulativeCountLessThanOrEqualToValue(upper_bound);
        uint64_t bucket_count = cumulative - prev_cumulative;
        prev_cumulative = cumulative;

        if (bucket_count == 0) {
          continue; // Skip zero-count buckets; gaps are handled by span encoding
        }

        const bool need_new_span = first_nonzero || (idx != prev_nonzero_index + 1);
        if (need_new_span) {
          if (current_span != nullptr) {
            // Finalize previous span if exists
            current_span->set_length(span_length);
          }

          current_span = proto_histogram->add_positive_span();
          if (first_nonzero) {
            current_span->set_offset(idx); // Offset from 0 for first span
            first_nonzero = false;
          } else {
            current_span->set_offset(idx - prev_nonzero_index - 1); // Gap from previous span
          }
          span_length = 0;
        }

        // Add delta-encoded count: the format takes the difference from the previous bucket
        // value, assuming that adjacent buckets often have similar values, and small numbers
        // encode smaller as protobuf varint.
        int64_t delta = static_cast<int64_t>(bucket_count) - prev_count;
        proto_histogram->add_positive_delta(delta);

        prev_nonzero_index = idx;
        prev_count = static_cast<int64_t>(bucket_count);
        span_length++;
      }

      if (current_span != nullptr) {
        current_span->set_length(span_length);
      }
    }
  }

  // Choose the highest-resolution schema that keeps the bucket count within max_buckets.
  // Returns both the schema and the computed bucket indices to avoid recomputing them.
  static std::pair<int8_t, std::set<int32_t>>
  chooseNativeHistogramSchema(const std::vector<Stats::ParentHistogram::Bucket>& detailed_buckets,
                              uint32_t max_buckets, double zero_threshold) {
    // Schema ranges from -4 (coarsest: 16x per bucket) to 8 (finest: ~0.27% per bucket). However,
    // we cap at schema 5 because circllhist has ~90 buckets per decade, which translates to ~27
    // buckets per doubling. This resolution falls between schema 4 (16 buckets/doubling) and schema
    // 5 (32 buckets/doubling). Using schemas higher than 5 would create artificial precision via
    // interpolation, not real accuracy gains.
    //
    // The default schema used is 4. Often schema 5 is more precision than is required, and because
    // the underlying data is at an accuracy between schemas 4 and 5, choose the lower value to
    // reduce resource usage.

    // Uncomment and use this if schema is every directly specified.
    // constexpr int8_t kSchemaMax = 5;

    constexpr int8_t kSchemaMin = -4;
    constexpr int8_t kSchemaDefault = 4;

    for (int8_t schema = kSchemaDefault; schema >= kSchemaMin; --schema) {
      std::optional<std::set<int32_t>> indices = nativeHistogramBucketIndicesFromHistogramBuckets(
          detailed_buckets, schema, zero_threshold, max_buckets);
      // If it doesn't have a value, that means it exceeded `max_buckets`.
      if (indices.has_value()) {
        return {schema, std::move(*indices)};
      }
    }
    // Fallback if nothing fits - compute indices at coarsest schema without limit
    return {kSchemaMin, nativeHistogramBucketIndicesFromHistogramBuckets(detailed_buckets,
                                                                         kSchemaMin, zero_threshold)
                            .value()};
  }

  // For the vector of histogram buckets, return the set of all native histogram indices that
  // cover any part of the range of any of the buckets.
  //
  // If max_buckets is provided and the limit would be exceeded, returns nullopt.
  static std::optional<std::set<int32_t>> nativeHistogramBucketIndicesFromHistogramBuckets(
      const std::vector<Stats::ParentHistogram::Bucket>& buckets, int8_t schema,
      double zero_threshold, std::optional<uint32_t> max_buckets = std::nullopt) {
    std::set<int32_t> indices;

    for (const auto& bucket : buckets) {
      ASSERT(bucket.count_ > 0, "unexpected empty bucket");
      const double upper_bound = bucket.lower_bound_ + bucket.width_;
      if (upper_bound <= zero_threshold) {
        continue; // Entire bucket is in zero bucket range
      }

      ASSERT(bucket.lower_bound_ >= 0, "Envoy histograms only have unsigned integers recorded.");

      // Clamp lower bound to zero_threshold to prevent log(0).
      const double effective_lower = std::max(bucket.lower_bound_, zero_threshold);
      // Prometheus bucket i covers (base^(i-1), base^i], so value v is in bucket
      // ceil(log2(v) * 2^schema). log2() of a power of two and the `ldexp()` scaling are both
      // exact, so a value exactly on a boundary maps to the bucket it is the upper bound of.
      const int32_t lower_index =
          static_cast<int32_t>(std::ceil(std::ldexp(std::log2(effective_lower), schema)));
      const int32_t upper_index =
          static_cast<int32_t>(std::ceil(std::ldexp(std::log2(upper_bound), schema)));

      for (int32_t idx = lower_index; idx <= upper_index; ++idx) {
        indices.insert(idx);

        // Early termination if we've exceeded the limit
        if (max_buckets.has_value() && indices.size() > *max_buckets) {
          return std::nullopt;
        }
      }
    }

    return indices;
  }

  // Write a varint-length-delimited protobuf message to the buffer.
  void writeDelimitedMessage(const Protobuf::MessageLite& message, Buffer::Instance& output) const {
    constexpr size_t kMaxVarintLength = 10; // This is documented, but not exported as a constant.

    const size_t length = message.ByteSizeLong();
    auto reservation = output.reserveSingleSlice(length + kMaxVarintLength);
    uint8_t* const reservation_start = reinterpret_cast<uint8_t*>(reservation.slice().mem_);

    uint8_t* const end_of_varint =
        Protobuf::io::CodedOutputStream::WriteVarint64ToArray(length, reservation_start);
    std::ignore = message.SerializeWithCachedSizesToArray(end_of_varint);

    ASSERT(end_of_varint >= reservation_start);
    const size_t varint_size = end_of_varint - reservation_start;
    ASSERT(varint_size <= kMaxVarintLength);
    reservation.commit(varint_size + length);
  }

  uint32_t native_histogram_max_buckets_{kDefaultMaxNativeHistogramBuckets};
};

/*
 * From
 * https://github.com/prometheus/docs/blob/master/content/docs/instrumenting/exposition_formats.md#grouping-and-sorting:
 *
 * All lines for a given metric must be provided as one single group, with the optional HELP and
 * TYPE lines first (in no particular order). Beyond that, reproducible sorting in repeated
 * expositions is preferred but not required, i.e. do not sort if the computational cost is
 * prohibitive.
 *
 * So all metrics of a stat type are grouped by their tag-extracted name up front, and each group is
 * rendered as a whole. The metrics inside a group are only sorted when the group is rendered, which
 * spreads most of the cost across chunks.
 *
 * Counter and gauge values are captured while grouping, so the values of one response are read
 * together rather than when each chunk is rendered. Reading the value there is cheap, as the
 * metric is already being visited.
 */
template <class StatType>
class StatFamilies : public PrometheusStatsFormatter::ChunkedRenderer::MetricFamilies {
public:
  // for_each(fn) calls fn(const StatType&) for every metric. With dedup, it may call fn more than
  // once for the same metric. The metrics must stay alive until this object is destroyed.
  template <class ForEachFn>
  StatFamilies(ForEachFn for_each, const StatsParams& params, bool dedup)
      : sort_(!params.unordered_), dedup_(dedup) {
    // Unsorted collections of dumb-pointers: ownership is held by the caller throughout.
    absl::flat_hash_map<Stats::StatName, Group> groups;
    for_each([&](const StatType& metric) {
      // There should only be one symbol table for all of the stats in the admin
      // interface. If this assumption changes, the name comparisons in this class
      // will have to change to compare to convert all StatNames to strings before
      // comparison.
      if (symbol_table_ == nullptr) {
        symbol_table_ = &metric.constSymbolTable();
      }
      ASSERT(symbol_table_ == &metric.constSymbolTable());
      if (!params.shouldShowMetric(metric)) {
        return;
      }
      groups[metric.tagExtractedStatName()].push_back(makeEntry(metric));
    });

    families_.reserve(groups.size());
    for (auto& [name, group] : groups) {
      families_.emplace_back(name, std::move(group));
    }
    // symbol_table_ is only set if there was at least one metric.
    if (sort_ && !families_.empty()) {
      Stats::StatNameLessThan comp(*symbol_table_);
      std::sort(families_.begin(), families_.end(),
                [&comp](const Family& a, const Family& b) { return comp(a.first, b.first); });
    }
  }

  bool done() const override { return next_group_index_ == families_.size(); }

  uint64_t renderNext(Buffer::Instance& response,
                      const PrometheusStatsFormatter::OutputFormat& output_format,
                      const Stats::CustomStatNamespaces& custom_namespaces) override {
    ASSERT(!done());
    auto& [name, group] = families_[next_group_index_++];
    const std::optional<std::string> prefixed_tag_extracted_name =
        PrometheusStatsFormatter::metricName(symbol_table_->toString(name), custom_namespaces);
    if (!prefixed_tag_extracted_name.has_value()) {
      Group().swap(group);
      return 0;
    }

    // Sort before producing the final output to satisfy the "preferred" ordering from the
    // prometheus spec: metrics will be sorted by their tags' textual representation, which will
    // be consistent across calls.
    if (sort_) {
      std::sort(group.begin(), group.end(), [](const Entry& a, const Entry& b) {
        return MetricLessThan()(metricOf(a), metricOf(b));
      });
    } else if (dedup_) {
      // Only to make the duplicates adjacent.
      std::sort(group.begin(), group.end(), [](const Entry& a, const Entry& b) {
        return std::less<const StatType*>()(metricOf(a), metricOf(b));
      });
    }
    if (dedup_) {
      // A metric is collected once per scope that holds it, e.g. "a.b.c" is held by both a scope
      // "a" that created "b.c" and a scope "a.b" that created "c". Distinct metrics never have the
      // same name, so the copies are adjacent after the sort by name too. The copies are compared
      // by metric only, as their captured values may differ if read at different times.
      auto same_metric = [](const Entry& a, const Entry& b) { return metricOf(a) == metricOf(b); };
      group.erase(std::unique(group.begin(), group.end(), same_metric), group.end());
    }

    output_format.generateOutput(response, group, prefixed_tag_extracted_name.value());
    Group().swap(group);
    return 1;
  }

private:
  static constexpr bool kCaptureValue =
      std::is_same_v<StatType, Stats::Counter> || std::is_same_v<StatType, Stats::Gauge>;
  using Entry = std::conditional_t<kCaptureValue, CapturedMetric<StatType>, const StatType*>;

  static Entry makeEntry(const StatType& metric) {
    if constexpr (kCaptureValue) {
      return {&metric, metric.value()};
    } else {
      return &metric;
    }
  }

  static const StatType* metricOf(const Entry& entry) {
    if constexpr (kCaptureValue) {
      return entry.metric_;
    } else {
      return entry;
    }
  }

  using Group = std::vector<Entry>;
  using Family = std::pair<Stats::StatName, Group>;

  const bool sort_;
  const bool dedup_;
  const Stats::SymbolTable* symbol_table_{};
  std::vector<Family> families_;
  size_t next_group_index_{0};
};

// Makes a StatFamilies for_each over the metrics of a snapshot.
template <class StatType>
auto forEachInSnapshot(const std::vector<Stats::RefcountPtr<StatType>>& metrics) {
  return [&metrics](const auto& fn) {
    for (const auto& metric : metrics) {
      fn(*metric);
    }
  };
}

// Makes a StatFamilies for_each over the metrics of the scopes. The scope lock is only held while
// copying the metric pointers of each scope, not while filtering and grouping them, so that worker
// threads creating stats are blocked as briefly as possible.
template <class StatType, class ScopeStatType = StatType>
auto forEachInScopes(const std::vector<Stats::ConstScopeSharedPtr>& scopes) {
  return [&scopes](const auto& fn) {
    std::vector<const ScopeStatType*> scope_metrics;
    const Stats::IterateFn<ScopeStatType> collect =
        [&scope_metrics](const Stats::RefcountPtr<ScopeStatType>& metric) -> bool {
      scope_metrics.push_back(metric.get());
      return true;
    };
    for (const Stats::ConstScopeSharedPtr& scope : scopes) {
      scope_metrics.clear();
      scope->iterate(collect);
      for (const ScopeStatType* metric : scope_metrics) {
        if constexpr (std::is_same_v<StatType, ScopeStatType>) {
          fn(*metric);
        } else if (const auto* typed_metric = dynamic_cast<const StatType*>(metric)) {
          // Scopes hand out histograms as Stats::Histogram, but only the parent histograms can be
          // rendered.
          fn(*typed_metric);
        }
      }
    }
  };
}

// Same as StatFamilies, but for the per-endpoint primitive metric snapshots, which are owned here.
template <class SnapshotType>
class PrimitiveFamilies : public PrometheusStatsFormatter::ChunkedRenderer::MetricFamilies {
public:
  PrimitiveFamilies(std::vector<SnapshotType>&& metrics, const StatsParams& params)
      : sort_(!params.unordered_), metrics_(std::move(metrics)) {
    absl::flat_hash_map<std::string, Group> groups;
    for (auto& metric : metrics_) {
      if (!params.shouldShowMetric(metric)) {
        continue;
      }
      groups[metric.tagExtractedName()].push_back(&metric);
    }

    families_.reserve(groups.size());
    for (auto& [name, group] : groups) {
      families_.emplace_back(name, std::move(group));
    }
    if (sort_) {
      std::sort(families_.begin(), families_.end(),
                [](const Family& a, const Family& b) { return a.first < b.first; });
    }
  }

  bool done() const override { return next_group_index_ == families_.size(); }

  uint64_t renderNext(Buffer::Instance& response,
                      const PrometheusStatsFormatter::OutputFormat& output_format,
                      const Stats::CustomStatNamespaces& custom_namespaces) override {
    ASSERT(!done());
    auto& [name, group] = families_[next_group_index_++];
    const std::optional<std::string> prefixed_tag_extracted_name =
        PrometheusStatsFormatter::metricName(std::move(name), custom_namespaces);
    if (!prefixed_tag_extracted_name.has_value()) {
      Group().swap(group);
      return 0;
    }

    // Sort before producing the final output to satisfy the "preferred" ordering from the
    // prometheus spec: metrics will be sorted by their tags' textual representation, which will
    // be consistent across calls.
    if (sort_) {
      std::sort(group.begin(), group.end(), PrimitiveMetricSnapshotLessThan());
    }

    output_format.generateOutput(response, std::move(group), prefixed_tag_extracted_name.value());
    Group().swap(group);
    return 1;
  }

private:
  using Group = std::vector<SnapshotType*>;
  using Family = std::pair<std::string, Group>;

  const bool sort_;
  // Owns the snapshots which the groups point into. It is not modified after construction.
  std::vector<SnapshotType> metrics_;
  std::vector<Family> families_;
  size_t next_group_index_{0};
};

// Determine the format based on Accept header, using first-match priority.
// Per HTTP spec, clients SHOULD send media types in priority order.
// Text format is only selected if explicitly requested as version 0.0.4 or as fallback.
// Returns true if protobuf format should be used, false for text format.
bool useProtobufFormat(const StatsParams& params, const Http::RequestHeaderMap& headers) {
  bool use_protobuf = false; // Default to using the text format.

  if (auto prom_format = params.query_.getFirstValue("prom_protobuf"); prom_format.has_value()) {
    return true;
  }

  // Iterate through Accept headers in order and find the first supported format
  headers.get(Http::CustomHeaders::get().Accept)
      .iterate([&](const Http::HeaderEntry& accept_header) -> Http::HeaderMap::Iterate {
        absl::string_view accept_value = accept_header.value().getStringView();

        // Split by comma to handle multiple media types in one header
        std::vector<absl::string_view> media_types = absl::StrSplit(accept_value, ',');

        for (absl::string_view entry : media_types) {
          // Strip leading/trailing whitespace
          entry = absl::StripAsciiWhitespace(entry);

          // Extract the media type (before any semicolon)
          size_t semicolon_pos = entry.find(';');
          absl::string_view media_type =
              (semicolon_pos != absl::string_view::npos) ? entry.substr(0, semicolon_pos) : entry;

          if (media_type == "application/vnd.google.protobuf") {
            use_protobuf = true;
            return Http::HeaderMap::Iterate::Break;
          }

          if (media_type == "text/plain") {
            use_protobuf = false;
            return Http::HeaderMap::Iterate::Break;
          }
        }
        return Http::HeaderMap::Iterate::Continue;
      });

  // If no match found, default to text format for backward compatibility
  return use_protobuf;
}

} // namespace

std::string PrometheusStatsFormatter::formattedTags(std::vector<Stats::Tag>&& tags,
                                                    Stats::TagSpan sanitized_fixed_tags) {
  for (Stats::Tag& tag : tags) {
    sanitizeNameInPlace(tag.name_);
  }
  std::vector<std::string> buf;
  buf.reserve(sanitized_fixed_tags.size() + tags.size());
  for (const Stats::Tag& fixed_tag : sanitized_fixed_tags) {
    if (!Stats::hasTag(tags, fixed_tag.name_)) {
      buf.push_back(fmt::format("{}=\"{}\"", fixed_tag.name_, sanitizeValue(fixed_tag.value_)));
    }
  }
  for (const Stats::Tag& tag : tags) {
    buf.push_back(fmt::format("{}=\"{}\"", tag.name_, sanitizeValue(tag.value_)));
  }
  return absl::StrJoin(buf, ",");
}

absl::Status PrometheusStatsFormatter::validateParams(const StatsParams& params,
                                                      const Http::RequestHeaderMap& headers) {
  absl::Status result;
  switch (params.histogram_buckets_mode_) {
  case Utility::HistogramBucketsMode::Summary:
  case Utility::HistogramBucketsMode::Unset:
  case Utility::HistogramBucketsMode::Cumulative:
    result = absl::OkStatus();
    break;
  case Utility::HistogramBucketsMode::PrometheusNative:
    if (useProtobufFormat(params, headers)) {
      result = absl::OkStatus();
    } else {
      result = absl::InvalidArgumentError("unsupported prometheusnative histogram type when not "
                                          "using protobuf exposition format");
    }
    break;
  case Utility::HistogramBucketsMode::Detailed:
  case Utility::HistogramBucketsMode::Disjoint:
    result = absl::InvalidArgumentError("unsupported prometheus histogram bucket mode");
    break;
  }
  return result;
}

std::optional<std::string>
PrometheusStatsFormatter::metricName(std::string&& extracted_name,
                                     const Stats::CustomStatNamespaces& custom_namespaces) {
  const std::optional<absl::string_view> custom_namespace_stripped =
      custom_namespaces.stripRegisteredPrefix(extracted_name);
  if (custom_namespace_stripped.has_value()) {
    // This case the name has a custom namespace, and it is a custom metric.
    const std::string sanitized_name = sanitizeName(custom_namespace_stripped.value());
    // We expose these metrics without modifying (e.g. without "envoy_"),
    // so we have to check the "user-defined" stat name complies with the Prometheus naming
    // convention. Specifically the name must start with the "[a-zA-Z_]" pattern.
    // All the characters in sanitized_name are already in "[a-zA-Z0-9_]" pattern
    // thanks to sanitizeName above, so the only thing we have to do is check
    // if it does not start with digits.
    if (sanitized_name.empty() || absl::ascii_isdigit(sanitized_name.front())) {
      return std::nullopt;
    }
    return sanitized_name;
  }

  // If it does not have a custom namespace, add namespacing prefix to avoid conflicts, as per best
  // practice: https://prometheus.io/docs/practices/naming/#metric-names Also, naming conventions on
  // https://prometheus.io/docs/concepts/data_model/
  sanitizeNameInPlace(extracted_name);
  return absl::StrCat("envoy_", extracted_name);
}

void PrometheusStatsFormatter::OutputFormat::setFixedTags(Stats::TagSpan fixed_tags) {
  sanitized_fixed_tags_.clear();
  sanitized_fixed_tags_.reserve(fixed_tags.size());
  for (const Stats::Tag& fixed_tag : fixed_tags) {
    std::string name = fixed_tag.name_;
    sanitizeNameInPlace(name);
    // Keep the first of the fixed tags whose names collide once sanitized, e.g. "c-d" and "c.d".
    if (!Stats::hasTag(sanitized_fixed_tags_, name)) {
      sanitized_fixed_tags_.push_back(Stats::Tag{std::move(name), fixed_tag.value_});
    }
  }
}

namespace {

void configureOutputFormat(PrometheusStatsFormatter::OutputFormat& output_format,
                           const StatsParams& params, Stats::TagSpan fixed_tags) {
  using OutputFormat = PrometheusStatsFormatter::OutputFormat;
  OutputFormat::HistogramType hist_type;

  // Validation of bucket modes is handled separately.
  switch (params.histogram_buckets_mode_) {
  case Utility::HistogramBucketsMode::Summary:
    hist_type = OutputFormat::HistogramType::Summary;
    break;
  case Utility::HistogramBucketsMode::Unset:
  case Utility::HistogramBucketsMode::Cumulative:
    hist_type = OutputFormat::HistogramType::ClassicHistogram;
    break;
  case Utility::HistogramBucketsMode::PrometheusNative:
    hist_type = OutputFormat::HistogramType::NativeHistogram;
    break;
  // "Detailed" and "Disjoint" don't make sense for prometheus histogram semantics. These types were
  // have been filtered out in validateParams().
  case Utility::HistogramBucketsMode::Detailed:
  case Utility::HistogramBucketsMode::Disjoint:
    hist_type = OutputFormat::HistogramType::ClassicHistogram;
    IS_ENVOY_BUG("unsupported prometheus histogram bucket mode");
    break;
  }

  output_format.setHistogramType(hist_type);
  output_format.setFixedTags(fixed_tags);
}

} // namespace

PrometheusStatsFormatter::ChunkedRenderer::ChunkedRenderer(
    const std::vector<Stats::CounterSharedPtr>& counters,
    const std::vector<Stats::GaugeSharedPtr>& gauges,
    const std::vector<Stats::ParentHistogramSharedPtr>& histograms,
    const std::vector<Stats::TextReadoutSharedPtr>& text_readouts,
    const Upstream::ClusterManager& cluster_manager, const StatsParams& params,
    const Stats::CustomStatNamespaces& custom_namespaces, OutputFormat& output_format,
    Stats::TagSpan fixed_tags)
    : custom_namespaces_(custom_namespaces), output_format_(output_format) {
  configureOutputFormat(output_format, params, fixed_tags);
  phases_.push_back(
      std::make_unique<StatFamilies<Stats::Counter>>(forEachInSnapshot(counters), params, false));
  phases_.push_back(
      std::make_unique<StatFamilies<Stats::Gauge>>(forEachInSnapshot(gauges), params, false));
  phases_.push_back(std::make_unique<StatFamilies<Stats::TextReadout>>(
      forEachInSnapshot(text_readouts), params, false));
  phases_.push_back(std::make_unique<StatFamilies<Stats::ParentHistogram>>(
      forEachInSnapshot(histograms), params, false));
  addHostMetricPhases(cluster_manager, params);
}

PrometheusStatsFormatter::ChunkedRenderer::ChunkedRenderer(
    const std::vector<Stats::ConstScopeSharedPtr>& scopes,
    const Upstream::ClusterManager& cluster_manager, const StatsParams& params,
    const Stats::CustomStatNamespaces& custom_namespaces, OutputFormat& output_format,
    Stats::TagSpan fixed_tags)
    : custom_namespaces_(custom_namespaces), output_format_(output_format) {
  configureOutputFormat(output_format, params, fixed_tags);
  phases_.push_back(std::make_unique<StatFamilies<Stats::Counter>>(
      forEachInScopes<Stats::Counter>(scopes), params, true));
  phases_.push_back(std::make_unique<StatFamilies<Stats::Gauge>>(
      forEachInScopes<Stats::Gauge>(scopes), params, true));
  if (params.prometheus_text_readouts_) {
    phases_.push_back(std::make_unique<StatFamilies<Stats::TextReadout>>(
        forEachInScopes<Stats::TextReadout>(scopes), params, true));
  }
  phases_.push_back(std::make_unique<StatFamilies<Stats::ParentHistogram>>(
      forEachInScopes<Stats::ParentHistogram, Stats::Histogram>(scopes), params, true));
  addHostMetricPhases(cluster_manager, params);
}

void PrometheusStatsFormatter::ChunkedRenderer::addHostMetricPhases(
    const Upstream::ClusterManager& cluster_manager, const StatsParams& params) {
  // Note: This assumes that there is no overlap in stat name between per-endpoint stats and all
  // other stats. If this is not true, then the counters/gauges for per-endpoint need to be combined
  // with the above counter/gauge calls so that stats can be properly grouped.
  //
  // The cluster manager may only be read here: the snapshots are copied so that rendering can
  // happen later.
  std::vector<Stats::PrimitiveCounterSnapshot> host_counters;
  std::vector<Stats::PrimitiveGaugeSnapshot> host_gauges;
  Upstream::HostUtility::forEachHostMetric(
      cluster_manager,
      [&](Stats::PrimitiveCounterSnapshot&& metric) {
        host_counters.emplace_back(std::move(metric));
      },
      [&](Stats::PrimitiveGaugeSnapshot&& metric) { host_gauges.emplace_back(std::move(metric)); });
  phases_.push_back(std::make_unique<PrimitiveFamilies<Stats::PrimitiveCounterSnapshot>>(
      std::move(host_counters), params));
  phases_.push_back(std::make_unique<PrimitiveFamilies<Stats::PrimitiveGaugeSnapshot>>(
      std::move(host_gauges), params));
}

PrometheusStatsFormatter::ChunkedRenderer::~ChunkedRenderer() = default;

bool PrometheusStatsFormatter::ChunkedRenderer::advance() {
  while (phase_index_ < phases_.size() && phases_[phase_index_]->done()) {
    ++phase_index_;
  }
  return phase_index_ < phases_.size();
}

bool PrometheusStatsFormatter::ChunkedRenderer::nextChunk(Buffer::Instance& response,
                                                          uint64_t chunk_size) {
  const uint64_t starting_length = response.length();
  while (advance()) {
    metric_name_count_ +=
        phases_[phase_index_]->renderNext(response, output_format_, custom_namespaces_);
    if (response.length() - starting_length >= chunk_size) {
      return advance();
    }
  }
  return false;
}

std::unique_ptr<PrometheusStatsFormatter::OutputFormat>
PrometheusStatsFormatter::makeOutputFormat(const StatsParams& params,
                                           const Http::RequestHeaderMap& request_headers,
                                           Http::ResponseHeaderMap& response_headers) {
  if (!useProtobufFormat(params, request_headers)) {
    return std::make_unique<TextFormat>();
  }
  response_headers.setReferenceContentType(
      "application/vnd.google.protobuf; "
      "proto=io.prometheus.client.MetricFamily; encoding=delimited");
  return std::make_unique<ProtobufFormat>(params.native_histogram_max_buckets_);
}

uint64_t PrometheusStatsFormatter::generateWithOutputFormat(
    const std::vector<Stats::CounterSharedPtr>& counters,
    const std::vector<Stats::GaugeSharedPtr>& gauges,
    const std::vector<Stats::ParentHistogramSharedPtr>& histograms,
    const std::vector<Stats::TextReadoutSharedPtr>& text_readouts,
    const Upstream::ClusterManager& cluster_manager, Buffer::Instance& response,
    const StatsParams& params, const Stats::CustomStatNamespaces& custom_namespaces,
    OutputFormat& output_format, Stats::TagSpan fixed_tags) {
  ChunkedRenderer renderer(counters, gauges, histograms, text_readouts, cluster_manager, params,
                           custom_namespaces, output_format, fixed_tags);
  // Render everything in one chunk.
  while (renderer.nextChunk(response, std::numeric_limits<uint64_t>::max())) {
  }
  return renderer.metricNameCount();
}

uint64_t PrometheusStatsFormatter::statsAsPrometheusText(
    const std::vector<Stats::CounterSharedPtr>& counters,
    const std::vector<Stats::GaugeSharedPtr>& gauges,
    const std::vector<Stats::ParentHistogramSharedPtr>& histograms,
    const std::vector<Stats::TextReadoutSharedPtr>& text_readouts,
    const Upstream::ClusterManager& cluster_manager, Buffer::Instance& response,
    const StatsParams& params, const Stats::CustomStatNamespaces& custom_namespaces,
    Stats::TagSpan fixed_tags) {

  TextFormat output_format;
  return generateWithOutputFormat(counters, gauges, histograms, text_readouts, cluster_manager,
                                  response, params, custom_namespaces, output_format, fixed_tags);
}

uint64_t PrometheusStatsFormatter::statsAsPrometheusProtobuf(
    const std::vector<Stats::CounterSharedPtr>& counters,
    const std::vector<Stats::GaugeSharedPtr>& gauges,
    const std::vector<Stats::ParentHistogramSharedPtr>& histograms,
    const std::vector<Stats::TextReadoutSharedPtr>& text_readouts,
    const Upstream::ClusterManager& cluster_manager, Http::ResponseHeaderMap& response_headers,
    Buffer::Instance& response, const StatsParams& params,
    const Stats::CustomStatNamespaces& custom_namespaces, Stats::TagSpan fixed_tags) {

  response_headers.setReferenceContentType(
      "application/vnd.google.protobuf; "
      "proto=io.prometheus.client.MetricFamily; encoding=delimited");

  ProtobufFormat output_format(params.native_histogram_max_buckets_);
  return generateWithOutputFormat(counters, gauges, histograms, text_readouts, cluster_manager,
                                  response, params, custom_namespaces, output_format, fixed_tags);
}

uint64_t PrometheusStatsFormatter::statsAsPrometheus(
    const std::vector<Stats::CounterSharedPtr>& counters,
    const std::vector<Stats::GaugeSharedPtr>& gauges,
    const std::vector<Stats::ParentHistogramSharedPtr>& histograms,
    const std::vector<Stats::TextReadoutSharedPtr>& text_readouts,
    const Upstream::ClusterManager& cluster_manager, const Http::RequestHeaderMap& request_headers,
    Http::ResponseHeaderMap& response_headers, Buffer::Instance& response,
    const StatsParams& params, const Stats::CustomStatNamespaces& custom_namespaces,
    Stats::TagSpan fixed_tags) {

  return useProtobufFormat(params, request_headers)
             ? statsAsPrometheusProtobuf(counters, gauges, histograms, text_readouts,
                                         cluster_manager, response_headers, response, params,
                                         custom_namespaces, fixed_tags)
             : statsAsPrometheusText(counters, gauges, histograms, text_readouts, cluster_manager,
                                     response, params, custom_namespaces, fixed_tags);
}

} // namespace Server
} // namespace Envoy

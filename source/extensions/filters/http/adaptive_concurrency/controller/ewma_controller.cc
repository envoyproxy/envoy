#include "source/extensions/filters/http/adaptive_concurrency/controller/ewma_controller.h"

#include <algorithm>
#include <cmath>

#include "source/common/common/assert.h"
#include "source/common/protobuf/utility.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AdaptiveConcurrency {
namespace Controller {
namespace {

constexpr double FastDecayRateMultiplier = 30.0;
constexpr uint64_t MinRttSamples = 10;
constexpr auto PendingBatchLifetime = std::chrono::seconds(30);

uint32_t currentInflight(uint64_t state) { return static_cast<uint32_t>(state); }

uint32_t peakInflight(uint64_t state) { return static_cast<uint32_t>(state >> 32); }

uint64_t inflightState(uint32_t current, uint32_t peak) {
  return (static_cast<uint64_t>(peak) << 32) | current;
}

} // namespace

absl::StatusOr<std::shared_ptr<EwmaController>>
EwmaController::create(const Config& config, Event::Dispatcher& dispatcher,
                       const std::string& stats_prefix, Stats::Scope& scope,
                       TimeSource& time_source) {
  const uint32_t minimum = PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, min_concurrency_limit, 3);
  const uint32_t maximum = PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, max_concurrency_limit, 1000);
  const uint32_t initial = PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, initial_concurrency, minimum);
  if (initial < minimum || initial > maximum) {
    return absl::InvalidArgumentError("adaptive_concurrency: EWMA requires min_concurrency_limit "
                                      "<= initial_concurrency <= max_concurrency_limit");
  }
  return std::shared_ptr<EwmaController>(new EwmaController(
      config, dispatcher, stats_prefix, scope, time_source, minimum, initial, maximum));
}

EwmaController::EwmaController(const Config& config, Event::Dispatcher& dispatcher,
                               const std::string& stats_prefix, Stats::Scope& scope,
                               TimeSource& time_source, uint32_t minimum, uint32_t initial,
                               uint32_t maximum)
    : time_source_(time_source),
      stats_{ALL_EWMA_CONTROLLER_STATS(POOL_COUNTER_PREFIX(scope, stats_prefix),
                                       POOL_GAUGE_PREFIX(scope, stats_prefix))},
      interval_(PROTOBUF_GET_MS_OR_DEFAULT(config, concurrency_update_interval, 1000)),
      half_life_(config.has_half_life()
                     ? std::chrono::microseconds(
                           Protobuf::util::TimeUtil::DurationToMicroseconds(config.half_life()))
                     : std::chrono::seconds(300)),
      warmup_windows_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, warmup_windows, 10)),
      percentile_(PROTOBUF_PERCENT_TO_DOUBLE_OR_DEFAULT(config, sample_aggregate_percentile, 50) /
                  100.0),
      relative_buffer_(PROTOBUF_PERCENT_TO_DOUBLE_OR_DEFAULT(config, buffer, 25) / 100.0),
      minimum_(minimum), maximum_(maximum), limit_(initial), samples_(hist_fast_alloc(), hist_free),
      pending_samples_(hist_fast_alloc(), hist_free), window_start_(time_source.monotonicTime()),
      estimated_limit_(initial), timer_(dispatcher.createTimer([this]() {
        updateWindow();
        timer_->enableTimer(interval_);
      })) {
  stats_.concurrency_limit_.set(initial);
  timer_->enableTimer(interval_);
}

RequestForwardingAction EwmaController::forwardingDecision() {
  const auto limit = concurrencyLimit();
  auto state = inflight_and_peak_.load(std::memory_order_relaxed);
  while (currentInflight(state) < limit) {
    const uint32_t admitted = currentInflight(state) + 1;
    const auto next = inflightState(admitted, std::max(peakInflight(state), admitted));
    if (inflight_and_peak_.compare_exchange_weak(state, next, std::memory_order_relaxed)) {
      return RequestForwardingAction::Forward;
    }
  }
  stats_.rq_blocked_.inc();
  return RequestForwardingAction::Block;
}

void EwmaController::recordLatencySample(MonotonicTime rq_send_time) {
  const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
      time_source_.monotonicTime() - rq_send_time);
  absl::MutexLock lock(mutex_);
  releaseRequest();
  hist_insert(samples_.get(), elapsed.count(), 1);
}

void EwmaController::cancelLatencySample() { releaseRequest(); }

void EwmaController::releaseRequest() {
  // Decrement the low half only. Each admitted request is completed or cancelled once.
  const auto previous = inflight_and_peak_.fetch_sub(1, std::memory_order_relaxed);
  ASSERT(currentInflight(previous) > 0);
}

uint32_t EwmaController::takeInflightPeak() {
  auto state = inflight_and_peak_.load(std::memory_order_relaxed);
  while (true) {
    const uint32_t current = currentInflight(state);
    if (inflight_and_peak_.compare_exchange_weak(state, inflightState(current, current),
                                                 std::memory_order_relaxed)) {
      return peakInflight(state);
    }
  }
}

void EwmaController::updateWindow() {
  const auto now = time_source_.monotonicTime();
  const std::chrono::duration<double> elapsed = now - window_start_;
  window_start_ = now;

  auto baseline_elapsed = elapsed;
  double sample;
  bool has_demand;
  {
    absl::MutexLock lock(mutex_);
    // Close the histogram and the load observation together, even when no requests completed.
    has_demand = takeInflightPeak() >= estimated_limit_ / 2.0;
    const auto sample_count = hist_sample_count(samples_.get());
    const bool enough_window_samples = sample_count >= MinRttSamples;
    // Long requests can occupy every slot for several windows without completing. Keep
    // collecting samples under load, even when the limit has grown past its minimum.
    if (enough_window_samples || (!has_demand && now - pending_since_ >= PendingBatchLifetime)) {
      hist_clear(pending_samples_.get());
      pending_elapsed_ = {};
    }
    if (sample_count == 0) {
      return;
    }

    auto* observation = samples_.get();
    if (!enough_window_samples) {
      if (hist_sample_count(pending_samples_.get()) == 0) {
        pending_since_ = now;
      }
      hist_accumulate(pending_samples_.get(), &observation, 1);
      hist_clear(observation);
      pending_elapsed_ += elapsed;
      observation = pending_samples_.get();
      if (hist_sample_count(observation) < MinRttSamples) {
        return;
      }
      baseline_elapsed = pending_elapsed_;
      pending_elapsed_ = {};
    }
    hist_approx_quantile(observation, &percentile_, 1, &sample);
    hist_clear(observation);
  }

  sample = std::max(1.0, sample); // Keep sub-microsecond RTTs finite in the ratio below.
  updateBaseline(sample, baseline_elapsed);
  stats_.baseline_rtt_msecs_.set(baseline_us_ / 1000.0);
  stats_.sample_rtt_msecs_.set(sample / 1000.0);
  const double buffer = baseline_us_ * relative_buffer_;
  const double gradient = std::clamp((baseline_us_ + buffer) / sample, 0.5, 1.0);
  stats_.gradient_.set(gradient * 1000);

  // Only demand in the current window can trigger a limit update.
  if (!has_demand) {
    return;
  }
  // Keep the queue allowance below the 50% reduction available at the minimum gradient,
  // even at small limits. At estimates of 16 or more this is Gradient2's usual allowance.
  const double headroom = std::min(4.0, estimated_limit_ * 0.25);
  const double target = estimated_limit_ * gradient + headroom;
  estimated_limit_ = std::clamp(estimated_limit_ + 0.2 * (target - estimated_limit_),
                                static_cast<double>(minimum_), static_cast<double>(maximum_));
  limit_.store(static_cast<uint32_t>(estimated_limit_), std::memory_order_relaxed);
  stats_.concurrency_limit_.set(concurrencyLimit());
}

void EwmaController::updateBaseline(double sample, std::chrono::duration<double> elapsed) {
  if (warmup_count_ < warmup_windows_) {
    baseline_us_ += (sample - baseline_us_) / ++warmup_count_;
    return;
  }
  auto decay_time = elapsed;
  if (baseline_us_ > 2.0 * sample) {
    // At the threshold the distance to the sample is one sample RTT. Apply the faster rate
    // only until that point, even when the baseline crosses it within this window.
    const double half_lives_to_threshold = std::log2((baseline_us_ - sample) / sample);
    const std::chrono::duration<double> time_to_threshold =
        half_life_ * (half_lives_to_threshold / FastDecayRateMultiplier);
    decay_time += std::min(elapsed, time_to_threshold) * (FastDecayRateMultiplier - 1.0);
  }
  const double alpha = -std::expm1(-std::log(2.0) * decay_time / half_life_);
  baseline_us_ += alpha * (sample - baseline_us_);
}

} // namespace Controller
} // namespace AdaptiveConcurrency
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy

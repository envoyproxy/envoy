#include "contrib/peak_ewma/load_balancing_policies/source/host_data.h"

#include "source/common/common/assert.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace PeakEwma {

PeakEwmaHostLbPolicyData::PeakEwmaHostLbPolicyData(size_t max_samples, TimeSource& time_source)
    : max_samples_(max_samples), rtt_samples_(max_samples), timestamps_(max_samples),
      time_source_(time_source) {
  // Factory::loadConfig rejects a zero max_samples_per_host.
  ASSERT(max_samples > 0);
  // Vectors are initialized with max_samples atomic elements, each default-initialized to 0
}

void PeakEwmaHostLbPolicyData::onUpstreamRequestResult(
    const Upstream::UpstreamRequestResult& result) {
  // Without final response headers the latency says how long Envoy waited, not how fast the host
  // answered. It is short when the host resets right away, and a timeout would price a host that
  // recovers at the timeout, since an EWMA moves only when its host gets traffic.
  if (!result.response_code.has_value()) {
    return;
  }
  const double rtt_ms = std::chrono::duration<double, std::milli>(result.latency).count();
  if (rtt_ms <= 0.0) {
    return;
  }
  const uint64_t timestamp_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    time_source_.monotonicTime().time_since_epoch())
                                    .count();
  recordRttSample(rtt_ms, timestamp_ns);
}

void PeakEwmaHostLbPolicyData::recordRttSample(double rtt_ms, uint64_t timestamp_ns) {
  size_t index = write_index_.fetch_add(1) % max_samples_; // Use dynamic size
  rtt_samples_[index].store(rtt_ms);
  timestamps_[index].store(timestamp_ns);
}

std::pair<size_t, size_t> PeakEwmaHostLbPolicyData::getNewSampleRange() const {
  size_t current_write = write_index_.load();
  size_t last_processed = last_processed_index_.load();
  return {last_processed, current_write};
}

void PeakEwmaHostLbPolicyData::markSamplesProcessed(size_t processed_index) {
  last_processed_index_.store(processed_index);
}

void PeakEwmaHostLbPolicyData::updateEwma(double ewma_ms, uint64_t timestamp_ns) {
  current_ewma_ms_.store(ewma_ms);
  last_update_timestamp_.store(timestamp_ns);
}

} // namespace PeakEwma
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy

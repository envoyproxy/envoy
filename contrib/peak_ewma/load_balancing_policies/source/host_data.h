#pragma once

#include <atomic>
#include <cstdint>
#include <utility>
#include <vector>

#include "envoy/common/time.h"
#include "envoy/upstream/load_balancer.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace PeakEwma {

/**
 * Host-attached atomic ring buffer for RTT samples.
 *
 * Stores RTT samples and EWMA state directly in Host objects using atomic variables
 * for thread-safe access. Envoy records a sample for each attempt of an upstream HTTP request that
 * gets final response headers from the host, and the load balancers fold the samples into the EWMA.
 */
struct PeakEwmaHostLbPolicyData : public Upstream::HostLbPolicyData {
  bool receivesOrcaLoadReport() const override { return false; }
  bool receivesUpstreamRequestResult() const override { return true; }
  // Records the latency of an attempt that got final response headers as an RTT sample.
  void onUpstreamRequestResult(const Upstream::UpstreamRequestResult& result) override;

  PeakEwmaHostLbPolicyData(size_t max_samples, TimeSource& time_source);

  // Configurable buffer size (replaces kMaxSamples constant)
  const size_t max_samples_;

  // Atomic ring buffer for RTT samples (lock-free writes from any thread)
  std::vector<std::atomic<double>> rtt_samples_;
  std::vector<std::atomic<uint64_t>> timestamps_;

  // Index management (atomic for thread safety)
  std::atomic<size_t> write_index_{0};          // Recorders increment atomically
  std::atomic<size_t> last_processed_index_{0}; // Load balancers track processed

  // Current EWMA state (load balancers write and read)
  std::atomic<double> current_ewma_ms_{0.0};
  std::atomic<uint64_t> last_update_timestamp_{0};

  // Lock-free sample recording (called from any thread)
  void recordRttSample(double rtt_ms, uint64_t timestamp_ns);

  // Get range of new samples to process (called during load balancer aggregation)
  std::pair<size_t, size_t> getNewSampleRange() const;

  // Mark samples as processed (called during load balancer aggregation)
  void markSamplesProcessed(size_t processed_index);

  // Update EWMA atomically (called during load balancer aggregation)
  void updateEwma(double ewma_ms, uint64_t timestamp_ns);

  // Get current EWMA (workers read)
  double getEwmaRtt() const { return current_ewma_ms_.load(); }

private:
  // The cluster manager's time source, which outlives every host.
  TimeSource& time_source_;
};

} // namespace PeakEwma
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy

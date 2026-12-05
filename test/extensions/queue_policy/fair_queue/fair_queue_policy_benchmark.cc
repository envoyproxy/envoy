#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/type/metadata/v3/metadata.pb.h"

#include "source/common/config/metadata.h"
#include "source/common/memory/stats.h"
#include "source/extensions/queue_policy/fair_queue/fair_queue_policy.h"

#include "test/mocks/stream_info/mocks.h"

#include "absl/strings/str_cat.h"
#include "benchmark/benchmark.h"

namespace Envoy {
namespace Extensions {
namespace QueuePolicy {
namespace {

using ::testing::NiceMock;

struct BenchQueueItem {
  int id_;
};

// Creates a MetadataKey pointing at benchmark.fair_queue -> tenant.
Envoy::Config::MetadataKey makeBenchMetadataKey() {
  envoy::type::metadata::v3::MetadataKey proto_key;
  proto_key.set_key("benchmark.fair_queue");
  proto_key.add_path()->set_key("tenant");
  return Envoy::Config::MetadataKey(proto_key);
}

// Creates a mock StreamInfo carrying a string tenant class in dynamic metadata.
std::unique_ptr<NiceMock<StreamInfo::MockStreamInfo>> makeTenantStreamInfo(absl::string_view id) {
  auto info = std::make_unique<NiceMock<StreamInfo::MockStreamInfo>>();
  auto& fields =
      *(*info->metadata_.mutable_filter_metadata())["benchmark.fair_queue"].mutable_fields();
  fields["tenant"].set_string_value(std::string(id));
  return info;
}

// Measures steady-state heap memory retained across N FairQueue instances (simulating
// workers * hosts connection pools) after each pool queues and drains a cold-connect request.
void bmIdleMemoryAfterColdConnect(benchmark::State& state) {
  const size_t num_pools = static_cast<size_t>(state.range(0));
  const uint32_t num_buckets = static_cast<uint32_t>(state.range(1));
  const Envoy::Config::MetadataKey key = makeBenchMetadataKey();
  const auto tenant_info = makeTenantStreamInfo("tenant_0");
  BenchQueueItem item{1};
  const MonotonicTime t0(std::chrono::milliseconds(100));

  uint64_t retained_bytes_after_drain = 0;
  uint64_t total_pool_bytes = 0;

  for (auto _ : state) {
    state.PauseTiming();
    const uint64_t baseline = Memory::Stats::totalCurrentlyAllocated();
    std::vector<std::unique_ptr<FairQueue<BenchQueueItem>>> pools;
    pools.reserve(num_pools);
    for (size_t i = 0; i < num_pools; ++i) {
      pools.push_back(std::make_unique<FairQueue<BenchQueueItem>>(key, num_buckets));
    }
    const uint64_t after_construct = Memory::Stats::totalCurrentlyAllocated();
    state.ResumeTiming();

    for (auto& pool : pools) {
      pool->add(item, {t0, makeOptRef<const StreamInfo::StreamInfo>(*tenant_info)});
      benchmark::DoNotOptimize(pool->pop());
    }

    state.PauseTiming();
    const uint64_t after_drain = Memory::Stats::totalCurrentlyAllocated();
    retained_bytes_after_drain =
        after_drain > after_construct ? (after_drain - after_construct) : 0;
    total_pool_bytes = after_drain > baseline ? (after_drain - baseline) : 0;
    pools.clear();
    state.ResumeTiming();
  }

  state.counters["idle_extra_bytes_total"] = static_cast<double>(retained_bytes_after_drain);
  state.counters["idle_extra_bytes_per_pool"] =
      static_cast<double>(retained_bytes_after_drain) / static_cast<double>(num_pools);
  state.counters["total_bytes_per_pool"] =
      static_cast<double>(total_pool_bytes) / static_cast<double>(num_pools);
}

// Measures peak heap allocation during a multi-tenant burst and residual heap memory after drain.
void bmBurstPeakAndReclaimedMemory(benchmark::State& state) {
  const size_t num_tenants = static_cast<size_t>(state.range(0));
  const size_t items_per_tenant = static_cast<size_t>(state.range(1));
  const size_t total_items = num_tenants * items_per_tenant;
  const Envoy::Config::MetadataKey key = makeBenchMetadataKey();

  std::vector<std::unique_ptr<NiceMock<StreamInfo::MockStreamInfo>>> tenants;
  tenants.reserve(num_tenants);
  for (size_t t = 0; t < num_tenants; ++t) {
    tenants.push_back(makeTenantStreamInfo(absl::StrCat("tenant_", t)));
  }
  std::vector<BenchQueueItem> items(total_items);
  for (size_t i = 0; i < total_items; ++i) {
    items[i].id_ = static_cast<int>(i);
  }

  FairQueue<BenchQueueItem> queue(key, /*num_buckets=*/1024);
  const MonotonicTime t0(std::chrono::milliseconds(100));
  uint64_t peak_bytes = 0;
  uint64_t residual_bytes = 0;

  for (auto _ : state) {
    const uint64_t before = Memory::Stats::totalCurrentlyAllocated();
    for (size_t i = 0; i < total_items; ++i) {
      queue.add(items[i],
                {t0, makeOptRef<const StreamInfo::StreamInfo>(*tenants[i % num_tenants])});
    }
    const uint64_t at_peak = Memory::Stats::totalCurrentlyAllocated();
    while (!queue.empty()) {
      benchmark::DoNotOptimize(queue.pop());
    }
    const uint64_t after = Memory::Stats::totalCurrentlyAllocated();
    peak_bytes = at_peak > before ? (at_peak - before) : 0;
    residual_bytes = after > before ? (after - before) : 0;
  }

  state.counters["peak_bytes"] = static_cast<double>(peak_bytes);
  state.counters["residual_bytes_after_drain"] = static_cast<double>(residual_bytes);
}

// Measures steady-state enqueue + dequeue latency across multiple active tenants.
void bmEnqueueDequeueThroughput(benchmark::State& state) {
  const size_t num_tenants = static_cast<size_t>(state.range(0));
  const Envoy::Config::MetadataKey key = makeBenchMetadataKey();

  std::vector<std::unique_ptr<NiceMock<StreamInfo::MockStreamInfo>>> tenants;
  tenants.reserve(num_tenants);
  for (size_t t = 0; t < num_tenants; ++t) {
    tenants.push_back(makeTenantStreamInfo(absl::StrCat("tenant_", t)));
  }

  // Keep one item queued per tenant so the queue stays in steady-state non-empty operation.
  std::vector<BenchQueueItem> steady_items(num_tenants);
  FairQueue<BenchQueueItem> queue(key, /*num_buckets=*/1024);
  const MonotonicTime t0(std::chrono::milliseconds(100));
  for (size_t t = 0; t < num_tenants; ++t) {
    steady_items[t].id_ = static_cast<int>(t);
    queue.add(steady_items[t], {t0, makeOptRef<const StreamInfo::StreamInfo>(*tenants[t])});
  }

  for (auto _ : state) {
    BenchQueueItem& popped = queue.pop();
    benchmark::DoNotOptimize(popped);
    queue.add(popped, {t0, makeOptRef<const StreamInfo::StreamInfo>(*tenants[popped.id_])});
  }

  while (!queue.empty()) {
    queue.pop();
  }
}

BENCHMARK(bmIdleMemoryAfterColdConnect)
    ->Args({1000, 1024})
    ->Args({32000, 1024})
    ->Args({1000, 65536});

BENCHMARK(bmBurstPeakAndReclaimedMemory)->Args({10, 100})->Args({100, 10});

BENCHMARK(bmEnqueueDequeueThroughput)->Arg(1)->Arg(16)->Arg(128);

} // namespace
} // namespace QueuePolicy
} // namespace Extensions
} // namespace Envoy

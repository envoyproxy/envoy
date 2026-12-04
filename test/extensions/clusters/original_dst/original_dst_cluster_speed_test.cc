// Note: run with `-c opt` (or `--compilation_mode=opt`) for accurate measurements.

#include <time.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "envoy/api/api.h"
#include "envoy/common/callback.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/event/dispatcher.h"
#include "envoy/extensions/clusters/original_dst/v3/original_dst.pb.h"
#include "envoy/network/address.h"
#include "envoy/stream_info/filter_state.h"
#include "envoy/stream_info/stream_info.h"
#include "envoy/thread/thread.h"
#include "envoy/upstream/load_balancer.h"
#include "envoy/upstream/upstream.h"

#include "source/common/common/assert.h"
#include "source/common/common/utility.h"
#include "source/common/event/libevent.h"
#include "source/common/memory/stats.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/filter_state_dst_address.h"
#include "source/common/network/utility.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/common/upstream/cluster_factory_impl.h"
#include "source/common/upstream/load_balancer_context_base.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/extensions/clusters/original_dst/original_dst_cluster.h"
#include "source/extensions/clusters/original_dst/original_dst_host_cache.h"

#include "test/benchmark/main.h"
#include "test/common/upstream/utility.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/utility.h"

#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/blocking_counter.h"
#include "absl/synchronization/notification.h"
#include "benchmark/benchmark.h"

namespace Envoy {
namespace Upstream {
namespace {

using ::Envoy::benchmark::skipExpensiveBenchmarks;
using ::Envoy::Event::Dispatcher;
using ::Envoy::Network::Address::InstanceConstSharedPtr;
using ::Envoy::Network::Address::Ipv4Instance;
using ::Envoy::Network::Address::Ipv6Instance;
using ::Envoy::StreamInfo::FilterState;
using ::Envoy::StreamInfo::StreamInfoImpl;
using ::testing::NiceMock;
using ::testing::ReturnRef;

uint64_t currentAllocatedBytes() { return Memory::Stats::totalCurrentlyAllocated(); }

uint64_t monotonicTimeNs() {
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t processCpuTimeNs() {
  struct timespec ts{};
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

bool initLibeventOnce() {
  static const bool initialized = []() {
    if (!Event::Libevent::Global::initialized()) {
      Event::Libevent::Global::initialize();
    }
    return true;
  }();
  return initialized;
}

class BenchLoadBalancerContext : public LoadBalancerContextBase {
public:
  explicit BenchLoadBalancerContext(StreamInfo::StreamInfo* stream_info)
      : stream_info_(stream_info) {}

  StreamInfo::StreamInfo* requestStreamInfo() const override { return stream_info_; }

private:
  StreamInfo::StreamInfo* stream_info_;
};

struct PrebuiltRequests {
  std::vector<std::unique_ptr<StreamInfoImpl>> stream_infos;
  std::vector<BenchLoadBalancerContext> contexts;
  std::vector<InstanceConstSharedPtr> addresses;
};

PrebuiltRequests makeIpv4Requests(size_t count, TimeSource& time_source, uint32_t base_offset = 0) {
  PrebuiltRequests reqs;
  reqs.stream_infos.reserve(count);
  reqs.contexts.reserve(count);
  reqs.addresses.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    const uint32_t idx = static_cast<uint32_t>(i) + base_offset;
    const uint8_t octet_a = (idx >> 16) & 0xff;
    const uint8_t octet_b = (idx >> 8) & 0xff;
    const uint8_t octet_c = idx & 0xff;
    const uint32_t port = 10000 + ((idx >> 24) & 0x3fff);
    auto addr = std::make_shared<Ipv4Instance>(
        absl::StrCat("10.", octet_a, ".", octet_b, ".", octet_c), port);
    auto stream_info =
        std::make_unique<StreamInfoImpl>(time_source, nullptr, FilterState::LifeSpan::FilterChain);
    auto addr_obj = std::make_shared<Network::AddressObject>(addr);
    stream_info->filterState()->setData(OriginalDstClusterFilterStateKey, addr_obj);
    reqs.contexts.emplace_back(stream_info.get());
    reqs.stream_infos.push_back(std::move(stream_info));
    reqs.addresses.push_back(std::move(addr));
  }
  return reqs;
}

PrebuiltRequests makeIpv6Requests(size_t count, TimeSource& time_source, uint32_t base_offset = 0) {
  PrebuiltRequests reqs;
  reqs.stream_infos.reserve(count);
  reqs.contexts.reserve(count);
  reqs.addresses.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    const uint32_t idx = static_cast<uint32_t>(i) + base_offset;
    const uint32_t hi_seg = (idx >> 16) & 0xffff;
    const uint32_t lo_seg = idx & 0xffff;
    auto addr = std::make_shared<Ipv6Instance>(
        absl::StrCat("2001:db8:abcd:1234::", absl::Hex(hi_seg), ":", absl::Hex(lo_seg)),
        10000 + (idx & 0x3ff));
    auto stream_info =
        std::make_unique<StreamInfoImpl>(time_source, nullptr, FilterState::LifeSpan::FilterChain);
    auto addr_obj = std::make_shared<Network::AddressObject>(addr);
    stream_info->filterState()->setData(OriginalDstClusterFilterStateKey, addr_obj);
    reqs.contexts.emplace_back(stream_info.get());
    reqs.stream_infos.push_back(std::move(stream_info));
    reqs.addresses.push_back(std::move(addr));
  }
  return reqs;
}

std::vector<uint32_t> makeZipfSequence(uint32_t n, size_t num_samples, double alpha = 1.1,
                                       uint64_t seed = 42) {
  std::vector<double> cdf(n);
  double sum = 0.0;
  for (uint32_t i = 0; i < n; ++i) {
    sum += 1.0 / std::pow(static_cast<double>(i + 1), alpha);
    cdf[i] = sum;
  }
  for (double& value : cdf) {
    value /= sum;
  }
  std::mt19937_64 rng(seed);
  std::uniform_real_distribution<double> dist(0.0, 1.0);
  std::vector<uint32_t> seq;
  seq.reserve(num_samples);
  for (size_t i = 0; i < num_samples; ++i) {
    const double u = dist(rng);
    auto it = std::lower_bound(cdf.begin(), cdf.end(), u);
    const uint32_t idx =
        static_cast<uint32_t>(std::min<ptrdiff_t>(it - cdf.begin(), static_cast<ptrdiff_t>(n - 1)));
    seq.push_back(idx);
  }
  return seq;
}

enum class ImplKind {
  kLegacyUpstream,
  kWorkerLocalCache,
};

struct ClusterHarness {
  ClusterHarness(ImplKind kind, size_t num_workers, int cleanup_interval_ms = 600000)
      : kind_(kind), api_((initLibeventOnce(), Api::createApiForTest(time_system_))),
        dispatcher_(api_->allocateDispatcher("main_thread")) {
    ON_CALL(server_context_, mainThreadDispatcher()).WillByDefault(ReturnRef(*dispatcher_));
    ON_CALL(server_context_, timeSource()).WillByDefault(ReturnRef(time_system_));

    ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr, false);
    const std::string cleanup_str =
        absl::StrCat(static_cast<double>(cleanup_interval_ms) / 1000.0, "s");

    std::string yaml;
    if (kind == ImplKind::kLegacyUpstream) {
      yaml = absl::StrCat(R"EOF(
        name: test_cluster
        connect_timeout: 0.25s
        type: ORIGINAL_DST
        lb_policy: CLUSTER_PROVIDED
        cleanup_interval: )EOF",
                          cleanup_str, "\n");
    } else {
      yaml = absl::StrCat(R"EOF(
        name: test_cluster
        connect_timeout: 0.25s
        lb_policy: CLUSTER_PROVIDED
        cleanup_interval: )EOF",
                          cleanup_str, R"EOF(
        cluster_type:
          name: envoy.cluster.original_dst
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
            worker_local_host_cache: {}
)EOF");
    }
    auto cfg = parseClusterFromV3Yaml(yaml);
    OriginalDstClusterFactory factory;
    auto created = factory.create(cfg, factory_context);
    RELEASE_ASSERT(created.ok(), std::string(created.status().message()));
    cluster_ = std::move(created->first);
    talb_ = std::move(created->second);

    cluster_->initialize([]() { return absl::OkStatus(); });
    lb_factory_ = talb_->factory();

    worker_priority_sets_.reserve(num_workers);
    worker_lbs_.reserve(num_workers);
    for (size_t w = 0; w < num_workers; ++w) {
      auto wps = std::make_unique<PrioritySetImpl>();
      wps->getOrCreateHostSet(0);
      worker_lbs_.push_back(lb_factory_->create({*wps, nullptr}));
      worker_priority_sets_.push_back(std::move(wps));
    }

    priority_update_cb_ = cluster_->prioritySet().addPriorityUpdateCb(
        [this](uint32_t priority, const HostVector& hosts_added, const HostVector& hosts_removed) {
          const auto& host_set = cluster_->prioritySet().hostSetsPerPriority()[priority];
          auto cross_map = cluster_->prioritySet().crossPriorityHostMap();
          auto params = HostSetImpl::updateHostsParams(*host_set);
          ++priority_updates_;
          for (auto& wps : worker_priority_sets_) {
            auto params_copy = params;
            wps->updateHosts(priority, std::move(params_copy), host_set->localityWeights(),
                             hosts_added, hosts_removed, host_set->weightedPriorityHealth(),
                             host_set->overprovisioningFactor(), cross_map);
          }
          return absl::OkStatus();
        });
  }

  ~ClusterHarness() {
    priority_update_cb_.reset();
    worker_lbs_.clear();
    worker_priority_sets_.clear();
    lb_factory_.reset();
    talb_.reset();
    cluster_.reset();
    dispatcher_->run(Dispatcher::RunType::NonBlock);
  }

  void drainMainThread() { dispatcher_->run(Dispatcher::RunType::NonBlock); }

  size_t prioritySetHostCount() const {
    return cluster_->prioritySet().hostSetsPerPriority()[0]->hostCounts().hosts;
  }

  size_t cachedHostCount(size_t worker = 0) const {
    if (auto* lb = dynamic_cast<const OriginalDstCluster::WorkerLocalLoadBalancer*>(
            worker_lbs_[worker].get())) {
      return lb->cachedHostCount();
    }
    return prioritySetHostCount();
  }

  size_t runIncrementalCleanup(size_t budget, size_t worker = 0) {
    if (auto* lb =
            dynamic_cast<OriginalDstCluster::WorkerLocalLoadBalancer*>(worker_lbs_[worker].get())) {
      return lb->runIncrementalCleanup(budget);
    }
    return 0;
  }

  ImplKind kind_;
  Event::SimulatedTimeSystemHelper time_system_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  ClusterSharedPtr cluster_;
  ThreadAwareLoadBalancerPtr talb_;
  LoadBalancerFactorySharedPtr lb_factory_;
  std::vector<std::unique_ptr<PrioritySetImpl>> worker_priority_sets_;
  std::vector<LoadBalancerPtr> worker_lbs_;
  Common::CallbackHandlePtr priority_update_cb_;
  uint64_t priority_updates_{0};
};

// ============================================================================
// W1: Cold Arrivals Scaling & Host Construction Micro-Breakdown
//
// One load balancer selects N new destinations and the main thread dispatcher is run after every
// 64 selections. Everything runs on the benchmark thread, so the time is the sum of the worker
// and main thread work, and the other three load balancers only receive host set updates.
// ============================================================================
template <ImplKind kKind> void bmW1ColdArrivals(::benchmark::State& state) {
  const size_t n =
      skipExpensiveBenchmarks() ? std::min<size_t>(state.range(0), 16) : state.range(0);
  RealTimeSource req_time;
  PrebuiltRequests reqs = makeIpv4Requests(n, req_time);

  double last_bytes = 0;
  double last_ps_hosts = 0;
  double last_cached = 0;
  double last_updates = 0;

  for (auto _ : state) {
    state.PauseTiming();
    auto harness = std::make_unique<ClusterHarness>(kKind, /*num_workers=*/4);
    const uint64_t mem_before = currentAllocatedBytes();
    state.ResumeTiming();

    for (size_t i = 0; i < n; ++i) {
      auto host_resp = harness->worker_lbs_[0]->chooseHost(&reqs.contexts[i]);
      ::benchmark::DoNotOptimize(host_resp.host);
      if ((i & 63) == 63) {
        harness->drainMainThread();
      }
    }
    harness->drainMainThread();

    state.PauseTiming();
    const uint64_t mem_after = currentAllocatedBytes();
    last_bytes = static_cast<double>(mem_after > mem_before ? (mem_after - mem_before) : 0);
    last_ps_hosts = static_cast<double>(harness->prioritySetHostCount());
    last_cached = static_cast<double>(harness->cachedHostCount(0));
    last_updates = static_cast<double>(harness->priority_updates_);
    harness.reset();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) * n);
  state.counters["bytes_per_host"] = last_bytes / static_cast<double>(n);
  state.counters["ps_hosts"] = last_ps_hosts;
  state.counters["cached_hosts"] = last_cached;
  state.counters["ps_updates"] = last_updates;
}

BENCHMARK_TEMPLATE(bmW1ColdArrivals, ImplKind::kLegacyUpstream)
    ->Arg(64)
    ->Arg(1024)
    ->Arg(4096)
    ->Iterations(1)
    ->Unit(::benchmark::kMillisecond);
BENCHMARK_TEMPLATE(bmW1ColdArrivals, ImplKind::kWorkerLocalCache)
    ->Arg(64)
    ->Arg(1024)
    ->Arg(4096)
    ->Arg(16384)
    ->Unit(::benchmark::kMillisecond);

void bmW1RawHostCreateUpstreamStyle(::benchmark::State& state) {
  RealTimeSource req_time;
  const size_t n = skipExpensiveBenchmarks() ? 16 : 1024;
  PrebuiltRequests reqs = makeIpv4Requests(n, req_time);
  ClusterHarness harness(ImplKind::kWorkerLocalCache, 1);
  auto info = harness.cluster_->info();
  size_t i = 0;
  for (auto _ : state) {
    const auto& dst = *reqs.addresses[i % n];
    auto host_ip_port = Network::Utility::getAddressWithPort(dst, dst.ip()->port());
    auto host = HostImpl::create(
        info, info->name() + dst.asString(), std::move(host_ip_port), nullptr, nullptr, 1,
        std::make_shared<envoy::config::core::v3::Locality>(),
        envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 0,
        envoy::config::core::v3::UNKNOWN);
    ::benchmark::DoNotOptimize(host);
    ++i;
  }
  state.SetItemsProcessed(state.iterations());
  state.counters["sizeof_host"] = sizeof(HostImpl);
}
BENCHMARK(bmW1RawHostCreateUpstreamStyle);

void bmW1RawHostCreateLeanStyle(::benchmark::State& state) {
  RealTimeSource req_time;
  const size_t n = skipExpensiveBenchmarks() ? 16 : 1024;
  PrebuiltRequests reqs = makeIpv4Requests(n, req_time);
  ClusterHarness harness(ImplKind::kWorkerLocalCache, 1);
  auto info = harness.cluster_->info();
  auto& socket_factory = info->transportSocketMatcher().resolve(nullptr, nullptr).factory_;
  size_t i = 0;
  for (auto _ : state) {
    auto host = OriginalDstHostImpl::create(info, reqs.addresses[i % n], socket_factory);
    ::benchmark::DoNotOptimize(host);
    ++i;
  }
  state.SetItemsProcessed(state.iterations());
  state.counters["sizeof_host"] = sizeof(OriginalDstHostImpl);
}
BENCHMARK(bmW1RawHostCreateLeanStyle);

// ============================================================================
// W2: Stale-Snapshot Duplicate Race (4 workers x 10 repeats x 100 destinations)
//
// The main thread dispatcher is not run until every selection has been made, so no load balancer
// ever sees a host that was added. The host counts are therefore the upper bound for the default
// mode, reached only when the main thread does not get to run during the burst.
// ============================================================================
template <ImplKind kKind> void bmW2DuplicateRace(::benchmark::State& state) {
  const size_t workers = skipExpensiveBenchmarks() ? 2 : 4;
  const size_t dests = skipExpensiveBenchmarks() ? 8 : 100;
  const size_t repeats = skipExpensiveBenchmarks() ? 2 : 10;
  RealTimeSource req_time;
  PrebuiltRequests reqs = makeIpv4Requests(dests, req_time);

  double last_ps_hosts = 0;
  double last_intra_worker_dups = 0;
  double last_cross_worker_ptrs = 0;
  double last_bytes = 0;

  for (auto _ : state) {
    state.PauseTiming();
    auto harness = std::make_unique<ClusterHarness>(kKind, workers);
    const uint64_t mem_before = currentAllocatedBytes();
    state.ResumeTiming();

    std::vector<absl::flat_hash_set<const Host*>> w0_seen(dests);
    std::vector<absl::flat_hash_set<const Host*>> all_seen(dests);
    for (size_t r = 0; r < repeats; ++r) {
      for (size_t w = 0; w < workers; ++w) {
        for (size_t d = 0; d < dests; ++d) {
          auto host_resp = harness->worker_lbs_[w]->chooseHost(&reqs.contexts[d]);
          if (w == 0) {
            w0_seen[d].insert(host_resp.host.get());
          }
          all_seen[d].insert(host_resp.host.get());
        }
      }
    }
    harness->drainMainThread();

    state.PauseTiming();
    const uint64_t mem_after = currentAllocatedBytes();
    last_bytes = static_cast<double>(mem_after > mem_before ? (mem_after - mem_before) : 0);
    last_ps_hosts = static_cast<double>(harness->prioritySetHostCount());
    size_t w0_sum = 0;
    size_t all_sum = 0;
    for (size_t d = 0; d < dests; ++d) {
      w0_sum += w0_seen[d].size();
      all_sum += all_seen[d].size();
    }
    last_intra_worker_dups = static_cast<double>(w0_sum) / static_cast<double>(dests);
    last_cross_worker_ptrs = static_cast<double>(all_sum) / static_cast<double>(dests);
    harness.reset();
    state.ResumeTiming();
  }
  state.counters["ps_hosts"] = last_ps_hosts;
  state.counters["intra_worker_ptrs_per_ip"] = last_intra_worker_dups;
  state.counters["total_unique_ptrs_per_ip"] = last_cross_worker_ptrs;
  state.counters["bytes_delta"] = last_bytes;
}

BENCHMARK_TEMPLATE(bmW2DuplicateRace, ImplKind::kLegacyUpstream)
    ->Iterations(2)
    ->Unit(::benchmark::kMillisecond);
BENCHMARK_TEMPLATE(bmW2DuplicateRace, ImplKind::kWorkerLocalCache)->Unit(::benchmark::kMillisecond);

// ============================================================================
// W3: Single-Threaded Steady-State Hits + Pure Cache Lookup Benchmark
// ============================================================================
template <ImplKind kKind, bool kZipf, bool kIpv6> void bmW3SteadyHit(::benchmark::State& state) {
  const size_t n =
      skipExpensiveBenchmarks() ? std::min<size_t>(state.range(0), 16) : state.range(0);
  RealTimeSource req_time;
  PrebuiltRequests reqs = kIpv6 ? makeIpv6Requests(n, req_time) : makeIpv4Requests(n, req_time);
  ClusterHarness harness(kKind, /*num_workers=*/1);
  for (size_t i = 0; i < n; ++i) {
    ::benchmark::DoNotOptimize(harness.worker_lbs_[0]->chooseHost(&reqs.contexts[i]).host);
  }
  harness.drainMainThread();

  std::vector<uint32_t> pattern;
  constexpr size_t kMask = (1u << 16) - 1;
  if constexpr (kZipf) {
    pattern = makeZipfSequence(static_cast<uint32_t>(n), kMask + 1);
  } else {
    pattern.resize(kMask + 1);
    for (size_t i = 0; i <= kMask; ++i) {
      pattern[i] = static_cast<uint32_t>((i * 2654435761u) % n);
    }
  }

  size_t idx = 0;
  auto* lb = harness.worker_lbs_[0].get();
  for (auto _ : state) {
    const uint32_t pos = pattern[idx & kMask];
    auto host_resp = lb->chooseHost(&reqs.contexts[pos]);
    ::benchmark::DoNotOptimize(host_resp.host);
    ++idx;
  }
  state.SetItemsProcessed(state.iterations());
}

#define REG_W3(Kind)                                                                               \
  BENCHMARK_TEMPLATE(bmW3SteadyHit, ImplKind::Kind, false, false)->Arg(64)->Arg(1024)->Arg(4096);  \
  BENCHMARK_TEMPLATE(bmW3SteadyHit, ImplKind::Kind, true, false)->Arg(64)->Arg(1024)->Arg(4096);   \
  BENCHMARK_TEMPLATE(bmW3SteadyHit, ImplKind::Kind, true, true)->Arg(1024)

REG_W3(kLegacyUpstream);
REG_W3(kWorkerLocalCache);

template <bool kZipf> void bmW3PureWorkerLocalCacheLookup(::benchmark::State& state) {
  const size_t n =
      skipExpensiveBenchmarks() ? std::min<size_t>(state.range(0), 16) : state.range(0);
  RealTimeSource req_time;
  PrebuiltRequests reqs = makeIpv4Requests(n, req_time);
  ClusterHarness harness(ImplKind::kWorkerLocalCache, 1);
  auto info = harness.cluster_->info();
  auto& socket_factory = info->transportSocketMatcher().resolve(nullptr, nullptr).factory_;

  WorkerLocalHostCache cache;
  std::vector<OriginalDstIpPortKey> keys(n);
  for (size_t i = 0; i < n; ++i) {
    OriginalDstIpPortKey::fromAddress(*reqs.addresses[i], std::nullopt, keys[i]);
    cache.insert(keys[i], OriginalDstHostImpl::create(info, reqs.addresses[i], socket_factory));
  }

  constexpr size_t kMask = (1u << 16) - 1;
  std::vector<uint32_t> pattern;
  if constexpr (kZipf) {
    pattern = makeZipfSequence(static_cast<uint32_t>(n), kMask + 1);
  } else {
    pattern.resize(kMask + 1);
    for (size_t i = 0; i <= kMask; ++i) {
      pattern[i] = static_cast<uint32_t>((i * 2654435761u) % n);
    }
  }

  size_t idx = 0;
  for (auto _ : state) {
    auto host = cache.lookup(keys[pattern[idx & kMask]]);
    ::benchmark::DoNotOptimize(host);
    ++idx;
  }
  state.SetItemsProcessed(state.iterations());
}

BENCHMARK_TEMPLATE(bmW3PureWorkerLocalCacheLookup, false)->Arg(64)->Arg(1024)->Arg(4096);
BENCHMARK_TEMPLATE(bmW3PureWorkerLocalCacheLookup, true)->Arg(64)->Arg(1024)->Arg(4096);

// ============================================================================
// W6: Incremental Worker-Local Idle Sweep Tail Latency
// ============================================================================
void bmW6WorkerLocalIncrementalSweep(::benchmark::State& state) {
  const size_t n =
      skipExpensiveBenchmarks() ? std::min<size_t>(state.range(0), 128) : state.range(0);
  constexpr size_t kBudget = OriginalDstCluster::kWorkerLocalSweepBudget;
  RealTimeSource req_time;
  PrebuiltRequests reqs = makeIpv4Requests(n, req_time);

  double last_max_tick_us = 0;
  double last_total_us = 0;
  double last_reclaimed_bytes = 0;
  double last_removed = 0;

  for (auto _ : state) {
    state.PauseTiming();
    auto harness = std::make_unique<ClusterHarness>(ImplKind::kWorkerLocalCache, 1);
    for (size_t i = 0; i < n; ++i) {
      ::benchmark::DoNotOptimize(harness->worker_lbs_[0]->chooseHost(&reqs.contexts[i]));
    }
    const uint64_t heap_full = currentAllocatedBytes();
    state.ResumeTiming();

    double max_tick_us = 0;
    double total_us = 0;
    size_t total_removed = 0;
    for (size_t ticks = 0; ticks < (n / kBudget) * 3 + 16; ++ticks) {
      const uint64_t t0 = monotonicTimeNs();
      const size_t removed = harness->runIncrementalCleanup(kBudget, 0);
      const uint64_t t1 = monotonicTimeNs();
      const double us = static_cast<double>(t1 - t0) / 1000.0;
      max_tick_us = std::max(max_tick_us, us);
      total_us += us;
      total_removed += removed;
      if (harness->cachedHostCount(0) == 0) {
        break;
      }
    }

    state.PauseTiming();
    const uint64_t heap_after = currentAllocatedBytes();
    last_max_tick_us = max_tick_us;
    last_total_us = total_us;
    last_removed = static_cast<double>(total_removed);
    last_reclaimed_bytes =
        static_cast<double>(heap_full > heap_after ? (heap_full - heap_after) : 0);
    harness.reset();
    state.ResumeTiming();
  }
  state.counters["max_tick_us"] = last_max_tick_us;
  state.counters["total_sweep_us"] = last_total_us;
  state.counters["removed"] = last_removed;
  state.counters["reclaimed_bytes"] = last_reclaimed_bytes;
}
BENCHMARK(bmW6WorkerLocalIncrementalSweep)
    ->Arg(1000)
    ->Arg(10000)
    ->Iterations(2)
    ->Unit(::benchmark::kMicrosecond);

// ============================================================================
// S1: Cold Shared-Set CPU & Memory Scaling Across W in {1, 2, 4, 8, 16, 32, 64}
//
// The load balancers are driven one after another on the benchmark thread. This measures the
// total work and memory for W workers, not contention between them.
// ============================================================================
template <ImplKind kKind, size_t kNumDests> void bmScaleS1ColdSharedSet(::benchmark::State& state) {
  const bool fast = skipExpensiveBenchmarks();
  const size_t workers = fast ? std::min<size_t>(state.range(0), 2) : state.range(0);
  const size_t num_dests = fast ? std::min<size_t>(kNumDests, 16) : kNumDests;
  RealTimeSource req_time;
  PrebuiltRequests reqs = makeIpv4Requests(num_dests, req_time);

  double last_bytes = 0;
  double last_ps_updates = 0;

  for (auto _ : state) {
    state.PauseTiming();
    auto harness = std::make_unique<ClusterHarness>(kKind, workers);
    const uint64_t mem_before_warm = currentAllocatedBytes();
    state.ResumeTiming();

    for (size_t w = 0; w < workers; ++w) {
      auto* lb = harness->worker_lbs_[w].get();
      for (size_t d = 0; d < num_dests; ++d) {
        auto host_resp = lb->chooseHost(&reqs.contexts[d]);
        ::benchmark::DoNotOptimize(host_resp.host);
        if ((d & 63) == 63) {
          harness->drainMainThread();
        }
      }
      harness->drainMainThread();
    }

    state.PauseTiming();
    const uint64_t mem_after = currentAllocatedBytes();
    last_bytes =
        static_cast<double>(mem_after > mem_before_warm ? (mem_after - mem_before_warm) : 0);
    last_ps_updates = static_cast<double>(harness->priority_updates_);
    harness.reset();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) *
                          static_cast<int64_t>(workers * num_dests));
  state.counters["live_mem_bytes"] = last_bytes;
  state.counters["bytes_per_dest"] = last_bytes / static_cast<double>(num_dests);
  state.counters["bytes_per_worker"] = last_bytes / static_cast<double>(workers);
  state.counters["ps_updates"] = last_ps_updates;
}

#define REG_S1(Kind, NumDests)                                                                     \
  BENCHMARK_TEMPLATE(bmScaleS1ColdSharedSet, ImplKind::Kind, NumDests)                             \
      ->Arg(1)                                                                                     \
      ->Arg(2)                                                                                     \
      ->Arg(4)                                                                                     \
      ->Arg(8)                                                                                     \
      ->Arg(16)                                                                                    \
      ->Arg(32)                                                                                    \
      ->Arg(64)                                                                                    \
      ->Iterations(1)                                                                              \
      ->Unit(::benchmark::kMillisecond)

REG_S1(kLegacyUpstream, 1024);
REG_S1(kWorkerLocalCache, 1024);
REG_S1(kWorkerLocalCache, 4096);

// ============================================================================
// S2 & S3: Barrier-Synchronized Concurrent CPU & Memory Worker Scaling
//          Across W in {1, 2, 4, 8, 16, 32, 64} OS Worker Threads.
// Enforces: aggregate throughput (millions of ops/s) * CPU ns per op == 1000 * effective cores
// (at most the number of CPUs * 1000).
//
// Every destination is selected before the threads start, so this measures only selections of
// existing hosts. The threads do nothing else: the result is the cost of chooseHost() alone and
// overstates the effect on a proxy, where a request does far more work than host selection.
// ============================================================================
template <ImplKind kKind, size_t kNumDests, bool kZipf>
void bmExactWorkerScale(::benchmark::State& state) {
  const bool fast = skipExpensiveBenchmarks();
  const size_t workers = fast ? std::min<size_t>(state.range(0), 2) : state.range(0);
  const size_t num_dests = fast ? std::min<size_t>(kNumDests, 16) : kNumDests;
  const size_t ops_per_worker = fast ? 128 : std::max<size_t>(40000, 1200000 / workers);
  const size_t total_ops = workers * ops_per_worker;

  RealTimeSource req_time;
  std::vector<PrebuiltRequests> per_worker_reqs;
  per_worker_reqs.reserve(workers);
  for (size_t w = 0; w < workers; ++w) {
    per_worker_reqs.push_back(makeIpv4Requests(num_dests, req_time));
  }
  std::vector<uint32_t> pattern;
  if constexpr (kZipf) {
    pattern = makeZipfSequence(static_cast<uint32_t>(num_dests), 65536);
  }

  auto harness = std::make_unique<ClusterHarness>(kKind, workers);
  const uint64_t mem_before_warm = currentAllocatedBytes();

  for (size_t w = 0; w < workers; ++w) {
    auto* lb = harness->worker_lbs_[w].get();
    if constexpr (kZipf) {
      for (size_t i = 0; i < num_dests; ++i) {
        lb->chooseHost(&per_worker_reqs[w].contexts[i]);
        if ((i & 63) == 63) {
          harness->drainMainThread();
        }
      }
      const size_t warm_hits = fast ? 64 : 4096;
      for (size_t i = 0; i < warm_hits; ++i) {
        lb->chooseHost(&per_worker_reqs[w].contexts[pattern[i]]);
      }
    } else {
      for (size_t i = 0; i < num_dests; ++i) {
        for (int r = 0; r < 10; ++r) {
          lb->chooseHost(&per_worker_reqs[w].contexts[i]);
        }
      }
    }
    harness->drainMainThread();
  }

  double last_true_mops = 0;
  double last_cpu_ns_op = 0;
  double last_wall_ns_op = 0;
  double last_eff_cores = 0;
  double last_mem_bytes = 0;

  for (auto _ : state) {
    absl::BlockingCounter ready_counter(static_cast<int>(workers));
    absl::Notification go_signal;
    absl::BlockingCounter done_counter(static_cast<int>(workers));

    std::vector<Thread::ThreadPtr> threads;
    threads.reserve(workers);
    for (size_t w = 0; w < workers; ++w) {
      threads.push_back(harness->api_->threadFactory().createThread([&, w]() {
        auto* lb = harness->worker_lbs_[w].get();
        auto& ctxs = per_worker_reqs[w].contexts;
        size_t idx = w * 131u;
        ready_counter.DecrementCount();
        go_signal.WaitForNotification();
        for (size_t i = 0; i < ops_per_worker; ++i) {
          const uint32_t pos = kZipf ? pattern[idx & 65535u] : (idx % num_dests);
          auto host_resp = lb->chooseHost(&ctxs[pos]);
          ::benchmark::DoNotOptimize(host_resp.host);
          ++idx;
        }
        done_counter.DecrementCount();
      }));
    }

    ready_counter.Wait();
    const uint64_t cpu0 = processCpuTimeNs();
    const uint64_t wall0 = monotonicTimeNs();
    go_signal.Notify();
    done_counter.Wait();
    const uint64_t wall1 = monotonicTimeNs();
    const uint64_t cpu1 = processCpuTimeNs();

    for (auto& thread : threads) {
      thread->join();
    }
    threads.clear();

    const uint64_t mem_now = currentAllocatedBytes();
    const double wall_ns = static_cast<double>(std::max<uint64_t>(1, wall1 - wall0));
    const double cpu_ns = static_cast<double>(cpu1 - cpu0);

    last_wall_ns_op = wall_ns / static_cast<double>(total_ops);
    last_cpu_ns_op = cpu_ns / static_cast<double>(total_ops);
    last_true_mops = static_cast<double>(total_ops) / (wall_ns / 1e9) / 1e6;
    last_eff_cores = cpu_ns / wall_ns;
    last_mem_bytes =
        static_cast<double>(mem_now > mem_before_warm ? (mem_now - mem_before_warm) : 0);
    state.SetIterationTime(wall_ns / 1e9);
  }

  state.counters["true_agg_mops"] = last_true_mops;
  state.counters["cpu_ns_per_op"] = last_cpu_ns_op;
  state.counters["wall_ns_per_op"] = last_wall_ns_op;
  state.counters["eff_cores"] = last_eff_cores;
  state.counters["live_mem_bytes"] = last_mem_bytes;
  state.counters["bytes_per_worker"] = last_mem_bytes / static_cast<double>(workers);
}

#define REG_SCALE(Kind, NumDests, IsZipf)                                                          \
  BENCHMARK_TEMPLATE(bmExactWorkerScale, ImplKind::Kind, NumDests, IsZipf)                         \
      ->Arg(1)                                                                                     \
      ->Arg(2)                                                                                     \
      ->Arg(4)                                                                                     \
      ->Arg(8)                                                                                     \
      ->Arg(16)                                                                                    \
      ->Arg(32)                                                                                    \
      ->Arg(64)                                                                                    \
      ->Iterations(1)                                                                              \
      ->Repetitions(3)                                                                             \
      ->ReportAggregatesOnly(true)                                                                 \
      ->UseManualTime()                                                                            \
      ->Unit(::benchmark::kMillisecond)

// S2a: Realistic skewed (power-law) 2048-destination steady state across 1 to 64 workers.
REG_SCALE(kLegacyUpstream, 2048, true);
REG_SCALE(kWorkerLocalCache, 2048, true);

// S2b: High-cardinality skewed (power-law) 4096-destination across 1 to 64 workers.
REG_SCALE(kWorkerLocalCache, 4096, true);

// S3: Single Hot Destination (K=1) across W = 1..64.
REG_SCALE(kLegacyUpstream, 1, false);
REG_SCALE(kWorkerLocalCache, 1, false);

} // namespace
} // namespace Upstream
} // namespace Envoy

// Benchmarks for LoadStatsReporterImpl and the worker-thread host load update path:
// - Starting a load report period (tracking the selected clusters) and sending a load report, for
//   various numbers of clusters and hosts and shares of clusters with load to report.
// - Worker-thread request charging (HostUtility::chargeRequestIssued/Success) and ORCA load metric
//   recording (LoadMetricStatsImpl::add) across multiple threads sharing a cluster, with and
//   without periodic take() calls.
//
// Run manually with e.g.
//   bazel run -c opt //test/common/upstream:load_stats_reporter_benchmark \
//     -- --benchmark_filter=SendLoadStatsRequest
//   bazel run -c opt //test/common/upstream:load_stats_reporter_benchmark \
//     -- --benchmark_filter=Worker
//
// The runtime feature envoy.restart_features.lrs_skip_idle_clusters controls whether the hosts
// of clusters without load to report are visited.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "envoy/common/optref.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/event/timer.h"
#include "envoy/service/load_stats/v3/lrs.pb.h"
#include "envoy/upstream/cluster_manager.h"
#include "envoy/upstream/upstream.h"

#include "source/common/stats/isolated_store_impl.h"
#include "source/common/upstream/host_utility.h"
#include "source/common/upstream/load_stats_reporter_impl.h"

#include "test/benchmark/main.h"
#include "test/common/upstream/utility.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/grpc/mocks.h"
#include "test/mocks/local_info/mocks.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/cluster_priority_set.h"
#include "test/mocks/upstream/host_set.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"

#include "absl/container/btree_map.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "benchmark/benchmark.h"
#include "gmock/gmock.h"

using testing::_;
using testing::NiceMock;
using testing::Return;

namespace Envoy {
namespace Upstream {
namespace {

class BenchmarkClusterInfo : public NiceMock<MockClusterInfo> {
public:
  explicit BenchmarkClusterInfo(const std::string& name) { name_ = name; }

  // The reporter looks clusters up by name on every report. Bypass gmock for it, whose per-call
  // overhead (hundreds of nanoseconds) would otherwise dominate the per-cluster cost; in
  // production ClusterInfoImpl::name() is a plain accessor. Other mocked accessors that run for
  // every cluster (edsServiceName() and loadReportStats()) still go through gmock, inflating the
  // per-cluster floor of all variants equally; prioritySet() and the host set also go through
  // gmock, so skipping idle clusters avoids their mock overhead as well.
  const std::string& name() const override { return name_; }

  // Only called on the per-cluster path when idle clusters are skipped. Bypass gmock for it as
  // well, so that its overhead is not charged to just the variants that skip idle clusters; in
  // production ClusterInfoImpl::hostLoadUpdates() is a plain accessor.
  HostLoadUpdates& hostLoadUpdates() const override { return host_load_updates_; }
};

class BenchmarkCluster : public NiceMock<MockClusterMockPrioritySet> {
public:
  explicit BenchmarkCluster(const std::string& name) {
    info_ = std::make_shared<BenchmarkClusterInfo>(name);
  }
  ClusterInfoConstSharedPtr info() const override { return info_; }
};

// A cluster manager that, like ClusterManagerImpl, keeps its active clusters in a btree_map keyed
// by name.
class BenchmarkClusterManager : public NiceMock<MockClusterManager> {
public:
  void addCluster(std::shared_ptr<BenchmarkCluster> cluster) {
    clusters_by_name_.emplace(cluster->info()->name(), std::move(cluster));
  }

  void forEachActiveCluster(std::function<void(const Cluster&)> cb) const override {
    for (const auto& [unused_name, cluster] : clusters_by_name_) {
      cb(*cluster);
    }
  }

  OptRef<const Cluster> getActiveCluster(absl::string_view cluster_name) const override {
    if (const auto it = clusters_by_name_.find(cluster_name); it != clusters_by_name_.end()) {
      return *it->second;
    }
    return std::nullopt;
  }

private:
  // Not named active_clusters_ so as not to shadow MockClusterManager::active_clusters_.
  absl::btree_map<std::string, std::shared_ptr<BenchmarkCluster>> clusters_by_name_;
};

// Hosts the mocks a LoadStatsReporterImpl needs and captures its response timer callback, which
// sends a load report and starts the next load report period.
class BenchmarkFixture {
public:
  BenchmarkFixture() {
    ON_CALL(dispatcher_, createTimer_(_)).WillByDefault([this](Event::TimerCb cb) {
      // The reporter creates the retry timer first and the response timer second.
      if (retry_timer_cb_ == nullptr) {
        retry_timer_cb_ = cb;
      } else {
        response_timer_cb_ = cb;
      }
      return new NiceMock<Event::MockTimer>();
    });
    ON_CALL(*async_client_, startRaw(_, _, _, _)).WillByDefault(Return(&async_stream_));
  }

  std::shared_ptr<BenchmarkCluster> addCluster(const std::string& name, int hosts_per_cluster) {
    auto cluster = std::make_shared<BenchmarkCluster>(name);
    if (hosts_per_cluster > 0) {
      MockHostSet& host_set = *cluster->prioritySet().getMockHostSet(0);
      HostVector hosts;
      hosts.reserve(hosts_per_cluster);
      for (int i = 0; i < hosts_per_cluster; i++) {
        hosts.push_back(
            makeTestHost(cluster->info_, absl::StrCat("tcp://10.0.0.1:", 1000 + i), locality_));
      }
      host_set.hosts_ = hosts;
      host_set.hosts_per_locality_ = makeHostsPerLocality({std::move(hosts)});
    }
    cm_.addCluster(cluster);
    return cluster;
  }

  void createReporter() {
    reporter_ = std::make_unique<LoadStatsReporterImpl>(local_info_, cm_, *stats_store_.rootScope(),
                                                        async_client_, dispatcher_);
  }

  void
  deliverResponse(std::unique_ptr<envoy::service::load_stats::v3::LoadStatsResponse> response) {
    reporter_->onReceiveMessage(std::move(response));
  }

  void deliverResponse(const envoy::service::load_stats::v3::LoadStatsResponse& response) {
    deliverResponse(std::make_unique<envoy::service::load_stats::v3::LoadStatsResponse>(response));
  }

  void sendLoadReport() { response_timer_cb_(); }

private:
  Event::SimulatedTimeSystem time_system_;
  NiceMock<LocalInfo::MockLocalInfo> local_info_;
  BenchmarkClusterManager cm_;
  Stats::IsolatedStoreImpl stats_store_;
  std::shared_ptr<NiceMock<Grpc::MockAsyncClient>> async_client_{
      std::make_shared<NiceMock<Grpc::MockAsyncClient>>()};
  NiceMock<Grpc::MockAsyncStream> async_stream_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  envoy::config::core::v3::Locality locality_;
  Event::TimerCb retry_timer_cb_;
  Event::TimerCb response_timer_cb_;
  std::unique_ptr<LoadStatsReporterImpl> reporter_;
};

std::vector<std::string> clusterNames(int num_clusters) {
  std::vector<std::string> names;
  names.reserve(num_clusters);
  for (int i = 0; i < num_clusters; i++) {
    names.push_back(absl::StrCat("cluster_", i));
  }
  return names;
}

envoy::service::load_stats::v3::LoadStatsResponse
makeResponse(bool send_all_clusters, const std::vector<std::string>& cluster_names) {
  envoy::service::load_stats::v3::LoadStatsResponse response;
  response.set_send_all_clusters(send_all_clusters);
  response.mutable_load_reporting_interval()->set_seconds(10);
  if (!send_all_clusters) {
    for (const std::string& name : cluster_names) {
      response.add_clusters(name);
    }
  }
  return response;
}

// Measures the cost of starting a load report period, i.e. of (re)tracking the clusters selected
// by the LRS server, which happens after every load report. The fixture setup (thousands of mock
// clusters) dominates the wall time of this benchmark, not the measured code.
void bmStartLoadReportPeriod(::benchmark::State& state, bool send_all_clusters) {
  const int num_clusters = state.range(0);
  if (benchmark::skipExpensiveBenchmarks() && num_clusters > 64) {
    state.SkipWithError("Skipping expensive benchmark in test mode");
    return;
  }

  BenchmarkFixture fixture;
  const std::vector<std::string> names = clusterNames(num_clusters);
  for (const std::string& name : names) {
    fixture.addCluster(name, /*hosts_per_cluster=*/0);
  }
  fixture.createReporter();
  const envoy::service::load_stats::v3::LoadStatsResponse response =
      makeResponse(send_all_clusters, names);
  fixture.deliverResponse(response);

  for (auto _ : state) { // NOLINT
    // Copying the response (which lists every cluster when not using send_all_clusters) is not
    // part of what is measured.
    state.PauseTiming();
    auto message = std::make_unique<envoy::service::load_stats::v3::LoadStatsResponse>(response);
    state.ResumeTiming();
    fixture.deliverResponse(std::move(message));
  }
}

// Measures the cost of a load report for all clusters when a share of the clusters had requests
// since the last report.
void bmSendLoadStatsRequest(::benchmark::State& state, bool skip_idle_clusters,
                            double active_cluster_ratio) {
  const int num_clusters = state.range(0);
  const int hosts_per_cluster = state.range(1);
  if (benchmark::skipExpensiveBenchmarks() && (num_clusters > 64 || hosts_per_cluster > 10)) {
    state.SkipWithError("Skipping expensive benchmark in test mode");
    return;
  }
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.restart_features.lrs_skip_idle_clusters", skip_idle_clusters ? "true" : "false"}});

  BenchmarkFixture fixture;
  std::vector<std::shared_ptr<BenchmarkCluster>> clusters;
  for (const std::string& name : clusterNames(num_clusters)) {
    clusters.push_back(fixture.addCluster(name, hosts_per_cluster));
  }
  fixture.createReporter();
  fixture.deliverResponse(makeResponse(/*send_all_clusters=*/true, {}));
  // The first report visits every cluster once.
  fixture.sendLoadReport();

  const int active_clusters = static_cast<int>(num_clusters * active_cluster_ratio);
  for (auto _ : state) { // NOLINT
    state.PauseTiming();
    for (int i = 0; i < active_clusters; i++) {
      const BenchmarkCluster& cluster = *clusters[i];
      for (const HostSharedPtr& host :
           cluster.prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get()[0]) {
        // What the data plane records for a request that was issued, completed successfully and
        // carried an ORCA load report. The hosts are real HostImpls, so both HostUtility and
        // LoadMetricStatsImpl mark the host load updates of the cluster when idle clusters are
        // skipped.
        HostUtility::chargeRequestIssued(*host);
        host->stats().rq_active_.dec();
        HostUtility::chargeRequestSuccess(*host);
        host->loadMetricStats().add("cpu_utilization", 0.5);
      }
    }
    state.ResumeTiming();
    fixture.sendLoadReport();
  }
}

// Shared state for the multi-threaded worker benchmarks below. Each worker thread operates on its
// own real HostImpl belonging to the same BenchmarkClusterInfo, isolating the shared
// HostLoadUpdates::mark() cost from per-host stat contention.
struct WorkerBenchmarkState {
  explicit WorkerBenchmarkState(bool skip_idle_clusters, int num_threads) {
    scoped_runtime.mergeValues(
        {{"envoy.restart_features.lrs_skip_idle_clusters", skip_idle_clusters ? "true" : "false"}});
    cluster_info = std::make_shared<BenchmarkClusterInfo>("worker_benchmark_cluster");
    hosts.reserve(num_threads);
    envoy::config::core::v3::Locality locality;
    for (int i = 0; i < num_threads; i++) {
      hosts.push_back(
          makeTestHost(cluster_info, absl::StrCat("tcp://10.0.0.1:", 1000 + i), locality));
    }
  }

  TestScopedRuntime scoped_runtime;
  std::shared_ptr<BenchmarkClusterInfo> cluster_info;
  HostVector hosts;
  HostLoadUpdates::ReporterSlot reporter_slot;
};

// Measures the worker-thread cost of charging a request (issue + complete) on hosts of a shared
// cluster. When `with_periodic_take` is true and skipping is enabled, thread 0 periodically clears
// a reporter bit to exercise the cache-line invalidation on the subsequent mark().
void bmWorkerChargeRequest(::benchmark::State& state, bool skip_idle_clusters,
                           bool with_periodic_take) {
  if (benchmark::skipExpensiveBenchmarks() && state.threads() > 2) {
    state.SkipWithError("Skipping expensive benchmark in test mode");
    return;
  }

  static std::unique_ptr<WorkerBenchmarkState> shared;
  if (state.thread_index() == 0) {
    shared = std::make_unique<WorkerBenchmarkState>(skip_idle_clusters, state.threads());
  }

  Host* host = nullptr;
  HostLoadUpdates* host_load_updates = nullptr;
  uint64_t reporter_bit = 0;
  uint64_t iter = 0;
  for (auto _ : state) { // NOLINT
    if (host == nullptr) {
      host = shared->hosts[state.thread_index()].get();
      host_load_updates = &shared->cluster_info->hostLoadUpdates();
      reporter_bit = shared->reporter_slot.bit();
    }
    HostUtility::chargeRequestIssued(*host);
    host->stats().rq_active_.dec();
    HostUtility::chargeRequestSuccess(*host);
    if (with_periodic_take && skip_idle_clusters && state.thread_index() == 0 &&
        (++iter & 1023) == 0) {
      ::benchmark::DoNotOptimize(host_load_updates->take(reporter_bit));
    }
  }
  state.SetItemsProcessed(state.iterations());

  if (state.thread_index() == 0) {
    shared.reset();
  }
}

// Measures the worker-thread cost of recording an ORCA custom load metric on hosts of a shared
// cluster.
void bmWorkerRecordLoadMetric(::benchmark::State& state, bool skip_idle_clusters) {
  if (benchmark::skipExpensiveBenchmarks() && state.threads() > 2) {
    state.SkipWithError("Skipping expensive benchmark in test mode");
    return;
  }

  static std::unique_ptr<WorkerBenchmarkState> shared;
  if (state.thread_index() == 0) {
    shared = std::make_unique<WorkerBenchmarkState>(skip_idle_clusters, state.threads());
  }

  Host* host = nullptr;
  for (auto _ : state) { // NOLINT
    if (host == nullptr) {
      host = shared->hosts[state.thread_index()].get();
    }
    host->loadMetricStats().add("cpu_utilization", 0.5);
  }
  state.SetItemsProcessed(state.iterations());

  if (state.thread_index() == 0) {
    shared.reset();
  }
}

// The mock clusters are expensive to set up, so the number of clusters is kept moderate and the
// number of hosts per cluster is the main knob for the total number of hosts.
BENCHMARK_CAPTURE(bmStartLoadReportPeriod, SendAllClusters, true)->Range(8, 512);
BENCHMARK_CAPTURE(bmStartLoadReportPeriod, ExplicitClusters, false)->Range(8, 512);

// {clusters, hosts per cluster}
#define SEND_LOAD_STATS_REQUEST_RANGES Ranges({{8, 512}, {8, 512}})

BENCHMARK_CAPTURE(bmSendLoadStatsRequest, IdleClusters_VisitAll, false, 0.0)
    ->SEND_LOAD_STATS_REQUEST_RANGES;
BENCHMARK_CAPTURE(bmSendLoadStatsRequest, IdleClusters_SkipIdle, true, 0.0)
    ->SEND_LOAD_STATS_REQUEST_RANGES;
BENCHMARK_CAPTURE(bmSendLoadStatsRequest, TenPercentActive_VisitAll, false, 0.1)
    ->SEND_LOAD_STATS_REQUEST_RANGES;
BENCHMARK_CAPTURE(bmSendLoadStatsRequest, TenPercentActive_SkipIdle, true, 0.1)
    ->SEND_LOAD_STATS_REQUEST_RANGES;
BENCHMARK_CAPTURE(bmSendLoadStatsRequest, AllActive_VisitAll, false, 1.0)
    ->SEND_LOAD_STATS_REQUEST_RANGES;
BENCHMARK_CAPTURE(bmSendLoadStatsRequest, AllActive_SkipIdle, true, 1.0)
    ->SEND_LOAD_STATS_REQUEST_RANGES;

BENCHMARK_CAPTURE(bmWorkerChargeRequest, VisitAll, false, false)->ThreadRange(1, 16)->UseRealTime();
BENCHMARK_CAPTURE(bmWorkerChargeRequest, SkipIdle, true, false)->ThreadRange(1, 16)->UseRealTime();
BENCHMARK_CAPTURE(bmWorkerChargeRequest, WithPeriodicTake_VisitAll, false, true)
    ->ThreadRange(1, 16)
    ->UseRealTime();
BENCHMARK_CAPTURE(bmWorkerChargeRequest, WithPeriodicTake_SkipIdle, true, true)
    ->ThreadRange(1, 16)
    ->UseRealTime();
BENCHMARK_CAPTURE(bmWorkerRecordLoadMetric, VisitAll, false)->ThreadRange(1, 16)->UseRealTime();
BENCHMARK_CAPTURE(bmWorkerRecordLoadMetric, SkipIdle, true)->ThreadRange(1, 16)->UseRealTime();

} // namespace
} // namespace Upstream
} // namespace Envoy

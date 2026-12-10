#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/runtime/runtime.h"
#include "envoy/upstream/resource_manager.h"

#include "source/common/common/random_generator.h"
#include "source/common/init/manager_impl.h"
#include "source/common/init/target_impl.h"
#include "source/common/init/watcher_impl.h"
#include "source/common/memory/stats.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/runtime/runtime_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/extensions/clusters/static/static_cluster.h"

#include "test/benchmark/main.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "benchmark/benchmark.h"

namespace Envoy {
namespace Upstream {
namespace {

// Minimal Runtime::Loader backed by a real Runtime::SnapshotImpl so tight hot-path loops avoid
// GMock mutex overhead while still exercising SnapshotImpl's absl::flat_hash_map lookups.
class FastRuntimeLoader : public Runtime::Loader {
public:
  FastRuntimeLoader()
      : stats_{ALL_RUNTIME_STATS(POOL_COUNTER_PREFIX(store_, "runtime."),
                                 POOL_GAUGE_PREFIX(store_, "runtime."))} {
    // Seed the snapshot with unrelated keys so SnapshotImpl::values_ behaves like a realistic
    // non-empty hash table during lookups.
    Protobuf::Struct proto;
    auto& fields = *proto.mutable_fields();
    for (int i = 0; i < 64; ++i) {
      fields[absl::StrCat("benchmark.dummy_key_", i)].set_number_value(i);
    }
    absl::Status status = absl::OkStatus();
    std::vector<Runtime::Snapshot::OverrideLayerConstPtr> layers;
    layers.emplace_back(std::make_unique<const Runtime::ProtoLayer>("static", proto, status));
    RELEASE_ASSERT(status.ok(), std::string(status.message()));
    snapshot_ = std::make_shared<Runtime::SnapshotImpl>(random_, stats_, std::move(layers));
  }

  absl::Status initialize(Upstream::ClusterManager&) override { return absl::OkStatus(); }
  const Runtime::Snapshot& snapshot() const override { return *snapshot_; }
  Runtime::SnapshotConstSharedPtr threadsafeSnapshot() override { return snapshot_; }
  absl::Status mergeValues(const absl::node_hash_map<std::string, std::string>&) override {
    return absl::OkStatus();
  }
  void startRtdsSubscriptions(ReadyCallback on_done) override { on_done(); }
  Stats::Scope& getRootScope() override { return *store_.rootScope(); }
  void countDeprecatedFeatureUse() const override {}
  absl::Status onWorkerThreadsRegistered() override { return absl::OkStatus(); }
  Common::CallbackHandlePtr addUpdateCallback(UpdateCallback) override { return nullptr; }

private:
  Stats::IsolatedStoreImpl store_;
  Runtime::RuntimeStats stats_;
  Random::RandomGeneratorImpl random_;
  std::shared_ptr<Runtime::SnapshotImpl> snapshot_;
};

std::string makeClusterName(size_t target_len, int index) {
  const std::string suffix = absl::StrCat("_", index);
  if (target_len <= suffix.size() + 8) {
    return absl::StrCat("cluster", suffix);
  }
  static constexpr absl::string_view XdstpPrefix =
      "xdstp://traffic-director-global.xds.googleapis.com/envoy.config.cluster.v3.Cluster/";
  std::string name;
  name.reserve(target_len);
  if (target_len > XdstpPrefix.size() + suffix.size()) {
    name.append(XdstpPrefix.data(), XdstpPrefix.size());
  } else {
    name.append("cluster_");
  }
  if (name.size() + suffix.size() < target_len) {
    name.append(target_len - name.size() - suffix.size(), 'c');
  }
  name.append(suffix);
  return name;
}

envoy::config::cluster::v3::Cluster makeStaticClusterConfig(const std::string& name,
                                                            bool with_retry_budget) {
  envoy::config::cluster::v3::Cluster cluster;
  cluster.set_name(name);
  cluster.set_type(envoy::config::cluster::v3::Cluster::STATIC);
  cluster.set_lb_policy(envoy::config::cluster::v3::Cluster::ROUND_ROBIN);
  cluster.mutable_connect_timeout()->set_seconds(1);
  auto* endpoint = cluster.mutable_load_assignment()
                       ->add_endpoints()
                       ->add_lb_endpoints()
                       ->mutable_endpoint()
                       ->mutable_address()
                       ->mutable_socket_address();
  endpoint->set_address("127.0.0.1");
  endpoint->set_port_value(1234);
  if (with_retry_budget) {
    auto* threshold = cluster.mutable_circuit_breakers()->add_thresholds();
    threshold->set_priority(envoy::config::core::v3::DEFAULT);
    threshold->mutable_retry_budget()->mutable_budget_percent()->set_value(20.0);
    threshold->mutable_retry_budget()->mutable_min_retry_concurrency()->set_value(3);
  }
  return cluster;
}

struct ClusterBenchmarkFixture {
  ClusterBenchmarkFixture() : api_(Api::createApiForTest(server_context_.store_, random_)) {
    ON_CALL(server_context_, api()).WillByDefault(testing::ReturnRef(*api_));
    ON_CALL(server_context_, runtime()).WillByDefault(testing::ReturnRef(fast_runtime_));
  }

  std::shared_ptr<StaticClusterImpl>
  createAndInitCluster(const envoy::config::cluster::v3::Cluster& config) {
    ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr, false);
    auto status_or_cluster = factory_.createClusterImpl(config, factory_context);
    RELEASE_ASSERT(status_or_cluster.ok(), std::string(status_or_cluster.status().message()));
    auto cluster = std::dynamic_pointer_cast<StaticClusterImpl>(status_or_cluster->first);
    cluster->initialize([] { return absl::OkStatus(); });
    return cluster;
  }

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  Random::RandomGeneratorImpl random_;
  Api::ApiPtr api_;
  FastRuntimeLoader fast_runtime_;
  StaticClusterFactory factory_;
};

// Measures ClusterInfoImpl::maintenanceMode() per-request data-plane latency.
void bmMaintenanceMode(::benchmark::State& state) {
  const size_t name_len = static_cast<size_t>(state.range(0));
  ClusterBenchmarkFixture fixture;
  auto cluster =
      fixture.createAndInitCluster(makeStaticClusterConfig(makeClusterName(name_len, 0), false));
  const ClusterInfo& info = *cluster->info();

  for (auto _ : state) { // NOLINT: Silences warning about dead store
    bool in_maintenance = info.maintenanceMode();
    ::benchmark::DoNotOptimize(in_maintenance);
  }
}
BENCHMARK(bmMaintenanceMode)->Arg(16)->Arg(120)->Arg(260)->Arg(600);

// Measures the per-HTTP-request ResourceManager hot path: canCreate() + inc() + dec().
void bmResourceRequestsCycle(::benchmark::State& state) {
  const size_t name_len = static_cast<size_t>(state.range(0));
  ClusterBenchmarkFixture fixture;
  auto cluster =
      fixture.createAndInitCluster(makeStaticClusterConfig(makeClusterName(name_len, 0), false));
  ResourceLimit& requests = cluster->info()->resourceManager(ResourcePriority::Default).requests();

  for (auto _ : state) { // NOLINT: Silences warning about dead store
    bool allowed = requests.canCreate();
    ::benchmark::DoNotOptimize(allowed);
    requests.inc();
    requests.dec();
  }
}
BENCHMARK(bmResourceRequestsCycle)->Arg(16)->Arg(120)->Arg(260)->Arg(600);

// Measures ResourceManager retries().canCreate() with default max_retries (arg1=0) and
// proto-configured retry_budget (arg1=1).
void bmResourceRetriesCanCreate(::benchmark::State& state) {
  const size_t name_len = static_cast<size_t>(state.range(0));
  const bool with_retry_budget = state.range(1) != 0;
  ClusterBenchmarkFixture fixture;
  auto cluster = fixture.createAndInitCluster(
      makeStaticClusterConfig(makeClusterName(name_len, 0), with_retry_budget));
  ResourceLimit& retries = cluster->info()->resourceManager(ResourcePriority::Default).retries();

  for (auto _ : state) { // NOLINT: Silences warning about dead store
    bool allowed = retries.canCreate();
    ::benchmark::DoNotOptimize(allowed);
  }
}
BENCHMARK(bmResourceRetriesCanCreate)
    ->Args({16, 0})
    ->Args({120, 0})
    ->Args({260, 0})
    ->Args({600, 0})
    ->Args({16, 1})
    ->Args({120, 1})
    ->Args({260, 1})
    ->Args({600, 1});

// Measures cluster creation + initialization speed and resting per-cluster heap memory.
void bmClusterCreateAndInit(::benchmark::State& state) {
  const size_t name_len = static_cast<size_t>(state.range(0));
  const int num_clusters = benchmark::skipExpensiveBenchmarks() ? 10 : 200;

  std::vector<envoy::config::cluster::v3::Cluster> configs;
  configs.reserve(num_clusters);
  for (int i = 0; i < num_clusters; ++i) {
    configs.push_back(makeStaticClusterConfig(makeClusterName(name_len, i), false));
  }

  // Warm up singletons and symbol tables once outside the measurement window.
  {
    ClusterBenchmarkFixture warmup_fixture;
    auto warmup = warmup_fixture.createAndInitCluster(
        makeStaticClusterConfig(makeClusterName(name_len, -1), false));
    ::benchmark::DoNotOptimize(warmup);
  }

  double last_bytes_per_cluster = 0.0;
  for (auto _ : state) { // NOLINT: Silences warning about dead store
    state.PauseTiming();
    ClusterBenchmarkFixture fixture;
    std::vector<std::shared_ptr<StaticClusterImpl>> clusters;
    clusters.reserve(num_clusters);
    const uint64_t start_mem = Memory::Stats::totalCurrentlyAllocated();
    state.ResumeTiming();

    for (int i = 0; i < num_clusters; ++i) {
      clusters.push_back(fixture.createAndInitCluster(configs[i]));
    }

    state.PauseTiming();
    const uint64_t end_mem = Memory::Stats::totalCurrentlyAllocated();
    if (end_mem > start_mem) {
      last_bytes_per_cluster = static_cast<double>(end_mem - start_mem) / num_clusters;
    }
    clusters.clear();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * num_clusters);
  state.counters["bytes_per_cluster"] = last_bytes_per_cluster;
}
BENCHMARK(bmClusterCreateAndInit)->Arg(16)->Arg(120)->Arg(260)->Unit(::benchmark::kMillisecond);

// Measures Init::ManagerImpl memory and init speed for zero-target and one-target managers.
void bmInitManager(::benchmark::State& state) {
  const size_t name_len = static_cast<size_t>(state.range(0));
  const bool with_target = state.range(1) != 0;
  const int num_managers = benchmark::skipExpensiveBenchmarks() ? 50 : 1000;

  std::vector<std::string> names;
  names.reserve(num_managers);
  for (int i = 0; i < num_managers; ++i) {
    names.push_back(absl::StrCat("Cluster ", makeClusterName(name_len, i)));
  }

  Init::WatcherImpl watcher("bench_watcher", []() {});
  double last_bytes_per_manager = 0.0;
  for (auto _ : state) { // NOLINT: Silences warning about dead store
    state.PauseTiming();
    std::vector<std::unique_ptr<Init::ManagerImpl>> managers;
    managers.reserve(num_managers);
    std::vector<std::unique_ptr<Init::TargetImpl>> targets;
    if (with_target) {
      targets.reserve(num_managers);
      for (int i = 0; i < num_managers; ++i) {
        targets.push_back(std::make_unique<Init::TargetImpl>("t", []() {}));
      }
    }
    const uint64_t start_mem = Memory::Stats::totalCurrentlyAllocated();
    state.ResumeTiming();

    for (int i = 0; i < num_managers; ++i) {
      auto mgr = std::make_unique<Init::ManagerImpl>(names[i]);
      if (with_target) {
        mgr->add(*targets[i]);
      }
      mgr->initialize(watcher);
      if (with_target) {
        targets[i]->ready();
      }
      managers.push_back(std::move(mgr));
    }

    state.PauseTiming();
    const uint64_t end_mem = Memory::Stats::totalCurrentlyAllocated();
    if (end_mem > start_mem) {
      last_bytes_per_manager = static_cast<double>(end_mem - start_mem) / num_managers;
    }
    managers.clear();
    targets.clear();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * num_managers);
  state.counters["bytes_per_manager"] = last_bytes_per_manager;
}
BENCHMARK(bmInitManager)
    ->Args({16, 0})
    ->Args({260, 0})
    ->Args({16, 1})
    ->Args({260, 1})
    ->Unit(::benchmark::kMicrosecond);

} // namespace
} // namespace Upstream
} // namespace Envoy

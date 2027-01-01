#include <memory>
#include <string>
#include <vector>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/config_source.pb.h"

#include "source/common/api/api_impl.h"
#include "source/common/common/cleanup.h"
#include "source/common/common/thread.h"
#include "source/common/config/decoded_resource_impl.h"
#include "source/common/config/null_grpc_mux_impl.h"
#include "source/common/config/utility.h"
#include "source/common/event/dispatcher_impl.h"
#include "source/common/event/libevent.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/runtime/runtime_impl.h"
#include "source/common/stats/allocator.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/stats/thread_local_store.h"
#include "source/common/thread_local/thread_local_impl.h"
#include "source/common/upstream/cds_api_helper.h"
#include "source/common/upstream/cluster_factory_impl.h"
#include "source/common/upstream/cluster_manager_impl.h"

#include "test/benchmark/main.h"
#include "test/common/upstream/cluster_manager_impl_test_common.h"
#include "test/common/upstream/test_cluster_manager.h"
#include "test/common/upstream/utility.h"
#include "test/mocks/protobuf/mocks.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/real_threads_test_helper.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "benchmark/benchmark.h"
#include "gmock/gmock.h"

namespace Envoy {
namespace Upstream {
namespace {

using ::testing::NiceMock;
using ::testing::Return;
using ::testing::ReturnRef;

static std::unique_ptr<Thread::RealThreadsTestHelper>
createRealThreadsHelper(uint32_t num_threads) {
  if (!Event::Libevent::Global::initialized()) {
    Event::Libevent::Global::initialize();
  }
  return std::make_unique<Thread::RealThreadsTestHelper>(num_threads);
}

/**
 * Multi-threaded benchmark fixture managing real worker threads and ThreadLocal::InstanceImpl
 * via Envoy's RealThreadsTestHelper.
 *
 * Simulates a realistic multi-worker Envoy server configuration where ClusterManagerImpl
 * resides on the main dispatcher thread and propagates cluster updates across worker threads.
 *
 * Benchmarking Best Practices & Noise Reduction:
 * - Build with optimizations: `-c opt --dynamic_mode=off`.
 * - Disable Address Space Layout Randomization (ASLR) to eliminate code layout and alignment noise:
 *     `setarch $(uname -m) -R <benchmark_binary>`
 * - Use multiple repetitions and adequate runtime to ensure statistical stability:
 *     `--benchmark_repetitions=10 --benchmark_min_time=2s`
 * - To isolate cluster update and cross-thread dispatch latency from benchmark test data creation,
 *   protobuf cluster and decoded resource generation is performed within `state.PauseTiming()`
 * blocks.
 */
class ClusterManagerBenchmarkFixture {
public:
  explicit ClusterManagerBenchmarkFixture(uint32_t num_threads, bool batching_enabled)
      : num_threads_(num_threads), real_threads_(createRealThreadsHelper(num_threads)) {
    scoped_runtime_.mergeValues(
        {{"envoy.reloadable_features.batch_cluster_updates", batching_enabled ? "true" : "false"}});

    real_threads_->runOnMainBlocking([this]() {
      factory_ = std::make_unique<NiceMock<TestClusterManagerFactory>>();
      stats_alloc_ =
          std::make_unique<Stats::Allocator>(factory_->server_context_.store_.symbolTable());
      stats_store_ = std::make_unique<Stats::ThreadLocalStoreImpl>(*stats_alloc_);
      stats_store_->initializeThreading(real_threads_->mainDispatcher(), real_threads_->tls());

      ON_CALL(factory_->server_context_, threadLocal())
          .WillByDefault(ReturnRef(real_threads_->tls()));
      ON_CALL(factory_->server_context_, mainThreadDispatcher())
          .WillByDefault(ReturnRef(real_threads_->mainDispatcher()));
      ON_CALL(factory_->server_context_, api()).WillByDefault(ReturnRef(real_threads_->api()));
      ON_CALL(factory_->server_context_, runtime())
          .WillByDefault(ReturnRef(scoped_runtime_.loader()));
      ON_CALL(factory_->server_context_, serverScope())
          .WillByDefault(ReturnRef(*stats_store_->rootScope()));
      ON_CALL(factory_->server_context_, scope())
          .WillByDefault(ReturnRef(*stats_store_->rootScope()));
      ON_CALL(factory_->server_context_.xds_manager_, adsMux())
          .WillByDefault(Return(std::make_shared<Config::NullGrpcMuxImpl>()));

      const auto bootstrap = defaultConfig();
      cm_ = TestClusterManagerImpl::createTestClusterManager(bootstrap, *factory_,
                                                             factory_->server_context_);
      ON_CALL(factory_->server_context_, clusterManager()).WillByDefault(ReturnRef(*cm_));
      THROW_IF_NOT_OK(cm_->initialize(bootstrap));
      cds_helper_ = std::make_unique<CdsApiHelper>(*cm_, "benchmark_cds_helper");
    });
    drainAll();
  }

  ~ClusterManagerBenchmarkFixture() {
    real_threads_->runOnMainBlocking([this]() {
      if (cm_ != nullptr) {
        cm_->shutdown();
      }
      cds_helper_.reset();
      cm_.reset();
      real_threads_->mainDispatcher().clearDeferredDeleteList();
    });
    drainAll();
    real_threads_->runOnMainBlocking([this]() {
      if (stats_store_ != nullptr) {
        stats_store_->shutdownThreading();
      }
      real_threads_->mainDispatcher().clearDeferredDeleteList();
    });
    real_threads_->shutdownThreading();
    real_threads_->exitThreads();
    stats_store_.reset();
    stats_alloc_.reset();
    factory_.reset();
  }

  void runOnMainBlocking(std::function<void()> work) { real_threads_->runOnMainBlocking(work); }

  void drainAll() { real_threads_->tlsBlock(); }

  std::vector<envoy::config::cluster::v3::Cluster>
  createClusters(uint32_t count, uint32_t hosts_per_cluster = 4,
                 const std::string& prefix = "bench_cluster_") {
    std::vector<envoy::config::cluster::v3::Cluster> clusters;
    clusters.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      envoy::config::cluster::v3::Cluster cluster;
      cluster.set_name(absl::StrCat(prefix, i));
      cluster.mutable_connect_timeout()->set_nanos(250000000);
      cluster.set_type(envoy::config::cluster::v3::Cluster::STATIC);
      cluster.set_lb_policy(envoy::config::cluster::v3::Cluster::ROUND_ROBIN);
      auto* load_assignment = cluster.mutable_load_assignment();
      load_assignment->set_cluster_name(cluster.name());
      auto* locality_endpoints = load_assignment->add_endpoints();
      for (uint32_t h = 0; h < hosts_per_cluster; ++h) {
        auto* addr = locality_endpoints->add_lb_endpoints()
                         ->mutable_endpoint()
                         ->mutable_address()
                         ->mutable_socket_address();
        addr->set_address("127.0.0.1");
        addr->set_port_value(10000 + i * hosts_per_cluster + h);
      }
      clusters.push_back(std::move(cluster));
    }
    return clusters;
  }

  std::vector<envoy::config::cluster::v3::Cluster>
  createUpdatedClusters(const std::vector<envoy::config::cluster::v3::Cluster>& base_clusters) {
    std::vector<envoy::config::cluster::v3::Cluster> updated_clusters;
    updated_clusters.reserve(base_clusters.size());
    for (const auto& base : base_clusters) {
      envoy::config::cluster::v3::Cluster updated = base;
      // Modify connect timeout to produce distinct config hash and trigger update path.
      updated.mutable_connect_timeout()->set_nanos(500000000);
      updated_clusters.push_back(std::move(updated));
    }
    return updated_clusters;
  }

  struct DecodedResourcesWrapper {
    std::unique_ptr<Protobuf::Arena> arena{std::make_unique<Protobuf::Arena>()};
    std::vector<Config::DecodedResourceImplPtr> owned_resources;
    std::vector<Config::DecodedResourceRef> resource_refs;
  };

  DecodedResourcesWrapper
  createDecodedResources(const std::vector<envoy::config::cluster::v3::Cluster>& clusters,
                         const std::string& version) {
    DecodedResourcesWrapper wrapper;
    wrapper.owned_resources.reserve(clusters.size());
    wrapper.resource_refs.reserve(clusters.size());
    for (const auto& cluster : clusters) {
      auto owned_proto = Protobuf::Arena::MakeUnique<envoy::config::cluster::v3::Cluster>(
          wrapper.arena.get(), cluster);
      auto owned = std::make_unique<Config::DecodedResourceImpl>(
          std::move(owned_proto), cluster.name(), std::vector<std::string>{}, version);
      wrapper.resource_refs.push_back(*owned);
      wrapper.owned_resources.push_back(std::move(owned));
    }
    return wrapper;
  }

  void applyConfigUpdate(const DecodedResourcesWrapper& added,
                         const Protobuf::RepeatedPtrField<std::string>& removed,
                         const std::string& version) {
    runOnMainBlocking([this, &added, &removed, &version]() {
      // Explicitly open a batch scope here since CdsApiHelper does not yet create one in this PR.
      // When batching is disabled via runtime guard, createSourceBatch() returns nullptr.
      auto batch = cm_->createSourceBatch();
      auto [added_or_updated, exception_msgs] =
          cds_helper_->onConfigUpdate(added.resource_refs, removed, version);
      RELEASE_ASSERT(exception_msgs.empty(), absl::StrJoin(exception_msgs, "; "));
      RELEASE_ASSERT(added_or_updated == added.resource_refs.size(),
                     absl::StrCat("Expected ", added.resource_refs.size(),
                                  " clusters applied, got ", added_or_updated));
    });
    drainAll();
  }

  Thread::RealThreadsTestHelper& threads() { return *real_threads_; }
  uint32_t numThreads() const { return num_threads_; }

private:
  const uint32_t num_threads_;
  TestScopedRuntime scoped_runtime_;
  std::unique_ptr<Thread::RealThreadsTestHelper> real_threads_;
  std::unique_ptr<NiceMock<TestClusterManagerFactory>> factory_;
  std::unique_ptr<Stats::Allocator> stats_alloc_;
  std::unique_ptr<Stats::ThreadLocalStoreImpl> stats_store_;
  std::unique_ptr<TestClusterManagerImpl> cm_;
  std::unique_ptr<CdsApiHelper> cds_helper_;
};

/**
 * Fixture for measuring direct thread local slot cross-thread dispatch contention.
 */
class DirectTlsBenchmarkFixture {
public:
  explicit DirectTlsBenchmarkFixture(uint32_t num_threads)
      : num_threads_(num_threads), real_threads_(createRealThreadsHelper(num_threads)) {
    real_threads_->runOnMainBlocking([this]() {
      slot_ = ThreadLocal::TypedSlot<ThreadState>::makeUnique(real_threads_->tls());
      slot_->set([](Event::Dispatcher&) -> std::shared_ptr<ThreadState> {
        return std::make_shared<ThreadState>();
      });
    });
  }

  struct ThreadState : public ThreadLocal::ThreadLocalObject {
    uint64_t counter_{0};
  };

  ~DirectTlsBenchmarkFixture() {
    real_threads_->runOnMainBlocking([this]() { slot_.reset(); });
    real_threads_->shutdownThreading();
    real_threads_->exitThreads();
  }

  void dispatchUnbatched(uint32_t num_actions) {
    real_threads_->runOnMainBlocking([this, num_actions]() {
      for (uint32_t i = 0; i < num_actions; ++i) {
        slot_->runOnAllThreads([](OptRef<ThreadState> obj) {
          if (obj.has_value()) {
            obj->counter_++;
          }
        });
      }
    });
    real_threads_->tlsBlock();
  }

  void dispatchBatched(uint32_t num_actions) {
    real_threads_->runOnMainBlocking([this, num_actions]() {
      slot_->runOnAllThreads([num_actions](OptRef<ThreadState> obj) {
        if (obj.has_value()) {
          for (uint32_t i = 0; i < num_actions; ++i) {
            obj->counter_++;
          }
        }
      });
    });
    real_threads_->tlsBlock();
  }

  uint32_t numThreads() const { return num_threads_; }

private:
  const uint32_t num_threads_;
  std::unique_ptr<Thread::RealThreadsTestHelper> real_threads_;
  ThreadLocal::TypedSlotPtr<ThreadState> slot_;
};

// --- Benchmark Functions ---

/**
 * Measures the latency of adding K new dynamic clusters via CDS onConfigUpdate across M worker
 * threads.
 *
 * In unbatched mode, each cluster addition triggers an independent thread-local cluster allocation
 * and priority set update across all M worker threads. In batched mode, all K additions are
 * deferred and dispatched in a single batch TLS callback.
 */
static void BM_CdsClusterAddition(::benchmark::State& state, bool batching_enabled) {
  const uint32_t cluster_count = state.range(0);
  const uint32_t thread_count = state.range(1);

  ClusterManagerBenchmarkFixture fixture(thread_count, batching_enabled);
  const auto clusters = fixture.createClusters(cluster_count);
  const auto resources = fixture.createDecodedResources(clusters, "v1");
  Protobuf::RepeatedPtrField<std::string> empty_removed;
  Protobuf::RepeatedPtrField<std::string> removed_clusters;
  for (const auto& cluster : clusters) {
    removed_clusters.Add(std::string(cluster.name()));
  }
  ClusterManagerBenchmarkFixture::DecodedResourcesWrapper empty_added;

  uint64_t iter = 0;
  for (auto _ : state) {
    fixture.applyConfigUpdate(resources, empty_removed, absl::StrCat("add_", iter));

    state.PauseTiming();
    fixture.applyConfigUpdate(empty_added, removed_clusters, absl::StrCat("rm_", iter));
    ++iter;
    state.ResumeTiming();
  }

  state.SetItemsProcessed(state.iterations() * cluster_count);
  state.counters["clusters"] = cluster_count;
  state.counters["threads"] = thread_count;
}

static void BM_CdsClusterAdditionBatched(::benchmark::State& state) {
  BM_CdsClusterAddition(state, true);
}
static void BM_CdsClusterAdditionUnbatched(::benchmark::State& state) {
  BM_CdsClusterAddition(state, false);
}

/**
 * Measures the latency of modifying K existing dynamic clusters via CDS onConfigUpdate across M
 * worker threads.
 *
 * Evaluates warming cluster state transition and member/priority updates. Batched mode coalesces
 * thread-local cluster modifications and load balancer reinitializations into batched TLS
 * dispatches (up to 32 callbacks per chunk).
 */
static void BM_CdsClusterUpdate(::benchmark::State& state, bool batching_enabled) {
  const uint32_t cluster_count = state.range(0);
  const uint32_t thread_count = state.range(1);

  ClusterManagerBenchmarkFixture fixture(thread_count, batching_enabled);
  const auto initial_clusters = fixture.createClusters(cluster_count);
  const auto initial_resources = fixture.createDecodedResources(initial_clusters, "v1");
  const auto updated_clusters = fixture.createUpdatedClusters(initial_clusters);
  const auto updated_resources = fixture.createDecodedResources(updated_clusters, "v2");
  Protobuf::RepeatedPtrField<std::string> empty_removed;
  fixture.applyConfigUpdate(initial_resources, empty_removed, "v0");

  bool use_updated = true;
  uint64_t iter = 0;
  for (auto _ : state) {
    fixture.applyConfigUpdate(use_updated ? updated_resources : initial_resources, empty_removed,
                              absl::StrCat("upd_", iter));
    use_updated = !use_updated;
    ++iter;
  }

  state.SetItemsProcessed(state.iterations() * cluster_count);
  state.counters["clusters"] = cluster_count;
  state.counters["threads"] = thread_count;
}

static void BM_CdsClusterUpdateBatched(::benchmark::State& state) {
  BM_CdsClusterUpdate(state, true);
}
static void BM_CdsClusterUpdateUnbatched(::benchmark::State& state) {
  BM_CdsClusterUpdate(state, false);
}

/**
 * Measures the latency of removing K active clusters via CDS onConfigUpdate across M worker
 * threads.
 *
 * In unbatched mode, each cluster removal posts an independent TLS cleanup callback to all M
 * workers. In batched mode, removals are accumulated in pending_tls_callbacks_ and flushed in
 * chunks of up to 32 callbacks.
 */
static void BM_CdsClusterRemoval(::benchmark::State& state, bool batching_enabled) {
  const uint32_t cluster_count = state.range(0);
  const uint32_t thread_count = state.range(1);

  ClusterManagerBenchmarkFixture fixture(thread_count, batching_enabled);
  const auto clusters = fixture.createClusters(cluster_count);
  const auto resources = fixture.createDecodedResources(clusters, "v1");
  Protobuf::RepeatedPtrField<std::string> empty_removed;
  Protobuf::RepeatedPtrField<std::string> removed_clusters;
  for (const auto& cluster : clusters) {
    removed_clusters.Add(std::string(cluster.name()));
  }
  ClusterManagerBenchmarkFixture::DecodedResourcesWrapper empty_added;

  uint64_t iter = 0;
  for (auto _ : state) {
    state.PauseTiming();
    fixture.applyConfigUpdate(resources, empty_removed, absl::StrCat("add_", iter));
    state.ResumeTiming();

    fixture.applyConfigUpdate(empty_added, removed_clusters, absl::StrCat("rm_", iter));
    ++iter;
  }

  state.SetItemsProcessed(state.iterations() * cluster_count);
  state.counters["clusters"] = cluster_count;
  state.counters["threads"] = thread_count;
}

static void BM_CdsClusterRemovalBatched(::benchmark::State& state) {
  BM_CdsClusterRemoval(state, true);
}
static void BM_CdsClusterRemovalUnbatched(::benchmark::State& state) {
  BM_CdsClusterRemoval(state, false);
}

/**
 * Direct benchmark of raw ThreadLocal::Slot cross-thread dispatch latency.
 *
 * Measures the pure dispatch and event loop queueing overhead of K cross-thread actions across
 * M worker threads without cluster manager or configuration parsing overhead.
 */
static void BM_DirectTlsDispatch(::benchmark::State& state, bool batched) {
  const uint32_t action_count = state.range(0);
  const uint32_t thread_count = state.range(1);

  DirectTlsBenchmarkFixture fixture(thread_count);

  for (auto _ : state) {
    if (batched) {
      fixture.dispatchBatched(action_count);
    } else {
      fixture.dispatchUnbatched(action_count);
    }
  }

  state.SetItemsProcessed(state.iterations() * action_count);
  state.counters["actions"] = action_count;
  state.counters["threads"] = thread_count;
}

static void BM_DirectTlsDispatchBatched(::benchmark::State& state) {
  BM_DirectTlsDispatch(state, true);
}
static void BM_DirectTlsDispatchUnbatched(::benchmark::State& state) {
  BM_DirectTlsDispatch(state, false);
}

static void ClusterArgs(::benchmark::internal::Benchmark* b) {
  for (int threads : {1, 4, 8, 16}) {
    for (int clusters : {10, 50, 100, 500}) {
      b->Args({clusters, threads});
    }
  }
}

static void TlsArgs(::benchmark::internal::Benchmark* b) {
  for (int threads : {1, 4, 8, 16}) {
    for (int actions : {10, 50, 100, 500, 1000}) {
      b->Args({actions, threads});
    }
  }
}

BENCHMARK(BM_CdsClusterAdditionBatched)
    ->Apply(ClusterArgs)
    ->Unit(::benchmark::kMillisecond)
    ->UseRealTime();
BENCHMARK(BM_CdsClusterAdditionUnbatched)
    ->Apply(ClusterArgs)
    ->Unit(::benchmark::kMillisecond)
    ->UseRealTime();
BENCHMARK(BM_CdsClusterUpdateBatched)
    ->Apply(ClusterArgs)
    ->Unit(::benchmark::kMillisecond)
    ->UseRealTime();
BENCHMARK(BM_CdsClusterUpdateUnbatched)
    ->Apply(ClusterArgs)
    ->Unit(::benchmark::kMillisecond)
    ->UseRealTime();
BENCHMARK(BM_CdsClusterRemovalBatched)
    ->Apply(ClusterArgs)
    ->Unit(::benchmark::kMillisecond)
    ->UseRealTime();
BENCHMARK(BM_CdsClusterRemovalUnbatched)
    ->Apply(ClusterArgs)
    ->Unit(::benchmark::kMillisecond)
    ->UseRealTime();

BENCHMARK(BM_DirectTlsDispatchBatched)
    ->Apply(TlsArgs)
    ->Unit(::benchmark::kMicrosecond)
    ->UseRealTime();
BENCHMARK(BM_DirectTlsDispatchUnbatched)
    ->Apply(TlsArgs)
    ->Unit(::benchmark::kMicrosecond)
    ->UseRealTime();

} // namespace
} // namespace Upstream
} // namespace Envoy

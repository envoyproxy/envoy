// Note: this should be run with --compilation_mode=opt, and would benefit from a
// quiescent system with disabled cstate power management.
//
// Measures the admin /clusters endpoint in both formats. Besides the time, it reports:
//   output_mb:        size of the response.
//   chunks:           number of chunks the response was produced in.
//   largest_chunk_mb: size of the largest chunk, i.e. the most that is buffered at once by a
//                     caller that drains each chunk.
//   peak_heap_mb:     how much rendering one response raised the peak allocated heap. This includes
//                     temporaries that are freed before the first chunk is returned. It is sampled
//                     from another thread, so very short peaks can be missed. Only reported if the
//                     allocator supports it, e.g. tcmalloc.

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/core/v3/health_check.pb.h"
#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/http/query_params.h"
#include "envoy/server/admin.h"
#include "envoy/thread/thread.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/basic_resource_impl.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/memory/stats.h"
#include "source/common/network/utility.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/server/admin/clusters_handler.h"
#include "source/server/admin/clusters_request.h"

#include "test/benchmark/main.h"
#include "test/mocks/server/admin_stream.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/upstream/cluster.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/thread_factory_for_test.h"

#include "absl/strings/str_cat.h"
#include "absl/synchronization/notification.h"
#include "benchmark/benchmark.h"

namespace Envoy {
namespace Server {
namespace {

// The mocks below override every method /clusters calls per cluster, so that gmock's overhead does
// not end up in the measurements. The hosts and priority sets are the real implementations.

class FastResourceManager : public Upstream::ResourceManager {
public:
  // Upstream::ResourceManager
  ResourceLimit& connections() override { return limit_; }
  ResourceLimit& pendingRequests() override { return limit_; }
  ResourceLimit& requests() override { return limit_; }
  ResourceLimit& retries() override { return limit_; }
  ResourceLimit& connectionPools() override { return limit_; }
  uint64_t maxConnectionsPerHost() override { return 1024; }

private:
  BasicResourceLimitImpl limit_{1024};
};

class FastMockClusterInfo : public testing::StrictMock<Upstream::MockClusterInfo> {
public:
  explicit FastMockClusterInfo(const std::string& name)
      : cluster_name_(name), service_name_(absl::StrCat("service_", name)) {}

  // Upstream::ClusterInfo
  const std::string& name() const override { return cluster_name_; }
  const std::string& observabilityName() const override { return cluster_name_; }
  const std::string& edsServiceName() const override { return service_name_; }
  bool addedViaApi() const override { return true; }
  Upstream::ResourceManager& resourceManager(Upstream::ResourcePriority) const override {
    return fast_resource_manager_;
  }

private:
  const std::string cluster_name_;
  const std::string service_name_;
  mutable FastResourceManager fast_resource_manager_;
};

class FastMockCluster : public testing::StrictMock<Upstream::MockCluster> {
public:
  explicit FastMockCluster(const std::string& name)
      : fast_info_(std::make_shared<FastMockClusterInfo>(name)) {}

  // Upstream::Cluster
  Upstream::ClusterInfoConstSharedPtr info() const override { return fast_info_; }
  Upstream::Outlier::Detector* outlierDetector() override { return nullptr; }
  const Upstream::Outlier::Detector* outlierDetector() const override { return nullptr; }
  Upstream::PrioritySet& prioritySet() override { return priority_set_; }
  const Upstream::PrioritySet& prioritySet() const override { return priority_set_; }

  void setHosts(const Upstream::HostVectorConstSharedPtr& hosts) {
    priority_set_.updateHosts(
        0, Upstream::HostSetImpl::partitionHosts(hosts, Upstream::HostsPerLocalityImpl::empty()),
        nullptr, *hosts, {});
  }

private:
  const std::shared_ptr<FastMockClusterInfo> fast_info_;
  Upstream::PrioritySetImpl priority_set_;
};

class FastMockClusterManager : public testing::StrictMock<Upstream::MockClusterManager> {
public:
  // Upstream::ClusterManager
  ClusterInfoMaps clusters() const override { return clusters_; }
  OptRef<const Upstream::Cluster> getActiveCluster(absl::string_view name) const override {
    const auto it = clusters_.active_clusters_.find(name);
    if (it == clusters_.active_clusters_.end()) {
      return {};
    }
    return it->second.get();
  }

  ClusterInfoMaps clusters_;
};

class FastMockAdminStream : public testing::NiceMock<MockAdminStream> {
public:
  // AdminStream
  Http::Utility::QueryParamsMulti queryParams() const override { return params_; }

  Http::Utility::QueryParamsMulti params_;
};

// Runs a non-streaming handler as a Request, as AdminImpl does for /clusters.
// TODO: remove this once the JSON output is streamed too.
class BufferedClustersRequest : public Admin::Request {
public:
  BufferedClustersRequest(ClustersHandler& handler, AdminStream& admin_stream)
      : handler_(handler), admin_stream_(admin_stream) {}

  // Admin::Request
  Http::Code start(Http::ResponseHeaderMap& response_headers) override {
    return handler_.handlerClusters(response_headers, response_, admin_stream_);
  }
  bool nextChunk(Buffer::Instance& response) override {
    response.move(response_);
    return false;
  }

private:
  ClustersHandler& handler_;
  AdminStream& admin_stream_;
  Buffer::OwnedImpl response_;
};

// Tracks the peak allocated heap from construction until stop() is called. This uses the
// allocator's count of allocated bytes rather than the resident memory of the process, because the
// allocator keeps freed memory resident for reuse, which would hide most of what a request needs.
class PeakHeapSampler {
public:
  PeakHeapSampler() : start_(Memory::Stats::totalCurrentlyAllocated()), peak_(start_) {
    thread_ = Thread::threadFactoryForTest().createThread([this]() {
      started_.Notify();
      while (!done_) {
        peak_ = std::max(peak_, Memory::Stats::totalCurrentlyAllocated());
      }
    });
    started_.WaitForNotification();
  }

  // Returns how far the peak was above the heap size at construction, in bytes.
  uint64_t stop() {
    done_ = true;
    thread_->join();
    return peak_ - start_;
  }

  static bool supported() { return Memory::Stats::totalCurrentlyAllocated() > 0; }

private:
  const uint64_t start_;
  // Only accessed by the thread while it is running.
  uint64_t peak_;
  std::atomic<bool> done_{false};
  absl::Notification started_;
  Thread::ThreadPtr thread_;
};

struct ResponseStats {
  uint64_t bytes_{0};
  uint64_t chunks_{0};
  uint64_t largest_chunk_{0};
};

class ClustersHandlerSpeedTest {
public:
  ClustersHandlerSpeedTest() : handler_(server_) {
    ON_CALL(server_, clusterManager()).WillByDefault(testing::ReturnRef(cluster_manager_));
    locality_->set_region("us-east-1");
    locality_->set_zone("us-east-1a");
    locality_->set_sub_zone("rack-1");
  }

  // Makes the cluster manager return `num_clusters` clusters with `hosts_per_cluster` hosts each.
  // Clusters are slow to construct, so they are kept for reuse.
  void setSize(uint64_t num_clusters, uint64_t hosts_per_cluster) {
    if (num_clusters == num_clusters_ && hosts_per_cluster == hosts_per_cluster_) {
      return;
    }
    num_clusters_ = num_clusters;
    hosts_per_cluster_ = hosts_per_cluster;

    while (clusters_.size() < num_clusters) {
      clusters_.push_back(
          std::make_unique<FastMockCluster>(absl::StrCat("cluster_", clusters_.size())));
    }

    auto& active_clusters = cluster_manager_.clusters_.active_clusters_;
    active_clusters.clear();
    for (uint64_t i = 0; i < clusters_.size(); ++i) {
      FastMockCluster& cluster = *clusters_[i];
      if (i < num_clusters) {
        cluster.setHosts(makeHosts(i, hosts_per_cluster));
        active_clusters.emplace(cluster.info()->name(), cluster);
      } else {
        cluster.setHosts(std::make_shared<Upstream::HostVector>());
      }
    }
  }

  // Issues a /clusters request, draining each chunk as if it had been written to the network.
  ResponseStats request(bool json) {
    admin_stream_.params_ = {};
    if (json) {
      admin_stream_.params_.add("format", "json");
    }

    auto response_headers = Http::ResponseHeaderMapImpl::create();
    Admin::RequestPtr request = makeRequest(json);
    const Http::Code code = request->start(*response_headers);
    RELEASE_ASSERT(code == Http::Code::OK, "expected /clusters to succeed");

    ResponseStats stats;
    Buffer::OwnedImpl data;
    bool more = true;
    do {
      more = request->nextChunk(data);
      ++stats.chunks_;
      stats.bytes_ += data.length();
      stats.largest_chunk_ = std::max(stats.largest_chunk_, data.length());
      data.drain(data.length());
    } while (more);
    return stats;
  }

private:
  Admin::RequestPtr makeRequest(bool json) {
    if (json) {
      return std::make_unique<BufferedClustersRequest>(handler_, admin_stream_);
    }
    return std::make_unique<ClustersRequest>(cluster_manager_, ClustersRequest::Format::Text,
                                             std::nullopt);
  }

  Upstream::HostVectorConstSharedPtr makeHosts(uint64_t cluster_index, uint64_t count) {
    auto hosts = std::make_shared<Upstream::HostVector>();
    hosts->reserve(count);
    for (uint64_t i = 0; i < count; ++i) {
      Upstream::HostSharedPtr host =
          Upstream::HostImpl::create(
              host_cluster_info_,
              absl::StrCat("host", i, ".cluster", cluster_index, ".example.com"),
              Network::Utility::parseInternetAddressNoThrow("10.0.0.1", i % 65535 + 1), nullptr,
              nullptr, 1, locality_,
              envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 0,
              envoy::config::core::v3::UNKNOWN)
              .value();
      // The JSON output omits zero values, so give some of the stats a value.
      host->stats().cx_total_.add(1000);
      host->stats().cx_connect_fail_.add(10);
      host->stats().rq_timeout_.add(10);
      hosts->push_back(std::move(host));
    }
    return hosts;
  }

  testing::NiceMock<MockInstance> server_;
  FastMockClusterManager cluster_manager_;
  // Shared by all requests, since gmock searches all existing mocks whenever one is destroyed. With
  // many clusters that would take longer than the request.
  FastMockAdminStream admin_stream_;
  // Only used to construct the hosts, so a single one is shared by all of them.
  const std::shared_ptr<Upstream::MockClusterInfo> host_cluster_info_{
      std::make_shared<testing::NiceMock<Upstream::MockClusterInfo>>()};
  const std::shared_ptr<envoy::config::core::v3::Locality> locality_{
      std::make_shared<envoy::config::core::v3::Locality>()};
  std::vector<std::unique_ptr<FastMockCluster>> clusters_;
  ClustersHandler handler_;
  uint64_t num_clusters_{0};
  uint64_t hosts_per_cluster_{0};
};

ClustersHandlerSpeedTest& testContext() {
  // This is leaked on purpose, and gmock told not to complain about it: destroying this many mocks
  // takes minutes, since gmock searches all existing mocks for each one. The flag has to be set at
  // exit, because main() restores all flags when it returns.
  static ClustersHandlerSpeedTest* context = []() {
    std::atexit([]() { GMOCK_FLAG_SET(catch_leaked_mocks, false); });
    return new ClustersHandlerSpeedTest();
  }();
  return *context;
}

double toMb(uint64_t bytes) { return bytes / 1e6; }

// NOLINTNEXTLINE(readability-identifier-naming)
void BM_Clusters(::benchmark::State& state, bool json) {
  const uint64_t num_clusters = state.range(0);
  const uint64_t hosts_per_cluster = state.range(1);
  if (Envoy::benchmark::skipExpensiveBenchmarks() && num_clusters * hosts_per_cluster > 1000) {
    state.SkipWithError("Skipping expensive benchmark");
    return;
  }

  ClustersHandlerSpeedTest& context = testContext();
  context.setSize(num_clusters, hosts_per_cluster);

  ResponseStats stats;
  for (auto _ : state) { // NOLINT
    stats = context.request(json);
  }
  RELEASE_ASSERT(stats.bytes_ > num_clusters * hosts_per_cluster * 100, "response is too small");

  state.counters["output_mb"] = toMb(stats.bytes_);
  state.counters["chunks"] = stats.chunks_;
  state.counters["largest_chunk_mb"] = toMb(stats.largest_chunk_);
  if (PeakHeapSampler::supported()) {
    // Measured in separate requests, so that the sampling doesn't affect the timing.
    uint64_t peak = 0;
    for (int i = 0; i < 3; ++i) {
      PeakHeapSampler sampler;
      context.request(json);
      peak = std::max(peak, sampler.stop());
    }
    state.counters["peak_heap_mb"] = toMb(peak);
  }
}

// Many small clusters, and a few large ones.
BENCHMARK_CAPTURE(BM_Clusters, text, false)
    ->ArgNames({"clusters", "hosts"})
    ->Args({100, 10})
    ->Args({1000, 10})
    ->Args({10000, 10})
    ->Args({10, 1000})
    ->Unit(::benchmark::kMillisecond);
BENCHMARK_CAPTURE(BM_Clusters, json, true)
    ->ArgNames({"clusters", "hosts"})
    ->Args({100, 10})
    ->Args({1000, 10})
    ->Args({10000, 10})
    ->Args({10, 1000})
    ->Unit(::benchmark::kMillisecond);

} // namespace
} // namespace Server
} // namespace Envoy

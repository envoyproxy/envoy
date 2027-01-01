#include <time.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/common/thread.h"
#include "source/common/memory/stats.h"

#include "test/integration/autonomous_upstream.h"
#include "test/integration/http_integration.h"
#include "test/test_common/environment.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "absl/strings/numbers.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace {

// How the ORIGINAL_DST cluster keeps its hosts.
enum class HostMode {
  // Hosts are added to the host set of the cluster on the main thread.
  Default,
  // Each worker thread keeps its own hosts (worker_local_host_cache).
  WorkerLocalHostCache,
};

std::string hostModeName(const testing::TestParamInfo<HostMode>& info) {
  return info.param == HostMode::Default ? "Default" : "WorkerLocalHostCache";
}

// The load is small by default, so that the tests are quick. Set these environment variables to
// measure a larger one.
uint32_t envOr(const std::string& name, uint32_t fallback) {
  uint32_t value = 0;
  const std::optional<std::string> text = TestEnvironment::getOptionalEnvVar(name);
  return text.has_value() && absl::SimpleAtoi(*text, &value) && value > 0 ? value : fallback;
}

uint64_t clockNs(clockid_t clock) {
  struct timespec ts{};
  clock_gettime(clock, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

// CPU time used by the main thread and by all of the worker threads of the server.
struct ServerCpu {
  uint64_t main_ns{0};
  uint64_t workers_ns{0};
};

// Measures how long a callback posted to the main thread of the server waits before it runs,
// about once per millisecond.
class MainThreadLagProbe {
public:
  explicit MainThreadLagProbe(Event::Dispatcher& main_dispatcher)
      : main_dispatcher_(main_dispatcher),
        thread_(Thread::threadFactoryForTest().createThread([this]() { run(); })) {}
  ~MainThreadLagProbe() { stop(); }

  // Stops the probe. The results below are valid afterwards.
  void stop() {
    if (thread_ != nullptr) {
      stop_.Notify();
      thread_->join();
      thread_.reset();
      std::sort(lags_ns_.begin(), lags_ns_.end());
    }
  }

  // The longest wait.
  uint64_t maxLagNs() const { return lags_ns_.back(); }

  // The wait that a callback posted at a random moment while the probe ran would have exceeded
  // with probability `fraction`. A callback posted while the probe was waiting for `lag` would
  // have waited for up to `lag`. A percentile over the samples of the probe does not show this:
  // the probe takes a single sample while the main thread is busy for a second, and about a
  // thousand per second while it is idle.
  uint64_t lagExceededNs(double fraction) const {
    // The answer is the wait `w` for which the time spent waiting longer than `w`, the sum of
    // (lag - w) over the waits longer than `w`, is `fraction` of the period.
    const double target = fraction * static_cast<double>(period_ns_);
    double sum = 0;
    for (size_t k = 1; k <= lags_ns_.size(); ++k) {
      // `sum` is the total of the k longest waits and `next` is the wait after them.
      sum += static_cast<double>(lags_ns_[lags_ns_.size() - k]);
      const double next =
          k < lags_ns_.size() ? static_cast<double>(lags_ns_[lags_ns_.size() - k - 1]) : 0;
      const double w = (sum - target) / static_cast<double>(k);
      if (w >= next) {
        return w > 0 ? static_cast<uint64_t>(w) : 0;
      }
    }
    return 0;
  }

private:
  void run() {
    const uint64_t start_ns = clockNs(CLOCK_MONOTONIC);
    do {
      absl::Notification ran;
      const uint64_t posted_ns = clockNs(CLOCK_MONOTONIC);
      main_dispatcher_.post([&ran]() { ran.Notify(); });
      ran.WaitForNotification();
      lags_ns_.push_back(clockNs(CLOCK_MONOTONIC) - posted_ns);
    } while (!stop_.WaitForNotificationWithTimeout(absl::Milliseconds(1)));
    period_ns_ = clockNs(CLOCK_MONOTONIC) - start_ns;
  }

  Event::Dispatcher& main_dispatcher_;
  absl::Notification stop_;
  std::vector<uint64_t> lags_ns_;
  uint64_t period_ns_{0};
  Thread::ThreadPtr thread_;
};

// Runs a server with several worker threads and an ORIGINAL_DST cluster, and sends requests for
// many destinations over several downstream connections at once. The destinations are addresses
// in 127.0.0.0/8, which are all local, so one upstream that listens on the any address serves all
// of them.
class OriginalDstLoadIntegrationTest : public testing::TestWithParam<HostMode>,
                                       public HttpIntegrationTest {
public:
  OriginalDstLoadIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP2, Network::Address::IpVersion::v4),
        workers_(envOr("ORIGINAL_DST_LOAD_WORKERS", 4)),
        connections_(envOr("ORIGINAL_DST_LOAD_CONNECTIONS", 8)),
        destinations_(envOr("ORIGINAL_DST_LOAD_DESTINATIONS", 64)),
        passes_(envOr("ORIGINAL_DST_LOAD_PASSES", 2)) {
    setUpstreamProtocol(Http::CodecType::HTTP2);
    autonomous_upstream_ = true;
    concurrency_ = workers_;
  }

  void createUpstreams() override {
    fake_upstreams_.emplace_back(std::make_unique<AutonomousUpstream>(
        Network::Test::createRawBufferDownstreamSocketFactory(),
        Network::Test::getAnyAddress(Network::Address::IpVersion::v4), upstreamConfig(),
        /*allow_incomplete_streams=*/false));
  }

  // The configuration of the ORIGINAL_DST cluster under test.
  envoy::config::cluster::v3::Cluster clusterConfig(const std::string& name,
                                                    uint32_t upstream_idle_timeout_seconds = 0) {
    std::string yaml = R"EOF(
      name: cluster_0
      connect_timeout: 60s
      lb_policy: CLUSTER_PROVIDED
      cleanup_interval: 1s
      circuit_breakers:
        thresholds:
        - max_connections: 1000000000
          max_pending_requests: 1000000000
          max_requests: 1000000000
      cluster_type:
        name: envoy.cluster.original_dst
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.clusters.original_dst.v3.OriginalDstCluster
          use_http_header: true)EOF";
    if (GetParam() == HostMode::WorkerLocalHostCache) {
      yaml += "\n          worker_local_host_cache: {}";
    }
    envoy::config::cluster::v3::Cluster cluster;
    TestUtility::loadFromYaml(yaml, cluster);
    cluster.set_name(name);

    ConfigHelper::HttpProtocolOptions protocol_options;
    protocol_options.mutable_explicit_http_config()->mutable_http2_protocol_options();
    if (upstream_idle_timeout_seconds > 0) {
      protocol_options.mutable_common_http_protocol_options()->mutable_idle_timeout()->set_seconds(
          upstream_idle_timeout_seconds);
    }
    ConfigHelper::setProtocolOptions(cluster, protocol_options);
    return cluster;
  }

  // Returns false if the test cannot run here.
  bool initializeWithCluster(uint32_t upstream_idle_timeout_seconds = 0) {
    if (!Network::Test::supportsIpVersion(Network::Address::IpVersion::v4)) {
      return false;
    }
    // The cluster has no endpoint to assign the fake upstream port to.
    config_helper_.skipPortUsageValidation();
    config_helper_.addConfigModifier(
        [this, upstream_idle_timeout_seconds](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          *bootstrap.mutable_static_resources()->mutable_clusters(0) =
              clusterConfig("cluster_0", upstream_idle_timeout_seconds);
          // Spread the downstream connections evenly over the worker threads.
          bootstrap.mutable_static_resources()
              ->mutable_listeners(0)
              ->mutable_connection_balance_config()
              ->mutable_exact_balance();
        });
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* route_config = hcm.mutable_route_config();
          auto* virtual_host = route_config->mutable_virtual_hosts(0);
          virtual_host->mutable_routes(0)->mutable_route()->mutable_timeout()->set_seconds(0);
          // Requests for /added go to a cluster that a test adds once the server is running.
          route_config->mutable_validate_clusters()->set_value(false);
          auto* added = virtual_host->add_routes();
          added->mutable_match()->set_prefix("/added");
          added->mutable_route()->set_cluster("cluster_added");
          added->mutable_route()->mutable_timeout()->set_seconds(0);
          virtual_host->mutable_routes()->SwapElements(0, virtual_host->routes_size() - 1);
        });
    initialize();
    for (uint32_t i = 0; i < connections_; ++i) {
      clients_.push_back(makeHttpConnection(lookupPort("http")));
    }
    return true;
  }

  // The address of destination `i`, which the upstream serves.
  std::string destinationAddress(uint32_t i) {
    return fmt::format("127.{}.{}.{}:{}", 1 + (i >> 16), (i >> 8) & 0xff, i & 0xff,
                       fake_upstreams_[0]->localAddress()->ip()->port());
  }

  // Sends `passes` rounds of one request for each of the first `destinations` destinations over
  // every downstream connection, and waits for all of the responses.
  void sendRequests(uint32_t destinations, uint32_t passes, const std::string& path = "/") {
    std::vector<IntegrationStreamDecoderPtr> responses;
    responses.reserve(static_cast<size_t>(passes) * destinations * clients_.size());
    for (uint32_t pass = 0; pass < passes; ++pass) {
      for (uint32_t i = 0; i < destinations; ++i) {
        const std::string destination = destinationAddress(i);
        for (IntegrationCodecClientPtr& client : clients_) {
          responses.push_back(client->makeHeaderOnlyRequest(
              Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                             {":path", path},
                                             {":scheme", "http"},
                                             {":authority", "host"},
                                             {"x-envoy-original-dst-host", destination}}));
        }
      }
    }
    for (IntegrationStreamDecoderPtr& response : responses) {
      ASSERT_TRUE(response->waitForEndStream(std::chrono::minutes(10)));
      ASSERT_EQ("200", response->headers().getStatusValue());
    }
  }

  // A request that the client has started and not finished.
  struct OpenRequest {
    IntegrationCodecClient& client;
    Http::RequestEncoder& encoder;
    IntegrationStreamDecoderPtr response;
  };

  // Starts one request for each of the first `destinations` destinations on every downstream
  // connection. The upstream answers a request once the client has finished it.
  std::vector<OpenRequest> startRequests(uint32_t destinations, const std::string& path) {
    std::vector<OpenRequest> requests;
    requests.reserve(static_cast<size_t>(destinations) * clients_.size());
    for (uint32_t i = 0; i < destinations; ++i) {
      const std::string destination = destinationAddress(i);
      for (IntegrationCodecClientPtr& client : clients_) {
        auto started = client->startRequest(
            Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                           {":path", path},
                                           {":scheme", "http"},
                                           {":authority", "host"},
                                           {"x-envoy-original-dst-host", destination}});
        requests.push_back({*client, started.first, std::move(started.second)});
      }
    }
    return requests;
  }

  // Finishes the requests, and waits for all of the responses.
  void finishRequests(std::vector<OpenRequest>& requests) {
    for (OpenRequest& request : requests) {
      request.client.sendData(request.encoder, 0, true);
    }
    for (OpenRequest& request : requests) {
      ASSERT_TRUE(request.response->waitForEndStream(std::chrono::minutes(10)));
      ASSERT_EQ("200", request.response->headers().getStatusValue());
    }
  }

  // Returns the CPU time of the threads of the server. The main thread and then every worker
  // thread run a callback for this, behind the work that they already have queued. All host set
  // updates that were posted before the call have therefore been applied when it returns.
  ServerCpu settleAndGetServerCpu() {
    struct Probe : public ThreadLocal::ThreadLocalObject {};
    ServerCpu cpu;
    absl::Mutex mutex;
    absl::Notification done;
    ThreadLocal::TypedSlotPtr<Probe> slot;
    Server::Instance& server = test_server_->server();
    server.dispatcher().post([&]() {
      slot = ThreadLocal::TypedSlot<Probe>::makeUnique(server.threadLocal());
      slot->set([](Event::Dispatcher&) { return std::make_shared<Probe>(); });
      slot->runOnAllThreads(
          [&cpu, &mutex](OptRef<Probe>) {
            const uint64_t ns = clockNs(CLOCK_THREAD_CPUTIME_ID);
            absl::MutexLock lock(&mutex);
            (Thread::MainThread::isMainThread() ? cpu.main_ns : cpu.workers_ns) += ns;
          },
          [&slot, &done]() {
            slot.reset();
            done.Notify();
          });
    });
    done.WaitForNotification();
    return cpu;
  }

  void runOnMainThread(const std::function<void()>& fn) {
    absl::Notification done;
    test_server_->server().dispatcher().post([&fn, &done]() {
      fn();
      done.Notify();
    });
    done.WaitForNotification();
  }

  // Returns whether the gauge went away within 30 seconds.
  bool waitForGaugeRemoved(const std::string& name) {
    for (int i = 0; i < 3000; ++i) {
      if (test_server_->gauge(name) == nullptr) {
        return true;
      }
      timeSystem().advanceTimeWait(std::chrono::milliseconds(10));
    }
    return false;
  }

  uint64_t counterValue(const std::string& name) { return test_server_->counter(name)->value(); }
  uint64_t gaugeValue(const std::string& name) { return test_server_->gauge(name)->value(); }

  void TearDown() override {
    for (IntegrationCodecClientPtr& client : clients_) {
      client->close();
    }
    clients_.clear();
  }

  const uint32_t workers_;
  const uint32_t connections_;
  const uint32_t destinations_;
  const uint32_t passes_;
  std::vector<IntegrationCodecClientPtr> clients_;
};

INSTANTIATE_TEST_SUITE_P(HostModes, OriginalDstLoadIntegrationTest,
                         testing::Values(HostMode::Default, HostMode::WorkerLocalHostCache),
                         hostModeName);

// Requests for many new destinations arrive on all workers at once. Reports what the burst costs
// the main thread and the workers. main_lag_ms_p99 is the wait that a callback posted to the main
// thread at a random moment of the burst would have exceeded one time in a hundred.
TEST_P(OriginalDstLoadIntegrationTest, NewDestinationBurst) {
  if (!initializeWithCluster()) {
    GTEST_SKIP() << "Needs IPv4 loopback addresses.";
  }

  const ServerCpu cpu_before = settleAndGetServerCpu();
  const uint64_t allocated_before = Memory::Stats::totalCurrentlyAllocated();
  MainThreadLagProbe lag_probe(test_server_->server().dispatcher());
  const uint64_t start_ns = clockNs(CLOCK_MONOTONIC);
  ASSERT_NO_FATAL_FAILURE(sendRequests(destinations_, passes_));
  const uint64_t responses_ns = clockNs(CLOCK_MONOTONIC);
  const ServerCpu cpu_after = settleAndGetServerCpu();
  const uint64_t settled_ns = clockNs(CLOCK_MONOTONIC);
  lag_probe.stop();
  // Memory of the whole test process, which includes the client and the upstream, with all of
  // the connections still open.
  const uint64_t allocated_after = Memory::Stats::totalCurrentlyAllocated();

  const uint64_t hosts = gaugeValue("cluster.cluster_0.membership_total");
  const uint64_t upstream_connections = counterValue("cluster.cluster_0.upstream_cx_total");
  const uint64_t host_set_updates = counterValue("cluster_manager.cluster_updated");
  const uint64_t max_hosts =
      static_cast<uint64_t>(std::min(workers_, connections_)) * destinations_;

  // Every destination has a host, and every host was connected to.
  EXPECT_GE(hosts, destinations_);
  EXPECT_GE(upstream_connections, hosts);
  if (GetParam() == HostMode::WorkerLocalHostCache) {
    // One host and one connection for a destination on each worker that routed to it, and nothing
    // for the main thread to do.
    EXPECT_LE(hosts, max_hosts);
    EXPECT_EQ(hosts, upstream_connections);
    EXPECT_EQ(0, host_set_updates);
  } else {
    EXPECT_GE(host_set_updates, 1);
  }

  std::cerr << fmt::format(
      "[original_dst_load] mode={} workers={} connections={} destinations={} passes={} "
      "requests={} hosts={} upstream_connections={} host_set_updates={} main_cpu_ms={:.2f} "
      "workers_cpu_ms={:.2f} main_lag_ms_p99={:.3f} main_lag_ms_max={:.3f} "
      "responses_ms={:.2f} settled_ms={:.2f} allocated_mb={:.1f}\n",
      GetParam() == HostMode::Default ? "default" : "worker_local_host_cache", workers_,
      connections_, destinations_, passes_,
      static_cast<uint64_t>(passes_) * destinations_ * connections_, hosts, upstream_connections,
      host_set_updates, (cpu_after.main_ns - cpu_before.main_ns) / 1e6,
      (cpu_after.workers_ns - cpu_before.workers_ns) / 1e6, lag_probe.lagExceededNs(0.01) / 1e6,
      lag_probe.maxLagNs() / 1e6, (responses_ns - start_ns) / 1e6, (settled_ns - start_ns) / 1e6,
      (allocated_after > allocated_before ? allocated_after - allocated_before : 0) / 1048576.0);
}

// Hosts go away once their connections are idle, and are created again when needed.
TEST_P(OriginalDstLoadIntegrationTest, IdleHostsAreRemoved) {
  if (!initializeWithCluster(/*upstream_idle_timeout_seconds=*/1)) {
    GTEST_SKIP() << "Needs IPv4 loopback addresses.";
  }
  const uint32_t destinations = std::min<uint32_t>(destinations_, 8);

  ASSERT_NO_FATAL_FAILURE(sendRequests(destinations, 1));
  EXPECT_GE(counterValue("cluster.cluster_0.upstream_cx_total"), destinations);

  // The connections are closed after the idle timeout, and then the cluster drops the hosts.
  test_server_->waitForGauge("cluster.cluster_0.upstream_cx_active", testing::Eq(0));
  test_server_->waitForGauge("cluster.cluster_0.membership_total", testing::Eq(0));

  ASSERT_NO_FATAL_FAILURE(sendRequests(destinations, 1));
  EXPECT_GE(counterValue("cluster.cluster_0.upstream_cx_total"), 2 * destinations);
  if (GetParam() == HostMode::WorkerLocalHostCache) {
    EXPECT_EQ(0, counterValue("cluster_manager.cluster_updated"));
  }
}

// ClusterManager::drainConnections() reaches the connections of every host.
TEST_P(OriginalDstLoadIntegrationTest, DrainConnections) {
  if (!initializeWithCluster()) {
    GTEST_SKIP() << "Needs IPv4 loopback addresses.";
  }
  const uint32_t destinations = std::min<uint32_t>(destinations_, 8);

  ASSERT_NO_FATAL_FAILURE(sendRequests(destinations, 1));
  EXPECT_GE(gaugeValue("cluster.cluster_0.upstream_cx_active"), destinations);

  runOnMainThread(
      [this]() { test_server_->server().clusterManager().drainConnections("cluster_0", nullptr); });
  test_server_->waitForGauge("cluster.cluster_0.upstream_cx_active", testing::Eq(0));

  // New connections are made afterwards.
  ASSERT_NO_FATAL_FAILURE(sendRequests(destinations, 1));
  EXPECT_GE(gaugeValue("cluster.cluster_0.upstream_cx_active"), destinations);
}

// Removing the cluster closes the connections of every host and releases the cluster.
TEST_P(OriginalDstLoadIntegrationTest, ClusterRemoval) {
  if (!initializeWithCluster()) {
    GTEST_SKIP() << "Needs IPv4 loopback addresses.";
  }
  const uint32_t destinations = std::min<uint32_t>(destinations_, 8);

  const envoy::config::cluster::v3::Cluster cluster = clusterConfig("cluster_added");
  runOnMainThread([this, &cluster]() {
    const auto added = test_server_->server().clusterManager().addOrUpdateCluster(cluster, "1");
    EXPECT_TRUE(added.ok()) << added.status();
  });
  // Wait until every worker has the cluster.
  settleAndGetServerCpu();

  ASSERT_NO_FATAL_FAILURE(sendRequests(destinations, 1, "/added"));
  EXPECT_GE(gaugeValue("cluster.cluster_added.upstream_cx_active"), destinations);

  runOnMainThread([this]() {
    EXPECT_TRUE(test_server_->server().clusterManager().removeCluster("cluster_added"));
  });
  // The stats of the cluster go away when nothing refers to the cluster any more. The hosts
  // refer to it, and a host lives for as long as it has a connection pool.
  EXPECT_TRUE(waitForGaugeRemoved("cluster.cluster_added.upstream_cx_active"));
}

// Updating the cluster in place gives every worker a new load balancer. The requests that are in
// flight complete on the connections of the old cluster, which are closed afterwards, and new
// requests use new hosts.
TEST_P(OriginalDstLoadIntegrationTest, ClusterUpdateInPlace) {
  if (!initializeWithCluster()) {
    GTEST_SKIP() << "Needs IPv4 loopback addresses.";
  }
  const uint32_t destinations = std::min<uint32_t>(destinations_, 8);

  envoy::config::cluster::v3::Cluster cluster = clusterConfig("cluster_added");
  runOnMainThread([this, &cluster]() {
    const auto added = test_server_->server().clusterManager().addOrUpdateCluster(cluster, "1");
    EXPECT_TRUE(added.ok()) << added.status();
  });
  // Wait until every worker has the cluster.
  settleAndGetServerCpu();

  ASSERT_NO_FATAL_FAILURE(sendRequests(destinations, 1, "/added"));
  // Wait until every worker has every host that was added to the host set.
  settleAndGetServerCpu();
  std::vector<OpenRequest> open_requests = startRequests(destinations, "/added");
  test_server_->waitForGauge("cluster.cluster_added.upstream_rq_active",
                             testing::Eq(open_requests.size()));
  const uint64_t old_connections = counterValue("cluster.cluster_added.upstream_cx_total");
  EXPECT_GE(old_connections, destinations);
  EXPECT_EQ(old_connections, gaugeValue("cluster.cluster_added.upstream_cx_active"));

  // Any change to the configuration replaces the cluster.
  cluster.mutable_connect_timeout()->set_seconds(61);
  runOnMainThread([this, &cluster]() {
    const auto updated = test_server_->server().clusterManager().addOrUpdateCluster(cluster, "2");
    EXPECT_TRUE(updated.ok()) << updated.status();
    EXPECT_TRUE(updated.ok() && updated.value());
  });
  EXPECT_EQ(1, counterValue("cluster_manager.cluster_modified"));
  // A worker may route these requests before it has switched to the new cluster.
  ASSERT_NO_FATAL_FAILURE(sendRequests(destinations, 1, "/added"));
  // Now every worker has the new cluster, and routes to hosts that were created after the update.
  settleAndGetServerCpu();
  ASSERT_NO_FATAL_FAILURE(sendRequests(destinations, 1, "/added"));
  const uint64_t new_connections =
      counterValue("cluster.cluster_added.upstream_cx_total") - old_connections;
  EXPECT_GE(new_connections, destinations);

  // The requests that were in flight during the update complete. With them gone, every
  // connection of the old cluster is closed. The connections that were made since stay open.
  ASSERT_NO_FATAL_FAILURE(finishRequests(open_requests));
  test_server_->waitForCounter("cluster.cluster_added.upstream_cx_destroy",
                               testing::Eq(old_connections));
  test_server_->waitForGauge("cluster.cluster_added.upstream_cx_active",
                             testing::Eq(new_connections));
  if (GetParam() == HostMode::WorkerLocalHostCache) {
    // One host and one connection for a destination on each worker that routed to it. The hosts
    // of the load balancers that the update replaced are not counted any more.
    EXPECT_EQ(static_cast<uint64_t>(std::min(workers_, connections_)) * destinations,
              new_connections);
    EXPECT_EQ(new_connections, gaugeValue("cluster.cluster_added.membership_total"));
  }

  // Nothing keeps the old cluster alive: when the updated cluster is removed as well, the stats
  // that the two share go away.
  runOnMainThread([this]() {
    EXPECT_TRUE(test_server_->server().clusterManager().removeCluster("cluster_added"));
  });
  EXPECT_TRUE(waitForGaugeRemoved("cluster.cluster_added.upstream_cx_active"));
}

} // namespace
} // namespace Envoy

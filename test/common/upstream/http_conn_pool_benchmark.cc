#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "envoy/common/optref.h"
#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/http/conn_pool.h"
#include "envoy/upstream/thread_local_cluster.h"

#include "source/common/common/assert.h"
#include "source/common/config/null_grpc_mux_impl.h"
#include "source/common/upstream/load_balancer_context_base.h"

#include "test/common/upstream/cluster_manager_impl_test_common.h"
#include "test/common/upstream/test_cluster_manager.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/test_common/registry.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"

#include "benchmark/benchmark.h"
#include "gmock/gmock.h"

namespace Envoy {
namespace Upstream {
namespace {

class NoopHttpConnPool : public Http::ConnectionPool::Instance {
public:
  explicit NoopHttpConnPool(HostDescriptionConstSharedPtr host) : host_(std::move(host)) {}

  void addIdleCallback(IdleCb) override {}
  bool isIdle() const override { return false; }
  void drainConnections(ConnectionPool::DrainBehavior) override {}
  HostDescriptionConstSharedPtr host() const override { return host_; }
  const Network::ConnectionSocket::OptionsSharedPtr& socketOptions() override {
    return socket_options_;
  }
  bool maybePreconnect(float) override { return false; }
  bool hasActiveConnections() const override { return true; }
  Http::ConnectionPool::Cancellable* newStream(Http::ResponseDecoder&,
                                               Http::ConnectionPool::Callbacks&,
                                               const StreamOptions&) override {
    return nullptr;
  }
  absl::string_view protocolDescription() const override { return "HTTP/1"; }

private:
  HostDescriptionConstSharedPtr host_;
  Network::ConnectionSocket::OptionsSharedPtr socket_options_;
};

class NoopPoolCallbacks : public Http::ConnectionPool::Callbacks {
public:
  void onPoolFailure(Http::ConnectionPool::PoolFailureReason, absl::string_view,
                     HostDescriptionConstSharedPtr) override {}
  void onPoolReady(Http::RequestEncoder&, HostDescriptionConstSharedPtr, StreamInfo::StreamInfo&,
                   std::optional<Http::Protocol>) override {}
};

struct ConnPoolBenchEnv {
  ConnPoolBenchEnv() : registered_dns_factory_(dns_resolver_factory_) {
    ON_CALL(factory_.server_context_.xds_manager_, adsMux())
        .WillByDefault(testing::Return(std::make_shared<Config::NullGrpcMuxImpl>()));

    const std::string yaml = R"EOF(
static_resources:
  clusters:
  - name: cluster_1
    connect_timeout: 0.250s
    lb_policy: ROUND_ROBIN
    type: STATIC
    load_assignment:
      cluster_name: cluster_1
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11002
)EOF";
    envoy::config::bootstrap::v3::Bootstrap bootstrap = parseBootstrapFromV3Yaml(yaml);
    cluster_manager_ = TestClusterManagerImpl::createTestClusterManager(bootstrap, factory_,
                                                                        factory_.server_context_);
    ON_CALL(factory_.server_context_, clusterManager())
        .WillByDefault(testing::ReturnRef(*cluster_manager_));
    THROW_IF_NOT_OK(cluster_manager_->initialize(bootstrap));
    cluster_manager_->setPrimaryClustersInitializedCb([this, bootstrap]() {
      THROW_IF_NOT_OK(cluster_manager_->initializeSecondaryClusters(bootstrap));
    });

    ON_CALL(factory_, allocateConnPool_(testing::_, testing::_, testing::_, testing::_, testing::_,
                                        testing::_, testing::_))
        .WillByDefault(
            [](HostConstSharedPtr host,
               const std::optional<envoy::config::core::v3::AlternateProtocolsCacheOptions>&,
               Network::ConnectionSocket::OptionsSharedPtr,
               Network::TransportSocketOptionsConstSharedPtr, ClusterConnectivityState&,
               OptRef<Quic::EnvoyQuicNetworkObserverRegistry>,
               Server::OverloadManager&) -> Http::ConnectionPool::Instance* {
              return new NoopHttpConnPool(std::move(host));
            });

    tlc_ = cluster_manager_->getThreadLocalCluster("cluster_1");
    host_ = tlc_->prioritySet().hostSetsPerPriority()[0]->hosts()[0];
    // Warm up the connection pool so the benchmark measures steady-state pool lookup + newStream.
    auto pool_data =
        tlc_->httpConnPool(host_, ResourcePriority::Default, Http::Protocol::Http11, &lb_context_);
    ASSERT(pool_data.has_value());
    pool_data->newStream(decoder_, callbacks_, stream_options_);
  }

  Event::SimulatedTimeSystem time_system_;
  testing::NiceMock<TestClusterManagerFactory> factory_;
  std::unique_ptr<TestClusterManagerImpl> cluster_manager_;
  testing::NiceMock<Network::MockDnsResolverFactory> dns_resolver_factory_;
  Registry::InjectFactory<Network::DnsResolverFactory> registered_dns_factory_;
  ThreadLocalCluster* tlc_{nullptr};
  HostConstSharedPtr host_;
  LoadBalancerContextBase lb_context_;
  testing::NiceMock<Http::MockResponseDecoder> decoder_;
  NoopPoolCallbacks callbacks_;
  Http::ConnectionPool::Instance::StreamOptions stream_options_{false, false};
};

void benchmarkHttpConnPoolLookupAndNewStream(::benchmark::State& state) {
  ConnPoolBenchEnv env;
  for (auto _ : state) { // NOLINT: Silences warning about dead store
    auto pool_data = env.tlc_->httpConnPool(env.host_, ResourcePriority::Default,
                                            Http::Protocol::Http11, &env.lb_context_);
    ::benchmark::DoNotOptimize(
        pool_data->newStream(env.decoder_, env.callbacks_, env.stream_options_));
  }
}
BENCHMARK(benchmarkHttpConnPoolLookupAndNewStream);

} // namespace
} // namespace Upstream
} // namespace Envoy

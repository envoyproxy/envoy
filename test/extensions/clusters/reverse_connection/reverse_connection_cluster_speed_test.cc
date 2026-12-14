// Note: this should be run with --compilation_mode=opt, and would benefit from a
// quiescent system with disabled cstate power management.

#include <list>
#include <memory>
#include <string>
#include <vector>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3/upstream_reverse_connection_socket_interface.pb.h"
#include "envoy/extensions/clusters/reverse_connection/v3/reverse_connection.pb.h"

#include "source/common/network/socket_interface.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/upstream/cluster_factory_impl.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor_extension.h"
#include "source/extensions/clusters/reverse_connection/reverse_connection.h"

#include "test/benchmark/main.h"
#include "test/common/upstream/utility.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/test_common/utility.h"

#include "benchmark/benchmark.h"

using ::benchmark::State;
using Envoy::benchmark::skipExpensiveBenchmarks;
using testing::_;
using testing::NiceMock;
using testing::ReturnRef;

namespace Envoy {
namespace Extensions {
namespace ReverseConnection {
namespace {

namespace BootstrapReverseConnection = Envoy::Extensions::Bootstrap::ReverseConnection;

class NodeContext : public Upstream::LoadBalancerContextBase {
public:
  NodeContext(const Network::Connection& connection, const std::string& node_id)
      : connection_(connection), headers_{{"x-node-id", node_id}} {}

  const Network::Connection* downstreamConnection() const override { return &connection_; }
  const Http::RequestHeaderMap* downstreamHeaders() const override { return &headers_; }

private:
  const Network::Connection& connection_;
  const Http::TestRequestHeaderMapImpl headers_;
};

// A cluster and its load balancer, with a count of the cluster's priority set updates.
struct ClusterUnderTest {
  std::shared_ptr<RevConCluster> cluster_;
  std::unique_ptr<RevConCluster::LoadBalancer> lb_;
  ::Envoy::Common::CallbackHandlePtr update_cb_;
  uint64_t updates_{0};
};

// Creates reverse connection clusters whose main thread dispatcher holds posted callbacks until
// runPosted(), so a benchmark decides which host creations share a main thread pass.
class AddHostsSpeedTest {
public:
  explicit AddHostsSpeedTest(uint32_t hosts) {
    stats_scope_ = stats_store_.createScope("bench.");
    ON_CALL(server_context_, threadLocal()).WillByDefault(ReturnRef(thread_local_));
    ON_CALL(server_context_, scope()).WillByDefault(ReturnRef(*stats_scope_));
    ON_CALL(server_context_.dispatcher_, post(_)).WillByDefault([this](Event::PostCb cb) {
      posted_.push_back(std::move(cb));
    });

    socket_interface_config_.set_stat_prefix("bench");
    socket_interface_ =
        std::make_unique<BootstrapReverseConnection::ReverseTunnelAcceptor>(server_context_);
    extension_ = std::make_unique<BootstrapReverseConnection::ReverseTunnelAcceptorExtension>(
        *socket_interface_, server_context_, socket_interface_config_);
    registeredAcceptor().extension_ = extension_.get();
    extension_->onWorkerThreadInitialized();

    cluster_config_ = Upstream::parseClusterFromV3Yaml(R"EOF(
      name: reverse_connection
      connect_timeout: 0.25s
      lb_policy: CLUSTER_PROVIDED
      cluster_type:
        name: envoy.clusters.reverse_connection
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
          host_id_format: "%REQ(x-node-id)%"
    )EOF");
    rev_con_config_.set_host_id_format("%REQ(x-node-id)%");

    contexts_.reserve(hosts);
    for (uint32_t i = 0; i < hosts; ++i) {
      contexts_.push_back(std::make_unique<NodeContext>(connection_, absl::StrCat("node-", i)));
    }
  }

  ~AddHostsSpeedTest() { registeredAcceptor().extension_ = nullptr; }

  std::unique_ptr<ClusterUnderTest> createCluster() {
    auto under_test = std::make_unique<ClusterUnderTest>();
    Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr, false);
    absl::Status creation_status = absl::OkStatus();
    under_test->cluster_ = std::make_shared<RevConCluster>(cluster_config_, factory_context,
                                                           creation_status, rev_con_config_);
    RELEASE_ASSERT(creation_status.ok(), creation_status.ToString());
    under_test->lb_ = std::make_unique<RevConCluster::LoadBalancer>(under_test->cluster_);
    under_test->update_cb_ = under_test->cluster_->prioritySet().addPriorityUpdateCb(
        [updates = &under_test->updates_](uint32_t, const Upstream::HostVector&,
                                          const Upstream::HostVector&) {
          ++*updates;
          return absl::OkStatus();
        });
    return under_test;
  }

  void chooseHost(ClusterUnderTest& under_test, uint32_t index) {
    auto response = under_test.lb_->chooseHost(contexts_[index].get());
    RELEASE_ASSERT(response.host != nullptr, "");
  }

  // Runs the callbacks posted so far, as one pass of the main thread's event loop does.
  void runPosted() {
    std::list<Event::PostCb> callbacks = std::move(posted_);
    posted_.clear();
    for (auto& callback : callbacks) {
      callback();
    }
  }

private:
  static BootstrapReverseConnection::ReverseTunnelAcceptor& registeredAcceptor() {
    auto* acceptor = dynamic_cast<BootstrapReverseConnection::ReverseTunnelAcceptor*>(
        const_cast<Network::SocketInterface*>(
            Network::socketInterface("envoy.bootstrap.reverse_tunnel.upstream_socket_interface")));
    RELEASE_ASSERT(acceptor != nullptr, "");
    return *acceptor;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  NiceMock<ThreadLocal::MockInstance> thread_local_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_;
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface socket_interface_config_;
  std::unique_ptr<BootstrapReverseConnection::ReverseTunnelAcceptor> socket_interface_;
  std::unique_ptr<BootstrapReverseConnection::ReverseTunnelAcceptorExtension> extension_;
  envoy::config::cluster::v3::Cluster cluster_config_;
  envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig
      rev_con_config_;
  NiceMock<Network::MockConnection> connection_;
  std::vector<std::unique_ptr<NodeContext>> contexts_;
  std::list<Event::PostCb> posted_;
};

// Adds hosts to a fresh cluster, running the posted callbacks after every `per_pass` hosts.
void addHosts(State& state, uint32_t hosts, uint32_t per_pass) {
  AddHostsSpeedTest test(hosts);
  uint64_t updates = 0;
  for (auto _ : state) { // NOLINT: Silences warning about dead store
    state.PauseTiming();
    {
      auto under_test = test.createCluster();
      state.ResumeTiming();
      for (uint32_t i = 0; i < hosts; ++i) {
        test.chooseHost(*under_test, i);
        if ((i + 1) % per_pass == 0 || i + 1 == hosts) {
          test.runPosted();
        }
      }
      state.PauseTiming();
      RELEASE_ASSERT(under_test->cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size() ==
                         hosts,
                     "");
      updates += under_test->updates_;
    }
    state.ResumeTiming();
  }
  state.counters["updates"] = ::benchmark::Counter(updates, ::benchmark::Counter::kAvgIterations);
}

// Requests to nodes that already have a host, the path every request after the first takes.
void chooseExistingHosts(State& state) {
  const uint32_t hosts = skipExpensiveBenchmarks() ? 10 : state.range(0);
  AddHostsSpeedTest test(hosts);
  auto under_test = test.createCluster();
  for (uint32_t i = 0; i < hosts; ++i) {
    test.chooseHost(*under_test, i);
  }
  test.runPosted();
  for (auto _ : state) { // NOLINT: Silences warning about dead store
    for (uint32_t i = 0; i < hosts; ++i) {
      test.chooseHost(*under_test, i);
    }
  }
}
BENCHMARK(chooseExistingHosts)->Arg(100)->Arg(10000)->Unit(::benchmark::kMillisecond);

// A burst of new nodes whose hosts are all created within one main thread pass.
void addHostsInOnePass(State& state) {
  const uint32_t hosts = skipExpensiveBenchmarks() ? 10 : state.range(0);
  addHosts(state, hosts, hosts);
}
BENCHMARK(addHostsInOnePass)->Arg(100)->Arg(1000)->Arg(10000)->Unit(::benchmark::kMillisecond);

// New nodes that arrive one per main thread pass.
void addHostsSpread(State& state) {
  const uint32_t hosts = skipExpensiveBenchmarks() ? 10 : state.range(0);
  addHosts(state, hosts, 1);
}
BENCHMARK(addHostsSpread)->Arg(100)->Arg(1000)->Arg(10000)->Unit(::benchmark::kMillisecond);

} // namespace
} // namespace ReverseConnection
} // namespace Extensions
} // namespace Envoy

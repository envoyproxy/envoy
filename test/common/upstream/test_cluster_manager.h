#pragma once

#include <memory>
#include <optional>
#include <string>

#include "envoy/common/random_generator.h"
#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/network/listen_socket.h"
#include "envoy/upstream/upstream.h"

#include "source/common/api/api_impl.h"
#include "source/common/config/utility.h"
#include "source/common/http/context_impl.h"
#include "source/common/network/socket_option_factory.h"
#include "source/common/network/socket_option_impl.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/common/network/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/common/singleton/manager_impl.h"
#include "source/common/tls/context_manager_impl.h"
#include "source/common/upstream/cluster_factory_impl.h"
#include "source/common/upstream/cluster_manager_impl.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/common/upstream/utility.h"
#include "test/integration/clusters/custom_static_cluster.h"
#include "test/mocks/config/xds_manager.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/admin.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/server/overload_manager.h"
#include "test/mocks/tcp/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/test_common/threadsafe_singleton_injector.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::NiceMock;
using testing::ReturnRef;

namespace Envoy {
namespace Upstream {

// The tests in this file are split between testing with real clusters and some with mock clusters.
// By default we setup to call the real cluster creation function. Individual tests can override
// the expectations when needed.
class TestClusterManagerFactory : public ClusterManagerFactory {
public:
  TestClusterManagerFactory()
      : api_(Api::createApiForTest(server_context_.store_, server_context_.api_.random_)) {
    ON_CALL(server_context_, api()).WillByDefault(testing::ReturnRef(*api_));
    ON_CALL(server_context_, sslContextManager()).WillByDefault(ReturnRef(ssl_context_manager_));

    ON_CALL(*this, clusterFromProto_(_, _, _))
        .WillByDefault(
            [&](const envoy::config::cluster::v3::Cluster& cluster,
                Outlier::EventLoggerSharedPtr outlier_event_logger,
                bool added_via_api) -> std::pair<ClusterSharedPtr, ThreadAwareLoadBalancer*> {
              auto result = ClusterFactoryImplBase::create(
                  cluster, server_context_,
                  [this]() -> Network::DnsResolverSharedPtr { return this->dns_resolver_; },
                  outlier_event_logger, added_via_api);
              // Convert from load balancer unique_ptr -> raw pointer -> unique_ptr.
              if (!result.ok()) {
                throw EnvoyException(std::string(result.status().message()));
              }
              return std::make_pair(result->first, result->second.release());
            });
  }

  ~TestClusterManagerFactory() override { server_context_.dispatcher_.to_delete_.clear(); }

  Http::ConnectionPool::InstancePtr allocateConnPool(
      Event::Dispatcher&, HostConstSharedPtr host, ResourcePriority, std::vector<Http::Protocol>&,
      const std::optional<envoy::config::core::v3::AlternateProtocolsCacheOptions>&
          alternate_protocol_options,
      const Network::ConnectionSocket::OptionsSharedPtr& options,
      const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options, TimeSource&,
      ClusterConnectivityState& state, Http::PersistentQuicInfoPtr& /*quic_info*/,
      OptRef<Quic::EnvoyQuicNetworkObserverRegistry> network_observer_registry) override {
    return Http::ConnectionPool::InstancePtr{
        allocateConnPool_(host, alternate_protocol_options, options, transport_socket_options,
                          state, network_observer_registry, server_context_.overloadManager())};
  }

  Tcp::ConnectionPool::InstancePtr
  allocateTcpConnPool(Event::Dispatcher&, HostConstSharedPtr host, ResourcePriority,
                      const Network::ConnectionSocket::OptionsSharedPtr&,
                      Network::TransportSocketOptionsConstSharedPtr,
                      Upstream::ClusterConnectivityState&,
                      std::optional<std::chrono::milliseconds>) override {
    return Tcp::ConnectionPool::InstancePtr{allocateTcpConnPool_(host)};
  }

  absl::StatusOr<std::pair<ClusterSharedPtr, ThreadAwareLoadBalancerPtr>>
  clusterFromProto(const envoy::config::cluster::v3::Cluster& cluster,
                   Outlier::EventLoggerSharedPtr outlier_event_logger,
                   bool added_via_api) override {
    auto result = clusterFromProto_(cluster, outlier_event_logger, added_via_api);
    if (result.first == nullptr) {
      return absl::InvalidArgumentError("Failed to create cluster from proto");
    }
    return std::make_pair(result.first, ThreadAwareLoadBalancerPtr(result.second));
  }

  absl::StatusOr<CdsApiPtr>
  createCds(const envoy::config::core::v3::ConfigSource&, const xds::core::v3::ResourceLocator*,
            const envoy::config::core::v3::ResourceCollection* cds_default_resources,
            ClusterManager&, bool) override {
    last_cds_default_resources_.reset();
    if (cds_default_resources != nullptr) {
      last_cds_default_resources_ = *cds_default_resources;
    }
    return CdsApiPtr{createCds_()};
  }

  absl::StatusOr<ClusterManagerPtr>
  clusterManagerFromProto(const envoy::config::bootstrap::v3::Bootstrap& bootstrap) override {
    return ClusterManagerPtr{clusterManagerFromProto_(bootstrap)};
  }

  MOCK_METHOD(ClusterManager*, clusterManagerFromProto_,
              (const envoy::config::bootstrap::v3::Bootstrap& bootstrap));
  MOCK_METHOD(Http::ConnectionPool::Instance*, allocateConnPool_,
              (HostConstSharedPtr host,
               const std::optional<envoy::config::core::v3::AlternateProtocolsCacheOptions>&
                   alternate_protocol_options,
               Network::ConnectionSocket::OptionsSharedPtr,
               Network::TransportSocketOptionsConstSharedPtr, ClusterConnectivityState&,
               OptRef<Quic::EnvoyQuicNetworkObserverRegistry> network_observer_registry,
               Server::OverloadManager& overload_manager));
  MOCK_METHOD(Tcp::ConnectionPool::Instance*, allocateTcpConnPool_, (HostConstSharedPtr host));
  MOCK_METHOD((std::pair<ClusterSharedPtr, ThreadAwareLoadBalancer*>), clusterFromProto_,
              (const envoy::config::cluster::v3::Cluster& cluster,
               Outlier::EventLoggerSharedPtr outlier_event_logger, bool added_via_api));
  MOCK_METHOD(CdsApi*, createCds_, ());

  // The cds_default_resources passed to the last createCds() call, if any.
  std::optional<envoy::config::core::v3::ResourceCollection> last_cds_default_resources_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  Stats::TestUtil::TestStore& stats_ = server_context_.store_;
  NiceMock<ThreadLocal::MockInstance>& tls_ = server_context_.thread_local_;
  NiceMock<Event::MockDispatcher>& dispatcher_ = server_context_.dispatcher_;
  testing::NiceMock<Random::MockRandomGenerator>& random_ = server_context_.api_.random_;

  std::shared_ptr<NiceMock<Network::MockDnsResolver>> dns_resolver_{
      new NiceMock<Network::MockDnsResolver>};
  Extensions::TransportSockets::Tls::ContextManagerImpl ssl_context_manager_{server_context_};
  Api::ApiPtr api_;
};

// A test version of ClusterManagerImpl that provides a way to get a non-const handle to the
// clusters, which is necessary in order to call updateHosts on the priority set.
class TestClusterManagerImpl : public ClusterManagerImpl {
public:
  static std::unique_ptr<TestClusterManagerImpl>
  createTestClusterManager(const envoy::config::bootstrap::v3::Bootstrap& bootstrap,
                           ClusterManagerFactory& factory,
                           Server::Configuration::ServerFactoryContext& context) {
    absl::Status creation_status = absl::OkStatus();
    auto cluster_manager = std::unique_ptr<TestClusterManagerImpl>{
        new TestClusterManagerImpl(bootstrap, factory, context, creation_status)};
    THROW_IF_NOT_OK_REF(creation_status);
    return cluster_manager;
  }

  // Access the production manager's owner for test-only decoration. Replace it on the main
  // server thread before workers start, and keep the original manager alive in the decorator.
  static Grpc::AsyncClientManagerPtr& grpcAsyncClientManagerForTest(ClusterManagerImpl& manager) {
    return manager.async_client_manager_;
  }

  using ClusterData = ClusterManagerImpl::ClusterData;
  using ClusterMap = ClusterManagerImpl::ClusterMap;

  const ClusterMap& activeClusterData() const { return active_clusters_; }
  const ClusterMap& warmingClusterData() const { return warming_clusters_; }

  std::map<std::string, std::reference_wrapper<Cluster>> activeClusters() {
    std::map<std::string, std::reference_wrapper<Cluster>> clusters;
    for (auto& cluster : active_clusters_) {
      clusters.emplace(cluster.first, *cluster.second->cluster_);
    }
    return clusters;
  }

  uint64_t activeClusterSerializedConfigHash(const std::string& name) const {
    return active_clusters_.at(name)->serialized_config_hash_;
  }
  void setActiveClusterSerializedConfigHash(const std::string& name, uint64_t hash) {
    active_clusters_.at(name)->serialized_config_hash_ = hash;
  }

  const ClusterInitializationMap& clusterInitializationMap() const {
    return cluster_initialization_map_;
  }

  OdCdsApiHandlePtr createOdCdsApiHandle(OdCdsApiSharedPtr odcds) {
    // For tests, generate a unique key based on the pointer address.
    uint64_t config_source_key = reinterpret_cast<uint64_t>(odcds.get());
    odcds_subscriptions_.emplace(config_source_key, std::move(odcds));
    return ClusterManagerImpl::OdCdsApiHandleImpl::create(*this, config_source_key);
  }

  void notifyExpiredDiscovery(absl::string_view name) {
    ClusterManagerImpl::notifyExpiredDiscovery(name);
  }

  ClusterDiscoveryManager createAndSwapClusterDiscoveryManager(std::string thread_name) {
    return ClusterManagerImpl::createAndSwapClusterDiscoveryManager(std::move(thread_name));
  }

protected:
  using ClusterManagerImpl::ClusterManagerImpl;

  TestClusterManagerImpl(const envoy::config::bootstrap::v3::Bootstrap& bootstrap,
                         ClusterManagerFactory& factory,
                         Server::Configuration::ServerFactoryContext& context,
                         absl::Status& creation_status)
      : ClusterManagerImpl(bootstrap, factory, context, creation_status) {}
};

} // namespace Upstream
} // namespace Envoy

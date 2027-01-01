#pragma once

#include <memory>
#include <optional>

#include "envoy/access_log/access_log.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/config/typed_metadata.h"
#include "envoy/filter/config_provider_manager.h"
#include "envoy/network/drain_decision.h"
#include "envoy/network/filter.h"
#include "envoy/network/io_handle.h"
#include "envoy/network/listener.h"
#include "envoy/server/drain_manager.h"
#include "envoy/server/filter_config.h"
#include "envoy/server/instance.h"
#include "envoy/server/listener_manager.h"
#include "envoy/stats/scope.h"

#include "source/common/common/basic_resource_impl.h"
#include "source/common/common/logger.h"
#include "source/common/init/manager_impl.h"
#include "source/common/init/target_impl.h"
#include "source/common/listener_manager/fcds_api.h"
#include "source/common/listener_manager/filter_chain_manager_impl.h"
#include "source/common/listener_manager/listener_info_impl.h"
#include "source/common/network/hot_restart_drain_tracker.h"
#ifdef ENVOY_ENABLE_QUIC
#include "source/common/quic/quic_packet_writer_interface.h"
#endif
#include "source/common/quic/quic_stat_names.h"
#include "source/server/factory_context_impl.h"
#include "source/server/transport_socket_config_impl.h"

namespace Envoy {
namespace Server {

/**
 * All missing listener config stats. @see stats_macros.h
 */
#define ALL_MISSING_LISTENER_CONFIG_STATS(COUNTER)                                                 \
  COUNTER(extension_config_missing)                                                                \
  COUNTER(network_extension_config_missing)

/**
 * Struct definition for all missing listener config stats. @see stats_macros.h
 */
struct MissingListenerConfigStats {
  ALL_MISSING_LISTENER_CONFIG_STATS(GENERATE_COUNTER_STRUCT)
};

class ListenerMessageUtil {
public:
  /**
   * @return true if listener message lhs and rhs have the same socket options.
   */
  static bool socketOptionsEqual(const envoy::config::listener::v3::Listener& lhs,
                                 const envoy::config::listener::v3::Listener& rhs);

  /**
   * @return true if listener message lhs and rhs are the same if ignoring filter_chains field.
   */
  static bool filterChainOnlyChange(const envoy::config::listener::v3::Listener& lhs,
                                    const envoy::config::listener::v3::Listener& rhs);

  /**
   * @return true if listener message lhs and rhs are exactly the same if ignoring the filter chain
   * and address fields.
   */
  static bool filterChainAndAddressOnlyChange(const envoy::config::listener::v3::Listener& lhs,
                                              const envoy::config::listener::v3::Listener& rhs);

  /**
   * @return true if listener message lhs and rhs have the same address fields, in any order of the
   * additional addresses.
   */
  static bool addressesEqual(const envoy::config::listener::v3::Listener& lhs,
                             const envoy::config::listener::v3::Listener& rhs);
};

class ListenerManagerImpl;

class ListenSocketFactoryImpl : public Network::ListenSocketFactory,
                                protected Logger::Loggable<Logger::Id::config> {
public:
  static absl::StatusOr<std::unique_ptr<ListenSocketFactoryImpl>>
  create(ListenerComponentFactory& factory, Network::Address::InstanceConstSharedPtr address,
         Network::Socket::Type socket_type, const Network::Socket::OptionsSharedPtr& options,
         const std::string& listener_name, uint32_t tcp_backlog_size,
         ListenerComponentFactory::BindType bind_type,
         const Network::SocketCreationOptions& creation_options, uint32_t num_sockets);

  // Creates a socket factory that uses the sockets of `socket_factory` instead of new ones, so that
  // a listener updated in place keeps listening on the address of `socket_factory`.
  static std::unique_ptr<ListenSocketFactoryImpl> createWithSharedSockets(
      ListenerComponentFactory& factory, Network::ListenSocketFactory& socket_factory,
      const Network::Socket::OptionsSharedPtr& options, const std::string& listener_name,
      uint32_t tcp_backlog_size, ListenerComponentFactory::BindType bind_type,
      const Network::SocketCreationOptions& creation_options, uint32_t num_sockets);

  // Network::ListenSocketFactory
  Network::Socket::Type socketType() const override { return socket_type_; }
  const Network::Address::InstanceConstSharedPtr& localAddress() const override {
    return local_address_;
  }
  Network::SocketSharedPtr getListenSocket(uint32_t worker_index) override;
  // Clone this factory for a new listener, overriding tcp_backlog_size with the new listener's
  // configured value. tcp_backlog_size is passed explicitly (rather than carried over from this
  // factory) because it is the one listener option that can be re-applied to an already-listening
  // socket via a second listen() call: cloneSocketFactoryFrom() relies on that so that
  // doFinalPreWorkerInit() calls listen() with the new listener's backlog rather than the one the
  // existing socket factory was created with.
  Network::ListenSocketFactoryPtr clone(uint32_t tcp_backlog_size) const override {
    return absl::WrapUnique(new ListenSocketFactoryImpl(*this, tcp_backlog_size));
  }
  void closeAllSockets() override {
    for (auto& socket : sockets_) {
      socket->close();
    }
  }
  absl::Status doFinalPreWorkerInit() override;

private:
  ListenSocketFactoryImpl(ListenerComponentFactory& factory,
                          Network::Address::InstanceConstSharedPtr address,
                          Network::Socket::Type socket_type,
                          const Network::Socket::OptionsSharedPtr& options,
                          const std::string& listener_name, uint32_t tcp_backlog_size,
                          ListenerComponentFactory::BindType bind_type,
                          const Network::SocketCreationOptions& creation_options,
                          uint32_t num_sockets, absl::Status& creation_status);

  ListenSocketFactoryImpl(const ListenSocketFactoryImpl& factory_to_clone,
                          uint32_t tcp_backlog_size);

  ListenSocketFactoryImpl(ListenerComponentFactory& factory,
                          Network::ListenSocketFactory& socket_factory,
                          const Network::Socket::OptionsSharedPtr& options,
                          const std::string& listener_name, uint32_t tcp_backlog_size,
                          ListenerComponentFactory::BindType bind_type,
                          const Network::SocketCreationOptions& creation_options,
                          uint32_t num_sockets);

  absl::StatusOr<Network::SocketSharedPtr>
  createListenSocketAndApplyOptions(ListenerComponentFactory& factory,
                                    Network::Socket::Type socket_type, uint32_t worker_index);

  ListenerComponentFactory& factory_;
  // Initially, its port number might be 0. Once a socket is created, its port
  // will be set to the binding port.
  Network::Address::InstanceConstSharedPtr local_address_;
  const Network::Socket::Type socket_type_;
  const Network::Socket::OptionsSharedPtr options_;
  const std::string listener_name_;
  const uint32_t tcp_backlog_size_;
  ListenerComponentFactory::BindType bind_type_;
  const Network::SocketCreationOptions socket_creation_options_;
  // One socket for each worker, pre-created before the workers fetch the sockets. There are
  // 4 different cases:
  // 1) All are null when doing config validation.
  // 2) A single socket has been duplicated for each worker (no reuse_port).
  // 3) A unique socket for each worker (reuse_port).
  // 4) The sockets of another socket factory, which an in place update of the addresses keeps.
  //
  // TODO(mattklein123): If a listener does not bind, it still has a socket. This is confusing
  // and not needed and can be cleaned up.
  std::vector<Network::SocketSharedPtr> sockets_;
};

// TODO(mattklein123): Consider getting rid of pre-worker start and post-worker start code by
//                     initializing all listeners after workers are started.

class ListenerImpl;

/**
 * The common functionality shared by PerListenerFilterFactoryContexts and
 * PerFilterChainFactoryFactoryContexts.
 */
class ListenerFactoryContextBaseImpl final : public Server::FactoryContextImplBase,
                                             public Network::DrainDecision {
public:
  ListenerFactoryContextBaseImpl(Envoy::Server::Instance& server,
                                 ProtobufMessage::ValidationVisitor& validation_visitor,
                                 const envoy::config::listener::v3::Listener& config,
                                 Server::DrainManagerPtr drain_manager, Stats::ScopeSharedPtr scope,
                                 Stats::ScopeSharedPtr listener_scope);

  Init::Manager& initManager() override;
  Network::DrainDecision& drainDecision() override;

  // DrainDecision
  bool drainClose(Network::DrainDirection scope) const override {
    return drain_manager_->drainClose(scope) || server_.drainManager().drainClose(scope);
  }
  Common::CallbackHandlePtr addOnDrainCloseCb(Network::DrainDirection,
                                              DrainCloseCb) const override {
    IS_ENVOY_BUG("Unexpected function call");
    return nullptr;
  }
  Server::DrainManager& drainManager();
  friend class ListenerImpl;

private:
  const Server::DrainManagerPtr drain_manager_;
};

// TODO(lambdai): Strip the interface since ListenerFactoryContext only need to support
// ListenerFilterChain creation. e.g, Is listenerMetaData() required? Is it required only at
// listener update or during the lifetime of listener?
class PerListenerFactoryContextImpl : public Configuration::ListenerFactoryContext {
public:
  PerListenerFactoryContextImpl(Envoy::Server::Instance& server,
                                ProtobufMessage::ValidationVisitor& validation_visitor,
                                const envoy::config::listener::v3::Listener& config_message,
                                ListenerImpl& listener_impl, DrainManagerPtr drain_manager,
                                Stats::ScopeSharedPtr scope, Stats::ScopeSharedPtr listener_scope);

  PerListenerFactoryContextImpl(
      std::shared_ptr<ListenerFactoryContextBaseImpl> listener_factory_context_base,
      ListenerImpl& listener_impl)
      : listener_factory_context_base_(listener_factory_context_base),
        listener_impl_(listener_impl) {}

  // FactoryContext
  Network::DrainDecision& drainDecision() override;
  Init::Manager& initManager() override;
  Stats::Scope& scope() override;
  const Network::ListenerInfo& listenerInfo() const override;
  ProtobufMessage::ValidationVisitor& messageValidationVisitor() override;
  Configuration::ServerFactoryContext& serverFactoryContext() override;
  envoy::config::core::v3::TrafficDirection direction() const override;
  bool isQuic() const override;
  bool shouldBypassOverloadManager() const override;

  Stats::Scope& prefixedScope() override;
  Stats::Scope& listenerScope() override;

  ListenerFactoryContextBaseImpl& parentFactoryContext() { return *listener_factory_context_base_; }
  friend class ListenerImpl;

private:
  std::shared_ptr<ListenerFactoryContextBaseImpl> listener_factory_context_base_;
  ListenerImpl& listener_impl_;
};

/**
 * Maps proto config to runtime config for a listener with a network filter chain.
 */
class ListenerImpl final : public Network::ListenerConfig,
                           public Network::FilterChainFactory,
                           public FcdsClientCallbacks,
                           Logger::Loggable<Logger::Id::config> {
public:
  /**
   * Create a new listener.
   * @param config supplies the configuration proto.
   * @param version_info supplies the xDS version of the listener.
   * @param parent supplies the owning manager.
   * @param name supplies the listener name.
   * @param added_via_api supplies whether the listener can be updated or removed.
   * @param workers_started supplies whether the listener is being added before or after workers
   *        have been started. This controls various behavior related to init management.
   * @param hash supplies the hash to use for duplicate checking.
   * @param serialized_hash supplies the hash of the deterministic serialization of config, which
   *        duplicate checking compares before hash.
   * @param concurrency is the number of listeners instances to be created.
   */
  static absl::StatusOr<std::unique_ptr<ListenerImpl>>
  create(const envoy::config::listener::v3::Listener& config, const std::string& version_info,
         ListenerManagerImpl& parent, const std::string& name, bool added_via_api,
         bool workers_started, uint64_t hash, uint64_t serialized_hash);
  ~ListenerImpl() override;

  // The kind of in place update that supportUpdateFilterChain() allows.
  enum class InPlaceUpdate { None, FilterChains, FilterChainsAndAddresses };

  // TODO(lambdai): Explore using the same ListenerImpl object to execute in place filter chain
  // update.
  /**
   * Execute in place filter chain update, which may also add and remove addresses. The filter
   * chain update is less expensive than full listener update because connections may not need to
   * be drained.
   */
  absl::StatusOr<std::unique_ptr<ListenerImpl>>
  newListenerWithFilterChain(const envoy::config::listener::v3::Listener& config,
                             const std::string& version_info, bool workers_started, uint64_t hash,
                             uint64_t serialized_hash, InPlaceUpdate in_place_update);
  /**
   * Determine if in place filter chain update could be executed at this moment.
   * @return the kind of in place update to the new config, or None if it must replace the entire
   * listener.
   */
  InPlaceUpdate supportUpdateFilterChain(const envoy::config::listener::v3::Listener& new_config,
                                         bool worker_started);

  /**
   * @return true if this listener is an in place update that changes the addresses of the
   * listener it updates.
   */
  bool inPlaceAddressUpdate() const { return in_place_address_update_; }

  /**
   * @return the socket factory whose local address is the address, or nullptr if there is none.
   */
  Network::ListenSocketFactory*
  listenSocketFactory(const Network::Address::Instance& address) const;

  /**
   * @return the socket factory of `listener`, an earlier version of this listener, whose local
   * address is the address at the index, if `listener` configures the address the same way and the
   * sockets are still open, or nullptr.
   */
  Network::ListenSocketFactory* reusableSocketFactory(const ListenerImpl& listener,
                                                      uint32_t address_index) const;

  /**
   * Run the callback on each filter chain that exists in this listener but not in the passed
   * listener config.
   */
  void diffFilterChain(const ListenerImpl& another_listener,
                       std::function<void(Network::DrainableFilterChain&)> callback);

  /**
   * Run the callback on each FCDS filter chain that this listener uses but the passed listener
   * does not: the active version, and the previous versions whose connections updates kept.
   */
  void
  diffFcdsFilterChain(const ListenerImpl& another_listener,
                      std::function<void(Network::DrainableFilterChainSharedPtr&&)> callback) const;

  /**
   * @return the active FCDS filter chains that this listener uses.
   */
  absl::flat_hash_set<const Network::FilterChain*> activeFcdsFilterChains() const;

  /**
   * Helper functions to determine whether a listener is blocked for update or remove.
   */
  bool blockLdsUpdate(uint64_t new_hash) {
    return (new_hash == maybe_stale_hash_) || !added_via_api_;
  }
  bool blockRemove() { return !added_via_api_; }

  /**
   * @return the hash of the deterministic serialization of the config this listener was built from,
   *         or of the last update that blockLdsUpdate() blocked, which the revert and duplicate
   *         checks compare before MessageUtil::hash().
   */
  uint64_t serializedConfigHash() const { return serialized_config_hash_; }
  void setSerializedConfigHash(uint64_t serialized_config_hash) {
    serialized_config_hash_ = serialized_config_hash;
  }

  const std::vector<Network::Address::InstanceConstSharedPtr>& addresses() const {
    return addresses_;
  }
  const std::string& configName() const { return configInternal().name(); }
  const std::vector<Network::ListenSocketFactoryPtr>& getSocketFactories() const {
    return socket_factories_;
  }
  void debugLog(const std::string& message);
  void dumpListenerConfig(Protobuf::Any& dump) const;
  void initialize();
  DrainManager& localDrainManager() const {
    return listener_factory_context_->listener_factory_context_base_->drainManager();
  }
  absl::Status addSocketFactory(Network::ListenSocketFactoryPtr&& socket_factory);
  void setSocketAndOptions(const Network::SocketSharedPtr& socket);
  const Network::Socket::OptionsSharedPtr& listenSocketOptions(uint32_t address_index) {
    ASSERT(listen_socket_options_list_.size() > address_index);
    return listen_socket_options_list_[address_index];
  }
  const std::string& versionInfo() const { return version_info_; }
  bool reusePort() const { return reuse_port_; }
  static bool getReusePortOrDefault(Server::Instance& server,
                                    const envoy::config::listener::v3::Listener& config,
                                    Network::Socket::Type socket_type);
  // Whether a listener compares the IPV6_V6ONLY mode of a socket bound to the address with the
  // ipv4_compat of the address, since the kernel accepts the option only before a socket binds and
  // the mode decides whether a socket on `::` accepts IPv4 connections. A socket bound to another
  // IPv6 address accepts only that address whatever its mode, and Linux sets the mode of such a
  // socket at bind while other platforms may not. A socket binds to an IPv4-mapped address only
  // without the option, and a socket that forceV6() or a socket interface other than the process
  // default makes may not set it. The runtime guard
  // envoy.reloadable_features.listener_socket_reuse_compares_v6only turns the comparison off.
  static bool comparesV6only(const Network::Address::Instance& address);
  // The value of a socket option that holds a flag, or nullopt when it cannot be read.
  static std::optional<bool> socketFlag(Network::IoHandle& io_handle, int level, int optname);

  // Check whether a new listener can share sockets with this listener.
  bool hasCompatibleAddress(const ListenerImpl& other) const;
  // Check whether a new listener has duplicated listening address this listener.
  bool hasDuplicatedAddress(const ListenerImpl& other) const;

  // Initialize dynamic_init_manager_ from Server's init manager if it's not initialized.
  // Must be called only after this listener's children entities registered their targets with their
  // parent's initManager, which happens either during construction or in
  // ListenerManagerImpl::addOrUpdateListenerInternal.
  void registerInitTargetIfWorkersNotStarted();

  // Network::ListenerConfig
  Network::FilterChainManager& filterChainManager() override { return *filter_chain_manager_; }
  Network::FilterChainFactory& filterChainFactory() override { return *this; }
  std::vector<Network::ListenSocketFactoryPtr>& listenSocketFactories() override {
    return socket_factories_;
  }
  bool bindToPort() const override { return bind_to_port_; }
  bool mptcpEnabled() { return mptcp_enabled_; }
  bool handOffRestoredDestinationConnections() const override {
    return hand_off_restored_destination_connections_;
  }
  uint32_t perConnectionBufferLimitBytes() const override {
    return per_connection_buffer_limit_bytes_;
  }
  std::chrono::milliseconds perConnectionBufferHighWatermarkTimeout() const override {
    return per_connection_buffer_high_watermark_timeout_;
  }
  std::chrono::milliseconds listenerFiltersTimeout() const override {
    return listener_filters_timeout_;
  }
  bool continueOnListenerFiltersTimeout() const override {
    return continue_on_listener_filters_timeout_;
  }
  Stats::Scope& listenerScope() override { return listener_factory_context_->listenerScope(); }
  uint64_t listenerTag() const override { return listener_tag_; }
  const std::string& name() const override { return name_; }
  Network::UdpListenerConfigOptRef udpListenerConfig() override {
    return udp_listener_config_ != nullptr ? *udp_listener_config_
                                           : Network::UdpListenerConfigOptRef();
  }
  Network::InternalListenerConfigOptRef internalListenerConfig() override {
    return internal_listener_config_ != nullptr ? *internal_listener_config_
                                                : Network::InternalListenerConfigOptRef();
  }
  Network::ConnectionBalancer&
  connectionBalancer(const Network::Address::Instance& address) override {
    auto balancer = connection_balancers_.find(address.asString());
    ASSERT(balancer != connection_balancers_.end());
    return *balancer->second;
  }
  ResourceLimit& openConnections() override { return *open_connections_; }
  const AccessLog::InstanceSharedPtrVector& accessLogs() const override { return access_logs_; }
  uint32_t tcpBacklogSize() const override { return tcp_backlog_size_; }
  uint32_t maxConnectionsToAcceptPerSocketEvent() const override {
    return max_connections_to_accept_per_socket_event_;
  }
  Init::Manager& initManager() override;
  bool ignoreGlobalConnLimit() const override { return ignore_global_conn_limit_; }
  bool shouldBypassOverloadManager() const override { return bypass_overload_manager_; }
  const Network::ListenerInfoConstSharedPtr& listenerInfo() const override {
    ASSERT(listener_factory_context_ != nullptr);
    return listener_factory_context_->listener_factory_context_base_->listener_info_;
  }

  // FilterChainUpdateCallbacks
  void drainFilterChain(Network::DrainableFilterChainSharedPtr draining) override;
  std::optional<uint64_t> fcdsDrainKey() const override { return listenerTag(); }
  bool keepsConnectionsOnFilterChainUpdate() const override {
    return configInternal().fcds_config().update_mode() ==
           envoy::config::listener::v3::Listener::FcdsConfig::KEEP_CONNECTIONS;
  }

  void ensureSocketOptions(Network::Socket::OptionsSharedPtr& options) {
    if (options == nullptr) {
      options = std::make_shared<std::vector<Network::Socket::OptionConstSharedPtr>>();
    }
  }

  absl::Status cloneSocketFactoryFrom(const ListenerImpl& other);
  void closeAllSockets();

  Network::Socket::Type socketType() const { return socket_type_; }

  // Network::FilterChainFactory
  bool createNetworkFilterChain(Network::Connection& connection,
                                const Filter::NetworkFilterFactoriesList& factories) override;
  bool createListenerFilterChain(Network::ListenerFilterManager& manager) override;
  void createUdpListenerFilterChain(Network::UdpListenerFilterManager& udp_listener,
                                    Network::UdpReadFilterCallbacks& callbacks) override;
  bool createQuicListenerFilterChain(Network::QuicListenerFilterManager& manager) override;

  SystemTime last_updated_;

private:
  // Whether the socket_options of an address set IPV6_V6ONLY, which then decides the mode of its
  // sockets rather than ipv4_compat.
  bool socketOptionsSetV6only(uint32_t address_index) const;
  // Whether the sockets of every address of the listener set SO_REUSEPORT, as the first worker's
  // socket of each address reads, which holds for a listener that holds no socket yet.
  bool socketsReusePort() const;

  ListenerImpl(const envoy::config::listener::v3::Listener& config, const std::string& version_info,
               ListenerManagerImpl& parent, const std::string& name, bool added_via_api,
               bool workers_started, uint64_t hash, uint64_t serialized_hash,
               Stats::ScopeSharedPtr scope, Stats::ScopeSharedPtr listener_scope,
               absl::Status& creation_status);
  struct UdpListenerConfigImpl : public Network::UdpListenerConfig {
    UdpListenerConfigImpl(const envoy::config::listener::v3::UdpListenerConfig config,
                          Singleton::Manager& singleton_manager)
        : config_(config),
          hot_restart_drain_tracker_(Network::HotRestartDrainTracker::get(singleton_manager)) {}

    // Network::UdpListenerConfig
    std::shared_ptr<Network::HotRestartDrainTracker> hotRestartDrainTracker() override {
      return hot_restart_drain_tracker_;
    }
    Network::ActiveUdpListenerFactory& listenerFactory() override { return *listener_factory_; }
    Network::UdpPacketWriterFactory& packetWriterFactory() override { return *writer_factory_; }
#ifdef ENVOY_ENABLE_QUIC
    Envoy::Quic::QuicPacketWriterFactory* quicPacketWriterFactory() override {
      return quic_writer_factory_.get();
    }
#else
    Envoy::Quic::QuicPacketWriterFactory* quicPacketWriterFactory() override { return nullptr; }
#endif
    Network::UdpListenerWorkerRouter&
    listenerWorkerRouter(const Network::Address::Instance& address) override {
      auto iter = listener_worker_routers_.find(address.asString());
      ASSERT(iter != listener_worker_routers_.end());
      return *iter->second;
    }
    const envoy::config::listener::v3::UdpListenerConfig& config() override { return config_; }

    const envoy::config::listener::v3::UdpListenerConfig config_;
    const std::shared_ptr<Network::HotRestartDrainTracker> hot_restart_drain_tracker_;
    Network::ActiveUdpListenerFactoryPtr listener_factory_;
    Network::UdpPacketWriterFactoryPtr writer_factory_;
#ifdef ENVOY_ENABLE_QUIC
    Quic::QuicPacketWriterFactoryPtr quic_writer_factory_;
#endif
    absl::flat_hash_map<std::string, Network::UdpListenerWorkerRouterPtr> listener_worker_routers_;
  };

  class InternalListenerConfigImpl : public Network::InternalListenerConfig {
  public:
    InternalListenerConfigImpl(Network::InternalListenerRegistry& internal_listener_registry)
        : internal_listener_registry_(internal_listener_registry) {}

    Network::InternalListenerRegistry& internalListenerRegistry() override {
      return internal_listener_registry_;
    }

  private:
    Network::InternalListenerRegistry& internal_listener_registry_;
  };

  /**
   * Create a new listener from an existing listener and the new config message if the in place
   * filter chain update is decided. Should be called only by newListenerWithFilterChain().
   */
  ListenerImpl(ListenerImpl& origin, const envoy::config::listener::v3::Listener& config,
               const std::string& version_info, ListenerManagerImpl& parent,
               const std::string& name, bool added_via_api, bool workers_started, uint64_t hash,
               uint64_t serialized_hash, bool in_place_address_update,
               absl::Status& creation_status);
  // Determine if the in place update could also change the addresses of this listener.
  bool supportUpdateAddresses(const envoy::config::listener::v3::Listener& new_config) const;
  // Helpers for constructor.
  absl::Status buildAddresses(const envoy::config::listener::v3::Listener& config,
                              std::vector<Network::Socket::OptionsSharedPtr>& address_opts_list);
  void buildAccessLog(const envoy::config::listener::v3::Listener& config);
  absl::Status buildInternalListener(const envoy::config::listener::v3::Listener& config);
  absl::Status validateConfig();
  bool buildUdpListenerWorkerRouter(const Network::Address::Instance& address,
                                    uint32_t concurrency);
  absl::Status buildUdpListenerFactory(const envoy::config::listener::v3::Listener& config,
                                       uint32_t concurrency);
  void buildListenSocketOptions(const envoy::config::listener::v3::Listener& config,
                                std::vector<Network::Socket::OptionsSharedPtr>& address_opts_list);
  absl::Status createListenerFilterFactories(const envoy::config::listener::v3::Listener& config);
  absl::Status validateFilterChains(const envoy::config::listener::v3::Listener& config);
  absl::Status buildFilterChains(const envoy::config::listener::v3::Listener& config);
  absl::Status buildConnectionBalancer(const envoy::config::listener::v3::Listener& config,
                                       const Network::Address::Instance& address);
  // Returns true when the listener should steer connections to workers using a reuse port BPF
  // program. Requires a TCP listener with reuse port enabled, the CPU locality balancer configured,
  // worker CPU affinity pinning every worker to a CPU, and a kernel that supports reuse port BPF
  // steering.
  bool reusePortBpfCpuSteeringEnabled(const envoy::config::listener::v3::Listener& config) const;
  void buildSocketOptions(const envoy::config::listener::v3::Listener& config);
  void buildOriginalDstListenerFilter(const envoy::config::listener::v3::Listener& config);
  void buildProxyProtocolListenerFilter(const envoy::config::listener::v3::Listener& config);
  absl::Status checkIpv4CompatAddress(const Network::Address::InstanceConstSharedPtr& address,
                                      const envoy::config::core::v3::Address& proto_address);

  void addListenSocketOptions(Network::Socket::OptionsSharedPtr& options,
                              const Network::Socket::OptionsSharedPtr& append_options) {
    ensureSocketOptions(options);
    Network::Socket::appendOptions(options, append_options);
  }
  // configInternal returns the listener config. If FCDS is enabled, the config filter chain
  // is expected to be partial and only contain filter chains added statically or with LDS.
  // If FCDS is enabled, avoid using the config object for decisions based on filter chains.
  const envoy::config::listener::v3::Listener& configInternal() const {
    return config_maybe_partial_filter_chains_;
  }
  std::shared_ptr<FcdsSharedFilterChainManager>
  maybeCreateFilterChainManager(const envoy::config::listener::v3::Listener& config);

  ListenerManagerImpl& parent_;
  std::vector<Network::Address::InstanceConstSharedPtr> addresses_;
  const Network::Socket::Type socket_type_;

  std::vector<Network::ListenSocketFactoryPtr> socket_factories_;
  const bool bind_to_port_;
  const bool mptcp_enabled_;
  const bool hand_off_restored_destination_connections_;
  const uint32_t per_connection_buffer_limit_bytes_;
  const std::chrono::milliseconds per_connection_buffer_high_watermark_timeout_;
  const uint64_t listener_tag_;
  const std::string name_;
  const bool added_via_api_;
  const bool workers_started_;
  const bool in_place_address_update_{false};
  // True if a filter chain only update changed fields other than the filter chains, some of which
  // it does not apply to the sockets and the worker listeners.
  bool has_unapplied_config_change_{false};
  // The hash does not cover the FCDS filter chains. It is only used to skip the LDS updates that
  // do not change the listener config.
  const uint64_t maybe_stale_hash_;
  // The hash of the deterministic serialization of the config this listener was built from, or of
  // the last update that blockLdsUpdate() blocked. A push of the same bytes matches it without
  // MessageUtil::hash().
  uint64_t serialized_config_hash_;
  const uint32_t tcp_backlog_size_;
  const uint32_t max_connections_to_accept_per_socket_event_;
  ProtobufMessage::ValidationVisitor& validation_visitor_;
  const bool ignore_global_conn_limit_;
  const bool bypass_overload_manager_;

  // A target is added to Server's InitManager if workers_started_ is false.
  Init::TargetImpl listener_init_target_;
  // This init manager is populated with targets from the filter chain factories, namely
  // RdsRouteConfigSubscription::init_target_, so the listener can wait for route configs.
  std::unique_ptr<Init::Manager> dynamic_init_manager_;

  Filter::ListenerFilterFactoriesList listener_filter_factories_;
  std::vector<Network::UdpListenerFilterFactoryCb> udp_listener_filter_factories_;
  Filter::QuicListenerFilterFactoriesList quic_listener_filter_factories_;
  AccessLog::InstanceSharedPtrVector access_logs_;
  // When FCDS is enabled for the listener, config_maybe_partial_filter_chains_ is inconsistent with
  // the state of filter chains, as these can change during the lifetime of the listener. Keeping
  // the config object consistent for every FCDS update has significant performance penalty.
  const envoy::config::listener::v3::Listener config_maybe_partial_filter_chains_;
  const std::string version_info_;
  // Using std::vector instead of hash map for supporting multiple zero port addresses.
  std::vector<Network::Socket::OptionsSharedPtr> listen_socket_options_list_;
  // Whether the socket options that buildAddresses() applied to each address set IPV6_V6ONLY. An in
  // place filter chain update keeps the addresses of its origin, so it keeps these too.
  std::vector<bool> v6only_set_by_socket_options_;
  const std::chrono::milliseconds listener_filters_timeout_;
  const bool continue_on_listener_filters_timeout_;
  std::shared_ptr<UdpListenerConfigImpl> udp_listener_config_;
  std::unique_ptr<Network::InternalListenerConfig> internal_listener_config_;
  // The key is the address string, the value is the address specific connection balancer.
  // TODO (soulxu): Add hash support for address, then needn't a string address as key anymore.
  absl::flat_hash_map<std::string, Network::ConnectionBalancerSharedPtr> connection_balancers_;
  std::shared_ptr<PerListenerFactoryContextImpl> listener_factory_context_;
  std::unique_ptr<FilterChainManagerImpl> filter_chain_manager_;
  const bool reuse_port_;

  // Per-listener connection limits are only specified via runtime.
  //
  // TODO (tonya11en): Move this functionality into the overload manager.
  const std::string cx_limit_runtime_key_;
  std::shared_ptr<BasicResourceLimitImpl> open_connections_;

  // This init watcher, if workers_started_ is false, notifies the "parent" listener manager when
  // listener initialization is complete.
  // Important: local_init_watcher_ must be the last field in the class to avoid unexpected
  // watcher callback during the destroy of ListenerImpl.
  Init::WatcherImpl local_init_watcher_;

  std::shared_ptr<Server::Configuration::TransportSocketFactoryContextImpl>
      transport_factory_context_;

  Quic::QuicStatNames& quic_stat_names_;
  MissingListenerConfigStats missing_listener_config_stats_;

  // to access ListenerManagerImpl::factory_.
  friend class ListenerFilterChainFactoryBuilder;
};

} // namespace Server
} // namespace Envoy

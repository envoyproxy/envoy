#include "source/common/listener_manager/listener_impl.h"

#include <functional>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/config/listener/v3/listener_components.pb.h"
#include "envoy/config/metrics/v3/stats.pb.h"
#include "envoy/config/metrics/v3/stats.pb.validate.h"
#include "envoy/extensions/filters/listener/proxy_protocol/v3/proxy_protocol.pb.h"
#include "envoy/extensions/udp_packet_writer/v3/udp_default_writer_factory.pb.h"
#include "envoy/network/exception.h"
#include "envoy/network/udp_packet_writer_factory_factory.h"
#include "envoy/registry/registry.h"
#include "envoy/server/options.h"
#include "envoy/server/transport_socket_config.h"
#include "envoy/singleton/manager.h"
#include "envoy/stats/scope.h"

#include "source/common/access_log/access_log_impl.h"
#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/common/assert.h"
#include "source/common/config/utility.h"
#include "source/common/listener_manager/active_raw_udp_listener_config.h"
#include "source/common/listener_manager/filter_chain_manager_impl.h"
#include "source/common/listener_manager/listener_manager_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/connection_balancer_impl.h"
#include "source/common/network/resolver_impl.h"
#include "source/common/network/socket_interface.h"
#include "source/common/network/socket_option_factory.h"
#include "source/common/network/socket_option_impl.h"
#include "source/common/network/udp_listener_impl.h"
#include "source/common/network/udp_packet_writer_handler_impl.h"
#include "source/common/network/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stats/stats_matcher_impl.h"
#include "source/server/configuration_impl.h"
#include "source/server/drain_manager_impl.h"
#include "source/server/transport_socket_config_impl.h"

#ifdef ENVOY_ENABLE_QUIC
#include "source/common/quic/active_quic_listener.h"
#include "source/common/quic/envoy_quic_packet_writer.h"
#include "source/common/quic/quic_packet_writer_interface.h"
#include "source/common/quic/udp_gso_batch_writer.h"
#endif

namespace Envoy {
namespace Server {

namespace {

bool anyFilterChain(
    const envoy::config::listener::v3::Listener& config,
    std::function<bool(const envoy::config::listener::v3::FilterChain&)> predicate) {
  return (config.has_default_filter_chain() && predicate(config.default_filter_chain())) ||
         std::any_of(config.filter_chains().begin(), config.filter_chains().end(), predicate);
}

bool usesProxyProto(const envoy::config::listener::v3::Listener& config) {
  // Checking only the first or default filter chain is done for backwards compatibility.
  const bool use_proxy_proto = PROTOBUF_GET_WRAPPED_OR_DEFAULT(
      config.filter_chains().empty() ? config.default_filter_chain() : config.filter_chains()[0],
      use_proxy_proto, false);
  if (use_proxy_proto) {
    ENVOY_LOG_MISC(warn,
                   "using deprecated field 'use_proxy_proto' is dangerous as it does not respect "
                   "listener filter order. Do not use this field and instead configure the proxy "
                   "proto listener filter directly.");
  }

  return use_proxy_proto;
}

bool shouldBindToPort(const envoy::config::listener::v3::Listener& config) {
  return PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, bind_to_port, true) &&
         PROTOBUF_GET_WRAPPED_OR_DEFAULT(config.deprecated_v1(), bind_to_port, true);
}

// Index 0 is the listener address and the following indexes are the additional addresses.
const envoy::config::core::v3::Address&
addressAt(const envoy::config::listener::v3::Listener& config, int index) {
  return index == 0 ? config.address() : config.additional_addresses(index - 1).address();
}

// The configuration of the address at the index. The listener address uses the socket options of
// the listener, like an additional address without socket options of its own.
envoy::config::listener::v3::AdditionalAddress
addressConfig(const envoy::config::listener::v3::Listener& config, int index) {
  if (index > 0) {
    return config.additional_addresses(index - 1);
  }
  envoy::config::listener::v3::AdditionalAddress address_config;
  *address_config.mutable_address() = config.address();
  return address_config;
}

// The resolved address of a socket address with a fixed port, or nullptr for other addresses and
// for the addresses that do not resolve.
Network::Address::InstanceConstSharedPtr
fixedPortAddress(const envoy::config::core::v3::Address& proto_address) {
  if (!proto_address.has_socket_address() || proto_address.socket_address().port_value() == 0) {
    return nullptr;
  }
  auto address_or_error = Network::Address::resolveProtoAddress(proto_address);
  return address_or_error.ok() ? *address_or_error : nullptr;
}

bool containsAddress(const std::vector<Network::Address::InstanceConstSharedPtr>& addresses,
                     const Network::Address::Instance& address) {
  return std::any_of(addresses.begin(), addresses.end(),
                     [&address](const Network::Address::InstanceConstSharedPtr& other) {
                       return *other == address;
                     });
}

// Whether the configs of two equal addresses give their sockets different IPV6_V6ONLY modes, which
// the address equality does not compare, so both addresses are IPv6 when the first is. Only a TCP
// listener takes new sockets for another mode, since it closes the sockets of the listener it
// replaces when that listener drains, while a UDP listener keeps them through the drain and they
// would keep receiving the IPv6 datagrams.
bool socketModesDiffer(Network::Socket::Type socket_type, const Network::Address::Instance& address,
                       const Network::Address::Instance& other) {
  return socket_type == Network::Socket::Type::Stream && ListenerImpl::comparesV6only(address) &&
         address.ip()->ipv6()->v6only() != other.ip()->ipv6()->v6only();
}

// Whether socket options set IPV6_V6ONLY on a TCP IPv6 socket before it binds, which then decides
// the mode of the socket rather than ipv4_compat.
bool optionsSetV6only(
    const Protobuf::RepeatedPtrField<envoy::config::core::v3::SocketOption>& options) {
  return std::any_of(
      options.begin(), options.end(), [](const envoy::config::core::v3::SocketOption& option) {
        return option.level() == IPPROTO_IPV6 && option.name() == IPV6_V6ONLY &&
               !(option.type().has_datagram() && !option.type().has_stream()) &&
               option.ip_version() != envoy::config::core::v3::SocketOption::SOCKET_IP_VERSION_IPV4;
      });
}

} // namespace

absl::StatusOr<std::unique_ptr<ListenSocketFactoryImpl>> ListenSocketFactoryImpl::create(
    ListenerComponentFactory& factory, Network::Address::InstanceConstSharedPtr address,
    Network::Socket::Type socket_type, const Network::Socket::OptionsSharedPtr& options,
    const std::string& listener_name, uint32_t tcp_backlog_size,
    ListenerComponentFactory::BindType bind_type,
    const Network::SocketCreationOptions& creation_options, uint32_t num_sockets) {
  absl::Status creation_status = absl::OkStatus();
  auto ret = std::unique_ptr<ListenSocketFactoryImpl>(new ListenSocketFactoryImpl(
      factory, address, socket_type, options, listener_name, tcp_backlog_size, bind_type,
      creation_options, num_sockets, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

std::unique_ptr<ListenSocketFactoryImpl> ListenSocketFactoryImpl::createWithSharedSockets(
    ListenerComponentFactory& factory, Network::ListenSocketFactory& socket_factory,
    const Network::Socket::OptionsSharedPtr& options, const std::string& listener_name,
    uint32_t tcp_backlog_size, ListenerComponentFactory::BindType bind_type,
    const Network::SocketCreationOptions& creation_options, uint32_t num_sockets) {
  return absl::WrapUnique(new ListenSocketFactoryImpl(factory, socket_factory, options,
                                                      listener_name, tcp_backlog_size, bind_type,
                                                      creation_options, num_sockets));
}

ListenSocketFactoryImpl::ListenSocketFactoryImpl(
    ListenerComponentFactory& factory, Network::Address::InstanceConstSharedPtr address,
    Network::Socket::Type socket_type, const Network::Socket::OptionsSharedPtr& options,
    const std::string& listener_name, uint32_t tcp_backlog_size,
    ListenerComponentFactory::BindType bind_type,
    const Network::SocketCreationOptions& creation_options, uint32_t num_sockets,
    absl::Status& creation_status)
    : factory_(factory), local_address_(address), socket_type_(socket_type), options_(options),
      listener_name_(listener_name), tcp_backlog_size_(tcp_backlog_size), bind_type_(bind_type),
      socket_creation_options_(creation_options) {

  if (local_address_->type() == Network::Address::Type::Ip) {
    if (socket_type == Network::Socket::Type::Datagram) {
      ASSERT(bind_type_ == ListenerComponentFactory::BindType::ReusePort || num_sockets == 1u);
    }
  } else {
    if (local_address_->type() == Network::Address::Type::Pipe) {
      // Listeners with Unix domain socket always use shared socket.
      // TODO(mattklein123): This should be blocked at the config parsing layer instead of getting
      // here and disabling reuse_port.
      if (bind_type_ == ListenerComponentFactory::BindType::ReusePort) {
        bind_type_ = ListenerComponentFactory::BindType::NoReusePort;
      }
    } else {
      ASSERT(local_address_->type() == Network::Address::Type::EnvoyInternal);
      bind_type_ = ListenerComponentFactory::BindType::NoBind;
    }
  }

  auto socket_or_error = createListenSocketAndApplyOptions(factory, socket_type, 0);
  SET_AND_RETURN_IF_NOT_OK(socket_or_error.status(), creation_status);
  sockets_.push_back(*socket_or_error);

  if (sockets_[0] != nullptr && local_address_->ip() && local_address_->ip()->port() == 0) {
    local_address_ = sockets_[0]->connectionInfoProvider().localAddress();
  }
  ENVOY_LOG(debug, "Set listener {} socket factory local address to {}", listener_name,
            local_address_->asString());

  // Now create the remainder of the sockets that will be used by the rest of the workers.
  for (uint32_t i = 1; i < num_sockets; i++) {
    if (bind_type_ != ListenerComponentFactory::BindType::ReusePort && sockets_[0] != nullptr) {
      sockets_.push_back(sockets_[0]->duplicate());
    } else {
      auto socket_or_error = createListenSocketAndApplyOptions(factory, socket_type, i);
      SET_AND_RETURN_IF_NOT_OK(socket_or_error.status(), creation_status);
      sockets_.push_back(*socket_or_error);
    }
  }
  ASSERT(sockets_.size() == num_sockets);
}

ListenSocketFactoryImpl::ListenSocketFactoryImpl(const ListenSocketFactoryImpl& factory_to_clone,
                                                 uint32_t tcp_backlog_size)
    : factory_(factory_to_clone.factory_), local_address_(factory_to_clone.local_address_),
      socket_type_(factory_to_clone.socket_type_), options_(factory_to_clone.options_),
      listener_name_(factory_to_clone.listener_name_), tcp_backlog_size_(tcp_backlog_size),
      bind_type_(factory_to_clone.bind_type_),
      socket_creation_options_(factory_to_clone.socket_creation_options_) {
  for (auto& socket : factory_to_clone.sockets_) {
    // In the cloning case we always duplicate() the socket. This makes sure that during listener
    // update/drain we don't lose any incoming connections when using reuse_port. Specifically on
    // Linux the use of SO_REUSEPORT causes the kernel to allocate a separate queue for each socket
    // on the same address. Incoming connections are immediately assigned to one of these queues.
    // If connections are in the queue when the socket is closed, they are closed/reset, not sent to
    // another queue. So avoid making extra queues in the kernel, even temporarily.
    //
    // TODO(mattklein123): In the current code as long as the address matches, the socket factory
    // will be cloned, effectively ignoring any changed socket options. The code should probably
    // block any updates to listeners that use the same address but different socket options.
    // (It's possible we could handle changing some socket options, but this would be tricky and
    // probably not worth the difficulty.)
    sockets_.push_back(socket->duplicate());
  }
}

ListenSocketFactoryImpl::ListenSocketFactoryImpl(
    ListenerComponentFactory& factory, Network::ListenSocketFactory& socket_factory,
    const Network::Socket::OptionsSharedPtr& options, const std::string& listener_name,
    uint32_t tcp_backlog_size, ListenerComponentFactory::BindType bind_type,
    const Network::SocketCreationOptions& creation_options, uint32_t num_sockets)
    : factory_(factory), local_address_(socket_factory.localAddress()),
      socket_type_(socket_factory.socketType()), options_(options), listener_name_(listener_name),
      tcp_backlog_size_(tcp_backlog_size), bind_type_(bind_type),
      socket_creation_options_(creation_options) {
  for (uint32_t i = 0; i < num_sockets; i++) {
    sockets_.push_back(socket_factory.getListenSocket(i));
  }
}

absl::StatusOr<Network::SocketSharedPtr> ListenSocketFactoryImpl::createListenSocketAndApplyOptions(
    ListenerComponentFactory& factory, Network::Socket::Type socket_type, uint32_t worker_index) {
  // Socket might be nullptr when doing server validation.
  // TODO(mattklein123): See the comment in the validation code. Make that code not return nullptr
  // so this code can be simpler.
  absl::StatusOr<Network::SocketSharedPtr> socket_or_error = factory.createListenSocket(
      local_address_, socket_type, options_, bind_type_, socket_creation_options_, worker_index);
  RETURN_IF_NOT_OK_REF(socket_or_error.status());
  Network::SocketSharedPtr socket = std::move(*socket_or_error);

  // Binding is done by now.
  ENVOY_LOG(debug, "Create listen socket for listener {} on address {}", listener_name_,
            local_address_->asString());
  if (socket != nullptr && options_ != nullptr) {
    const bool ok = Network::Socket::applyOptions(
        options_, *socket, envoy::config::core::v3::SocketOption::STATE_BOUND);
    const std::string message =
        fmt::format("{}: Setting socket options {}", listener_name_, ok ? "succeeded" : "failed");
    if (!ok) {
      ENVOY_LOG(warn, "{}", message);
      return absl::InvalidArgumentError(message);
    } else {
      ENVOY_LOG(debug, "{}", message);
    }

    // Add the options to the socket_ so that STATE_LISTENING options can be
    // set after listen() is called and immediately before the workers start running.
    socket->addOptions(options_);
  }
  return socket;
}

Network::SocketSharedPtr ListenSocketFactoryImpl::getListenSocket(uint32_t worker_index) {
  // Per the TODO above, sockets at this point can never be null. That only happens in the
  // config validation path.
  ASSERT(worker_index < sockets_.size() && sockets_[worker_index] != nullptr);
  return sockets_[worker_index];
}

absl::Status ListenSocketFactoryImpl::doFinalPreWorkerInit() {
  if (bind_type_ == ListenerComponentFactory::BindType::NoBind ||
      socket_type_ != Network::Socket::Type::Stream) {
    return absl::OkStatus();
  }

  ASSERT(!sockets_.empty());
  auto listen_and_apply_options = [](Envoy::Network::SocketSharedPtr socket, int tcp_backlog_size) {
    const auto rc = socket->ioHandle().listen(tcp_backlog_size);
    if (rc.return_value_ != 0) {
      return absl::InvalidArgumentError(fmt::format("cannot listen() errno={}", rc.errno_));
    }
    if (!Network::Socket::applyOptions(socket->options(), *socket,
                                       envoy::config::core::v3::SocketOption::STATE_LISTENING)) {
      std::string message =
          fmt::format("cannot set post-listen socket option on socket: {}",
                      socket->connectionInfoProvider().localAddress()->asString());
      return absl::InvalidArgumentError(message);
    }
    return absl::OkStatus();
  };
  // On all platforms we should listen on the first socket.
  auto iterator = sockets_.begin();
  RETURN_IF_NOT_OK(listen_and_apply_options(*iterator, tcp_backlog_size_));
  ++iterator;
#ifndef WIN32
  // With this implementation on Windows we only accept
  // connections on Worker 1 and then we use the `ExactConnectionBalancer`
  // to balance these connections to all workers.
  // TODO(davinci26): We should update the behavior when socket duplication
  // does not cause accepts to hang in the OS.
  for (; iterator != sockets_.end(); ++iterator) {
    RETURN_IF_NOT_OK(listen_and_apply_options(*iterator, tcp_backlog_size_));
  }
#endif
  return absl::OkStatus();
}

constexpr absl::string_view StatsMatcherMetadataKey = "envoy.stats_matcher";

namespace {
std::string listenerStatsScope(const envoy::config::listener::v3::Listener& config) {
  if (!config.stat_prefix().empty()) {
    return config.stat_prefix();
  }
  if (config.has_internal_listener()) {
    return absl::StrCat("envoy_internal_", config.name());
  }
  auto address_or_error = Network::Address::resolveProtoAddress(config.address());
  if (address_or_error.status().ok()) {
    return address_or_error.value()->asString();
  }
  // Listener creation will fail shortly when the address is used.
  return absl::StrCat("invalid_address_listener");
}

absl::StatusOr<std::pair<Stats::ScopeSharedPtr, Stats::ScopeSharedPtr>>
generateListenerStatsScope(const envoy::config::listener::v3::Listener& config,
                           Envoy::Server::Instance& server) {
  auto& stats = server.stats();
  Stats::StatsMatcherSharedPtr scope_matcher;

  if (config.has_stats_matcher()) {
    scope_matcher = std::make_shared<Stats::StatsMatcherImpl>(
        config.stats_matcher(), stats.symbolTable(), server.serverFactoryContext());
  } else if (auto it = config.metadata().typed_filter_metadata().find(StatsMatcherMetadataKey);
             it != config.metadata().typed_filter_metadata().end()) {
    // Check for a per-listener stats matcher in typed_filter_metadata. If present, unpack it as
    // StatsMatcher and use it to restrict which stats are created for this listener's scope.
    envoy::config::metrics::v3::StatsMatcher stats_matcher_proto;
    if (auto status = MessageUtil::unpackTo(it->second, stats_matcher_proto); status.ok()) {
      MessageUtil::validate(stats_matcher_proto,
                            server.messageValidationContext().staticValidationVisitor());
      scope_matcher = std::make_shared<Stats::StatsMatcherImpl>(
          stats_matcher_proto, stats.symbolTable(), server.serverFactoryContext());
    } else {
      return absl::InvalidArgumentError(fmt::format(
          "Failed to unpack stats matcher for listener {}: {}", config.name(), status.message()));
    }
  }

  Stats::ScopeSharedPtr scope =
      stats.createScopeWithTaggedName({}, {}, {}, false, {}, scope_matcher);

  // listener.(<address|stat_prefix>.)*, but specifically excluding "admin"
  const std::string observability_name = listenerStatsScope(config);
  Stats::ScopeSharedPtr listener_scope;
  if (observability_name != "admin") {
    // TODO(wbpcode): for the 'admin' listener, we won't extract the listener address as a tag.
    listener_scope = stats.createScopeWithTaggedName(
        "listener",
        {Stats::TagStringView{Config::TagNames::get().LISTENER_ADDRESS, observability_name}},
        fmt::format("listener.{}.", observability_name), false, {}, std::move(scope_matcher));
  } else {
    listener_scope = stats.createScopeWithTaggedName("listener.admin.", {}, {}, false, {},
                                                     std::move(scope_matcher));
  }

  return std::make_pair(std::move(scope), std::move(listener_scope));
}
} // namespace

ListenerFactoryContextBaseImpl::ListenerFactoryContextBaseImpl(
    Envoy::Server::Instance& server, ProtobufMessage::ValidationVisitor& validation_visitor,
    const envoy::config::listener::v3::Listener& config, DrainManagerPtr drain_manager,
    Stats::ScopeSharedPtr scope, Stats::ScopeSharedPtr listener_scope)
    : Server::FactoryContextImplBase(server, validation_visitor, std::move(scope),
                                     std::move(listener_scope),
                                     std::make_shared<ListenerInfoImpl>(config)),
      drain_manager_(std::move(drain_manager)) {}

Network::DrainDecision& ListenerFactoryContextBaseImpl::drainDecision() { return *this; }
Server::DrainManager& ListenerFactoryContextBaseImpl::drainManager() { return *drain_manager_; }
Init::Manager& ListenerFactoryContextBaseImpl::initManager() { return server_.initManager(); }

absl::StatusOr<std::unique_ptr<ListenerImpl>>
ListenerImpl::create(const envoy::config::listener::v3::Listener& config,
                     const std::string& version_info, ListenerManagerImpl& parent,
                     const std::string& name, bool added_via_api, bool workers_started,
                     uint64_t hash, uint64_t serialized_hash) {
  auto stats_scope_pair_or_error = generateListenerStatsScope(config, parent.server_);
  RETURN_IF_NOT_OK_REF(stats_scope_pair_or_error.status());

  absl::Status creation_status = absl::OkStatus();
  auto ret = std::unique_ptr<ListenerImpl>(
      new ListenerImpl(config, version_info, parent, name, added_via_api, workers_started, hash,
                       serialized_hash, std::move(stats_scope_pair_or_error->first),
                       std::move(stats_scope_pair_or_error->second), creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

ListenerImpl::ListenerImpl(const envoy::config::listener::v3::Listener& config,
                           const std::string& version_info, ListenerManagerImpl& parent,
                           const std::string& name, bool added_via_api, bool workers_started,
                           uint64_t hash, uint64_t serialized_hash, Stats::ScopeSharedPtr scope,
                           Stats::ScopeSharedPtr listener_scope, absl::Status& creation_status)
    : parent_(parent),
      socket_type_(config.has_internal_listener()
                       ? Network::Socket::Type::Stream
                       : Network::Utility::protobufAddressSocketType(config.address())),
      bind_to_port_(shouldBindToPort(config)), mptcp_enabled_(config.enable_mptcp()),
      hand_off_restored_destination_connections_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, use_original_dst, false)),
      per_connection_buffer_limit_bytes_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, per_connection_buffer_limit_bytes, 1024 * 1024)),
      per_connection_buffer_high_watermark_timeout_(std::chrono::milliseconds(
          PROTOBUF_GET_MS_OR_DEFAULT(config, per_connection_buffer_high_watermark_timeout, 0))),
      listener_tag_(parent_.factory_->nextListenerTag()), name_(name),
      added_via_api_(added_via_api), workers_started_(workers_started), maybe_stale_hash_(hash),
      serialized_config_hash_(serialized_hash),
      tcp_backlog_size_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, tcp_backlog_size, ENVOY_TCP_BACKLOG_SIZE)),
      max_connections_to_accept_per_socket_event_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, max_connections_to_accept_per_socket_event,
                                          Network::DefaultMaxConnectionsToAcceptPerSocketEvent)),
      validation_visitor_(
          added_via_api_ ? parent_.server_.messageValidationContext().dynamicValidationVisitor()
                         : parent_.server_.messageValidationContext().staticValidationVisitor()),
      ignore_global_conn_limit_(config.ignore_global_conn_limit()),
      bypass_overload_manager_(config.bypass_overload_manager()),
      listener_init_target_(fmt::format("Listener-init-target {}", name),
                            [this]() { dynamic_init_manager_->initialize(local_init_watcher_); }),
      dynamic_init_manager_(std::make_unique<Init::ManagerImpl>(
          fmt::format("Listener-local-init-manager {} {}", name, hash))),
      config_maybe_partial_filter_chains_(config), version_info_(version_info),
      listener_filters_timeout_(
          PROTOBUF_GET_MS_OR_DEFAULT(config, listener_filters_timeout, 15000)),
      continue_on_listener_filters_timeout_(config.continue_on_listener_filters_timeout()),
      listener_factory_context_(std::make_shared<PerListenerFactoryContextImpl>(
          parent.server_, validation_visitor_, config, *this,
          parent_.factory_->createDrainManager(config.drain_type()), std::move(scope),
          std::move(listener_scope))),
      reuse_port_(getReusePortOrDefault(parent_.server_, config, socket_type_)),
      cx_limit_runtime_key_("envoy.resource_limits.listener." + config.name() +
                            ".connection_limit"),
      open_connections_(std::make_shared<BasicResourceLimitImpl>(
          std::numeric_limits<uint64_t>::max(),
          listener_factory_context_->serverFactoryContext().runtime(), cx_limit_runtime_key_)),
      local_init_watcher_(fmt::format("Listener-local-init-watcher {}", name),
                          [this] {
                            if (workers_started_) {
                              parent_.onListenerWarmed(*this);
                            } else {
                              // Notify Server that this listener is
                              // ready.
                              listener_init_target_.ready();
                            }
                          }),
      transport_factory_context_(
          std::make_shared<Server::Configuration::TransportSocketFactoryContextImpl>(
              parent_.server_.serverFactoryContext(), listenerScope(), validation_visitor_)),
      quic_stat_names_(parent_.quicStatNames()),
      missing_listener_config_stats_({ALL_MISSING_LISTENER_CONFIG_STATS(
          POOL_COUNTER(listener_factory_context_->listenerScope()))}) {
  std::vector<Network::Socket::OptionsSharedPtr> address_opts_list;
  SET_AND_RETURN_IF_NOT_OK(buildAddresses(config, address_opts_list), creation_status);
  ASSERT(v6only_set_by_socket_options_.size() == addresses_.size());

  const Runtime::Snapshot::ConstStringOptRef runtime_val =
      listener_factory_context_->serverFactoryContext().runtime().snapshot().get(
          cx_limit_runtime_key_);
  if (runtime_val && runtime_val->empty()) {
    ENVOY_LOG(warn,
              "Listener connection limit runtime key {} is empty. There are currently no "
              "limitations on the number of accepted connections for listener {}.",
              cx_limit_runtime_key_, config.name());
  }

  filter_chain_manager_ = std::make_unique<FilterChainManagerImpl>(
      addresses_, listener_factory_context_->parentFactoryContext(), initManager());

  buildAccessLog(config);

  SET_AND_RETURN_IF_NOT_OK(validateConfig(), creation_status);

  // buildUdpListenerFactory() must come before buildListenSocketOptions() because the UDP
  // listener factory can provide additional options.
  SET_AND_RETURN_IF_NOT_OK(buildUdpListenerFactory(config, parent_.server_.options().concurrency()),
                           creation_status);
  buildListenSocketOptions(config, address_opts_list);
  SET_AND_RETURN_IF_NOT_OK(createListenerFilterFactories(config), creation_status);
  SET_AND_RETURN_IF_NOT_OK(validateFilterChains(config), creation_status);
  SET_AND_RETURN_IF_NOT_OK(buildFilterChains(config), creation_status);
  if (socket_type_ != Network::Socket::Type::Datagram) {
    buildSocketOptions(config);
    buildOriginalDstListenerFilter(config);
    buildProxyProtocolListenerFilter(config);
    SET_AND_RETURN_IF_NOT_OK(buildInternalListener(config), creation_status);
  }
  if (!Runtime::runtimeFeatureEnabled("envoy.restart_features.defer_worker_routing_init")) {
    // QUIC listeners register targets in initializeWorkerRouting(), which runs after the
    // constructor, so with the runtime flag enabled registration is deferred to
    // ListenerManagerImpl::addOrUpdateListenerInternal instead.
    registerInitTargetIfWorkersNotStarted();
  }
}

std::shared_ptr<FcdsSharedFilterChainManager>
ListenerImpl::maybeCreateFilterChainManager(const envoy::config::listener::v3::Listener& config) {
  if (config.has_fcds_config()) {
    return parent_.fcdsSharedFilterChainManager();
  }
  return nullptr;
}

ListenerImpl::ListenerImpl(ListenerImpl& origin,
                           const envoy::config::listener::v3::Listener& config,
                           const std::string& version_info, ListenerManagerImpl& parent,
                           const std::string& name, bool added_via_api, bool workers_started,
                           uint64_t hash, uint64_t serialized_hash, bool in_place_address_update,
                           absl::Status& creation_status)
    : parent_(parent), addresses_(origin.addresses_), socket_type_(origin.socket_type_),
      bind_to_port_(shouldBindToPort(config)), mptcp_enabled_(config.enable_mptcp()),
      hand_off_restored_destination_connections_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, use_original_dst, false)),
      per_connection_buffer_limit_bytes_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, per_connection_buffer_limit_bytes, 1024 * 1024)),
      per_connection_buffer_high_watermark_timeout_(std::chrono::milliseconds(
          PROTOBUF_GET_MS_OR_DEFAULT(config, per_connection_buffer_high_watermark_timeout, 0))),
      listener_tag_(origin.listener_tag_), name_(name), added_via_api_(added_via_api),
      workers_started_(workers_started), in_place_address_update_(in_place_address_update),
      maybe_stale_hash_(hash), serialized_config_hash_(serialized_hash),
      tcp_backlog_size_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, tcp_backlog_size, ENVOY_TCP_BACKLOG_SIZE)),
      max_connections_to_accept_per_socket_event_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, max_connections_to_accept_per_socket_event,
                                          Network::DefaultMaxConnectionsToAcceptPerSocketEvent)),
      validation_visitor_(
          added_via_api_ ? parent_.server_.messageValidationContext().dynamicValidationVisitor()
                         : parent_.server_.messageValidationContext().staticValidationVisitor()),
      ignore_global_conn_limit_(config.ignore_global_conn_limit()),
      bypass_overload_manager_(config.bypass_overload_manager()),
      // listener_init_target_ is not used during in place update because we expect server started.
      listener_init_target_("", nullptr),
      dynamic_init_manager_(std::make_unique<Init::ManagerImpl>(
          fmt::format("Listener-local-init-manager {} {}", name, hash))),
      config_maybe_partial_filter_chains_(config), version_info_(version_info),
      listen_socket_options_list_(origin.listen_socket_options_list_),
      v6only_set_by_socket_options_(origin.v6only_set_by_socket_options_),
      listener_filters_timeout_(
          PROTOBUF_GET_MS_OR_DEFAULT(config, listener_filters_timeout, 15000)),
      continue_on_listener_filters_timeout_(config.continue_on_listener_filters_timeout()),
      udp_listener_config_(origin.udp_listener_config_),
      connection_balancers_(origin.connection_balancers_),
      // Reuse the listener_factory_context_base_ from the origin listener because the in place
      // updates will not change the listener_factory_context_base_.
      listener_factory_context_(std::make_shared<PerListenerFactoryContextImpl>(
          origin.listener_factory_context_->listener_factory_context_base_, *this)),
      filter_chain_manager_(std::make_unique<FilterChainManagerImpl>(
          addresses_, origin.listener_factory_context_->parentFactoryContext(), initManager(),
          *origin.filter_chain_manager_)),
      reuse_port_(origin.reuse_port_),
      local_init_watcher_(fmt::format("Listener-local-init-watcher {}", name),
                          [this] {
                            ASSERT(workers_started_);
                            parent_.inPlaceFilterChainUpdate(*this);
                          }),
      transport_factory_context_(origin.transport_factory_context_),
      quic_stat_names_(parent_.quicStatNames()),
      missing_listener_config_stats_({ALL_MISSING_LISTENER_CONFIG_STATS(
          POOL_COUNTER(listener_factory_context_->listenerScope()))}) {
  if (in_place_address_update_) {
    addresses_.clear();
    listen_socket_options_list_.clear();
    v6only_set_by_socket_options_.clear();
    std::vector<Network::Socket::OptionsSharedPtr> address_opts_list;
    SET_AND_RETURN_IF_NOT_OK(buildAddresses(config, address_opts_list), creation_status);
    ASSERT(v6only_set_by_socket_options_.size() == addresses_.size());
    buildListenSocketOptions(config, address_opts_list);
    // Drop the connection balancers of the removed addresses, so that they do not pile up over the
    // updates.
    absl::erase_if(connection_balancers_, [this](const auto& connection_balancer) {
      return std::none_of(
          addresses_.begin(), addresses_.end(),
          [&connection_balancer](const Network::Address::InstanceConstSharedPtr& address) {
            return address->asString() == connection_balancer.first;
          });
    });
  } else {
    has_unapplied_config_change_ =
        origin.has_unapplied_config_change_ ||
        !ListenerMessageUtil::filterChainAndAddressOnlyChange(origin.configInternal(), config);
  }
  buildAccessLog(config);
  SET_AND_RETURN_IF_NOT_OK(validateConfig(), creation_status);
  SET_AND_RETURN_IF_NOT_OK(createListenerFilterFactories(config), creation_status);
  SET_AND_RETURN_IF_NOT_OK(validateFilterChains(config), creation_status);
  SET_AND_RETURN_IF_NOT_OK(buildFilterChains(config), creation_status);
  SET_AND_RETURN_IF_NOT_OK(buildInternalListener(config), creation_status);
  if (socket_type_ == Network::Socket::Type::Stream) {
    // Apply the options below only for TCP.
    buildSocketOptions(config);
    buildOriginalDstListenerFilter(config);
    buildProxyProtocolListenerFilter(config);
    open_connections_ = origin.open_connections_;
  }
}

absl::Status
ListenerImpl::buildAddresses(const envoy::config::listener::v3::Listener& config,
                             std::vector<Network::Socket::OptionsSharedPtr>& address_opts_list) {
  if (config.has_internal_listener()) {
    addresses_.emplace_back(
        std::make_shared<Network::Address::EnvoyInternalInstance>(config.name()));
    address_opts_list.emplace_back(
        Network::SocketOptionFactory::buildLiteralOptions(config.socket_options()));
    v6only_set_by_socket_options_.push_back(false);
    return absl::OkStatus();
  }
  // All the addresses should be same socket type, so get the first address's socket type is
  // enough.
  auto address_or_error = Network::Address::resolveProtoAddress(config.address());
  RETURN_IF_NOT_OK_REF(address_or_error.status());
  auto address = std::move(address_or_error.value());
  RETURN_IF_NOT_OK(checkIpv4CompatAddress(address, config.address()));
  addresses_.emplace_back(address);
  auto opts = std::make_shared<Network::Socket::Options>();
  Network::Socket::OptionsSharedPtr keepalive_opts;
  if (config.has_tcp_keepalive()) {
    keepalive_opts = Network::SocketOptionFactory::buildTcpKeepaliveOptions(
        Network::parseTcpKeepaliveConfig(config.tcp_keepalive()));
  }
  if (keepalive_opts != nullptr && !keepalive_opts->empty()) {
    addListenSocketOptions(opts, keepalive_opts);
  }
  addListenSocketOptions(
      opts, Network::SocketOptionFactory::buildLiteralOptions(config.socket_options()));
  address_opts_list.emplace_back(opts);
  v6only_set_by_socket_options_.push_back(optionsSetV6only(config.socket_options()));

  for (auto i = 0; i < config.additional_addresses_size(); i++) {
    if (socket_type_ !=
        Network::Utility::protobufAddressSocketType(config.additional_addresses(i).address())) {
      return absl::InvalidArgumentError(
          fmt::format("listener {}: has different socket type. The listener only "
                      "support same socket type for all the addresses.",
                      name_));
    }
    auto addresses_or_error =
        Network::Address::resolveProtoAddress(config.additional_addresses(i).address());
    RETURN_IF_NOT_OK_REF(addresses_or_error.status());
    auto additional_address = std::move(addresses_or_error.value());
    RETURN_IF_NOT_OK(checkIpv4CompatAddress(address, config.additional_addresses(i).address()));
    // The workers also look up a dual stack IPv6 address of a TCP listener by its IPv4 address,
    // which only `::` and the IPv4-mapped addresses have.
    if (socket_type_ == Network::Socket::Type::Stream &&
        additional_address->type() == Network::Address::Type::Ip &&
        additional_address->ip()->version() == Network::Address::IpVersion::v6) {
      RETURN_IF_NOT_OK(
          checkIpv4CompatAddress(additional_address, config.additional_addresses(i).address()));
    }
    addresses_.emplace_back(additional_address);
    auto opts = std::make_shared<Network::Socket::Options>();

    Network::Socket::OptionsSharedPtr additional_keepalive_opts;
    if (config.additional_addresses(i).has_tcp_keepalive()) {
      additional_keepalive_opts = Network::SocketOptionFactory::buildTcpKeepaliveOptions(
          Network::parseTcpKeepaliveConfig(config.additional_addresses(i).tcp_keepalive()));
    } else {
      additional_keepalive_opts = keepalive_opts;
    }
    if (additional_keepalive_opts != nullptr && !additional_keepalive_opts->empty()) {
      addListenSocketOptions(opts, additional_keepalive_opts);
    }

    const auto& socket_options =
        config.additional_addresses(i).has_socket_options()
            ? config.additional_addresses(i).socket_options().socket_options()
            : config.socket_options();
    addListenSocketOptions(opts, Network::SocketOptionFactory::buildLiteralOptions(socket_options));
    address_opts_list.emplace_back(opts);
    v6only_set_by_socket_options_.push_back(optionsSetV6only(socket_options));
  }
  return absl::OkStatus();
}

absl::Status
ListenerImpl::checkIpv4CompatAddress(const Network::Address::InstanceConstSharedPtr& address,
                                     const envoy::config::core::v3::Address& proto_address) {
  if ((address->type() == Network::Address::Type::Ip &&
       proto_address.socket_address().ipv4_compat()) &&
      (address->ip()->version() != Network::Address::IpVersion::v6 ||
       (!address->ip()->isAnyAddress() &&
        address->ip()->ipv6()->v4CompatibleAddress() == nullptr))) {
    return absl::InvalidArgumentError(fmt::format(
        "Only IPv6 address '::' or valid IPv4-mapped IPv6 address can set ipv4_compat: {}",
        address->asStringView()));
  }
  return absl::OkStatus();
}

absl::Status ListenerImpl::validateConfig() {
  if (mptcp_enabled_) {
    if (socket_type_ != Network::Socket::Type::Stream) {
      return absl::InvalidArgumentError(
          fmt::format("listener {}: enable_mptcp can only be used with TCP listeners", name_));
    }
    for (auto& address : addresses_) {
      if (address->type() != Network::Address::Type::Ip) {
        return absl::InvalidArgumentError(
            fmt::format("listener {}: enable_mptcp can only be used with IP addresses", name_));
      }
    }
    if (!Api::OsSysCallsSingleton::get().supportsMptcp()) {
      return absl::InvalidArgumentError(fmt::format(
          "listener {}: enable_mptcp is set but MPTCP is not supported by the operating system",
          name_));
    }
  }
  // UDP listeners always carry socket options (e.g. packet info), but with bind_to_port
  // disabled no socket is created to apply them to, which previously crashed at startup.
  if (!bind_to_port_ && socket_type_ == Network::Socket::Type::Datagram) {
    return absl::InvalidArgumentError(
        fmt::format("listener {}: bind_to_port: false is not supported for UDP listeners", name_));
  }
  return absl::OkStatus();
}

void ListenerImpl::buildAccessLog(const envoy::config::listener::v3::Listener& config) {
  for (const auto& access_log : config.access_log()) {
    AccessLog::InstanceSharedPtr current_access_log =
        AccessLog::AccessLogFactory::fromProto(access_log, *listener_factory_context_);
    access_logs_.push_back(current_access_log);
  }
}

absl::Status
ListenerImpl::buildInternalListener(const envoy::config::listener::v3::Listener& config) {
  if (config.has_internal_listener()) {
    if (config.has_address() || !config.additional_addresses().empty()) {
      return absl::InvalidArgumentError(
          fmt::format("error adding listener '{}': address should not be used "
                      "when an internal listener config is provided",
                      name_));
    }
    if ((config.has_connection_balance_config() &&
         config.connection_balance_config().has_exact_balance()) ||
        config.enable_mptcp() ||
        config.has_enable_reuse_port() // internal listener doesn't use physical l4 port.
        || (config.has_freebind() && config.freebind().value()) || config.has_tcp_backlog_size() ||
        config.has_tcp_fast_open_queue_length() ||
        (config.has_transparent() && config.transparent().value())) {
      return absl::InvalidArgumentError(fmt::format(
          "error adding listener named '{}': has unsupported tcp listener feature", name_));
    }
    if (!config.socket_options().empty()) {
      return absl::InvalidArgumentError(
          fmt::format("error adding listener named '{}': does not support socket option", name_));
    }
    std::shared_ptr<Network::InternalListenerRegistry> internal_listener_registry =
        parent_.server_.singletonManager().getTyped<Network::InternalListenerRegistry>(
            "internal_listener_registry_singleton");
    if (internal_listener_registry == nullptr) {
      // The internal listener registry may be uninitialized when in Validate mode.
      // Hence we check the configuration directly to ensure the bootstrap extension
      // InternalListener is present.
      if (absl::c_none_of(
              listener_factory_context_->serverFactoryContext().bootstrap().bootstrap_extensions(),
              [=](const auto& extension) {
                return extension.typed_config().type_url() ==
                       "type.googleapis.com/"
                       "envoy.extensions.bootstrap.internal_listener.v3.InternalListener";
              })) {
        return absl::InvalidArgumentError(fmt::format(
            "error adding listener named '{}': InternalListener bootstrap extension is mandatory",
            name_));
      }
      internal_listener_config_ = nullptr;
    } else {
      internal_listener_config_ =
          std::make_unique<InternalListenerConfigImpl>(*internal_listener_registry);
    }
  } else if (config.address().has_envoy_internal_address() ||
             std::any_of(config.additional_addresses().begin(), config.additional_addresses().end(),
                         [](const envoy::config::listener::v3::AdditionalAddress& proto_address) {
                           return proto_address.address().has_envoy_internal_address();
                         })) {
    return absl::InvalidArgumentError(
        fmt::format("error adding listener named '{}': use internal_listener "
                    "field instead of address for internal listeners",
                    name_));
  }
  return absl::OkStatus();
}

bool ListenerImpl::buildUdpListenerWorkerRouter(const Network::Address::Instance& address,
                                                uint32_t concurrency) {
  if (socket_type_ != Network::Socket::Type::Datagram) {
    return false;
  }
  auto iter = udp_listener_config_->listener_worker_routers_.find(address.asString());
  if (iter != udp_listener_config_->listener_worker_routers_.end()) {
    return false;
  }
  udp_listener_config_->listener_worker_routers_.emplace(
      address.asString(), std::make_unique<Network::UdpListenerWorkerRouterImpl>(concurrency));
  return true;
}

absl::Status
ListenerImpl::buildUdpListenerFactory(const envoy::config::listener::v3::Listener& config,
                                      uint32_t concurrency) {
  if (socket_type_ != Network::Socket::Type::Datagram) {
    return absl::OkStatus();
  }
  if (!reuse_port_ && concurrency > 1) {
    return absl::InvalidArgumentError(
        "Listening on UDP when concurrency is > 1 without the SO_REUSEPORT "
        "socket option results in "
        "unstable packet proxying. Configure the reuse_port listener option or "
        "set concurrency = 1.");
  }

  udp_listener_config_ = std::make_shared<UdpListenerConfigImpl>(
      config.udp_listener_config(), parent_.server_.serverFactoryContext().singletonManager());
  ProtobufTypes::MessagePtr udp_packet_packet_writer_config;
  if (config.udp_listener_config().has_udp_packet_packet_writer_config()) {
    // When `udp_packet_packet_writer_config` specifies a QUIC-specific packet writer factory
    // (implementing Quic::QuicPacketWriterFactoryFactory),
    // getFactory<Network::UdpPacketWriterFactoryFactory>() returns nullptr. Thus, a null check is
    // necessary here.
    auto* factory_factory = Config::Utility::getFactory<Network::UdpPacketWriterFactoryFactory>(
        config.udp_listener_config().udp_packet_packet_writer_config());
    if (factory_factory != nullptr) {
      udp_listener_config_->writer_factory_ = factory_factory->createUdpPacketWriterFactory(
          config.udp_listener_config().udp_packet_packet_writer_config(),
          *listener_factory_context_);
    }
  }
  if (config.udp_listener_config().has_quic_options()) {
#ifdef ENVOY_ENABLE_QUIC
    if (config.has_connection_balance_config()) {
      return absl::InvalidArgumentError(
          "connection_balance_config is configured for QUIC listener which "
          "doesn't work with connection balancer.");
    }
    absl::Status creation_status = absl::OkStatus();
    auto cert_compression =
        Quic::ActiveQuicListenerFactory::certCompressionForListener(config, validation_visitor_);
    RETURN_IF_NOT_OK_REF(cert_compression.status());
    auto quic_listener_factory = std::make_unique<Quic::ActiveQuicListenerFactory>(
        config.udp_listener_config().quic_options(), concurrency, quic_stat_names_,
        validation_visitor_, *listener_factory_context_, *cert_compression, creation_status);
    RETURN_IF_NOT_OK(creation_status);
    udp_listener_config_->listener_factory_ = std::move(quic_listener_factory);

    if (config.udp_listener_config().has_udp_packet_packet_writer_config()) {
      auto* quic_packet_writer_factory_factory =
          Config::Utility::getFactory<Quic::QuicPacketWriterFactoryFactory>(
              config.udp_listener_config().udp_packet_packet_writer_config());
      if (quic_packet_writer_factory_factory != nullptr) {
        udp_listener_config_->quic_writer_factory_ =
            quic_packet_writer_factory_factory->createQuicPacketWriterFactory(
                config.udp_listener_config().udp_packet_packet_writer_config(),
                *listener_factory_context_);
      }
    }
#if UDP_GSO_BATCH_WRITER_COMPILETIME_SUPPORT
    // TODO(mattklein123): We should be able to use GSO without QUICHE/QUIC. Right now this causes
    // non-QUIC integration tests to fail, which I haven't investigated yet. Additionally, from
    // looking at the GSO code there are substantial copying inefficiency so I don't think it's
    // wise to enable to globally for now. I will circle back and fix both of the above with
    // a non-QUICHE GSO implementation.
    if (udp_listener_config_->writer_factory_ == nullptr &&
        Api::OsSysCallsSingleton::get().supportsUdpGso()) {
      udp_listener_config_->writer_factory_ = std::make_unique<Quic::UdpGsoBatchWriterFactory>();
    }
#endif
#else
    return absl::InvalidArgumentError("QUIC is configured but not enabled in the build.");
#endif
  } else {
    udp_listener_config_->listener_factory_ =
        std::make_unique<Server::ActiveRawUdpListenerFactory>(concurrency);
  }
  if (udp_listener_config_->writer_factory_ == nullptr) {
    udp_listener_config_->writer_factory_ = std::make_unique<Network::UdpDefaultWriterFactory>();
  }
  return absl::OkStatus();
}

void ListenerImpl::buildListenSocketOptions(
    const envoy::config::listener::v3::Listener& config,
    std::vector<Network::Socket::OptionsSharedPtr>& address_opts_list) {
  listen_socket_options_list_.insert(listen_socket_options_list_.begin(), addresses_.size(),
                                     nullptr);
  for (std::vector<std::reference_wrapper<
           const Protobuf::RepeatedPtrField<envoy::config::core::v3::SocketOption>&>>::size_type i =
           0;
       i < address_opts_list.size(); i++) {
    // The process-wide `signal()` handling may fail to handle SIGPIPE if overridden
    // in the process (i.e., on a mobile client). Some OSes support handling it at the socket layer:
    if (ENVOY_SOCKET_SO_NOSIGPIPE.hasValue()) {
      addListenSocketOptions(listen_socket_options_list_[i],
                             Network::SocketOptionFactory::buildSocketNoSigpipeOptions());
    }
    if (PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, transparent, false)) {
      addListenSocketOptions(listen_socket_options_list_[i],
                             Network::SocketOptionFactory::buildIpTransparentOptions());
    }
    if (PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, freebind, false)) {
      addListenSocketOptions(listen_socket_options_list_[i],
                             Network::SocketOptionFactory::buildIpFreebindOptions());
    }
    if (reuse_port_) {
      addListenSocketOptions(listen_socket_options_list_[i],
                             Network::SocketOptionFactory::buildReusePortOptions());
      if (reusePortBpfCpuSteeringEnabled(config)) {
        addListenSocketOptions(listen_socket_options_list_[i],
                               Network::SocketOptionFactory::buildReusePortBpfCpuSteeringOptions(
                                   parent_.workerCpus()));
      }
    }
    if (!address_opts_list[i]->empty()) {
      addListenSocketOptions(listen_socket_options_list_[i], address_opts_list[i]);
    }
    if (socket_type_ == Network::Socket::Type::Datagram) {
      // Needed for recvmsg to return destination address in IP header.
      addListenSocketOptions(listen_socket_options_list_[i],
                             Network::SocketOptionFactory::buildIpPacketInfoOptions());
      // Needed to return receive buffer overflown indicator.
      addListenSocketOptions(listen_socket_options_list_[i],
                             Network::SocketOptionFactory::buildRxQueueOverFlowOptions());
      if (Api::OsSysCallsSingleton::get().supportsUdpGro()) {
        const bool prefer_gro = PROTOBUF_GET_WRAPPED_OR_DEFAULT(
            config.udp_listener_config().downstream_socket_config(), prefer_gro, false);
        addListenSocketOptions(listen_socket_options_list_[i],
                               Network::SocketOptionFactory::buildUdpGroOptions(prefer_gro));
      }
      if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.udp_set_do_not_fragment")) {
        addListenSocketOptions(
            listen_socket_options_list_[i],
            Network::SocketOptionFactory::buildDoNotFragmentOptions(
                /*mapped_v6*/ addresses_[i]->ip()->version() == Network::Address::IpVersion::v6 &&
                !addresses_[i]->ip()->ipv6()->v6only()));
      }

      // Additional factory specific options.
      ASSERT(udp_listener_config_->listener_factory_ != nullptr,
             "buildUdpListenerFactory() must run first");
      addListenSocketOptions(listen_socket_options_list_[i],
                             udp_listener_config_->listener_factory_->socketOptions());
    }
  }
}

absl::Status
ListenerImpl::createListenerFilterFactories(const envoy::config::listener::v3::Listener& config) {
  if (!config.listener_filters().empty()) {
    switch (socket_type_) {
    case Network::Socket::Type::Datagram: {
      if (udp_listener_config_->listener_factory_->isTransportConnectionless()) {
        auto udp_listener_filter_factory_or_error =
            parent_.factory_->createUdpListenerFilterFactoryList(config.listener_filters(),
                                                                 *listener_factory_context_);
        RETURN_IF_NOT_OK_REF(udp_listener_filter_factory_or_error.status());
        udp_listener_filter_factories_ = std::move(*udp_listener_filter_factory_or_error);
      } else {
        absl::StatusOr<Filter::QuicListenerFilterFactoriesList>
            quic_listener_filter_factory_or_error =
                parent_.factory_->createQuicListenerFilterFactoryList(config.listener_filters(),
                                                                      *listener_factory_context_);
        RETURN_IF_NOT_OK_REF(quic_listener_filter_factory_or_error.status());
        // This is a QUIC listener.
        quic_listener_filter_factories_ = std::move(*quic_listener_filter_factory_or_error);
      }
      break;
    }
    case Network::Socket::Type::Stream:
      auto listener_filter_factory_or_error = parent_.factory_->createListenerFilterFactoryList(
          config.listener_filters(), *listener_factory_context_);
      RETURN_IF_NOT_OK_REF(listener_filter_factory_or_error.status());
      listener_filter_factories_ = std::move(*listener_filter_factory_or_error);
      break;
    }
  }
  return absl::OkStatus();
}

absl::Status
ListenerImpl::validateFilterChains(const envoy::config::listener::v3::Listener& config) {
  if (config.filter_chains().empty() && !config.has_default_filter_chain() &&
      !config.has_fcds_config() &&
      (socket_type_ == Network::Socket::Type::Stream ||
       !udp_listener_config_->listener_factory_->isTransportConnectionless())) {
    // If we got here, this is a tcp listener or connection-oriented udp listener, so ensure there
    // is a filter chain specified
    return absl::InvalidArgumentError(
        fmt::format("error adding listener '{}': no filter chains specified",
                    absl::StrJoin(addresses_, ",", Network::AddressStrFormatter())));
  } else if (udp_listener_config_ != nullptr &&
             !udp_listener_config_->listener_factory_->isTransportConnectionless()) {
    // Early fail if any filter chain doesn't have transport socket configured.
    if (anyFilterChain(config, [](const auto& filter_chain) {
          return !filter_chain.has_transport_socket();
        })) {
      return absl::InvalidArgumentError(
          fmt::format("error adding listener '{}': no transport socket "
                      "specified for connection oriented UDP listener",
                      absl::StrJoin(addresses_, ",", Network::AddressStrFormatter())));
    }
  } else if ((!config.filter_chains().empty() || config.has_default_filter_chain()) &&
             udp_listener_config_ != nullptr &&
             udp_listener_config_->listener_factory_->isTransportConnectionless()) {

    return absl::InvalidArgumentError(
        fmt::format("error adding listener '{}': {} filter chain(s) specified for "
                    "connection-less UDP listener.",
                    absl::StrJoin(addresses_, ",", Network::AddressStrFormatter()),
                    config.filter_chains_size()));
  }
  return absl::OkStatus();
}

absl::Status ListenerImpl::buildFilterChains(const envoy::config::listener::v3::Listener& config) {
  transport_factory_context_->setInitManager(*dynamic_init_manager_);
  // The only connection oriented UDP transport protocol right now is QUIC.
  const bool is_quic = udpListenerConfig().has_value() &&
                       !udpListenerConfig()->listenerFactory().isTransportConnectionless();
  ListenerFilterChainFactoryBuilder builder(is_quic, validation_visitor_, *parent_.factory_,
                                            *transport_factory_context_);
  return filter_chain_manager_->addFilterChains(
      config.has_filter_chain_matcher() ? &config.filter_chain_matcher() : nullptr,
      config.filter_chains(),
      config.has_default_filter_chain() ? &config.default_filter_chain() : nullptr, builder,
      *filter_chain_manager_, maybeCreateFilterChainManager(config),
      config.fcds_config().config_source(), *this);
}

bool ListenerImpl::reusePortBpfCpuSteeringEnabled(
    const envoy::config::listener::v3::Listener& config) const {
  // Steering maps each receiving CPU to the worker pinned to it. The listener manager tracks the
  // global prerequisites (worker CPU affinity and kernel support) once for all workers. The mapping
  // is fixed at startup, so a listener added later via LDS can steer too.
  return socket_type_ == Network::Socket::Type::Stream && reuse_port_ &&
         config.has_connection_balance_config() &&
         config.connection_balance_config().balance_type_case() ==
             envoy::config::listener::v3::Listener_ConnectionBalanceConfig::kCpuLocalityBalance &&
         parent_.reusePortBpfCpuSteeringSupported();
}

absl::Status
ListenerImpl::buildConnectionBalancer(const envoy::config::listener::v3::Listener& config,
                                      const Network::Address::Instance& address) {
  auto iter = connection_balancers_.find(address.asString());
  if (iter == connection_balancers_.end() && socket_type_ == Network::Socket::Type::Stream) {
#ifdef WIN32
    // On Windows we use the exact connection balancer to dispatch connections
    // from worker 1 to all workers. This is a perf hit but it is the only way
    // to make all the workers do work.
    // TODO(davinci26): We can be faster here if we create a balancer implementation
    // that dispatches the connection to a random thread.
    ENVOY_LOG(warn,
              "ExactBalance was forced enabled for TCP listener '{}' because "
              "Envoy is running on Windows."
              "ExactBalance is used to load balance connections between workers on Windows.",
              config.name());
    connection_balancers_.emplace(address.asString(),
                                  std::make_shared<Network::ExactConnectionBalancerImpl>());
#else
    // Not in place listener update.
    if (config.has_connection_balance_config()) {
      switch (config.connection_balance_config().balance_type_case()) {
      case envoy::config::listener::v3::Listener_ConnectionBalanceConfig::kExactBalance:
        connection_balancers_.emplace(address.asString(),
                                      std::make_shared<Network::ExactConnectionBalancerImpl>());
        break;
      case envoy::config::listener::v3::Listener_ConnectionBalanceConfig::kExtendBalance: {
        const std::string connection_balance_library_type{TypeUtil::typeUrlToDescriptorFullName(
            config.connection_balance_config().extend_balance().typed_config().type_url())};
        auto factory =
            Envoy::Registry::FactoryRegistry<Network::ConnectionBalanceFactory>::getFactoryByType(
                connection_balance_library_type);
        if (factory == nullptr) {
          return absl::InvalidArgumentError(
              fmt::format("Didn't find a registered implementation for type: '{}'",
                          connection_balance_library_type));
        }
        connection_balancers_.emplace(
            address.asString(),
            factory->createConnectionBalancerFromProto(
                config.connection_balance_config().extend_balance(), *listener_factory_context_));
        break;
      }
      case envoy::config::listener::v3::Listener_ConnectionBalanceConfig::kCpuLocalityBalance:
        // CPU locality balancing is performed by the kernel reuse port BPF program installed as a
        // listen socket option, so no user space balancer is needed and the no-op balancer is
        // always used. When steering is not available the kernel distributes connections with its
        // default reuse port hashing instead.
        if (!reusePortBpfCpuSteeringEnabled(config)) {
          ENVOY_LOG(warn,
                    "the CPU locality connection balancer is configured for TCP listener '{}' but "
                    "reuse port BPF CPU steering is not active, so new connections are not steered "
                    "to CPU-local workers.",
                    config.name());
        }
        connection_balancers_.emplace(address.asString(),
                                      std::make_shared<Network::NopConnectionBalancerImpl>());
        break;
      case envoy::config::listener::v3::Listener_ConnectionBalanceConfig::BALANCE_TYPE_NOT_SET: {
        return absl::InvalidArgumentError("No valid balance type for connection balance");
      }
      }
    } else {
      connection_balancers_.emplace(address.asString(),
                                    std::make_shared<Network::NopConnectionBalancerImpl>());
    }
#endif
  }
  return absl::OkStatus();
}

void ListenerImpl::buildSocketOptions(const envoy::config::listener::v3::Listener& config) {
  if (config.has_tcp_fast_open_queue_length()) {
    for (std::vector<Network::Address::InstanceConstSharedPtr>::size_type i = 0;
         i < addresses_.size(); i++) {
      addListenSocketOptions(listen_socket_options_list_[i],
                             Network::SocketOptionFactory::buildTcpFastOpenOptions(
                                 config.tcp_fast_open_queue_length().value()));
    }
  }
}

void ListenerImpl::buildOriginalDstListenerFilter(
    const envoy::config::listener::v3::Listener& config) {
  // Add original dst listener filter if 'use_original_dst' flag is set.
  if (PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, use_original_dst, false)) {
    auto& factory =
        Config::Utility::getAndCheckFactoryByName<Configuration::NamedListenerFilterConfigFactory>(
            "envoy.filters.listener.original_dst");

    Network::ListenerFilterFactoryCb callback = factory.createListenerFilterFactoryFromProto(
        Envoy::Protobuf::Empty(), nullptr, *listener_factory_context_);
    auto* cfg_provider_manager = parent_.factory_->getTcpListenerConfigProviderManager();
    auto filter_config_provider = cfg_provider_manager->createStaticFilterConfigProvider(
        callback, "envoy.filters.listener.original_dst");
    listener_filter_factories_.push_back(std::move(filter_config_provider));
  }
}

void ListenerImpl::buildProxyProtocolListenerFilter(
    const envoy::config::listener::v3::Listener& config) {
  // Add proxy protocol listener filter if 'use_proxy_proto' flag is set.
  // TODO(jrajahalme): This is the last listener filter on purpose. When filter chain matching
  //                   is implemented, this needs to be run after the filter chain has been
  //                   selected.
  if (usesProxyProto(config)) {
    auto& factory =
        Config::Utility::getAndCheckFactoryByName<Configuration::NamedListenerFilterConfigFactory>(
            "envoy.filters.listener.proxy_protocol");

    Network::ListenerFilterFactoryCb callback = factory.createListenerFilterFactoryFromProto(
        envoy::extensions::filters::listener::proxy_protocol::v3::ProxyProtocol(), nullptr,
        *listener_factory_context_);
    auto* cfg_provider_manager = parent_.factory_->getTcpListenerConfigProviderManager();
    auto filter_config_provider = cfg_provider_manager->createStaticFilterConfigProvider(
        callback, "envoy.filters.listener.proxy_protocol");
    listener_filter_factories_.push_back(std::move(filter_config_provider));
  }
}

PerListenerFactoryContextImpl::PerListenerFactoryContextImpl(
    Envoy::Server::Instance& server, ProtobufMessage::ValidationVisitor& validation_visitor,
    const envoy::config::listener::v3::Listener& config_message, ListenerImpl& listener_impl,
    DrainManagerPtr drain_manager, Stats::ScopeSharedPtr scope,
    Stats::ScopeSharedPtr listener_scope)
    : listener_factory_context_base_(std::make_shared<ListenerFactoryContextBaseImpl>(
          server, validation_visitor, config_message, std::move(drain_manager), std::move(scope),
          std::move(listener_scope))),
      listener_impl_(listener_impl) {}

Network::DrainDecision& PerListenerFactoryContextImpl::drainDecision() { PANIC("not implemented"); }

Stats::Scope& PerListenerFactoryContextImpl::scope() {
  return listener_factory_context_base_->scope();
}

const Network::ListenerInfo& PerListenerFactoryContextImpl::listenerInfo() const {
  return listener_factory_context_base_->listenerInfo();
}

ProtobufMessage::ValidationVisitor& PerListenerFactoryContextImpl::messageValidationVisitor() {
  return listener_factory_context_base_->messageValidationVisitor();
}
Configuration::ServerFactoryContext& PerListenerFactoryContextImpl::serverFactoryContext() {
  return listener_factory_context_base_->serverFactoryContext();
}
envoy::config::core::v3::TrafficDirection PerListenerFactoryContextImpl::direction() const {
  return listener_factory_context_base_->listenerInfo().direction();
}
bool PerListenerFactoryContextImpl::isQuic() const {
  return listener_factory_context_base_->listenerInfo().isQuic();
}
bool PerListenerFactoryContextImpl::shouldBypassOverloadManager() const {
  return listener_factory_context_base_->listenerInfo().shouldBypassOverloadManager();
}
Stats::Scope& PerListenerFactoryContextImpl::prefixedScope() {
  return listener_factory_context_base_->listenerScope();
}
Stats::Scope& PerListenerFactoryContextImpl::listenerScope() {
  return listener_factory_context_base_->listenerScope();
}
Init::Manager& PerListenerFactoryContextImpl::initManager() { return listener_impl_.initManager(); }

bool ListenerImpl::createNetworkFilterChain(
    Network::Connection& connection, const Filter::NetworkFilterFactoriesList& filter_factories) {
  if (!Configuration::FilterChainUtility::buildFilterChain(connection, filter_factories)) {
    ENVOY_LOG(debug, "New connection accepted while missing configuration. "
                     "Close socket and stop the iteration onAccept.");
    missing_listener_config_stats_.network_extension_config_missing_.inc();
    return false;
  }

  return true;
}

bool ListenerImpl::createListenerFilterChain(Network::ListenerFilterManager& manager) {
  if (Configuration::FilterChainUtility::buildFilterChain(manager, listener_filter_factories_)) {
    return true;
  } else {
    ENVOY_LOG(debug, "New connection accepted while missing configuration. "
                     "Close socket and stop the iteration onAccept.");
    missing_listener_config_stats_.extension_config_missing_.inc();
    return false;
  }
}

void ListenerImpl::createUdpListenerFilterChain(Network::UdpListenerFilterManager& manager,
                                                Network::UdpReadFilterCallbacks& callbacks) {
  Configuration::FilterChainUtility::buildUdpFilterChain(manager, callbacks,
                                                         udp_listener_filter_factories_);
}

bool ListenerImpl::createQuicListenerFilterChain(Network::QuicListenerFilterManager& manager) {
  if (Configuration::FilterChainUtility::buildQuicFilterChain(manager,
                                                              quic_listener_filter_factories_)) {
    return true;
  }
  ENVOY_LOG(debug, "New connection accepted while missing configuration. "
                   "Close socket and stop the iteration onAccept.");
  missing_listener_config_stats_.extension_config_missing_.inc();
  return false;
}

void ListenerImpl::dumpListenerConfig(Protobuf::Any& dump) const {
  std::ignore = dump.PackFrom(config_maybe_partial_filter_chains_);
}

void ListenerImpl::debugLog(const std::string& message) {
  UNREFERENCED_PARAMETER(message);
  ENVOY_LOG(debug, "{}: name={}, original_hash={}, serialized_hash={}, tag={}, address={}", message,
            name_, maybe_stale_hash_, serialized_config_hash_, listener_tag_,
            absl::StrJoin(addresses_, ",", Network::AddressStrFormatter()));
}

void ListenerImpl::initialize() {
  last_updated_ = listener_factory_context_->serverFactoryContext().timeSource().systemTime();
  // If workers have already started, we shift from using the global init manager to using a local
  // per listener init manager. See ~ListenerImpl() for why we gate the onListenerWarmed() call
  // by resetting the watcher.
  if (workers_started_) {
    ENVOY_LOG_MISC(debug, "Initialize listener {} local-init-manager.", name_);
    // If workers_started_ is true, dynamic_init_manager_ should be initialized by listener
    // manager directly.
    dynamic_init_manager_->initialize(local_init_watcher_);
  }
}

ListenerImpl::~ListenerImpl() {
  if (!workers_started_) {
    // We need to remove the listener_init_target_ handle from parent's initManager(), to unblock
    // parent's initManager to get ready().
    listener_init_target_.ready();
  }
}

Init::Manager& ListenerImpl::initManager() { return *dynamic_init_manager_; }

absl::Status ListenerImpl::addSocketFactory(Network::ListenSocketFactoryPtr&& socket_factory) {
  RETURN_IF_NOT_OK(buildConnectionBalancer(configInternal(), *socket_factory->localAddress()));
  if (buildUdpListenerWorkerRouter(*socket_factory->localAddress(),
                                   parent_.server_.options().concurrency())) {
    parent_.server_.hotRestart().registerUdpForwardingListener(socket_factory->localAddress(),
                                                               udp_listener_config_);
  }
  socket_factories_.emplace_back(std::move(socket_factory));
  return absl::OkStatus();
}

ListenerImpl::InPlaceUpdate
ListenerImpl::supportUpdateFilterChain(const envoy::config::listener::v3::Listener& new_config,
                                       bool worker_started) {
  // The in place update needs the active listener in worker thread. worker_started guarantees the
  // existence of that active listener.
  if (!worker_started) {
    return InPlaceUpdate::None;
  }

  // Without `filter_chains`, only a TCP listener with `fcds_config` takes the in place update,
  // since an active raw UDP listener cannot update its config. The runtime guard of the in place
  // address updates also covers it.
  if (new_config.filter_chains_size() == 0 &&
      (!new_config.has_fcds_config() || socket_type_ != Network::Socket::Type::Stream ||
       !Runtime::runtimeFeatureEnabled(
           "envoy.reloadable_features.listener_in_place_address_update"))) {
    return InPlaceUpdate::None;
  }

  // See buildProxyProtocolListenerFilter().
  if (usesProxyProto(configInternal()) ^ usesProxyProto(new_config)) {
    return InPlaceUpdate::None;
  }

#ifdef ENVOY_ENABLE_QUIC
  // In place updates keep the QUIC listener's SSL_CTX, where certificate compression is set.
  if (new_config.udp_listener_config().has_quic_options()) {
    const auto* quic_listener_factory = udp_listener_config_ == nullptr
                                            ? nullptr
                                            : dynamic_cast<const Quic::ActiveQuicListenerFactory*>(
                                                  udp_listener_config_->listener_factory_.get());
    const auto new_compression = Quic::ActiveQuicListenerFactory::certCompressionForListener(
        new_config, validation_visitor_);
    if (quic_listener_factory == nullptr || !new_compression.ok() ||
        quic_listener_factory->certCompression() != *new_compression) {
      return InPlaceUpdate::None;
    }
  }
#endif
  if (ListenerMessageUtil::filterChainOnlyChange(configInternal(), new_config)) {
    // We need to calculate the reuse port's default value then ensure whether it is changed or not.
    // Since reuse port's default value isn't the YAML bool field default value. When
    // `enable_reuse_port` is specified, `ListenerMessageUtil::filterChainOnlyChange` use the YAML
    // default value to do the comparison.
    return reuse_port_ == getReusePortOrDefault(parent_.server_, new_config, socket_type_)
               ? InPlaceUpdate::FilterChains
               : InPlaceUpdate::None;
  }

  return supportUpdateAddresses(new_config) ? InPlaceUpdate::FilterChainsAndAddresses
                                            : InPlaceUpdate::None;
}

bool ListenerImpl::supportUpdateAddresses(
    const envoy::config::listener::v3::Listener& new_config) const {
  const envoy::config::listener::v3::Listener& config = configInternal();
  // The workers drop the connections balanced to them on an address that they stopped.
#ifdef WIN32
  // Windows balances the connections of every address in buildConnectionBalancer().
  const bool balances_connections = true;
#else
  const bool balances_connections = config.has_connection_balance_config();
#endif
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.listener_in_place_address_update") ||
      // The connections of the removed addresses are drained by their drain notification.
      !Runtime::runtimeFeatureEnabled("envoy.reloadable_features.use_connection_event_drain") ||
      socket_type_ != Network::Socket::Type::Stream || balances_connections ||
      // The kept addresses keep their sockets and worker listeners, which must match the config.
      has_unapplied_config_change_ ||
      // A fast path for the full updates that keep the addresses, which
      // filterChainAndAddressOnlyChange() also rejects.
      ListenerMessageUtil::addressesEqual(config, new_config) ||
      listenerStatsScope(config) != listenerStatsScope(new_config) ||
      !ListenerMessageUtil::filterChainAndAddressOnlyChange(config, new_config)) {
    return false;
  }

  // The workers find their sockets and listeners by address, so the addresses must be distinct,
  // have a fixed port and equal the local address of a socket factory, which a custom resolver does
  // not guarantee.
  const int num_addresses = config.additional_addresses_size() + 1;
  std::vector<Network::Address::InstanceConstSharedPtr> addresses;
  for (int i = 0; i < num_addresses; i++) {
    auto address = fixedPortAddress(addressAt(config, i));
    if (address == nullptr || containsAddress(addresses, *address) ||
        listenSocketFactory(*address) == nullptr) {
      return false;
    }
    addresses.push_back(std::move(address));
  }
  std::vector<Network::Address::InstanceConstSharedPtr> new_addresses;
  for (int i = 0; i <= new_config.additional_addresses_size(); i++) {
    const envoy::config::core::v3::Address& proto_address = addressAt(new_config, i);
    auto address = fixedPortAddress(proto_address);
    if (address == nullptr ||
        Network::Utility::protobufAddressSocketType(proto_address) != socket_type_ ||
        containsAddress(new_addresses, *address)) {
      return false;
    }
    // A kept address keeps its socket, so it must keep its configuration.
    for (int j = 0; j < num_addresses; j++) {
      if (*addresses[j] == *address &&
          !Protobuf::util::MessageDifferencer::Equals(addressConfig(config, j),
                                                      addressConfig(new_config, i))) {
        return false;
      }
    }
    new_addresses.push_back(std::move(address));
  }
  // See the reuse port check of supportUpdateFilterChain().
  return reuse_port_ == getReusePortOrDefault(parent_.server_, new_config, socket_type_);
}

Network::ListenSocketFactory* ListenerImpl::reusableSocketFactory(const ListenerImpl& listener,
                                                                  uint32_t address_index) const {
  const Network::Address::Instance& address = *addresses_[address_index];
  Network::ListenSocketFactory* socket_factory = listener.listenSocketFactory(address);
  if (socket_factory == nullptr || !socket_factory->getListenSocket(0)->isOpen()) {
    return nullptr;
  }
  // An address update keeps the fields other than the filter chains and the addresses, and follows
  // no filter chain only update that changed them, so the earlier versions of the listener set the
  // same socket options of the listener.
  const envoy::config::listener::v3::Listener& config = listener.configInternal();
  for (int i = 0; i <= config.additional_addresses_size(); i++) {
    auto other_address = fixedPortAddress(addressAt(config, i));
    if (other_address != nullptr && *other_address == address &&
        Protobuf::util::MessageDifferencer::Equals(
            addressConfig(config, i), addressConfig(configInternal(), address_index))) {
      return socket_factory;
    }
  }
  return nullptr;
}

Network::ListenSocketFactory*
ListenerImpl::listenSocketFactory(const Network::Address::Instance& address) const {
  auto iter = std::find_if(socket_factories_.begin(), socket_factories_.end(),
                           [&address](const Network::ListenSocketFactoryPtr& socket_factory) {
                             return *socket_factory->localAddress() == address;
                           });
  return iter == socket_factories_.end() ? nullptr : iter->get();
}

absl::StatusOr<ListenerImplPtr> ListenerImpl::newListenerWithFilterChain(
    const envoy::config::listener::v3::Listener& config, const std::string& version_info,
    bool workers_started, uint64_t hash, uint64_t serialized_hash, InPlaceUpdate in_place_update) {

  absl::Status creation_status = absl::OkStatus();
  const bool in_place_address_update = in_place_update == InPlaceUpdate::FilterChainsAndAddresses;
  // Use WrapUnique since the constructor is private.
  auto ret = absl::WrapUnique(new ListenerImpl(
      *this, config, in_place_address_update ? version_info : version_info_, parent_, name_,
      added_via_api_,
      /* new new workers started state */ workers_started,
      /* use new hash */ hash, serialized_hash, in_place_address_update, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

void ListenerImpl::diffFilterChain(const ListenerImpl& another_listener,
                                   std::function<void(Network::DrainableFilterChain&)> callback) {
  for (const auto& draining_filter_chain : filter_chain_manager_->drainingFilterChains()) {
    callback(*draining_filter_chain);
  }

  // Filter chain manager maintains an optional default filter chain besides the filter chains
  // indexed by their serialized messages. The new listener of an in place update is built from
  // this one, so it holds the same default filter chain exactly when it reuses it.
  const auto& default_filter_chain = filter_chain_manager_->defaultFilterChain();
  if (default_filter_chain != nullptr &&
      default_filter_chain != another_listener.filter_chain_manager_->defaultFilterChain()) {
    callback(*default_filter_chain);
  }
}

void ListenerImpl::diffFcdsFilterChain(
    const ListenerImpl& another_listener,
    std::function<void(Network::DrainableFilterChainSharedPtr&&)> callback) const {
  absl::flat_hash_set<absl::string_view> names;
  names.reserve(another_listener.filter_chain_manager_->fcdsHandles().size());
  for (const auto& handle : another_listener.filter_chain_manager_->fcdsHandles()) {
    names.insert(handle->filterChainName());
  }
  for (const auto& handle : filter_chain_manager_->fcdsHandles()) {
    if (!names.contains(handle->filterChainName())) {
      if (auto filter_chain = handle->activeFilterChain(); filter_chain != nullptr) {
        callback(std::move(filter_chain));
      }
      // A listener that drains its connections on an update has already drained the previous
      // versions.
      if (keepsConnectionsOnFilterChainUpdate()) {
        for (auto& filter_chain : handle->retiredFilterChains()) {
          callback(std::move(filter_chain));
        }
      }
    }
  }
}

absl::flat_hash_set<const Network::FilterChain*> ListenerImpl::activeFcdsFilterChains() const {
  absl::flat_hash_set<const Network::FilterChain*> filter_chains;
  filter_chains.reserve(filter_chain_manager_->fcdsHandles().size());
  for (const auto& handle : filter_chain_manager_->fcdsHandles()) {
    if (auto filter_chain = handle->activeFilterChain(); filter_chain != nullptr) {
      filter_chains.insert(filter_chain.get());
    }
  }
  return filter_chains;
}

bool ListenerImpl::getReusePortOrDefault(Server::Instance& server,
                                         const envoy::config::listener::v3::Listener& config,
                                         Network::Socket::Type socket_type) {
  bool initial_reuse_port_value = [&server, &config]() {
    // If someone set the new field, adhere to it.
    if (config.has_enable_reuse_port()) {
      if (config.reuse_port()) {
        ENVOY_LOG(warn,
                  "both enable_reuse_port and reuse_port set on listener '{}', preferring "
                  "enable_reuse_port.",
                  config.name());
      }

      return config.enable_reuse_port().value();
    }

    // If someone set the old field to true, adhere to it.
    if (config.reuse_port()) {
      return true;
    }

    // Otherwise use the server default which depends on hot restart.
    return server.enableReusePortDefault();
  }();

#ifndef __linux__
  if (initial_reuse_port_value && socket_type == Network::Socket::Type::Stream) {
    // reuse_port is the default on Linux for TCP. On other platforms even if set it is disabled
    // and the user is warned. For UDP it's always the default even if not effective.
    ENVOY_LOG(warn,
              "reuse_port was configured for TCP listener '{}' and is being force disabled because "
              "Envoy is not running on Linux. See the documentation for more information.",
              config.name());
    initial_reuse_port_value = false;
  }
#else
  UNREFERENCED_PARAMETER(socket_type);
#endif

  return initial_reuse_port_value;
}

bool ListenerImpl::comparesV6only(const Network::Address::Instance& address) {
  // A socket that forceV6() makes never sets IPV6_V6ONLY, and the options of a socket that a socket
  // interface other than the process default makes may not follow the address either.
  return address.ip() != nullptr && address.ip()->ipv6() != nullptr &&
         address.ip()->isAnyAddress() && !Network::Address::forceV6() &&
         &address.socketInterface() == &Network::SocketInterfaceSingleton::get() &&
         Runtime::runtimeFeatureEnabled(
             "envoy.reloadable_features.listener_socket_reuse_compares_v6only");
}

std::optional<bool> ListenerImpl::socketFlag(Network::IoHandle& io_handle, int level, int optname) {
  int value = 0;
  socklen_t size = sizeof(value);
  if (SOCKET_FAILURE(io_handle.getOption(level, optname, &value, &size).return_value_)) {
    return std::nullopt;
  }
  return value != 0;
}

bool ListenerImpl::socketOptionsSetV6only(uint32_t address_index) const {
  ASSERT(address_index < v6only_set_by_socket_options_.size());
  return v6only_set_by_socket_options_[address_index];
}

bool ListenerImpl::socketsReusePort() const {
  // A socket cloned from a listener without reuse port does not have SO_REUSEPORT, and the socket
  // of a listener that does not bind has no handle.
  return std::all_of(
      socket_factories_.begin(), socket_factories_.end(),
      [](const Network::ListenSocketFactoryPtr& socket_factory) {
        const Network::SocketSharedPtr socket = socket_factory->getListenSocket(0);
        return socket->isOpen() &&
               socketFlag(socket->ioHandle(), SOL_SOCKET, SO_REUSEPORT).value_or(false);
      });
}

bool ListenerImpl::hasCompatibleAddress(const ListenerImpl& other) const {
  // First, check if the listener has the same socket type and the same number of addresses.
  if (socket_type_ != other.socket_type_ || addresses_.size() != other.addresses().size()) {
    return false;
  }

  // Second, check if the listener has the same addresses (including network namespaces if Linux).
  // The listener support listening on the zero port address for test. Multiple zero
  // port addresses are also supported. For comparing two listeners with multiple
  // zero port addresses, only need to ensure there are the same number of zero
  // port addresses. So create a copy of other's addresses here, remove it for any
  // finding to avoid matching same zero port address to the same one.
  //
  // A bound socket keeps its IPV6_V6ONLY mode, so an address of the other mode needs a new socket.
  // It binds beside the old one only when both set SO_REUSEPORT, so otherwise the listener keeps
  // the old socket, and cloneSocketFactoryFrom() warns. The modes compared are those of the
  // configs, so a socket kept with another mode stays until the address gets new sockets. A
  // listener that does not bind holds no socket, and one that holds no socket yet opens them with
  // the reuse port of its config.
  const bool compares_modes = bindToPort() && reuse_port_ && other.reuse_port_;
  auto other_addresses = other.addresses();
  for (uint32_t i = 0; i < addresses_.size(); i++) {
    const Network::Address::InstanceConstSharedPtr& addr = addresses_[i];
    // Equal socket options, which the third check requires in address order, set the same mode on
    // both sockets.
    const bool compares_address_modes = compares_modes && !socketOptionsSetV6only(i);
    auto iter = std::find_if(other_addresses.begin(), other_addresses.end(),
                             [this, &other, compares_address_modes,
                              &addr](const Network::Address::InstanceConstSharedPtr& other_addr) {
                               return *addr == *other_addr &&
                                      !(compares_address_modes &&
                                        socketModesDiffer(socket_type_, *addr, *other_addr) &&
                                        socketsReusePort() && other.socketsReusePort());
                             });
    if (iter == other_addresses.end()) {
      return false;
    }
    other_addresses.erase(iter);
  }

  // Third, check if the listener has the same socket options.
  return ListenerMessageUtil::socketOptionsEqual(configInternal(), other.configInternal());
}

bool ListenerImpl::hasDuplicatedAddress(const ListenerImpl& other) const {
  if (socket_type_ != other.socket_type_) {
    return false;
  }
  // For listeners that do not bind or listeners that do not bind to port 0 we must check to make
  // sure we are not duplicating the address in the same network namespace. This avoids ambiguity
  // about which non-binding listener is used or even worse for the binding to port != 0 and reuse
  // port case multiple different listeners receiving connections destined for the same port.
  for (auto& other_addr : other.addresses()) {
    if (other_addr->ip() == nullptr ||
        (other_addr->ip() != nullptr && (other_addr->ip()->port() != 0 || !bindToPort()))) {
      if (find_if(addresses_.begin(), addresses_.end(),
                  [&other_addr](const Network::Address::InstanceConstSharedPtr& addr) {
                    const bool same_netns =
                        addr->networkNamespace() == other_addr->networkNamespace();
                    return same_netns && *other_addr == *addr;
                  }) != addresses_.end()) {
        return true;
      }
    }
  }
  return false;
}

void ListenerImpl::registerInitTargetIfWorkersNotStarted() {
  if (!workers_started_) {
    parent_.server_.initManager().add(listener_init_target_);
  }
}

absl::Status ListenerImpl::cloneSocketFactoryFrom(const ListenerImpl& other) {
  has_unapplied_config_change_ = has_unapplied_config_change_ || other.has_unapplied_config_change_;
  for (auto& socket_factory : other.getSocketFactories()) {
    // Clone the existing socket factory but override tcp_backlog_size with the new listener's
    // configured value. Prior to clone() taking tcp_backlog_size as a parameter, the plain
    // copy constructor carried over the old factory's backlog, causing doFinalPreWorkerInit()
    // to call listen() with the stale value even when xDS updates the backlog. On Linux,
    // listen() on an already-listening socket updates the accept queue depth, so passing the
    // correct value here is sufficient to apply the change.
    //
    // tcp_backlog_size is the only listener option that requires this treatment: it is the only
    // option that both (a) is absent from socketOptionsEqual() — so a change does not trigger new
    // socket creation — and (b) can be re-applied to an already-listening socket via a second
    // listen() call. All other mutable options (transparent, freebind, tcp_keepalive,
    // socket_options, tcp_fast_open_queue_length) are already covered by socketOptionsEqual() and
    // cause a full socket drain/recreate when changed.
    RETURN_IF_NOT_OK(addSocketFactory(socket_factory->clone(tcp_backlog_size_)));
  }
  // hasCompatibleAddress() keeps a socket of another IPV6_V6ONLY mode unless both sockets use reuse
  // port. The mode is read from the cloned socket, which an earlier listener or the hot restart
  // parent bound.
  if (bindToPort() && socket_type_ == Network::Socket::Type::Stream) {
    for (uint32_t i = 0; i < addresses_.size(); i++) {
      const Network::Address::InstanceConstSharedPtr& address = addresses_[i];
      Network::ListenSocketFactory* socket_factory = other.listenSocketFactory(*address);
      // A listener that did not bind, which an update to bind_to_port clones, has no handle.
      if (socket_factory == nullptr || !comparesV6only(*address) || socketOptionsSetV6only(i) ||
          !socket_factory->getListenSocket(0)->isOpen()) {
        continue;
      }
      const std::optional<bool> v6only =
          socketFlag(socket_factory->getListenSocket(0)->ioHandle(), IPPROTO_IPV6, IPV6_V6ONLY);
      if (v6only.has_value() && *v6only != address->ip()->ipv6()->v6only()) {
        ENVOY_LOG(warn,
                  "listener '{}' keeps the socket for address {}, whose IPV6_V6ONLY mode differs "
                  "from the ipv4_compat of the listener, until the address gets new sockets",
                  name_, address->asStringView());
      }
    }
  }
  return absl::OkStatus();
}

void ListenerImpl::closeAllSockets() {
  for (auto& socket_factory : socket_factories_) {
    socket_factory->closeAllSockets();
  }
}

bool ListenerMessageUtil::socketOptionsEqual(const envoy::config::listener::v3::Listener& lhs,
                                             const envoy::config::listener::v3::Listener& rhs) {
  if ((PROTOBUF_GET_WRAPPED_OR_DEFAULT(lhs, transparent, false) !=
       PROTOBUF_GET_WRAPPED_OR_DEFAULT(rhs, transparent, false)) ||
      (PROTOBUF_GET_WRAPPED_OR_DEFAULT(lhs, freebind, false) !=
       PROTOBUF_GET_WRAPPED_OR_DEFAULT(rhs, freebind, false)) ||
      (PROTOBUF_GET_WRAPPED_OR_DEFAULT(lhs, tcp_fast_open_queue_length, 0) !=
       PROTOBUF_GET_WRAPPED_OR_DEFAULT(rhs, tcp_fast_open_queue_length, 0)) ||
      (PROTOBUF_GET_WRAPPED_OR_DEFAULT(lhs.udp_listener_config().downstream_socket_config(),
                                       prefer_gro, false) !=
       PROTOBUF_GET_WRAPPED_OR_DEFAULT(rhs.udp_listener_config().downstream_socket_config(),
                                       prefer_gro, false))) {
    return false;
  }

  bool is_equal =
      std::equal(lhs.socket_options().begin(), lhs.socket_options().end(),
                 rhs.socket_options().begin(), rhs.socket_options().end(),
                 [](const ::envoy::config::core::v3::SocketOption& option,
                    const ::envoy::config::core::v3::SocketOption& other_option) {
                   return Protobuf::util::MessageDifferencer::Equals(option, other_option);
                 });
  if (!is_equal) {
    return false;
  }

  if (lhs.has_tcp_keepalive() != rhs.has_tcp_keepalive()) {
    return false;
  }

  if (lhs.has_tcp_keepalive() &&
      !Protobuf::util::MessageDifferencer::Equals(lhs.tcp_keepalive(), rhs.tcp_keepalive())) {
    return false;
  }

  if (lhs.additional_addresses_size() != rhs.additional_addresses_size()) {
    return false;
  }
  // Assume people won't change the order of additional addresses.
  for (auto i = 0; i < lhs.additional_addresses_size(); i++) {
    auto& lhs_addr = lhs.additional_addresses(i);
    auto& rhs_addr = rhs.additional_addresses(i);
    if (lhs_addr.has_socket_options() != rhs_addr.has_socket_options()) {
      return false;
    }
    if (lhs_addr.has_tcp_keepalive() != rhs_addr.has_tcp_keepalive()) {
      return false;
    }

    if (lhs_addr.has_socket_options()) {
      is_equal =
          std::equal(lhs_addr.socket_options().socket_options().begin(),
                     lhs_addr.socket_options().socket_options().end(),
                     rhs_addr.socket_options().socket_options().begin(),
                     rhs_addr.socket_options().socket_options().end(),
                     [](const ::envoy::config::core::v3::SocketOption& option,
                        const ::envoy::config::core::v3::SocketOption& other_option) {
                       return Protobuf::util::MessageDifferencer::Equals(option, other_option);
                     });
      if (!is_equal) {
        return false;
      }
    }

    if (lhs_addr.has_tcp_keepalive() && !Protobuf::util::MessageDifferencer::Equals(
                                            lhs_addr.tcp_keepalive(), rhs_addr.tcp_keepalive())) {
      return false;
    }
  }

  return true;
}

namespace {
enum class ComparedListenerFields { AllButFilterChains, AllButFilterChainsAndAddresses, Addresses };

bool listenerFieldsMatch(const envoy::config::listener::v3::Listener& lhs,
                         const envoy::config::listener::v3::Listener& rhs,
                         ComparedListenerFields compared_fields) {
#if defined(ENVOY_ENABLE_FULL_PROTOS)
  const Protobuf::Descriptor* descriptor = envoy::config::listener::v3::Listener::GetDescriptor();
  Protobuf::util::MessageDifferencer differencer;
  // The in place address update keeps the sockets and the worker listeners of the kept addresses,
  // so it compares the other fields exactly. An unset field can configure them differently from
  // the field set to zero or to an empty message, and so can another order of the socket options.
  if (compared_fields != ComparedListenerFields::AllButFilterChainsAndAddresses) {
    differencer.set_message_field_comparison(Protobuf::util::MessageDifferencer::EQUIVALENT);
    differencer.set_repeated_field_comparison(Protobuf::util::MessageDifferencer::AS_SET);
  }
  if (compared_fields == ComparedListenerFields::Addresses) {
    const std::vector<const Protobuf::FieldDescriptor*> address_fields = {
        descriptor->FindFieldByName("address"),
        descriptor->FindFieldByName("additional_addresses")};
    return differencer.CompareWithFields(lhs, rhs, address_fields, address_fields);
  }
  differencer.IgnoreField(descriptor->FindFieldByName("filter_chains"));
  differencer.IgnoreField(descriptor->FindFieldByName("default_filter_chain"));
  differencer.IgnoreField(descriptor->FindFieldByName("filter_chain_matcher"));
  if (compared_fields == ComparedListenerFields::AllButFilterChainsAndAddresses) {
    differencer.IgnoreField(descriptor->FindFieldByName("address"));
    differencer.IgnoreField(descriptor->FindFieldByName("additional_addresses"));
  }
  return differencer.Compare(lhs, rhs);
#else
  UNREFERENCED_PARAMETER(lhs);
  UNREFERENCED_PARAMETER(rhs);
  UNREFERENCED_PARAMETER(compared_fields);
  // Without message reflection, err on the side of reloads.
  return false;
#endif
}
} // namespace

bool ListenerMessageUtil::filterChainOnlyChange(const envoy::config::listener::v3::Listener& lhs,
                                                const envoy::config::listener::v3::Listener& rhs) {
  return listenerFieldsMatch(lhs, rhs, ComparedListenerFields::AllButFilterChains);
}

bool ListenerMessageUtil::filterChainAndAddressOnlyChange(
    const envoy::config::listener::v3::Listener& lhs,
    const envoy::config::listener::v3::Listener& rhs) {
  return listenerFieldsMatch(lhs, rhs, ComparedListenerFields::AllButFilterChainsAndAddresses);
}

bool ListenerMessageUtil::addressesEqual(const envoy::config::listener::v3::Listener& lhs,
                                         const envoy::config::listener::v3::Listener& rhs) {
  return listenerFieldsMatch(lhs, rhs, ComparedListenerFields::Addresses);
}

void ListenerImpl::drainFilterChain(Network::DrainableFilterChainSharedPtr draining) {
  if (parent_.isWorkerStarted()) {
    parent_.drainFilterChains(*this, {std::move(draining)});
  }
}

} // namespace Server
} // namespace Envoy

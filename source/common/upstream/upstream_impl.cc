#include "source/common/upstream/upstream_impl.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <list>
#include <memory>
#include <string>
#include <vector>

#include "envoy/common/optref.h"
#include "envoy/config/cluster/v3/circuit_breaker.pb.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/address.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/core/v3/health_check.pb.h"
#include "envoy/config/core/v3/protocol.pb.h"
#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/config/metrics/v3/stats.pb.h"
#include "envoy/config/metrics/v3/stats.pb.validate.h"
#include "envoy/config/upstream/local_address_selector/v3/default_local_address_selector.pb.h"
#include "envoy/event/dispatcher.h"
#include "envoy/event/timer.h"
#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.h"
#include "envoy/extensions/transport_sockets/http_11_proxy/v3/upstream_http_11_connect.pb.h"
#include "envoy/extensions/transport_sockets/raw_buffer/v3/raw_buffer.pb.h"
#include "envoy/init/manager.h"
#include "envoy/network/dns.h"
#include "envoy/network/transport_socket.h"
#include "envoy/registry/registry.h"
#include "envoy/router/router.h"
#include "envoy/secret/secret_manager.h"
#include "envoy/server/filter_config.h"
#include "envoy/server/transport_socket_config.h"
#include "envoy/ssl/context_manager.h"
#include "envoy/stats/scope.h"
#include "envoy/upstream/health_checker.h"
#include "envoy/upstream/upstream.h"

#include "source/common/common/cleanup.h"
#include "source/common/common/dns_utils.h"
#include "source/common/common/empty_string.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/fmt.h"
#include "source/common/common/utility.h"
#include "source/common/config/utility.h"
#include "source/common/config/well_known_names.h"
#include "source/common/conn_pool/pending_stream.h"
#include "source/common/http/http1/codec_stats.h"
#include "source/common/http/http2/codec_stats.h"
#include "source/common/http/utility.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/filter_state_proxy_info.h"
#include "source/common/network/happy_eyeballs_connection_impl.h"
#include "source/common/network/resolver_impl.h"
#include "source/common/network/socket_option_factory.h"
#include "source/common/network/socket_option_impl.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/common/network/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"
#include "source/common/queue_policy/queue_policy_base.h"
#include "source/common/router/config_impl.h"
#include "source/common/router/config_utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/runtime/runtime_impl.h"
#include "source/common/stats/deferred_creation.h"
#include "source/common/stats/stats_matcher_impl.h"
#include "source/common/upstream/cluster_factory_impl.h"
#include "source/common/upstream/health_checker_impl.h"
#include "source/common/upstream/locality_pool.h"
#include "source/server/transport_socket_config_impl.h"

#include "absl/container/node_hash_set.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"

namespace Envoy {
namespace Upstream {
namespace {
const envoy::config::cluster::v3::UpstreamConnectionOptions::HappyEyeballsConfig&
defaultHappyEyeballsConfig() {
  CONSTRUCT_ON_FIRST_USE(
      envoy::config::cluster::v3::UpstreamConnectionOptions::HappyEyeballsConfig, []() {
        envoy::config::cluster::v3::UpstreamConnectionOptions::HappyEyeballsConfig default_config;
        default_config.set_first_address_family_version(
            envoy::config::cluster::v3::UpstreamConnectionOptions::DEFAULT);
        default_config.mutable_first_address_family_count()->set_value(1);
        return default_config;
      }());
}

// Resolves the queue policy for cluster pending requests: looks up the factory, translates the
// typed config and creates a queue policy instance once so that invalid configurations are
// rejected at config load time rather than when the first connection pool is created. The
// resolved factory and config are stored on the cluster info so that connection pool creation
// does not need to repeat this work.
absl::StatusOr<std::unique_ptr<const ClusterInfo::PendingRqQueuePolicy>>
resolvePendingRqQueuePolicy(
    const envoy::config::core::v3::TypedExtensionConfig& queue_policy_config,
    Stats::Scope& stats_scope, Server::Configuration::ServerFactoryContext& server_context) {
  using PendingStreamQueueFactory =
      Extensions::QueuePolicy::QueuePolicyFactory<ConnectionPool::PendingStream>;
  PendingStreamQueueFactory* factory =
      Config::Utility::getFactory<PendingStreamQueueFactory>(queue_policy_config);
  if (factory == nullptr) {
    factory =
        Config::Utility::getFactoryByName<PendingStreamQueueFactory>(queue_policy_config.name());
  }
  if (factory == nullptr) {
    return absl::InvalidArgumentError(
        fmt::format("Didn't find a registered queue policy implementation for name: '{}'",
                    queue_policy_config.name()));
  }
  const std::string stat_prefix =
      absl::StrCat(stats_scope.symbolTable().toString(stats_scope.prefix()), ".", factory->name());
  ProtobufTypes::MessagePtr factory_config = factory->createEmptyConfigProto();
  RETURN_IF_NOT_OK(Config::Utility::translateOpaqueConfig(queue_policy_config.typed_config(),
                                                          server_context.messageValidationVisitor(),
                                                          *factory_config));
  // This instance is only used to run factory-specific validation.
  auto queue = factory->createQueuePolicy(*factory_config, stat_prefix,
                                          server_context.messageValidationVisitor());
  RETURN_IF_NOT_OK(queue.status());

  auto policy = std::make_unique<ClusterInfo::PendingRqQueuePolicy>();
  policy->factory_ = factory;
  policy->config_ = std::move(factory_config);
  policy->stat_prefix_ = stat_prefix;
  return policy;
}

std::string addressToString(Network::Address::InstanceConstSharedPtr address) {
  if (!address) {
    return "";
  }
  return address->asString();
}

absl::StatusOr<ProtocolOptionsConfigConstSharedPtr>
createProtocolOptionsConfig(const std::string& name, const Protobuf::Any& typed_config,
                            Server::Configuration::ProtocolOptionsFactoryContext& factory_context) {
  Server::Configuration::ProtocolOptionsFactory* factory =
      Registry::FactoryRegistry<Server::Configuration::NamedNetworkFilterConfigFactory>::getFactory(
          name);
  if (factory == nullptr) {
    factory =
        Registry::FactoryRegistry<Server::Configuration::NamedHttpFilterConfigFactory>::getFactory(
            name);
  }
  if (factory == nullptr) {
    factory =
        Registry::FactoryRegistry<Server::Configuration::ProtocolOptionsFactory>::getFactory(name);
  }

  if (factory == nullptr) {
    return absl::InvalidArgumentError(
        fmt::format("Didn't find a registered network or http filter or protocol "
                    "options implementation for name: '{}'",
                    name));
  }

  ProtobufTypes::MessagePtr proto_config = factory->createEmptyProtocolOptionsProto();

  if (proto_config == nullptr) {
    return absl::InvalidArgumentError(
        fmt::format("filter {} does not support protocol options", name));
  }

  RETURN_IF_NOT_OK(Envoy::Config::Utility::translateOpaqueConfig(
      typed_config, factory_context.messageValidationVisitor(), *proto_config));
  return factory->createProtocolOptionsConfig(*proto_config, factory_context);
}

absl::StatusOr<absl::flat_hash_map<std::string, ProtocolOptionsConfigConstSharedPtr>>
parseExtensionProtocolOptions(
    const envoy::config::cluster::v3::Cluster& config,
    Server::Configuration::ProtocolOptionsFactoryContext& factory_context) {
  absl::flat_hash_map<std::string, ProtocolOptionsConfigConstSharedPtr> options;

  for (const auto& it : config.typed_extension_protocol_options()) {
    auto& name = it.first;
    auto object_or_error = createProtocolOptionsConfig(name, it.second, factory_context);
    RETURN_IF_NOT_OK_REF(object_or_error.status());
    if (object_or_error.value() != nullptr) {
      options[name] = std::move(object_or_error.value());
    }
  }

  // The workers create the connection pools of the cluster, so the factory of the upstream config
  // creates what they share here, on the main thread.
  if (config.has_upstream_config()) {
    const auto* factory =
        Config::Utility::getFactory<Router::GenericConnPoolFactory>(config.upstream_config());
    if (factory != nullptr) {
      auto object_or_error = factory->createClusterOptions(config.upstream_config().typed_config(),
                                                           factory_context.serverFactoryContext());
      RETURN_IF_NOT_OK_REF(object_or_error.status());
      if (object_or_error.value() != nullptr &&
          !options.try_emplace(factory->name(), std::move(object_or_error.value())).second) {
        return absl::InvalidArgumentError(
            fmt::format("protocol options for '{}' are already configured", factory->name()));
      }
    }
  }

  return options;
}

// Recovers the per-cluster upstream (client) codec factory from the parsed protocol options. Any
// options object may expose one via ProtocolOptionsConfig::upstreamHttpClientCodecFactory(); at
// most one is allowed across all configured options.
absl::StatusOr<const Http::ClientCodecFactory*> findUpstreamHttpClientCodecFactory(
    const absl::flat_hash_map<std::string, ProtocolOptionsConfigConstSharedPtr>& options) {
  const Http::ClientCodecFactory* found = nullptr;
  for (const auto& [name, option] : options) {
    OptRef<const Http::ClientCodecFactory> factory = option->upstreamHttpClientCodecFactory();
    if (!factory.has_value()) {
      continue;
    }
    if (found != nullptr) {
      return absl::InvalidArgumentError(
          "multiple upstream HTTP client codec factories configured on a single cluster via "
          "typed_extension_protocol_options; at most one is allowed");
    }
    found = &factory.ref();
  }
  return found;
}

// Updates the EDS health flags for an existing host to match the new host.
// @param updated_host the new host to read health flag values from.
// @param existing_host the host to update.
// @return bool whether the flag update caused the host health to change.
bool updateEdsHealthFlag(const Host& updated_host, Host& existing_host) {
  auto updated_eds_health_status = updated_host.edsHealthStatus();

  // Check if the health flag has changed.
  if (updated_eds_health_status == existing_host.edsHealthStatus()) {
    return false;
  }

  const auto previous_health = existing_host.coarseHealth();
  existing_host.setEdsHealthStatus(updated_eds_health_status);

  // Rebuild if changing the flag affected the host health.
  return previous_health != existing_host.coarseHealth();
}

// Converts a set of hosts into a HostVector, excluding certain hosts.
// @param hosts hosts to convert
// @param excluded_hosts hosts to exclude from the resulting vector.
HostVector filterHosts(const absl::node_hash_set<HostSharedPtr>& hosts,
                       const absl::node_hash_set<HostSharedPtr>& excluded_hosts) {
  HostVector net_hosts;
  net_hosts.reserve(hosts.size());

  for (const auto& host : hosts) {
    if (!excluded_hosts.contains(host)) {
      net_hosts.emplace_back(host);
    }
  }

  return net_hosts;
}

Network::ConnectionSocket::OptionsSharedPtr
buildBaseSocketOptions(const envoy::config::cluster::v3::Cluster& cluster_config,
                       const envoy::config::core::v3::BindConfig& bootstrap_bind_config) {
  Network::ConnectionSocket::OptionsSharedPtr base_options =
      std::make_shared<Network::ConnectionSocket::Options>();

  // The process-wide `signal()` handling may fail to handle SIGPIPE if overridden
  // in the process (i.e., on a mobile client). Some OSes support handling it at the socket layer:
  if (ENVOY_SOCKET_SO_NOSIGPIPE.hasValue()) {
    Network::Socket::appendOptions(base_options,
                                   Network::SocketOptionFactory::buildSocketNoSigpipeOptions());
  }
  // Cluster IP_FREEBIND settings, when set, will override the cluster manager wide settings.
  if ((bootstrap_bind_config.freebind().value() &&
       !cluster_config.upstream_bind_config().has_freebind()) ||
      cluster_config.upstream_bind_config().freebind().value()) {
    Network::Socket::appendOptions(base_options,
                                   Network::SocketOptionFactory::buildIpFreebindOptions());
  }
  if (cluster_config.upstream_connection_options().has_tcp_keepalive()) {
    Network::Socket::appendOptions(
        base_options,
        Network::SocketOptionFactory::buildTcpKeepaliveOptions(Network::parseTcpKeepaliveConfig(
            cluster_config.upstream_connection_options().tcp_keepalive())));
  }

  return base_options;
}

Network::ConnectionSocket::OptionsSharedPtr
buildClusterSocketOptions(const envoy::config::cluster::v3::Cluster& cluster_config,
                          const envoy::config::core::v3::BindConfig& bootstrap_bind_config) {
  Network::ConnectionSocket::OptionsSharedPtr cluster_options =
      std::make_shared<Network::ConnectionSocket::Options>();
  // Cluster socket_options trump cluster manager wide.
  if (bootstrap_bind_config.socket_options().size() +
          cluster_config.upstream_bind_config().socket_options().size() >
      0) {
    auto socket_options = !cluster_config.upstream_bind_config().socket_options().empty()
                              ? cluster_config.upstream_bind_config().socket_options()
                              : bootstrap_bind_config.socket_options();
    Network::Socket::appendOptions(
        cluster_options, Network::SocketOptionFactory::buildLiteralOptions(socket_options));
  }
  return cluster_options;
}

// Validates that an upstream bind source address with a configured network namespace can actually
// be entered. This is only done at config load time when the bind config opts in via
// `validate_network_namespaces`, so that a misconfigured (e.g. non-existent) network namespace is
// rejected here rather than causing a connection failure later.
absl::Status validateBindNetworkNamespace(const Network::Address::InstanceConstSharedPtr& address) {
#if defined(__linux__)
  if (address != nullptr && address->networkNamespace().has_value()) {
    return Network::Utility::validateNetworkNamespace(*address->networkNamespace());
  }
#else
  (void)address;
#endif
  return absl::OkStatus();
}

void appendBindAddressNoPortOption(UpstreamLocalAddress& upstream_local_address) {
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.upstream_bind_config_fix_port_exhaustion")) {
    return;
  }
  if (!ENVOY_SOCKET_IP_BIND_ADDRESS_NO_PORT.hasValue()) {
    return;
  }
  if (upstream_local_address.address_ != nullptr &&
      upstream_local_address.address_->ip() != nullptr &&
      upstream_local_address.address_->ip()->port() == 0) {
    ::Envoy::Network::Socket::appendOptions(
        upstream_local_address.socket_options_,
        ::Envoy::Network::SocketOptionFactory::buildBindAddressNoPort());
  }
}

absl::StatusOr<std::vector<::Envoy::Upstream::UpstreamLocalAddress>>
parseBindConfig(::Envoy::OptRef<const envoy::config::core::v3::BindConfig> bind_config,
                const std::optional<std::string>& cluster_name,
                Network::ConnectionSocket::OptionsSharedPtr base_socket_options,
                Network::ConnectionSocket::OptionsSharedPtr cluster_socket_options) {

  std::vector<::Envoy::Upstream::UpstreamLocalAddress> upstream_local_addresses;
  if (bind_config.has_value()) {
    UpstreamLocalAddress upstream_local_address;
    upstream_local_address.address_ = nullptr;
    if (bind_config->has_source_address()) {

      auto address_or_error =
          ::Envoy::Network::Address::resolveProtoSocketAddress(bind_config->source_address());
      RETURN_IF_NOT_OK_REF(address_or_error.status());
      upstream_local_address.address_ = address_or_error.value();
      if (bind_config->validate_network_namespaces()) {
        RETURN_IF_NOT_OK(validateBindNetworkNamespace(upstream_local_address.address_));
      }
    }
    upstream_local_address.socket_options_ = std::make_shared<Network::ConnectionSocket::Options>();

    ::Envoy::Network::Socket::appendOptions(upstream_local_address.socket_options_,
                                            base_socket_options);
    ::Envoy::Network::Socket::appendOptions(upstream_local_address.socket_options_,
                                            cluster_socket_options);
    appendBindAddressNoPortOption(upstream_local_address);
    upstream_local_addresses.push_back(upstream_local_address);

    for (const auto& extra_source_address : bind_config->extra_source_addresses()) {
      UpstreamLocalAddress extra_upstream_local_address;
      auto address_or_error =
          ::Envoy::Network::Address::resolveProtoSocketAddress(extra_source_address.address());
      RETURN_IF_NOT_OK_REF(address_or_error.status());
      extra_upstream_local_address.address_ = address_or_error.value();
      if (bind_config->validate_network_namespaces()) {
        RETURN_IF_NOT_OK(validateBindNetworkNamespace(extra_upstream_local_address.address_));
      }

      extra_upstream_local_address.socket_options_ =
          std::make_shared<::Envoy::Network::ConnectionSocket::Options>();
      ::Envoy::Network::Socket::appendOptions(extra_upstream_local_address.socket_options_,
                                              base_socket_options);

      if (extra_source_address.has_socket_options()) {
        ::Envoy::Network::Socket::appendOptions(
            extra_upstream_local_address.socket_options_,
            ::Envoy::Network::SocketOptionFactory::buildLiteralOptions(
                extra_source_address.socket_options().socket_options()));
      } else {
        ::Envoy::Network::Socket::appendOptions(extra_upstream_local_address.socket_options_,
                                                cluster_socket_options);
      }
      appendBindAddressNoPortOption(extra_upstream_local_address);
      upstream_local_addresses.push_back(extra_upstream_local_address);
    }

    for (const auto& additional_source_address : bind_config->additional_source_addresses()) {
      UpstreamLocalAddress additional_upstream_local_address;
      auto address_or_error =
          ::Envoy::Network::Address::resolveProtoSocketAddress(additional_source_address);
      RETURN_IF_NOT_OK_REF(address_or_error.status());
      additional_upstream_local_address.address_ = address_or_error.value();
      if (bind_config->validate_network_namespaces()) {
        RETURN_IF_NOT_OK(validateBindNetworkNamespace(additional_upstream_local_address.address_));
      }
      additional_upstream_local_address.socket_options_ =
          std::make_shared<::Envoy::Network::ConnectionSocket::Options>();
      ::Envoy::Network::Socket::appendOptions(additional_upstream_local_address.socket_options_,
                                              base_socket_options);
      ::Envoy::Network::Socket::appendOptions(additional_upstream_local_address.socket_options_,
                                              cluster_socket_options);
      appendBindAddressNoPortOption(additional_upstream_local_address);
      upstream_local_addresses.push_back(additional_upstream_local_address);
    }
  } else {
    // If there is no bind config specified, then return a nullptr for the address.
    UpstreamLocalAddress local_address;
    local_address.address_ = nullptr;
    local_address.socket_options_ = std::make_shared<::Envoy::Network::ConnectionSocket::Options>();
    ::Envoy::Network::Socket::appendOptions(local_address.socket_options_, base_socket_options);
    Network::Socket::appendOptions(local_address.socket_options_, cluster_socket_options);
    upstream_local_addresses.push_back(local_address);
  }

  // Verify that we have valid addresses if size is greater than 1.
  if (upstream_local_addresses.size() > 1) {
    for (auto const& upstream_local_address : upstream_local_addresses) {
      if (upstream_local_address.address_ == nullptr) {
        return absl::InvalidArgumentError(fmt::format(
            "{}'s upstream binding config has invalid IP addresses.",
            !(cluster_name.has_value()) ? "Bootstrap"
                                        : fmt::format("Cluster {}", cluster_name.value())));
      }
    }
  }

  return upstream_local_addresses;
}

absl::StatusOr<Envoy::Upstream::UpstreamLocalAddressSelectorConstSharedPtr>
createUpstreamLocalAddressSelector(
    const envoy::config::cluster::v3::Cluster& cluster_config,
    const std::optional<envoy::config::core::v3::BindConfig>& bootstrap_bind_config,
    Server::Configuration::ServerFactoryContext& server_context,
    ProtobufMessage::ValidationVisitor& validation_visitor, Stats::Scope& stats_scope) {

  // Use the cluster bind config if specified. This completely overrides the
  // bootstrap bind config when present.
  OptRef<const envoy::config::core::v3::BindConfig> bind_config;
  std::optional<std::string> cluster_name;
  if (cluster_config.has_upstream_bind_config()) {
    bind_config.emplace(cluster_config.upstream_bind_config());
    cluster_name.emplace(cluster_config.name());
  } else if (bootstrap_bind_config.has_value()) {
    bind_config.emplace(*bootstrap_bind_config);
  }

  // Verify that bind config is valid.
  if (bind_config.has_value()) {
    if (bind_config->additional_source_addresses_size() > 0 &&
        bind_config->extra_source_addresses_size() > 0) {
      return absl::InvalidArgumentError(fmt::format(
          "Can't specify both `extra_source_addresses` and `additional_source_addresses` "
          "in the {}'s upstream binding config",
          !(cluster_name.has_value()) ? "Bootstrap"
                                      : fmt::format("Cluster {}", cluster_name.value())));
    }

    if (!bind_config->has_source_address() &&
        (bind_config->extra_source_addresses_size() > 0 ||
         bind_config->additional_source_addresses_size() > 0)) {
      return absl::InvalidArgumentError(fmt::format(
          "{}'s upstream binding config has extra/additional source addresses but no "
          "source_address. Extra/additional addresses cannot be specified if "
          "source_address is not set.",
          !(cluster_name.has_value()) ? "Bootstrap"
                                      : fmt::format("Cluster {}", cluster_name.value())));
    }

#if !defined(__linux__)
    auto fail_status = absl::InvalidArgumentError(fmt::format(
        "{}'s upstream binding config contains addresses with network namespace filepaths, but the "
        "OS is not Linux. Network namespaces can only be used on Linux.",
        !(cluster_name.has_value()) ? "Bootstrap"
                                    : fmt::format("Cluster {}", cluster_name.value())));
    if (bind_config->has_source_address() &&
        !bind_config->source_address().network_namespace_filepath().empty()) {
      return fail_status;
    };
    for (const auto& addr : bind_config->extra_source_addresses()) {
      if (addr.has_address() && !addr.address().network_namespace_filepath().empty()) {
        return fail_status;
      }
    }
    for (const auto& addr : bind_config->additional_source_addresses()) {
      if (!addr.network_namespace_filepath().empty()) {
        return fail_status;
      }
    }
#endif
  }
  UpstreamLocalAddressSelectorFactory* local_address_selector_factory;
  const envoy::config::core::v3::TypedExtensionConfig* const local_address_selector_config =
      bind_config.has_value() && bind_config->has_local_address_selector()
          ? &bind_config->local_address_selector()
          : nullptr;
  if (local_address_selector_config) {
    local_address_selector_factory =
        Config::Utility::getAndCheckFactory<UpstreamLocalAddressSelectorFactory>(
            *local_address_selector_config, false);
  } else {
    // Create the default local address selector if one was not specified.
    envoy::config::upstream::local_address_selector::v3::DefaultLocalAddressSelector default_config;
    envoy::config::core::v3::TypedExtensionConfig typed_extension;
    std::ignore = typed_extension.mutable_typed_config()->PackFrom(default_config);
    local_address_selector_factory =
        Config::Utility::getAndCheckFactory<UpstreamLocalAddressSelectorFactory>(typed_extension,
                                                                                 false);
  }
  absl::StatusOr<std::vector<::Envoy::Upstream::UpstreamLocalAddress>> config_or_error =
      parseBindConfig(
          bind_config, cluster_name,
          buildBaseSocketOptions(cluster_config, bootstrap_bind_config.value_or(
                                                     envoy::config::core::v3::BindConfig{})),
          buildClusterSocketOptions(cluster_config, bootstrap_bind_config.value_or(
                                                        envoy::config::core::v3::BindConfig{})));
  RETURN_IF_NOT_OK_REF(config_or_error.status());

  ProtobufTypes::MessagePtr selector_config =
      local_address_selector_factory->createEmptyConfigProto();
  RELEASE_ASSERT(selector_config != nullptr, "");
  // Factories that declare google.protobuf.Empty take no config, and the typed_config was only
  // used to look them up, so there is nothing to unpack.
  if (local_address_selector_config != nullptr &&
      selector_config->GetTypeName() != "google.protobuf.Empty") {
    RETURN_IF_NOT_OK(Config::Utility::translateOpaqueConfig(
        local_address_selector_config->typed_config(), validation_visitor, *selector_config));
  }
  auto selector_or_error = local_address_selector_factory->createLocalAddressSelectorWithConfig(
      *selector_config, server_context, stats_scope, config_or_error.value(), cluster_config.name(),
      !cluster_config.has_upstream_bind_config());
  RETURN_IF_NOT_OK_REF(selector_or_error.status());
  return selector_or_error.value();
}

bool addressListsEqual(const HostDescription::SharedConstAddressVector& lhs,
                       const HostDescription::SharedConstAddressVector& rhs) {
  if (lhs == rhs) {
    return true;
  }
  if (lhs == nullptr || rhs == nullptr) {
    return false;
  }
  return std::equal(lhs->begin(), lhs->end(), rhs->begin(), rhs->end(),
                    [](const Network::Address::InstanceConstSharedPtr& a,
                       const Network::Address::InstanceConstSharedPtr& b) { return *a == *b; });
}

} // namespace

// Allow disabling ALPN checks for transport sockets. See
// https://github.com/envoyproxy/envoy/issues/22876
const absl::string_view ClusterImplBase::DoNotValidateAlpnRuntimeKey =
    "config.do_not_validate_alpn_support";

// Overriding drop_overload ratio settings from EDS.
const absl::string_view ClusterImplBase::DropOverloadRuntimeKey =
    "load_balancing_policy.drop_overload_limit";

constexpr absl::string_view StatsMatcherMetadataKey = "envoy.stats_matcher";

Stats::ScopeSharedPtr
generateStatsScope(const envoy::config::cluster::v3::Cluster& config,
                   Server::Configuration::ServerFactoryContext& server_context) {
  auto& stats = server_context.serverScope().store();
  Stats::StatsMatcherSharedPtr scope_matcher;

  if (config.has_stats_matcher()) {
    scope_matcher = std::make_shared<Stats::StatsMatcherImpl>(config.stats_matcher(),
                                                              stats.symbolTable(), server_context);
  } else if (auto it = config.metadata().typed_filter_metadata().find(StatsMatcherMetadataKey);
             it != config.metadata().typed_filter_metadata().end()) {
    // Check for a per-cluster stats matcher in typed_filter_metadata under the specific key. If
    // present, unpack it as StatsMatcher and use it to restrict which stats are created for this
    // cluster's scope.
    envoy::config::metrics::v3::StatsMatcher stats_matcher_proto;
    if (auto status = MessageUtil::unpackTo(it->second, stats_matcher_proto); status.ok()) {
      MessageUtil::validate(stats_matcher_proto, server_context.messageValidationVisitor());
      scope_matcher = std::make_shared<Stats::StatsMatcherImpl>(
          stats_matcher_proto, stats.symbolTable(), server_context);
    } else {
      ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::upstream), warn,
                          "Failed to unpack stats matcher for cluster {}: {}", config.name(),
                          status.message());
    }
  }

  absl::string_view observability_name =
      !config.alt_stat_name().empty() ? config.alt_stat_name() : config.name();

  // cluster.(<cluster_name>.)*
  return stats.createScopeWithTaggedName(
      "cluster", {Stats::TagStringView{Config::TagNames::get().CLUSTER_NAME, observability_name}},
      fmt::format("cluster.{}.", observability_name), false, {}, std::move(scope_matcher));
}

// TODO(pianiststickman): this implementation takes a lock on the hot path and puts a copy of the
// stat name into every host that receives a copy of that metric. This can be improved by putting
// a single copy of the stat name into a thread-local key->index map so that the lock can be avoided
// and using the index as the key to the stat map instead.
void LoadMetricStatsImpl::add(const absl::string_view key, double value) {
  {
    absl::MutexLock lock(mu_);
    if (map_ == nullptr) {
      map_ = std::make_unique<StatMap>();
    }
    Stat& stat = (*map_)[key];
    ++stat.num_requests_with_metric;
    stat.total_metric_value += value;
  }
  // Must happen after the host-level update, see HostLoadUpdates.
  if (host_load_updates_ != nullptr) {
    host_load_updates_->mark();
  }
}

LoadMetricStats::StatMapPtr LoadMetricStatsImpl::latch() {
  absl::MutexLock lock(mu_);
  StatMapPtr latched = std::move(map_);
  map_ = nullptr;
  return latched;
}

absl::StatusOr<std::unique_ptr<HostDescriptionImpl>> HostDescriptionImpl::create(
    ClusterInfoConstSharedPtr cluster, const std::string& hostname,
    Network::Address::InstanceConstSharedPtr dest_address, MetadataConstSharedPtr endpoint_metadata,
    MetadataConstSharedPtr locality_metadata,
    std::shared_ptr<const envoy::config::core::v3::Locality> locality,
    const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
    uint32_t priority, const AddressVector& address_list, absl::string_view stat_name) {
  absl::Status creation_status = absl::OkStatus();
  auto ret = std::unique_ptr<HostDescriptionImpl>(new HostDescriptionImpl(
      creation_status, cluster, hostname, dest_address, endpoint_metadata, locality_metadata,
      locality, health_check_config, priority, address_list, stat_name));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

HostDescriptionImpl::HostDescriptionImpl(
    absl::Status& creation_status, ClusterInfoConstSharedPtr cluster, const std::string& hostname,
    Network::Address::InstanceConstSharedPtr dest_address, MetadataConstSharedPtr endpoint_metadata,
    MetadataConstSharedPtr locality_metadata,
    std::shared_ptr<const envoy::config::core::v3::Locality> locality,
    const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
    uint32_t priority, const AddressVector& address_list, absl::string_view stat_name)
    : HostDescriptionImplBase(cluster, hostname, dest_address, endpoint_metadata, locality_metadata,
                              locality, health_check_config, priority, creation_status),
      sorted_address_list_or_null_(makeSortedAddressListOrNull(*cluster, address_list)),
      sorted_health_check_address_list_or_null_(
          makeHealthCheckAddressListOrNull(health_check_config, sorted_address_list_or_null_)),
      address_(dest_address),
      address_list_or_null_(makeAddressListOrNull(dest_address, address_list)),
      health_check_address_(resolveHealthCheckAddress(health_check_config, dest_address)),
      observability_name_(stat_name) {}

HostDescriptionImplBase::HostDescriptionImplBase(
    ClusterInfoConstSharedPtr cluster, const std::string& hostname,
    Network::Address::InstanceConstSharedPtr dest_address, MetadataConstSharedPtr endpoint_metadata,
    MetadataConstSharedPtr locality_metadata,
    std::shared_ptr<const envoy::config::core::v3::Locality> locality,
    const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
    uint32_t priority, absl::Status& creation_status)
    : cluster_(cluster), hostname_(hostname),
      health_checks_hostname_(health_check_config.hostname()),
      canary_(Config::Metadata::metadataValue(endpoint_metadata.get(),
                                              Config::MetadataFilters::get().ENVOY_LB,
                                              Config::MetadataEnvoyLbKeys::get().CANARY)
                  .bool_value()),
      endpoint_metadata_(endpoint_metadata), locality_metadata_(locality_metadata),
      locality_(std::move(locality)),
      locality_zone_stat_name_(locality_->zone(), cluster->statsScope().symbolTable()),
      load_metric_stats_(cluster->hostLoadUpdates()), priority_(priority),
      // TODO(wbpcode): This should be resolved.
      // NOLINTNEXTLINE(clang-analyzer-optin.cplusplus.VirtualCall)
      socket_factory_(resolveTransportSocketFactory(dest_address, endpoint_metadata_.get())) {
  if (health_check_config.port_value() != 0 && dest_address->type() != Network::Address::Type::Ip) {
    // Setting the health check port to non-0 only works for IP-type addresses. Setting the port
    // for a pipe address is a misconfiguration.
    creation_status = absl::InvalidArgumentError(
        fmt::format("Invalid host configuration: non-zero port for non-IP address"));
  } else if (dest_address && dest_address->networkNamespace().has_value()) {
    creation_status = absl::InvalidArgumentError(
        "Invalid host configuration: hosts cannot specify network namespaces with their address");
  }
}

HostDescription::SharedConstAddressVector HostDescriptionImplBase::makeAddressListOrNull(
    const Network::Address::InstanceConstSharedPtr& address, const AddressVector& address_list) {
  if (!address || address_list.empty()) {
    return {};
  }
  ASSERT(*address_list.front() == *address);
  return std::make_shared<AddressVector>(address_list);
}

HostDescription::SharedConstAddressVector
HostDescriptionImplBase::makeSortedAddressListOrNull(const ClusterInfo& cluster,
                                                     const AddressVector& address_list) {
  if (address_list.size() <= 1) {
    return {};
  }
  const envoy::config::cluster::v3::UpstreamConnectionOptions::HappyEyeballsConfig&
      happy_eyeballs_config =
          cluster.happyEyeballsConfig().has_value() ? *cluster.happyEyeballsConfig()
                                                    : defaultHappyEyeballsConfig();
  return std::make_shared<AddressVector>(
      Network::HappyEyeballsConnectionProvider::sortAddresses(address_list, happy_eyeballs_config));
}

HostDescription::SharedConstAddressVector HostDescriptionImplBase::makeHealthCheckAddressListOrNull(
    const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
    const SharedConstAddressVector& sorted_address_list) {
  if (sorted_address_list == nullptr || health_check_config.has_address()) {
    return {};
  }
  if (health_check_config.port_value() == 0) {
    return sorted_address_list;
  }
  auto health_check_addresses = std::make_shared<AddressVector>();
  health_check_addresses->reserve(sorted_address_list->size());
  for (const auto& address : *sorted_address_list) {
    health_check_addresses->push_back(resolveHealthCheckAddress(health_check_config, address));
  }
  return health_check_addresses;
}

Network::UpstreamTransportSocketFactory& HostDescriptionImplBase::resolveTransportSocketFactory(
    const Network::Address::InstanceConstSharedPtr& dest_address,
    const envoy::config::core::v3::Metadata* endpoint_metadata,
    Network::TransportSocketOptionsConstSharedPtr transport_socket_options) const {
  auto match = cluster_->transportSocketMatcher().resolve(
      endpoint_metadata, locality_metadata_.get(), transport_socket_options);
  match.stats_.match_total_.inc();
  ENVOY_LOG(debug, "transport socket match, socket {} selected for host with address {}",
            match.name_, dest_address ? dest_address->asString() : "empty");

  return match.factory_;
}

Host::CreateConnectionData HostImplBase::createConnection(
    Event::Dispatcher& dispatcher, const Network::ConnectionSocket::OptionsSharedPtr& options,
    Network::TransportSocketOptionsConstSharedPtr transport_socket_options) const {
  const bool needs_per_connection_resolution =
      cluster().transportSocketMatcher().usesFilterState() && transport_socket_options &&
      !transport_socket_options->downstreamSharedFilterStateObjects().empty();

  Network::UpstreamTransportSocketFactory& factory =
      needs_per_connection_resolution
          ? resolveTransportSocketFactory(address(), metadata().get(), transport_socket_options)
          : transportSocketFactory();

  return createConnection(dispatcher, cluster(), address(), sortedAddressListOrNull(), factory,
                          options, transport_socket_options, shared_from_this());
}

void HostImplBase::setEdsHealthFlag(envoy::config::core::v3::HealthStatus health_status) {
  // Clear all old EDS health flags first.
  HostImplBase::healthFlagClear(Host::HealthFlag::FAILED_EDS_HEALTH);
  HostImplBase::healthFlagClear(Host::HealthFlag::DEGRADED_EDS_HEALTH);
  HostImplBase::healthFlagClear(Host::HealthFlag::EDS_STATUS_DRAINING);

  // Set the appropriate EDS health flag.
  switch (health_status) {
  case envoy::config::core::v3::UNHEALTHY:
    FALLTHRU;
  case envoy::config::core::v3::TIMEOUT:
    HostImplBase::healthFlagSet(Host::HealthFlag::FAILED_EDS_HEALTH);
    break;
  case envoy::config::core::v3::DRAINING:
    HostImplBase::healthFlagSet(Host::HealthFlag::EDS_STATUS_DRAINING);
    break;
  case envoy::config::core::v3::DEGRADED:
    HostImplBase::healthFlagSet(Host::HealthFlag::DEGRADED_EDS_HEALTH);
    break;
  default:
    break;
    // No health flags should be set.
  }
}

Host::CreateConnectionData HostImplBase::createHealthCheckConnectionImpl(
    Event::Dispatcher& dispatcher,
    Network::TransportSocketOptionsConstSharedPtr transport_socket_options,
    const envoy::config::core::v3::Metadata* metadata,
    const Network::Address::InstanceConstSharedPtr& health_check_address,
    const SharedConstAddressVector& sorted_health_check_address_list) const {
  Network::UpstreamTransportSocketFactory& factory =
      (metadata != nullptr)
          ? resolveTransportSocketFactory(health_check_address, metadata, transport_socket_options)
          : transportSocketFactory();
  return createConnection(
      dispatcher, cluster(), health_check_address,
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.health_check_happy_eyeballs")
          ? sorted_health_check_address_list
          : nullptr,
      factory, nullptr, transport_socket_options, shared_from_this(),
      /*count_additional_connection_attempts=*/false);
}

Host::CreateConnectionData HostImplBase::createOrcaReportingConnection(
    Event::Dispatcher& dispatcher,
    Network::TransportSocketOptionsConstSharedPtr transport_socket_options,
    Network::UpstreamTransportSocketFactory& factory,
    Network::Address::InstanceConstSharedPtr orca_address) const {
  return createOrcaConnection(dispatcher, std::move(transport_socket_options), factory,
                              std::move(orca_address), address(), sortedAddressListOrNull(),
                              shared_from_this());
}

Host::CreateConnectionData HostImplBase::createOrcaConnection(
    Event::Dispatcher& dispatcher,
    Network::TransportSocketOptionsConstSharedPtr transport_socket_options,
    Network::UpstreamTransportSocketFactory& factory,
    Network::Address::InstanceConstSharedPtr orca_address,
    const Network::Address::InstanceConstSharedPtr& host_address,
    const SharedConstAddressVector& sorted_address_list, HostDescriptionConstSharedPtr host) const {
  // The original-port address list applies only when dialing the host's own address. Compare
  // by value: pointer identity doesn't survive LogicalHost re-resolution.
  const bool use_address_list = *orca_address == *host_address;
  return createConnection(dispatcher, cluster(), orca_address,
                          use_address_list ? sorted_address_list : SharedConstAddressVector{},
                          factory, /*options=*/nullptr, transport_socket_options, std::move(host));
}

std::optional<Network::Address::InstanceConstSharedPtr> HostImplBase::maybeGetProxyRedirectAddress(
    const Network::TransportSocketOptionsConstSharedPtr transport_socket_options,
    HostDescriptionConstSharedPtr host,
    const Network::UpstreamTransportSocketFactory& socket_factory) {
  if (transport_socket_options && transport_socket_options->http11ProxyInfo().has_value()) {
    return transport_socket_options->http11ProxyInfo()->proxy_address;
  }

  // See if host metadata contains a proxy address and only check locality metadata if host
  // metadata did not have the relevant key.
  for (const auto& metadata : {host->metadata(), host->localityMetadata()}) {
    if (metadata == nullptr) {
      continue;
    }

    auto addr_it = metadata->typed_filter_metadata().find(
        Config::MetadataFilters::get().ENVOY_HTTP11_PROXY_TRANSPORT_SOCKET_ADDR);
    if (addr_it == metadata->typed_filter_metadata().end()) {
      continue;
    }

    // Parse an address from the metadata.
    envoy::config::core::v3::Address proxy_addr;
    auto status = MessageUtil::unpackTo(addr_it->second, proxy_addr);
    if (!status.ok()) {
      ENVOY_LOG_EVERY_POW_2(
          error, "failed to parse proto from endpoint/locality metadata field {}, host={}",
          Config::MetadataFilters::get().ENVOY_HTTP11_PROXY_TRANSPORT_SOCKET_ADDR,
          host->hostname());
      return std::nullopt;
    }

    // Resolve the parsed address proto.
    auto resolve_status = Network::Address::resolveProtoAddress(proxy_addr);
    if (!resolve_status.ok()) {
      ENVOY_LOG_EVERY_POW_2(
          error, "failed to resolve address from endpoint/locality metadata field {}, host={}",
          Config::MetadataFilters::get().ENVOY_HTTP11_PROXY_TRANSPORT_SOCKET_ADDR,
          host->hostname());
      return std::nullopt;
    }

    // We successfully resolved, so return the instance ptr.
    return resolve_status.value();
  }

  // Proxy address was not found in the metadata. If a default proxy address is set, return that.
  if (socket_factory.defaultHttp11ProxyInfo().has_value()) {
    return socket_factory.defaultHttp11ProxyInfo()->proxy_address;
  }

  return std::nullopt;
}

Host::CreateConnectionData HostImplBase::createConnection(
    Event::Dispatcher& dispatcher, const ClusterInfo& cluster,
    const Network::Address::InstanceConstSharedPtr& address,
    const SharedConstAddressVector& sorted_address_list,
    Network::UpstreamTransportSocketFactory& socket_factory,
    const Network::ConnectionSocket::OptionsSharedPtr& options,
    Network::TransportSocketOptionsConstSharedPtr transport_socket_options,
    HostDescriptionConstSharedPtr host, bool count_additional_connection_attempts) {
  auto source_address_selector = cluster.getUpstreamLocalAddressSelector();

  std::optional<Network::Address::InstanceConstSharedPtr> proxy_address =
      maybeGetProxyRedirectAddress(transport_socket_options, host, socket_factory);

  Network::TransportSocketOptionsConstSharedPtr connection_transport_socket_options =
      transport_socket_options;
  if (proxy_address.has_value() &&
      (!transport_socket_options || !transport_socket_options->http11ProxyInfo()) &&
      socket_factory.defaultHttp11ProxyInfo().has_value() &&
      *proxy_address.value() == *socket_factory.defaultHttp11ProxyInfo()->proxy_address) {
    const std::string hostname =
        host->hostname().empty()
            ? host->address()->asString()
            : absl::StrCat(host->hostname(), ":", host->address()->ip()->port());
    connection_transport_socket_options =
        std::make_shared<Network::Http11ProxyDecoratingTransportSocketOptions>(
            Network::TransportSocketOptions::Http11ProxyInfo(
                hostname, socket_factory.defaultHttp11ProxyInfo()->proxy_address),
            transport_socket_options);
  }

  Network::ClientConnectionPtr connection;
  // If the transport socket options or endpoint/locality metadata indicate the connection should
  // be redirected to a proxy, create the TCP connection to the proxy's address not the host's
  // address.
  if (proxy_address.has_value()) {
    auto upstream_local_address = source_address_selector->getUpstreamLocalAddress(
        address, options, makeOptRefFromPtr(transport_socket_options.get()));
    ENVOY_LOG(debug, "Connecting to configured HTTP/1.1 proxy at {}",
              proxy_address.value()->asString());
    connection = dispatcher.createClientConnection(
        proxy_address.value(), upstream_local_address.address_,
        socket_factory.createTransportSocket(connection_transport_socket_options, host),
        upstream_local_address.socket_options_, connection_transport_socket_options);
  } else if (sorted_address_list != nullptr && sorted_address_list->size() > 1) {
    ENVOY_LOG(debug, "Upstream using happy eyeballs config.");
    connection = Network::HappyEyeballsConnectionImpl::create(
        dispatcher, sorted_address_list, source_address_selector, socket_factory,
        transport_socket_options, host, options, count_additional_connection_attempts);
  } else {
    auto upstream_local_address = source_address_selector->getUpstreamLocalAddress(
        address, options, makeOptRefFromPtr(transport_socket_options.get()));
    connection = dispatcher.createClientConnection(
        address, upstream_local_address.address_,
        socket_factory.createTransportSocket(transport_socket_options, host),
        upstream_local_address.socket_options_, transport_socket_options);
  }

  // `createClientConnection` can return nullptr, for example when binding the upstream connection
  // to a configured network namespace fails (e.g. the namespace was removed at runtime). Returning
  // a null connection lets the caller (connection pools) treat this as a connection failure rather
  // than crashing on a null dereference below.
  if (connection == nullptr) {
    ENVOY_LOG(debug, "Failed to create upstream connection to host {}", address->asString());
    return {nullptr, host};
  }

  connection->connectionInfoSetter().enableSettingInterfaceName(
      cluster.setLocalInterfaceNameOnUpstreamConnections());
  connection->setBufferLimits(cluster.perConnectionBufferLimitBytes());
  const auto timeout = cluster.perConnectionBufferHighWatermarkTimeout();
  if (timeout.count() > 0) {
    connection->setBufferHighWatermarkTimeout(timeout);
  }
  if (auto upstream_info = connection->streamInfo().upstreamInfo(); upstream_info) {
    upstream_info->setUpstreamHost(host);
  }
  cluster.createNetworkFilterChain(*connection);
  return {std::move(connection), std::move(host), std::move(connection_transport_socket_options)};
}

void HostImplBase::weight(uint32_t new_weight) { weight_ = std::max(1U, new_weight); }

absl::StatusOr<std::unique_ptr<HostImpl>> HostImpl::create(
    ClusterInfoConstSharedPtr cluster, const std::string& hostname,
    Network::Address::InstanceConstSharedPtr address, MetadataConstSharedPtr endpoint_metadata,
    MetadataConstSharedPtr locality_metadata, uint32_t initial_weight,
    std::shared_ptr<const envoy::config::core::v3::Locality> locality,
    const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
    uint32_t priority, const envoy::config::core::v3::HealthStatus health_status,
    const AddressVector& address_list, absl::string_view stat_name) {
  absl::Status creation_status = absl::OkStatus();
  auto ret = std::unique_ptr<HostImpl>(
      new HostImpl(creation_status, cluster, hostname, address, endpoint_metadata,
                   locality_metadata, initial_weight, locality, health_check_config, priority,
                   health_status, address_list, stat_name));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

std::vector<HostsPerLocalityConstSharedPtr> HostsPerLocalityImpl::filter(
    const std::vector<std::function<bool(const Host&)>>& predicates) const {
  // We keep two lists: one for being able to mutate the clone and one for returning to the
  // caller. Creating them both at the start avoids iterating over the mutable values at the end
  // to convert them to a const pointer.
  std::vector<std::shared_ptr<HostsPerLocalityImpl>> mutable_clones;
  std::vector<HostsPerLocalityConstSharedPtr> filtered_clones;

  mutable_clones.reserve(predicates.size());
  filtered_clones.reserve(predicates.size());
  for (size_t i = 0; i < predicates.size(); ++i) {
    mutable_clones.emplace_back(std::make_shared<HostsPerLocalityImpl>());
    filtered_clones.emplace_back(mutable_clones.back());
    mutable_clones.back()->local_ = local_;
  }

  for (const auto& hosts_locality : hosts_per_locality_) {
    std::vector<HostVector> current_locality_hosts;
    current_locality_hosts.resize(predicates.size());

    // Since # of hosts >> # of predicates, we iterate over the hosts in the outer loop.
    for (const auto& host : hosts_locality) {
      for (size_t i = 0; i < predicates.size(); ++i) {
        if (predicates[i](*host)) {
          current_locality_hosts[i].emplace_back(host);
        }
      }
    }

    for (size_t i = 0; i < predicates.size(); ++i) {
      mutable_clones[i]->hosts_per_locality_.push_back(std::move(current_locality_hosts[i]));
    }
  }

  return filtered_clones;
}

void HostSetImpl::updateHosts(PrioritySet::UpdateHostsParams&& update_hosts_params,
                              LocalityWeightsConstSharedPtr locality_weights,
                              const HostVector& hosts_added, const HostVector& hosts_removed,
                              std::optional<bool> weighted_priority_health,
                              std::optional<uint32_t> overprovisioning_factor) {
  if (weighted_priority_health.has_value()) {
    weighted_priority_health_ = weighted_priority_health.value();
  }
  if (overprovisioning_factor.has_value()) {
    ASSERT(overprovisioning_factor.value() > 0);
    overprovisioning_factor_ = overprovisioning_factor.value();
  }
  // A snapshot leaves the flat views null; the subclass that adopts it serves them.
  if (update_hosts_params.snapshot == nullptr) {
    hosts_ = std::move(update_hosts_params.hosts);
    healthy_hosts_ = std::move(update_hosts_params.healthy_hosts);
    degraded_hosts_ = std::move(update_hosts_params.degraded_hosts);
    excluded_hosts_ = std::move(update_hosts_params.excluded_hosts);
    hosts_per_locality_ = std::move(update_hosts_params.hosts_per_locality);
    healthy_hosts_per_locality_ = std::move(update_hosts_params.healthy_hosts_per_locality);
    degraded_hosts_per_locality_ = std::move(update_hosts_params.degraded_hosts_per_locality);
    excluded_hosts_per_locality_ = std::move(update_hosts_params.excluded_hosts_per_locality);
  }
  locality_weights_ = std::move(locality_weights);

  runUpdateCallbacks(hosts_added, hosts_removed);
}

PrioritySet::UpdateHostsParams
HostSetImpl::updateHostsParams(HostVectorConstSharedPtr hosts,
                               HostsPerLocalityConstSharedPtr hosts_per_locality,
                               HealthyHostVectorConstSharedPtr healthy_hosts,
                               HostsPerLocalityConstSharedPtr healthy_hosts_per_locality,
                               DegradedHostVectorConstSharedPtr degraded_hosts,
                               HostsPerLocalityConstSharedPtr degraded_hosts_per_locality,
                               ExcludedHostVectorConstSharedPtr excluded_hosts,
                               HostsPerLocalityConstSharedPtr excluded_hosts_per_locality) {
  return PrioritySet::UpdateHostsParams{std::move(hosts),
                                        std::move(healthy_hosts),
                                        std::move(degraded_hosts),
                                        std::move(excluded_hosts),
                                        std::move(hosts_per_locality),
                                        std::move(healthy_hosts_per_locality),
                                        std::move(degraded_hosts_per_locality),
                                        std::move(excluded_hosts_per_locality),
                                        nullptr};
}

PrioritySet::UpdateHostsParams HostSetImpl::updateHostsParams(const HostSet& host_set) {
  return updateHostsParams(host_set.hostsPtr(), host_set.hostsPerLocalityPtr(),
                           host_set.healthyHostsPtr(), host_set.healthyHostsPerLocalityPtr(),
                           host_set.degradedHostsPtr(), host_set.degradedHostsPerLocalityPtr(),
                           host_set.excludedHostsPtr(), host_set.excludedHostsPerLocalityPtr());
}
PrioritySet::UpdateHostsParams
HostSetImpl::partitionHosts(HostVectorConstSharedPtr hosts,
                            HostsPerLocalityConstSharedPtr hosts_per_locality) {
  auto partitioned_hosts = ClusterImplBase::partitionHostList(*hosts);
  auto healthy_degraded_excluded_hosts_per_locality =
      ClusterImplBase::partitionHostsPerLocality(*hosts_per_locality);

  return updateHostsParams(std::move(hosts), std::move(hosts_per_locality),
                           std::move(std::get<0>(partitioned_hosts)),
                           std::move(std::get<0>(healthy_degraded_excluded_hosts_per_locality)),
                           std::move(std::get<1>(partitioned_hosts)),
                           std::move(std::get<1>(healthy_degraded_excluded_hosts_per_locality)),
                           std::move(std::get<2>(partitioned_hosts)),
                           std::move(std::get<2>(healthy_degraded_excluded_hosts_per_locality)));
}

const HostSet&
PrioritySetImpl::getOrCreateHostSet(uint32_t priority, std::optional<bool> weighted_priority_health,
                                    std::optional<uint32_t> overprovisioning_factor) {
  if (host_sets_.size() < priority + 1) {
    for (size_t i = host_sets_.size(); i <= priority; ++i) {
      HostSetImplPtr host_set = createHostSet(i, weighted_priority_health, overprovisioning_factor);
      host_sets_priority_update_cbs_.push_back(
          host_set->addPriorityUpdateCb([this](uint32_t priority, const HostVector& hosts_added,
                                               const HostVector& hosts_removed) {
            return runReferenceUpdateCallbacks(priority, hosts_added, hosts_removed);
          }));
      host_sets_.push_back(std::move(host_set));
    }
  }
  return *host_sets_[priority];
}

void PrioritySetImpl::updateHosts(uint32_t priority, UpdateHostsParams&& update_hosts_params,
                                  LocalityWeightsConstSharedPtr locality_weights,
                                  const HostVector& hosts_added, const HostVector& hosts_removed,
                                  std::optional<bool> weighted_priority_health,
                                  std::optional<uint32_t> overprovisioning_factor,
                                  HostLookupMapConstSharedPtr cross_priority_host_map) {
  // Update cross priority host map first. In this way, when the update callbacks of the priority
  // set are executed, the latest host map can always be obtained.
  if (cross_priority_host_map != nullptr) {
    cross_priority_host_map_ = std::move(cross_priority_host_map);
  }

  // Ensure that we have a HostSet for the given priority.
  getOrCreateHostSet(priority, weighted_priority_health, overprovisioning_factor);
  static_cast<HostSetImpl*>(host_sets_[priority].get())
      ->updateHosts(std::move(update_hosts_params), std::move(locality_weights), hosts_added,
                    hosts_removed, weighted_priority_health, overprovisioning_factor);

  if (!batch_update_) {
    runUpdateCallbacks(hosts_added, hosts_removed);
  }
}

void PrioritySetImpl::batchHostUpdate(BatchUpdateCb& callback) {
  BatchUpdateScope scope(*this);

  // We wrap the update call with a lambda that tracks all the hosts that have been added/removed.
  callback.batchUpdate(scope);

  if (!scope.hasUpdates() &&
      Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.skip_empty_batch_host_update_callbacks")) {
    return;
  }

  // Now that all the updates have been complete, we can compute the diff.
  HostVector net_hosts_added = filterHosts(scope.all_hosts_added_, scope.all_hosts_removed_);
  HostVector net_hosts_removed = filterHosts(scope.all_hosts_removed_, scope.all_hosts_added_);

  runUpdateCallbacks(net_hosts_added, net_hosts_removed);
}

HostSetImplPtr PrioritySetImpl::createHostSet(uint32_t priority,
                                              std::optional<bool> weighted_priority_health,
                                              std::optional<uint32_t> overprovisioning_factor) {
  if (host_set_factory_ != nullptr) {
    return host_set_factory_(priority, weighted_priority_health, overprovisioning_factor);
  }
  return std::make_unique<HostSetImpl>(priority, weighted_priority_health, overprovisioning_factor);
}

void PrioritySetImpl::setHostSetFactory(HostSetFactory factory) {
  if (!host_sets_.empty()) {
    IS_ENVOY_BUG("host set factory set after host sets were created");
    return;
  }
  host_set_factory_ = factory;
}

void PrioritySetImpl::BatchUpdateScope::updateHosts(
    uint32_t priority, PrioritySet::UpdateHostsParams&& update_hosts_params,
    LocalityWeightsConstSharedPtr locality_weights, const HostVector& hosts_added,
    const HostVector& hosts_removed, std::optional<bool> weighted_priority_health,
    std::optional<uint32_t> overprovisioning_factor,
    HostLookupMapConstSharedPtr cross_priority_host_map) {
  // We assume that each call updates a different priority.
  ASSERT(!priorities_.contains(priority));
  priorities_.insert(priority);

  for (const auto& host : hosts_added) {
    all_hosts_added_.insert(host);
  }

  for (const auto& host : hosts_removed) {
    all_hosts_removed_.insert(host);
  }

  parent_.updateHosts(priority, std::move(update_hosts_params), locality_weights, hosts_added,
                      hosts_removed, weighted_priority_health, overprovisioning_factor,
                      std::move(cross_priority_host_map));
}

void MainPrioritySetImpl::updateHosts(uint32_t priority, UpdateHostsParams&& update_hosts_params,
                                      LocalityWeightsConstSharedPtr locality_weights,
                                      const HostVector& hosts_added,
                                      const HostVector& hosts_removed,
                                      std::optional<bool> weighted_priority_health,
                                      std::optional<uint32_t> overprovisioning_factor,
                                      HostLookupMapConstSharedPtr cross_priority_host_map) {
  ASSERT(cross_priority_host_map == nullptr,
         "External cross-priority host map is meaningless to MainPrioritySetImpl");
  updateCrossPriorityHostMap(priority, hosts_added, hosts_removed);

  PrioritySetImpl::updateHosts(priority, std::move(update_hosts_params), locality_weights,
                               hosts_added, hosts_removed, weighted_priority_health,
                               overprovisioning_factor);
}

void MainPrioritySetImpl::batchHostUpdate(BatchUpdateCb& callback) {
  Cleanup cleanup([this]() { pending_cross_priority_hosts_added_.clear(); });
  PrioritySetImpl::batchHostUpdate(callback);
}

HostLookupMapConstSharedPtr MainPrioritySetImpl::crossPriorityHostMap() const {
  // Check if the host set in the main thread PrioritySet has been updated. This is only pending
  // for the flat backing. The persistent backing publishes a snapshot on every update.
  if (mutable_cross_priority_host_map_ != nullptr) {
    const_cross_priority_host_map_ = std::move(mutable_cross_priority_host_map_);
    ASSERT(mutable_cross_priority_host_map_ == nullptr);
    cross_priority_host_map_ = std::make_shared<FlatHostLookupMap>(const_cross_priority_host_map_);
  }
  return cross_priority_host_map_;
}

void MainPrioritySetImpl::usePersistentCrossPriorityHostMap() {
  if (mutable_cross_priority_host_map_ != nullptr || !cross_priority_host_map_->empty()) {
    IS_ENVOY_BUG("persistent cross priority host map selected after hosts were added");
    return;
  }
  use_persistent_cross_priority_host_map_ = true;
}

void MainPrioritySetImpl::updateCrossPriorityHostMap(uint32_t priority,
                                                     const HostVector& hosts_added,
                                                     const HostVector& hosts_removed) {
  if (hosts_added.empty() && hosts_removed.empty()) {
    // No new hosts have been added and no old hosts have been removed.
    return;
  }

  if (use_persistent_cross_priority_host_map_) {
    for (const auto& host : hosts_removed) {
      const auto host_address = addressToString(host->address());
      const HostSharedPtr* existing_host = persistent_cross_priority_host_map_.find(host_address);
      // Only delete from the current priority to protect from situations where
      // the add operation was already executed and has already moved the metadata of the host
      // from a higher priority value to a lower priority value.
      if (existing_host != nullptr && (*existing_host)->priority() == priority) {
        persistent_cross_priority_host_map_.erase(host_address);
        if (!pending_cross_priority_hosts_added_.empty()) {
          if (auto pending = pending_cross_priority_hosts_added_.find(host_address);
              pending != pending_cross_priority_hosts_added_.end()) {
            persistent_cross_priority_host_map_.insert(host_address, std::move(pending->second));
            pending_cross_priority_hosts_added_.erase(pending);
          }
        }
      }
    }

    for (const auto& host : hosts_added) {
      const auto host_address = addressToString(host->address());
      if (!persistent_cross_priority_host_map_.insert(host_address, host) && batchUpdateActive()) {
        pending_cross_priority_hosts_added_.try_emplace(host_address, host);
      }
    }

    // Snapshots share structure with the map, so publishing one is O(1).
    cross_priority_host_map_ =
        std::make_shared<PersistentHostLookupMap>(persistent_cross_priority_host_map_);
    return;
  }

  // Since read_only_all_host_map_ may be shared by multiple threads, when the host set changes,
  // we cannot directly modify read_only_all_host_map_.
  if (mutable_cross_priority_host_map_ == nullptr) {
    // Copy old read only host map to mutable host map.
    mutable_cross_priority_host_map_ = std::make_shared<HostMap>(*const_cross_priority_host_map_);
  }

  for (const auto& host : hosts_removed) {
    const auto host_address = addressToString(host->address());
    const auto existing_host = mutable_cross_priority_host_map_->find(host_address);
    if (existing_host != mutable_cross_priority_host_map_->end()) {
      // Only delete from the current priority to protect from situations where
      // the add operation was already executed and has already moved the metadata of the host
      // from a higher priority value to a lower priority value.
      if (existing_host->second->priority() == priority) {
        mutable_cross_priority_host_map_->erase(existing_host);
        if (!pending_cross_priority_hosts_added_.empty()) {
          if (auto pending = pending_cross_priority_hosts_added_.find(host_address);
              pending != pending_cross_priority_hosts_added_.end()) {
            mutable_cross_priority_host_map_->emplace(host_address, std::move(pending->second));
            pending_cross_priority_hosts_added_.erase(pending);
          }
        }
      }
    }
  }

  for (const auto& host : hosts_added) {
    const auto host_address = addressToString(host->address());
    if (!mutable_cross_priority_host_map_->emplace(host_address, host).second &&
        batchUpdateActive()) {
      pending_cross_priority_hosts_added_.try_emplace(host_address, host);
    }
  }
}

DeferredCreationCompatibleClusterTrafficStats
ClusterInfoImpl::generateStats(Stats::ScopeSharedPtr scope,
                               const ClusterTrafficStatNames& stat_names, bool defer_creation) {
  return Stats::createDeferredCompatibleStats<ClusterTrafficStats>(scope, stat_names,
                                                                   defer_creation);
}

ClusterRequestResponseSizeStats ClusterInfoImpl::generateRequestResponseSizeStats(
    Stats::Scope& scope, const ClusterRequestResponseSizeStatNames& stat_names) {
  return {stat_names, scope};
}

ClusterLoadReportStats
ClusterInfoImpl::generateLoadReportStats(Stats::Scope& scope,
                                         const ClusterLoadReportStatNames& stat_names) {
  return {stat_names, scope};
}

ClusterTimeoutBudgetStats
ClusterInfoImpl::generateTimeoutBudgetStats(Stats::Scope& scope,
                                            const ClusterTimeoutBudgetStatNames& stat_names) {
  return {stat_names, scope};
}

absl::StatusOr<std::shared_ptr<const ClusterInfoImpl::HttpProtocolOptionsConfigImpl>>
createOptions(const envoy::config::cluster::v3::Cluster& config,
              std::shared_ptr<const ClusterInfoImpl::HttpProtocolOptionsConfigImpl>&& options,
              Server::Configuration::ProtocolOptionsFactoryContext& factory_context) {
  if (options) {
    return std::move(options);
  }

  if (config.protocol_selection() == envoy::config::cluster::v3::Cluster::USE_CONFIGURED_PROTOCOL) {
    // Make sure multiple protocol configurations are not present
    if (config.has_http_protocol_options() && config.has_http2_protocol_options()) {
      return absl::InvalidArgumentError(
          fmt::format("cluster: Both HTTP1 and HTTP2 options may only be "
                      "configured with non-default 'protocol_selection' values"));
    }
  }

  auto options_or_error =
      ClusterInfoImpl::HttpProtocolOptionsConfigImpl::createProtocolOptionsConfig(
          config.http_protocol_options(), config.http2_protocol_options(),
          config.common_http_protocol_options(),
          (config.has_upstream_http_protocol_options()
               ? std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>(
                     config.upstream_http_protocol_options())
               : std::nullopt),
          config.protocol_selection() ==
              envoy::config::cluster::v3::Cluster::USE_DOWNSTREAM_PROTOCOL,
          config.has_http2_protocol_options(), factory_context);
  RETURN_IF_NOT_OK_REF(options_or_error.status());
  return options_or_error.value();
}

absl::StatusOr<LegacyLbPolicyConfigHelper::Result>
LegacyLbPolicyConfigHelper::getTypedLbConfigFromLegacyProtoWithoutSubset(
    Server::Configuration::ServerFactoryContext& factory_context, const ClusterProto& cluster) {
  TypedLoadBalancerFactory* lb_factory = nullptr;

  switch (cluster.lb_policy()) {
    PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
  case ClusterProto::ROUND_ROBIN:
    lb_factory = Config::Utility::getFactoryByName<TypedLoadBalancerFactory>(
        "envoy.load_balancing_policies.round_robin");
    break;
  case ClusterProto::LEAST_REQUEST:
    lb_factory = Config::Utility::getFactoryByName<TypedLoadBalancerFactory>(
        "envoy.load_balancing_policies.least_request");
    break;
  case ClusterProto::RANDOM:
    lb_factory = Config::Utility::getFactoryByName<TypedLoadBalancerFactory>(
        "envoy.load_balancing_policies.random");
    break;
  case ClusterProto::RING_HASH:
    lb_factory = Config::Utility::getFactoryByName<TypedLoadBalancerFactory>(
        "envoy.load_balancing_policies.ring_hash");
    break;
  case ClusterProto::MAGLEV:
    lb_factory = Config::Utility::getFactoryByName<TypedLoadBalancerFactory>(
        "envoy.load_balancing_policies.maglev");
    break;
  case ClusterProto::CLUSTER_PROVIDED:
    lb_factory = Config::Utility::getFactoryByName<TypedLoadBalancerFactory>(
        "envoy.load_balancing_policies.cluster_provided");
    break;
  case ClusterProto::LOAD_BALANCING_POLICY_CONFIG:
    // 'LOAD_BALANCING_POLICY_CONFIG' should be handled by the 'configureLbPolicies'
    // function and should not reach here.
    PANIC("getTypedLbConfigFromLegacyProtoWithoutSubset: should not reach here");
    break;
  }

  if (lb_factory == nullptr) {
    return absl::InvalidArgumentError(
        fmt::format("No load balancer factory found for LB type: {}",
                    ClusterProto::LbPolicy_Name(cluster.lb_policy())));
  }

  auto lb_config_or_error = lb_factory->loadLegacy(factory_context, cluster);
  RETURN_IF_NOT_OK_REF(lb_config_or_error.status());
  return Result{lb_factory, std::move(lb_config_or_error.value())};
}

absl::StatusOr<LegacyLbPolicyConfigHelper::Result>
LegacyLbPolicyConfigHelper::getTypedLbConfigFromLegacyProto(
    Server::Configuration::ServerFactoryContext& factory_context, const ClusterProto& cluster) {
  if (!cluster.has_lb_subset_config() ||
      // Note it is possible to have a lb_subset_config without actually having any
      // subset selectors. In this case the subset load balancer should not be used.
      cluster.lb_subset_config().subset_selectors().empty()) {
    return getTypedLbConfigFromLegacyProtoWithoutSubset(factory_context, cluster);
  }

  auto* lb_factory = Config::Utility::getFactoryByName<TypedLoadBalancerFactory>(
      "envoy.load_balancing_policies.subset");
  if (lb_factory == nullptr) {
    return absl::InvalidArgumentError("No subset load balancer factory found");
  }

  auto subset_lb_config_or_error = lb_factory->loadLegacy(factory_context, cluster);
  RETURN_IF_NOT_OK_REF(subset_lb_config_or_error.status());
  return Result{lb_factory, std::move(subset_lb_config_or_error.value())};
}

using ProtocolOptionsHashMap =
    absl::flat_hash_map<std::string, ProtocolOptionsConfigConstSharedPtr>;

absl::StatusOr<std::unique_ptr<ClusterInfoImpl>> ClusterInfoImpl::create(
    Init::Manager& info, Server::Configuration::ServerFactoryContext& server_context,
    const envoy::config::cluster::v3::Cluster& config,
    const std::optional<envoy::config::core::v3::BindConfig>& bind_config, Runtime::Loader& runtime,
    TransportSocketMatcherPtr&& socket_matcher, Stats::ScopeSharedPtr&& stats_scope,
    bool added_via_api, Server::Configuration::TransportSocketFactoryContext& ctx) {
  absl::Status creation_status = absl::OkStatus();
  auto ret = std::unique_ptr<ClusterInfoImpl>(new ClusterInfoImpl(
      info, server_context, config, bind_config, runtime, std::move(socket_matcher),
      std::move(stats_scope), added_via_api, ctx, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

ClusterInfoImpl::ClusterInfoImpl(
    Init::Manager& init_manager, Server::Configuration::ServerFactoryContext& server_context,
    const envoy::config::cluster::v3::Cluster& config,
    const std::optional<envoy::config::core::v3::BindConfig>& bind_config, Runtime::Loader& runtime,
    TransportSocketMatcherPtr&& socket_matcher, Stats::ScopeSharedPtr&& stats_scope,
    bool added_via_api, Server::Configuration::TransportSocketFactoryContext& factory_context,
    absl::Status& creation_status)
    : runtime_(runtime), name_(config.name()),
      observability_name_(!config.alt_stat_name().empty()
                              ? std::make_unique<std::string>(config.alt_stat_name())
                              : nullptr),
      eds_service_name_(
          config.has_eds_cluster_config()
              ? std::make_unique<std::string>(config.eds_cluster_config().service_name())
              : nullptr),
      extension_protocol_options_(THROW_OR_RETURN_VALUE(
          parseExtensionProtocolOptions(config, factory_context), ProtocolOptionsHashMap)),
      upstream_client_codec_factory_(
          THROW_OR_RETURN_VALUE(findUpstreamHttpClientCodecFactory(extension_protocol_options_),
                                const Http::ClientCodecFactory*)),
      http_protocol_options_(THROW_OR_RETURN_VALUE(
          createOptions(config,
                        extensionProtocolOptionsTyped<HttpProtocolOptionsConfigImpl>(
                            "envoy.extensions.upstreams.http.v3.HttpProtocolOptions"),
                        factory_context),
          std::shared_ptr<const ClusterInfoImpl::HttpProtocolOptionsConfigImpl>)),
      tcp_protocol_options_(extensionProtocolOptionsTyped<TcpProtocolOptionsConfigImpl>(
          "envoy.extensions.upstreams.tcp.v3.TcpProtocolOptions")),
      max_requests_per_connection_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          http_protocol_options_->common_http_protocol_options_, max_requests_per_connection,
          config.max_requests_per_connection().value())),
      connect_timeout_(
          std::chrono::milliseconds(PROTOBUF_GET_MS_OR_DEFAULT(config, connect_timeout, 5000))),
      per_upstream_preconnect_ratio_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config.preconnect_policy(), per_upstream_preconnect_ratio, 1.0)),
      peekahead_ratio_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(config.preconnect_policy(),
                                                       predictive_preconnect_ratio, 0)),
      preconnect_enabled_matcher_(
          config.preconnect_policy().has_preconnect_enabled_metadata()
              ? std::make_unique<const Matchers::MetadataMatcher>(
                    config.preconnect_policy().preconnect_enabled_metadata(),
                    factory_context.serverFactoryContext())
              : nullptr),
      socket_matcher_(std::move(socket_matcher)), stats_scope_(std::move(stats_scope)),
      traffic_stats_(generateStats(
          stats_scope_, factory_context.serverFactoryContext().clusterManager().clusterStatNames(),
          server_context.statsConfig().enableDeferredCreationStats())),
      config_update_stats_(
          factory_context.serverFactoryContext().clusterManager().clusterConfigUpdateStatNames(),
          *stats_scope_),
      lb_stats_(factory_context.serverFactoryContext().clusterManager().clusterLbStatNames(),
                *stats_scope_),
      endpoint_stats_(
          factory_context.serverFactoryContext().clusterManager().clusterEndpointStatNames(),
          *stats_scope_),
      load_report_stats_store_(stats_scope_->symbolTable()),
      load_report_stats_(generateLoadReportStats(
          *load_report_stats_store_.rootScope(),
          factory_context.serverFactoryContext().clusterManager().clusterLoadReportStatNames())),
      host_load_updates_(
          Runtime::runtimeFeatureEnabled("envoy.restart_features.lrs_skip_idle_clusters")),
      optional_cluster_stats_(
          (config.has_track_cluster_stats() || config.track_timeout_budgets())
              ? std::make_unique<OptionalClusterStats>(
                    config, *stats_scope_, factory_context.serverFactoryContext().clusterManager())
              : nullptr),
      features_(ClusterInfoImpl::HttpProtocolOptionsConfigImpl::parseFeatures(
          config, *http_protocol_options_)),
      resource_managers_(
          config, runtime, name_, *stats_scope_,
          factory_context.serverFactoryContext().clusterManager().clusterCircuitBreakersStatNames(),
          factory_context.serverFactoryContext().mainThreadDispatcher()),
      maintenance_mode_runtime_key_(absl::StrCat("upstream.maintenance_mode.", name_)),
      upstream_local_address_selector_(THROW_OR_RETURN_VALUE(
          createUpstreamLocalAddressSelector(config, bind_config, server_context,
                                             factory_context.messageValidationVisitor(),
                                             *stats_scope_),
          Envoy::Upstream::UpstreamLocalAddressSelectorConstSharedPtr)),
      upstream_config_(config.has_upstream_config()
                           ? std::make_unique<envoy::config::core::v3::TypedExtensionConfig>(
                                 config.upstream_config())
                           : nullptr),
      metadata_(config.has_metadata()
                    ? std::make_unique<envoy::config::core::v3::Metadata>(config.metadata())
                    : nullptr),
      typed_metadata_(config.has_metadata()
                          ? std::make_unique<ClusterTypedMetadata>(config.metadata())
                          : nullptr),
      common_lb_config_(
          factory_context.serverFactoryContext().clusterManager().getCommonLbConfigPtr(
              config.common_lb_config())),
      cluster_type_(config.has_cluster_type()
                        ? std::make_unique<envoy::config::cluster::v3::Cluster::CustomClusterType>(
                              config.cluster_type())
                        : nullptr),
      http_filter_config_provider_manager_(
          Http::FilterChainUtility::createSingletonUpstreamFilterConfigProviderManager(
              server_context)),
      network_filter_config_provider_manager_(
          createSingletonUpstreamNetworkFilterConfigProviderManager(server_context)),
      upstream_context_(server_context, init_manager, *stats_scope_),
      happy_eyeballs_config_(
          config.upstream_connection_options().has_happy_eyeballs_config()
              ? std::make_unique<
                    envoy::config::cluster::v3::UpstreamConnectionOptions::HappyEyeballsConfig>(
                    config.upstream_connection_options().happy_eyeballs_config())
              : nullptr),
      lrs_report_metric_names_(!config.lrs_report_endpoint_metrics().empty()
                                   ? std::make_unique<Envoy::Orca::LrsReportMetricNames>(
                                         config.lrs_report_endpoint_metrics().begin(),
                                         config.lrs_report_endpoint_metrics().end())
                                   : nullptr),
      shadow_policies_(http_protocol_options_->shadow_policies_),
      per_connection_buffer_limit_bytes_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, per_connection_buffer_limit_bytes, 1024 * 1024)),
      buffer_high_watermark_timeout_(std::chrono::milliseconds(
          PROTOBUF_GET_MS_OR_DEFAULT(config, per_connection_buffer_high_watermark_timeout, 0))),
      max_response_headers_count_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          http_protocol_options_->common_http_protocol_options_, max_headers_count,
          runtime_.snapshot().getInteger(Http::MaxResponseHeadersCountOverrideKey,
                                         Http::DEFAULT_MAX_HEADERS_COUNT))),
      max_response_headers_kb_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          http_protocol_options_->common_http_protocol_options_, max_response_headers_kb,
          [&]() -> std::optional<uint16_t> {
            constexpr uint64_t unspecified = 0;
            uint64_t runtime_val = runtime_.snapshot().getInteger(
                Http::MaxResponseHeadersSizeOverrideKey, unspecified);
            if (runtime_val == unspecified) {
              return std::nullopt;
            }
            return runtime_val;
          }())),
      type_(config.type()),
      drain_connections_on_host_removal_(config.ignore_health_on_host_removal() ||
                                         config.eds_cluster_config().graceful_host_removal()),
      graceful_host_removal_(config.eds_cluster_config().graceful_host_removal()),
      connection_pool_per_downstream_connection_(
          config.connection_pool_per_downstream_connection()),
      // With graceful host removal, when active health checking is configured, newly added hosts
      // are excluded until their first active health check completes, so that hosts awaiting their
      // first active health check do not count towards the panic threshold, priority and locality
      // availability while the removed hosts they replace are retained.
      warm_hosts_(!config.health_checks().empty() &&
                  (common_lb_config_->ignore_new_hosts_until_first_hc() ||
                   config.eds_cluster_config().graceful_host_removal())),
      wait_for_warm_on_init_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, wait_for_warm_on_init, true)),
      set_local_interface_name_on_upstream_connections_(
          config.upstream_connection_options().set_local_interface_name_on_upstream_connections()),
      added_via_api_(added_via_api),
      per_endpoint_stats_(config.has_track_cluster_stats() &&
                          config.track_cluster_stats().per_endpoint_stats()) {
#ifdef WIN32
  if (set_local_interface_name_on_upstream_connections_) {
    creation_status = absl::InvalidArgumentError(
        "set_local_interface_name_on_upstream_connections_ cannot be set to true "
        "on Windows platforms");
    return;
  }
#endif

  if (graceful_host_removal_ && common_lb_config_->close_connections_on_host_set_change()) {
    creation_status = absl::InvalidArgumentError(
        "graceful_host_removal cannot be combined with close_connections_on_host_set_change");
    return;
  }

  // Both LoadStatsReporter interface implementations and per_endpoint_stats need to `latch()` the
  // counters, so if both are
  // configured they will interfere with each other and both get incorrect values.
  // TODO(ggreenway): Verify that bypassing virtual dispatch here was intentional
  if (ClusterInfoImpl::perEndpointStatsEnabled() &&
      server_context.bootstrap().cluster_manager().has_load_stats_config()) {
    creation_status =
        absl::InvalidArgumentError("Only one of cluster per_endpoint_stats and cluster manager "
                                   "load_stats_config can be specified");
    return;
  }

  if (config.has_max_requests_per_connection() &&
      http_protocol_options_->common_http_protocol_options_.has_max_requests_per_connection()) {
    creation_status =
        absl::InvalidArgumentError("Only one of max_requests_per_connection from Cluster or "
                                   "HttpProtocolOptions can be specified");
    return;
  }

  if (config.queuing_policies().has_pending_rq_policy()) {
    auto policy_or_error = resolvePendingRqQueuePolicy(
        config.queuing_policies().pending_rq_policy(), *stats_scope_, server_context);
    SET_AND_RETURN_IF_NOT_OK(policy_or_error.status(), creation_status);
    pending_rq_queue_policy_ = std::move(*policy_or_error);
  }

  if (config.has_load_balancing_policy() ||
      config.lb_policy() == envoy::config::cluster::v3::Cluster::LOAD_BALANCING_POLICY_CONFIG) {
    // If load_balancing_policy is set we will use it directly, ignoring lb_policy.
    SET_AND_RETURN_IF_NOT_OK(configureLbPolicies(config, upstream_context_), creation_status);
  } else {
    // If load_balancing_policy is not set, we will try to convert legacy lb_policy
    // to load_balancing_policy and use it.
    auto lb_pair =
        LegacyLbPolicyConfigHelper::getTypedLbConfigFromLegacyProto(server_context, config);
    SET_AND_RETURN_IF_NOT_OK(lb_pair.status(), creation_status);
    load_balancer_factory_ = lb_pair->factory;
    ASSERT(load_balancer_factory_ != nullptr, "null load balancer factory");
    load_balancer_config_ = std::move(lb_pair->config);
  }

  if (config.lb_subset_config().locality_weight_aware() &&
      !config.common_lb_config().has_locality_weighted_lb_config()) {
    creation_status =
        absl::InvalidArgumentError(fmt::format("Locality weight aware subset LB requires that a "
                                               "locality_weighted_lb_config be set in {}",
                                               name_));
    return;
  }

  // Use default (1h) or configured `idle_timeout`, unless it's set to 0, indicating that no
  // timeout should be used.
  std::optional<std::chrono::milliseconds> idle_timeout(std::chrono::hours(1));
  if (http_protocol_options_->common_http_protocol_options_.has_idle_timeout()) {
    idle_timeout = std::chrono::milliseconds(DurationUtil::durationToMilliseconds(
        http_protocol_options_->common_http_protocol_options_.idle_timeout()));
    if (idle_timeout.value().count() == 0) {
      idle_timeout = std::nullopt;
    }
  }
  if (idle_timeout.has_value()) {
    optional_timeouts_.set<OptionalTimeoutNames::IdleTimeout>(*idle_timeout);
  }

  // Use default (10m) or configured `tcp_pool_idle_timeout`, unless it's set to 0, indicating
  // that no timeout should be used.
  std::optional<std::chrono::milliseconds> tcp_pool_idle_timeout(std::chrono::minutes(10));
  if (tcp_protocol_options_ && tcp_protocol_options_->idleTimeout().has_value()) {
    tcp_pool_idle_timeout = tcp_protocol_options_->idleTimeout();
    if (tcp_pool_idle_timeout.value().count() == 0) {
      tcp_pool_idle_timeout = std::nullopt;
    }
  }
  if (tcp_pool_idle_timeout.has_value()) {
    optional_timeouts_.set<OptionalTimeoutNames::TcpPoolIdleTimeout>(*tcp_pool_idle_timeout);
  }

  // Use configured `max_connection_duration`, unless it's set to 0, indicating that
  // no timeout should be used. No timeout by default either.
  std::optional<std::chrono::milliseconds> max_connection_duration;
  if (http_protocol_options_->common_http_protocol_options_.has_max_connection_duration()) {
    max_connection_duration = std::chrono::milliseconds(DurationUtil::durationToMilliseconds(
        http_protocol_options_->common_http_protocol_options_.max_connection_duration()));
    if (max_connection_duration.value().count() == 0) {
      max_connection_duration = std::nullopt;
    }
  }
  if (max_connection_duration.has_value()) {
    optional_timeouts_.set<OptionalTimeoutNames::MaxConnectionDuration>(*max_connection_duration);
  }

  const std::optional<std::chrono::milliseconds> pending_rq_timeout =
      PROTOBUF_GET_OPTIONAL_MS(config.queuing_policies(), pending_rq_timeout);
  if (pending_rq_timeout.has_value()) {
    optional_timeouts_.set<OptionalTimeoutNames::PendingRqTimeout>(*pending_rq_timeout);
  }

  if (config.has_eds_cluster_config()) {
    if (config.type() != envoy::config::cluster::v3::Cluster::EDS) {
      creation_status = absl::InvalidArgumentError("eds_cluster_config set in a non-EDS cluster");
      return;
    }
  }

  // TODO(htuch): Remove this temporary workaround when we have
  // https://github.com/bufbuild/protoc-gen-validate/issues/97 resolved. This just provides
  // early validation of sanity of fields that we should catch at config ingestion.
  DurationUtil::durationToMilliseconds(common_lb_config_->update_merge_window());

  // stats_prefix passed to the upstream HTTP filter chain. upstream_context_ is already scoped to
  // "cluster.<name>.", so with the correct-stats-prefix flag enabled pass an empty prefix and the
  // filter stats land under "cluster.<name>.*". With the flag disabled, reproduce the legacy
  // stringified scope prefix, which repeats the scope prefix and preserves existing stat names.
  const std::string http_stats_prefix =
      Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.upstream_http_filters_correct_stats_prefix")
          ? EMPTY_STRING
          : stats_scope_->symbolTable().toString(stats_scope_->prefix());

  // Create upstream network filter factories
  const auto& filters = config.filters();
  ASSERT(filter_factories_.empty());
  filter_factories_.reserve(filters.size());
  for (ssize_t i = 0; i < filters.size(); i++) {
    const auto& proto_config = filters[i];
    const bool is_terminal = i == filters.size() - 1;
    ENVOY_LOG(debug, "  upstream network filter #{}:", i);

    if (proto_config.has_config_discovery()) {
      if (proto_config.has_typed_config()) {
        creation_status =
            absl::InvalidArgumentError("Only one of typed_config or config_discovery can be used");
        return;
      }

      ENVOY_LOG(debug, "      dynamic filter name: {}", proto_config.name());
      filter_factories_.push_back(
          network_filter_config_provider_manager_->createDynamicFilterConfigProvider(
              proto_config.config_discovery(), proto_config.name(), server_context,
              upstream_context_, factory_context.serverFactoryContext().clusterManager(),
              is_terminal, "network", nullptr, ""));
      continue;
    }

    ENVOY_LOG(debug, "    name: {}", proto_config.name());
    auto& factory = Config::Utility::getAndCheckFactory<
        Server::Configuration::NamedUpstreamNetworkFilterConfigFactory>(proto_config);
    auto message = factory.createEmptyConfigProto();
    SET_AND_RETURN_IF_NOT_OK(
        Config::Utility::translateOpaqueConfig(
            proto_config.typed_config(), factory_context.messageValidationVisitor(), *message),
        creation_status);
    Network::FilterFactoryCb callback =
        factory.createFilterFactoryFromProto(*message, upstream_context_);
    filter_factories_.push_back(
        network_filter_config_provider_manager_->createStaticFilterConfigProvider(
            callback, proto_config.name()));
  }

  if (http_protocol_options_) {
    if (!http_protocol_options_->http_filters_.empty()) {
      creation_status = Http::FilterChainUtility::checkUpstreamHttpFiltersList(
          http_protocol_options_->http_filters_);
      if (!creation_status.ok()) {
        return;
      }

      Http::FilterChainHelper<Server::Configuration::UpstreamFactoryContext,
                              Server::Configuration::UpstreamHttpFilterConfigFactory>
          helper(*http_filter_config_provider_manager_, upstream_context_.serverFactoryContext(),
                 factory_context.serverFactoryContext().clusterManager(), upstream_context_,
                 http_stats_prefix);
      SET_AND_RETURN_IF_NOT_OK(helper.processFilters(http_protocol_options_->http_filters_,
                                                     "upstream http", "upstream http",
                                                     http_filter_factories_),
                               creation_status);
    }
  }
}

// Configures the load balancer based on config.load_balancing_policy
absl::Status
ClusterInfoImpl::configureLbPolicies(const envoy::config::cluster::v3::Cluster& config,
                                     Server::Configuration::UpstreamFactoryContext& context) {
  // Check if load_balancing_policy is set first.
  if (!config.has_load_balancing_policy()) {
    return absl::InvalidArgumentError("cluster: field load_balancing_policy need to be set");
  }

  if (config.has_lb_subset_config()) {
    return absl::InvalidArgumentError(
        "cluster: load_balancing_policy cannot be combined with lb_subset_config");
  }

  if (config.has_common_lb_config()) {
    const auto& lb_config = config.common_lb_config();
    if (lb_config.has_zone_aware_lb_config() || lb_config.has_locality_weighted_lb_config() ||
        lb_config.has_consistent_hashing_lb_config()) {
      return absl::InvalidArgumentError(
          "cluster: load_balancing_policy cannot be combined with partial fields "
          "(zone_aware_lb_config, "
          "locality_weighted_lb_config, consistent_hashing_lb_config) of common_lb_config");
    }
  }

  absl::InlinedVector<absl::string_view, 4> missing_policies;
  for (const auto& policy : config.load_balancing_policy().policies()) {
    TypedLoadBalancerFactory* factory =
        Config::Utility::getAndCheckFactory<TypedLoadBalancerFactory>(
            policy.typed_extension_config(), /*is_optional=*/true);
    if (factory != nullptr) {
      // Load and validate the configuration.
      auto proto_message = factory->createEmptyConfigProto();
      RETURN_IF_NOT_OK(Config::Utility::translateOpaqueConfig(
          policy.typed_extension_config().typed_config(),
          context.serverFactoryContext().messageValidationVisitor(), *proto_message));

      load_balancer_factory_ = factory;
      auto lb_config_or_error = factory->createLoadBalancerConfig(context, *proto_message);
      RETURN_IF_NOT_OK_REF(lb_config_or_error.status());
      load_balancer_config_ = std::move(lb_config_or_error.value());
      break;
    }
    missing_policies.push_back(policy.typed_extension_config().name());
  }

  if (load_balancer_factory_ == nullptr) {
    return absl::InvalidArgumentError(
        fmt::format("cluster: didn't find a registered load balancer factory "
                    "implementation for cluster: '{}' with names from [{}]",
                    name_, absl::StrJoin(missing_policies, ", ")));
  }
  return absl::OkStatus();
}

ProtocolOptionsConfigConstSharedPtr
ClusterInfoImpl::extensionProtocolOptions(const std::string& name) const {
  auto i = extension_protocol_options_.find(name);
  if (i != extension_protocol_options_.end()) {
    return i->second;
  }
  return nullptr;
}

absl::StatusOr<Network::UpstreamTransportSocketFactoryPtr> createTransportSocketFactory(
    const envoy::config::cluster::v3::Cluster& config,
    Server::Configuration::TransportSocketFactoryContext& factory_context) {
  // If the cluster config doesn't have a transport socket configured, override with the default
  // transport socket implementation based on the tls_context. We copy by value first then
  // override if necessary.
  auto transport_socket = config.transport_socket();
  if (!config.has_transport_socket()) {
    envoy::extensions::transport_sockets::raw_buffer::v3::RawBuffer raw_buffer;
    std::ignore = transport_socket.mutable_typed_config()->PackFrom(raw_buffer);
    transport_socket.set_name("envoy.transport_sockets.raw_buffer");
  }

  auto& config_factory = Config::Utility::getAndCheckFactory<
      Server::Configuration::UpstreamTransportSocketConfigFactory>(transport_socket);
  ProtobufTypes::MessagePtr message = Config::Utility::translateToFactoryConfig(
      transport_socket, factory_context.messageValidationVisitor(), config_factory);
  return config_factory.createTransportSocketFactory(*message, factory_context);
}

void ClusterInfoImpl::createNetworkFilterChain(Network::Connection& connection) const {
  for (const auto& filter_config_provider : filter_factories_) {
    auto config = filter_config_provider->config();
    if (config.has_value()) {
      Network::FilterFactoryCb& factory = config.value();
      factory(connection);
    }
  }
}

std::vector<Http::Protocol>
ClusterInfoImpl::upstreamHttpProtocol(std::optional<Http::Protocol> downstream_protocol) const {
  if (downstream_protocol.has_value() &&
      features_ & Upstream::ClusterInfo::Features::USE_DOWNSTREAM_PROTOCOL) {
    if (downstream_protocol.value() == Http::Protocol::Http3 &&
        !(features_ & Upstream::ClusterInfo::Features::HTTP3)) {
      return {Http::Protocol::Http2};
    }
    // use HTTP11 since HTTP10 upstream is not supported yet.
    if (downstream_protocol.value() == Http::Protocol::Http10) {
      return {Http::Protocol::Http11};
    }
    return {downstream_protocol.value()};
  }

  if (features_ & Upstream::ClusterInfo::Features::USE_ALPN) {
    if (!(features_ & Upstream::ClusterInfo::Features::HTTP3)) {
      return {Http::Protocol::Http2, Http::Protocol::Http11};
    }
    return {Http::Protocol::Http3, Http::Protocol::Http2, Http::Protocol::Http11};
  }

  if (features_ & Upstream::ClusterInfo::Features::HTTP3) {
    return {Http::Protocol::Http3};
  }

  return {(features_ & Upstream::ClusterInfo::Features::HTTP2) ? Http::Protocol::Http2
                                                               : Http::Protocol::Http11};
}

std::optional<bool>
ClusterInfoImpl::processHttpForOutlierDetection(Http::ResponseHeaderMap& headers) const {
  if (http_protocol_options_->outlier_detection_http_error_matcher_.empty()) {
    return std::nullopt;
  }

  Extensions::Common::Matcher::Matcher::MatchStatusVector statuses;

  statuses.reserve(http_protocol_options_->outlier_detection_http_error_matcher_.size());
  statuses = Extensions::Common::Matcher::Matcher::MatchStatusVector(
      http_protocol_options_->outlier_detection_http_error_matcher_.size());
  http_protocol_options_->outlier_detection_http_error_matcher_[0]->onNewStream(statuses);

  // Run matchers.
  http_protocol_options_->outlier_detection_http_error_matcher_[0]->onHttpResponseHeaders(headers,
                                                                                          statuses);
  return http_protocol_options_->outlier_detection_http_error_matcher_[0]
      ->matchStatus(statuses)
      .matches_;
}

absl::StatusOr<bool> validateTransportSocketSupportsQuic(
    const envoy::config::core::v3::TransportSocket& transport_socket) {
  // The transport socket is valid for QUIC if it is either a QUIC transport socket,
  // or if it is a QUIC transport socket wrapped in an HTTP/1.1 proxy socket.
  if (transport_socket.name() == "envoy.transport_sockets.quic") {
    return true;
  }
  if (transport_socket.name() != "envoy.transport_sockets.http_11_proxy") {
    return false;
  }
  envoy::extensions::transport_sockets::http_11_proxy::v3::Http11ProxyUpstreamTransport
      http11_socket;
  RETURN_IF_NOT_OK(MessageUtil::unpackTo(transport_socket.typed_config(), http11_socket));
  return http11_socket.transport_socket().name() == "envoy.transport_sockets.quic";
}

ClusterImplBase::ClusterImplBase(const envoy::config::cluster::v3::Cluster& cluster,
                                 ClusterFactoryContext& cluster_context,
                                 absl::Status& creation_status, HostSetFactory host_set_factory)
    : init_manager_(fmt::format("Cluster {}", cluster.name())),
      init_watcher_("ClusterImplBase", [this]() { onInitDone(); }),
      runtime_(cluster_context.serverFactoryContext().runtime()),
      random_(cluster_context.serverFactoryContext().api().randomGenerator()),
      const_metadata_shared_pool_(Config::Metadata::getConstMetadataSharedPool(
          cluster_context.serverFactoryContext().singletonManager(),
          cluster_context.serverFactoryContext().mainThreadDispatcher())),
      const_locality_shared_pool_(LocalityPool::getConstLocalitySharedPool(
          cluster_context.serverFactoryContext().singletonManager(),
          cluster_context.serverFactoryContext().mainThreadDispatcher())),
      local_cluster_(
          cluster_context.serverFactoryContext().clusterManager().localClusterName().value_or("") ==
          cluster.name()) {
  auto& server_context = cluster_context.serverFactoryContext();

  auto stats_scope = generateStatsScope(cluster, server_context);
  transport_factory_context_ =
      std::make_unique<Server::Configuration::TransportSocketFactoryContextImpl>(
          server_context, *stats_scope, cluster_context.messageValidationVisitor());
  transport_factory_context_->setInitManager(init_manager_);

  auto socket_factory_or_error = createTransportSocketFactory(cluster, *transport_factory_context_);
  SET_AND_RETURN_IF_NOT_OK(socket_factory_or_error.status(), creation_status);
  auto* raw_factory_pointer = socket_factory_or_error.value().get();

  OptRef<const xds::type::matcher::v3::Matcher> matcher;
  if (cluster.has_transport_socket_matcher()) {
    matcher = makeOptRefFromPtr(&cluster.transport_socket_matcher());
  }
  // The cluster being replaced, if any, is still active while its successor is built on the main
  // thread, so its unchanged transport socket factories can be reused.
  const TransportSocketMatcherImpl* previous_matcher = nullptr;
  uint64_t socket_reuse_key = 0;
  if (!cluster.transport_socket_matches().empty() &&
      Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.reuse_unchanged_transport_socket_factories")) {
    socket_reuse_key = TransportSocketMatcherImpl::reuseKey(cluster);
    OptRef<const Cluster> previous_cluster =
        server_context.clusterManager().getActiveCluster(cluster.name());
    if (previous_cluster.has_value()) {
      previous_matcher = dynamic_cast<const TransportSocketMatcherImpl*>(
          &previous_cluster->info()->transportSocketMatcher());
    }
  }
  auto socket_matcher_or_error = TransportSocketMatcherImpl::create(
      cluster.transport_socket_matches(), matcher, *transport_factory_context_,
      socket_factory_or_error.value(), *stats_scope, previous_matcher, socket_reuse_key);
  SET_AND_RETURN_IF_NOT_OK(socket_matcher_or_error.status(), creation_status);
  auto socket_matcher = std::move(*socket_matcher_or_error);
  const bool matcher_supports_alpn = socket_matcher->allMatchesSupportAlpn();
  auto& dispatcher = server_context.mainThreadDispatcher();
  auto info_or_error =
      ClusterInfoImpl::create(init_manager_, server_context, cluster,
                              cluster_context.serverFactoryContext().clusterManager().bindConfig(),
                              runtime_, std::move(socket_matcher), std::move(stats_scope),
                              cluster_context.addedViaApi(), *transport_factory_context_);
  SET_AND_RETURN_IF_NOT_OK(info_or_error.status(), creation_status);
  info_ = std::shared_ptr<const ClusterInfoImpl>(
      (*info_or_error).release(), [&dispatcher](const ClusterInfoImpl* self) {
        ENVOY_LOG(trace, "Schedule destroy cluster info {}", self->name());
        dispatcher.deleteInDispatcherThread(
            std::unique_ptr<const Event::DispatcherThreadDeletable>(self));
      });

  if ((info_->features() & ClusterInfoImpl::Features::USE_ALPN)) {
    if (!raw_factory_pointer->supportsAlpn()) {
      creation_status = absl::InvalidArgumentError(
          fmt::format("ALPN configured for cluster {} which has a non-ALPN transport socket: {}",
                      cluster.name(), cluster.DebugString()));
      return;
    }
    if (!matcher_supports_alpn &&
        !runtime_.snapshot().featureEnabled(ClusterImplBase::DoNotValidateAlpnRuntimeKey, 0)) {
      creation_status = absl::InvalidArgumentError(fmt::format(
          "ALPN configured for cluster {} which has a non-ALPN transport socket matcher: {}",
          cluster.name(), cluster.DebugString()));
      return;
    }
  }

  if (info_->features() & ClusterInfoImpl::Features::HTTP3) {
#if defined(ENVOY_ENABLE_QUIC)
    absl::StatusOr<bool> supports_quic =
        validateTransportSocketSupportsQuic(cluster.transport_socket());
    SET_AND_RETURN_IF_NOT_OK(supports_quic.status(), creation_status);
    if (!*supports_quic) {
      creation_status = absl::InvalidArgumentError(
          fmt::format("HTTP3 requires a QuicUpstreamTransport transport socket: {} {}",
                      cluster.name(), cluster.transport_socket().DebugString()));
      return;
    }
#else
    creation_status = absl::InvalidArgumentError("HTTP3 configured but not enabled in the build.");
    return;
#endif
  }

  if (host_set_factory != nullptr) {
    priority_set_.setHostSetFactory(host_set_factory);
  }
  // Create the default (empty) priority set before registering callbacks to
  // avoid getting an update the first time it is accessed.
  priority_set_.getOrCreateHostSet(0);
  priority_update_cb_ = priority_set_.addPriorityUpdateCb(
      [this](uint32_t, const HostVector& hosts_added, const HostVector& hosts_removed) {
        if (!hosts_added.empty() || !hosts_removed.empty()) {
          info_->endpointStats().membership_change_.inc();
        }
        updateMembershipStats();
      });
  // Drop overload configuration parsing.
  SET_AND_RETURN_IF_NOT_OK(parseDropOverloadConfig(cluster.load_assignment()), creation_status);
}

namespace {
bool excludeBasedOnHealthFlag(const Host& host) {
  return host.healthFlagGet(Host::HealthFlag::PENDING_ACTIVE_HC) ||
         host.healthFlagGet(Host::HealthFlag::EXCLUDED_VIA_IMMEDIATE_HC_FAIL) ||
         host.healthFlagGet(Host::HealthFlag::EDS_STATUS_DRAINING);
}

} // namespace

std::tuple<HealthyHostVectorConstSharedPtr, DegradedHostVectorConstSharedPtr,
           ExcludedHostVectorConstSharedPtr>
ClusterImplBase::partitionHostList(const HostVector& hosts) {
  auto healthy_list = std::make_shared<HealthyHostVector>();
  auto degraded_list = std::make_shared<DegradedHostVector>();
  auto excluded_list = std::make_shared<ExcludedHostVector>();
  healthy_list->get().reserve(hosts.size());

  for (const auto& host : hosts) {
    const Host::Health health_status = host->coarseHealth();
    if (health_status == Host::Health::Healthy) {
      healthy_list->get().emplace_back(host);
    } else if (health_status == Host::Health::Degraded) {
      degraded_list->get().emplace_back(host);
    }
    if (excludeBasedOnHealthFlag(*host)) {
      excluded_list->get().emplace_back(host);
    }
  }

  return std::make_tuple(healthy_list, degraded_list, excluded_list);
}

std::tuple<HostsPerLocalityConstSharedPtr, HostsPerLocalityConstSharedPtr,
           HostsPerLocalityConstSharedPtr>
ClusterImplBase::partitionHostsPerLocality(const HostsPerLocality& hosts) {
  auto filtered_clones =
      hosts.filter({[](const Host& host) { return host.coarseHealth() == Host::Health::Healthy; },
                    [](const Host& host) { return host.coarseHealth() == Host::Health::Degraded; },
                    [](const Host& host) { return excludeBasedOnHealthFlag(host); }});

  return std::make_tuple(std::move(filtered_clones[0]), std::move(filtered_clones[1]),
                         std::move(filtered_clones[2]));
}

PrioritySet::UpdateHostsParams
HostSetImpl::snapshotUpdateHostsParams(HostSetSnapshotConstSharedPtr snapshot) {
  PrioritySet::UpdateHostsParams params;
  params.snapshot = std::move(snapshot);
  return params;
}

bool HostSetImpl::excludedByHealthFlags(const Host& host) { return excludeBasedOnHealthFlag(host); }

bool ClusterInfoImpl::maintenanceMode() const {
  return runtime_.snapshot().featureEnabled(maintenance_mode_runtime_key_, 0);
}

bool ClusterInfoImpl::shouldPreconnect(const Host& host) const {
  // No matcher means every host is eligible (default behavior).
  if (preconnect_enabled_matcher_ == nullptr) {
    return true;
  }
  static const auto empty_metadata = envoy::config::core::v3::Metadata::default_instance();
  const auto metadata = host.metadata();
  return preconnect_enabled_matcher_->match(metadata != nullptr ? *metadata : empty_metadata);
}

ResourceManager& ClusterInfoImpl::resourceManager(ResourcePriority priority) const {
  ASSERT(enumToInt(priority) < resource_managers_.managers_.size());
  return *resource_managers_.managers_[enumToInt(priority)];
}

void ClusterImplBase::initialize(std::function<absl::Status()> callback) {
  ASSERT(!initialization_started_);
  ASSERT(initialization_complete_callback_ == nullptr);
  initialization_complete_callback_ = callback;
  startPreInit();
}

void ClusterImplBase::onPreInitComplete() {
  // Protect against multiple calls.
  if (initialization_started_) {
    return;
  }
  initialization_started_ = true;

  ENVOY_LOG(debug, "initializing {} cluster {} completed",
            initializePhase() == InitializePhase::Primary ? "Primary" : "Secondary",
            info()->name());
  init_manager_.initialize(init_watcher_);
}

void ClusterImplBase::onInitDone() {
  info()->configUpdateStats().warming_state_.set(0);
  if (health_checker_ && pending_initialize_health_checks_ == 0) {
    health_checker_->start();
    for (auto& host_set : prioritySet().hostSetsPerPriority()) {
      for (auto& host : host_set->hosts()) {
        if (host->disableActiveHealthCheck()) {
          continue;
        }
        ++pending_initialize_health_checks_;
      }
    }
    ENVOY_LOG(debug, "Cluster onInitDone pending initialize health check count {}",
              pending_initialize_health_checks_);

    // TODO(mattklein123): Remove this callback when done.
    health_checker_->addHostCheckCompleteCb(
        [this](HostSharedPtr, HealthTransition, HealthState) -> void {
          if (pending_initialize_health_checks_ > 0 && --pending_initialize_health_checks_ == 0) {
            finishInitialization();
          }
        });
  }

  if (pending_initialize_health_checks_ == 0) {
    finishInitialization();
  }
}

void ClusterImplBase::finishInitialization() {
  ASSERT(initialization_complete_callback_ != nullptr);
  ASSERT(initialization_started_);

  // Snap a copy of the completion callback so that we can set it to nullptr to unblock
  // reloadHealthyHosts(). See that function for more info on why we do this.
  auto snapped_callback = initialization_complete_callback_;
  initialization_complete_callback_ = nullptr;

  if (health_checker_ != nullptr) {
    reloadHealthyHosts(nullptr);
  }

  // The membership gauges are shared with any earlier cluster of the same name and are only
  // written when the host set changes. A replacement cluster whose host set never changed while
  // warming (for example, still empty after a failed first DNS lookup) would otherwise keep
  // reporting the old cluster's values. Write them now, right before this cluster goes active.
  updateMembershipStats();

  if (snapped_callback != nullptr) {
    THROW_IF_NOT_OK(snapped_callback());
  }
}

void ClusterImplBase::updateMembershipStats() {
  uint32_t healthy_hosts = 0;
  uint32_t degraded_hosts = 0;
  uint32_t excluded_hosts = 0;
  uint32_t hosts = 0;
  for (const auto& host_set : prioritySet().hostSetsPerPriority()) {
    const HostCounts counts = host_set->hostCounts();
    hosts += counts.hosts;
    healthy_hosts += counts.healthy;
    degraded_hosts += counts.degraded;
    excluded_hosts += counts.excluded;
  }
  info_->endpointStats().membership_total_.set(hosts);
  info_->endpointStats().membership_healthy_.set(healthy_hosts);
  info_->endpointStats().membership_degraded_.set(degraded_hosts);
  info_->endpointStats().membership_excluded_.set(excluded_hosts);
}

absl::Status ClusterImplBase::parseDropOverloadConfig(
    const envoy::config::endpoint::v3::ClusterLoadAssignment& cluster_load_assignment) {
  // Default drop_overload_ to zero.
  drop_overload_ = UnitFloat(0);

  if (!cluster_load_assignment.has_policy()) {
    return absl::OkStatus();
  }
  const auto& policy = cluster_load_assignment.policy();
  if (policy.drop_overloads().empty()) {
    return absl::OkStatus();
  }
  if (policy.drop_overloads().size() > kDropOverloadSize) {
    return absl::InvalidArgumentError(
        fmt::format("Cluster drop_overloads config has {} categories. Envoy only support one.",
                    policy.drop_overloads().size()));
  }

  const auto& drop_percentage = policy.drop_overloads(0).drop_percentage();
  float denominator = 100;
  switch (drop_percentage.denominator()) {
  case envoy::type::v3::FractionalPercent::HUNDRED:
    denominator = 100;
    break;
  case envoy::type::v3::FractionalPercent::TEN_THOUSAND:
    denominator = 10000;
    break;
  case envoy::type::v3::FractionalPercent::MILLION:
    denominator = 1000000;
    break;
  default:
    return absl::InvalidArgumentError(fmt::format(
        "Cluster drop_overloads config denominator setting is invalid : {}. Valid range 0~2.",
        static_cast<int>(drop_percentage.denominator())));
  }

  // If DropOverloadRuntimeKey is not enabled, honor the EDS drop_overload config.
  // If it is enabled, choose the smaller one between it and the EDS config.
  float drop_ratio = float(drop_percentage.numerator()) / (denominator);
  if (drop_ratio > 1) {
    return absl::InvalidArgumentError(
        fmt::format("Cluster drop_overloads config is invalid. drop_ratio={}(Numerator {} / "
                    "Denominator {}). The valid range is 0~1.",
                    drop_ratio, drop_percentage.numerator(), denominator));
  }
  const uint64_t MAX_DROP_OVERLOAD_RUNTIME = 100;
  uint64_t drop_ratio_runtime = runtime_.snapshot().getInteger(
      ClusterImplBase::DropOverloadRuntimeKey, MAX_DROP_OVERLOAD_RUNTIME);
  if (drop_ratio_runtime > MAX_DROP_OVERLOAD_RUNTIME) {
    return absl::InvalidArgumentError(
        fmt::format("load_balancing_policy.drop_overload_limit runtime key config {} is invalid. "
                    "The valid range is 0~100",
                    drop_ratio_runtime));
  }

  drop_ratio = std::min(drop_ratio, float(drop_ratio_runtime) / float(MAX_DROP_OVERLOAD_RUNTIME));
  drop_overload_ = UnitFloat(drop_ratio);
  drop_category_ = policy.drop_overloads(0).category();
  return absl::OkStatus();
}

void ClusterImplBase::setHealthChecker(const HealthCheckerSharedPtr& health_checker) {
  ASSERT(!health_checker_);
  health_checker_ = health_checker;
  health_checker_->addHostCheckCompleteCb(
      [this](const HostSharedPtr& host, HealthTransition changed_state, HealthState) -> void {
        // If we get a health check completion that resulted in a state change, signal to
        // update the host sets on all threads.
        if (changed_state == HealthTransition::Changed) {
          reloadHealthyHosts(host);
        }
      });
}

void ClusterImplBase::setOutlierDetector(const Outlier::DetectorSharedPtr& outlier_detector) {
  if (!outlier_detector) {
    return;
  }

  outlier_detector_ = outlier_detector;
  outlier_detector_->addChangedStateCb(
      [this](const HostSharedPtr& host) -> void { reloadHealthyHosts(host); });
}

void ClusterImplBase::reloadHealthyHosts(const HostSharedPtr& host) {
  // Every time a host changes Health Check state we cause a full healthy host recalculation which
  // for expensive LBs (ring, subset, etc.) can be quite time consuming. During startup, this
  // can also block worker threads by doing this repeatedly. There is no reason to do this
  // as we will not start taking traffic until we are initialized. By blocking Health Check
  // updates while initializing we can avoid this.
  if (initialization_complete_callback_ != nullptr) {
    return;
  }

  reloadHealthyHostsHelper(host);
}

void ClusterImplBase::reloadHealthyHostsHelper(const HostSharedPtr& host) {
  const auto& host_sets = prioritySet().hostSetsPerPriority();

  // A health change re-partitions only the host's priority. A null host comes from
  // finishInitialization() and re-partitions every priority.
  if (host != nullptr &&
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.incremental_health_transition")) {
    const uint32_t priority = host->priority();
    if (priority < host_sets.size()) {
      const auto& host_set = host_sets[priority];
      prioritySet().updateHosts(
          priority,
          HostSetImpl::partitionHosts(host_set->hostsPtr(), host_set->hostsPerLocalityPtr()),
          host_set->localityWeights(), {}, {}, std::nullopt, std::nullopt);
      return;
    }
    IS_ENVOY_BUG(fmt::format("health change for host at priority {} beyond {} host sets", priority,
                             host_sets.size()));
  }

  for (size_t priority = 0; priority < host_sets.size(); ++priority) {
    const auto& host_set = host_sets[priority];
    // TODO(htuch): Can we skip these copies by exporting out const shared_ptr from HostSet?
    HostVectorConstSharedPtr hosts_copy = std::make_shared<HostVector>(host_set->hosts());

    HostsPerLocalityConstSharedPtr hosts_per_locality_copy = host_set->hostsPerLocality().clone();
    prioritySet().updateHosts(priority,
                              HostSetImpl::partitionHosts(hosts_copy, hosts_per_locality_copy),
                              host_set->localityWeights(), {}, {}, std::nullopt, std::nullopt);
  }
}

absl::StatusOr<const Network::Address::InstanceConstSharedPtr>
ClusterImplBase::resolveProtoAddress(const envoy::config::core::v3::Address& address) {
  absl::Status resolve_status;
  TRY_ASSERT_MAIN_THREAD {
    auto address_or_error = Network::Address::resolveProtoAddress(address);
    if (address_or_error.status().ok()) {
      return address_or_error.value();
    }
    resolve_status = address_or_error.status();
  }
  END_TRY
  CATCH(EnvoyException & e, { resolve_status = absl::InvalidArgumentError(e.what()); });
  if (info_->type() == envoy::config::cluster::v3::Cluster::STATIC ||
      info_->type() == envoy::config::cluster::v3::Cluster::EDS) {
    return absl::InvalidArgumentError(
        fmt::format("{}. Consider setting resolver_name or setting cluster type "
                    "to 'STRICT_DNS' or 'LOGICAL_DNS'",
                    resolve_status.message()));
  }
  return resolve_status;
}

absl::Status ClusterImplBase::validateEndpoints(
    absl::Span<const envoy::config::endpoint::v3::LocalityLbEndpoints* const> localities,
    OptRef<const PriorityState> priorities) const {
  for (const auto* endpoints : localities) {
    if (local_cluster_ && endpoints->priority() > 0) {
      return absl::InvalidArgumentError(
          fmt::format("Unexpected non-zero priority for local cluster '{}'.", info()->name()));
    }
  }

  if (priorities.has_value()) {
    OptRef<const LoadBalancerConfig> lb_config = info_->loadBalancerConfig();
    if (lb_config.has_value()) {
      return lb_config->validateEndpoints(*priorities);
    }
  }
  return absl::OkStatus();
}

ClusterInfoImpl::OptionalClusterStats::OptionalClusterStats(
    const envoy::config::cluster::v3::Cluster& config, Stats::Scope& stats_scope,
    const ClusterManager& manager)
    : timeout_budget_stats_(
          (config.track_cluster_stats().timeout_budgets() || config.track_timeout_budgets())
              ? std::make_unique<ClusterTimeoutBudgetStats>(generateTimeoutBudgetStats(
                    stats_scope, manager.clusterTimeoutBudgetStatNames()))
              : nullptr),
      request_response_size_stats_(
          (config.track_cluster_stats().request_response_sizes()
               ? std::make_unique<ClusterRequestResponseSizeStats>(generateRequestResponseSizeStats(
                     stats_scope, manager.clusterRequestResponseSizeStatNames()))
               : nullptr)) {}

ClusterInfoImpl::ResourceManagers::ResourceManagers(
    const envoy::config::cluster::v3::Cluster& config, Runtime::Loader& runtime,
    const std::string& cluster_name, Stats::Scope& stats_scope,
    const ClusterCircuitBreakersStatNames& circuit_breakers_stat_names,
    Event::Dispatcher& dispatcher)
    : circuit_breakers_stat_names_(circuit_breakers_stat_names), dispatcher_(dispatcher) {
  managers_[enumToInt(ResourcePriority::Default)] = THROW_OR_RETURN_VALUE(
      load(config, runtime, cluster_name, stats_scope, envoy::config::core::v3::DEFAULT),
      ResourceManagerImplPtr);
  managers_[enumToInt(ResourcePriority::High)] = THROW_OR_RETURN_VALUE(
      load(config, runtime, cluster_name, stats_scope, envoy::config::core::v3::HIGH),
      ResourceManagerImplPtr);
}

ClusterCircuitBreakersStats
ClusterInfoImpl::generateCircuitBreakersStats(Stats::Scope& scope, Stats::StatName prefix,
                                              bool track_remaining,
                                              const ClusterCircuitBreakersStatNames& stat_names) {
  auto make_gauge = [&stat_names, &scope, prefix](Stats::StatName stat_name) -> Stats::Gauge& {
    return Stats::Utility::gaugeFromElements(scope,
                                             {stat_names.circuit_breakers_, prefix, stat_name},
                                             Stats::Gauge::ImportMode::Accumulate);
  };

#define REMAINING_GAUGE(stat_name)                                                                 \
  track_remaining ? make_gauge(stat_name) : scope.store().nullGauge()

  return {
      make_gauge(stat_names.cx_open_),
      make_gauge(stat_names.cx_pool_open_),
      make_gauge(stat_names.rq_open_),
      make_gauge(stat_names.rq_pending_open_),
      make_gauge(stat_names.rq_retry_open_),
      REMAINING_GAUGE(stat_names.remaining_cx_),
      REMAINING_GAUGE(stat_names.remaining_cx_pools_),
      REMAINING_GAUGE(stat_names.remaining_pending_),
      REMAINING_GAUGE(stat_names.remaining_retries_),
      REMAINING_GAUGE(stat_names.remaining_rq_),
  };

#undef REMAINING_GAUGE
}

Http::Http1::CodecStats& ClusterInfoImpl::http1CodecStats() const {
  return Http::Http1::CodecStats::atomicGet(http1_codec_stats_, *stats_scope_);
}

Http::Http2::CodecStats& ClusterInfoImpl::http2CodecStats() const {
  return Http::Http2::CodecStats::atomicGet(http2_codec_stats_, *stats_scope_);
}

Http::Http3::CodecStats& ClusterInfoImpl::http3CodecStats() const {
  return Http::Http3::CodecStats::atomicGet(http3_codec_stats_, *stats_scope_);
}

#ifdef ENVOY_ENABLE_UHV
::Envoy::Http::HeaderValidatorStats&
ClusterInfoImpl::getHeaderValidatorStats(Http::Protocol protocol) const {
  switch (protocol) {
  case Http::Protocol::Http10:
  case Http::Protocol::Http11:
    return http1CodecStats();
  case Http::Protocol::Http2:
    return http2CodecStats();
  case Http::Protocol::Http3:
    return http3CodecStats();
  }
  PANIC_DUE_TO_CORRUPT_ENUM;
}
#endif

Http::ClientHeaderValidatorPtr
ClusterInfoImpl::makeHeaderValidator([[maybe_unused]] Http::Protocol protocol) const {
#ifdef ENVOY_ENABLE_UHV
  return http_protocol_options_->header_validator_factory_
             ? http_protocol_options_->header_validator_factory_->createClientHeaderValidator(
                   protocol, getHeaderValidatorStats(protocol))
             : nullptr;
#else
  return nullptr;
#endif
}

std::tuple<std::optional<double>, std::optional<uint64_t>, std::optional<uint32_t>>
ClusterInfoImpl::getRetryBudgetParams(
    const envoy::config::cluster::v3::CircuitBreakers::Thresholds& thresholds) {
  constexpr double default_budget_percent = 20.0;
  constexpr uint64_t default_budget_interval_ms = 0;
  constexpr uint32_t default_retry_concurrency = 3;

  std::optional<double> budget_percent;
  std::optional<uint64_t> budget_interval;
  std::optional<uint32_t> min_retry_concurrency;
  if (thresholds.has_retry_budget()) {
    // The budget_percent, budget_interval, and min_retry_concurrency values are only set if
    // there is a retry budget message set in the cluster config.
    budget_percent = PROTOBUF_GET_WRAPPED_OR_DEFAULT(thresholds.retry_budget(), budget_percent,
                                                     default_budget_percent);
    budget_interval = PROTOBUF_GET_MS_OR_DEFAULT(thresholds.retry_budget(), budget_interval,
                                                 default_budget_interval_ms);
    min_retry_concurrency = PROTOBUF_GET_WRAPPED_OR_DEFAULT(
        thresholds.retry_budget(), min_retry_concurrency, default_retry_concurrency);
  }
  return std::make_tuple(budget_percent, budget_interval, min_retry_concurrency);
}

SINGLETON_MANAGER_REGISTRATION(upstream_network_filter_config_provider_manager);

std::shared_ptr<UpstreamNetworkFilterConfigProviderManager>
ClusterInfoImpl::createSingletonUpstreamNetworkFilterConfigProviderManager(
    Server::Configuration::ServerFactoryContext& context) {
  return context.singletonManager().getTyped<UpstreamNetworkFilterConfigProviderManager>(
      SINGLETON_MANAGER_REGISTERED_NAME(upstream_network_filter_config_provider_manager),
      [] { return std::make_shared<Filter::UpstreamNetworkFilterConfigProviderManagerImpl>(); });
}

absl::StatusOr<ResourceManagerImplPtr>
ClusterInfoImpl::ResourceManagers::load(const envoy::config::cluster::v3::Cluster& config,
                                        Runtime::Loader& runtime, const std::string& cluster_name,
                                        Stats::Scope& stats_scope,
                                        const envoy::config::core::v3::RoutingPriority& priority) {
  uint64_t max_connections = 1024;
  uint64_t max_pending_requests = 1024;
  uint64_t max_requests = 1024;
  uint64_t max_retries = 3;
  uint64_t max_connection_pools = std::numeric_limits<uint64_t>::max();
  uint64_t max_connections_per_host = std::numeric_limits<uint64_t>::max();

  bool track_remaining = false;

  Stats::StatName priority_stat_name;
  std::string priority_name;
  switch (priority) {
    PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
  case envoy::config::core::v3::DEFAULT:
    priority_stat_name = circuit_breakers_stat_names_.default_;
    priority_name = "default";
    break;
  case envoy::config::core::v3::HIGH:
    priority_stat_name = circuit_breakers_stat_names_.high_;
    priority_name = "high";
    break;
  }

  const std::string runtime_prefix =
      fmt::format("circuit_breakers.{}.{}.", cluster_name, priority_name);

  const auto& thresholds = config.circuit_breakers().thresholds();
  const auto it = std::find_if(
      thresholds.cbegin(), thresholds.cend(),
      [priority](const envoy::config::cluster::v3::CircuitBreakers::Thresholds& threshold) {
        return threshold.priority() == priority;
      });
  const auto& per_host_thresholds = config.circuit_breakers().per_host_thresholds();
  const auto per_host_it = std::find_if(
      per_host_thresholds.cbegin(), per_host_thresholds.cend(),
      [priority](const envoy::config::cluster::v3::CircuitBreakers::Thresholds& threshold) {
        return threshold.priority() == priority;
      });

  std::optional<double> budget_percent;
  std::optional<uint64_t> budget_interval;
  std::optional<uint32_t> min_retry_concurrency;
  if (it != thresholds.cend()) {
    max_connections = PROTOBUF_GET_WRAPPED_OR_DEFAULT(*it, max_connections, max_connections);
    max_pending_requests =
        PROTOBUF_GET_WRAPPED_OR_DEFAULT(*it, max_pending_requests, max_pending_requests);
    max_requests = PROTOBUF_GET_WRAPPED_OR_DEFAULT(*it, max_requests, max_requests);
    max_retries = PROTOBUF_GET_WRAPPED_OR_DEFAULT(*it, max_retries, max_retries);
    track_remaining = it->track_remaining();
    max_connection_pools =
        PROTOBUF_GET_WRAPPED_OR_DEFAULT(*it, max_connection_pools, max_connection_pools);
    std::tie(budget_percent, budget_interval, min_retry_concurrency) =
        ClusterInfoImpl::getRetryBudgetParams(*it);
  }
  if (per_host_it != per_host_thresholds.cend()) {
    if (per_host_it->has_max_pending_requests() || per_host_it->has_max_requests() ||
        per_host_it->has_max_retries() || per_host_it->has_max_connection_pools() ||
        per_host_it->has_retry_budget()) {
      return absl::InvalidArgumentError("Unsupported field in per_host_thresholds");
    }
    if (per_host_it->has_max_connections()) {
      max_connections_per_host = per_host_it->max_connections().value();
    }
  }
  return std::make_unique<ResourceManagerImpl>(
      runtime, runtime_prefix, max_connections, max_pending_requests, max_requests, max_retries,
      max_connection_pools, max_connections_per_host,
      ClusterInfoImpl::generateCircuitBreakersStats(stats_scope, priority_stat_name,
                                                    track_remaining, circuit_breakers_stat_names_),
      budget_percent, budget_interval, min_retry_concurrency, dispatcher_);
}

PriorityStateManager::PriorityStateManager(ClusterImplBase& cluster,
                                           const LocalInfo::LocalInfo& local_info,
                                           PrioritySet::HostUpdateCb* update_cb)
    : parent_(cluster), local_info_node_(local_info.node()), update_cb_(update_cb) {}

void PriorityStateManager::initializePriorityFor(
    const envoy::config::endpoint::v3::LocalityLbEndpoints& locality_lb_endpoint) {
  const uint32_t priority = locality_lb_endpoint.priority();
  if (priority_state_.size() <= priority) {
    priority_state_.resize(priority + 1);
  }
  if (priority_state_[priority].first == nullptr) {
    priority_state_[priority].first = std::make_unique<HostVector>();
  }
  if (locality_lb_endpoint.has_locality() && locality_lb_endpoint.has_load_balancing_weight()) {
    priority_state_[priority].second[locality_lb_endpoint.locality()] =
        locality_lb_endpoint.load_balancing_weight().value();
  }
}

void PriorityStateManager::registerHostForPriority(
    const std::string& hostname, Network::Address::InstanceConstSharedPtr address,
    const std::vector<Network::Address::InstanceConstSharedPtr>& address_list,
    const envoy::config::endpoint::v3::LocalityLbEndpoints& locality_lb_endpoint,
    const envoy::config::endpoint::v3::LbEndpoint& lb_endpoint) {
  auto endpoint_metadata =
      lb_endpoint.has_metadata()
          ? parent_.constMetadataSharedPool()->getObject(lb_endpoint.metadata())
          : nullptr;
  auto locality_metadata =
      locality_lb_endpoint.has_metadata()
          ? parent_.constMetadataSharedPool()->getObject(locality_lb_endpoint.metadata())
          : nullptr;
  const auto host = std::shared_ptr<HostImpl>(THROW_OR_RETURN_VALUE(
      HostImpl::create(
          parent_.info(), hostname, address, endpoint_metadata, locality_metadata,
          lb_endpoint.load_balancing_weight().value(),
          parent_.constLocalitySharedPool()->getObject(locality_lb_endpoint.locality()),
          lb_endpoint.endpoint().health_check_config(), locality_lb_endpoint.priority(),
          lb_endpoint.health_status(), address_list, lb_endpoint.endpoint().observability_name()),
      std::unique_ptr<HostImpl>));
  registerHostForPriority(host, locality_lb_endpoint);
}

void PriorityStateManager::registerHostForPriority(
    const HostSharedPtr& host,
    const envoy::config::endpoint::v3::LocalityLbEndpoints& locality_lb_endpoint) {
  const uint32_t priority = locality_lb_endpoint.priority();
  // Should be called after initializePriorityFor.
  ASSERT(priority_state_[priority].first);
  priority_state_[priority].first->emplace_back(host);
}

void PriorityStateManager::updateClusterPrioritySet(
    const uint32_t priority, HostVectorSharedPtr&& current_hosts,
    const std::optional<HostVector>& hosts_added, const std::optional<HostVector>& hosts_removed,
    const std::optional<Upstream::Host::HealthFlag> health_checker_flag,
    std::optional<bool> weighted_priority_health, std::optional<uint32_t> overprovisioning_factor) {
  // If local locality is not defined then skip populating per locality hosts.
  const auto& local_locality = local_info_node_.locality();
  ENVOY_LOG(trace, "Local locality: {}", local_locality.DebugString());

  // For non-EDS, most likely the current hosts are from priority_state_[priority].first.
  HostVectorSharedPtr hosts(std::move(current_hosts));
  LocalityWeightsMap empty_locality_map;
  LocalityWeightsMap& locality_weights_map =
      priority_state_.size() > priority ? priority_state_[priority].second : empty_locality_map;
  ASSERT(priority_state_.size() > priority || locality_weights_map.empty());
  LocalityWeightsSharedPtr locality_weights;
  std::vector<HostVector> per_locality;

  // TODO: have the load balancing extension indicate, programmatically, whether it needs locality
  // weights, as an optimization in cases where it doesn't.
  locality_weights = std::make_shared<LocalityWeights>();

  // We use std::map to guarantee a stable ordering for zone aware routing.
  std::map<envoy::config::core::v3::Locality, HostVector, LocalityLess> hosts_per_locality;

  for (const HostSharedPtr& host : *hosts) {
    // Take into consideration when a non-EDS cluster has active health checking, i.e. to mark all
    // the hosts unhealthy (host->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC)) and then fire
    // update callbacks to start the health checking process. The endpoint with disabled active
    // health check should not be set FAILED_ACTIVE_HC here.
    if (health_checker_flag.has_value() && !host->disableActiveHealthCheck()) {
      host->healthFlagSet(health_checker_flag.value());
    }
    hosts_per_locality[host->locality()].push_back(host);
  }

  // Do we have hosts for the local locality?
  const bool non_empty_local_locality =
      local_info_node_.has_locality() && hosts_per_locality.contains(local_locality);

  // As per HostsPerLocality::get(), the per_locality vector must have the local locality hosts
  // first if non_empty_local_locality.
  if (non_empty_local_locality) {
    per_locality.emplace_back(hosts_per_locality[local_locality]);
    locality_weights->emplace_back(locality_weights_map[local_locality]);
  }

  // After the local locality hosts (if any), we place the remaining locality host groups in
  // lexicographic order. This provides a stable ordering for zone aware routing.
  for (auto& entry : hosts_per_locality) {
    if (!non_empty_local_locality || !LocalityEqualTo()(local_locality, entry.first)) {
      per_locality.emplace_back(entry.second);
      locality_weights->emplace_back(locality_weights_map[entry.first]);
    }
  }

  auto per_locality_shared =
      std::make_shared<HostsPerLocalityImpl>(std::move(per_locality), non_empty_local_locality);

  // If a batch update callback was provided, use that. Otherwise directly update
  // the PrioritySet.
  if (update_cb_ != nullptr) {
    update_cb_->updateHosts(priority, HostSetImpl::partitionHosts(hosts, per_locality_shared),
                            std::move(locality_weights), hosts_added.value_or(*hosts),
                            hosts_removed.value_or<HostVector>({}), weighted_priority_health,
                            overprovisioning_factor);
  } else {
    parent_.prioritySet().updateHosts(
        priority, HostSetImpl::partitionHosts(hosts, per_locality_shared),
        std::move(locality_weights), hosts_added.value_or(*hosts),
        hosts_removed.value_or<HostVector>({}), weighted_priority_health, overprovisioning_factor);
  }
}

bool BaseDynamicClusterImpl::updateDynamicHostList(
    const HostVector& new_hosts, HostVector& current_priority_hosts,
    HostVector& hosts_added_to_current_priority, HostVector& hosts_removed_from_current_priority,
    absl::FunctionRef<HostSharedPtr(const std::string&)> host_lookup,
    const absl::flat_hash_set<std::string>& all_new_hosts) {
  uint64_t max_host_weight = 1;

  // Did hosts change?
  //
  // Have host attributes changed the health of any endpoint? If so, we
  // rebuild the hosts vectors. We only do this if the health status of an
  // endpoint has materially changed (e.g. if previously failing active health
  // checks, we just note it's now failing EDS health status but don't rebuild).
  //
  // TODO(htuch): We can be smarter about this potentially, and not force a full
  // host set update on health status change. The way this would work is to
  // implement a HealthChecker subclass that provides thread local health
  // updates to the Cluster object. This will probably make sense to do in
  // conjunction with https://github.com/envoyproxy/envoy/issues/2874.
  bool hosts_changed = false;

  // Go through and see if the list we have is different from what we just got. If it is, we make
  // a new host list and raise a change notification. We also check for duplicates here. It's
  // possible for DNS to return the same address multiple times, and a bad EDS implementation
  // could do the same thing.

  // Keep track of hosts we see in new_hosts that we are able to match up with an existing host.
  absl::flat_hash_set<std::string> existing_hosts_for_current_priority(
      current_priority_hosts.size());
  // Keep track of hosts we're adding (or replacing)
  absl::flat_hash_set<std::string> new_hosts_for_current_priority(new_hosts.size());
  // Keep track of replaced hosts that should be removed immediately.
  absl::flat_hash_set<std::string> hosts_to_remove_immediately;
  HostVector final_hosts;
  final_hosts.reserve(new_hosts.size() + current_priority_hosts.size());
  for (const HostSharedPtr& host : new_hosts) {
    // To match a new host with an existing host means comparing their addresses.
    const auto host_address_string = addressToString(host->address());
    const HostSharedPtr existing_host = host_lookup(host_address_string);
    const bool existing_host_found = existing_host != nullptr;

    // Clear any pending deletion flag on an existing host in case it came back while it was
    // being stabilized. We will set it again below if needed.
    if (existing_host_found) {
      existing_host->healthFlagClear(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL);
    }

    // Check if in-place host update should be skipped, i.e. when the following criteria are met
    // (currently there is only one criterion, but we might add more in the future):
    // - The cluster health checker is activated and a new host is matched with the existing one,
    //   but the health check address is different.
    const bool health_check_address_changed =
        (health_checker_ != nullptr && existing_host_found &&
         *existing_host->healthCheckAddress() != *host->healthCheckAddress());
    const bool address_list_changed =
        existing_host_found && existing_host != host &&
        !addressListsEqual(existing_host->addressListOrNull(), host->addressListOrNull());
    // When address_list_changed and health_check_address_changed are both false, the health check
    // address list can only change by toggling an explicit health check address equal to the
    // primary address (switching the list between null and non-null).
    const bool health_check_address_list_changed =
        health_checker_ != nullptr && existing_host_found && existing_host != host &&
        (existing_host->sortedHealthCheckAddressListOrNull() == nullptr) !=
            (host->sortedHealthCheckAddressListOrNull() == nullptr);
    bool locality_changed = false;
    locality_changed =
        (existing_host_found && (!LocalityEqualTo()(host->locality(), existing_host->locality())));
    const bool active_health_check_flag_changed =
        (health_checker_ != nullptr && existing_host_found &&
         existing_host->disableActiveHealthCheck() != host->disableActiveHealthCheck());
    if ((locality_changed || active_health_check_flag_changed ||
         ((address_list_changed || health_check_address_list_changed) &&
          !health_check_address_changed)) &&
        health_checker_ != nullptr && !info()->drainConnectionsOnHostRemoval()) {
      hosts_to_remove_immediately.emplace(host_address_string);
    }
    const bool endpoint_hostname_changed =
        (existing_host_found && host->hostname() != existing_host->hostname());
    const bool health_check_hostname_changed =
        (existing_host_found && health_checker_ != nullptr &&
         host->hostnameForHealthChecks() != existing_host->hostnameForHealthChecks());
    const bool hostname_changed = endpoint_hostname_changed || health_check_hostname_changed;
    const bool skip_inplace_host_update = health_check_address_changed || address_list_changed ||
                                          health_check_address_list_changed || locality_changed ||
                                          active_health_check_flag_changed || hostname_changed;

    // When there is a match and we decided to do in-place update, we potentially update the
    // host's health check flag and metadata. Afterwards, the host is pushed back into the
    // final_hosts, i.e. hosts that should be preserved in the current priority.
    if (existing_host_found && !skip_inplace_host_update) {
      existing_hosts_for_current_priority.emplace(host_address_string);
      // If we find a host matched based on address, we keep it. However we do change weight
      // inline so do that here.
      if (host->weight() > max_host_weight) {
        max_host_weight = host->weight();
      }
      if (existing_host->weight() != host->weight()) {
        existing_host->weight(host->weight());
        // We do full host set rebuilds so that load balancers can do pre-computation of data
        // structures based on host weight. This may become a performance problem in certain
        // deployments so it is runtime feature guarded and may also need to be configurable
        // and/or dynamic in the future.
        hosts_changed = true;
      }

      hosts_changed |= updateEdsHealthFlag(*host, *existing_host);

      // Did metadata change? Hosts built through the metadata pool share one object when their
      // metadata serializes to the same bytes. Other hosts, such as those of DNS clusters, hold
      // their own copies, and distinct objects can still hold equal metadata, so hashes decide.
      const bool metadata_changed = host->metadata() != existing_host->metadata() &&
                                    host->metadataHash() != existing_host->metadataHash();

      if (metadata_changed) {
        // First, update the entire metadata for the endpoint.
        existing_host->metadata(host->metadata());

        // Also, given that the canary attribute of an endpoint is derived from its metadata
        // (e.g.: from envoy.lb/canary), we do a blind update here since it's cheaper than testing
        // to see if it actually changed. We must update this besides just updating the metadata,
        // because it'll be used by the router filter to compute upstream stats.
        existing_host->canary(host->canary());

        // If metadata changed, we need to rebuild. See github issue #3810.
        hosts_changed = true;
      }

      // Did the priority change?
      if (host->priority() != existing_host->priority()) {
        existing_host->priority(host->priority());
        hosts_added_to_current_priority.emplace_back(existing_host);
      }

      final_hosts.push_back(existing_host);
    } else {
      new_hosts_for_current_priority.emplace(host_address_string);
      if (host->weight() > max_host_weight) {
        max_host_weight = host->weight();
      }

      // If we are depending on a health checker, we initialize to unhealthy.
      // If there's an existing host with the same health checker, the
      // active health-status is kept.
      if (health_checker_ != nullptr && !host->disableActiveHealthCheck()) {
        if (existing_host_found && !health_check_address_changed &&
            !active_health_check_flag_changed) {
          // If there's an existing host, use the same active health-status.
          // The existing host can be marked PENDING_ACTIVE_HC or
          // ACTIVE_HC_TIMEOUT if it is also marked with FAILED_ACTIVE_HC.
          ASSERT(!existing_host->healthFlagGet(Host::HealthFlag::PENDING_ACTIVE_HC) ||
                 existing_host->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));
          ASSERT(!existing_host->healthFlagGet(Host::HealthFlag::ACTIVE_HC_TIMEOUT) ||
                 existing_host->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC));

          constexpr uint32_t active_hc_statuses_mask =
              enumToInt(Host::HealthFlag::FAILED_ACTIVE_HC) |
              enumToInt(Host::HealthFlag::DEGRADED_ACTIVE_HC) |
              enumToInt(Host::HealthFlag::PENDING_ACTIVE_HC) |
              enumToInt(Host::HealthFlag::ACTIVE_HC_TIMEOUT);

          const uint32_t existing_host_statuses = existing_host->healthFlagsGetAll();
          host->healthFlagsSetAll(existing_host_statuses & active_hc_statuses_mask);
        } else {
          // No previous known host, mark it as failed active HC.
          host->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);

          // If we want to exclude hosts until they have been health checked, mark them with
          // a flag to indicate that they have not been health checked yet.
          if (info_->warmHosts()) {
            host->healthFlagSet(Host::HealthFlag::PENDING_ACTIVE_HC);
          }
        }
      }

      final_hosts.push_back(host);
      hosts_added_to_current_priority.push_back(host);
    }
  }

  // Remove hosts from current_priority_hosts that were matched to an existing host in the
  // previous loop.
  std::erase_if(
      current_priority_hosts, [&existing_hosts_for_current_priority](const HostSharedPtr& p) {
        auto existing_itr = existing_hosts_for_current_priority.find(p->address()->asString());

        if (existing_itr != existing_hosts_for_current_priority.end()) {
          existing_hosts_for_current_priority.erase(existing_itr);
          return true;
        }

        return false;
      });

  // If we saw existing hosts during this iteration from a different priority, then we've moved
  // a host from another priority into this one, so we should mark the priority as having changed.
  if (!existing_hosts_for_current_priority.empty()) {
    hosts_changed = true;
  }

  // The remaining hosts are hosts that are not referenced in the config update. We remove them
  // from the priority if any of the following is true:
  // - Active health checking is not enabled.
  // - The removed hosts are failing active health checking OR have been explicitly marked as
  //   unhealthy by a previous EDS update. We do not count outlier as a reason to remove a host
  //   or any other future health condition that may be added so we do not use the coarseHealth()
  //   API.
  // - We have explicitly configured the cluster to remove hosts regardless of active health
  // status.
  const bool dont_remove_healthy_hosts =
      health_checker_ != nullptr && !info()->drainConnectionsOnHostRemoval();
  if (!current_priority_hosts.empty() && dont_remove_healthy_hosts) {
    std::erase_if(current_priority_hosts,
                  [&all_new_hosts, &new_hosts_for_current_priority, &hosts_to_remove_immediately,
                   &final_hosts, &max_host_weight](const HostSharedPtr& p) {
                    const auto address_string = addressToString(p->address());
                    if (hosts_to_remove_immediately.contains(address_string)) {
                      return false;
                    }

                    if (all_new_hosts.contains(address_string) &&
                        !new_hosts_for_current_priority.contains(address_string)) {
                      // If the address is being completely deleted from this priority, but is
                      // referenced from another priority, then we assume that the other
                      // priority will perform an in-place update to re-use the existing Host.
                      // We should therefore not mark it as PENDING_DYNAMIC_REMOVAL, but
                      // instead remove it immediately from this priority.
                      // Example: health check address changed and priority also changed
                      return false;
                    }

                    // PENDING_DYNAMIC_REMOVAL doesn't apply for the host with disabled active
                    // health check, the host is removed immediately from this priority.
                    if ((!(p->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC) ||
                           p->healthFlagGet(Host::HealthFlag::FAILED_EDS_HEALTH))) &&
                        !p->disableActiveHealthCheck()) {
                      if (p->weight() > max_host_weight) {
                        max_host_weight = p->weight();
                      }

                      final_hosts.push_back(p);
                      p->healthFlagSet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL);
                      return true;
                    }
                    return false;
                  });
  }

  // At this point we've accounted for all the new hosts as well the hosts that previously
  // existed in this priority.
  info_->endpointStats().max_host_weight_.set(max_host_weight);

  // Whatever remains in current_priority_hosts should be removed.
  if (!hosts_added_to_current_priority.empty() || !current_priority_hosts.empty()) {
    hosts_removed_from_current_priority = std::move(current_priority_hosts);
    hosts_changed = true;
  }

  // During the update we populated final_hosts with all the hosts that should remain
  // in the current priority, so move them back into current_priority_hosts.
  current_priority_hosts = std::move(final_hosts);
  // We return false here in the absence of EDS health status or metadata changes, because we
  // have no changes to host vector status (modulo weights). When we have EDS
  // health status or metadata changed, we return true, causing updateHosts() to fire in the
  // caller.
  return hosts_changed;
}

Network::DnsLookupFamily
getDnsLookupFamilyFromCluster(const envoy::config::cluster::v3::Cluster& cluster) {
  return DnsUtils::getDnsLookupFamilyFromEnum(cluster.dns_lookup_family());
}

void reportUpstreamCxDestroy(const Upstream::HostDescriptionConstSharedPtr& host,
                             Network::ConnectionEvent event) {
  Upstream::ClusterTrafficStats& stats = *host->cluster().trafficStats();
  stats.upstream_cx_destroy_.inc();
  if (event == Network::ConnectionEvent::RemoteClose) {
    stats.upstream_cx_destroy_remote_.inc();
  } else {
    stats.upstream_cx_destroy_local_.inc();
  }
}

void reportUpstreamCxDestroyActiveRequest(const Upstream::HostDescriptionConstSharedPtr& host,
                                          Network::ConnectionEvent event) {
  Upstream::ClusterTrafficStats& stats = *host->cluster().trafficStats();
  stats.upstream_cx_destroy_with_active_rq_.inc();
  if (event == Network::ConnectionEvent::RemoteClose) {
    stats.upstream_cx_destroy_remote_with_active_rq_.inc();
  } else {
    stats.upstream_cx_destroy_local_with_active_rq_.inc();
  }
}

Network::Address::InstanceConstSharedPtr resolveHealthCheckAddress(
    const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
    Network::Address::InstanceConstSharedPtr host_address) {
  Network::Address::InstanceConstSharedPtr health_check_address;
  const auto& port_value = health_check_config.port_value();
  if (health_check_config.has_address()) {
    auto address_or_error = Network::Address::resolveProtoAddress(health_check_config.address());
    THROW_IF_NOT_OK_REF(address_or_error.status());
    auto address = address_or_error.value();
    health_check_address =
        port_value == 0 ? address : Network::Utility::getAddressWithPort(*address, port_value);
  } else {
    health_check_address = (port_value == 0 || !host_address->ip())
                               ? host_address
                               : Network::Utility::getAddressWithPort(*host_address, port_value);
  }
  return health_check_address;
}

} // namespace Upstream
} // namespace Envoy

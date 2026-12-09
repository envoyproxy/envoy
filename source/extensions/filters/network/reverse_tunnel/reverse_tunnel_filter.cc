#include "source/extensions/filters/network/reverse_tunnel/reverse_tunnel_filter.h"

#include "envoy/buffer/buffer.h"
#include "envoy/config/core/v3/substitution_format_string.pb.h"
#include "envoy/extensions/clusters/reverse_connection/v3/reverse_connection.pb.h"
#include "envoy/formatter/http_formatter_context.h"
#include "envoy/network/connection.h"
#include "envoy/server/overload/overload_manager.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/assert.h"
#include "source/common/common/macros.h"
#include "source/common/config/utility.h"
#include "source/common/formatter/substitution_format_string.h"
#include "source/common/formatter/substitution_formatter.h"
#include "source/common/http/codes.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/network/connection_socket_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_protos.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/reverse_connection_utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/http1/http1_handshake_responder.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor_extension.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/upstream_socket_manager.h"
#include "source/server/generic_factory_context.h"

#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/strip.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace ReverseTunnel {

namespace {

// Rejection body for an identifier carrying the tenant delimiter, built once.
const std::string& tenantDelimiterRejectionBody() {
  CONSTRUCT_ON_FIRST_USE(std::string,
                         fmt::format("Reverse tunnel identifiers must not contain '{}' when tenant "
                                     "isolation is enabled",
                                     ReverseTunnelFilterConfig::tenantDelimiter()));
}

// Where an onboarding listener's identity binding reads the identity it compares with the
// handshake's own claim.
enum class IdentitySource {
  // Anything else, such as the handshake's own headers or a fixed string.
  Unsupported,
  // Dynamic metadata or filter state, verified only when the filter or hop that set it verified
  // the peer.
  MetadataOrFilterState,
  // The peer certificate, verified only when its validation passed.
  PeerCertificate,
};

// An allowlist, so a new command operator, or a form of one that falls back to another source,
// is refused until it is reviewed. A length suffix, a composite string and every other operator
// are Unsupported.
IdentitySource identitySource(absl::string_view format) {
  for (const absl::string_view peer_operator :
       {"%DOWNSTREAM_PEER_URI_SAN%", "%DOWNSTREAM_PEER_DNS_SAN%", "%DOWNSTREAM_PEER_SUBJECT%"}) {
    if (format == peer_operator) {
      return IdentitySource::PeerCertificate;
    }
  }
  for (const absl::string_view prefix : {"%DYNAMIC_METADATA(", "%FILTER_STATE("}) {
    absl::string_view argument = format;
    if (absl::ConsumePrefix(&argument, prefix) && absl::ConsumeSuffix(&argument, ")%") &&
        !argument.empty() && argument.find_first_of("()%") == absl::string_view::npos) {
      return IdentitySource::MetadataOrFilterState;
    }
  }
  return IdentitySource::Unsupported;
}

constexpr absl::string_view kReloadableFeaturesPrefix = "envoy.reloadable_features.";
constexpr absl::string_view kRestartFeaturesPrefix = "envoy.restart_features.";
// The stats prefix of a filter chain built with its listener, rather than one delivered by filter
// chain discovery, whose prefix is "filter_chain.<name>.".
constexpr absl::string_view kListenerStatsPrefix = "listener.";

// True when the format may read the peer certificate. The peer operators, CEL's connection peer
// attributes and a COALESCE over a peer operator all name a peer, so this matches "peer" in any
// case and fails closed on a format that only mentions one.
bool readsPeerCertificate(absl::string_view format) {
  return absl::StrContainsIgnoreCase(format, "peer");
}

} // namespace

// Stats helper implementation.
ReverseTunnelFilter::ReverseTunnelStats
ReverseTunnelFilter::ReverseTunnelStats::generateStats(const std::string& prefix,
                                                       Stats::Scope& scope) {
  return {ALL_REVERSE_TUNNEL_HANDSHAKE_STATS(POOL_COUNTER_PREFIX(scope, prefix))};
}

// ReverseTunnelFilterConfig implementation.
absl::StatusOr<std::shared_ptr<ReverseTunnelFilterConfig>> ReverseTunnelFilterConfig::create(
    const envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel& proto_config,
    Server::Configuration::FactoryContext& context, JwksFetcherFactory create_fetcher_fn) {
  // A custom handshake may frame the tunnel in ways that onboarding's first write would break.
  if (proto_config.has_onboarding() && proto_config.has_custom_handshake()) {
    return absl::InvalidArgumentError(
        "reverse_tunnel: onboarding cannot be set together with custom_handshake");
  }

  Formatter::FormatterConstSharedPtr node_id_formatter;
  Formatter::FormatterConstSharedPtr cluster_id_formatter;
  Formatter::FormatterConstSharedPtr tenant_id_formatter;

  // Create formatters for validation if configured.
  if (proto_config.has_validation()) {
    Server::GenericFactoryContextImpl generic_context(context.serverFactoryContext(),
                                                      context.messageValidationVisitor());

    const auto& validation = proto_config.validation();

    // Create node_id formatter if configured.
    if (!validation.node_id_format().empty()) {
      envoy::config::core::v3::SubstitutionFormatString node_id_format_config;
      node_id_format_config.mutable_text_format_source()->set_inline_string(
          validation.node_id_format());

      auto formatter_or_error = Formatter::SubstitutionFormatStringUtils::fromProtoConfig(
          node_id_format_config, generic_context);
      if (!formatter_or_error.ok()) {
        return absl::InvalidArgumentError(fmt::format("Failed to parse node_id_format: {}",
                                                      formatter_or_error.status().message()));
      }
      node_id_formatter = std::move(formatter_or_error.value());
    }

    // Create cluster_id formatter if configured.
    if (!validation.cluster_id_format().empty()) {
      envoy::config::core::v3::SubstitutionFormatString cluster_id_format_config;
      cluster_id_format_config.mutable_text_format_source()->set_inline_string(
          validation.cluster_id_format());

      auto formatter_or_error = Formatter::SubstitutionFormatStringUtils::fromProtoConfig(
          cluster_id_format_config, generic_context);
      if (!formatter_or_error.ok()) {
        return absl::InvalidArgumentError(fmt::format("Failed to parse cluster_id_format: {}",
                                                      formatter_or_error.status().message()));
      }
      cluster_id_formatter = std::move(formatter_or_error.value());
    }

    // Create tenant_id formatter if configured.
    if (!validation.tenant_id_format().empty()) {
      envoy::config::core::v3::SubstitutionFormatString tenant_id_format_config;
      tenant_id_format_config.mutable_text_format_source()->set_inline_string(
          validation.tenant_id_format());

      auto formatter_or_error = Formatter::SubstitutionFormatStringUtils::fromProtoConfig(
          tenant_id_format_config, generic_context);
      if (!formatter_or_error.ok()) {
        return absl::InvalidArgumentError(fmt::format("Failed to parse tenant_id_format: {}",
                                                      formatter_or_error.status().message()));
      }
      tenant_id_formatter = std::move(formatter_or_error.value());
    }
  }

  // Build the JWT handshake validator if it is configured. This runs here rather than in the
  // constructor so that a bad configuration fails at config load time.
  JwtHandshakeValidatorPtr jwt_validator;
  if (proto_config.has_jwt_validator()) {
    auto validator_or_error = JwtHandshakeValidator::create(proto_config.jwt_validator(), context,
                                                            std::move(create_fetcher_fn));
    if (!validator_or_error.ok()) {
      return validator_or_error.status();
    }
    jwt_validator = std::move(validator_or_error.value());
  }

  // Select the responder handshake. The top-level framing fields configure the built-in HTTP/1
  // handshake and may not be mixed with a custom handshake.
  Bootstrap::ReverseConnection::ResponderHandshakeConfiguratorConstSharedPtr handshake_configurator;
  if (proto_config.has_custom_handshake()) {
    if (!proto_config.request_path().empty() ||
        proto_config.request_method() != envoy::config::core::v3::METHOD_UNSPECIFIED ||
        proto_config.use_http_upgrade()) {
      return absl::InvalidArgumentError(
          "reverse_tunnel: custom_handshake cannot be set together with request_path, "
          "request_method, or use_http_upgrade");
    }
    auto* factory = Config::Utility::getFactory<
        Bootstrap::ReverseConnection::ResponderHandshakeConfiguratorFactory>(
        proto_config.custom_handshake());
    if (factory == nullptr) {
      return absl::InvalidArgumentError(
          fmt::format("reverse_tunnel: no responder handshake is registered for the type '{}'",
                      proto_config.custom_handshake().typed_config().type_url()));
    }
    auto typed_config =
        Config::Utility::translateAnyToFactoryConfig(proto_config.custom_handshake().typed_config(),
                                                     context.messageValidationVisitor(), *factory);
    auto custom_configurator = factory->createConfigurator(*typed_config, context);
    if (!custom_configurator.ok()) {
      return custom_configurator.status();
    }
    if (custom_configurator.value() == nullptr) {
      return absl::InvalidArgumentError(
          "reverse_tunnel: the custom responder handshake returned no configurator");
    }
    handshake_configurator = std::move(custom_configurator.value());
  } else {
    handshake_configurator =
        std::make_shared<Bootstrap::ReverseConnection::Http1HandshakeResponderConfigurator>(
            Bootstrap::ReverseConnection::makeHandshakeRequestSpec(
                proto_config.request_path(), proto_config.request_method(),
                proto_config.use_http_upgrade()));
  }

  std::shared_ptr<ReverseTunnelFilterConfig> config(new ReverseTunnelFilterConfig(
      proto_config, std::move(node_id_formatter), std::move(cluster_id_formatter),
      std::move(tenant_id_formatter), std::move(jwt_validator), std::move(handshake_configurator)));
  RETURN_IF_NOT_OK(config->registerWithListener(proto_config, context));
  return config;
}

absl::Status ReverseTunnelFilterConfig::registerWithListener(
    const envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel& proto_config,
    Server::Configuration::FactoryContext& context) {
  if (!proto_config.has_onboarding()) {
    return absl::OkStatus();
  }
  // A filter chain built with its listener has the listener's stats prefix. One delivered by FCDS,
  // which several listeners can share, has a prefix of its own.
  Stats::Scope& chain_scope = context.prefixedScope();
  if (!absl::StartsWith(chain_scope.symbolTable().toString(chain_scope.prefix()),
                        kListenerStatsPrefix)) {
    return absl::InvalidArgumentError(
        "reverse_tunnel: onboarding needs a filter chain of the listener itself, not one "
        "delivered by filter chain discovery");
  }
  // A filter config built after its listener initialized, as one delivered by extension config
  // discovery is, would add its init target to an init manager that runs no more targets.
  if (context.initManager().state() != Init::Manager::State::Uninitialized) {
    return absl::InvalidArgumentError(
        "reverse_tunnel: onboarding needs a filter config built with its listener, not one "
        "delivered after the listener initialized");
  }
  const auto* acceptor = getAcceptor();
  Bootstrap::ReverseConnection::ReverseTunnelAcceptorExtension* extension =
      acceptor != nullptr ? acceptor->getExtension() : nullptr;
  RETURN_IF_NOT_OK(initOnboarding(proto_config, context, extension));
  auto registration_or_error =
      extension->onboardingRegistry()->add(onboarding_, context.initManager());
  RETURN_IF_NOT_OK_REF(registration_or_error.status());
  registration_ = std::move(registration_or_error.value());
  context.initManager().add(registration_->initTarget());
  return absl::OkStatus();
}

uint32_t ReverseTunnelFilterConfig::onTunnelAccepted() const {
  return registration_ != nullptr ? registration_->onTunnelAccepted() : 0;
}

absl::Status ReverseTunnelFilterConfig::initOnboarding(
    const envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel& proto_config,
    Server::Configuration::FactoryContext& context,
    Bootstrap::ReverseConnection::ReverseTunnelAcceptorExtension* extension) {
  const auto& onboarding = proto_config.onboarding();
  const std::string& cluster_name = onboarding.responder_cluster();
  const auto refuse = [&cluster_name](absl::string_view reason) {
    return absl::InvalidArgumentError(
        fmt::format("reverse_tunnel: onboarding into cluster '{}' {}", cluster_name, reason));
  };

  // Every onboarding listener carries a runtime switch that stops new onboarding at once.
  // Runtime::hasRuntimePrefix() leaves out envoy.reloadable_features.FLAGS_envoy_quic, so both
  // prefixes are checked here.
  const std::string& runtime_key = onboarding.enabled().runtime_key();
  if (!onboarding.has_enabled() || runtime_key.empty() ||
      absl::StartsWith(runtime_key, kReloadableFeaturesPrefix) ||
      absl::StartsWith(runtime_key, kRestartFeaturesPrefix)) {
    return refuse("needs an enabled.runtime_key that is non-empty and outside "
                  "envoy.reloadable_features. and envoy.restart_features.");
  }

  if (extension == nullptr) {
    return refuse("needs the upstream reverse_tunnel socket interface bootstrap extension");
  }

  // The tunnel's pooled connection is keyed by the node, or the tenant-scoped node under tenant
  // isolation, so the key the tunnel claims must be bound to a verified source.
  const bool tenant_isolation = extension->enableTenantIsolation();
  const IdentitySource node_source = identitySource(proto_config.validation().node_id_format());
  const IdentitySource tenant_source = identitySource(proto_config.validation().tenant_id_format());
  if ((tenant_isolation ? tenant_source : node_source) == IdentitySource::Unsupported) {
    return refuse(fmt::format(
        "needs validation.{} to be exactly one %DYNAMIC_METADATA(...)% or %FILTER_STATE(...)% "
        "operator, or one of %DOWNSTREAM_PEER_URI_SAN%, %DOWNSTREAM_PEER_DNS_SAN% and "
        "%DOWNSTREAM_PEER_SUBJECT%, with no length suffix",
        tenant_isolation ? "tenant_id_format" : "node_id_format"));
  }

  const uint32_t min_idle_per_worker =
      PROTOBUF_GET_WRAPPED_OR_DEFAULT(onboarding, min_idle_per_worker, 1);
  if (proto_config.enable_connection_limit() &&
      extension->maxConnectionsPerNode() <= min_idle_per_worker) {
    return refuse("needs max_connections_per_node above min_idle_per_worker, or no tunnel of a "
                  "node can onboard");
  }

  // A static cluster cannot be replaced over CDS, so the shape checked here is the one every
  // worker's cluster has.
  Upstream::ClusterManager& cluster_manager = context.serverFactoryContext().clusterManager();
  if (!cluster_manager.checkActiveStaticCluster(cluster_name).ok()) {
    return refuse("needs an active static cluster of that name");
  }
  const Upstream::ClusterConstOptRef cluster = cluster_manager.clusters().getCluster(cluster_name);
  if (!cluster.has_value()) {
    return refuse("needs an active static cluster of that name");
  }
  const Upstream::ClusterInfoConstSharedPtr info = cluster->info();
  const auto cluster_type = info->clusterType();
  envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig
      cluster_config;
  if (!cluster_type.has_value() || !cluster_type->typed_config().UnpackTo(&cluster_config) ||
      !cluster_config.onboarding()) {
    return refuse("needs a reverse connection cluster that sets onboarding");
  }

  // An onboarded tunnel that closes before the cluster's keepalive could have found it silent,
  // plus a second, failed, typically on an initiator that does not serve HTTP/2. The cluster's
  // factory requires the interval.
  const auto& keepalive = info->httpProtocolOptions().http2Options().connection_keepalive();
  const std::chrono::milliseconds keepalive_interval(
      DurationUtil::durationToMilliseconds(keepalive.interval()));
  const double jitter_percent = PROTOBUF_GET_WRAPPED_OR_DEFAULT(keepalive, interval_jitter, 15.0);
  const std::chrono::milliseconds failure_window =
      keepalive_interval +
      std::chrono::milliseconds(
          static_cast<int64_t>(keepalive_interval.count() * jitter_percent / 100)) +
      std::chrono::milliseconds(DurationUtil::durationToMilliseconds(keepalive.timeout())) +
      std::chrono::seconds(1);

  onboarding_ = std::make_shared<const Bootstrap::ReverseConnection::TunnelOnboardingConfig>(
      cluster_name, min_idle_per_worker, ping_interval_, failure_window,
      /* backoff_by_tenant= */ tenant_isolation && node_source == IdentitySource::Unsupported,
      std::make_unique<Runtime::FeatureFlag>(onboarding.enabled(),
                                             context.serverFactoryContext().runtime()));
  // Any binding that reads the peer certificate needs it validated, the cluster's too, since
  // requests routed by cluster identifier prefer nodes with onboarded tunnels.
  require_validated_peer_ = readsPeerCertificate(proto_config.validation().node_id_format()) ||
                            readsPeerCertificate(proto_config.validation().tenant_id_format()) ||
                            readsPeerCertificate(proto_config.validation().cluster_id_format());
  return absl::OkStatus();
}

ReverseTunnelFilterConfig::ReverseTunnelFilterConfig(
    const envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel& proto_config,
    Formatter::FormatterConstSharedPtr node_id_formatter,
    Formatter::FormatterConstSharedPtr cluster_id_formatter,
    Formatter::FormatterConstSharedPtr tenant_id_formatter, JwtHandshakeValidatorPtr jwt_validator,
    Bootstrap::ReverseConnection::ResponderHandshakeConfiguratorConstSharedPtr
        handshake_configurator)
    : ping_interval_(proto_config.has_ping_interval()
                         ? std::chrono::milliseconds(
                               DurationUtil::durationToMilliseconds(proto_config.ping_interval()))
                         : std::chrono::milliseconds(2000)),
      handshake_timeout_(proto_config.has_handshake_timeout()
                             ? std::chrono::milliseconds(DurationUtil::durationToMilliseconds(
                                   proto_config.handshake_timeout()))
                             : std::chrono::milliseconds(10000)),
      node_id_formatter_(std::move(node_id_formatter)),
      cluster_id_formatter_(std::move(cluster_id_formatter)),
      tenant_id_formatter_(std::move(tenant_id_formatter)),
      emit_dynamic_metadata_(proto_config.has_validation() &&
                             proto_config.validation().emit_dynamic_metadata()),
      dynamic_metadata_namespace_(
          proto_config.has_validation() &&
                  !proto_config.validation().dynamic_metadata_namespace().empty()
              ? proto_config.validation().dynamic_metadata_namespace()
              : "envoy.filters.network.reverse_tunnel"),
      required_cluster_name_(proto_config.required_cluster_name()),
      skip_rebalancing_(proto_config.skip_rebalancing()),
      enable_connection_limit_(proto_config.enable_connection_limit()),
      jwt_validator_(std::move(jwt_validator)),
      handshake_configurator_(std::move(handshake_configurator)) {}

ReverseTunnelFilterConfig::~ReverseTunnelFilterConfig() = default;

bool ReverseTunnelFilterConfig::validateConnectionLimit(absl::string_view node_id,
                                                        absl::string_view tenant_id) const {
  if (!enable_connection_limit_) {
    return true;
  }

  if (auto socket_manager = Bootstrap::ReverseConnection::ReverseTunnelAcceptorExtension::
          getThreadLocalSocketManager()) {
    return socket_manager->canAcceptConnection(node_id, tenant_id);
  }
  ENVOY_LOG(warn,
            "reverse_tunnel: no socket manager found with connection limit enabled, rejecting.");
  return false;
}

ReverseTunnelValidationResult ReverseTunnelFilterConfig::validateIdentifiers(
    absl::string_view node_id, absl::string_view cluster_id, absl::string_view tenant_id,
    const Http::RequestHeaderMap& request_headers,
    const StreamInfo::StreamInfo& stream_info) const {

  if (!validateConnectionLimit(node_id, tenant_id)) {
    ENVOY_LOG(debug, "reverse_tunnel: connection limit reached. node_id: {}, tenant_id: {}",
              node_id, tenant_id);
    return ReverseTunnelValidationResult::Rejected;
  }

  // If no validation configured, pass validation.
  if (!node_id_formatter_ && !cluster_id_formatter_ && !tenant_id_formatter_) {
    return ReverseTunnelValidationResult::ValidationPassed;
  }

  // Give the formatter the parsed handshake headers so validation strings can read them with
  // %REQ(...)%, and %DYNAMIC_METADATA(namespace:claim)% can pick up any JWT claims published
  // earlier in the handshake.
  const Formatter::Context context(&request_headers);

  // Each check fails closed: an empty render, or the formatter's "-" placeholder for an absent
  // value, means the configured binding could not be evaluated and must reject the handshake
  // rather than skip the check. This mirrors the consumer side, where
  // RevConCluster::LoadBalancer::chooseHost treats both values as underivable and returns
  // nullptr.
  auto binding_failed = [](const std::string& expected, absl::string_view actual) {
    return expected.empty() || expected == "-" || expected != actual;
  };

  // Validate node_id if formatter is configured.
  if (node_id_formatter_) {
    const std::string expected_node_id = node_id_formatter_->format(context, stream_info);
    if (binding_failed(expected_node_id, node_id)) {
      ENVOY_LOG(debug, "reverse_tunnel: node_id validation failed. Expected: '{}', Actual: '{}'",
                expected_node_id, node_id);
      return ReverseTunnelValidationResult::ValidationFailed;
    }
  }

  // Validate cluster_id if formatter is configured.
  if (cluster_id_formatter_) {
    const std::string expected_cluster_id = cluster_id_formatter_->format(context, stream_info);
    if (binding_failed(expected_cluster_id, cluster_id)) {
      ENVOY_LOG(debug, "reverse_tunnel: cluster_id validation failed. Expected: '{}', Actual: '{}'",
                expected_cluster_id, cluster_id);
      return ReverseTunnelValidationResult::ValidationFailed;
    }
  }

  // Validate tenant_id if formatter is configured.
  if (tenant_id_formatter_) {
    const std::string expected_tenant_id = tenant_id_formatter_->format(context, stream_info);
    if (binding_failed(expected_tenant_id, tenant_id)) {
      ENVOY_LOG(debug, "reverse_tunnel: tenant_id validation failed. Expected: '{}', Actual: '{}'",
                expected_tenant_id, tenant_id);
      return ReverseTunnelValidationResult::ValidationFailed;
    }
  }

  return ReverseTunnelValidationResult::ValidationPassed;
}

void ReverseTunnelFilterConfig::emitValidationMetadata(
    absl::string_view node_id, absl::string_view cluster_id, absl::string_view tenant_id,
    ReverseTunnelValidationResult validation_result, StreamInfo::StreamInfo& stream_info) const {
  if (!emit_dynamic_metadata_) {
    return;
  }

  Protobuf::Struct metadata;
  auto& fields = *metadata.mutable_fields();

  // Emit actual identifiers.
  fields["node_id"].set_string_value(node_id);
  fields["cluster_id"].set_string_value(cluster_id);
  fields["tenant_id"].set_string_value(tenant_id);

  // Emit validation result.
  fields["validation_result"].set_string_value(toStringView(validation_result));

  // Set dynamic metadata on the stream info.
  stream_info.setDynamicMetadata(dynamic_metadata_namespace_, metadata);

  ENVOY_LOG(trace,
            "reverse_tunnel: emitted dynamic metadata to namespace '{}': node_id={}, "
            "cluster_id={}, tenant_id={}, validation_result={}",
            dynamic_metadata_namespace_, node_id, cluster_id, tenant_id,
            toStringView(validation_result));
}

// ReverseTunnelFilter implementation.
ReverseTunnelFilter::ReverseTunnelFilter(ReverseTunnelFilterConfigSharedPtr config,
                                         Stats::Scope& stats_scope,
                                         Server::OverloadManager& overload_manager)
    : config_(std::move(config)), stats_scope_(stats_scope), overload_manager_(overload_manager),
      stats_(ReverseTunnelStats::generateStats("reverse_tunnel.handshake.", stats_scope_)) {}

Network::FilterStatus ReverseTunnelFilter::onNewConnection() {
  ENVOY_CONN_LOG(debug, "reverse_tunnel: new connection established",
                 read_callbacks_->connection());
  armHandshakeTimer();
  return Network::FilterStatus::Continue;
}

void ReverseTunnelFilter::armHandshakeTimer() {
  if (handshake_timer_ != nullptr) {
    return;
  }
  handshake_timer_ =
      read_callbacks_->connection().dispatcher().createTimer([this]() { onHandshakeTimeout(); });
  handshake_timer_->enableTimer(config_->handshakeTimeout());
}

void ReverseTunnelFilter::onHandshakeTimeout() {
  ENVOY_CONN_LOG(debug, "reverse_tunnel: handshake timed out", read_callbacks_->connection());
  stats_.timeout_.inc();
  // Release a socket duplicated in phase one but not yet registered so its fd is not leaked.
  pending_socket_.reset();
  read_callbacks_->connection().close(Network::ConnectionCloseType::NoFlush);
}

void ReverseTunnelFilter::disarmHandshakeTimer() {
  if (handshake_timer_ != nullptr) {
    handshake_timer_->disableTimer();
  }
}

Network::FilterStatus ReverseTunnelFilter::onData(Buffer::Instance& data, bool) {
  if (handshake_ == nullptr) {
    handshake_ = config_->handshakeConfigurator().createHandshake(*this);
  }
  return handshake_->onData(data);
}

void ReverseTunnelFilter::initializeReadFilterCallbacks(Network::ReadFilterCallbacks& callbacks) {
  read_callbacks_ = &callbacks;
}

Network::Connection& ReverseTunnelFilter::connection() { return read_callbacks_->connection(); }

Stats::Scope& ReverseTunnelFilter::statsScope() { return stats_scope_; }

Server::OverloadManager& ReverseTunnelFilter::overloadManager() { return overload_manager_; }

void ReverseTunnelFilter::onFramingRejection(
    Bootstrap::ReverseConnection::HandshakeFramingRejection rejection) {
  switch (rejection) {
  case Bootstrap::ReverseConnection::HandshakeFramingRejection::ParseError:
    stats_.parse_error_.inc();
    return;
  case Bootstrap::ReverseConnection::HandshakeFramingRejection::BodyRejected:
    stats_.body_rejected_.inc();
    return;
  }
  PANIC_DUE_TO_CORRUPT_ENUM;
}

void ReverseTunnelFilter::onTerminalRejection() { disarmHandshakeTimer(); }

Bootstrap::ReverseConnection::TunnelDecision
ReverseTunnelFilter::onTunnelRequest(const Bootstrap::ReverseConnection::TunnelRequest& request) {
  Network::Connection& conn = read_callbacks_->connection();
  const Bootstrap::ReverseConnection::TunnelDecision registration_failed{
      false, Http::Code::ServiceUnavailable, "Reverse tunnel registration unavailable",
      "reverse_tunnel_registration_failed"};

  if (tunnel_requested_) {
    IS_ENVOY_BUG("reverse_tunnel: second tunnel request on one connection");
    stats_.registration_failed_.inc();
    // Release a socket an earlier acceptance prepared, so its flush refuses to register it.
    pending_socket_.reset();
    return registration_failed;
  }
  tunnel_requested_ = true;

  const Bootstrap::ReverseConnection::TunnelDecision policy_decision = evaluatePolicy(request);
  if (!policy_decision.accepted) {
    return policy_decision;
  }

  // Parse the optional initiator metadata. All three are optional so older initiators that do not
  // advertise them are handled gracefully (empty values).
  int64_t initiation_time_ms = 0;
  if (request.initiation_time_ms.has_value() &&
      !absl::SimpleAtoi(*request.initiation_time_ms, &initiation_time_ms)) {
    ENVOY_CONN_LOG(warn, "reverse_tunnel: failed to parse initiation-time header value '{}'", conn,
                   *request.initiation_time_ms);
    initiation_time_ms = 0;
  }
  pending_node_id_ = std::string(request.node_id);
  pending_cluster_id_ = std::string(request.cluster_id);
  pending_tenant_id_ = std::string(request.tenant_id);
  pending_initiator_worker_id_ = std::string(request.initiator_worker_id);
  pending_initiator_connection_id_ = std::string(request.initiator_connection_id);
  pending_initiation_time_ms_ = initiation_time_ms;

  // Phase one. Duplicate the socket and resolve the registration target before responding, so a
  // tunnel that cannot be registered is answered with 503 rather than a 200 over a dropped socket.
  if (!prepareAcceptedConnectionInternal()) {
    stats_.registration_failed_.inc();
    ENVOY_CONN_LOG(debug, "reverse_tunnel: cannot register tunnel, rejecting handshake", conn);
    return registration_failed;
  }

  // Stop reading further bytes on the handshake connection so no later pipelined request is
  // dispatched while the socket is handed off.
  conn.readDisable(true);
  return {true, Http::Code::OK, "", ""};
}

Bootstrap::ReverseConnection::TunnelDecision
ReverseTunnelFilter::evaluatePolicy(const Bootstrap::ReverseConnection::TunnelRequest& request) {
  Network::Connection& conn = read_callbacks_->connection();
  const Http::RequestHeaderMap& headers = request.headers;
  const absl::string_view node_id = request.node_id;
  const absl::string_view cluster_id = request.cluster_id;
  const absl::string_view tenant_id = request.tenant_id;

  // Reject a present-but-empty tenant id the same way as a missing header. An empty tenant
  // silently disables tenant scoping when the socket is registered, since
  // maybeBuildTenantScopedIdentifier returns the bare identifier for an empty tenant, while
  // empty node and cluster ids are already rejected at registration by
  // UpstreamSocketManager::addConnectionSocket.
  if (tenant_id.empty()) {
    stats_.parse_error_.inc();
    ENVOY_CONN_LOG(debug, "reverse_tunnel: empty tenant-id header value", conn);
    return {false, Http::Code::BadRequest, "Empty tenant-id header value",
            "reverse_tunnel_empty_tenant_id"};
  }

  // Get tenant isolation setting from socket manager (configured at bootstrap level).
  bool tenant_isolation_enabled = false;
  if (auto* socket_manager = Bootstrap::ReverseConnection::ReverseTunnelAcceptorExtension::
          getThreadLocalSocketManager()) {
    tenant_isolation_enabled = socket_manager->tenantIsolationEnabled();
  }

  if (tenant_isolation_enabled) {
    const absl::string_view delimiter = ReverseTunnelFilterConfig::tenantDelimiter();
    const auto contains_delimiter = [&](absl::string_view value) -> bool {
      return value.find(delimiter) != absl::string_view::npos;
    };
    if (contains_delimiter(node_id) || contains_delimiter(cluster_id) ||
        contains_delimiter(tenant_id)) {
      stats_.parse_error_.inc();
      ENVOY_CONN_LOG(debug,
                     "reverse_tunnel: identifier contains reserved delimiter '{}' while tenant "
                     "isolation is enabled",
                     conn, delimiter);
      return {false, Http::Code::BadRequest, tenantDelimiterRejectionBody(),
              "reverse_tunnel_invalid_identifier"};
    }
  }

  // Check for upstream cluster name header and validate if required.
  if (!config_->requiredClusterName().empty()) {
    const auto upstream_cluster_vals =
        headers.get(Bootstrap::ReverseConnection::reverseTunnelUpstreamClusterNameHeader());

    if (upstream_cluster_vals.empty()) {
      stats_.parse_error_.inc();
      ENVOY_CONN_LOG(
          debug, "reverse_tunnel: missing upstream cluster name header when enforcement is enabled",
          conn);
      return {false, Http::Code::BadRequest, "Missing upstream cluster name header",
              "reverse_tunnel_missing_cluster_name_header"};
    }

    const absl::string_view upstream_cluster_name =
        upstream_cluster_vals[0]->value().getStringView();
    if (upstream_cluster_name != config_->requiredClusterName()) {
      stats_.validation_failed_.inc();
      ENVOY_CONN_LOG(debug,
                     "reverse_tunnel: upstream cluster name mismatch. Expected: '{}', Actual: '{}'",
                     conn, config_->requiredClusterName(), upstream_cluster_name);
      return {false, Http::Code::BadRequest, "Cluster name mismatch",
              "reverse_tunnel_cluster_mismatch"};
    }
  }

  // Authenticate the handshake's bearer token (if configured) before validation and before the
  // socket is registered, so a forged or expired token can never yield a usable reverse tunnel.
  // On success this publishes the verified claims as dynamic metadata for %DYNAMIC_METADATA%
  // binding in the validation block below.
  if (config_->jwtEnabled() && !config_->verifyHandshakeJwt(headers, conn.streamInfo())) {
    if (config_->jwtRequired()) {
      stats_.jwt_denied_.inc();
      ENVOY_CONN_LOG(debug, "reverse_tunnel: jwt authentication failed", conn);
      return {false, Http::Code::Unauthorized, "JWT authentication failed",
              "reverse_tunnel_jwt_denied"};
    }
    // In audit mode (allow_missing_or_failed) count what enforcement would have rejected but let
    // the handshake proceed. No claims were published, so any %DYNAMIC_METADATA% binding will not
    // match.
    stats_.jwt_would_deny_.inc();
    ENVOY_CONN_LOG(debug, "reverse_tunnel: jwt authentication failed (audit mode, allowing)", conn);
  }

  // An onboarding binding that reads the peer certificate trusts it only once it was validated.
  if (config_->requireValidatedPeer() &&
      (conn.ssl() == nullptr || !conn.ssl()->peerCertificateValidated())) {
    stats_.validation_failed_.inc();
    ENVOY_CONN_LOG(debug, "reverse_tunnel: handshake has no validated peer certificate", conn);
    return {false, Http::Code::Forbidden,
            toStringView(ReverseTunnelValidationResult::ValidationFailed),
            toStringView(ReverseTunnelValidationResult::ValidationFailed)};
  }

  // Validate node_id, cluster_id, and tenant_id if validation is configured.
  const ReverseTunnelValidationResult validation_result =
      config_->validateIdentifiers(node_id, cluster_id, tenant_id, headers, conn.streamInfo());

  // Emit validation metadata if configured.
  config_->emitValidationMetadata(node_id, cluster_id, tenant_id, validation_result,
                                  conn.streamInfo());

  if (validation_result != ReverseTunnelValidationResult::ValidationPassed) {
    if (validation_result == ReverseTunnelValidationResult::Rejected) {
      stats_.rejected_.inc();
    } else {
      stats_.validation_failed_.inc();
    }
    ENVOY_CONN_LOG(debug,
                   "reverse_tunnel: handshake denied for node '{}', cluster '{}', tenant '{}', "
                   "result: {}",
                   conn, node_id, cluster_id, tenant_id, toStringView(validation_result));
    return {false,
            validation_result == ReverseTunnelValidationResult::Rejected
                ? Http::Code::TooManyRequests
                : Http::Code::Forbidden,
            toStringView(validation_result), toStringView(validation_result)};
  }

  return {true, Http::Code::OK, "", ""};
}

bool ReverseTunnelFilter::prepareAcceptedConnectionInternal() {
  Network::Connection& connection = read_callbacks_->connection();

  // The worker-local socket manager owns the idle pool. Without it the tunnel cannot be registered.
  if (Bootstrap::ReverseConnection::ReverseTunnelAcceptorExtension::getThreadLocalSocketManager() ==
      nullptr) {
    ENVOY_CONN_LOG(debug, "reverse_tunnel: socket manager not available", connection);
    return false;
  }

  const Network::ConnectionSocketPtr& socket = connection.getSocket();
  if (!socket || !socket->isOpen()) {
    ENVOY_CONN_LOG(debug, "reverse_tunnel: original socket not available or not open", connection);
    return false;
  }

  // Duplicate the fd now so the tunnel survives the handshake connection being closed in phase two.
  Network::IoHandlePtr wrapped_handle = socket->ioHandle().duplicate();
  if (!wrapped_handle || !wrapped_handle->isOpen()) {
    ENVOY_CONN_LOG(error, "reverse_tunnel: failed to duplicate socket handle", connection);
    return false;
  }

  auto wrapped_socket = std::make_unique<Network::ConnectionSocketImpl>(
      std::move(wrapped_handle), socket->connectionInfoProvider().localAddress(),
      socket->connectionInfoProvider().remoteAddress());
  wrapped_socket->ioHandle().resetFileEvents();

  // Hold the duplicated socket until the acceptance response is flushed.
  pending_socket_ = std::move(wrapped_socket);
  return true;
}

void ReverseTunnelFilter::onAcceptanceResponseEncoded(uint64_t response_wire_bytes) {
  // The bytes-sent callback reports the byte count of each write event, not a running total, so
  // accumulate until the whole acceptance response has reached the wire before detaching the
  // tunnel. A response split across writes under backpressure would otherwise never satisfy the
  // threshold.
  read_callbacks_->connection().addBytesSentCallback(
      [this, response_wire_bytes, sent = uint64_t{0}](uint64_t bytes_sent) mutable -> bool {
        sent += bytes_sent;
        if (sent < response_wire_bytes) {
          return true;
        }
        completeAcceptedConnection();
        return false;
      });
}

void ReverseTunnelFilter::completeAcceptedConnection() {
  Network::Connection& connection = read_callbacks_->connection();

  // The handshake is complete, so stop the deadline timer.
  disarmHandshakeTimer();

  auto* socket_manager =
      Bootstrap::ReverseConnection::ReverseTunnelAcceptorExtension::getThreadLocalSocketManager();
  if (socket_manager == nullptr || pending_socket_ == nullptr) {
    // The worker-local socket manager went away between the two phases. Drop the duplicated fd.
    ENVOY_CONN_LOG(debug, "reverse_tunnel: socket manager unavailable at registration", connection);
    stats_.registration_failed_.inc();
    pending_socket_.reset();
    Bootstrap::ReverseConnection::ReverseConnectionUtility::applySslQuietClose(connection);
    connection.close(Network::ConnectionCloseType::NoFlush);
    return;
  }

  Bootstrap::ReverseConnection::ReverseConnectionUtility::applySslQuietClose(connection);

  // Convert ping interval to seconds as required by the manager API.
  const std::chrono::seconds ping_seconds =
      std::chrono::duration_cast<std::chrono::seconds>(config_->pingInterval());

  // The socket manager derives any tenant-scoped internal keys itself, so lifecycle logging keeps
  // the original node, cluster, and tenant fields.
  const bool tenant_isolation_enabled = socket_manager->tenantIsolationEnabled();
  const std::string socket_node_id =
      tenant_isolation_enabled
          ? Bootstrap::ReverseConnection::ReverseConnectionUtility::buildTenantScopedIdentifier(
                pending_tenant_id_, pending_node_id_)
          : pending_node_id_;
  const std::string socket_cluster_id =
      tenant_isolation_enabled
          ? Bootstrap::ReverseConnection::ReverseConnectionUtility::buildTenantScopedIdentifier(
                pending_tenant_id_, pending_cluster_id_)
          : pending_cluster_id_;

  // The newest onboarding config for the cluster that has accepted a tunnel onboards, so this
  // tunnel may change which one that is.
  if (const uint32_t superseded = config_->onTunnelAccepted(); superseded > 0) {
    if (auto* extension = socket_manager->getUpstreamExtension()) {
      extension->onboardingStats().onboarding_superseded_.add(superseded);
    }
    ENVOY_LOG_ONCE(warn,
                   "reverse_tunnel: a newer onboarding config took over its cluster from another, "
                   "whose parked tunnels keep RPING until they redial; see onboarding_superseded");
    ENVOY_CONN_LOG(debug, "reverse_tunnel: this onboarding config took over its cluster",
                   connection);
  }

  const int socket_fd = pending_socket_->ioHandle().fdDoNotUse();
  socket_manager->addConnectionSocket(
      pending_node_id_, pending_cluster_id_, std::move(pending_socket_), ping_seconds,
      /* rebalanced= */ config_->skipRebalancing(), pending_tenant_id_,
      pending_initiator_worker_id_, pending_initiator_connection_id_,
      /* counted_for_rebalancing= */ false, config_->onboarding());
  stats_.accepted_.inc();
  ENVOY_CONN_LOG(debug, "reverse_tunnel: registered tunnel socket for node '{}' cluster '{}'",
                 connection, pending_node_id_, pending_cluster_id_);

  if (auto extension = socket_manager->getUpstreamExtension()) {
    extension->reportConnection(socket_node_id, socket_cluster_id, pending_tenant_id_,
                                pending_initiation_time_ms_, socket_fd);
  }

  // Detach the handshake connection so the duplicated fd is the tunnel's only reader.
  connection.close(Network::ConnectionCloseType::NoFlush);
}

} // namespace ReverseTunnel
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy

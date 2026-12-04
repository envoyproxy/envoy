#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator_extension.h"

#include <algorithm>

#include "envoy/common/exception.h"
#include "envoy/event/dispatcher.h"
#include "envoy/http/codes.h"
#include "envoy/server/admin.h"
#include "envoy/server/hot_restart.h"
#include "envoy/server/instance.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/access_log/access_log_impl.h"
#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/logger.h"
#include "source/common/config/utility.h"
#include "source/common/formatter/substitution_format_string.h"
#include "source/common/formatter/substitution_formatter.h"
#include "source/common/http/headers.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/stats/utility.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_connection_io_handle.h"
#include "source/extensions/bootstrap/reverse_tunnel/http1/http1_handshake_initiator.h"
#include "source/server/generic_factory_context.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

// Static warning flag for reverse tunnel detailed stats activation.
static bool reverse_tunnel_detailed_stats_warning_logged = false;

namespace {
// Default cap on the per-host reconnect backoff when ``max_reconnect_backoff`` is unset.
constexpr uint64_t kDefaultMaxReconnectBackoffMs = 30000;
} // namespace

void AttachedTunnelsRequest::resultsReady() {
  if (admin_stream == nullptr) {
    return;
  }

  absl::flat_hash_map<std::string, size_t> tunnels;
  for (const auto& worker_map : active_tunnels) {
    for (auto& [name, count] : worker_map) {
      tunnels[std::move(name)] += count;
    }
  }

  Buffer::OwnedImpl output;
  for (auto& [name, count] : tunnels) {
    output.add(std::move(name));
    output.add(": ");
    output.add(std::to_string(count));
    output.add("\n");
  }
  admin_stream->getDecoderFilterCallbacks().encodeData(output, true);
}

ReverseTunnelInitiatorExtension::ReverseTunnelInitiatorExtension(
    Server::Configuration::ServerFactoryContext& context,
    const envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
        DownstreamReverseConnectionSocketInterface& config)
    : context_(context), config_(config),
      stat_prefix_(PROTOBUF_GET_STRING_OR_DEFAULT(config, stat_prefix, "reverse_tunnel_initiator")),
      tunnel_setup_time_(getHistogram("tunnel_setup_time", context_.scope())) {
  // Configure detailed stats flag (defaults to false).
  enable_detailed_stats_ = config.enable_detailed_stats();
  max_reconnect_backoff_ms_ =
      PROTOBUF_GET_MS_OR_DEFAULT(config, max_reconnect_backoff, kDefaultMaxReconnectBackoffMs);
  maintain_interval_ms_ = PROTOBUF_GET_MS_OR_DEFAULT(
      config, maintain_interval, ReverseConnectionUtility::kDefaultMaintainIntervalMs);
  if (config.has_custom_handshake()) {
    // A custom handshake owns its framing; the response deadline comes from its configurator.
    handshake_configurator_ = returnOrThrow(createCustomHandshakeConfigurator(config));
    handshake_timeout_ms_ = handshake_configurator_->handshakeTimeout().count();
  } else {
    // Deadline for receiving the handshake response. Defaults to 15s.
    handshake_timeout_ms_ =
        PROTOBUF_GET_MS_OR_DEFAULT(config.http_handshake(), handshake_timeout, 15000);
    Http1InitiatorFraming framing;
    if (config.has_http_handshake() && !config.http_handshake().request_path().empty()) {
      framing.request_path = config.http_handshake().request_path();
    }
    if (config.has_http_handshake()) {
      additional_headers_ = {config.http_handshake().additional_headers().begin(),
                             config.http_handshake().additional_headers().end()};
      framing.additional_headers = additional_headers_;
      framing.use_http_upgrade = config.http_handshake().use_http_upgrade();
      // The formatters that evaluate these headers are built in onServerInitialized(), once the
      // worker threads are registered with the ThreadLocal system that provider-backed formatters
      // depend on.
    }
    // HTTP/1 is the built-in handshake; it is selected here, before any socket can be created,
    // and carried on the socket config so every dial negotiates the same protocol.
    framing.formatted_headers = handshake_headers_;
    handshake_configurator_ = std::make_shared<Http1HandshakeConfigurator>(
        std::move(framing), std::chrono::milliseconds(handshake_timeout_ms_));
  }
  // Instantiate access loggers from config.
  Server::GenericFactoryContextImpl generic_context(context, context.scope(),
                                                    context.messageValidationVisitor());
  for (const auto& log_config : config.access_log()) {
    access_logs_.emplace_back(AccessLog::AccessLogFactory::fromProto(log_config, generic_context));
  }

  ENVOY_LOG(debug,
            "ReverseTunnelInitiatorExtension: creating downstream reverse connection "
            "socket interface with stat_prefix: {}, access_logs: {}",
            stat_prefix_, access_logs_.size());
}

absl::StatusOr<InitiatorHandshakeConfiguratorConstSharedPtr>
ReverseTunnelInitiatorExtension::createCustomHandshakeConfigurator(
    const envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
        DownstreamReverseConnectionSocketInterface& config) {
  if (config.has_http_handshake()) {
    return absl::InvalidArgumentError(
        "reverse_tunnel: custom_handshake cannot be set together with http_handshake");
  }
  auto& factory = Config::Utility::getAndCheckFactory<InitiatorHandshakeConfiguratorFactory>(
      config.custom_handshake());
  auto typed_config = Config::Utility::translateAnyToFactoryConfig(
      config.custom_handshake().typed_config(), context_.messageValidationVisitor(), factory);
  auto configurator = factory.createConfigurator(*typed_config, context_);
  if (!configurator.ok()) {
    return configurator.status();
  }
  if (configurator.value() == nullptr) {
    return absl::InvalidArgumentError(
        "reverse_tunnel: the custom initiator handshake returned no configurator");
  }
  // Same range as http_handshake.handshake_timeout.
  const std::chrono::milliseconds timeout = configurator.value()->handshakeTimeout();
  if (timeout <= std::chrono::milliseconds::zero() || timeout > std::chrono::seconds(300)) {
    return absl::InvalidArgumentError(fmt::format(
        "reverse_tunnel: the custom initiator handshake timeout must be in (0s, 300s], got {}ms",
        timeout.count()));
  }
  return configurator;
}

void ReverseTunnelInitiatorExtension::emitAccessLog(
    TimeSource& time_source, const std::string& event, const std::string& node_id,
    const std::string& cluster_id, const std::string& tenant_id,
    const std::string& upstream_cluster, const std::string& host_address,
    const std::string& connection_key, const std::string& worker_id,
    const std::string& connection_id, const std::string& error_message) {
  if (access_logs_.empty()) {
    return;
  }

  // Create an ephemeral StreamInfo for this log entry.
  StreamInfo::StreamInfoImpl stream_info(time_source, nullptr,
                                         StreamInfo::FilterState::LifeSpan::Connection);

  // Populate dynamic metadata with reverse tunnel identifiers and event info.
  Protobuf::Struct metadata;
  auto& fields = *metadata.mutable_fields();
  fields["event"].set_string_value(event);
  fields["node_id"].set_string_value(node_id);
  fields["cluster_id"].set_string_value(cluster_id);
  fields["tenant_id"].set_string_value(tenant_id);
  fields["upstream_cluster"].set_string_value(upstream_cluster);
  fields["host_address"].set_string_value(host_address);
  fields["connection_key"].set_string_value(connection_key);
  fields["worker_id"].set_string_value(worker_id);
  fields["connection_id"].set_string_value(connection_id);
  fields["error"].set_string_value(error_message);
  stream_info.setDynamicMetadata("envoy.reverse_tunnel.initiator", metadata);

  const Formatter::Context log_context{
      nullptr, nullptr, nullptr, {}, AccessLog::AccessLogType::NotSet};
  for (const auto& access_log : access_logs_) {
    access_log->log(log_context, stream_info);
  }
}

// ReverseTunnelInitiatorExtension implementation
void ReverseTunnelInitiatorExtension::onServerInitialized(Server::Instance& server) {
  ENVOY_LOG(debug, "ReverseTunnelInitiatorExtension::onServerInitialized");

  // Retain the server so the initiator can reach hotRestart() to gate dialing on the parent
  // being told to stop accepting new connections during a hot restart.
  server_ = &server;

  if (auto admin = server_->admin(); admin.has_value()) {
    const bool rc =
        admin->addHandler("/reverse_tunnel/tunnels",
                          "list active reverse tunnels per source cluster, node and tenant",
                          MAKE_ADMIN_HANDLER(tunnelsHandler), true, false);
    RELEASE_ASSERT(rc, "/reverse_tunnel/tunnels admin endpoint is taken");
  }

  // Provider-backed formatters (e.g. %FILE_CONTENT%, and secret/SDS-backed formatters) resolve
  // their value through a provider whose data lives in a ThreadLocal slot. That slot is populated
  // via ThreadLocal::Slot::set(), which only reaches worker threads already registered with the
  // ThreadLocal system and is not replayed for threads that register later. onServerInitialized()
  // runs after the ListenerManager has registered the worker threads, so building the formatters
  // here lets the provider's set() reach every worker thread that later assembles a handshake
  // request. Built any earlier, the slot would be populated only on the main thread and the
  // formatter would resolve to an empty value on the workers.
  if (config_.has_http_handshake() && !config_.http_handshake().formatters().empty()) {
    // These formatters come from the bootstrap, so validate them as static configuration. The
    // context's default visitor cannot be used here: onServerInitialized() runs after the
    // bootstrap has been loaded, so that visitor has already switched to the dynamic one.
    Server::GenericFactoryContextImpl formatter_context(
        context_, context_.messageValidationContext().staticValidationVisitor());
    auto command_parsers = returnOrThrow(Formatter::SubstitutionFormatStringUtils::parseFormatters(
        config_.http_handshake().formatters(), formatter_context));
    auto handshake_headers = std::make_shared<std::vector<HandshakeHeader>>();
    handshake_headers->reserve(additional_headers_.size());
    for (const auto& header : additional_headers_) {
      auto value_formatter = returnOrThrow(
          Formatter::FormatterImpl::create(header.header().value(), true, command_parsers));
      handshake_headers->push_back(HandshakeHeader{Http::LowerCaseString(header.header().key()),
                                                   header.append_action(),
                                                   std::move(value_formatter)});
    }
    handshake_headers_->headers = std::move(handshake_headers);
  }
}

bool ReverseTunnelInitiatorExtension::parentStopAcceptingRequested() {
  if (server_ == nullptr) {
    // Not yet initialized (or some unit tests): no parent to wait for, so don't defer dialing.
    return true;
  }
  return server_->hotRestart().parentStopAcceptingRequested();
}

void ReverseTunnelInitiatorExtension::onWorkerThreadInitialized() {
  ENVOY_LOG(debug, "reverse_tunnel: creating thread local slot");

  // Create thread local slot on worker thread initialization.
  tls_slot_ =
      ThreadLocal::TypedSlot<DownstreamSocketThreadLocal>::makeUnique(context_.threadLocal());

  // Set up the thread local dispatcher for each worker thread.
  tls_slot_->set([this](Event::Dispatcher& dispatcher) {
    return std::make_shared<DownstreamSocketThreadLocal>(dispatcher, context_.scope());
  });

  ENVOY_LOG(debug, "reverse_tunnel: thread local slot created successfully in worker thread");
}

DownstreamSocketThreadLocal* ReverseTunnelInitiatorExtension::getLocalRegistry() const {
  if (!tls_slot_) {
    ENVOY_LOG(error, "reverse_tunnel: no thread local slot");
    return nullptr;
  }

  if (auto opt = tls_slot_->get(); opt.has_value()) {
    return &opt.value().get();
  }

  return nullptr;
}

void ReverseTunnelInitiatorExtension::updateConnectionStats(const std::string& host_address,
                                                            const std::string& cluster_id,
                                                            const std::string& state_suffix,
                                                            bool increment) {
  // Check if detailed stats are enabled via configuration flag.
  // If detailed stats disabled, don't collect any stats and return early.
  // Stats collection can consume significant memory when the number of hosts/clusters is high.
  if (!enable_detailed_stats_) {
    return;
  }

  // Obtain the stats store.
  auto& stats_store = context_.scope();

  // Log a warning on first activation.
  if (!reverse_tunnel_detailed_stats_warning_logged) {
    ENVOY_LOG(warn, "reverse_tunnel: Detailed per-host/cluster stats are enabled. "
                    "This may consume significant memory with high host counts. "
                    "Monitor memory usage and disable if experiencing issues.");
    reverse_tunnel_detailed_stats_warning_logged = true;
  }

  // Create/update host connection stat with state suffix.
  if (!host_address.empty() && !state_suffix.empty()) {
    std::string host_stat_name =
        fmt::format("{}.host.{}.{}", stat_prefix_, host_address, state_suffix);
    Stats::StatNameManagedStorage host_stat_name_storage(host_stat_name, stats_store.symbolTable());
    auto& host_gauge = stats_store.gaugeFromStatName(host_stat_name_storage.statName(),
                                                     Stats::Gauge::ImportMode::HiddenAccumulate);
    if (increment) {
      host_gauge.inc();
      ENVOY_LOG(trace, "reverse_tunnel: incremented host stat {} to {}", host_stat_name,
                host_gauge.value());
    } else {
      host_gauge.dec();
      ENVOY_LOG(trace, "reverse_tunnel: decremented host stat {} to {}", host_stat_name,
                host_gauge.value());
    }
  }

  // Create/update cluster connection stat with state suffix.
  if (!cluster_id.empty() && !state_suffix.empty()) {
    std::string cluster_stat_name =
        fmt::format("{}.cluster.{}.{}", stat_prefix_, cluster_id, state_suffix);
    Stats::StatNameManagedStorage cluster_stat_name_storage(cluster_stat_name,
                                                            stats_store.symbolTable());
    auto& cluster_gauge = stats_store.gaugeFromStatName(cluster_stat_name_storage.statName(),
                                                        Stats::Gauge::ImportMode::HiddenAccumulate);
    if (increment) {
      cluster_gauge.inc();
      ENVOY_LOG(trace, "reverse_tunnel: incremented cluster stat {} to {}", cluster_stat_name,
                cluster_gauge.value());
    } else {
      cluster_gauge.dec();
      ENVOY_LOG(trace, "reverse_tunnel: decremented cluster stat {} to {}", cluster_stat_name,
                cluster_gauge.value());
    }
  }

  // Also update per-worker stats for debugging.
  updatePerWorkerConnectionStats(host_address, cluster_id, state_suffix, increment);
}

void ReverseTunnelInitiatorExtension::updatePerWorkerConnectionStats(
    const std::string& host_address, const std::string& cluster_id, const std::string& state_suffix,
    bool increment) {
  auto& stats_store = context_.scope();

  // Get dispatcher name from the thread local dispatcher.
  std::string dispatcher_name;
  auto* local_registry = getLocalRegistry();
  if (local_registry == nullptr) {
    ENVOY_LOG(error, "reverse_tunnel: No local registry found");
    return;
  }
  // Dispatcher name is of the form "worker_x" where x is the worker index.
  dispatcher_name = local_registry->dispatcher().name();
  ENVOY_LOG(trace, "reverse_tunnel: Updating stats for worker {}", dispatcher_name);

  // Create/update per-worker host connection stat.
  if (!host_address.empty() && !state_suffix.empty()) {
    std::string worker_host_stat_name =
        fmt::format("{}.{}.host.{}.{}", stat_prefix_, dispatcher_name, host_address, state_suffix);
    Stats::StatNameManagedStorage worker_host_stat_name_storage(worker_host_stat_name,
                                                                stats_store.symbolTable());
    auto& worker_host_gauge = stats_store.gaugeFromStatName(
        worker_host_stat_name_storage.statName(), Stats::Gauge::ImportMode::NeverImport);
    if (increment) {
      worker_host_gauge.inc();
      ENVOY_LOG(trace, "reverse_tunnel: incremented worker host stat {} to {}",
                worker_host_stat_name, worker_host_gauge.value());
    } else {
      worker_host_gauge.dec();
      ENVOY_LOG(trace, "reverse_tunnel: decremented worker host stat {} to {}",
                worker_host_stat_name, worker_host_gauge.value());
    }
  }

  // Create/update per-worker cluster connection stat.
  if (!cluster_id.empty() && !state_suffix.empty()) {
    std::string worker_cluster_stat_name =
        fmt::format("{}.{}.cluster.{}.{}", stat_prefix_, dispatcher_name, cluster_id, state_suffix);
    Stats::StatNameManagedStorage worker_cluster_stat_name_storage(worker_cluster_stat_name,
                                                                   stats_store.symbolTable());
    auto& worker_cluster_gauge = stats_store.gaugeFromStatName(
        worker_cluster_stat_name_storage.statName(), Stats::Gauge::ImportMode::NeverImport);
    if (increment) {
      worker_cluster_gauge.inc();
      ENVOY_LOG(trace, "reverse_tunnel: incremented worker cluster stat {} to {}",
                worker_cluster_stat_name, worker_cluster_gauge.value());
    } else {
      worker_cluster_gauge.dec();
      ENVOY_LOG(trace, "reverse_tunnel: decremented worker cluster stat {} to {}",
                worker_cluster_stat_name, worker_cluster_gauge.value());
    }
  }
}

absl::flat_hash_map<std::string, uint64_t>
ReverseTunnelInitiatorExtension::getCrossWorkerStatMap() {
  absl::flat_hash_map<std::string, uint64_t> stats_map;
  auto& stats_store = context_.scope();

  // Iterate through all gauges and filter for cross-worker stats only.
  // Cross-worker stats have the pattern "<stat_prefix>.host.<host_address>.<state_suffix>" or
  // "<stat_prefix>.cluster.<cluster_id>.<state_suffix>" (no dispatcher name in the middle).
  Stats::IterateFn<Stats::Gauge> gauge_callback =
      [&stats_map, this](const Stats::RefcountPtr<Stats::Gauge>& gauge) -> bool {
    const std::string& gauge_name = gauge->name();
    ENVOY_LOG(trace, "reverse_tunnel: gauge_name: {} gauge_value: {}", gauge_name, gauge->value());
    if (gauge_name.find(stat_prefix_ + ".") != std::string::npos &&
        (gauge_name.find(stat_prefix_ + ".host.") != std::string::npos ||
         gauge_name.find(stat_prefix_ + ".cluster.") != std::string::npos) &&
        gauge->used()) {
      stats_map[gauge_name] = gauge->value();
    }
    return true;
  };
  stats_store.iterate(gauge_callback);

  ENVOY_LOG(debug,
            "reverse_tunnel: collected {} stats for reverse connections across all "
            "worker threads",
            stats_map.size());

  return stats_map;
}

std::pair<std::vector<std::string>, std::vector<std::string>>
ReverseTunnelInitiatorExtension::getConnectionStatsSync(
    std::chrono::milliseconds /* timeout_ms */) {
  ENVOY_LOG(debug, "reverse_tunnel: obtaining reverse connection stats");

  // Get all gauges with the reverse_connections prefix.
  auto connection_stats = getCrossWorkerStatMap();

  std::vector<std::string> connected_hosts;
  std::vector<std::string> accepted_connections;

  // Process the stats to extract connection information.
  // For initiator, stats format is: <stat_prefix>.host.<host>.<state_suffix> or
  // <stat_prefix>.cluster.<cluster>.<state_suffix> We only want hosts/clusters with
  // "connected" state
  for (const auto& [stat_name, count] : connection_stats) {
    if (count > 0) {
      // Parse stat name to extract host/cluster information with state suffix.
      std::string host_pattern = stat_prefix_ + ".host.";
      std::string cluster_pattern = stat_prefix_ + ".cluster.";

      if (stat_name.find(host_pattern) != std::string::npos &&
          stat_name.find(".connected") != std::string::npos) {
        // Find the position after "<stat_prefix>.host." and before ".connected".
        size_t start_pos = stat_name.find(host_pattern) + host_pattern.length();
        size_t end_pos = stat_name.find(".connected");
        if (start_pos != std::string::npos && end_pos != std::string::npos && end_pos > start_pos) {
          std::string host_address = stat_name.substr(start_pos, end_pos - start_pos);
          connected_hosts.push_back(host_address);
        }
      } else if (stat_name.find(cluster_pattern) != std::string::npos &&
                 stat_name.find(".connected") != std::string::npos) {
        // Find the position after "<stat_prefix>.cluster." and before ".connected".
        size_t start_pos = stat_name.find(cluster_pattern) + cluster_pattern.length();
        size_t end_pos = stat_name.find(".connected");
        if (start_pos != std::string::npos && end_pos != std::string::npos && end_pos > start_pos) {
          std::string cluster_id = stat_name.substr(start_pos, end_pos - start_pos);
          accepted_connections.push_back(cluster_id);
        }
      }
    }
  }

  ENVOY_LOG(debug, "reverse_tunnel: found {} connected hosts, {} accepted connections",
            connected_hosts.size(), accepted_connections.size());

  return {connected_hosts, accepted_connections};
}

absl::flat_hash_map<std::string, uint64_t> ReverseTunnelInitiatorExtension::getPerWorkerStatMap() {
  absl::flat_hash_map<std::string, uint64_t> stats_map;
  auto& stats_store = context_.scope();

  // Get the current dispatcher name.
  std::string dispatcher_name = "main_thread"; // Default for main thread
  auto* local_registry = getLocalRegistry();
  if (local_registry) {
    // Dispatcher name is of the form "worker_x" where x is the worker index.
    dispatcher_name = local_registry->dispatcher().name();
  }
  ENVOY_LOG(trace, "reverse_tunnel: Getting per worker stats map for {}", dispatcher_name);

  // Iterate through all gauges and filter for the current dispatcher.
  Stats::IterateFn<Stats::Gauge> gauge_callback =
      [&stats_map, &dispatcher_name, this](const Stats::RefcountPtr<Stats::Gauge>& gauge) -> bool {
    const std::string& gauge_name = gauge->name();
    ENVOY_LOG(trace, "reverse_tunnel: gauge_name: {} gauge_value: {}", gauge_name, gauge->value());
    if (gauge_name.find(stat_prefix_ + ".") != std::string::npos &&
        gauge_name.find(dispatcher_name + ".") != std::string::npos &&
        (gauge_name.find(".host.") != std::string::npos ||
         gauge_name.find(".cluster.") != std::string::npos) &&
        gauge->used()) {
      stats_map[gauge_name] = gauge->value();
    }
    return true;
  };
  stats_store.iterate(gauge_callback);

  ENVOY_LOG(debug, "reverse_tunnel: collected {} stats for dispatcher '{}'", stats_map.size(),
            dispatcher_name);

  return stats_map;
}

void ReverseTunnelInitiatorExtension::incrementHandshakeStats(const std::string& cluster_id,
                                                              bool success,
                                                              const std::string& failure_reason) {
  // Check if detailed stats are enabled via configuration flag.
  if (!enable_detailed_stats_) {
    return;
  }

  auto& stats_store = context_.scope();

  // Get dispatcher name (worker name).
  std::string dispatcher_name = "main_thread"; // Default for main thread
  auto* local_registry = getLocalRegistry();
  if (local_registry) {
    // Dispatcher name is of the form "worker_x" where x is the worker index.
    dispatcher_name = local_registry->dispatcher().name();
  }

  // Base stat name: <stat_prefix>.handshake
  // Labels: worker=<worker_name>, cluster=<cluster_id>, result=<success|failed>,
  //         failure_reason=<failure_reason> (only for failures)
  std::string base_stat_name = fmt::format("{}.handshake", stat_prefix_);
  Stats::StatNameManagedStorage stat_storage(base_stat_name, stats_store.symbolTable());

  // Create storage for all tag keys and values - must be kept alive for the entire function.
  Stats::StatNameManagedStorage worker_key_storage("worker", stats_store.symbolTable());
  Stats::StatNameManagedStorage worker_value_storage(dispatcher_name, stats_store.symbolTable());
  Stats::StatNameManagedStorage cluster_key_storage("cluster", stats_store.symbolTable());
  Stats::StatNameManagedStorage cluster_value_storage(cluster_id, stats_store.symbolTable());
  std::string result_value = success ? "success" : "failed";
  Stats::StatNameManagedStorage result_key_storage("result", stats_store.symbolTable());
  Stats::StatNameManagedStorage result_value_storage(result_value, stats_store.symbolTable());
  Stats::StatNameManagedStorage failure_reason_key_storage("failure_reason",
                                                           stats_store.symbolTable());
  Stats::StatNameManagedStorage failure_reason_value_storage(failure_reason,
                                                             stats_store.symbolTable());

  // Now create tags vector using the stored StatNames.
  Stats::StatNameTagVector tags;

  // Add worker tag.
  tags.push_back({worker_key_storage.statName(), worker_value_storage.statName()});

  // Add cluster tag.
  if (!cluster_id.empty()) {
    tags.push_back({cluster_key_storage.statName(), cluster_value_storage.statName()});
  }

  // Add result tag.
  tags.push_back({result_key_storage.statName(), result_value_storage.statName()});

  // Add failure_reason tag for failures.
  if (!success && !failure_reason.empty()) {
    tags.push_back(
        {failure_reason_key_storage.statName(), failure_reason_value_storage.statName()});
  }

  // Get or create the counter with tags and increment it.
  // The third parameter takes the tags vector (StatNameTagVectorOptConstRef).
  auto& handshake_counter =
      Stats::Utility::counterFromStatNames(stats_store, {stat_storage.statName()}, tags);
  handshake_counter.inc();

  ENVOY_LOG(trace,
            "reverse_tunnel: incremented handshake stat {} with tags worker={}, cluster={}, "
            "result={}, failure_reason={}",
            base_stat_name, dispatcher_name, cluster_id, result_value, failure_reason);
}

Stats::Histogram& ReverseTunnelInitiatorExtension::getHistogram(absl::string_view name,
                                                                Stats::Scope& stats_store) {
  std::string stat_name = fmt::format("{}.{}", stat_prefix_, name);
  Stats::StatNameManagedStorage stat_name_storage(stat_name, stats_store.symbolTable());
  return stats_store.histogramFromStatName(stat_name_storage.statName(),
                                           Stats::Histogram::Unit::Milliseconds);
}

void ReverseTunnelInitiatorExtension::activeTunnels(
    const std::function<void()>& callback,
    absl::InlinedVector<absl::flat_hash_map<std::string, size_t>, 3>& active_tunnels) const {
  RELEASE_ASSERT(tls_slot_, "admin handler must be initialized after the tls slot");

  tls_slot_->runOnAllThreads(
      [&active_tunnels](OptRef<DownstreamSocketThreadLocal> local) {
        if (!local.has_value()) {
          return;
        }

        auto index = local->index();
        if (!index.has_value()) {
          return;
        }
        if (index.value() >= active_tunnels.size()) {
          IS_ENVOY_BUG(fmt::format("reverse_tunnel: worker index {} out of range for "
                                   "active_tunnels size {}",
                                   index.value(), active_tunnels.size()));
          return;
        }
        local->activeTunnels(active_tunnels[index.value()]);
      },
      callback);
}

void DownstreamSocketThreadLocal::activeTunnels(
    absl::flat_hash_map<std::string, size_t>& active_tunnels) const {
  for (const auto* io_handle : io_handles_) {
    active_tunnels[io_handle->connectionInfo()]++;
  }
}

std::optional<size_t> DownstreamSocketThreadLocal::index() const {
  std::string name = dispatcher_.name();
  if (!absl::StartsWith(name, dispatcher_prefix_)) {
    return std::nullopt;
  }

  size_t idx;
  if (!absl::SimpleAtoi(name.substr(dispatcher_prefix_.size()), &idx)) {
    return std::nullopt;
  }

  return idx;
}

Http::Code
ReverseTunnelInitiatorExtension::tunnelsHandler(Http::ResponseHeaderMap& response_headers,
                                                Buffer::Instance& response,
                                                Server::AdminStream& admin_stream) {
  response_headers.setReferenceContentType(Http::Headers::get().ContentTypeValues.Text);

  const uint32_t concurrency = context_.options().concurrency();
  if (concurrency == 0) {
    response.add("server concurrency is zero");
    return Http::Code::ServiceUnavailable;
  }

  auto attached = std::make_shared<AttachedTunnelsRequest>(&admin_stream, concurrency);
  admin_stream.setEndStreamOnComplete(false);

  admin_stream.addOnDestroyCallback([attached] { attached->admin_stream = nullptr; });

  activeTunnels([attached]() { attached->resultsReady(); }, attached->active_tunnels);

  return Http::Code::OK;
}

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy

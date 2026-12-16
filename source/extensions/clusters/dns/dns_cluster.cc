#include "source/extensions/clusters/dns/dns_cluster.h"

// The purpose of these two headers is purely for backward compatibility.
// Never create new dependencies to symbols declared in these headers!
#include <chrono>

#include "envoy/common/exception.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/endpoint/v3/endpoint.pb.h"
#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/extensions/clusters/dns/v3/dns_cluster.pb.h"

#include "source/common/common/dns_utils.h"
#include "source/common/network/dns_resolver/dns_factory_util.h"
#include "source/extensions/clusters/common/dns_cluster_backcompat.h"
#include "source/extensions/clusters/common/logical_host.h"
#include "source/extensions/clusters/logical_dns/logical_dns_cluster.h"
#include "source/extensions/clusters/strict_dns/strict_dns_cluster.h"

namespace Envoy {
namespace Upstream {

absl::StatusOr<std::pair<ClusterImplBaseSharedPtr, ThreadAwareLoadBalancerPtr>>
DnsClusterFactory::createClusterWithConfig(
    const envoy::config::cluster::v3::Cluster& cluster,
    const envoy::extensions::clusters::dns::v3::DnsCluster& proto_config,
    Upstream::ClusterFactoryContext& context) {
  auto dns_resolver_or_error = selectDnsResolver(proto_config.typed_dns_resolver_config(), context);

  RETURN_IF_NOT_OK(dns_resolver_or_error.status());

  if (proto_config.has_empty_response_hold_time() &&
      !Runtime::runtimeFeatureEnabled("envoy.reloadable_features.enable_new_dns_implementation")) {
    ENVOY_LOG(warn,
              "cluster '{}': empty_response_hold_time only takes effect with "
              "envoy.reloadable_features.enable_new_dns_implementation; it is ignored for this "
              "cluster",
              cluster.name());
  }

  if (proto_config.has_skip_draining_on_resolution() &&
      proto_config.skip_draining_on_resolution().value() &&
      !proto_config.all_addresses_in_single_endpoint()) {
    ENVOY_LOG(warn,
              "cluster '{}': skip_draining_on_resolution is set to true but only takes effect when "
              "all_addresses_in_single_endpoint is true; it is ignored for this cluster",
              cluster.name());
  }

  absl::StatusOr<std::unique_ptr<ClusterImplBase>> cluster_or_error;

  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.enable_new_dns_implementation")) {
    cluster_or_error =
        DnsClusterImpl::create(cluster, proto_config, context, std::move(*dns_resolver_or_error));
  } else if (proto_config.all_addresses_in_single_endpoint()) {
    cluster_or_error = LogicalDnsCluster::create(cluster, proto_config, context,
                                                 std::move(*dns_resolver_or_error));
  } else {
    cluster_or_error = StrictDnsClusterImpl::create(cluster, proto_config, context,
                                                    std::move(*dns_resolver_or_error));
  }

  RETURN_IF_NOT_OK(cluster_or_error.status());
  return std::make_pair(ClusterImplBaseSharedPtr(std::move(*cluster_or_error)), nullptr);
}

REGISTER_FACTORY(DnsClusterFactory, ClusterFactory);

class LegacyDnsClusterFactory : public ClusterFactoryImplBase {
public:
  LegacyDnsClusterFactory(const std::string& name, bool set_all_addresses_in_single_endpoint)
      : ClusterFactoryImplBase(name),
        set_all_addresses_in_single_endpoint_(set_all_addresses_in_single_endpoint) {}
  absl::StatusOr<std::pair<ClusterImplBaseSharedPtr, ThreadAwareLoadBalancerPtr>>
  createClusterImpl(const envoy::config::cluster::v3::Cluster& cluster,
                    ClusterFactoryContext& context) override {
    absl::StatusOr<Network::DnsResolverSharedPtr> dns_resolver_or_error =
        selectDnsResolver(cluster, context);
    RETURN_IF_NOT_OK(dns_resolver_or_error.status());

    envoy::extensions::clusters::dns::v3::DnsCluster typed_config;
    createDnsClusterFromLegacyFields(cluster, typed_config);

    typed_config.set_all_addresses_in_single_endpoint(set_all_addresses_in_single_endpoint_);

    absl::StatusOr<std::unique_ptr<ClusterImplBase>> cluster_or_error;

    if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.enable_new_dns_implementation")) {
      cluster_or_error =
          DnsClusterImpl::create(cluster, typed_config, context, std::move(*dns_resolver_or_error));
    } else if (set_all_addresses_in_single_endpoint_) {
      cluster_or_error = LogicalDnsCluster::create(cluster, typed_config, context,
                                                   std::move(*dns_resolver_or_error));
    } else {
      cluster_or_error = StrictDnsClusterImpl::create(cluster, typed_config, context,
                                                      std::move(*dns_resolver_or_error));
    }

    RETURN_IF_NOT_OK(cluster_or_error.status());
    return std::make_pair(ClusterImplBaseSharedPtr(std::move(*cluster_or_error)), nullptr);
  }

private:
  bool set_all_addresses_in_single_endpoint_{false};
};

/**
 * LogicalDNSFactory: making it back compatible with ClusterFactoryImplBase.
 */

class LogicalDNSFactory : public LegacyDnsClusterFactory {
public:
  LogicalDNSFactory() : LegacyDnsClusterFactory("envoy.cluster.logical_dns", true) {}
};

REGISTER_FACTORY(LogicalDNSFactory, ClusterFactory);

/**
 * StrictDNSFactory: making it back compatible with ClusterFactoryImplBase
 */

class StrictDNSFactory : public LegacyDnsClusterFactory {
public:
  StrictDNSFactory() : LegacyDnsClusterFactory("envoy.cluster.strict_dns", false) {}
};

REGISTER_FACTORY(StrictDNSFactory, ClusterFactory);

envoy::config::endpoint::v3::ClusterLoadAssignment
DnsClusterImpl::extractAndProcessLoadAssignment(const envoy::config::cluster::v3::Cluster& cluster,
                                                bool all_addresses_in_single_endpoint) {
  // In Logical DNS we convert the priority set by the configuration back to zero.
  // This helps ensure that we don't blow up later when using zone aware routing,
  // as it only supports load assignments with priority 0.
  //
  // Since Logical DNS is limited to exactly one host declared per load_assignment
  // (enforced in DnsClusterImpl::DnsClusterImpl), we can safely just rewrite the priority
  // to zero.
  if (all_addresses_in_single_endpoint) {
    envoy::config::endpoint::v3::ClusterLoadAssignment converted;
    converted.MergeFrom(cluster.load_assignment());
    for (auto& endpoint : *converted.mutable_endpoints()) {
      endpoint.set_priority(0);
    }
    return converted;
  }

  return cluster.load_assignment();
}

/**
 * DnsClusterImpl: implementation for both logical and strict DNS.
 */

absl::StatusOr<std::unique_ptr<DnsClusterImpl>>
DnsClusterImpl::create(const envoy::config::cluster::v3::Cluster& cluster,
                       const envoy::extensions::clusters::dns::v3::DnsCluster& dns_cluster,
                       ClusterFactoryContext& context, Network::DnsResolverSharedPtr dns_resolver) {
  absl::Status creation_status = absl::OkStatus();
  auto ret = std::unique_ptr<DnsClusterImpl>(
      new DnsClusterImpl(cluster, dns_cluster, context, std::move(dns_resolver), creation_status));

  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

DnsClusterImpl::DnsClusterImpl(const envoy::config::cluster::v3::Cluster& cluster,
                               const envoy::extensions::clusters::dns::v3::DnsCluster& dns_cluster,
                               ClusterFactoryContext& context,
                               Network::DnsResolverSharedPtr dns_resolver,
                               absl::Status& creation_status)
    : BaseDynamicClusterImpl(cluster, context, creation_status),
      load_assignment_(
          extractAndProcessLoadAssignment(cluster, dns_cluster.all_addresses_in_single_endpoint())),
      local_info_(context.serverFactoryContext().localInfo()), dns_resolver_(dns_resolver),
      dns_refresh_rate_ms_(std::chrono::milliseconds(
          PROTOBUF_GET_MS_OR_DEFAULT(dns_cluster, dns_refresh_rate, 5000))),
      dns_min_refresh_rate_ms_(std::chrono::milliseconds(
          PROTOBUF_GET_MS_OR_DEFAULT(dns_cluster, dns_min_refresh_rate, 0))),
      dns_jitter_ms_(PROTOBUF_GET_MS_OR_DEFAULT(dns_cluster, dns_jitter, 0)),
      respect_dns_ttl_(dns_cluster.respect_dns_ttl()),
      dns_lookup_family_(
          Envoy::DnsUtils::getDnsLookupFamilyFromEnum(dns_cluster.dns_lookup_family())),
      all_addresses_in_single_endpoint_(dns_cluster.all_addresses_in_single_endpoint()),
      skip_draining_on_resolution_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(dns_cluster, skip_draining_on_resolution, true)),
      empty_response_hold_time_(
          PROTOBUF_GET_MS_OR_DEFAULT(dns_cluster, empty_response_hold_time, 0)) {
  failure_backoff_strategy_ = Config::Utility::prepareDnsRefreshStrategy(
      dns_cluster, dns_refresh_rate_ms_.count(),
      context.serverFactoryContext().api().randomGenerator());

  std::list<ResolveTargetPtr> resolve_targets;
  const auto& locality_lb_endpoints = load_assignment_.endpoints();

  if (all_addresses_in_single_endpoint_) { // Logical DNS
    // For Logical DNS, we make sure we have just a single endpoint.
    if (locality_lb_endpoints.size() != 1 || locality_lb_endpoints[0].lb_endpoints().size() != 1) {
      if (cluster.has_load_assignment()) {
        creation_status =
            absl::InvalidArgumentError("LOGICAL_DNS clusters must have a single "
                                       "locality_lb_endpoint and a single lb_endpoint");
      } else {
        creation_status =
            absl::InvalidArgumentError("LOGICAL_DNS clusters must have a single host");
      }
      return;
    }
  } else { // Strict DNS
    // Strict DNS clusters must ensure that the priority for all localities
    // are set to zero when using zone-aware routing. Zone-aware routing only
    // works for localities with priority zero (the highest).
    SET_AND_RETURN_IF_NOT_OK(validateEndpoints(locality_lb_endpoints, {}), creation_status);
  }

  for (const auto& locality_lb_endpoint : locality_lb_endpoints) {
    for (const auto& lb_endpoint : locality_lb_endpoint.lb_endpoints()) {
      const auto& socket_address = lb_endpoint.endpoint().address().socket_address();
      if (!socket_address.resolver_name().empty()) {
        creation_status = absl::InvalidArgumentError(
            all_addresses_in_single_endpoint_
                ? "LOGICAL_DNS clusters must NOT have a custom resolver name set"
                : "STRICT_DNS clusters must NOT have a custom resolver name set");
        return;
      }

      resolve_targets.emplace_back(new ResolveTarget(
          *this, context.serverFactoryContext().mainThreadDispatcher(), socket_address.address(),
          socket_address.port_value(), locality_lb_endpoint, lb_endpoint));
    }
  }
  resolve_targets_ = std::move(resolve_targets);

  overprovisioning_factor_ = PROTOBUF_GET_WRAPPED_OR_DEFAULT(
      load_assignment_.policy(), overprovisioning_factor, kDefaultOverProvisioningFactor);
  weighted_priority_health_ = load_assignment_.policy().weighted_priority_health();
}

void DnsClusterImpl::startPreInit() {
  for (const ResolveTargetPtr& target : resolve_targets_) {
    target->startResolve();
  }
  // If the config provides no endpoints, the cluster is initialized immediately as if all hosts are
  // resolved in failure.
  if (resolve_targets_.empty() || !info()->waitForWarmOnInit()) {
    onPreInitComplete();
  }
}

void DnsClusterImpl::updateAllHosts(const HostVector& hosts_added, const HostVector& hosts_removed,
                                    uint32_t current_priority) {
  PriorityStateManager priority_state_manager(*this, local_info_, nullptr);
  // At this point we know that we are different so make a new host list and notify.
  //
  // TODO(dio): The uniqueness of a host address resolved in STRICT_DNS cluster per priority is not
  // guaranteed. Need a clear agreement on the behavior here, whether it is allowable to have
  // duplicated hosts inside a priority. And if we want to enforce this behavior, it should be done
  // inside the priority state manager.
  for (const ResolveTargetPtr& target : resolve_targets_) {
    priority_state_manager.initializePriorityFor(target->locality_lb_endpoints_);
    for (const HostSharedPtr& host : target->hosts_) {
      if (target->locality_lb_endpoints_.priority() == current_priority) {
        priority_state_manager.registerHostForPriority(host, target->locality_lb_endpoints_);
      }
    }
  }

  // TODO(dio): Add assertion in here.
  priority_state_manager.updateClusterPrioritySet(
      current_priority, std::move(priority_state_manager.priorityState()[current_priority].first),
      hosts_added, hosts_removed, std::nullopt, weighted_priority_health_,
      overprovisioning_factor_);
}

DnsClusterImpl::ResolveTarget::ResolveTarget(
    DnsClusterImpl& parent, Event::Dispatcher& dispatcher, const std::string& dns_address,
    const uint32_t dns_port,
    const envoy::config::endpoint::v3::LocalityLbEndpoints& locality_lb_endpoint,
    const envoy::config::endpoint::v3::LbEndpoint& lb_endpoint)
    : parent_(parent), locality_lb_endpoints_(locality_lb_endpoint), lb_endpoint_(lb_endpoint),
      dns_address_(dns_address),
      hostname_(lb_endpoint_.endpoint().hostname().empty() ? dns_address_
                                                           : lb_endpoint_.endpoint().hostname()),
      port_(dns_port), resolve_timer_(dispatcher.createTimer([this]() -> void { startResolve(); })),
      time_source_(dispatcher.timeSource()) {}

DnsClusterImpl::ResolveTarget::~ResolveTarget() {
  if (active_query_) {
    active_query_->cancel(Network::ActiveDnsQuery::CancelReason::QueryAbandoned);
  }
}

bool DnsClusterImpl::ResolveTarget::isSuccessfulResponse(
    const std::list<Network::DnsResponse>& response,
    const Network::DnsResolver::ResolutionStatus& status) {
  if (parent_.all_addresses_in_single_endpoint_) {
    // Logical DNS doesn't accept empty responses, unless empty_response_hold_time bounds how long
    // its host outlives them.
    return status == Network::DnsResolver::ResolutionStatus::Completed &&
           (!response.empty() || parent_.empty_response_hold_time_.count() > 0);
  } else {
    // For Strict DNS, an empty response just means no available hosts.
    return status == Network::DnsResolver::ResolutionStatus::Completed;
  }
}

DnsClusterImpl::ResolveTarget::ParsedDnsResponse
DnsClusterImpl::ResolveTarget::parseDnsResponse(const std::list<Network::DnsResponse>& response) {
  ParsedDnsResponse result;
  result.address_list.reserve(response.size());
  for (const auto& resp : response) {
    const auto& addrinfo = resp.addrInfo();
    // TODO(mattklein123): Currently the DNS interface does not consider port. We need to
    // make a new address that has port in it. We need to both support IPv6 as well as
    // potentially move port handling into the DNS interface itself, which would work
    // better for SRV.
    ASSERT(addrinfo.address_ != nullptr);
    auto address = Network::Utility::getAddressWithPort(*(addrinfo.address_), port_);
    if (result.host_addresses.insert(address->asString()).second) {
      result.ttl_refresh_rate = std::min(result.ttl_refresh_rate, addrinfo.ttl_);
    }
    result.address_list.push_back(std::move(address));
  }
  if (!result.address_list.empty()) {
    result.primary_address = result.address_list.front();
    // Logical DNS only respects the TTL of the primary address.
    if (parent_.all_addresses_in_single_endpoint_) {
      result.ttl_refresh_rate = response.front().addrInfo().ttl_;
    }
  }
  return result;
}

absl::Status DnsClusterImpl::ResolveTarget::updateLogicalDnsHosts(const ParsedDnsResponse& parsed) {
  if (parsed.address_list.empty()) {
    // Only empty_response_hold_time lets logical DNS accept a response with no addresses, and this
    // one is not held, so the logical host goes.
    if (logical_host_ == nullptr) {
      parent_.info_->configUpdateStats().update_no_rebuild_.inc();
      return absl::OkStatus();
    }
    ENVOY_LOG(debug, "DNS hosts have changed for {}", dns_address_);
    HostVector previous_hosts;
    previous_hosts.swap(hosts_);
    logical_host_.reset();
    logic_dns_cached_address_.reset();
    logic_dns_cached_address_list_.clear();
    parent_.updateAllHosts({}, previous_hosts, locality_lb_endpoints_.priority());
    return absl::OkStatus();
  }
  ASSERT(parsed.primary_address != nullptr);
  if (logic_dns_cached_address_ != nullptr &&
      *parsed.primary_address == *logic_dns_cached_address_ &&
      !DnsUtils::listChanged(logic_dns_cached_address_list_, parsed.address_list)) {
    parent_.info_->configUpdateStats().update_no_rebuild_.inc();
    return absl::OkStatus();
  }

  ENVOY_LOG(debug, "DNS hosts have changed for {}", dns_address_);
  if (parent_.skip_draining_on_resolution_ && logical_host_ != nullptr) {
    // Update the existing logical host in place to avoid draining its connection pools.
    const Network::Address::InstanceConstSharedPtr old_address = logical_host_->address();
    logical_host_->setNewAddresses(parsed.primary_address, parsed.address_list, lb_endpoint_);
    parent_.priority_set_.updateCrossPriorityHostAddress(logical_host_, old_address);
  } else {
    auto logical_host_or_error =
        LogicalHost::create(parent_.info_, hostname_, parsed.primary_address, parsed.address_list,
                            locality_lb_endpoints_, lb_endpoint_, nullptr);
    RETURN_IF_NOT_OK(logical_host_or_error.status());
    logical_host_ = std::move(logical_host_or_error.value());
    const HostVector previous_hosts = std::move(hosts_);
    hosts_ = {logical_host_};
    // For logical DNS, we remove the unique logical host, and add the new one.
    parent_.updateAllHosts(hosts_, previous_hosts, locality_lb_endpoints_.priority());
  }
  logic_dns_cached_address_ = parsed.primary_address;
  logic_dns_cached_address_list_ = parsed.address_list;
  return absl::OkStatus();
}

bool DnsClusterImpl::ResolveTarget::holdHostsOnEmptyResponse(const ParsedDnsResponse& parsed) {
  if (parent_.empty_response_hold_time_.count() == 0 || !parsed.address_list.empty() ||
      hosts_.empty()) {
    return false;
  }
  const MonotonicTime now = time_source_.monotonicTime();
  if (!first_empty_response_.has_value()) {
    first_empty_response_ = now;
  }
  return now - *first_empty_response_ < parent_.empty_response_hold_time_;
}

absl::Status DnsClusterImpl::ResolveTarget::updateStrictDnsHosts(const ParsedDnsResponse& parsed) {
  HostVector new_hosts;
  new_hosts.reserve(parsed.host_addresses.size());
  absl::flat_hash_set<std::string> created_addresses;
  for (const auto& address : parsed.address_list) {
    if (!created_addresses.insert(address->asString()).second) {
      continue;
    }
    auto host_or_error = HostImpl::create(
        parent_.info_, hostname_, address,
        // TODO(zyfjeff): Created through metadata shared pool
        std::make_shared<const envoy::config::core::v3::Metadata>(lb_endpoint_.metadata()),
        std::make_shared<const envoy::config::core::v3::Metadata>(
            locality_lb_endpoints_.metadata()),
        lb_endpoint_.load_balancing_weight().value(),
        parent_.constLocalitySharedPool()->getObject(locality_lb_endpoints_.locality()),
        lb_endpoint_.endpoint().health_check_config(), locality_lb_endpoints_.priority(),
        lb_endpoint_.health_status());
    RETURN_IF_NOT_OK(host_or_error.status());
    new_hosts.emplace_back(std::move(host_or_error.value()));
  }

  HostVector hosts_added;
  HostVector hosts_removed;
  if (parent_.updateDynamicHostList(
          new_hosts, hosts_, hosts_added, hosts_removed,
          [this](const std::string& address) -> HostSharedPtr {
            const auto it = all_hosts_.find(address);
            return it != all_hosts_.end() ? it->second : nullptr;
          },
          parsed.host_addresses)) {
    ENVOY_LOG(debug, "DNS hosts have changed for {}", dns_address_);
    ASSERT(std::all_of(hosts_.begin(), hosts_.end(), [&](const auto& host) {
      return host->priority() == locality_lb_endpoints_.priority();
    }));

    // Update host map for current resolve target.
    for (const auto& host : hosts_removed) {
      all_hosts_.erase(host->address()->asString());
    }
    for (const auto& host : hosts_added) {
      all_hosts_.insert({host->address()->asString(), host});
    }

    parent_.updateAllHosts(hosts_added, hosts_removed, locality_lb_endpoints_.priority());
  } else {
    parent_.info_->configUpdateStats().update_no_rebuild_.inc();
  }
  return absl::OkStatus();
}

void DnsClusterImpl::ResolveTarget::startResolve() {
  ENVOY_LOG(trace, "starting async DNS resolution for {}", dns_address_);
  parent_.info_->configUpdateStats().update_attempt_.inc();

  active_query_ = parent_.dns_resolver_->resolve(
      dns_address_, parent_.dns_lookup_family_,
      [this](Network::DnsResolver::ResolutionStatus status, absl::string_view details,
             std::list<Network::DnsResponse>&& response) -> void {
        active_query_ = nullptr;
        ENVOY_LOG(trace, "async DNS resolution complete for {} details {}", dns_address_, details);

        std::chrono::milliseconds final_refresh_rate = parent_.dns_refresh_rate_ms_;

        if (isSuccessfulResponse(response, status)) {
          parent_.info_->configUpdateStats().update_success_.inc();

          const ParsedDnsResponse parsed = parseDnsResponse(response);
          absl::Status update_status = absl::OkStatus();
          if (holdHostsOnEmptyResponse(parsed)) {
            ENVOY_LOG(debug, "DNS response for {} has no addresses, keeping {} hosts for {} ms",
                      dns_address_, hosts_.size(),
                      std::chrono::duration_cast<std::chrono::milliseconds>(
                          parent_.empty_response_hold_time_ -
                          (time_source_.monotonicTime() - *first_empty_response_))
                          .count());
            parent_.info_->configUpdateStats().update_empty_.inc();
          } else {
            update_status = parent_.all_addresses_in_single_endpoint_
                                ? updateLogicalDnsHosts(parsed)
                                : updateStrictDnsHosts(parsed);
          }
          if (!update_status.ok()) {
            ENVOY_LOG(error, "Failed to process DNS response for {} with error: {}", dns_address_,
                      update_status.message());
            parent_.info_->configUpdateStats().update_failure_.inc();
            return;
          }
          if (!parsed.address_list.empty()) {
            // A response with addresses ends the hold, so the next one without starts a new one.
            first_empty_response_.reset();
          }

          // reset failure backoff strategy because there was a success.
          parent_.failure_backoff_strategy_->reset();

          if (!response.empty() && parent_.respect_dns_ttl_ &&
              parsed.ttl_refresh_rate != std::chrono::seconds(0)) {
            final_refresh_rate = std::max(std::chrono::milliseconds(parsed.ttl_refresh_rate),
                                          parent_.dns_min_refresh_rate_ms_);
            ASSERT(parsed.ttl_refresh_rate != std::chrono::seconds::max() &&
                   final_refresh_rate.count() > 0);
          }
          if (parent_.dns_jitter_ms_.count() > 0) {
            // Note that `parent_.random_.random()` returns a uint64 while
            // `parent_.dns_jitter_ms_.count()` returns a signed long that gets cast into a uint64.
            // Thus, the modulo of the two will be a positive as long as
            // `parent_dns_jitter_ms_.count()` is positive.
            // It is important that this be positive, otherwise `final_refresh_rate` could be
            // negative causing Envoy to crash.
            final_refresh_rate += std::chrono::milliseconds(parent_.random_.random() %
                                                            parent_.dns_jitter_ms_.count());
          }

          ENVOY_LOG(debug, "DNS refresh rate reset for {}, refresh rate {} ms", dns_address_,
                    final_refresh_rate.count());
        } else {
          parent_.info_->configUpdateStats().update_failure_.inc();

          final_refresh_rate =
              std::chrono::milliseconds(parent_.failure_backoff_strategy_->nextBackOffMs());
          ENVOY_LOG(debug, "DNS refresh rate reset for {}, (failure) refresh rate {} ms",
                    dns_address_, final_refresh_rate.count());
        }

        // If there is an initialize callback, fire it now. Note that if the cluster refers to
        // multiple DNS names, this will return initialized after a single DNS resolution
        // completes. This is not perfect but is easier to code and unclear if the extra
        // complexity is needed so will start with this.
        parent_.onPreInitComplete();
        resolve_timer_->enableTimer(final_refresh_rate);
      });
}

} // namespace Upstream
} // namespace Envoy

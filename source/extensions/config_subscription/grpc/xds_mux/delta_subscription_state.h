#pragma once

#include <optional>

#include "envoy/grpc/status.h"

#include "source/common/common/assert.h"
#include "source/common/common/logger.h"
#include "source/common/config/api_version.h"
#include "source/extensions/config_subscription/grpc/xds_mux/subscription_state.h"

#include "absl/container/flat_hash_set.h"
#include "absl/container/node_hash_map.h"

namespace Envoy {
namespace Config {
namespace XdsMux {

// Tracks the state of a delta xDS-over-gRPC protocol session.
class DeltaSubscriptionState
    : public BaseSubscriptionState<envoy::service::discovery::v3::DeltaDiscoveryResponse,
                                   envoy::service::discovery::v3::DeltaDiscoveryRequest> {
public:
  DeltaSubscriptionState(std::string type_url, UntypedConfigUpdateCallbacks& watch_map,
                         Event::Dispatcher& dispatcher, XdsConfigTrackerOptRef xds_config_tracker,
                         bool explicit_wildcard_interest);

  ~DeltaSubscriptionState() override;

  // Update which resources we're interested in subscribing to.
  void updateSubscriptionInterest(const absl::flat_hash_set<std::string>& cur_added,
                                  const absl::flat_hash_set<std::string>& cur_removed) override;

  // Whether there was a change in our subscription interest we have yet to inform the server of.
  bool subscriptionUpdatePending() const override;

  void markStreamFresh(bool should_send_initial_resource_versions) override;

  void ttlExpiryCallback(const std::vector<std::string>& expired) override;

  DeltaSubscriptionState(const DeltaSubscriptionState&) = delete;
  DeltaSubscriptionState& operator=(const DeltaSubscriptionState&) = delete;

private:
  std::unique_ptr<envoy::service::discovery::v3::DeltaDiscoveryRequest>
  getNextRequestInternal() override;

  void setResourceTtl(const envoy::service::discovery::v3::Resource& resource);
  bool isHeartbeatResource(const envoy::service::discovery::v3::Resource& resource) const;
  void handleGoodResponse(envoy::service::discovery::v3::DeltaDiscoveryResponse& message) override;
  void addResourceStateFromServer(const envoy::service::discovery::v3::Resource& resource);
  // Updates internal state when a resource is removed by the server or expires via TTL: resets
  // an explicitly requested resource back to waitingForServer, or erases the resource from the
  // wildcard, ambiguous and aliased state maps. Returns true if the resource was tracked in any
  // state map.
  bool removeResourceStateFromServer(absl::string_view resource_name);

  class ResourceState {
  public:
    // Builds a ResourceVersion in the waitingForServer state.
    ResourceState() = default;
    // Builds a ResourceState with a specific version
    ResourceState(absl::string_view version) : version_(version) {}
    // Self-documenting alias of default constructor.
    static ResourceState waitingForServer() { return {}; }
    // Self-documenting alias of constructor with version.
    static ResourceState withVersion(absl::string_view version) { return {version}; }

    // If true, we currently have no version of this resource - we are waiting for the server to
    // provide us with one.
    bool isWaitingForServer() const { return version_ == std::nullopt; }

    void setAsWaitingForServer() { version_ = std::nullopt; }
    void setVersion(absl::string_view version) { version_ = std::string(version); }

    // Must not be called if waitingForServer() == true.
    std::string version() const {
      ASSERT(version_.has_value());
      return version_.value_or("");
    }

  private:
    std::optional<std::string> version_;
  };

  OptRef<ResourceState> getRequestedResourceState(absl::string_view resource_name);
  OptRef<const ResourceState> getRequestedResourceState(absl::string_view resource_name) const;

  bool isInitialRequestForLegacyWildcard();
  // Drops the TTLs of the resources that came from the wildcard subscription.
  void clearTtlsOfWildcardResources();
  // Tracks the version of a resource that answered one or more requested aliases. Returns false
  // if the resource does not answer any requested alias and is not already tracked as aliased.
  bool addAliasedResourceStateFromServer(const envoy::service::discovery::v3::Resource& resource);
  // Drops aliased resources that no requested alias references anymore.
  void pruneAliasedResources();
  // subscriptionUpdatePending() when explicit_wildcard_interest_ is false.
  bool legacySubscriptionUpdatePending() const;

  // Not all xDS resources support heartbeats due to there being specific information encoded in
  // an empty response, which is indistinguishable from a heartbeat in some cases. For now we just
  // disable heartbeats for these resources (currently only VHDS).
  const bool supports_heartbeats_;

  // A map from resource name to per-resource version. The keys of this map are exactly the resource
  // names we are currently interested in. Those in the waitingForServer state currently don't have
  // any version for that resource: we need to inform the server if we lose interest in them, but we
  // also need to *not* include them in the initial_resource_versions map upon a reconnect.
  absl::node_hash_map<std::string, ResourceState> requested_resource_state_;
  // A map from resource name to per-resource version. The keys of this map are resource names we
  // have received as a part of the wildcard subscription.
  absl::node_hash_map<std::string, std::string> wildcard_resource_state_;
  // Used for storing resources that we lost interest in, but could
  // also be a part of wildcard subscription.
  absl::node_hash_map<std::string, std::string> ambiguous_resource_state_;
  // A resource the server sent under its canonical name in answer to one or more requested
  // aliases (Resource.aliases), e.g. a VHDS virtual host requested by domain. The key is the
  // canonical name, which is not itself requested. aliases_ holds the requested aliases the
  // resource answered; the entry is dropped (or becomes ambiguous) once none is requested anymore.
  struct AliasedResourceState {
    std::string version_;
    absl::flat_hash_set<std::string> aliases_;
  };
  absl::node_hash_map<std::string, AliasedResourceState> aliased_resource_state_;
  // The keys of requested_resource_state_, wildcard_resource_state_, ambiguous_resource_state_
  // and aliased_resource_state_ are mutually exclusive.

  // Whether the owner passes a subscription to every resource as "*" (the unified mux with
  // envoy.restart_features.xds_explicit_wildcard_interest) rather than as no names (the legacy
  // delta mux).
  const bool explicit_wildcard_interest_{false};
  bool in_initial_legacy_wildcard_{true};
  bool any_request_sent_yet_in_current_stream_{};
  bool should_send_initial_resource_versions_{true};

  // Tracks changes in our subscription interest since the previous DeltaDiscoveryRequest we sent.
  // TODO: Can't use absl::flat_hash_set due to ordering issues in gTest expectation matching.
  // Feel free to change to an unordered container once we figure out how to make it work.
  std::set<std::string> names_added_;
  std::set<std::string> names_removed_;
};

class DeltaSubscriptionStateFactory : public SubscriptionStateFactory<DeltaSubscriptionState> {
public:
  DeltaSubscriptionStateFactory(Event::Dispatcher& dispatcher) : dispatcher_(dispatcher) {}
  ~DeltaSubscriptionStateFactory() override = default;
  std::unique_ptr<DeltaSubscriptionState>
  makeSubscriptionState(const std::string& type_url, UntypedConfigUpdateCallbacks& callbacks,
                        OpaqueResourceDecoderSharedPtr, bool explicit_wildcard_interest,
                        XdsConfigTrackerOptRef xds_config_tracker,
                        XdsResourcesDelegateOptRef /*xds_resources_delegate*/,
                        const std::string& /*target_xds_authority*/) override {
    return std::make_unique<DeltaSubscriptionState>(type_url, callbacks, dispatcher_,
                                                    xds_config_tracker, explicit_wildcard_interest);
  }

private:
  Event::Dispatcher& dispatcher_;
};

} // namespace XdsMux
} // namespace Config
} // namespace Envoy

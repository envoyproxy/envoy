#pragma once

#include <optional>

#include "envoy/grpc/status.h"

#include "source/common/common/assert.h"
#include "source/common/common/logger.h"
#include "source/common/config/api_version.h"
#include "source/extensions/config_subscription/grpc/xds_mux/subscription_state.h"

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
  // wildcard, "<prefix>/*" and ambiguous state maps. Returns true if the resource was tracked in
  // any state map.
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

  // Resource name to version of the resources received via one "<prefix>/*" glob.
  using PrefixGlobBucket = absl::node_hash_map<std::string, std::string>;
  // Returns the bucket of the active "<prefix>/*" glob whose prefix is the namespace of
  // resource_name, or nullptr if there is none.
  const PrefixGlobBucket* prefixGlobBucketFor(absl::string_view resource_name) const;
  PrefixGlobBucket* prefixGlobBucketFor(absl::string_view resource_name);
  // Whether resource_name is a concrete resource covered by an active "<prefix>/*" glob.
  bool isCoveredByPrefixGlob(absl::string_view resource_name) const;
  // Removes resource_name from its "<prefix>/*" bucket and returns its version, if it was there.
  std::optional<std::string> takePrefixGlobResourceVersion(absl::string_view resource_name);
  // Returns, sorted, the resources we hold under each subscribed "<prefix>/*" glob listed in
  // 'removed_resources', except those subscribed to by their exact names or listed in
  // 'names_in_response'.
  std::vector<std::string>
  removedPrefixGlobMembers(const Protobuf::RepeatedPtrField<std::string>& removed_resources,
                           const absl::flat_hash_set<std::string>& names_in_response) const;
  // Drops the bucket of each unsubscribed "<prefix>/*" glob in 'removed'.
  void dropRemovedPrefixGlobs(const absl::flat_hash_set<std::string>& removed);
  // Drops the resources received via the unsubscribed wildcard, except those still covered by an
  // active "<prefix>/*" glob.
  void dropWildcardResources();

  bool isInitialRequestForLegacyWildcard();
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
  // Active "<prefix>/*" glob subscriptions, keyed by "<prefix>". Each bucket holds the concrete
  // "<prefix>/<id>" resources received via that glob. A covered resource received via the
  // wildcard before the glob was added stays in wildcard_resource_state_ until the server sends it
  // again or the wildcard is unsubscribed. Only used when
  // envoy.restart_features.xds_prefix_glob_subscription is enabled.
  absl::node_hash_map<std::string, PrefixGlobBucket> prefix_glob_resource_state_;
  // Used for storing resources that we lost interest in, but could
  // also be a part of wildcard or "<prefix>/*" subscription.
  absl::node_hash_map<std::string, std::string> ambiguous_resource_state_;

  // Whether the owner passes a subscription to every resource as "*" (the unified mux with
  // envoy.restart_features.xds_explicit_wildcard_interest) rather than as no names (the legacy
  // delta mux).
  const bool explicit_wildcard_interest_{false};
  // Cached value of envoy.restart_features.xds_prefix_glob_subscription: whether a non-xdstp
  // "<prefix>/*" name is a single-level glob rather than a plain resource name.
  const bool enable_prefix_glob_subscription_;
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

#pragma once

#include <optional>

#include "envoy/grpc/status.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/common/assert.h"
#include "source/common/common/hash.h"
#include "source/common/config/decoded_resource_cache.h"
#include "source/common/config/decoded_resource_impl.h"
#include "source/extensions/config_subscription/grpc/xds_mux/subscription_state.h"

namespace Envoy {
namespace Config {
namespace XdsMux {

// Tracks the state of a "state-of-the-world" (i.e. not delta) xDS-over-gRPC protocol session.
class SotwSubscriptionState
    : public BaseSubscriptionState<envoy::service::discovery::v3::DiscoveryResponse,
                                   envoy::service::discovery::v3::DiscoveryRequest> {
public:
  // Note that, outside of tests, we expect callbacks to always be a WatchMap.
  SotwSubscriptionState(std::string type_url, UntypedConfigUpdateCallbacks& callbacks,
                        Event::Dispatcher& dispatcher,
                        OpaqueResourceDecoderSharedPtr resource_decoder,
                        XdsConfigTrackerOptRef xds_config_tracker,
                        XdsResourcesDelegateOptRef xds_resources_delegate,
                        const std::string& target_xds_authority, bool explicit_wildcard_interest,
                        const DecodedResourceCacheStats* decode_cache_stats = nullptr);
  ~SotwSubscriptionState() override;

  // Update which resources we're interested in subscribing to.
  void updateSubscriptionInterest(const absl::flat_hash_set<std::string>& cur_added,
                                  const absl::flat_hash_set<std::string>& cur_removed) override;

  // Whether there was a change in our subscription interest we have yet to inform the server of.
  bool subscriptionUpdatePending() const override;

  void markStreamFresh(bool) override;

  void ttlExpiryCallback(const std::vector<std::string>& expired) override;

  void handleEstablishmentFailure() override;

  // A type without watches keeps no decodes.
  void onAllWatchesRemoved() override {
    decode_cache_.clear();
    last_accepted_by_fingerprint_.clear();
    last_accepted_name_to_fingerprint_.clear();
  }

  SotwSubscriptionState(const SotwSubscriptionState&) = delete;
  SotwSubscriptionState& operator=(const SotwSubscriptionState&) = delete;

private:
  std::unique_ptr<envoy::service::discovery::v3::DiscoveryRequest>
  getNextRequestInternal() override;

  void handleGoodResponse(envoy::service::discovery::v3::DiscoveryResponse& message) override;
  void setResourceTtl(const DecodedResource& decoded_resource);
  bool isHeartbeatResource(const DecodedResource& resource, const std::string& version);
  // Whether 'name' goes in requests and to the resources delegate.
  bool isRequestedName(absl::string_view name) const;
  // The names that go in requests and to the resources delegate. See isRequestedName().
  absl::flat_hash_set<std::string> requestedNames() const;

  OpaqueResourceDecoderSharedPtr resource_decoder_;

  // Reuses the decode of resources whose bytes did not change since the previous response; only
  // used when reuse_unchanged_resources_ is set, which comes with the cache's stats.
  const bool reuse_unchanged_resources_;
  DecodedResourceCache decode_cache_;

  // The version_info carried by the last accepted DiscoveryResponse.
  // Remains empty until one is accepted.
  std::optional<std::string> last_good_version_info_;
  // The nonce carried by the last accepted DiscoveryResponse.
  // Remains empty until one is accepted.
  // Used when it's time to make a spontaneous (i.e. not primarily meant as an ACK) request.
  std::optional<std::string> last_good_nonce_;

  // Starts true because we should send a request upon subscription start.
  bool update_pending_{true};

  // The whole interest. With explicit_wildcard_interest_, a subscription to every resource is
  // tracked as "*" here, but it is never sent: requests keep the legacy form, in which the wildcard
  // is implied by not naming it.
  absl::flat_hash_set<std::string> names_tracked_;
  const bool explicit_wildcard_interest_{false};

  struct CachedResourceInfo {
    std::string name;
    std::vector<std::string> aliases;
    bool has_endpoint_stale_after{false};
  };
  void forgetCachedResource(absl::string_view name);
  absl::flat_hash_map<RawPayloadHash, CachedResourceInfo> last_accepted_by_fingerprint_;
  absl::flat_hash_map<std::string, RawPayloadHash> last_accepted_name_to_fingerprint_;
};

class SotwSubscriptionStateFactory : public SubscriptionStateFactory<SotwSubscriptionState> {
public:
  SotwSubscriptionStateFactory(Event::Dispatcher& dispatcher, Stats::Scope& scope,
                               bool reuse_unchanged_resources)
      : dispatcher_(dispatcher),
        decode_cache_stats_(reuse_unchanged_resources
                                ? std::make_unique<DecodedResourceCacheStats>(
                                      DecodedResourceCache::generateStats(scope))
                                : nullptr) {}
  ~SotwSubscriptionStateFactory() override = default;
  std::unique_ptr<SotwSubscriptionState>
  makeSubscriptionState(const std::string& type_url, UntypedConfigUpdateCallbacks& callbacks,
                        OpaqueResourceDecoderSharedPtr resource_decoder,
                        bool explicit_wildcard_interest, XdsConfigTrackerOptRef xds_config_tracker,
                        XdsResourcesDelegateOptRef xds_resources_delegate,
                        const std::string& target_xds_authority) override {
    return std::make_unique<SotwSubscriptionState>(
        type_url, callbacks, dispatcher_, resource_decoder, xds_config_tracker,
        xds_resources_delegate, target_xds_authority, explicit_wildcard_interest,
        decode_cache_stats_.get());
  }

private:
  Event::Dispatcher& dispatcher_;
  // Set only when unchanged resources are reused.
  const std::unique_ptr<DecodedResourceCacheStats> decode_cache_stats_;
};

} // namespace XdsMux
} // namespace Config
} // namespace Envoy

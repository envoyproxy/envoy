#include "source/extensions/config_subscription/grpc/xds_mux/sotw_subscription_state.h"

#include <algorithm>

#include "source/common/common/cleanup.h"
#include "source/common/config/utility.h"
#include "source/extensions/config_subscription/grpc/xds_source_id.h"

namespace Envoy {
namespace Config {
namespace XdsMux {

SotwSubscriptionState::SotwSubscriptionState(
    std::string type_url, UntypedConfigUpdateCallbacks& callbacks, Event::Dispatcher& dispatcher,
    OpaqueResourceDecoderSharedPtr resource_decoder, XdsConfigTrackerOptRef xds_config_tracker,
    XdsResourcesDelegateOptRef xds_resources_delegate, const std::string& target_xds_authority,
    bool explicit_wildcard_interest, const DecodedResourceCacheStats* decode_cache_stats)
    : BaseSubscriptionState(std::move(type_url), callbacks, dispatcher, xds_config_tracker,
                            xds_resources_delegate, target_xds_authority),
      resource_decoder_(resource_decoder),
      reuse_unchanged_resources_(decode_cache_stats != nullptr), decode_cache_(decode_cache_stats),
      explicit_wildcard_interest_(explicit_wildcard_interest) {
}

SotwSubscriptionState::~SotwSubscriptionState() = default;

void SotwSubscriptionState::updateSubscriptionInterest(
    const absl::flat_hash_set<std::string>& cur_added,
    const absl::flat_hash_set<std::string>& cur_removed) {
  for (const auto& a : cur_added) {
    names_tracked_.insert(a);
  }
  for (const auto& r : cur_removed) {
    names_tracked_.erase(r);
  }
  // Only a change in the names that are sent changes the request.
  if (std::any_of(cur_added.begin(), cur_added.end(),
                  [this](const std::string& name) { return isRequestedName(name); }) ||
      std::any_of(cur_removed.begin(), cur_removed.end(),
                  [this](const std::string& name) { return isRequestedName(name); })) {
    update_pending_ = true;
  }
}

bool SotwSubscriptionState::isRequestedName(absl::string_view name) const {
  // TODO(wbpcode): send "*" too. names_tracked_ keeps "*", but we don't send it, so that requests
  // stay the same as before:
  //  - Some control planes treat "*" as a normal name. For example, go-control-plane up to v0.14.0
  //    never answers an ADS request with "*" in it.
  //  - Each request lists every name we want. No names means "everything" only until we send a
  //    name on the stream. After that it means "nothing". Sending "*" right needs to track this
  //    for each stream.
  //  - Nothing built in mixes "*" with other names here. On-demand CDS and VHDS only use delta.
  return !explicit_wildcard_interest_ || name != Envoy::Config::Wildcard;
}

absl::flat_hash_set<std::string> SotwSubscriptionState::requestedNames() const {
  absl::flat_hash_set<std::string> names;
  for (const auto& name : names_tracked_) {
    if (isRequestedName(name)) {
      names.insert(name);
    }
  }
  return names;
}

// Not having sent any requests yet counts as an "update pending" since you're supposed to resend
// the entirety of your interest at the start of a stream, even if nothing has changed.
bool SotwSubscriptionState::subscriptionUpdatePending() const {
  return update_pending_ || dynamicContextChanged();
}

void SotwSubscriptionState::markStreamFresh(bool) {
  last_good_nonce_ = std::nullopt;
  update_pending_ = true;
  clearDynamicContextChanged();
}

void SotwSubscriptionState::handleGoodResponse(
    envoy::service::discovery::v3::DiscoveryResponse& message) {
  Protobuf::Arena batch_arena(resource_decoder_->arenaOptions());
  std::vector<DecodedResourcePtr> non_heartbeat_resources;
  // A rejected response must not become the cache's reference.
  bool decoded_all = false;
  Cleanup abort_cache_update([this, &decoded_all]() {
    if (reuse_unchanged_resources_ && !decoded_all) {
      decode_cache_.abortUpdate();
    }
  });

  {
    const auto scoped_update = ttl_.scopedTtlUpdate();
    for (const auto& any : message.resources()) {
      if (!any.Is<envoy::service::discovery::v3::Resource>() &&
          any.type_url() != message.type_url()) {
        throwEnvoyExceptionOrPanic(
            fmt::format("type URL {} embedded in an individual Any does not match "
                        "the message-wide type URL {} in DiscoveryResponse {}",
                        any.type_url(), message.type_url(), message.DebugString()));
      }

      DecodedResourcePtr decoded_resource;
      if (reuse_unchanged_resources_) {
        decoded_resource = THROW_OR_RETURN_VALUE(
            decode_cache_.decode(resource_decoder_, any, message.version_info(), batch_arena),
            DecodedResourcePtr);
      } else {
        decoded_resource =
            THROW_OR_RETURN_VALUE(DecodedResourceImpl::fromResource(
                                      *resource_decoder_, any, message.version_info(), batch_arena),
                                  DecodedResourceImplPtr);
      }
      setResourceTtl(*decoded_resource);
      if (isHeartbeatResource(*decoded_resource, message.version_info())) {
        continue;
      }
      non_heartbeat_resources.push_back(std::move(decoded_resource));
    }
  }

  // TODO (dmitri-d) to eliminate decoding of resources twice consider expanding the interface to
  // support passing of decoded resources. This would also avoid a resource copy above.
  callbacks().onConfigUpdate(non_heartbeat_resources, message.version_info());
  if (reuse_unchanged_resources_) {
    // The response was accepted: it is the cache's reference from now on.
    decode_cache_.endUpdate();
    decoded_all = true;
  }
  // Now that we're passed onConfigUpdate() without an exception thrown, we know we're good.
  last_good_version_info_ = message.version_info();
  last_good_nonce_ = message.nonce();

  // Processing point when resources are successfully ingested.
  if (xds_config_tracker_.has_value() && xds_config_tracker_->enabled()) {
    xds_config_tracker_->onConfigAcceptedWithResponse(message, non_heartbeat_resources);
  }

  // Send the resources to the xDS delegate, if configured.
  if (xds_resources_delegate_.has_value()) {
    XdsConfigSourceId source_id{target_xds_authority_, message.type_url()};
    std::vector<DecodedResourceRef> resource_refs;
    resource_refs.reserve(non_heartbeat_resources.size());
    for (const DecodedResourcePtr& r : non_heartbeat_resources) {
      resource_refs.emplace_back(*r);
    }
    xds_resources_delegate_->onConfigUpdated(source_id, resource_refs);
  }

  ENVOY_LOG(debug, "Config update for {} (version {}) accepted with {} resources", typeUrl(),
            message.version_info(), message.resources().size());
}

void SotwSubscriptionState::handleEstablishmentFailure() {
  BaseSubscriptionState::handleEstablishmentFailure();

  if (previously_fetched_data_ || !xds_resources_delegate_.has_value()) {
    return;
  }

  const XdsConfigSourceId source_id{target_xds_authority_, type_url_};
  TRY_ASSERT_MAIN_THREAD {
    const absl::flat_hash_set<std::string> requested_names = requestedNames();
    std::vector<envoy::service::discovery::v3::Resource> resources =
        xds_resources_delegate_->getResources(source_id, requested_names);

    Protobuf::Arena batch_arena(resource_decoder_->arenaOptions());
    std::vector<DecodedResourcePtr> decoded_resources;
    const auto scoped_update = ttl_.scopedTtlUpdate();
    std::string version_info;
    size_t unaccounted = requested_names.size();
    if (requested_names.size() == 1 && requested_names.contains(Envoy::Config::Wildcard)) {
      // For wildcard requests, there are no expectations for the number of resources returned.
      unaccounted = 0;
    }

    for (const auto& resource : resources) {
      if (version_info.empty()) {
        version_info = resource.version();
      } else {
        ASSERT(version_info == resource.version());
      }

      TRY_ASSERT_MAIN_THREAD {
        auto decoded_resource = THROW_OR_RETURN_VALUE(
            DecodedResourceImpl::fromResource(*resource_decoder_, resource, batch_arena),
            DecodedResourceImplPtr);
        setResourceTtl(*decoded_resource);
        if (unaccounted > 0) {
          --unaccounted;
        }
        decoded_resources.emplace_back(std::move(decoded_resource));
      }
      END_TRY
      CATCH(const EnvoyException& e,
            { xds_resources_delegate_->onResourceLoadFailed(source_id, resource.name(), e); });
    }

    callbacks().onConfigUpdate(decoded_resources, version_info);
    previously_fetched_data_ = true;
    if (unaccounted == 0 && !version_info.empty()) {
      // All the requested resources were found and validated from the xDS delegate, so set the last
      // known good version.
      last_good_version_info_ = version_info;
    }
  }
  END_TRY
  CATCH(const EnvoyException& e, {
    // TODO(abeyad): do something more than just logging the error?
    ENVOY_LOG(warn, "xDS delegate failed onEstablishmentFailure() for {}: {}", source_id.toKey(),
              e.what());
  });
}

std::unique_ptr<envoy::service::discovery::v3::DiscoveryRequest>
SotwSubscriptionState::getNextRequestInternal() {
  auto request = std::make_unique<envoy::service::discovery::v3::DiscoveryRequest>();
  request->set_type_url(typeUrl());
  for (const auto& name : names_tracked_) {
    if (isRequestedName(name)) {
      request->add_resource_names(name);
    }
  }
  if (last_good_version_info_.has_value()) {
    request->set_version_info(last_good_version_info_.value());
  }
  // Default response_nonce to the last known good one. If we are being called by
  // getNextRequestWithAck(), this value will be overwritten.
  if (last_good_nonce_.has_value()) {
    request->set_response_nonce(last_good_nonce_.value());
  }

  update_pending_ = false;
  return request;
}

void SotwSubscriptionState::ttlExpiryCallback(const std::vector<std::string>& expired) {
  Protobuf::RepeatedPtrField<std::string> removed_resources;
  for (const auto& resource : expired) {
    removed_resources.Add(std::string(resource));
  }
  callbacks().onConfigUpdate({}, removed_resources, "");
}

void SotwSubscriptionState::setResourceTtl(const DecodedResource& decoded_resource) {
  if (decoded_resource.ttl()) {
    ttl_.add(std::chrono::milliseconds(*decoded_resource.ttl()), decoded_resource.name());
  } else {
    ttl_.clear(decoded_resource.name());
  }
}

bool SotwSubscriptionState::isHeartbeatResource(const DecodedResource& resource,
                                                const std::string& version) {
  return !resource.hasResource() && last_good_version_info_.has_value() &&
         version == last_good_version_info_.value();
}

} // namespace XdsMux
} // namespace Config
} // namespace Envoy

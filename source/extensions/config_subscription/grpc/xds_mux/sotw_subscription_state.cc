#include "source/extensions/config_subscription/grpc/xds_mux/sotw_subscription_state.h"

#include <algorithm>

#include "envoy/config/endpoint/v3/endpoint.pb.h"

#include "source/common/common/cleanup.h"
#include "source/common/config/utility.h"
#include "source/common/runtime/runtime_features.h"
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
      explicit_wildcard_interest_(explicit_wildcard_interest) {}

SotwSubscriptionState::~SotwSubscriptionState() = default;

void SotwSubscriptionState::updateSubscriptionInterest(
    const absl::flat_hash_set<std::string>& cur_added,
    const absl::flat_hash_set<std::string>& cur_removed) {
  for (const auto& a : cur_added) {
    names_tracked_.insert(a);
  }
  for (const auto& r : cur_removed) {
    names_tracked_.erase(r);
    forgetCachedResource(r);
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

void SotwSubscriptionState::forgetCachedResource(absl::string_view name) {
  auto it = last_accepted_name_to_fingerprint_.find(name);
  if (it == last_accepted_name_to_fingerprint_.end()) {
    return;
  }
  last_accepted_by_fingerprint_.erase(it->second);
  last_accepted_name_to_fingerprint_.erase(it);
}

void SotwSubscriptionState::handleGoodResponse(
    envoy::service::discovery::v3::DiscoveryResponse& message) {
  Protobuf::Arena batch_arena(resource_decoder_->arenaOptions());
  std::vector<DecodedResourcePtr> non_heartbeat_resources;
  non_heartbeat_resources.reserve(message.resources().size());

  const bool skip_unchanged =
      !xds_resources_delegate_.has_value() && !reuse_unchanged_resources_ &&
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.sotw_skip_unchanged_resources");
  static constexpr absl::string_view kClaTypeUrl =
      "type.googleapis.com/envoy.config.endpoint.v3.ClusterLoadAssignment";
  const bool is_eds = (message.type_url() == kClaTypeUrl);

  struct PendingAcceptedEntry {
    RawPayloadHash fp;
    CachedResourceInfo info;
  };
  std::vector<PendingAcceptedEntry> pending_accepted;
  if (skip_unchanged) {
    pending_accepted.reserve(message.resources().size());
  }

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

      if (skip_unchanged) {
        envoy::service::discovery::v3::Resource wrapped;
        const bool is_wrapped = any.Is<envoy::service::discovery::v3::Resource>();
        const Protobuf::Any* inner_any = &any;
        bool has_resource = true;
        if (is_wrapped) {
          THROW_IF_NOT_OK(MessageUtil::unpackTo(any, wrapped));
          has_resource = wrapped.has_resource();
          inner_any = &wrapped.resource();
        }
        if (has_resource && !last_accepted_by_fingerprint_.empty()) {
          const RawPayloadHash fp = computeRawPayloadHash(*inner_any);
          if (const auto it = last_accepted_by_fingerprint_.find(fp);
              it != last_accepted_by_fingerprint_.end() && !it->second.has_endpoint_stale_after) {
            const CachedResourceInfo& cached = it->second;
            bool wrapper_matches = true;
            if (is_wrapped) {
              if (wrapped.name() != cached.name ||
                  static_cast<size_t>(wrapped.aliases_size()) != cached.aliases.size()) {
                wrapper_matches = false;
              } else {
                for (int i = 0; i < wrapped.aliases_size(); ++i) {
                  if (wrapped.aliases(i) != cached.aliases[i]) {
                    wrapper_matches = false;
                    break;
                  }
                }
              }
            }
            if (wrapper_matches && callbacks().canSkipUnchangedResource(cached.name)) {
              std::optional<std::chrono::milliseconds> ttl =
                  (is_wrapped && wrapped.has_ttl())
                      ? std::make_optional(std::chrono::milliseconds(
                            DurationUtil::durationToMilliseconds(wrapped.ttl())))
                      : std::nullopt;
              std::optional<envoy::config::core::v3::Metadata> metadata =
                  (is_wrapped && wrapped.has_metadata()) ? std::make_optional(wrapped.metadata())
                                                         : std::nullopt;
              auto unchanged = DecodedResourceImpl::unchanged(cached.name, cached.aliases,
                                                              message.version_info(), ttl,
                                                              std::move(metadata), fp);
              setResourceTtl(*unchanged);
              non_heartbeat_resources.push_back(std::move(unchanged));
              continue;
            }
          }
        }
        // Cache miss: decode using the already-unpacked Resource wrapper when wrapped.
        DecodedResourceImplPtr decoded_resource;
        if (is_wrapped) {
          wrapped.set_version(message.version_info());
          decoded_resource =
              DecodedResourceImpl::fromResource(*resource_decoder_, wrapped, batch_arena);
        } else {
          decoded_resource = THROW_OR_RETURN_VALUE(
              DecodedResourceImpl::fromResource(*resource_decoder_, any, message.version_info(),
                                                batch_arena),
              DecodedResourceImplPtr);
        }
        setResourceTtl(*decoded_resource);
        if (isHeartbeatResource(*decoded_resource, message.version_info())) {
          continue;
        }
        if (const auto fp = decoded_resource->rawPayloadHash(); fp.has_value()) {
          bool has_stale_after = false;
          if (is_eds && decoded_resource->hasResource()) {
            const auto& cla =
                Protobuf::DynamicCastMessage<envoy::config::endpoint::v3::ClusterLoadAssignment>(
                    decoded_resource->resource());
            has_stale_after = PROTOBUF_GET_MS_OR_DEFAULT(cla.policy(), endpoint_stale_after, 0) > 0;
          }
          pending_accepted.push_back(PendingAcceptedEntry{
              *fp, CachedResourceInfo{decoded_resource->name(), decoded_resource->aliases(),
                                      has_stale_after}});
        }
        non_heartbeat_resources.push_back(std::move(decoded_resource));
        continue;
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

  if (skip_unchanged) {
    const bool is_wildcard =
        names_tracked_.empty() || names_tracked_.contains(Envoy::Config::Wildcard);
    if (is_wildcard && !last_accepted_name_to_fingerprint_.empty()) {
      absl::flat_hash_set<absl::string_view> present_names;
      present_names.reserve(non_heartbeat_resources.size());
      for (const auto& r : non_heartbeat_resources) {
        present_names.insert(r->name());
      }
      std::vector<std::string> removed_names;
      for (const auto& [cached_name, _] : last_accepted_name_to_fingerprint_) {
        if (!present_names.contains(cached_name)) {
          removed_names.push_back(cached_name);
        }
      }
      for (const auto& removed_name : removed_names) {
        forgetCachedResource(removed_name);
      }
    }
    for (auto& entry : pending_accepted) {
      forgetCachedResource(entry.info.name);
      last_accepted_name_to_fingerprint_[entry.info.name] = entry.fp;
      last_accepted_by_fingerprint_[entry.fp] = std::move(entry.info);
    }
  }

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
    forgetCachedResource(resource);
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

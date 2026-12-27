#include "source/extensions/config_subscription/grpc/xds_mux/delta_subscription_state.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "envoy/event/dispatcher.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/common/hash.h"
#include "source/common/config/utility.h"
#include "source/common/runtime/runtime_features.h"

namespace Envoy {
namespace Config {
namespace XdsMux {

DeltaSubscriptionState::DeltaSubscriptionState(std::string type_url,
                                               UntypedConfigUpdateCallbacks& watch_map,
                                               Event::Dispatcher& dispatcher,
                                               XdsConfigTrackerOptRef xds_config_tracker,
                                               bool explicit_wildcard_interest)
    : BaseSubscriptionState(std::move(type_url), watch_map, dispatcher, xds_config_tracker),
      // TODO(snowp): Hard coding VHDS here is temporary until we can move it away from relying on
      // empty resources as updates.
      supports_heartbeats_(type_url_ != "envoy.config.route.v3.VirtualHost"),
      explicit_wildcard_interest_(explicit_wildcard_interest),
      enable_prefix_glob_subscription_(
          Runtime::runtimeFeatureEnabled("envoy.restart_features.xds_prefix_glob_subscription")) {}

DeltaSubscriptionState::~DeltaSubscriptionState() = default;

void DeltaSubscriptionState::updateSubscriptionInterest(
    const absl::flat_hash_set<std::string>& cur_added,
    const absl::flat_hash_set<std::string>& cur_removed) {
  for (const auto& a : cur_added) {
    if (enable_prefix_glob_subscription_ && a == EmptyPrefixGlob) {
      // A glob with an empty prefix is invalid, so it is never sent to the server.
      IS_ENVOY_BUG("delta subscription: the \"/*\" glob is invalid and is not subscribed to");
      continue;
    }
    if (in_initial_legacy_wildcard_ && a != Wildcard) {
      in_initial_legacy_wildcard_ = false;
    }
    if (enable_prefix_glob_subscription_ && Utility::isPrefixGlob(a)) {
      // A glob never holds a version. The resources under its prefix already received via the
      // wildcard stay in wildcard_resource_state_ for now, and move to this bucket when the
      // server sends them again or the wildcard is unsubscribed.
      prefix_glob_resource_state_.try_emplace(std::string(Utility::prefixGlobNamespace(a)));
      requested_resource_state_.insert_or_assign(a, ResourceState::waitingForServer());
    } else if (auto it = wildcard_resource_state_.find(a); it != wildcard_resource_state_.end()) {
      // If the requested resource existed as a wildcard resource,
      // transition it to requested. Otherwise mark it as a resource
      // waiting for the server to receive the version.
      requested_resource_state_.insert_or_assign(a, ResourceState::withVersion(it->second));
      wildcard_resource_state_.erase(it);
    } else if (auto version = takePrefixGlobResourceVersion(a); version.has_value()) {
      requested_resource_state_.insert_or_assign(a, ResourceState::withVersion(*version));
    } else if (it = ambiguous_resource_state_.find(a); it != ambiguous_resource_state_.end()) {
      requested_resource_state_.insert_or_assign(a, ResourceState::withVersion(it->second));
      ambiguous_resource_state_.erase(it);
    } else if (auto alias_it = alias_resource_state_.find(a);
               alias_it != alias_resource_state_.end()) {
      // Its recorded aliases are kept: if we lose interest in its name, it stays tracked while any
      // of them is interesting.
      requested_resource_state_.insert_or_assign(a, ResourceState::withVersion(alias_it->second));
      alias_resource_state_.erase(alias_it);
    } else {
      requested_resource_state_.insert_or_assign(a, ResourceState::waitingForServer());
    }
    ASSERT(requested_resource_state_.contains(a));
    assertSingleState(a);
    // If interest in a resource is removed-then-added (all before a discovery request
    // can be sent), we must treat it as a "new" addition: our user may have forgotten its
    // copy of the resource after instructing us to remove it, and need to be reminded of it.
    names_removed_.erase(a);
    names_added_.insert(a);
  }
  // Aliases we lost interest in by name. They are forgotten after the globs and the wildcard are
  // handled below, so that the fate of their canonical resources does not depend on the order of
  // cur_removed.
  std::vector<absl::string_view> removed_aliases;
  for (const auto& r : cur_removed) {
    auto actually_erased = false;
    // The resource we have lost the interest in could also come from our wildcard subscription. We
    // just don't know it at this point. Instead of removing it outright, mark the resource as not
    // interesting to us any more and the server will send us an update. A resource covered by an
    // active "<prefix>/*" glob, by its name, or by an interesting alias is kept under that instead.
    // If none covers it then there is no ambiguity and just drop the resource.
    if (auto it = requested_resource_state_.find(r); it != requested_resource_state_.end()) {
      // Wildcard, glob and alias resources always have a version. If our requested resource has no
      // version, it won't be one of them then. If r is Wildcard or a glob itself, then it never has
      // a version attached to it, so it will not be kept.
      std::optional<std::string> version;
      if (!it->second.isWaitingForServer()) {
        version = it->second.version();
      }
      requested_resource_state_.erase(it);
      if (version.has_value()) {
        const bool relocated =
            relocateResource(r, std::move(*version), WildcardFallback::Ambiguous);
        if (!relocated && ttl_.contains(r)) {
          // A TTL left behind would later fire an empty update for a resource we no longer track.
          ttl_.clear(r);
        }
      }
      actually_erased = true;
    }
    ASSERT(!requested_resource_state_.contains(r));
    // Ideally, when interest in a resource is added-then-removed in between requests,
    // we would avoid putting a superfluous "unsubscribe [resource that was never subscribed]"
    // in the request. However, the removed-then-added case *does* need to go in the request,
    // and due to how we accomplish that, it's difficult to distinguish remove-add-remove from
    // add-remove (because "remove-add" has to be treated as equivalent to just "add").
    names_added_.erase(r);
    if (actually_erased) {
      names_removed_.insert(r);
      in_initial_legacy_wildcard_ = false;
      // Defer forgetting this alias until all of cur_removed (including "*" and globs) is applied,
      // so relocating any orphaned canonical resources sees the final subscription state.
      if (alias_map_.hasAlias(r)) {
        removed_aliases.push_back(r);
      }
    }
  }
  // This runs after the loop above, so it sees whether "*" is still subscribed once this update is
  // applied.
  if (!prefix_glob_resource_state_.empty()) {
    dropRemovedPrefixGlobs(cur_removed);
  }
  // If we unsubscribe from wildcard resource, drop the resources that came from wildcard from
  // cache, except those still covered by an active "<prefix>/*" glob.
  if (cur_removed.contains(Wildcard)) {
    dropWildcardResources();
  }
  // Relocate resources whose last interesting alias was dropped (dropped "<prefix>/*" keys were
  // already forgotten by dropRemovedPrefixGlobs() above, so forgetAlias() is a no-op for them).
  for (const absl::string_view alias : removed_aliases) {
    relocateOrphanedAliasedResources(alias_map_.forgetAlias(alias));
  }
}

void DeltaSubscriptionState::dropRemovedPrefixGlobs(
    const absl::flat_hash_set<std::string>& removed) {
  absl::flat_hash_set<absl::string_view> dropped_prefixes;
  for (const auto& r : removed) {
    if (const absl::string_view prefix = Utility::prefixGlobNamespace(r);
        !prefix.empty() && prefix_glob_resource_state_.contains(prefix)) {
      dropped_prefixes.insert(prefix);
    }
  }
  if (dropped_prefixes.empty()) {
    return;
  }

  if (requested_resource_state_.contains(Wildcard)) {
    // Everything under the prefixes is still covered by "*", so no TTL is dropped. The ambiguous
    // resources under the prefixes stay ambiguous for the same reason.
    relocateDroppedPrefixGlobResources(dropped_prefixes);
    return;
  }
  // A TTL left behind would later fire an empty update for a resource we no longer track.
  const auto scoped_update = ttl_.scopedTtlUpdate();
  relocateDroppedPrefixGlobResources(dropped_prefixes);
  // Drop the ambiguous resources under the prefixes, which were only ambiguous because of these
  // globs.
  absl::erase_if(ambiguous_resource_state_, [this, &dropped_prefixes](const auto& entry) {
    if (!dropped_prefixes.contains(Utility::resourceNamespace(entry.first))) {
      return false;
    }
    ttl_.clear(entry.first);
    return true;
  });
}

void DeltaSubscriptionState::relocateDroppedPrefixGlobResources(
    const absl::flat_hash_set<absl::string_view>& dropped_prefixes) {
  // Erase the buckets first, so that their resources are relocated as no longer covered by them.
  std::vector<std::pair<std::string, std::string>> dropped_resources;
  for (const absl::string_view prefix : dropped_prefixes) {
    auto bucket_it = prefix_glob_resource_state_.find(prefix);
    for (auto& [name, version] : bucket_it->second) {
      dropped_resources.emplace_back(name, std::move(version));
    }
    prefix_glob_resource_state_.erase(bucket_it);
  }
  // Forget the dropped "<prefix>/*" subscription keys before relocating, so that a resource of the
  // buckets doesn't move to alias_resource_state_ because of one of them.
  for (const absl::string_view prefix : dropped_prefixes) {
    relocateOrphanedAliasedResources(alias_map_.forgetAlias(absl::StrCat(prefix, "/*")));
  }
  // Resources still covered by "*" keep their versions as wildcard resources.
  for (auto& [name, version] : dropped_resources) {
    if (!relocateResource(name, std::move(version), WildcardFallback::Wildcard)) {
      ttl_.clear(name);
    }
  }
}

void DeltaSubscriptionState::dropWildcardResources() {
  // A TTL left behind would later fire an empty update for a resource we no longer track.
  const auto scoped_update = ttl_.scopedTtlUpdate();
  absl::node_hash_map<std::string, std::string> dropped_resources;
  dropped_resources.swap(wildcard_resource_state_);
  for (auto& [name, version] : dropped_resources) {
    // This is where the resources received via "*" before a covering glob was added finally move
    // to the bucket of that glob.
    if (!relocateResource(name, std::move(version), WildcardFallback::Wildcard)) {
      ttl_.clear(name);
    }
  }
  // The ambiguous resources under an active glob stay ambiguous.
  absl::erase_if(ambiguous_resource_state_, [this](const auto& entry) {
    if (isCoveredByPrefixGlob(entry.first)) {
      return false;
    }
    ttl_.clear(entry.first);
    return true;
  });
}

// Not having sent any requests yet counts as an "update pending" since you're supposed to resend
// the entirety of your interest at the start of a stream, even if nothing has changed.
bool DeltaSubscriptionState::subscriptionUpdatePending() const {
  if (!explicit_wildcard_interest_) {
    return legacySubscriptionUpdatePending();
  }
  if (!any_request_sent_yet_in_current_stream_) {
    // The first request on a stream states the whole interest, and pending unsubscriptions are
    // dropped from it. So it is only needed if we are interested in some resource; a subscription
    // to every resource is interest in the wildcard. An empty first request would instead be read
    // as the legacy wildcard.
    return !requested_resource_state_.empty();
  }
  if (!names_added_.empty() || !names_removed_.empty()) {
    return true;
  }

  // Only the dynamic context may have changed. A delta request is a diff, so an empty one doesn't
  // change the subscription: it can't add a legacy wildcard the server doesn't already assume, as
  // the first request was sent and was only empty for an interest in the wildcard.
  return dynamicContextChanged();
}

bool DeltaSubscriptionState::legacySubscriptionUpdatePending() const {
  if (!names_added_.empty() || !names_removed_.empty()) {
    return true;
  }
  // At this point, we have no new resources to subscribe to or any
  // resources to unsubscribe from.
  if (!any_request_sent_yet_in_current_stream_) {
    // If we haven't sent anything on the current stream, but we are actually interested in some
    // resource then we obviously need to let the server know about those.
    if (!requested_resource_state_.empty()) {
      return true;
    }
    // So there are no new names and we are interested in nothing. This may either mean that we want
    // the legacy wildcard subscription to kick in or we actually unsubscribed from everything. If
    // the latter is true, then we should not be sending any requests. In such case the initial
    // wildcard mode will be false. Otherwise it means that the legacy wildcard request should be
    // sent.
    return in_initial_legacy_wildcard_;
  }

  // At this point, we have no changes in subscription resources and this isn't a first request in
  // the stream, so even if there are no resources we are interested in, we can send the request,
  // because even if it's empty, it won't be interpreted as legacy wildcard subscription, which can
  // only for the first request in the stream. So sending an empty request at this point should be
  // harmless.
  return dynamicContextChanged();
}

void DeltaSubscriptionState::markStreamFresh(bool should_send_initial_resource_versions) {
  any_request_sent_yet_in_current_stream_ = false;
  should_send_initial_resource_versions_ = should_send_initial_resource_versions;
}

bool DeltaSubscriptionState::isHeartbeatResource(
    const envoy::service::discovery::v3::Resource& resource) const {
  if (!supports_heartbeats_) {
    return false;
  }
  if (resource.has_resource()) {
    return false;
  }

  if (const auto maybe_resource = getRequestedResourceState(resource.name());
      maybe_resource.has_value()) {
    return !maybe_resource->isWaitingForServer() && resource.version() == maybe_resource->version();
  }

  if (const PrefixGlobBucket* bucket = prefixGlobBucketFor(resource.name()); bucket != nullptr) {
    if (const auto itr = bucket->find(resource.name()); itr != bucket->end()) {
      return resource.version() == itr->second;
    }
  }

  if (const auto itr = wildcard_resource_state_.find(resource.name());
      itr != wildcard_resource_state_.end()) {
    return resource.version() == itr->second;
  }

  if (const auto itr = ambiguous_resource_state_.find(resource.name());
      itr != ambiguous_resource_state_.end()) {
    // In theory we should move the ambiguous resource to wildcard, because probably we shouldn't be
    // getting heartbeat responses about resources that we are not interested in, but the server
    // could have sent this heartbeat before it learned about our lack of interest in the resource.
    return resource.version() == itr->second;
  }

  if (const auto itr = alias_resource_state_.find(resource.name());
      itr != alias_resource_state_.end()) {
    return resource.version() == itr->second;
  }

  return false;
}

void DeltaSubscriptionState::handleGoodResponse(
    envoy::service::discovery::v3::DeltaDiscoveryResponse& message) {
  absl::flat_hash_set<std::string> names_added_removed;

  for (const auto& resource : message.resources()) {
    if (!names_added_removed.insert(resource.name()).second) {
      throwEnvoyExceptionOrPanic(
          fmt::format("duplicate name {} found among added/updated resources", resource.name()));
    }
    // A non-xdstp name ending in "/*" is a glob collection, which can't name a single resource:
    // the server couldn't remove it without also clearing the whole collection.
    if (enable_prefix_glob_subscription_ && Utility::hasPrefixGlobSuffix(resource.name())) {
      throwEnvoyExceptionOrPanic(fmt::format(
          "resource name {} ending in '/*' is a glob collection, not a resource", resource.name()));
    }
    // Neither can an alias, which names the resource it resolves to: "/*" is reserved for glob
    // collection selectors (TP4). Accepting one would also make the alias ambiguous with the
    // "<prefix>/*" key that alias_map_ records for a glob-covered alias. With prefix globs
    // disabled, such an alias is a plain name.
    if (enable_prefix_glob_subscription_) {
      for (const absl::string_view alias : resource.aliases()) {
        if (Utility::hasPrefixGlobSuffix(alias)) {
          throwEnvoyExceptionOrPanic(
              fmt::format("alias {} of resource {} ending in '/*' is a glob collection, not a "
                          "resource",
                          alias, resource.name()));
        }
      }
    }
    if (isHeartbeatResource(resource)) {
      continue;
    }
    // DeltaDiscoveryResponses for unresolved aliases don't contain an actual resource
    if (!resource.has_resource() && resource.aliases_size() > 0) {
      continue;
    }
    if (message.type_url() != resource.resource().type_url()) {
      throwEnvoyExceptionOrPanic(
          fmt::format("type URL {} embedded in an individual Any does not match "
                      "the message-wide type URL {} in DeltaDiscoveryResponse {}",
                      resource.resource().type_url(), message.type_url(), message.DebugString()));
    }
  }
  for (const auto& name : message.removed_resources()) {
    if (!names_added_removed.insert(name).second) {
      throwEnvoyExceptionOrPanic(
          fmt::format("duplicate name {} found in the union of added+removed resources", name));
    }
  }

  // Reorder the resources in the response, having all the non-heartbeat
  // resources at the front of the list. Note that although there's no
  // requirement to keep stable ordering, we do so to process the resources in
  // the order they were sent.
  auto last_non_heartbeat = std::stable_partition(
      message.mutable_resources()->begin(), message.mutable_resources()->end(),
      [&](const envoy::service::discovery::v3::Resource& resource) {
        return !isHeartbeatResource(resource);
      });

  auto non_heartbeat_resources_span = absl::MakeConstSpan(
      message.resources().data(), last_non_heartbeat - message.resources().begin());
  // A subscribed "<prefix>/*" glob in removed_resources tells that the collection is empty now, so
  // the resources we hold whose canonical names are under it are removed too. A flat-named
  // resource answering a glob-covered alias is removed by its canonical name, not by "<prefix>/*":
  // the glob collection is defined by resource names, and an emptied glob says nothing about a
  // resource that merely has an alias under it (it may still answer other aliases). The glob
  // itself stays in the list, as it completes the initial fetch of the watches subscribed to it.
  const std::vector<std::string> glob_members_removed =
      removedPrefixGlobMembers(message.removed_resources(), names_added_removed);
  Protobuf::RepeatedPtrField<std::string> expanded_removed_resources;
  if (!glob_members_removed.empty()) {
    expanded_removed_resources = message.removed_resources();
    for (const std::string& name : glob_members_removed) {
      expanded_removed_resources.Add(std::string(name));
    }
  }
  const Protobuf::RepeatedPtrField<std::string>& removed_resources =
      glob_members_removed.empty() ? message.removed_resources() : expanded_removed_resources;

  // TODO(wbpcode): if some watches applied their resources but others rejected theirs (a
  // WatchUpdateException, or LDS/CDS applying the valid resources and returning an error), the
  // throw below skips the version and TTL bookkeeping for the applied resources too. That leaves
  // stale versions in initial_resource_versions, keeps stale TTL timers, and NACKs later
  // heartbeats. Record state for the resources that weren't rejected before propagating the error.
  callbacks().onConfigUpdate(non_heartbeat_resources_span, removed_resources,
                             message.system_version_info());

  // Processing point when resources are successfully ingested.
  if (xds_config_tracker_.has_value() && xds_config_tracker_->enabled()) {
    xds_config_tracker_->onConfigAcceptedWithResponse(message, non_heartbeat_resources_span,
                                                      removed_resources);
  }

  {
    const auto scoped_update = ttl_.scopedTtlUpdate();
    for (const auto& resource : message.resources()) {
      addResourceStateFromServer(resource);
    }
    // The resources under an emptied glob are gone, so their TTLs must not fire later.
    for (const std::string& name : glob_members_removed) {
      ttl_.clear(name);
    }
  }

  // If a resource is gone, there is no longer a meaningful version for it that makes sense to
  // provide to the server upon stream reconnect: either it will continue to not exist, in which
  // case saying nothing is fine, or the server will bring back something new, which we should
  // receive regardless (which is the logic that not specifying a version will get you).
  //
  // So, leave the version map entry present but blank if we are still interested in the resource.
  // It will be left out of initial_resource_versions messages, but will remind us to explicitly
  // tell the server "I'm cancelling my subscription" when we lose interest. In case of resources
  // received as a part of the wildcard or "<prefix>/*" subscription or resources we already lost
  // interest in, we just drop them. A "<prefix>/*" glob listed here tells that no resource
  // currently matches it; the glob itself stays subscribed.
  for (const auto& resource_name : removed_resources) {
    removeResourceStateFromServer(resource_name);
  }
  ENVOY_LOG(debug, "Delta config for {} accepted with {} resources added, {} removed", typeUrl(),
            message.resources().size(), removed_resources.size());
}

std::vector<std::string> DeltaSubscriptionState::removedPrefixGlobMembers(
    const Protobuf::RepeatedPtrField<std::string>& removed_resources,
    const absl::flat_hash_set<std::string>& names_in_response) const {
  if (prefix_glob_resource_state_.empty()) {
    return {};
  }
  absl::flat_hash_set<absl::string_view> emptied_prefixes;
  for (const auto& name : removed_resources) {
    if (const absl::string_view prefix = Utility::prefixGlobNamespace(name);
        !prefix.empty() && prefix_glob_resource_state_.contains(prefix)) {
      emptied_prefixes.insert(prefix);
    }
  }
  if (emptied_prefixes.empty()) {
    return {};
  }

  // A resource also subscribed to by its exact name is in requested_resource_state_ and is not
  // collected, so the watches subscribed to it keep it. A resource already listed in the response
  // is left to that listing.
  std::vector<std::string> members;
  const auto collect = [&](const std::string& name) {
    if (emptied_prefixes.contains(Utility::resourceNamespace(name)) &&
        !names_in_response.contains(name)) {
      members.push_back(name);
    }
  };
  for (const absl::string_view prefix : emptied_prefixes) {
    for (const auto& [name, _] : prefix_glob_resource_state_.find(prefix)->second) {
      collect(name);
    }
  }
  for (const auto& [name, _] : wildcard_resource_state_) {
    collect(name);
  }
  for (const auto& [name, _] : ambiguous_resource_state_) {
    collect(name);
  }
  // A resource received in answer to an alias before the glob covering its own name was added.
  for (const auto& [name, _] : alias_resource_state_) {
    collect(name);
  }
  // Keep the order of the removals deterministic.
  std::sort(members.begin(), members.end());
  return members;
}

std::unique_ptr<envoy::service::discovery::v3::DeltaDiscoveryRequest>
DeltaSubscriptionState::getNextRequestInternal() {
  auto request = std::make_unique<envoy::service::discovery::v3::DeltaDiscoveryRequest>();
  request->set_type_url(typeUrl());
  if (!any_request_sent_yet_in_current_stream_) {
    any_request_sent_yet_in_current_stream_ = true;
    const bool is_legacy_wildcard = isInitialRequestForLegacyWildcard();
    // initial_resource_versions "must be populated for first request in a stream".
    // Also, since this might be a new server, we must explicitly state *all* of our subscription
    // interest.
    for (auto const& [resource_name, resource_state] : requested_resource_state_) {
      if (should_send_initial_resource_versions_) {
        // Populate initial_resource_versions with the resource versions we currently have.
        // Resources we are interested in, but are still waiting to get any version of from the
        // server, do not belong in initial_resource_versions. (But do belong in new subscriptions!)
        if (!resource_state.isWaitingForServer()) {
          (*request->mutable_initial_resource_versions())[resource_name] = resource_state.version();
        }
      }
      // We are going over a list of resources that we are interested in, so add them to
      // resource_names_subscribe.
      names_added_.insert(resource_name);
    }
    if (should_send_initial_resource_versions_) {
      for (auto const& [resource_name, resource_version] : wildcard_resource_state_) {
        (*request->mutable_initial_resource_versions())[resource_name] = resource_version;
      }
      for (auto const& bucket : prefix_glob_resource_state_) {
        for (auto const& [resource_name, resource_version] : bucket.second) {
          (*request->mutable_initial_resource_versions())[resource_name] = resource_version;
        }
      }
      for (auto const& [resource_name, resource_version] : ambiguous_resource_state_) {
        (*request->mutable_initial_resource_versions())[resource_name] = resource_version;
      }
      // Resources tracked through an alias are reported under their canonical names, so the server
      // need not resend them for the still-subscribed aliases.
      for (auto const& [resource_name, resource_version] : alias_resource_state_) {
        (*request->mutable_initial_resource_versions())[resource_name] = resource_version;
      }
    }
    // If this is a legacy wildcard request, then make sure that the resource_names_subscribe is
    // empty.
    if (is_legacy_wildcard) {
      names_added_.clear();
    }
    names_removed_.clear();
  }

  std::copy(names_added_.begin(), names_added_.end(),
            Protobuf::RepeatedFieldBackInserter(request->mutable_resource_names_subscribe()));
  std::copy(names_removed_.begin(), names_removed_.end(),
            Protobuf::RepeatedFieldBackInserter(request->mutable_resource_names_unsubscribe()));
  names_added_.clear();
  names_removed_.clear();

  return request;
}

bool DeltaSubscriptionState::isInitialRequestForLegacyWildcard() {
  if (explicit_wildcard_interest_) {
    // The first request on a stream states the whole interest. If that is only the wildcard, send
    // it in the legacy form (no names), which is equivalent and also understood by older servers.
    return requested_resource_state_.size() == 1 &&
           requested_resource_state_.begin()->first == Wildcard;
  }
  if (in_initial_legacy_wildcard_) {
    requested_resource_state_.insert_or_assign(Wildcard, ResourceState::waitingForServer());
    ASSERT(requested_resource_state_.contains(Wildcard));
    ASSERT(!wildcard_resource_state_.contains(Wildcard));
    ASSERT(!ambiguous_resource_state_.contains(Wildcard));
    return true;
  }

  // If we are here, this means that we lost our initial wildcard mode, because we subscribed to
  // something in the past. We could still be in the situation now that all we are subscribed to now
  // is wildcard resource, so in such case try to send a legacy wildcard subscription request
  // anyway. For this to happen, two conditions need to apply:
  //
  // 1. No change in interest.
  // 2. The only requested resource is Wildcard resource.
  //
  // The invariant of the code here is that this code is executed only when
  // subscriptionUpdatePending actually returns true, which in our case can only happen if the
  // requested resources state_ isn't empty.
  ASSERT(!requested_resource_state_.empty());

  // If our subscription interest didn't change then the first condition for using legacy wildcard
  // subscription is met.
  if (!names_added_.empty() || !names_removed_.empty()) {
    return false;
  }
  // If we requested only a wildcard resource then the second condition for using legacy wildcard
  // condition is met.
  return requested_resource_state_.size() == 1 &&
         requested_resource_state_.begin()->first == Wildcard;
}

void DeltaSubscriptionState::addResourceStateFromServer(
    const envoy::service::discovery::v3::Resource& resource) {
  if (auto maybe_resource = getRequestedResourceState(resource.name());
      maybe_resource.has_value()) {
    // It is a resource that we requested explicitly.
    maybe_resource->setVersion(resource.version());
    setResourceTtl(resource);
    // Its answered aliases keep it tracked if we lose interest in its name.
    recordInterestingAliases(resource);
    assertSingleState(resource.name());
    return;
  }
  // Record the answered aliases first, even when the resource is tracked anyway (it is covered by
  // a glob or the wildcard, or it answered another alias before), so that it stays tracked for as
  // long as any of them is interesting.
  const bool answered_alias = recordInterestingAliases(resource);
  if (PrefixGlobBucket* bucket = prefixGlobBucketFor(resource.name()); bucket != nullptr) {
    // It is a resource that is a part of an active "<prefix>/*" subscription. It may have been
    // received via the wildcard or an alias or have been ambiguous before, which this resolves.
    bucket->insert_or_assign(resource.name(), resource.version());
    setResourceTtl(resource);
    wildcard_resource_state_.erase(resource.name());
    ambiguous_resource_state_.erase(resource.name());
    alias_resource_state_.erase(resource.name());
  } else if (answered_alias || alias_resource_state_.contains(resource.name())) {
    // It is a resource sent under its canonical name in answer to an interesting alias. This takes
    // precedence over the wildcard, so it stays tracked while the alias is interesting.
    alias_resource_state_.insert_or_assign(resource.name(), resource.version());
    setResourceTtl(resource);
    wildcard_resource_state_.erase(resource.name());
    ambiguous_resource_state_.erase(resource.name());
  } else if (requested_resource_state_.contains(Wildcard)) {
    // It is a resource that is a part of our wildcard request.
    wildcard_resource_state_.insert_or_assign(resource.name(), resource.version());
    setResourceTtl(resource);
    // The resource could be ambiguous before, but now the ambiguity
    // is resolved.
    ambiguous_resource_state_.erase(resource.name());
  }
  // Otherwise, we are not subscribed to wildcard, a covering glob or an answered alias, so we only
  // take resources that we explicitly requested and ignore the others.
  // NOTE: This is not gonna work for xdstp resources with glob resource matching.
  assertSingleState(resource.name());
}

bool DeltaSubscriptionState::recordInterestingAliases(
    const envoy::service::discovery::v3::Resource& resource) {
  // A response for an alias that could not be resolved carries no resource and is named after the
  // alias, so there is no canonical resource to track.
  if (!resource.has_resource() || resource.aliases().empty()) {
    return false;
  }
  // Keys are only added, never replaced (see AliasMap): a later update may list fewer aliases.
  bool answered_alias = false;
  for (const absl::string_view alias : resource.aliases()) {
    // Interest in its own name or in "*" is handled by the other state maps.
    if (alias == resource.name() || alias == Wildcard) {
      continue;
    }
    // An alias may be both requested by name and covered by a glob; record both keys, so that the
    // resource stays tracked until we lose interest in both.
    if (requested_resource_state_.contains(alias)) {
      alias_map_.add(resource.name(), alias);
      answered_alias = true;
    }
    if (isCoveredByPrefixGlob(alias)) {
      alias_map_.add(resource.name(), absl::StrCat(Utility::resourceNamespace(alias), "/*"));
      answered_alias = true;
    }
  }
  return answered_alias;
}

void DeltaSubscriptionState::relocateOrphanedAliasedResources(absl::Span<const std::string> names) {
  for (const absl::string_view name : names) {
    ASSERT(!alias_map_.aliasesFor(name).has_value());
    // A resource requested by its name or covered by a glob doesn't depend on its aliases.
    auto state = alias_resource_state_.find(name);
    if (state == alias_resource_state_.end()) {
      continue;
    }
    std::string version = std::move(state->second);
    alias_resource_state_.erase(state);
    // As with a requested resource we lost interest in, such a resource could also come from our
    // wildcard subscription, so keep its version as ambiguous then.
    if (!relocateResource(name, std::move(version), WildcardFallback::Ambiguous)) {
      // A TTL left behind would later fire an empty update for a resource we no longer track.
      ttl_.clear(std::string(name));
    }
  }
}

bool DeltaSubscriptionState::relocateResource(absl::string_view name, std::string version,
                                              WildcardFallback wildcard_fallback) {
  ASSERT(!requested_resource_state_.contains(name));
  if (PrefixGlobBucket* bucket = prefixGlobBucketFor(name); bucket != nullptr) {
    // Unlike the wildcard, a "<prefix>/*" glob covers a resource by its name alone, so the server
    // won't send the resource again and it is simply kept as a glob resource.
    bucket->insert_or_assign(name, std::move(version));
  } else if (alias_map_.aliasesFor(name).has_value()) {
    // It still answers an interesting alias, which the server won't send again either.
    alias_resource_state_.insert_or_assign(name, std::move(version));
  } else if (requested_resource_state_.contains(Wildcard)) {
    if (wildcard_fallback == WildcardFallback::Wildcard) {
      wildcard_resource_state_.insert_or_assign(name, std::move(version));
    } else {
      ambiguous_resource_state_.insert_or_assign(name, std::move(version));
    }
  } else {
    // Nothing covers it anymore; the caller drops it and clears its TTL.
    assertSingleState(name);
    return false;
  }
  assertSingleState(name);
  return true;
}

bool DeltaSubscriptionState::removeResourceStateFromServer(absl::string_view resource_name) {
  // The resource is gone, so it no longer answers any alias. Removal by canonical name is the only
  // way the server removes an aliased resource; if it comes back, it must answer its aliases anew
  // to be tracked through them.
  alias_map_.forgetCanonical(resource_name);
  // What to do when a resource is removed depends on whether it is a resource that we explicitly
  // requested or reaches us via the wildcard, "<prefix>/*" subscription or an alias.
  if (auto maybe_resource = getRequestedResourceState(resource_name); maybe_resource.has_value()) {
    maybe_resource->setAsWaitingForServer();
    return true;
  }
  const bool erased_from_glob = takePrefixGlobResourceVersion(resource_name).has_value();
  return (wildcard_resource_state_.erase(resource_name) +
          ambiguous_resource_state_.erase(resource_name) +
          alias_resource_state_.erase(resource_name)) > 0 ||
         erased_from_glob;
}

void DeltaSubscriptionState::assertSingleState(absl::string_view name) const {
  ASSERT(stateCount(name) <= 1, fmt::format("resource {} is tracked in several state maps", name));
}

size_t DeltaSubscriptionState::stateCount(absl::string_view name) const {
  const PrefixGlobBucket* bucket = prefixGlobBucketFor(name);
  return requested_resource_state_.contains(name) + wildcard_resource_state_.contains(name) +
         (bucket != nullptr && bucket->contains(name)) + ambiguous_resource_state_.contains(name) +
         alias_resource_state_.contains(name);
}

void DeltaSubscriptionState::setResourceTtl(
    const envoy::service::discovery::v3::Resource& resource) {
  if (resource.has_ttl()) {
    ttl_.add(std::chrono::milliseconds(DurationUtil::durationToMilliseconds(resource.ttl())),
             resource.name());
  } else {
    ttl_.clear(resource.name());
  }
}

void DeltaSubscriptionState::ttlExpiryCallback(const std::vector<std::string>& expired) {
  Protobuf::RepeatedPtrField<std::string> removed_resources;
  for (const auto& resource : expired) {
    if (removeResourceStateFromServer(resource)) {
      removed_resources.Add(std::string(resource));
    }
  }
  callbacks().onConfigUpdate({}, removed_resources, "");
}

OptRef<DeltaSubscriptionState::ResourceState>
DeltaSubscriptionState::getRequestedResourceState(absl::string_view resource_name) {
  auto itr = requested_resource_state_.find(resource_name);
  if (itr == requested_resource_state_.end()) {
    return {};
  }
  return {itr->second};
}

OptRef<const DeltaSubscriptionState::ResourceState>
DeltaSubscriptionState::getRequestedResourceState(absl::string_view resource_name) const {
  auto itr = requested_resource_state_.find(resource_name);
  if (itr == requested_resource_state_.end()) {
    return {};
  }
  return {itr->second};
}

const DeltaSubscriptionState::PrefixGlobBucket*
DeltaSubscriptionState::prefixGlobBucketFor(absl::string_view resource_name) const {
  // The map is empty unless envoy.restart_features.xds_prefix_glob_subscription is enabled.
  if (prefix_glob_resource_state_.empty()) {
    return nullptr;
  }
  const absl::string_view ns = Utility::resourceNamespace(resource_name);
  if (ns.empty()) {
    return nullptr;
  }
  auto it = prefix_glob_resource_state_.find(ns);
  return it == prefix_glob_resource_state_.end() ? nullptr : &it->second;
}

DeltaSubscriptionState::PrefixGlobBucket*
DeltaSubscriptionState::prefixGlobBucketFor(absl::string_view resource_name) {
  return const_cast<PrefixGlobBucket*>(std::as_const(*this).prefixGlobBucketFor(resource_name));
}

bool DeltaSubscriptionState::isCoveredByPrefixGlob(absl::string_view resource_name) const {
  // A glob shares the namespace of the resources it covers, but is never covered itself.
  return !Utility::isPrefixGlob(resource_name) && prefixGlobBucketFor(resource_name) != nullptr;
}

std::optional<std::string>
DeltaSubscriptionState::takePrefixGlobResourceVersion(absl::string_view resource_name) {
  PrefixGlobBucket* bucket = prefixGlobBucketFor(resource_name);
  if (bucket == nullptr) {
    return std::nullopt;
  }
  auto it = bucket->find(resource_name);
  if (it == bucket->end()) {
    return std::nullopt;
  }
  std::string version = std::move(it->second);
  bucket->erase(it);
  return version;
}

} // namespace XdsMux
} // namespace Config
} // namespace Envoy

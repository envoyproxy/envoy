#pragma once

#include <set>
#include <string>
#include <utility>
#include <vector>

#include "envoy/common/exception.h"
#include "envoy/config/custom_config_validators.h"
#include "envoy/config/eds_resources_cache.h"
#include "envoy/config/subscription.h"
#include "envoy/event/dispatcher.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/common/assert.h"
#include "source/common/common/logger.h"
#include "source/common/config/resource_name.h"
#include "source/common/runtime/runtime_features.h"
#include "source/extensions/config_subscription/grpc/alias_map.h"

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Config {

struct AddedRemoved {
  AddedRemoved(absl::flat_hash_set<std::string>&& added, absl::flat_hash_set<std::string>&& removed)
      : added_(std::move(added)), removed_(std::move(removed)) {}
  absl::flat_hash_set<std::string> added_;
  absl::flat_hash_set<std::string> removed_;
};

struct Watch {
  Watch(SubscriptionCallbacks& callbacks, OpaqueResourceDecoder& resource_decoder)
      : callbacks_(callbacks), resource_decoder_(resource_decoder) {}
  SubscriptionCallbacks& callbacks_;
  OpaqueResourceDecoder& resource_decoder_;
  absl::flat_hash_set<std::string> resource_names_;
  // Needed only for state-of-the-world.
  // Whether the most recent update contained any resources this watch cares about.
  // If true, a new update that also contains no resources can skip this watch.
  bool state_of_the_world_empty_{true};
  // Whether onConfigUpdate() has ever been called on this watch, by a server response or a
  // replay. Only a watch that has never been notified receives a cached resource replay.
  bool notified_{false};
  // Glob patterns this watch accepts via accept() (the "*" wildcard and/or
  // "<prefix>/*" suffix globs). These affect routing only and never the subscription; a watch that
  // holds any of them is never treated as a catch-all (empty-interest) wildcard watch. This is the
  // forward index; the WatchMap keeps the reverse index in accept_wildcard_watches_ and
  // accept_prefix_watches_ (mirroring resource_names_ <-> watch_interest_).
  absl::flat_hash_set<std::string> accept_patterns_;
};

// Thrown by WatchMap::onConfigUpdate() when one or more watches failed to apply their part of an
// update. The failing watches have already been notified via onConfigUpdateFailed(), and the
// remaining watches have applied their updates, so the caller should only NACK the response.
class WatchUpdateException : public EnvoyException {
public:
  using EnvoyException::EnvoyException;
};

// NOTE: Users are responsible for eventually calling removeWatch() on the Watch* returned
//       by addWatch(). We don't expect there to be new users of this class beyond
//       NewGrpcMuxImpl and DeltaSubscriptionImpl (TODO(fredlas) to be renamed).
//
// Manages "watches" of xDS resources. Several xDS callers might ask for a subscription to the same
// resource name "X". The xDS machinery must return to each their very own subscription to X.
// The xDS machinery's "watch" concept accomplishes that, while avoiding parallel redundant xDS
// requests for X. Each of those subscriptions is viewed as a "watch" on X, while behind the scenes
// there is just a single real subscription to that resource name.
//
// This class maintains the watches<-->subscription mapping: it
// 1) delivers updates to all interested watches, and
// 2) tracks which resource names should be {added to,removed from} the subscription when the
//    {first,last} watch on a resource name is {added,removed}.
//
// #1 is accomplished by WatchMap's implementation of the SubscriptionCallbacks interface.
// This interface allows the xDS client to just throw each xDS update message it receives directly
// into WatchMap::onConfigUpdate, rather than having to track the various watches' callbacks.
//
// The information for #2 is returned by updateWatchInterest(); the caller should use it to
// update the subscription accordingly.
//
// A WatchMap is assumed to be dedicated to a single type_url type of resource (EDS, CDS, etc).
//
// The WatchMap can also store the fetched resources in a cache, and allow others to fetch
// resources directly from the cache. This is done for EDS in the following case:
// Assume an active EDS cluster exists with some load-assignment that is kept in the cache.
// If the cluster is updated, and no load-assignment is sent from the xDS server, the
// cached version will be used.
// The WatchMap is responsible to update the cache with the resource contents, and it is
// up to the specific xDS type subscription handler (i.e., EdsClusterImpl), to fetch
// the resource from the cache.
//
// For SDS only, the WatchMap also keeps the last resource delivered for every explicitly
// watched name while at least one watch is interested in it. When a watch that has never been
// notified joins a name that is already subscribed (so no new request is sent and the server
// will not resend an unchanged resource), the cached resource is replayed to that watch on the
// next dispatcher iteration through its regular onConfigUpdate(). Wildcard and glob interest is
// never cached.
class WatchMap : public UntypedConfigUpdateCallbacks, public Logger::Loggable<Logger::Id::config> {
public:
  WatchMap(const std::string& type_url, CustomConfigValidators* config_validators,
           EdsResourcesCacheOptRef eds_resources_cache, Event::Dispatcher& dispatcher,
           bool is_delta)
      : type_url_(type_url), config_validators_(config_validators),
        eds_resources_cache_(eds_resources_cache), is_delta_(is_delta),
        replay_enabled_(type_url == secretTypeUrl()),
        replay_cb_(replay_enabled_
                       ? dispatcher.createSchedulableCallback([this] { replayCachedResources(); })
                       : nullptr),
        enable_prefix_glob_subscription_(
            is_delta &&
            Runtime::runtimeFeatureEnabled("envoy.restart_features.xds_prefix_glob_subscription")) {
    // If eds resources cache is provided, then the type must be ClusterLoadAssignment.
    ASSERT(!eds_resources_cache_.has_value() ||
           (type_url == Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>()));
  }

  // Adds 'callbacks' to the WatchMap, with every possible resource being watched.
  // (Use updateWatchInterest() to narrow it down to some specific names).
  // Returns the newly added watch, to be used with updateWatchInterest and removeWatch.
  Watch* addWatch(SubscriptionCallbacks& callbacks, OpaqueResourceDecoder& resource_decoder);

  // Updates the set of resource names that the given watch should watch.
  // Returns any resource name additions/removals that are unique across all watches. That is:
  // 1) if 'resources' contains X and no other watch cares about X, X will be in added_.
  // 2) if 'resources' does not contain Y, and this watch was the only one that cared about Y,
  //    Y will be in removed_.
  AddedRemoved updateWatchInterest(Watch* watch,
                                   const absl::flat_hash_set<std::string>& update_to_these_names);

  // Incremental counterpart to the single-argument updateWatchInterest(): adds 'resources_to_add'
  // and/or removes 'resources_to_remove' from the watch's interest without disturbing the remaining
  // names it already watches. Returns, in added_, the names that are new across the entire
  // subscription (the caller should subscribe to these) and, in removed_, the names that no watch
  // is interested in anymore (the caller should unsubscribe from these). A name of the form
  // "<prefix>/*" registers a suffix-glob interest: the watch will then receive every resource named
  // "<prefix>/<id>". This is how a watch can accept resources that were not named at addWatch()
  // time (e.g. on-demand or VHDS virtual hosts).
  AddedRemoved updateWatchInterest(Watch* watch,
                                   const absl::flat_hash_set<std::string>& resources_to_add,
                                   const absl::flat_hash_set<std::string>& resources_to_remove);

  // Declares the routing-acceptance patterns for the given watch (replacing any previously declared
  // patterns). These are evaluated FIRST and take precedence: a watch that has declared any accept
  // pattern is routed only the resources matching 'patterns' (plus the concrete names it watches),
  // and is never treated as a catch-all wildcard watch -- even if its resource_names_ is empty or
  // contains "*". This lets a watch subscribe to the wildcard on the wire while routing only a
  // subset (e.g. VHDS virtual hosts under a route configuration). To keep wildcard routing, include
  // "*" in the patterns.
  //
  // Each pattern must be the wildcard "*" (accept every resource) or a "<prefix>/*" glob (accept
  // every resource named "<prefix>/..."). Unlike updateWatchInterest(), this
  // affects routing ONLY: the patterns are held in dedicated structures, are never added to
  // watch_interest_, and never contribute to the subscription sent to the management server.
  // Passing an empty set clears the previously declared patterns and restores default routing.
  void accept(Watch* watch, const absl::flat_hash_set<std::string>& patterns);

  // Expects that the watch to be removed has already had all of its resource names removed via
  // updateWatchInterest().
  void removeWatch(Watch* watch);

  // Whether any watch is left, not counting watches removed during the current update.
  bool hasWatches() const {
    return watches_.size() > (deferred_removed_during_update_ != nullptr
                                  ? deferred_removed_during_update_->size()
                                  : 0);
  }

  // UntypedConfigUpdateCallbacks.
  void onConfigUpdate(const Protobuf::RepeatedPtrField<Protobuf::Any>& resources,
                      const std::string& version_info) override;

  void onConfigUpdate(const std::vector<DecodedResourcePtr>& resources,
                      const std::string& version_info) override;

  void
  onConfigUpdate(absl::Span<const envoy::service::discovery::v3::Resource* const> added_resources,
                 const Protobuf::RepeatedPtrField<std::string>& removed_resources,
                 const std::string& system_version_info) override;
  void onConfigUpdateFailed(ConfigUpdateFailureReason reason, const EnvoyException* e) override;

  WatchMap(const WatchMap&) = delete;
  WatchMap& operator=(const WatchMap&) = delete;

  void setConfigValidators(CustomConfigValidators* config_validators) {
    config_validators_ = config_validators;
  }

  // For tests: whether a resource is currently cached for the given name.
  bool hasCachedResourceForTest(const std::string& name) const {
    return cached_resources_.contains(name);
  }

private:
  // The last resource delivered for an explicitly watched name. The resource is an owned copy:
  // decoded resources are allocated on a per-batch arena and do not outlive the dispatch.
  struct CachedResource {
    Protobuf::Arena::UniquePtr<Protobuf::Message> resource_;
    std::vector<std::string> aliases_;
    std::string version_;
  };

  void removeDeferredWatches();

  // Erases the watch from every routing structure (wildcard, glob, and named interest).
  void forgetWatch(Watch* watch);
  void forgetAccept(Watch* watch);

  // A pending alias route collected during delta routing and recorded in alias_map_ once
  // validators and delivery succeed. Both views point into the Resource in added_resources.
  struct PendingAlias {
    absl::string_view canonical_;
    // The exact alias when is_prefix_glob_ is false, or the "<prefix>" namespace when true.
    absl::string_view key_;
    bool is_prefix_glob_{false};
  };

  // Adds to 'interested' the watches that should receive the delta resource 'resource' because of
  // its aliases: the watches of the subscription keys (exact aliases or covering "<prefix>/*"
  // globs) recorded for its name before, and those matching the aliases it carries. For a resource
  // that carries a payload, appends its watched aliases to 'pending_aliases' to be recorded in
  // alias_map_ once validators and delivery succeed; a payload-less one (an unresolved alias) is
  // delivered but not recorded.
  void addAliasRoutedWatches(const envoy::service::discovery::v3::Resource& resource,
                             absl::flat_hash_set<Watch*>& interested,
                             std::vector<PendingAlias>& pending_aliases) const;
  // Adds to 'interested' the watches of the subscription keys recorded for the canonical name
  // 'name'.
  void addWatchesOfRecordedAliases(absl::string_view name,
                                   absl::flat_hash_set<Watch*>& interested) const;

  // Returns true if 'watch' is still referenced by any watch_interest_ entry. Used only by the
  // removeWatch() debug assertion that enforces the drain-first contract.
  bool watchTrackedInInterest(Watch* watch);

  // Updates wildcard_watches_ based on the current state of the given watch.
  void updateWildcardWatches(Watch* watch);

  // Given a list of names that are new to an individual watch, returns those names that are in fact
  // new to the entire subscription.
  absl::flat_hash_set<std::string>
  findAdditions(const absl::flat_hash_set<std::string>& newly_added_to_watch, Watch* watch);

  // Given a list of names that an individual watch no longer cares about, returns those names that
  // in fact the entire subscription no longer cares about.
  absl::flat_hash_set<std::string>
  findRemovals(const absl::flat_hash_set<std::string>& newly_removed_from_watch, Watch* watch);

  // Returns the union of watch_interest_[resource_name], the watches subscribed to the
  // "<prefix>/*" glob covering resource_name, the accept() watches, and wildcard_watches_.
  absl::flat_hash_set<Watch*> watchesInterestedIn(const std::string& resource_name);

  static const std::string& secretTypeUrl();
  // Stores a copy of the resource for later replay if its name is explicitly watched.
  void cacheResource(const DecodedResource& resource, const std::string& version);
  // Queues a replay of the cached resource for 'name', if any, to 'watch' if it has never been
  // notified.
  void queueReplay(Watch* watch, const std::string& name);
  // Delivers queued replays. Runs from the dispatcher, never from inside an update.
  void replayCachedResources();

  absl::flat_hash_set<std::unique_ptr<Watch>> watches_;

  // Watches whose interest set is currently empty, which is interpreted as "everything".
  absl::flat_hash_set<Watch*> wildcard_watches_;

  // Watches that have been removed inside the call stack of the WatchMap's onConfigUpdate(). This
  // can happen when a watch's onConfigUpdate() results in another watch being removed via
  // removeWatch().
  std::unique_ptr<absl::flat_hash_set<Watch*>> deferred_removed_during_update_;

  // Maps a resource name to the set of watches interested in that resource. Has two purposes:
  // 1) Acts as a reference count; no watches care anymore ==> the resource can be removed.
  // 2) Enables efficient lookup of all interested watches when a resource has been updated.
  absl::flat_hash_map<std::string, absl::flat_hash_set<Watch*>> watch_interest_;
  // Routing index of the non-xdstp "<prefix>/*" names in watch_interest_, keyed by "<prefix>", so
  // that a resource "<prefix>/<id>" reaches the watches subscribed to "<prefix>/*". watch_interest_
  // remains the reference count of these names. Only used when
  // envoy.restart_features.xds_prefix_glob_subscription is enabled.
  absl::flat_hash_map<std::string, absl::flat_hash_set<Watch*>> prefix_glob_interest_;

  // Glob interest registered via accept(). Unlike wildcard_watches_/watch_interest_
  // above, these affect routing only and never contribute to the subscription. Parallel to
  // wildcard_watches_: watches that accept every resource (registered with "*").
  absl::flat_hash_set<Watch*> accept_wildcard_watches_;
  // Parallel to watch_interest_: maps a name prefix P (from a "P/*" pattern) to the watches that
  // accept every resource named "P/...".
  absl::flat_hash_map<std::string, absl::flat_hash_set<Watch*>> accept_prefix_watches_;

  // Delta only. Maps canonical names to watched subscription keys (exact aliases or "<prefix>/*"
  // keys in watch_interest_) for routing alias-less updates and removals. Affects routing only;
  // keys are forgotten in findRemovals() and canonical names on server removal.
  AliasMap alias_map_;

  // Last delivered resource per explicitly watched name; an entry exists only while
  // watch_interest_ has the name.
  absl::flat_hash_map<std::string, CachedResource> cached_resources_;
  // Watches that joined an already-subscribed, cached name and are waiting for the replay,
  // with the names each one joined.
  absl::flat_hash_map<Watch*, absl::flat_hash_set<std::string>> pending_replays_;

  const std::string type_url_;
  CustomConfigValidators* config_validators_;
  EdsResourcesCacheOptRef eds_resources_cache_;
  // Whether the owning mux delivers through the delta form of onConfigUpdate(). A replay uses the
  // same form, so a watch sees exactly what the mux would deliver.
  const bool is_delta_;
  // Cache and replay are limited to SDS for now.
  const bool replay_enabled_;
  // Only created when replay is enabled for this type.
  Event::SchedulableCallbackPtr replay_cb_;
  // Cached value of envoy.restart_features.xds_prefix_glob_subscription.
  const bool enable_prefix_glob_subscription_;
};

} // namespace Config
} // namespace Envoy

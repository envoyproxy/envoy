#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/common/exception.h"
#include "envoy/common/optref.h"
#include "envoy/common/pure.h"
#include "envoy/service/discovery/v3/discovery.pb.h"
#include "envoy/stats/stats_macros.h"

#include "source/common/protobuf/protobuf.h"

#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/types/span.h"

namespace Envoy {
namespace Config {

/**
 * Reason that a config update is failed.
 */
enum class ConfigUpdateFailureReason {
  // A connection failure took place and the update could not be fetched.
  ConnectionFailure,
  // Config fetch timed out.
  FetchTimedout,
  // Update rejected because there is a problem in applying the update.
  UpdateRejected
};

/**
 * Non-cryptographic 128-bit fingerprint (two independently seeded xxHash64 digests plus payload
 * byte length) of a serialized inner Protobuf::Any payload (type_url + wire bytes), excluding any
 * outer discovery.v3.Resource wrapper metadata. Intended for fast equality checks on trusted
 * control-plane payloads; not cryptographically collision-resistant against adversarial inputs.
 */
struct RawPayloadHash {
  size_t size{0};
  uint64_t hash1{0};
  uint64_t hash2{0};

  bool operator==(const RawPayloadHash& other) const = default;

  template <typename H> friend H AbslHashValue(H h, const RawPayloadHash& fp) {
    return H::combine(std::move(h), fp.size, fp.hash1, fp.hash2);
  }
};

/**
 * A wrapper for xDS resources that have been deserialized from the wire.
 */
class DecodedResource {
public:
  virtual ~DecodedResource() = default;

  /**
   * @return const std::string& resource name.
   */
  virtual const std::string& name() const PURE;

  /**
   * @return const std::vector<std::string& resource aliases.
   */
  virtual const std::vector<std::string>& aliases() const PURE;

  /**
   * @return const std::string& resource version.
   */
  virtual const std::string& version() const PURE;

  /**
   * @return const Protobuf::Message& resource message reference. If hasResource() is false, this
   *         will be the empty message.
   */
  virtual const Protobuf::Message& resource() const PURE;

  virtual std::optional<std::chrono::milliseconds> ttl() const PURE;

  /**
   * @return bool does the xDS discovery response have a set resource payload?
   */
  virtual bool hasResource() const PURE;

  /**
   * @return optional ref<envoy::config::core::v3::Metadata> of a resource.
   */
  virtual const OptRef<const envoy::config::core::v3::Metadata> metadata() const PURE;

  /**
   * @return bool true if the resource was replayed from the xDS client's local cache to a watch
   *         that joined an already-subscribed name, rather than received from the management
   *         server. A replay is delivered on its own, never mixed with a server response. A
   *         rejected replay is not NACKed, so the subscription keeps its initial fetch timeout
   *         running until a replay is accepted.
   */
  virtual bool fromCache() const PURE;

  /**
   * @return optional fingerprint of the raw serialized inner Any payload before
   *         deserialization, if available.
   */
  virtual std::optional<RawPayloadHash> rawPayloadHash() const { return std::nullopt; }

  /**
   * @return bool true if this resource's raw wire payload is byte-identical to the previously
   *         accepted resource of the same name and was not re-decoded. Callers must not invoke
   *         resource() when isUnchanged() is true.
   */
  virtual bool isUnchanged() const { return false; }
};

using DecodedResourcePtr = std::unique_ptr<DecodedResource>;
using DecodedResourceRef = std::reference_wrapper<DecodedResource>;

class OpaqueResourceDecoder {
public:
  virtual ~OpaqueResourceDecoder() = default;

  /**
   * @param resource some opaque resource (Protobuf::Any).
   * @param arena the arena on which to allocate the decoded resource.
   * @return Protobuf::Arena::UniquePtr<Protobuf::Message> decoded protobuf message in the opaque
   *         resource, e.g. the RouteConfiguration for an Any containing
   *         envoy.config.route.v3.RouteConfiguration.
   */
  virtual Protobuf::Arena::UniquePtr<Protobuf::Message>
  decodeResource(const Protobuf::Any& resource, Protobuf::Arena& arena) PURE;

  /**
   * @param resource some opaque resource (Protobuf::Message).
   * @return std::String the resource name in a Protobuf::Message returned by decodeResource(), e.g.
   *         the route config name for a envoy.config.route.v3.RouteConfiguration message.
   */
  virtual std::string resourceName(const Protobuf::Message& resource) PURE;

  /**
   * Returns arena options optimized for this resource type.
   */
  virtual const Protobuf::ArenaOptions& arenaOptions() const PURE;

  /**
   * Whether decoding the same bytes always yields an equivalent message, so a decode may be
   * reused. A decoder that injects per-call state (for example a generated name) returns false.
   */
  virtual bool isDeterministic() const { return false; }
};

using OpaqueResourceDecoderSharedPtr = std::shared_ptr<OpaqueResourceDecoder>;

/**
 * Subscription to DecodedResources.
 */
class SubscriptionCallbacks {
public:
  virtual ~SubscriptionCallbacks() = default;

  /**
   * Called when a state-of-the-world configuration update is received. (State-of-the-world is
   * everything other than delta gRPC - filesystem, HTTP, non-delta gRPC).
   * @param resources vector of fetched resources corresponding to the configuration update.
   * @param version_info supplies the version information as supplied by the xDS discovery response.
   * @return an absl status indicating if a non-exception-throwing error was encountered.
   * @throw EnvoyException with reason if the configuration is rejected for legacy reasons,
   *        Accepted configurations have their version_info reflected in subsequent requests.
   */
  virtual absl::Status onConfigUpdate(const std::vector<DecodedResourceRef>& resources,
                                      const std::string& version_info) PURE;

  /**
   * Called when a delta configuration update is received.
   * @param added_resources resources newly added since the previous fetch.
   * @param removed_resources names of resources that this fetch instructed to be removed.
   * @param system_version_info aggregate response data "version", for debugging.
   * @return an absl status indicating if a non-exception-throwing error was encountered.
   * @throw EnvoyException with reason if the configuration is rejected for legacy reasons,
   *        Accepted configurations have their version_info reflected in subsequent requests.
   */
  virtual absl::Status
  onConfigUpdate(const std::vector<DecodedResourceRef>& added_resources,
                 const Protobuf::RepeatedPtrField<std::string>& removed_resources,
                 const std::string& system_version_info) PURE;

  /**
   * Called when either the Subscription is unable to fetch a config update or when onConfigUpdate
   * returns a failure or invokes an exception.
   * @param reason supplies the update failure reason.
   * @param e supplies any exception data on why the fetch failed. May be nullptr.
   */
  virtual void onConfigUpdateFailed(ConfigUpdateFailureReason reason, const EnvoyException* e) PURE;

  /**
   * Called when a state-of-the-world update contained only unchanged resources for this watch, so
   * resource delivery was skipped but subscription-level metadata (such as update_success,
   * update_time, version, and version_text stats) should still be refreshed.
   */
  virtual void onConfigUpdateUnchanged(const std::string& /*version_info*/) {}

  /**
   * @return true if onConfigUpdate() handles DecodedResource entries where isUnchanged() is true
   *         (whose resource() must not be invoked), while preserving state-of-the-world presence
   *         semantics.
   */
  virtual bool supportsUnchangedResources() const { return false; }
};

/**
 * Callbacks for singleton resource subscriptions.
 */
class SingletonSubscriptionCallbacks {
public:
  virtual ~SingletonSubscriptionCallbacks() = default;

  /**
   * Called when the singleton resource is successfully updated or created.
   * @param resource the decoded protobuf resource.
   * @param version_info the xDS discovery response version string for telemetry and debugging.
   */
  virtual absl::Status onResourceUpdate(const DecodedResource& resource,
                                        const std::string& version_info) PURE;

  /**
   * Called when the singleton resource is explicitly removed by the control plane.
   */
  virtual void onResourceRemoved() PURE;

  /**
   * Called when a configuration update fails (gRPC disconnect, malformed proto, PGV error).
   * @param reason the high-level failure category.
   * @param e the underlying EnvoyException containing rich error details (can be nullptr).
   */
  virtual void onFailure(ConfigUpdateFailureReason reason, const EnvoyException* e) PURE;
};

/**
 * Options associated with a Subscription.
 */
struct SubscriptionOptions {
  /**
   * For xdstp:// resource names, should node context parameters be added at the transport layer?
   */
  bool add_xdstp_node_context_params_{};
};

/**
 * Invoked when raw config received from xDS wire.
 */
class UntypedConfigUpdateCallbacks {
public:
  virtual ~UntypedConfigUpdateCallbacks() = default;

  // TODO (dmitri-d) remove this method when legacy sotw mux has been removed.
  /**
   * Called when a state-of-the-world configuration update is received. (State-of-the-world is
   * everything other than delta gRPC - filesystem, HTTP, non-delta gRPC).
   * @param resources vector of fetched resources corresponding to the configuration update.
   * @param version_info supplies the version information as supplied by the xDS discovery response.
   * @throw EnvoyException with reason if the configuration is rejected. Otherwise the configuration
   *        is accepted. Accepted configurations have their version_info reflected in subsequent
   *        requests.
   */
  virtual void onConfigUpdate(const Protobuf::RepeatedPtrField<Protobuf::Any>& resources,
                              const std::string& version_info) PURE;

  /**
   * Called when a non-delta gRPC configuration update is received.
   * @param resources vector of fetched resources corresponding to the configuration update.
   * @param version_info supplies the version information as supplied by the xDS discovery response.
   * @throw EnvoyException with reason if the configuration is rejected. Otherwise the configuration
   *        is accepted. Accepted configurations have their version_info reflected in subsequent
   *        requests.
   */
  virtual void onConfigUpdate(const std::vector<DecodedResourcePtr>& resources,
                              const std::string& version_info) PURE;

  /**
   * @return true if a byte-identical resource with `name` may skip full protobuf decoding
   *         because all interested watches already hold the resource (or understand
   *         DecodedResource::isUnchanged()).
   */
  virtual bool canSkipUnchangedResource(absl::string_view /*name*/) const { return false; }

  /**
   * Called when a delta configuration update is received.
   * @param added_resources resources newly added since the previous fetch.
   * @param removed_resources names of resources that this fetch instructed to be removed.
   * @param system_version_info aggregate response data "version", for debugging.
   * @throw EnvoyException with reason if the config changes are rejected. Otherwise the changes
   * are accepted and have their version_info reflected in subsequent requests.
   */
  virtual void
  onConfigUpdate(absl::Span<const envoy::service::discovery::v3::Resource* const> added_resources,
                 const Protobuf::RepeatedPtrField<std::string>& removed_resources,
                 const std::string& system_version_info) PURE;

  /**
   * Called when either the Subscription is unable to fetch a config update or when onConfigUpdate
   * invokes an exception.
   * @param reason supplies the update failure reason.
   * @param e supplies any exception data on why the fetch failed. May be nullptr.
   */
  virtual void onConfigUpdateFailed(ConfigUpdateFailureReason reason, const EnvoyException* e) PURE;
};

/**
 * Common abstraction for subscribing to versioned config updates. This may be implemented via bidi
 * gRPC streams, periodic/long polling REST or inotify filesystem updates.
 */
class Subscription {
public:
  virtual ~Subscription() = default;

  /**
   * Start a configuration subscription asynchronously. This should be called once and will continue
   * to fetch throughout the lifetime of the Subscription object.
   * @param resources set of resource names to fetch.
   */
  virtual void start(const absl::flat_hash_set<std::string>& resource_names) PURE;

  /**
   * Update the resources to fetch.
   * @param resources vector of resource names to fetch.
   */
  virtual void
  updateResourceInterest(const absl::flat_hash_set<std::string>& update_to_these_names) PURE;

  /**
   * Creates a discovery request for resources.
   *
   * NOTE: This method is deprecated in favor of update().
   *
   * @param add_these_names resource ids for inclusion in the discovery request.
   * @deprecated Use update() instead.
   */
  [[deprecated("Use update instead")]]
  virtual void requestOnDemandUpdate(const absl::flat_hash_set<std::string>& add_these_names) PURE;

  /**
   * Modifies the set of resources the subscription is interested in by adding and/or removing
   * resources.
   * @param add_these_names resource ids for inclusion in the discovery request.
   * @param remove_these_names resource ids to unsubscribe from in the discovery request.
   */
  virtual void update(const absl::flat_hash_set<std::string>& add_these_names,
                      const absl::flat_hash_set<std::string>& remove_these_names) PURE;

  /**
   * Declares the resource-name patterns this subscription ACCEPTS for routing. This affects routing
   * ONLY and never changes the discovery request sent to the management server.
   *
   * By default (accept() never called), the subscription routes exactly the resources it requested;
   * if that set is empty or contains the wildcard "*", it is a catch-all and routes every resource.
   * When accept(patterns) is called, the patterns are evaluated first and suppress the default
   * wildcard (catch-all) semantics: only resources matching 'patterns' (plus explicitly requested
   * names) are routed. Each pattern must be the wildcard (the "*" string) or a suffix glob (a
   * prefix followed by a slash and an asterisk), matching every resource under that prefix. To keep
   * wildcard routing while using accept(), include "*" in the patterns.
   *
   * This lets a subscription accept resources it cannot enumerate up front while still subscribing
   * to the wildcard on the wire (e.g. VHDS virtual hosts under a route configuration). Only
   * meaningful for gRPC subscriptions; other subscription types treat this as a no-op.
   * @param patterns wildcard / suffix-glob patterns to accept.
   */
  virtual void accept(const absl::flat_hash_set<std::string>& patterns) PURE;
};

using SubscriptionPtr = std::unique_ptr<Subscription>;

/**
 * Subscription to a singleton resource.
 */
class SingletonSubscription {
public:
  virtual ~SingletonSubscription() = default;

  /**
   * Starts the singleton subscription. The resource name is securely encapsulated at creation time.
   */
  virtual void start() PURE;
};

/**
 * Per subscription stats. @see stats_macros.h
 */
#define ALL_SUBSCRIPTION_STATS(COUNTER, GAUGE, TEXT_READOUT, HISTOGRAM)                            \
  COUNTER(init_fetch_timeout)                                                                      \
  COUNTER(update_attempt)                                                                          \
  COUNTER(update_failure)                                                                          \
  COUNTER(update_rejected)                                                                         \
  COUNTER(update_success)                                                                          \
  GAUGE(update_time, NeverImport)                                                                  \
  GAUGE(version, NeverImport)                                                                      \
  HISTOGRAM(update_duration, Milliseconds)                                                         \
  TEXT_READOUT(version_text)

/**
 * Struct definition for per subscription stats. @see stats_macros.h
 */
struct SubscriptionStats {
  ALL_SUBSCRIPTION_STATS(GENERATE_COUNTER_STRUCT, GENERATE_GAUGE_STRUCT,
                         GENERATE_TEXT_READOUT_STRUCT, GENERATE_HISTOGRAM_STRUCT)
};

} // namespace Config
} // namespace Envoy

#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/subscription.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"

#include "source/common/config/decoded_resource_impl.h"

#include "absl/container/flat_hash_map.h"

namespace Envoy {
namespace Config {

#define ALL_DECODED_RESOURCE_CACHE_STATS(COUNTER)                                                  \
  COUNTER(resource_reuse_hit)                                                                      \
  COUNTER(resource_reuse_miss)

/**
 * Counts how often a decode is reused, rooted at control_plane.
 */
struct DecodedResourceCacheStats {
  ALL_DECODED_RESOURCE_CACHE_STATS(GENERATE_COUNTER_STRUCT)
};

/**
 * Remembers the decoded form of each resource from the previous update, keyed by its serialized
 * bytes. A SotW update re-sends every resource; an unchanged one is then not unpacked and
 * validated again. Resources absent from an update are forgotten at endUpdate(), so the cache
 * holds at most the current configuration.
 *
 * Not thread safe: one cache per subscription, used on the thread that decodes its updates.
 */
class DecodedResourceCache {
public:
  explicit DecodedResourceCache(const DecodedResourceCacheStats* stats) : stats_(stats) {}

  static DecodedResourceCacheStats generateStats(Stats::Scope& scope);

  /**
   * Decodes `resource`, or reuses the previous decode of identical bytes by the same decoder.
   * `version` is the update's version. Requires stats.
   */
  absl::StatusOr<DecodedResourcePtr> decode(const OpaqueResourceDecoderSharedPtr& resource_decoder,
                                            const Protobuf::Any& resource,
                                            const std::string& version, Protobuf::Arena& arena);

  /**
   * Ends an update: resources not seen in it are dropped. Call once the update has been fully
   * accepted, so a rejected update never becomes the reference.
   */
  void endUpdate();

  /**
   * Drops an update that was not accepted. The previous update stays the reference.
   */
  void abortUpdate() { current_.clear(); }

  /**
   * Forgets every decode, for a type that is no longer watched.
   */
  void clear();

private:
  struct Entry {
    std::unique_ptr<Protobuf::Message> message;
    std::string name;
    std::vector<std::string> aliases;
    std::optional<std::chrono::milliseconds> ttl;
    std::optional<envoy::config::core::v3::Metadata> metadata;
  };
  using EntrySharedPtr = std::shared_ptr<const Entry>;
  using Map = absl::flat_hash_map<std::string, EntrySharedPtr>;

  // A reused decode with the version of the update it is delivered in.
  class CachedResource : public DecodedResource {
  public:
    CachedResource(EntrySharedPtr entry, const std::string& version)
        : entry_(std::move(entry)), version_(version) {}
    const std::string& name() const override { return entry_->name; }
    const std::vector<std::string>& aliases() const override { return entry_->aliases; }
    const std::string& version() const override { return version_; }
    const Protobuf::Message& resource() const override { return *entry_->message; }
    std::optional<std::chrono::milliseconds> ttl() const override { return entry_->ttl; }
    bool hasResource() const override { return true; }
    const OptRef<const envoy::config::core::v3::Metadata> metadata() const override {
      return entry_->metadata.has_value() ? makeOptRef(entry_->metadata.value()) : std::nullopt;
    }
    bool fromCache() const override { return false; }

  private:
    const EntrySharedPtr entry_;
    const std::string version_;
  };

  static std::string keyOf(const Protobuf::Any& resource);

  const DecodedResourceCacheStats* const stats_;
  // The decoder that built previous_; decodes by another decoder may validate differently.
  std::weak_ptr<OpaqueResourceDecoder> decoder_;
  Map previous_;
  Map current_;
};

} // namespace Config
} // namespace Envoy

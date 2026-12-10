#include "source/common/config/decoded_resource_cache.h"

#include "envoy/service/discovery/v3/discovery.pb.h"

#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Config {

DecodedResourceCacheStats DecodedResourceCache::generateStats(Stats::Scope& scope) {
  return {ALL_DECODED_RESOURCE_CACHE_STATS(POOL_COUNTER_PREFIX(scope, "control_plane."))};
}

std::string DecodedResourceCache::keyOf(const Protobuf::Any& resource) {
  // The type URL is part of the key so identical bytes of different types never match, and its
  // length prefix keeps a type URL and value pair from matching another split of the same bytes.
  return absl::StrCat(resource.type_url().size(), ":", resource.type_url(), resource.value());
}

absl::StatusOr<DecodedResourcePtr>
DecodedResourceCache::decode(const OpaqueResourceDecoderSharedPtr& resource_decoder,
                             const Protobuf::Any& resource, const std::string& version,
                             Protobuf::Arena& arena) {
  ASSERT(stats_ != nullptr);
  if (!resource_decoder->isDeterministic()) {
    absl::StatusOr<DecodedResourceImplPtr> decoded =
        DecodedResourceImpl::fromResource(*resource_decoder, resource, version, arena);
    RETURN_IF_NOT_OK_REF(decoded.status());
    return DecodedResourcePtr(std::move(decoded.value()));
  }
  if (decoder_.lock() != resource_decoder) {
    previous_.clear();
    decoder_ = resource_decoder;
  }
  std::string key = keyOf(resource);
  if (auto it = current_.find(key); it != current_.end()) {
    // The same bytes twice in one update: reuse, the subscriber reports duplicates.
    stats_->resource_reuse_hit_.inc();
    return std::make_unique<ReusedResource>(it->second, version);
  }
  if (auto it = previous_.find(key); it != previous_.end()) {
    // previous_ stays intact until endUpdate() so a rejected update can be dropped cleanly.
    stats_->resource_reuse_hit_.inc();
    EntrySharedPtr entry = it->second;
    current_.emplace(std::move(key), entry);
    return std::make_unique<ReusedResource>(std::move(entry), version);
  }

  absl::StatusOr<DecodedResourceImplPtr> decoded =
      DecodedResourceImpl::fromResource(*resource_decoder, resource, version, arena);
  RETURN_IF_NOT_OK_REF(decoded.status());
  DecodedResourceImplPtr& impl = decoded.value();
  if (impl->hasResource()) {
    stats_->resource_reuse_miss_.inc();
    // The decoded message lives on this update's arena; keep a heap copy for later updates.
    auto entry = std::make_shared<Entry>();
    entry->message.reset(impl->resource().New());
    // CopyFrom() is not available on MessageLite in lite proto builds.
    entry->message->CheckTypeAndMergeFrom(impl->resource());
    entry->name = impl->name();
    entry->aliases = impl->aliases();
    entry->ttl = impl->ttl();
    if (impl->metadata().has_value()) {
      entry->metadata = *impl->metadata();
    }
    current_.emplace(std::move(key), entry);
    // Hand out the cached copy so every update sees the same message.
    return std::make_unique<ReusedResource>(std::move(entry), version);
  }
  return DecodedResourcePtr(std::move(impl));
}

void DecodedResourceCache::endUpdate() {
  previous_ = std::move(current_);
  current_.clear();
}

void DecodedResourceCache::clear() {
  previous_.clear();
  current_.clear();
  decoder_.reset();
}

} // namespace Config
} // namespace Envoy

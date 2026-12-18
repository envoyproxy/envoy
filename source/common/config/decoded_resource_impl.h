#pragma once

#include "envoy/common/optref.h"
#include "envoy/config/subscription.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/common/hash.h"
#include "source/common/protobuf/utility.h"

#include "absl/container/inlined_vector.h"
#include "absl/strings/cord.h"
#include "absl/types/span.h"
#include "xds/core/v3/collection_entry.pb.h"

namespace Envoy {
namespace Config {

namespace {

std::vector<std::string>
repeatedPtrFieldToVector(const Protobuf::RepeatedPtrField<std::string>& xs) {
  std::vector<std::string> ys;
  std::copy(xs.begin(), xs.end(), std::back_inserter(ys));
  return ys;
}

inline void appendByteChunks(absl::InlinedVector<absl::string_view, 8>& chunks,
                             absl::string_view bytes) {
  chunks.push_back(bytes);
}

inline void appendByteChunks(absl::InlinedVector<absl::string_view, 8>& chunks,
                             const absl::Cord& cord) {
  for (absl::string_view chunk : cord.Chunks()) {
    chunks.push_back(chunk);
  }
}

inline RawPayloadHash computeRawPayloadHash(const Protobuf::Any& any) {
  constexpr uint64_t kSeed1 = 0;
  constexpr uint64_t kSeed2 = 0x9e3779b97f4a7c15ULL;
  static constexpr char kSep = '\0';
  absl::InlinedVector<absl::string_view, 8> chunks;
  chunks.push_back(any.type_url());
  chunks.push_back(absl::string_view(&kSep, 1));
  appendByteChunks(chunks, any.value());

  auto span = absl::MakeSpan(chunks);
  return RawPayloadHash{
      /*size=*/any.value().size(),
      /*hash1=*/HashUtil::xxHash64(span, kSeed1),
      /*hash2=*/HashUtil::xxHash64(span, kSeed2),
  };
}

} // namespace

class DecodedResourceImpl;
using DecodedResourceImplPtr = std::unique_ptr<DecodedResourceImpl>;

class DecodedResourceImpl : public DecodedResource {
public:
  static absl::StatusOr<DecodedResourceImplPtr>
  fromResource(OpaqueResourceDecoder& resource_decoder, const Protobuf::Any& resource,
               const std::string& version, Protobuf::Arena& arena,
               std::optional<RawPayloadHash> raw_payload_hash = std::nullopt) {
    if (resource.Is<envoy::service::discovery::v3::Resource>()) {
      envoy::service::discovery::v3::Resource r;
      RETURN_IF_NOT_OK(MessageUtil::unpackTo(resource, r));
      r.set_version(version);
      return std::make_unique<DecodedResourceImpl>(resource_decoder, r, arena, raw_payload_hash);
    }

    return std::unique_ptr<DecodedResourceImpl>(new DecodedResourceImpl(
        resource_decoder, std::nullopt, Protobuf::RepeatedPtrField<std::string>(), resource, true,
        version, std::nullopt, std::nullopt, arena, raw_payload_hash));
  }

  static DecodedResourceImplPtr
  fromResource(OpaqueResourceDecoder& resource_decoder,
               const envoy::service::discovery::v3::Resource& resource, Protobuf::Arena& arena,
               std::optional<RawPayloadHash> raw_payload_hash = std::nullopt) {
    return std::make_unique<DecodedResourceImpl>(resource_decoder, resource, arena,
                                                 raw_payload_hash);
  }

  static DecodedResourceImplPtr unchanged(std::string name, std::vector<std::string> aliases,
                                          std::string version,
                                          std::optional<std::chrono::milliseconds> ttl,
                                          std::optional<envoy::config::core::v3::Metadata> metadata,
                                          RawPayloadHash raw_hash) {
    return std::unique_ptr<DecodedResourceImpl>(
        new DecodedResourceImpl(std::move(name), std::move(aliases), std::move(version), ttl,
                                std::move(metadata), raw_hash));
  }

  DecodedResourceImpl(OpaqueResourceDecoder& resource_decoder,
                      const envoy::service::discovery::v3::Resource& resource,
                      Protobuf::Arena& arena,
                      std::optional<RawPayloadHash> raw_payload_hash = std::nullopt)
      : DecodedResourceImpl(
            resource_decoder, resource.name(), resource.aliases(), resource.resource(),
            resource.has_resource(), resource.version(),
            resource.has_ttl() ? std::make_optional(std::chrono::milliseconds(
                                     DurationUtil::durationToMilliseconds(resource.ttl())))
                               : std::nullopt,
            resource.has_metadata() ? std::make_optional(resource.metadata()) : std::nullopt, arena,
            raw_payload_hash) {}
  DecodedResourceImpl(OpaqueResourceDecoder& resource_decoder,
                      const xds::core::v3::CollectionEntry::InlineEntry& inline_entry,
                      Protobuf::Arena& arena)
      : DecodedResourceImpl(resource_decoder, inline_entry.name(),
                            Protobuf::RepeatedPtrField<std::string>(), inline_entry.resource(),
                            true, inline_entry.version(), std::nullopt, std::nullopt, arena) {}
  DecodedResourceImpl(Protobuf::Arena::UniquePtr<Protobuf::Message> resource,
                      const std::string& name, const std::vector<std::string>& aliases,
                      const std::string& version, bool from_cache = false)
      : resource_(std::move(resource)), has_resource_(true), name_(name), aliases_(aliases),
        version_(version), ttl_(std::nullopt), metadata_(std::nullopt), from_cache_(from_cache) {}

  // Config::DecodedResource
  const std::string& name() const override { return name_; }
  const std::vector<std::string>& aliases() const override { return aliases_; }
  const std::string& version() const override { return version_; };
  const Protobuf::Message& resource() const override { return *resource_; };
  bool hasResource() const override { return has_resource_; }
  std::optional<std::chrono::milliseconds> ttl() const override { return ttl_; }
  const OptRef<const envoy::config::core::v3::Metadata> metadata() const override {
    return metadata_.has_value() ? makeOptRef(metadata_.value()) : std::nullopt;
  }
  bool fromCache() const override { return from_cache_; }
  std::optional<RawPayloadHash> rawPayloadHash() const override { return raw_payload_hash_; }
  bool isUnchanged() const override { return is_unchanged_; }

private:
  DecodedResourceImpl(std::string name, std::vector<std::string> aliases, std::string version,
                      std::optional<std::chrono::milliseconds> ttl,
                      std::optional<envoy::config::core::v3::Metadata> metadata,
                      RawPayloadHash raw_hash)
      : resource_(), has_resource_(true), name_(std::move(name)), aliases_(std::move(aliases)),
        version_(std::move(version)), ttl_(ttl), metadata_(std::move(metadata)),
        raw_payload_hash_(raw_hash), is_unchanged_(true) {}

  DecodedResourceImpl(OpaqueResourceDecoder& resource_decoder, std::optional<std::string> name,
                      const Protobuf::RepeatedPtrField<std::string>& aliases,
                      const Protobuf::Any& resource, bool has_resource, const std::string& version,
                      std::optional<std::chrono::milliseconds> ttl,
                      const std::optional<envoy::config::core::v3::Metadata>& metadata,
                      Protobuf::Arena& arena,
                      std::optional<RawPayloadHash> raw_payload_hash = std::nullopt)
      : resource_(resource_decoder.decodeResource(resource, arena)), has_resource_(has_resource),
        name_(name ? *name : resource_decoder.resourceName(*resource_)),
        aliases_(repeatedPtrFieldToVector(aliases)), version_(version), ttl_(ttl),
        metadata_(metadata), raw_payload_hash_(raw_payload_hash) {}

  const Protobuf::Arena::UniquePtr<Protobuf::Message> resource_;
  const bool has_resource_;
  const std::string name_;
  const std::vector<std::string> aliases_;
  const std::string version_;
  // Per resource TTL.
  const std::optional<std::chrono::milliseconds> ttl_;

  // This is the metadata info under the Resource wrapper.
  // It is intended to be consumed in the xds_config_tracker extension.
  const std::optional<envoy::config::core::v3::Metadata> metadata_;
  const bool from_cache_{false};
  const std::optional<RawPayloadHash> raw_payload_hash_;
  const bool is_unchanged_{false};
};

struct DecodedResourcesWrapper {
  DecodedResourcesWrapper(const Protobuf::ArenaOptions& options = {})
      : arena_(std::make_unique<Protobuf::Arena>(options)) {}
  DecodedResourcesWrapper(DecodedResourcesWrapper&&) noexcept = default;
  DecodedResourcesWrapper& operator=(DecodedResourcesWrapper&& other) noexcept {
    if (this != &other) {
      refvec_.clear();
      owned_resources_.clear();
      arena_ = std::move(other.arena_);
      owned_resources_ = std::move(other.owned_resources_);
      refvec_ = std::move(other.refvec_);
    }
    return *this;
  }

  static absl::StatusOr<std::unique_ptr<DecodedResourcesWrapper>>
  create(OpaqueResourceDecoder& resource_decoder,
         const Protobuf::RepeatedPtrField<Protobuf::Any>& resources, const std::string& version) {
    std::unique_ptr<DecodedResourcesWrapper> ret =
        std::make_unique<DecodedResourcesWrapper>(resource_decoder.arenaOptions());
    for (const auto& resource : resources) {
      absl::StatusOr<DecodedResourceImplPtr> resource_or_error =
          DecodedResourceImpl::fromResource(resource_decoder, resource, version, *ret->arena_);
      RETURN_IF_NOT_OK_REF(resource_or_error.status());
      ret->pushBack(std::move(resource_or_error.value()));
    }
    return ret;
  }

  void pushBack(Config::DecodedResourcePtr&& resource) {
    owned_resources_.push_back(std::move(resource));
    refvec_.emplace_back(*owned_resources_.back());
  }

  std::unique_ptr<Protobuf::Arena> arena_;
  std::vector<Config::DecodedResourcePtr> owned_resources_;
  std::vector<Config::DecodedResourceRef> refvec_;
};

} // namespace Config
} // namespace Envoy

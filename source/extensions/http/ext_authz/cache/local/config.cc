#include "source/extensions/http/ext_authz/cache/local/config.h"

#include "envoy/extensions/http/ext_authz/cache/local/v3/local_cache.pb.validate.h"
#include "envoy/registry/registry.h"

#include "source/common/http/headers.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/http/ext_authz/cache/local/local_cache.h"

#include "absl/container/flat_hash_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ExtAuthz {
namespace LocalCache {

namespace {

// Each header can only be a key header once. A miss request header must not be a key header, since
// its literal value would then hide the value the key was built from, and it can only be set once.
// host and :authority are the same header.
absl::Status validateHeaders(const LocalCacheProto& config) {
  absl::flat_hash_set<std::string> names;
  for (const auto& header : config.key_headers()) {
    const std::string name = normalizeHeaderName(header);
    if (!names.insert(name).second) {
      return absl::InvalidArgumentError(absl::StrCat(
          "ext_authz local cache: key_headers can't contain ", name, " more than once."));
    }
  }
  for (const auto& header : config.miss_request_headers()) {
    const std::string name = normalizeHeaderName(header.key());
    if (absl::StartsWith(name, ":") && name != Envoy::Http::Headers::get().Method.get() &&
        name != Envoy::Http::Headers::get().Path.get() &&
        name != Envoy::Http::Headers::get().Host.get()) {
      return absl::InvalidArgumentError(
          absl::StrCat("ext_authz local cache: miss_request_headers can't set ", name,
                       ": the only pseudo-headers allowed are :method, :path and :authority."));
    }
    if (!names.insert(name).second) {
      return absl::InvalidArgumentError(
          absl::StrCat("ext_authz local cache: miss_request_headers can't set ", name,
                       ": it is a key header or it is set more than once."));
    }
  }
  return absl::OkStatus();
}

} // namespace

absl::StatusOr<HttpFilters::ExtAuthz::AuthCacheSharedPtr>
LocalAuthCacheFactory::createAuthCache(const Protobuf::Message& config,
                                       const std::string& stats_prefix, Stats::Scope& scope,
                                       Server::Configuration::ServerFactoryContext& context) {
  // Errors are returned rather than thrown, as the ext_authz filter config reports them.
  const auto& proto_config = Envoy::Protobuf::DynamicCastMessage<const LocalCacheProto>(config);
  if (std::string error; !Validate(proto_config, &error)) {
    return absl::InvalidArgumentError(absl::StrCat("ext_authz local cache: ", error));
  }
  if (absl::StatusOr<uint64_t> ttl =
          DurationUtil::durationToMillisecondsNoThrow(proto_config.ttl());
      !ttl.ok()) {
    return ttl.status();
  }
  if (proto_config.key_headers().empty() && proto_config.key_query_params().empty()) {
    return absl::InvalidArgumentError(
        "ext_authz local cache: at least one of key_headers and key_query_params must be set.");
  }
  if (absl::Status status = validateHeaders(proto_config); !status.ok()) {
    return status;
  }
  return std::make_shared<LocalAuthCache>(proto_config, stats_prefix, scope, context.timeSource());
}

REGISTER_FACTORY(LocalAuthCacheFactory, HttpFilters::ExtAuthz::AuthCacheFactory);

} // namespace LocalCache
} // namespace ExtAuthz
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy

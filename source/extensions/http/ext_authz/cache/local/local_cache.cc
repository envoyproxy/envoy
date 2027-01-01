#include "source/extensions/http/ext_authz/cache/local/local_cache.h"

#include <algorithm>
#include <optional>

#include "envoy/network/connection.h"
#include "envoy/ssl/connection.h"

#include "source/common/common/safe_memcpy.h"
#include "source/common/crypto/utility.h"
#include "source/common/http/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/filters/common/ext_authz/ext_authz.h"
#include "source/extensions/filters/http/ext_authz/ext_authz.h"

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ExtAuthz {
namespace LocalCache {

namespace {

constexpr uint32_t DefaultNumShards = 16;

using Filters::Common::ExtAuthz::CheckStatus;

// Writes the fields of the key material, so that different requests cannot produce the same bytes:
// each field is either an absent marker or a present marker followed by its length and its bytes.
// Absent and present but empty fields therefore differ, and so do different splits of the same
// bytes across fields, whatever bytes the values contain (decoded query parameters may contain any
// byte).
class KeyWriter {
public:
  void addAbsent() { material_.push_back('\0'); }

  void addPresent(absl::string_view value) {
    material_.push_back('\1');
    const uint64_t length = value.size();
    char length_bytes[sizeof(length)];
    safeMemcpyUnsafeDst(length_bytes, &length);
    material_.append(length_bytes, sizeof(length_bytes));
    material_.append(value.data(), value.size());
  }

  // The SHA-256 digest of the key material, so that raw values (credentials) are not stored.
  std::string digest() const {
    const std::vector<uint8_t> digest =
        Envoy::Common::Crypto::UtilitySingleton::get().getSha256Digest(material_);
    return {digest.begin(), digest.end()};
  }

private:
  std::string material_;
};

// Returns the comma separated values of a header, or nullopt if the header is absent.
std::optional<std::string> headerValue(const Envoy::Http::RequestHeaderMap& headers,
                                       const Envoy::Http::LowerCaseString& name) {
  const auto values = headers.get(name);
  if (values.empty()) {
    return std::nullopt;
  }
  std::vector<absl::string_view> parts;
  parts.reserve(values.size());
  for (size_t i = 0; i < values.size(); ++i) {
    parts.push_back(values[i]->value().getStringView());
  }
  return absl::StrJoin(parts, ",");
}

// Adds a header to the check request, and sets the matching field for the pseudo-headers that have
// one. As in the check request the filter builds, values in string fields are made valid UTF-8,
// and the field of a pseudo-header is set even when the header matchers keep the header out.
void addHeader(envoy::service::auth::v3::AttributeContext::HttpRequest& http,
               const Envoy::Http::LowerCaseString& name, const std::string& value,
               bool headers_as_bytes, bool add_to_headers = true) {
  const std::string sanitized = MessageUtil::sanitizeUtf8String(value);
  if (add_to_headers && headers_as_bytes) {
    auto& header = *http.mutable_header_map()->add_headers();
    header.set_key(name.get());
    header.set_raw_value(value);
  } else if (add_to_headers) {
    (*http.mutable_headers())[name.get()] = sanitized;
  }
  if (name == Envoy::Http::Headers::get().Path) {
    http.set_path(sanitized);
  } else if (name == Envoy::Http::Headers::get().Method) {
    http.set_method(sanitized);
  } else if (name == Envoy::Http::Headers::get().Host) {
    http.set_host(sanitized);
  } else if (name == Envoy::Http::Headers::get().Scheme) {
    http.set_scheme(sanitized);
  }
}

// Whether the allowed_headers and disallowed_headers of the filter let a header into the check
// request, as for the check request the filter builds.
bool headerIsSent(const HttpFilters::ExtAuthz::FilterConfig& config,
                  const Envoy::Http::LowerCaseString& name) {
  // As the filter does, never forward a client header that could pass for the one the filter sets
  // to flag a partial body.
  if (name == Filters::Common::ExtAuthz::Headers::get().EnvoyAuthPartialBody) {
    return false;
  }
  const auto& disallowed = config.disallowedHeadersMatcher();
  if (disallowed != nullptr && disallowed->matches(name.get())) {
    return false;
  }
  const auto& allowed = config.allowedHeadersMatcher();
  return allowed == nullptr || allowed->matches(name.get());
}

// Returns the raw (still encoded) value of a query parameter, matched by its decoded name, or
// nullopt if it is absent. Sets repeated if the parameter appears more than once: the cache then
// can't tell which value the upstream uses.
std::optional<absl::string_view> rawQueryParam(absl::string_view query, absl::string_view name,
                                               bool& repeated) {
  std::optional<absl::string_view> found;
  for (absl::string_view param : absl::StrSplit(query, '&')) {
    const size_t equal = param.find('=');
    const absl::string_view param_name = param.substr(0, equal);
    if (Envoy::Http::Utility::PercentEncoding::decode(param_name) != name) {
      continue;
    }
    if (found.has_value()) {
      repeated = true;
      return found;
    }
    found = equal == absl::string_view::npos ? absl::string_view() : param.substr(equal + 1);
  }
  return found;
}

// Appends the query parameters of the key to the path of the check request, which is where the
// HTTP authorization client takes the request line from. Without a path, it starts from "/".
void appendQueryToPath(envoy::service::auth::v3::AttributeContext::HttpRequest& http,
                       absl::string_view query, bool headers_as_bytes) {
  const std::string path = absl::StrCat(http.path().empty() ? "/" : http.path(),
                                        absl::StrContains(http.path(), '?') ? "&" : "?", query);
  http.set_path(path);
  const std::string& name = Envoy::Http::Headers::get().Path.get();
  if (!headers_as_bytes) {
    (*http.mutable_headers())[name] = path;
    return;
  }
  for (auto& header : *http.mutable_header_map()->mutable_headers()) {
    if (header.key() == name) {
      header.set_raw_value(path);
      return;
    }
  }
  auto& header = *http.mutable_header_map()->add_headers();
  header.set_key(name);
  header.set_raw_value(path);
}

// Never more shards than entries, so that the total capacity stays within max_entries.
uint64_t shardCount(uint32_t num_shards, uint64_t max_entries) {
  return std::clamp<uint64_t>(num_shards, 1, std::max<uint64_t>(max_entries, 1));
}

bool shouldCache(LocalCacheProto::CacheDecisions cache_decisions, CheckStatus status) {
  switch (status) {
  case CheckStatus::OK:
    return cache_decisions != LocalCacheProto::DENY_ONLY;
  case CheckStatus::Denied:
    return cache_decisions != LocalCacheProto::ALLOW_ONLY;
  case CheckStatus::Error:
    return false;
  }
  return false;
}

} // namespace

std::string normalizeHeaderName(absl::string_view name) {
  std::string normalized = absl::AsciiStrToLower(name);
  if (normalized == "host") {
    return Envoy::Http::Headers::get().Host.get();
  }
  return normalized;
}

ShardedStore::ShardedStore(uint32_t num_shards, uint64_t max_entries, std::chrono::milliseconds ttl,
                           TimeSource& time_source, LocalAuthCacheStats stats)
    : max_entries_per_shard_(
          std::max<uint64_t>(max_entries / shardCount(num_shards, max_entries), 1)),
      ttl_(ttl), time_source_(time_source), stats_(stats) {
  const uint64_t shard_count = shardCount(num_shards, max_entries);
  shards_.reserve(shard_count);
  for (uint64_t i = 0; i < shard_count; ++i) {
    shards_.push_back(std::make_unique<Shard>());
  }
}

ShardedStore::Shard& ShardedStore::shardFor(const std::string& key) {
  // Keys are SHA-256 digests, so their first bytes are uniformly distributed.
  uint64_t hash = 0;
  ASSERT(key.size() >= sizeof(hash));
  safeMemcpyUnsafeSrc(&hash, key.data());
  return *shards_[hash % shards_.size()];
}

ResponseConstSharedPtr ShardedStore::get(const std::string& key) {
  Shard& shard = shardFor(key);
  absl::MutexLock lock(shard.mutex);
  const auto it = shard.index.find(key);
  if (it == shard.index.end()) {
    return nullptr;
  }
  if (time_source_.monotonicTime() >= it->second->expires_at) {
    shard.lru.erase(it->second);
    shard.index.erase(it);
    stats_.expired_.inc();
    return nullptr;
  }
  shard.lru.splice(shard.lru.begin(), shard.lru, it->second);
  return it->second->response;
}

void ShardedStore::put(const std::string& key, ResponseConstSharedPtr response) {
  const MonotonicTime expires_at = time_source_.monotonicTime() + ttl_;
  Shard& shard = shardFor(key);
  absl::MutexLock lock(shard.mutex);
  if (const auto it = shard.index.find(key); it != shard.index.end()) {
    it->second->response = std::move(response);
    it->second->expires_at = expires_at;
    shard.lru.splice(shard.lru.begin(), shard.lru, it->second);
    return;
  }
  if (shard.lru.size() >= max_entries_per_shard_) {
    shard.index.erase(shard.lru.back().key);
    shard.lru.pop_back();
    stats_.evicted_.inc();
  }
  shard.lru.push_front(Entry{key, std::move(response), expires_at});
  shard.index.emplace(key, shard.lru.begin());
}

uint64_t ShardedStore::sizeForTest() {
  uint64_t size = 0;
  for (const auto& shard : shards_) {
    absl::MutexLock lock(shard->mutex);
    size += shard->lru.size();
  }
  return size;
}

LocalAuthCacheConfig::LocalAuthCacheConfig(const LocalCacheProto& config, LocalAuthCacheStats stats)
    : key_query_params_(config.key_query_params().begin(), config.key_query_params().end()),
      cache_decisions_(config.cache_decisions()), stats_(stats) {
  key_headers_.reserve(config.key_headers_size());
  for (const auto& header : config.key_headers()) {
    key_headers_.emplace_back(normalizeHeaderName(header));
    path_is_key_ |= key_headers_.back() == Envoy::Http::Headers::get().Path;
  }
  miss_request_headers_.reserve(config.miss_request_headers_size());
  for (const auto& header : config.miss_request_headers()) {
    miss_request_headers_.emplace_back(
        Envoy::Http::LowerCaseString(normalizeHeaderName(header.key())), header.value());
  }
}

LookupResult LocalAuthCacheSession::lookup(const RequestAttributes& attributes,
                                           const HttpFilters::ExtAuthz::FilterConfig& config,
                                           Envoy::Http::StreamDecoderFilterCallbacks& callbacks) {
  // The key is computed first, from the values the check request would carry. The check request is
  // only built on a miss, so that a hit allocates and copies nothing for it.
  KeyWriter key;
  std::vector<std::pair<const Envoy::Http::LowerCaseString*, std::string>> key_header_values;
  bool has_key_value = false;
  std::string query;

  for (const auto& name : config_->key_headers_) {
    const std::optional<std::string> value = headerValue(attributes.headers, name);
    if (!value.has_value()) {
      key.addAbsent();
      continue;
    }
    key.addPresent(*value);
    has_key_value |= !value->empty();
    key_header_values.emplace_back(&name, *value);
  }

  bool repeated_query_param = false;
  if (!config_->key_query_params_.empty()) {
    const absl::string_view path = attributes.headers.getPathValue();
    const size_t query_start = path.find('?');
    const absl::string_view raw_query =
        query_start == absl::string_view::npos ? absl::string_view() : path.substr(query_start + 1);
    std::vector<std::string> params;
    for (const auto& name : config_->key_query_params_) {
      // The raw value, so that values the upstream may decode differently get different keys.
      const std::optional<absl::string_view> value =
          rawQueryParam(raw_query, name, repeated_query_param);
      if (!value.has_value()) {
        key.addAbsent();
        continue;
      }
      key.addPresent(*value);
      has_key_value |= !value->empty();
      // The key keeps the raw value, but the query, path and headers of the check request are
      // string fields, which must be valid UTF-8, as in the check request the filter builds.
      params.push_back(absl::StrCat(Envoy::Http::Utility::PercentEncoding::urlEncode(name), "=",
                                    MessageUtil::sanitizeUtf8String(*value)));
    }
    query = absl::StrJoin(params, "&");
  }

  // Without any identity in the request, all such requests would share one decision. With a
  // repeated key query parameter, the decision could be made for another value than the one the
  // upstream uses.
  if (!has_key_value || repeated_query_param) {
    config_->stats_.bypass_.inc();
    return {};
  }

  // Everything else sent to the authorization server is part of the key too.
  std::vector<std::pair<std::string, std::string>> context_extensions(
      attributes.context_extensions.begin(), attributes.context_extensions.end());
  std::sort(context_extensions.begin(), context_extensions.end());
  key.addPresent(std::to_string(context_extensions.size()));
  for (const auto& [name, value] : context_extensions) {
    key.addPresent(name);
    key.addPresent(value);
  }

  key.addPresent(MessageUtil::serializeDeterministically(attributes.metadata_context));
  key.addPresent(MessageUtil::serializeDeterministically(attributes.route_metadata_context));

  // Decisions made for one client certificate must not be replayed for another.
  const Ssl::ConnectionInfoConstSharedPtr ssl =
      callbacks.connection().has_value() ? callbacks.connection()->ssl() : nullptr;
  if (config.includePeerCertificate() && ssl != nullptr && ssl->peerCertificatePresented()) {
    key.addPresent(ssl->sha256PeerCertificateDigest());
  } else {
    key.addAbsent();
  }

  std::string digest = key.digest();
  if (ResponseConstSharedPtr cached = store_->get(digest); cached != nullptr) {
    config_->stats_.hit_.inc();
    LookupResult result;
    result.cached_response = std::move(cached);
    return result;
  }

  auto request = std::make_unique<envoy::service::auth::v3::CheckRequest>();
  auto& attribute_context = *request->mutable_attributes();
  auto& http = *attribute_context.mutable_request()->mutable_http();
  for (const auto& [name, value] : key_header_values) {
    // A header the matchers keep out of the check request is still part of the key.
    addHeader(http, *name, value, config.headersAsBytes(), headerIsSent(config, *name));
  }
  if (!config_->key_query_params_.empty()) {
    http.set_query(query);
  }
  *attribute_context.mutable_context_extensions() = attributes.context_extensions;
  *attribute_context.mutable_metadata_context() = attributes.metadata_context;
  *attribute_context.mutable_route_metadata_context() = attributes.route_metadata_context;
  if (config.includePeerCertificate() && ssl != nullptr && ssl->peerCertificatePresented()) {
    attribute_context.mutable_source()->set_certificate(ssl->urlEncodedPemEncodedPeerCertificate());
  }

  // Literal values, the same for every request, so they don't need to be part of the key.
  for (const auto& [name, value] : config_->miss_request_headers_) {
    addHeader(http, name, value, config.headersAsBytes());
  }
  // Unless :path is a key header and already carries them, the query parameters of the key are
  // sent in the path too: the HTTP authorization client ignores the query field.
  if (!query.empty() && !config_->path_is_key_) {
    appendQueryToPath(http, query, config.headersAsBytes());
  }

  config_->stats_.miss_.inc();
  key_ = std::move(digest);
  LookupResult result;
  result.request_to_send = std::move(request);
  return result;
}

void LocalAuthCacheSession::insert(ResponseConstSharedPtr response,
                                   const Envoy::Http::ResponseHeaderMap*) {
  if (key_.empty() || response == nullptr ||
      !shouldCache(config_->cache_decisions_, response->status)) {
    return;
  }
  store_->put(key_, std::move(response));
  config_->stats_.insert_.inc();
  key_.clear();
}

LocalAuthCache::LocalAuthCache(const LocalCacheProto& config, const std::string& stats_prefix,
                               Stats::Scope& scope, TimeSource& time_source)
    : config_(std::make_shared<LocalAuthCacheConfig>(
          config, LocalAuthCacheStats{ALL_LOCAL_AUTH_CACHE_STATS(
                      POOL_COUNTER_PREFIX(scope, stats_prefix))})),
      store_(std::make_shared<ShardedStore>(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, num_shards, DefaultNumShards),
          config.max_entries(), std::chrono::milliseconds(PROTOBUF_GET_MS_REQUIRED(config, ttl)),
          time_source, config_->stats_)) {}

AuthCacheSessionPtr LocalAuthCache::createSession() {
  return std::make_unique<LocalAuthCacheSession>(config_, store_);
}

} // namespace LocalCache
} // namespace ExtAuthz
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy

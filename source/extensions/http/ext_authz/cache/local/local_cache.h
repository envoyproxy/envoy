#pragma once

#include <chrono>
#include <cstdint>
#include <list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/common/time.h"
#include "envoy/extensions/http/ext_authz/cache/local/v3/local_cache.pb.h"
#include "envoy/http/header_map.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"

#include "source/extensions/filters/http/ext_authz/auth_cache.h"

#include "absl/container/flat_hash_map.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ExtAuthz {
namespace LocalCache {

using LocalCacheProto = envoy::extensions::http::ext_authz::cache::local::v3::LocalCache;

#define ALL_LOCAL_AUTH_CACHE_STATS(COUNTER)                                                        \
  COUNTER(hit)                                                                                     \
  COUNTER(miss)                                                                                    \
  COUNTER(insert)                                                                                  \
  COUNTER(evicted)                                                                                 \
  COUNTER(expired)                                                                                 \
  COUNTER(bypass)

struct LocalAuthCacheStats {
  ALL_LOCAL_AUTH_CACHE_STATS(GENERATE_COUNTER_STRUCT)
};

/**
 * Thread-safe store of decisions with LRU eviction and passive TTL expiry. Keys are spread over
 * shards, each with its own lock, LRU list and index.
 */
class ShardedStore {
public:
  ShardedStore(uint32_t num_shards, uint64_t max_entries, std::chrono::milliseconds ttl,
               TimeSource& time_source, LocalAuthCacheStats stats);

  // Returns the decision stored under the key, or nullptr if there is none or it expired.
  ResponseConstSharedPtr get(const std::string& key);

  // Stores a decision under the key, replacing the one already stored.
  void put(const std::string& key, ResponseConstSharedPtr response);

  // The number of stored decisions, including the expired ones not removed yet.
  uint64_t sizeForTest();

private:
  struct Entry {
    std::string key;
    ResponseConstSharedPtr response;
    MonotonicTime expires_at;
  };

  struct Shard {
    absl::Mutex mutex;
    // Most recently used first.
    std::list<Entry> lru ABSL_GUARDED_BY(mutex);
    absl::flat_hash_map<std::string, std::list<Entry>::iterator> index ABSL_GUARDED_BY(mutex);
  };

  Shard& shardFor(const std::string& key);

  std::vector<std::unique_ptr<Shard>> shards_;
  const uint64_t max_entries_per_shard_;
  const std::chrono::milliseconds ttl_;
  TimeSource& time_source_;
  LocalAuthCacheStats stats_;
};

/**
 * Returns the lower-cased header name, with host mapped to :authority: Envoy stores the Host
 * header of HTTP/1 requests as :authority, and the check request has a single field for both.
 */
std::string normalizeHeaderName(absl::string_view name);

/**
 * The configuration shared by the cache and its sessions.
 */
struct LocalAuthCacheConfig {
  LocalAuthCacheConfig(const LocalCacheProto& config, LocalAuthCacheStats stats);

  std::vector<Envoy::Http::LowerCaseString> key_headers_;
  // Whether :path is a key header, so the check request already carries the whole query.
  bool path_is_key_{false};
  std::vector<std::string> key_query_params_;
  std::vector<std::pair<Envoy::Http::LowerCaseString, std::string>> miss_request_headers_;
  LocalCacheProto::CacheDecisions cache_decisions_;
  LocalAuthCacheStats stats_;
};

using LocalAuthCacheConfigSharedPtr = std::shared_ptr<LocalAuthCacheConfig>;

class LocalAuthCacheSession : public AuthCacheSession {
public:
  LocalAuthCacheSession(LocalAuthCacheConfigSharedPtr config, std::shared_ptr<ShardedStore> store)
      : config_(std::move(config)), store_(std::move(store)) {}

  // AuthCacheSession
  LookupResult lookup(const RequestAttributes& attributes,
                      const HttpFilters::ExtAuthz::FilterConfig& config,
                      Envoy::Http::StreamDecoderFilterCallbacks& callbacks) override;
  // The TTL comes from the configuration, so the authorization server response headers are not
  // used.
  void insert(ResponseConstSharedPtr response,
              const Envoy::Http::ResponseHeaderMap* authz_response_headers) override;

private:
  const LocalAuthCacheConfigSharedPtr config_;
  const std::shared_ptr<ShardedStore> store_;
  // The key computed by lookup(), empty until a miss.
  std::string key_;
};

class LocalAuthCache : public AuthCache {
public:
  LocalAuthCache(const LocalCacheProto& config, const std::string& stats_prefix,
                 Stats::Scope& scope, TimeSource& time_source);

  // AuthCache
  AuthCacheSessionPtr createSession() override;

  ShardedStore& storeForTest() { return *store_; }

private:
  const LocalAuthCacheConfigSharedPtr config_;
  const std::shared_ptr<ShardedStore> store_;
};

} // namespace LocalCache
} // namespace ExtAuthz
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy

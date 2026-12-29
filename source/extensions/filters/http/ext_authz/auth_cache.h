#pragma once

#include <memory>
#include <string>

#include "envoy/common/pure.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/typed_config.h"
#include "envoy/http/filter.h"
#include "envoy/http/header_map.h"
#include "envoy/server/factory_context.h"
#include "envoy/service/auth/v3/external_auth.pb.h"
#include "envoy/stats/scope.h"

#include "source/common/protobuf/protobuf.h"
#include "source/extensions/filters/common/ext_authz/ext_authz.h"

#include "absl/status/statusor.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ExtAuthz {

class FilterConfig;

using ResponseConstSharedPtr = std::shared_ptr<const Filters::Common::ExtAuthz::Response>;

/**
 * The request data the ext_authz filter gathers to build a check request. A cache builds its key
 * and, on a miss, the check request from it.
 */
struct RequestAttributes {
  const Http::RequestHeaderMap& headers;
  // Context extensions merged from the per-route configurations.
  const Protobuf::Map<std::string, std::string>& context_extensions;
  // Dynamic metadata selected by metadata_context_namespaces and
  // typed_metadata_context_namespaces.
  const envoy::config::core::v3::Metadata& metadata_context;
  // Route metadata selected by route_metadata_context_namespaces and
  // route_typed_metadata_context_namespaces.
  const envoy::config::core::v3::Metadata& route_metadata_context;
};

/**
 * The outcome of AuthCacheSession::lookup().
 *
 * - Hit: cached_response is set. The filter applies it as if the authorization server had returned
 *   it, without calling the server.
 * - Miss: request_to_send is set. The filter sends this check request instead of its own, and
 *   passes the decision it applies to AuthCacheSession::insert().
 * - Bypass: neither is set. The filter sends its usual check request and does not call insert().
 *
 * Setting both, and an asynchronous "pending" outcome, are reserved for future extensions (for
 * example serving a cached decision while refreshing it).
 */
struct LookupResult {
  ResponseConstSharedPtr cached_response;
  // Must only contain data the cache key is built from, so that a cached decision never depends on
  // data that is not part of the key. Headers copied from the request must follow allowed_headers
  // and disallowed_headers of the filter. The filter then adds values that are the same for every
  // request: destination labels and, for http_service, the missing :method, :path and :authority.
  std::unique_ptr<envoy::service::auth::v3::CheckRequest> request_to_send;
};

/**
 * Per request view of an AuthCache. It remembers the key computed by lookup() so that insert()
 * stores the decision under the same key. Only used on the worker thread that owns the request.
 */
class AuthCacheSession {
public:
  virtual ~AuthCacheSession() = default;

  /**
   * Looks up the decision for a request. Synchronous. Called at most once per session.
   * @param attributes the request data.
   * @param config the ext_authz filter configuration.
   * @param callbacks the filter callbacks of the request, for connection and stream data.
   * @return the lookup outcome.
   */
  virtual LookupResult lookup(const RequestAttributes& attributes, const FilterConfig& config,
                              Http::StreamDecoderFilterCallbacks& callbacks) PURE;

  /**
   * Stores a decision. Called at most once, only after lookup() returned a miss, and only with a
   * decision the filter applied: never with an error, nor with a response the filter rejected.
   * @param response the response from the authorization server, before the filter modified it.
   * @param authz_response_headers the headers of the authorization server response, before the
   *        header matchers of the filter are applied, e.g. to honor Cache-Control. Null for
   *        grpc_service. Only valid during the call.
   */
  virtual void insert(ResponseConstSharedPtr response,
                      const Http::ResponseHeaderMap* authz_response_headers) PURE;
};

using AuthCacheSessionPtr = std::unique_ptr<AuthCacheSession>;

/**
 * Cache of authorization decisions. One instance per ext_authz filter configuration, shared by all
 * worker threads, so implementations must be thread-safe.
 */
class AuthCache {
public:
  virtual ~AuthCache() = default;

  /**
   * @return a new session for one request.
   */
  virtual AuthCacheSessionPtr createSession() PURE;
};

using AuthCacheSharedPtr = std::shared_ptr<AuthCache>;

/**
 * Factory for AuthCache implementations, registered under the envoy.http.ext_authz.cache category.
 */
class AuthCacheFactory : public Config::TypedFactory {
public:
  /**
   * Creates a cache. Called on the main thread.
   * @param config the implementation specific configuration.
   * @param stats_prefix the prefix for the cache stats, ending with a dot.
   * @param scope the scope for the cache stats.
   * @param context the server factory context.
   * @return the cache, or an error if the configuration is invalid.
   */
  virtual absl::StatusOr<AuthCacheSharedPtr>
  createAuthCache(const Protobuf::Message& config, const std::string& stats_prefix,
                  Stats::Scope& scope, Server::Configuration::ServerFactoryContext& context) PURE;

  std::string category() const override { return "envoy.http.ext_authz.cache"; }
};

} // namespace ExtAuthz
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy

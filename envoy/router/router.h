#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "envoy/access_log/access_log.h"
#include "envoy/common/conn_pool.h"
#include "envoy/common/matchers.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/config/typed_metadata.h"
#include "envoy/http/codec.h"
#include "envoy/http/codes.h"
#include "envoy/http/conn_pool.h"
#include "envoy/http/hash_policy.h"
#include "envoy/http/header_evaluator.h"
#include "envoy/rds/config.h"
#include "envoy/router/internal_redirect.h"
#include "envoy/router/path_matcher.h"
#include "envoy/router/path_rewriter.h"
#include "envoy/router/retry.h"
#include "envoy/stats/stats_macros.h"
#include "envoy/stream_info/stream_info.h"
#include "envoy/tcp/conn_pool.h"
#include "envoy/tracing/tracer.h"
#include "envoy/type/v3/percent.pb.h"
#include "envoy/upstream/resource_manager.h"
#include "envoy/upstream/retry.h"

#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"

namespace Envoy {
namespace Formatter {
class Formatter;
}
namespace Server {
namespace Configuration {
class ServerFactoryContext;
} // namespace Configuration
} // namespace Server
namespace Upstream {
class ClusterManager;
class LoadBalancerContext;
class ProtocolOptionsConfig;
class ThreadLocalCluster;
} // namespace Upstream

namespace Router {

/**
 * Functionality common among routing primitives, such as DirectResponseEntry and RouteEntry.
 */
class ResponseEntry {
public:
  virtual ~ResponseEntry() = default;

  /**
   * Do potentially destructive header transforms on response headers prior to forwarding. For
   * example, adding or removing headers. This should only be called ONCE immediately after
   * obtaining the initial response headers.
   * @param headers supplies the response headers, which may be modified during this call.
   * @param stream_info holds additional information about the request.
   */
  virtual void finalizeResponseHeaders(Http::ResponseHeaderMap& headers,
                                       const Formatter::Context& context,
                                       const StreamInfo::StreamInfo& stream_info) const PURE;

  /**
   * Returns the response header transforms that would be applied if finalizeResponseHeaders were
   * called now. This is useful if you want to obtain response header transforms at request time and
   * process them later. Note: do not use unless you are sure that there will be no route
   * modifications later in the filter chain.
   * @param stream_info holds additional information about the request.
   * @param do_formatting whether or not to evaluate configured transformations; if false, returns
   * original values instead.
   */
  virtual Http::HeaderTransforms responseHeaderTransforms(const StreamInfo::StreamInfo& stream_info,
                                                          bool do_formatting = true) const PURE;
};

/**
 * A routing primitive that specifies a direct (non-proxied) HTTP response.
 */
class DirectResponseEntry : public ResponseEntry {
public:
  ~DirectResponseEntry() override = default;

  /**
   * Returns the HTTP status code to return.
   * @return Http::Code the response Code.
   */
  virtual Http::Code responseCode() const PURE;

  /**
   * Returns the redirect URI based on the request headers.
   * @param headers supplies the request headers.
   * @return std::string the redirect URL if this DirectResponseEntry is a redirect,
   *         or an empty string otherwise.
   */
  virtual std::string newUri(const Http::RequestHeaderMap& headers,
                             const StreamInfo::StreamInfo& stream_info) const PURE;

  /**
   * Format the response body for direct responses. Users should pass
   * a string reference to populate, `body`, and the return value may
   * or may not be the same reference based on if a formatter is applied.
   * If a formatter is applied, the return value will be the same reference.
   * If no formatter is applied, the return value will be the configured body.
   * @param request_headers supplies the request headers.
   * @param response_headers supplies the response headers.
   * @param stream_info holds additional information about the request.
   * @param body_out a string in which a formatted body may be stored.
   * @return std::string& the response body.
   */
  virtual absl::string_view formatBody(const Http::RequestHeaderMap& request_headers,
                                       const Http::ResponseHeaderMap& response_headers,
                                       const StreamInfo::StreamInfo& stream_info,
                                       std::string& body_out) const PURE;

  /**
   * @return the content type to use for the direct response body, or empty string if not
   * configured (in which case the default "text/plain" will be used).
   */
  virtual absl::string_view responseContentType() const PURE;

  /**
   * Do potentially destructive header transforms on Path header prior to redirection. For
   * example prefix rewriting for redirects etc. This should only be called ONCE
   * immediately prior to redirecting.
   * @param headers supplies the request headers, which may be modified during this call.
   * @param insert_envoy_original_path insert x-envoy-original-path header?
   */
  virtual void rewritePathHeader(Http::RequestHeaderMap& headers,
                                 bool insert_envoy_original_path) const PURE;
};

/**
 * All route specific config returned by the method at
 *   NamedHttpFilterConfigFactory::createRouteSpecificFilterConfig
 * should be derived from this class.
 */
class RouteSpecificFilterConfig {
public:
  virtual ~RouteSpecificFilterConfig() = default;
};
using RouteSpecificFilterConfigConstSharedPtr = std::shared_ptr<const RouteSpecificFilterConfig>;
using RouteSpecificFilterConfigs = absl::InlinedVector<const RouteSpecificFilterConfig*, 4>;

/**
 * CorsPolicy for Route and VirtualHost.
 */
class CorsPolicy : public RouteSpecificFilterConfig {
public:
  /**
   * @return std::vector<StringMatcherPtr>& access-control-allow-origin matchers.
   */
  virtual const std::vector<Matchers::StringMatcherPtr>& allowOrigins() const PURE;

  /**
   * @return std::string access-control-allow-methods value.
   */
  virtual const std::string& allowMethods() const PURE;

  /**
   * @return std::string access-control-allow-headers value.
   */
  virtual const std::string& allowHeaders() const PURE;

  /**
   * @return std::string access-control-expose-headers value.
   */
  virtual const std::string& exposeHeaders() const PURE;

  /**
   * @return std::string access-control-max-age value.
   */
  virtual const std::string& maxAge() const PURE;

  /**
   * @return const std::optional<bool>& Whether access-control-allow-credentials should be true.
   */
  virtual const std::optional<bool>& allowCredentials() const PURE;

  /**
   * @return const std::optional<bool>& How to handle access-control-request-private-network.
   */
  virtual const std::optional<bool>& allowPrivateNetworkAccess() const PURE;

  /**
   * @return bool Whether CORS is enabled for the route or virtual host.
   */
  virtual bool enabled() const PURE;

  /**
   * @return bool Whether CORS policies are evaluated when filter is off.
   */
  virtual bool shadowEnabled() const PURE;

  /**
   * @return bool whether preflight requests with origin not matching
   * configured allowed origins should be forwarded upstream.
   */
  virtual const std::optional<bool>& forwardNotMatchingPreflights() const PURE;
};

/**
 * InternalRedirectPolicy from the route configuration.
 */
class InternalRedirectPolicy {
public:
  virtual ~InternalRedirectPolicy() = default;

  /**
   * @return whether internal redirect is enabled on this route.
   */
  virtual bool enabled() const PURE;

  /**
   * @param response_code the response code from the upstream.
   * @return whether the given response_code should trigger an internal redirect on this route.
   */
  virtual bool shouldRedirectForResponseCode(const Http::Code& response_code) const PURE;

  /**
   * Creates the target route predicates. This should really be called only once for each upstream
   * redirect response. Creating the predicates lazily to avoid wasting CPU cycles on non-redirect
   * responses, which should be the most common case.
   * @return a vector of newly constructed InternalRedirectPredicate instances.
   */
  virtual std::vector<InternalRedirectPredicateSharedPtr> predicates() const PURE;

  /**
   * @return a vector of response header names to preserve in the redirected request.
   */
  virtual const std::vector<Http::LowerCaseString>& responseHeadersToCopy() const PURE;

  /**
   * @return the maximum number of allowed internal redirects on this route.
   */
  virtual uint32_t maxInternalRedirects() const PURE;

  /**
   * @return if it is allowed to follow the redirect with a different scheme in
   *         the target URI than the downstream request.
   */
  virtual bool isCrossSchemeRedirectAllowed() const PURE;
};

/**
 * All mirror policy stats. @see stats_macro.h
 */
#define ALL_SHADOW_POLICY_STATS(COUNTER, GAUGE, HISTOGRAM)                                         \
  COUNTER(discovery_attempt)                                                                       \
  COUNTER(discovery_success)                                                                       \
  COUNTER(discovery_missing)                                                                       \
  COUNTER(discovery_timeout)                                                                       \
  COUNTER(discovery_cancelled)                                                                     \
  COUNTER(discovery_overflow)                                                                      \
  COUNTER(rq_cancelled)                                                                            \
  COUNTER(rq_failure)                                                                              \
  COUNTER(rq_no_cluster)                                                                           \
  COUNTER(rq_sampled)                                                                              \
  COUNTER(rq_started)                                                                              \
  COUNTER(rq_success)                                                                              \
  GAUGE(discovery_pending, Accumulate)                                                             \
  HISTOGRAM(discovery_time, Milliseconds)

/**
 * Struct definition for all mirror policy stats. @see stats_macro.h
 */
struct ShadowPolicyStats {
  ALL_SHADOW_POLICY_STATS(GENERATE_COUNTER_STRUCT, GENERATE_GAUGE_STRUCT, GENERATE_HISTOGRAM_STRUCT)
};

using ShadowPolicyStatsSharedPtr = std::shared_ptr<const ShadowPolicyStats>;

/**
 * Per route policy for request shadowing.
 */
class ShadowPolicy {
public:
  virtual ~ShadowPolicy() = default;

  /**
   * @return the name of the cluster that a matching request should be shadowed to.
   *         Only one of *cluster* and *cluster_header* can be specified. Returns empty
   *         string if no shadowing should take place.
   */
  virtual const std::string& cluster() const PURE;

  /**
   * @return the cluster header name that router can get the cluster name from request headers.
   *         Only one of *cluster* and *cluster_header* can be specified. Returns empty
   *         string if no shadowing should take place.
   */
  virtual const Http::LowerCaseString& clusterHeader() const PURE;

  /**
   * @return the runtime key that will be used to determine whether an individual request should
   *         be shadowed. The lack of a key means that all requests will be shadowed. If a key is
   *         present it will be used to drive random selection in the range 0-10000 for 0.01%
   *         increments.
   */
  virtual const std::string& runtimeKey() const PURE;

  /**
   * @return the default fraction of traffic the should be shadowed, if the runtime key is not
   *         present.
   */
  virtual const envoy::type::v3::FractionalPercent& defaultValue() const PURE;

  /**
   * @return true if the trace span should be sampled.
   */
  virtual std::optional<bool> traceSampled() const PURE;

  /**
   * @return true if host name should be suffixed with "-shadow".
   */
  virtual bool disableShadowHostSuffixAppend() const PURE;

  /**
   * @return the header evaluator for manipulating headers in mirrored requests.
   */
  virtual const Http::HeaderEvaluator& headerEvaluator() const PURE;

  /**
   * @return the literal value to rewrite the host header with, or empty if no rewrite.
   */
  virtual absl::string_view hostRewriteLiteral() const PURE;

  /**
   * @return the stats of this policy, or nullptr if the policy has no stat prefix. The returned
   *         pointer keeps the stats alive, so it can be held by a mirror request that outlives
   *         the route configuration.
   */
  virtual const ShadowPolicyStatsSharedPtr& stats() const PURE;

  /**
   * @return the retry policy of the mirrored requests, or nullptr if they are not retried.
   */
  virtual const RetryPolicyConstSharedPtr& retryPolicy() const PURE;

  /**
   * @return the timeout of the mirrored requests, or nullopt to use the timeout of the primary
   *         request.
   */
  virtual std::optional<std::chrono::milliseconds> timeout() const PURE;
};

using ShadowPolicyPtr = std::shared_ptr<ShadowPolicy>;

/**
 * All virtual cluster stats. @see stats_macro.h
 */
#define ALL_VIRTUAL_CLUSTER_STATS(COUNTER, GAUGE, HISTOGRAM, TEXT_READOUT, STATNAME)               \
  COUNTER(upstream_rq_retry)                                                                       \
  COUNTER(upstream_rq_retry_limit_exceeded)                                                        \
  COUNTER(upstream_rq_retry_overflow)                                                              \
  COUNTER(upstream_rq_retry_success)                                                               \
  COUNTER(upstream_rq_timeout)                                                                     \
  COUNTER(upstream_rq_total)                                                                       \
  STATNAME(other)                                                                                  \
  STATNAME(vcluster)                                                                               \
  STATNAME(vhost)

/**
 * All route level stats. @see stats_macro.h
 */
#define ALL_ROUTE_STATS(COUNTER, GAUGE, HISTOGRAM, TEXT_READOUT, STATNAME)                         \
  COUNTER(upstream_rq_retry)                                                                       \
  COUNTER(upstream_rq_retry_limit_exceeded)                                                        \
  COUNTER(upstream_rq_retry_overflow)                                                              \
  COUNTER(upstream_rq_retry_success)                                                               \
  COUNTER(upstream_rq_timeout)                                                                     \
  COUNTER(upstream_rq_total)                                                                       \
  STATNAME(route)                                                                                  \
  STATNAME(vhost)

/**
 * Struct definition for all virtual cluster stats. @see stats_macro.h
 */
MAKE_STAT_NAMES_STRUCT(VirtualClusterStatNames, ALL_VIRTUAL_CLUSTER_STATS);
MAKE_STATS_STRUCT_LITE(VirtualClusterStats, VirtualClusterStatNames, ALL_VIRTUAL_CLUSTER_STATS);

/**
 * Struct definition for all route level stats. @see stats_macro.h
 */
MAKE_STAT_NAMES_STRUCT(RouteStatNames, ALL_ROUTE_STATS);
MAKE_STATS_STRUCT_LITE(RouteStats, RouteStatNames, ALL_ROUTE_STATS);

/**
 * RouteStatsContext defines config needed to generate all route level stats.
 */
class RouteStatsContext;

using RouteStatsContextPtr = std::unique_ptr<RouteStatsContext>;
using RouteStatsContextOptRef = OptRef<RouteStatsContext>;

/**
 * Virtual cluster definition (allows splitting a virtual host into virtual clusters orthogonal to
 * routes for stat tracking and priority purposes).
 */
class VirtualCluster {
public:
  virtual ~VirtualCluster() = default;

  /**
   * @return the string name of the virtual cluster.
   */
  virtual const std::optional<std::string>& name() const PURE;

  /**
   * @return the stat-name of the virtual cluster.
   */
  virtual Stats::StatName statName() const PURE;

  /**
   * @return VirtualClusterStats& strongly named stats for this virtual cluster.
   */
  virtual VirtualClusterStats& stats() const PURE;

  static VirtualClusterStats generateStats(Stats::Scope& scope,
                                           const VirtualClusterStatNames& stat_names) {
    Stats::LiteScopeHelper helper(scope);
    return {stat_names, helper};
  }
};

class RateLimitPolicy;
class Config;
class CommonConfig;

/**
 * Virtual host definition.
 */
class VirtualHost {
public:
  virtual ~VirtualHost() = default;

  /**
   * @return const CorsPolicy* the CORS policy for this virtual host.
   */
  virtual const CorsPolicy* corsPolicy() const PURE;

  /**
   * @return const std::string& the name of the virtual host.
   */
  virtual const std::string& name() const PURE;

  /**
   * @return the stat-name of the virtual host.
   */
  virtual Stats::StatName statName() const PURE;

  /**
   * @return const RateLimitPolicy& the rate limit policy for the virtual host.
   */
  virtual const RateLimitPolicy& rateLimitPolicy() const PURE;

  /**
   * @return const Config& the RouteConfiguration that owns this virtual host.
   */
  virtual const CommonConfig& routeConfig() const PURE;

  /**
   * @return bool whether to include the request count header in upstream requests.
   */
  virtual bool includeAttemptCountInRequest() const PURE;

  /**
   * @return bool whether to include the request count header in the downstream response.
   */
  virtual bool includeAttemptCountInResponse() const PURE;

  /**
   * @return bool whether to include the header in the upstream request to indicate it is a retry
   * initiated by a timeout.
   */
  virtual bool includeIsTimeoutRetryHeader() const PURE;

  /**
   * This is a helper to get the route's per-filter config if it exists, up along the config
   * hierarchy (Route --> VirtualHost --> RouteConfiguration). Or nullptr if none of them exist.
   */
  virtual const RouteSpecificFilterConfig*
  mostSpecificPerFilterConfig(absl::string_view name) const PURE;

  /**
   * Return all the available per route filter configs. The configs is in order of specificity.
   * That means that the config from a route configuration will be first, then the config from a
   * virtual host, then the config from a route.
   */
  virtual Router::RouteSpecificFilterConfigs perFilterConfigs(absl::string_view name) const PURE;

  /**
   * @return const envoy::config::core::v3::Metadata& return the metadata provided in the config for
   * this virtual host.
   */
  virtual const envoy::config::core::v3::Metadata& metadata() const PURE;

  /**
   * @return const Envoy::Config::TypedMetadata& return the typed metadata provided in the config
   * for this virtual host.
   */
  virtual const Envoy::Config::TypedMetadata& typedMetadata() const PURE;

  /**
   * Determine whether a specific request path belongs to a virtual cluster for use in stats, etc.
   * @param headers supplies the request headers.
   * @return the virtual cluster or nullptr if there is no match.
   */
  virtual const VirtualCluster* virtualCluster(const Http::HeaderMap& headers) const PURE;
};

using VirtualHostConstSharedPtr = std::shared_ptr<const VirtualHost>;

/**
 * Route level hedging policy.
 */
class HedgePolicy {
public:
  virtual ~HedgePolicy() = default;

  /**
   * @return number of upstream requests that should be sent initially.
   */
  virtual uint32_t initialRequests() const PURE;

  /**
   * @return percent chance that an additional upstream request should be sent
   * on top of the value from initialRequests().
   */
  virtual const envoy::type::v3::FractionalPercent& additionalRequestChance() const PURE;

  /**
   * @return bool indicating whether request hedging should occur when a request
   * is retried due to a per try timeout. The alternative is the original request
   * will be canceled immediately.
   */
  virtual bool hedgeOnPerTryTimeout() const PURE;
};

class MetadataMatchCriterion {
public:
  virtual ~MetadataMatchCriterion() = default;

  /*
   * @return const std::string& the name of the metadata key
   */
  virtual const std::string& name() const PURE;

  /*
   * @return const Envoy::HashedValue& the value for the metadata key
   */
  virtual const HashedValue& value() const PURE;
};

using MetadataMatchCriterionConstSharedPtr = std::shared_ptr<const MetadataMatchCriterion>;

class MetadataMatchCriteria;
using MetadataMatchCriteriaConstPtr = std::unique_ptr<const MetadataMatchCriteria>;

class MetadataMatchCriteria {
public:
  virtual ~MetadataMatchCriteria() = default;

  /*
   * @return std::vector<MetadataMatchCriterionConstSharedPtr>& a vector of
   * metadata to be matched against upstream endpoints when load
   * balancing, sorted lexically by name.
   */
  virtual const std::vector<MetadataMatchCriterionConstSharedPtr>&
  metadataMatchCriteria() const PURE;

  /**
   * Creates a new MetadataMatchCriteria, merging existing
   * metadata criteria with the provided criteria. The result criteria is the
   * combination of both sets of criteria, with those from the metadata_matches
   * Protobuf::Struct taking precedence.
   * @param metadata_matches supplies the new criteria.
   * @return MetadataMatchCriteriaConstPtr the result criteria.
   */
  virtual MetadataMatchCriteriaConstPtr
  mergeMatchCriteria(const Protobuf::Struct& metadata_matches) const PURE;

  /**
   * Creates a new MetadataMatchCriteria with criteria vector reduced to given names
   * @param names names of metadata keys to preserve
   * @return MetadataMatchCriteriaConstPtr the result criteria. Returns nullptr if the result
   * criteria are empty.
   */
  virtual MetadataMatchCriteriaConstPtr
  filterMatchCriteria(const std::set<std::string>& names) const PURE;
};

/**
 * Criterion that a route entry uses for matching TLS connection context.
 */
class TlsContextMatchCriteria {
public:
  virtual ~TlsContextMatchCriteria() = default;

  /**
   * @return bool indicating whether the client presented credentials.
   */
  virtual const std::optional<bool>& presented() const PURE;

  /**
   * @return bool indicating whether the client credentials successfully validated against the TLS
   * context validation context.
   */
  virtual const std::optional<bool>& validated() const PURE;
};

using TlsContextMatchCriteriaConstPtr = std::unique_ptr<const TlsContextMatchCriteria>;

/**
 * Type of path matching that a route entry uses.
 */
enum class PathMatchType {
  None,
  Prefix,
  Exact,
  Regex,
  PathSeparatedPrefix,
  Template,
};

/**
 * Criterion that a route entry uses for matching a particular path.
 * Extensions can use this to gain better insights of chosen route paths,
 * see: https://github.com/envoyproxy/envoy/pull/2531.
 */
class PathMatchCriterion {
public:
  virtual ~PathMatchCriterion() = default;

  /**
   * @return PathMatchType type of path match.
   */
  virtual PathMatchType matchType() const PURE;

  /**
   * @return const std::string& the string with which to compare paths.
   */
  virtual const std::string& matcher() const PURE;
};

/**
 * Base class for all route typed metadata factories.
 */
class HttpRouteTypedMetadataFactory : public Envoy::Config::TypedMetadataFactory {};

/**
 * Base class for all early data option extensions.
 */
class EarlyDataPolicy {
public:
  virtual ~EarlyDataPolicy() = default;

  /**
   * @return bool whether the given request may be sent over early data.
   */
  virtual bool allowsEarlyDataForRequest(const Http::RequestHeaderMap& request_headers) const PURE;
};

using EarlyDataPolicyPtr = std::unique_ptr<EarlyDataPolicy>;

/**
 * Base class for all early data option factories.
 */
class EarlyDataPolicyFactory : public Envoy::Config::TypedFactory {
public:
  ~EarlyDataPolicyFactory() override = default;

  /**
   * @param config the typed config for early data option.
   * @return EarlyDataIOptionPtr an instance of EarlyDataPolicy.
   */
  virtual EarlyDataPolicyPtr createEarlyDataPolicy(const Protobuf::Message& config) PURE;

  // Config::UntypedFactory
  std::string category() const override { return "envoy.route.early_data_policy"; }
};

/**
 * An individual resolved route entry.
 */
class RouteEntry : public ResponseEntry {
public:
  ~RouteEntry() override = default;

  /**
   * @return const std::string& the upstream cluster that owns the route.
   */
  virtual const std::string& clusterName() const PURE;

  /**
   * Returns the HTTP status code to use when configured cluster is not found.
   * @return Http::Code to use when configured cluster is not found.
   */
  virtual Http::Code clusterNotFoundResponseCode() const PURE;

  /**
   * @return const CorsPolicy* the CORS policy for this virtual host.
   */
  virtual const CorsPolicy* corsPolicy() const PURE;

  /**
   * Returns the URL path as it will be calculated by finalizeRequestHeaders
   * using current values of headers. Note that final path may be different if
   * headers change before finalization.
   * @param headers supplies the request headers.
   * @param context supplies the formatter context for path generation.
   * @param stream_info holds additional information about the request.
   * @return std::string the value of the URL path after rewrite or empty string
   *         if rewrite is not configured or rewrite failed.
   */
  virtual std::string
  currentUrlPathAfterRewrite(const Http::RequestHeaderMap& headers,
                             const Formatter::Context& context,
                             const StreamInfo::StreamInfo& stream_info) const PURE;

  /**
   * Do potentially destructive header transforms on request headers prior to forwarding. For
   * example URL prefix rewriting, adding headers, etc. This should only be called ONCE
   * immediately prior to forwarding. It is done this way vs. copying for performance reasons.
   * @param headers supplies the request headers, which may be modified during this call.
   * @param stream_info holds additional information about the request.
   * @param keep_original_host_or_path insert x-envoy-original-path header if path rewritten,
   *        or x-envoy-original-host header if host rewritten.
   */
  virtual void finalizeRequestHeaders(Http::RequestHeaderMap& headers,
                                      const Formatter::Context& context,
                                      const StreamInfo::StreamInfo& stream_info,
                                      bool keep_original_host_or_path) const PURE;

  /**
   * Returns the request header transforms that would be applied if finalizeRequestHeaders were
   * called now. This is useful if you want to obtain request header transforms which was or will be
   * applied through finalizeRequestHeaders call. Note: do not use unless you are sure that there
   * will be no route modifications later in the filter chain.
   * @param stream_info holds additional information about the request.
   * @param do_formatting whether or not to evaluate configured transformations; if false, returns
   * original values instead.
   */
  virtual Http::HeaderTransforms requestHeaderTransforms(const StreamInfo::StreamInfo& stream_info,
                                                         bool do_formatting = true) const PURE;

  /**
   * @return const HashPolicy* the optional hash policy for the route.
   */
  virtual const Http::HashPolicy* hashPolicy() const PURE;

  /**
   * @return const HedgePolicy& the hedge policy for the route. All routes have a hedge policy even
   *         if it is empty and does not allow for hedged requests.
   */
  virtual const HedgePolicy& hedgePolicy() const PURE;

  /**
   * @return the priority of the route.
   */
  virtual Upstream::ResourcePriority priority() const PURE;

  /**
   * @return const RateLimitPolicy& the rate limit policy for the route.
   */
  virtual const RateLimitPolicy& rateLimitPolicy() const PURE;

  /**
   * @return const RetryPolicy& the retry policy for the route. All routes have a retry policy even
   *         if it is empty and does not allow retries.
   */
  virtual const RetryPolicyConstSharedPtr& retryPolicy() const PURE;

  /**
   * @return const InternalRedirectPolicy& the internal redirect policy for the route. All routes
   *         have a internal redirect policy even if it is not enabled, which means redirects are
   *         simply proxied as normal responses.
   */
  virtual const InternalRedirectPolicy& internalRedirectPolicy() const PURE;

  /**
   * @return const PathMatcherSharedPtr& the path match policy for the route.
   */
  virtual const PathMatcherSharedPtr& pathMatcher() const PURE;

  /**
   * @return const PathRewriterSharedPtr& the path match rewrite for the route.
   */
  virtual const PathRewriterSharedPtr& pathRewriter() const PURE;

  /**
   * @return uint64_t the maximum bytes which should be buffered for request bodies. This enables
   *         buffering larger request bodies beyond the connection buffer limit for use cases
   *         with large payloads, shadowing, or retries.
   *
   *         This method consolidates the functionality of the previous
   *         per_request_buffer_limit_bytes and request_body_buffer_limit fields. It supports both
   *         legacy configurations using per_request_buffer_limit_bytes and new configurations using
   *         request_body_buffer_limit.
   *
   *         If neither is set, falls back to connection buffer limits. Unlike some other buffer
   *         limits, 0 here indicates buffering should not be performed rather than no limit
   * applies.
   */
  virtual uint64_t requestBodyBufferLimit() const PURE;

  /**
   * @return const std::vector<ShadowPolicy>& the shadow policies for the route. The vector is empty
   *         if no shadowing takes place.
   */
  virtual const std::vector<ShadowPolicyPtr>& shadowPolicies() const PURE;

  /**
   * @return std::chrono::milliseconds the route's timeout.
   */
  virtual std::chrono::milliseconds timeout() const PURE;

  /**
   * @return optional<std::chrono::milliseconds> the route's idle timeout. Zero indicates a
   *         disabled idle timeout, while nullopt indicates deference to the global timeout.
   */
  virtual std::optional<std::chrono::milliseconds> idleTimeout() const PURE;

  /**
   * @return optional<std::chrono::milliseconds> the route's flush timeout. Zero indicates a
   *         disabled idle timeout, while nullopt indicates deference to the global timeout.
   */
  virtual std::optional<std::chrono::milliseconds> flushTimeout() const PURE;

  /**
   * @return true if new style max_stream_duration config should be used over the old style.
   */
  virtual bool usingNewTimeouts() const PURE;

  /**
   * @return optional<std::chrono::milliseconds> the route's maximum stream duration.
   */
  virtual std::optional<std::chrono::milliseconds> maxStreamDuration() const PURE;

  /**
   * @return optional<std::chrono::milliseconds> the max grpc-timeout this route will allow.
   */
  virtual std::optional<std::chrono::milliseconds> grpcTimeoutHeaderMax() const PURE;

  /**
   * @return optional<std::chrono::milliseconds> the delta between grpc-timeout and enforced grpc
   *         timeout.
   */
  virtual std::optional<std::chrono::milliseconds> grpcTimeoutHeaderOffset() const PURE;

  /**
   * @return std::optional<std::chrono::milliseconds> the maximum allowed timeout value derived
   * from 'grpc-timeout' header of a gRPC request. Non-present value disables use of 'grpc-timeout'
   * header, while 0 represents infinity.
   */
  virtual std::optional<std::chrono::milliseconds> maxGrpcTimeout() const PURE;

  /**
   * @return std::optional<std::chrono::milliseconds> the timeout offset to apply to the timeout
   * provided by the 'grpc-timeout' header of a gRPC request. This value will be positive and should
   * be subtracted from the value provided by the header.
   */
  virtual std::optional<std::chrono::milliseconds> grpcTimeoutOffset() const PURE;

  /**
   * @return bool true if the :authority header should be overwritten with the upstream hostname.
   */
  virtual bool autoHostRewrite() const PURE;

  /**
   * @return bool true if the x-forwarded-host header should be updated.
   */
  virtual bool appendXfh() const PURE;

  /**
   * @return MetadataMatchCriteria* the metadata that a subset load balancer should match when
   * selecting an upstream host
   */
  virtual const MetadataMatchCriteria* metadataMatchCriteria() const PURE;

  /**
   * @return const std::multimap<std::string, std::string> the opaque configuration associated
   *         with the route
   */
  virtual const std::multimap<std::string, std::string>& opaqueConfig() const PURE;

  /**
   * @return bool true if the virtual host rate limits should be included.
   */
  virtual bool includeVirtualHostRateLimits() const PURE;

  /**
   * @return TlsContextMatchCriteria* the tls context match criterion for this route. If there is no
   * tls context match criteria, nullptr is returned.
   */
  virtual const TlsContextMatchCriteria* tlsContextMatchCriteria() const PURE;

  /**
   * @return const PathMatchCriterion& the match criterion for this route.
   */
  virtual const PathMatchCriterion& pathMatchCriterion() const PURE;

  /**
   * True if the virtual host this RouteEntry belongs to is configured to include the attempt
   * count header.
   * @return bool whether x-envoy-attempt-count should be included on the upstream request.
   */
  virtual bool includeAttemptCountInRequest() const PURE;

  /**
   * True if the virtual host this RouteEntry belongs to is configured to include the attempt
   * count header.
   * @return bool whether x-envoy-attempt-count should be included on the downstream response.
   */
  virtual bool includeAttemptCountInResponse() const PURE;

  using UpgradeMap = std::map<std::string, bool>;
  /**
   * @return a map of route-specific upgrades to their enabled/disabled status.
   */
  virtual const UpgradeMap& upgradeMap() const PURE;

  using ConnectConfig = envoy::config::route::v3::RouteAction::UpgradeConfig::ConnectConfig;
  using ConnectConfigOptRef = OptRef<ConnectConfig>;
  /**
   * If present, informs how to handle proxying CONNECT requests on this route.
   */
  virtual const ConnectConfigOptRef connectConfig() const PURE;

  /**
   * @return RouteStatsContextOptRef the config needed to generate route level stats.
   */
  virtual const RouteStatsContextOptRef routeStatsContext() const PURE;

  /**
   * @return EarlyDataPolicy& the configured early data option.
   */
  virtual const EarlyDataPolicy& earlyDataPolicy() const PURE;

  /**
   * Refresh the target cluster of the route with the request attributes if possible.
   */
  virtual void refreshRouteCluster(const Http::RequestHeaderMap& headers,
                                   const StreamInfo::StreamInfo& stream_info) const PURE;
};

/**
 * An interface representing the Decorator.
 */
class Decorator {
public:
  virtual ~Decorator() = default;

  /**
   * This method decorates the supplied span.
   * @param Tracing::Span& the span.
   */
  virtual void apply(Tracing::Span& span) const PURE;

  /**
   * This method returns the operation name.
   * @return the operation name
   */
  virtual const std::string& getOperation() const PURE;

  /**
   * This method returns whether the decorator information
   * should be propagated to other services.
   * @return whether to propagate
   */
  virtual bool propagate() const PURE;
};

using DecoratorConstPtr = std::unique_ptr<const Decorator>;

/**
 * An interface representing the Tracing for the route configuration.
 */
class RouteTracing {
public:
  virtual ~RouteTracing() = default;

  /**
   * This method returns the client sampling percentage.
   * @return the client sampling percentage
   */
  virtual const envoy::type::v3::FractionalPercent& getClientSampling() const PURE;

  /**
   * This method returns the random sampling percentage.
   * @return the random sampling percentage
   */
  virtual const envoy::type::v3::FractionalPercent& getRandomSampling() const PURE;

  /**
   * This method returns the overall sampling percentage.
   * @return the overall sampling percentage
   */
  virtual const envoy::type::v3::FractionalPercent& getOverallSampling() const PURE;

  /**
   * This method returns the route level tracing custom tags.
   * @return the tracing custom tags.
   */
  virtual const Tracing::CustomTagMap& getCustomTags() const PURE;

  /**
   * This method returns operation name formatter of span for the route.
   * @return the operation formatter.
   */
  virtual OptRef<const Formatter::Formatter> operation() const PURE;

  /**
   * This method returns operation name formatter of upstream span for the route.
   * @return the operation name formatter.
   */
  virtual OptRef<const Formatter::Formatter> upstreamOperation() const PURE;
};

using RouteTracingConstPtr = std::unique_ptr<const RouteTracing>;

/**
 * An interface that holds a DirectResponseEntry or RouteEntry for a request.
 */
class Route {
public:
  virtual ~Route() = default;

  /**
   * @return the direct response entry or nullptr if there is no direct response for the request.
   */
  virtual const DirectResponseEntry* directResponseEntry() const PURE;

  /**
   * @return the route entry or nullptr if there is no matching route for the request.
   */
  virtual const RouteEntry* routeEntry() const PURE;

  /**
   * @return the decorator or nullptr if not defined for the request.
   */
  virtual const Decorator* decorator() const PURE;

  /**
   * @return the tracing config or nullptr if not defined for the request.
   */
  virtual const RouteTracing* tracingConfig() const PURE;

  /**
   * Check if the filter is disabled for this route.
   * @param config_name supplies the name of the filter config in the HTTP filter chain. This name
   * may be different from the filter extension qualified name.
   * @return true if the filter is disabled for this route, false if the filter is enabled.
   *         nullopt if no decision can be made explicitly for the filter.
   */
  virtual std::optional<bool> filterDisabled(absl::string_view config_name) const PURE;

  /**
   * This is a helper to get the route's per-filter config if it exists, up along the config
   * hierarchy(Route --> VirtualHost --> RouteConfiguration). Or nullptr if none of them exist.
   */
  virtual const RouteSpecificFilterConfig*
  mostSpecificPerFilterConfig(absl::string_view name) const PURE;

  /**
   * Return all the available per route filter configs. The configs is in order of specificity.
   * That means that the config from a route configuration will be first, then the config from a
   * virtual host, then the config from a route.
   */
  virtual Router::RouteSpecificFilterConfigs perFilterConfigs(absl::string_view name) const PURE;

  /**
   * @return const envoy::config::core::v3::Metadata& return the metadata provided in the config for
   * this route.
   */
  virtual const envoy::config::core::v3::Metadata& metadata() const PURE;

  /**
   * @return const Envoy::Config::TypedMetadata& return the typed metadata provided in the config
   * for this route.
   */
  virtual const Envoy::Config::TypedMetadata& typedMetadata() const PURE;

  /**
   * @return std::string& the name of the route.
   */
  virtual const std::string& routeName() const PURE;

  /**
   * @return const VirtualHost& the virtual host that owns the route.
   */
  virtual const VirtualHost& virtualHost() const PURE;

  /**
   * @return VirtualHostConstSharedPtr the virtual host that owns the route, extended to allow a
   * caller to extend or transfer ownership.
   */
  virtual VirtualHostConstSharedPtr virtualHostSharedPtr() const PURE;
};

using RouteConstSharedPtr = std::shared_ptr<const Route>;

class RouteEntryAndRoute : public RouteEntry, public Route {};
using RouteEntryAndRouteConstSharedPtr = std::shared_ptr<const RouteEntryAndRoute>;

/**
 * RouteCallback, returns one of these enums to the route matcher to indicate
 * if the matched route has been accepted or it wants the route matching to
 * continue.
 */
enum class RouteMatchStatus {
  // Continue matching route
  Continue,
  // Accept matched route
  Accept
};

/**
 * RouteCallback is passed this enum to indicate if more routes are available for evaluation.
 */
enum class RouteEvalStatus {
  // Has more routes that can be evaluated for match.
  HasMoreRoutes,
  // All routes have been evaluated for match.
  NoMoreRoutes
};

/**
 * RouteCallback can be used to override routing decision made by the Route::Config::route,
 * this callback is passed the RouteConstSharedPtr, when a matching route is found, and
 * RouteEvalStatus indicating whether there are more routes available for evaluation.
 *
 * RouteCallback will be called back only when at least one matching route is found, if no matching
 * routes are found RouteCallback will not be invoked. RouteCallback can return one of the
 * RouteMatchStatus enum to indicate if the match has been accepted or should the route match
 * evaluation continue.
 *
 * Returning RouteMatchStatus::Continue, when no more routes available for evaluation will result in
 * no further callbacks and no route is deemed to be accepted and nullptr is returned to the caller
 * of Route::Config::route.
 */
using RouteCallback = std::function<RouteMatchStatus(RouteConstSharedPtr, RouteEvalStatus)>;

/**
 * Shared part of the route configuration. This class contains interfaces that needn't depend on
 * router matcher. Then every virtualhost could keep a reference to the CommonConfig. When the
 * entire route config is destroyed, the part of CommonConfig will still live until all
 * virtual hosts are destroyed.
 */
class CommonConfig {
public:
  virtual ~CommonConfig() = default;

  /**
   * Return a list of headers that will be cleaned from any requests that are not from an internal
   * (RFC1918) source.
   */
  virtual const std::vector<Http::LowerCaseString>& internalOnlyHeaders() const PURE;

  /**
   * @return const std::string the RouteConfiguration name.
   */
  virtual const std::string& name() const PURE;

  /**
   * @return whether router configuration uses VHDS.
   */
  virtual bool usesVhds() const PURE;

  /**
   * @return bool whether most specific header mutations should take precedence. The default
   * evaluation order is route level, then virtual host level and finally global connection
   * manager level.
   */
  virtual bool mostSpecificHeaderMutationsWins() const PURE;

  /**
   * @return uint32_t The maximum bytes of the response direct response body size. The default value
   * is 4096.
   * TODO(dio): To allow overrides at different levels (e.g. per-route, virtual host, etc).
   */
  virtual uint32_t maxDirectResponseBodySizeBytes() const PURE;

  /**
   * @return const envoy::config::core::v3::Metadata& return the metadata provided in the config for
   * this route configuration.
   */
  virtual const envoy::config::core::v3::Metadata& metadata() const PURE;

  /**
   * @return const Envoy::Config::TypedMetadata& return the typed metadata provided in the config
   * for this route configuration.
   */
  virtual const Envoy::Config::TypedMetadata& typedMetadata() const PURE;

  /**
   * @return bool whether to ignore path parameters in path matching.
   */
  virtual bool ignorePathParametersInPathMatching() const PURE;
};

struct VirtualHostRoute {
  VirtualHostConstSharedPtr vhost;
  RouteConstSharedPtr route;

  // Override -> operator to access methods of route directly.
  const Route* operator->() const { return route.get(); }

  // Convert the VirtualHostRoute to RouteConstSharedPtr.
  operator RouteConstSharedPtr() const { return route; }
};

/**
 * The router configuration.
 */
class Config : public Rds::Config, public CommonConfig {
public:
  /**
   * Based on the incoming HTTP request headers, determine the target route (containing either a
   * route entry or a direct response entry) for the request.
   * @param headers supplies the request headers.
   * @param random_value supplies the random seed to use if a runtime choice is required. This
   *        allows stable choices between calls if desired.
   * @return the route result or nullptr if there is no matching route for the request.
   */
  virtual VirtualHostRoute route(const Http::RequestHeaderMap& headers,
                                 const StreamInfo::StreamInfo& stream_info,
                                 uint64_t random_value) const PURE;

  /**
   * Based on the incoming HTTP request headers, determine the target route (containing either a
   * route entry or a direct response entry) for the request.
   *
   * Invokes callback with matched route, callback can choose to accept the route by returning
   * RouteStatus::Stop or continue route match from last matched route by returning
   * RouteMatchStatus::Continue, when more routes are available.
   *
   * @param cb supplies callback to be invoked upon route match.
   * @param headers supplies the request headers.
   * @param random_value supplies the random seed to use if a runtime choice is required. This
   *        allows stable choices between calls if desired.
   * @return the route accepted by the callback or nullptr if no match found or none of route is
   * accepted by the callback.
   */
  virtual VirtualHostRoute route(const RouteCallback& cb, const Http::RequestHeaderMap& headers,
                                 const StreamInfo::StreamInfo& stream_info,
                                 uint64_t random_value) const PURE;
};

using ConfigConstSharedPtr = std::shared_ptr<const Config>;

class GenericConnectionPoolCallbacks;
class GenericUpstream;

/**
 * An API for wrapping either an HTTP, TCP, or UDP connection pool.
 *
 * The GenericConnPool exists to create a GenericUpstream handle via a call to
 * newStream resulting in an eventual call to onPoolReady
 */
class GenericConnPool {
public:
  virtual ~GenericConnPool() = default;

  /**
   * Called to create a new HTTP stream, TCP connection for CONNECT streams, or UDP socket for
   * CONNECT-UDP streams.
   *
   * The implementation of the GenericConnPool will either call
   * GenericConnectionPoolCallbacks::onPoolReady
   * when a stream is available or GenericConnectionPoolCallbacks::onPoolFailure
   * if stream creation fails.
   *
   * The caller is responsible for calling cancelAnyPendingStream() if stream
   * creation is no longer desired. newStream may only be called once per
   * GenericConnPool.
   *
   * @param callbacks callbacks to communicate stream failure or creation on.
   */
  virtual void newStream(GenericConnectionPoolCallbacks* callbacks) PURE;
  /**
   * Called to cancel any pending newStream request,
   */
  virtual bool cancelAnyPendingStream() PURE;
  /**
   * @return optionally returns the host for the connection pool.
   */
  virtual Upstream::HostDescriptionConstSharedPtr host() const PURE;

  /**
   * @return returns if the connection pool was initialized successfully.
   */
  virtual bool valid() const PURE;

  /**
   * @return true if the upstream can end the response before the request without the stream being
   * reset, as with TCP upstreams.
   */
  virtual bool supportsIndependentHalfClose() const { return false; }
};

using GenericConnPoolPtr = std::unique_ptr<GenericConnPool>;

/**
 * An API for the interactions the upstream stream needs to have with the downstream stream
 * and/or router components
 */
class UpstreamToDownstream : public Http::ResponseDecoder, public Http::StreamCallbacks {
public:
  /**
   * @return return the route for the downstream stream.
   */
  virtual const Route& route() const PURE;
  /**
   * @return return the connection for the downstream stream if it exists.
   */
  virtual OptRef<const Network::Connection> connection() const PURE;
  /**
   * @return returns the options to be consulted with for upstream stream creation.
   */
  virtual const Http::ConnectionPool::Instance::StreamOptions& upstreamStreamOptions() const PURE;
};

/**
 * An API for wrapping callbacks from either an HTTP, TCP, or UDP connection pool.
 *
 * Just like the connection pool callbacks, the GenericConnectionPoolCallbacks
 * will either call onPoolReady when a GenericUpstream is ready, or
 * onPoolFailure if a connection/stream can not be established.
 */
class GenericConnectionPoolCallbacks {
public:
  virtual ~GenericConnectionPoolCallbacks() = default;

  /**
   * Called to indicate a failure for GenericConnPool::newStream to establish a stream.
   *
   * @param reason supplies the failure reason.
   * @param transport_failure_reason supplies the details of the transport failure reason.
   * @param host supplies the description of the host that caused the failure. This may be nullptr
   *             if no host was involved in the failure (for example overflow). For a pending
   *             timeout it is the pool's host, which should not be charged for the timeout.
   */
  virtual void onPoolFailure(ConnectionPool::PoolFailureReason reason,
                             absl::string_view transport_failure_reason,
                             Upstream::HostDescriptionConstSharedPtr host) PURE;
  /**
   * Called when GenericConnPool::newStream has established a new stream.
   *
   * @param upstream supplies the generic upstream for the stream.
   * @param host supplies the description of the host that will carry the request. For logical
   *             connection pools the description may be different each time this is called.
   * @param connection_info_provider, supplies the address provider of the upstream connection.
   * @param info supplies the stream info object associated with the upstream connection.
   * @param protocol supplies the protocol associated with the upstream connection.
   */
  virtual void onPoolReady(std::unique_ptr<GenericUpstream>&& upstream,
                           Upstream::HostDescriptionConstSharedPtr host,
                           const Network::ConnectionInfoProvider& connection_info_provider,
                           StreamInfo::StreamInfo& info,
                           std::optional<Http::Protocol> protocol) PURE;

  // @return the UpstreamToDownstream interface for this stream.
  //
  // This is the interface for all interactions the upstream stream needs to have with the
  // downstream stream. It is in the GenericConnectionPoolCallbacks as the GenericConnectionPool
  // creates the GenericUpstream, and the GenericUpstream will need this interface.
  virtual UpstreamToDownstream& upstreamToDownstream() PURE;
};

/**
 * An API for sending information to either a TCP, UDP, or HTTP upstream.
 *
 * It is similar logically to RequestEncoder, only without the getStream interface.
 */
class GenericUpstream {
public:
  virtual ~GenericUpstream() = default;
  /**
   * Encode a data frame.
   * @param data supplies the data to encode. The data may be moved by the encoder.
   * @param end_stream supplies whether this is the last data frame.
   */
  virtual void encodeData(Buffer::Instance& data, bool end_stream) PURE;
  /**
   * Encode metadata.
   * @param metadata_map_vector is the vector of metadata maps to encode.
   */
  virtual void encodeMetadata(const Http::MetadataMapVector& metadata_map_vector) PURE;
  /**
   * Encode headers, optionally indicating end of stream.
   * @param headers supplies the header map to encode.
   * @param end_stream supplies whether this is a header only request.
   * @return status indicating success. Encoding will fail if headers do not have required HTTP
   * headers.
   */
  virtual Http::Status encodeHeaders(const Http::RequestHeaderMap& headers, bool end_stream) PURE;
  /**
   * Encode trailers. This implicitly ends the stream.
   * @param trailers supplies the trailers to encode.
   */
  virtual void encodeTrailers(const Http::RequestTrailerMap& trailers) PURE;

  // TODO(vikaschoudhary16): Remove this api.
  // This api is only used to enable TCP tunneling semantics in the upstream codec.
  // TCP proxy extension uses this API when proxying TCP tunnel via HTTP CONNECT or POST.
  /**
   * Enable TCP tunneling semantics on the upstream codec. Reading a remote half-close
   * will not fully close the connection. This is off by default.
   */
  virtual void enableTcpTunneling() PURE;
  /**
   * Enable/disable further data from this stream.
   */
  virtual void readDisable(bool disable) PURE;
  /**
   * Reset the stream. No events will fire beyond this point.
   */
  virtual void resetStream() PURE;

  /**
   * Sets the upstream to use the following account.
   * @param the account to assign the generic upstream.
   */
  virtual void setAccount(Buffer::BufferMemoryAccountSharedPtr account) PURE;

  /**
   * Get the bytes meter for this stream.
   */
  virtual const StreamInfo::BytesMeterSharedPtr& bytesMeter() PURE;
};

/*
 * A factory for creating generic connection pools.
 */
class GenericConnPoolFactory : public Envoy::Config::TypedFactory {
public:
  /*
   * Protocol used by the upstream sockets.
   */
  enum class UpstreamProtocol { HTTP, TCP, UDP };

  ~GenericConnPoolFactory() override = default;

  /*
   * @param options for creating the transport socket
   * @return may be null
   */
  virtual GenericConnPoolPtr createGenericConnPool(
      Upstream::HostConstSharedPtr host, Upstream::ThreadLocalCluster& thread_local_cluster,
      GenericConnPoolFactory::UpstreamProtocol upstream_protocol,
      Upstream::ResourcePriority priority, std::optional<Http::Protocol> downstream_protocol,
      Upstream::LoadBalancerContext* ctx, const Protobuf::Message& config) const PURE;

  /**
   * Creates the options that the connection pools of a cluster with this upstream config share. A
   * cluster calls it on the main thread when it is created, and is rejected when it returns an
   * error. The cluster exposes the options through extensionProtocolOptions() under the name of
   * this factory.
   * @param typed_config the typed config of the upstream config of the cluster.
   * @param context the server factory context.
   * @return the options, or nullptr when the factory keeps none.
   */
  virtual absl::StatusOr<std::shared_ptr<const Upstream::ProtocolOptionsConfig>>
  createClusterOptions(const Protobuf::Any& /* typed_config */,
                       Server::Configuration::ServerFactoryContext& /* context */) const {
    return nullptr;
  }
};

using GenericConnPoolFactoryPtr = std::unique_ptr<GenericConnPoolFactory>;

} // namespace Router
} // namespace Envoy

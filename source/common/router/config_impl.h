#pragma once

#include <chrono>
#include <cstdint>
#include <forward_list>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <vector>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/route/v3/route.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/config/route/v3/route_components.pb.validate.h"
#include "envoy/init/manager.h"
#include "envoy/registry/registry.h"
#include "envoy/router/cluster_specifier_plugin.h"
#include "envoy/router/router.h"
#include "envoy/runtime/runtime.h"
#include "envoy/server/filter_config.h"
#include "envoy/type/v3/percent.pb.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/common/matchers.h"
#include "source/common/common/packed_struct.h"
#include "source/common/config/datasource.h"
#include "source/common/config/metadata.h"
#include "source/common/grpc/common.h"
#include "source/common/http/codes.h"
#include "source/common/http/hash_policy.h"
#include "source/common/http/header_mutation.h"
#include "source/common/http/header_utility.h"
#include "source/common/http/path_utility.h"
#include "source/common/http/utility.h"
#include "source/common/matcher/matcher.h"
#include "source/common/router/config_utility.h"
#include "source/common/router/header_parser.h"
#include "source/common/router/metadatamatchcriteria_impl.h"
#include "source/common/router/per_filter_config.h"
#include "source/common/router/retry_policy_impl.h"
#include "source/common/router/route_specifier_impl.h"
#include "source/common/router/router_ratelimit.h"
#include "source/common/router/tls_context_match_criteria_impl.h"
#include "source/common/stats/symbol_table.h"

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/container/inlined_vector.h"

namespace Envoy {
namespace Router {

using RouteMetadataPack = Envoy::Config::MetadataPack<HttpRouteTypedMetadataFactory>;
using RouteMetadataPackPtr = Envoy::Config::MetadataPackPtr<HttpRouteTypedMetadataFactory>;
using DefaultRouteMetadataPack = ConstSingleton<RouteMetadataPack>;

/**
 * Original port from the authority header.
 */
class OriginalConnectPort : public StreamInfo::FilterState::Object {
public:
  explicit OriginalConnectPort(uint32_t port) : port_(port) {}
  const uint32_t& value() const { return port_; }
  static const std::string& key();

private:
  const uint32_t port_;
};

/**
 * Lazily derives and caches per-request values used during route matching
 * (path, query params, cookies, gRPC flag, etc.) so each is computed at most
 * once across all route entries evaluated for a single request.
 */
class RouteMatchContext {
public:
  RouteMatchContext(const Http::RequestHeaderMap& headers, bool ignore_path_params)
      : headers_(headers), ignore_path_params_(ignore_path_params) {}

  const Http::RequestHeaderMap& headers() const { return headers_; }

  absl::string_view path() const { return headers_.getPathValue(); }

  absl::string_view pathWithoutQuery() const {
    if (!path_without_query_computed_) {
      path_without_query_ = Http::PathUtil::removeQueryAndFragment(path());
      path_without_query_computed_ = true;
    }
    return path_without_query_;
  }

  absl::string_view sanitizedPath() const {
    if (!sanitized_path_computed_) {
      sanitized_path_ = path();
      if (ignore_path_params_) {
        std::optional<std::string> modified_path = stripPathParams(path());
        if (modified_path.has_value()) {
          sanitized_path_storage_ = std::move(modified_path).value();
          sanitized_path_ = sanitized_path_storage_;
        }
      }
      sanitized_path_computed_ = true;
    }
    return sanitized_path_;
  }

  absl::string_view sanitizedPathWithoutQuery() const {
    if (!sanitized_path_without_query_computed_) {
      sanitized_path_without_query_ = pathWithoutQuery();
      if (ignore_path_params_) {
        std::optional<std::string> modified_path = stripPathParams(pathWithoutQuery());
        if (modified_path.has_value()) {
          sanitized_path_without_query_storage_ = std::move(modified_path).value();
          sanitized_path_without_query_ = sanitized_path_without_query_storage_;
        }
      }
      sanitized_path_without_query_computed_ = true;
    }
    return sanitized_path_without_query_;
  }

  const Http::Utility::QueryParamsMulti& queryParams() const {
    if (!query_params_computed_) {
      query_params_ = Http::Utility::QueryParamsMulti::parseQueryString(path());
      query_params_computed_ = true;
    }
    return query_params_;
  }

  bool isGrpc() const {
    if (!is_grpc_computed_) {
      is_grpc_ = Grpc::Common::isGrpcRequestHeaders(headers_);
      is_grpc_computed_ = true;
    }
    return is_grpc_;
  }

  const absl::flat_hash_map<std::string, std::string>& cookies() const {
    if (!cookies_computed_) {
      cookies_ = Http::Utility::parseCookies(headers_);
      cookies_computed_ = true;
    }
    return cookies_;
  }

  // Strip parameters from URL path. Return modified path or nullopt if path was
  // not modified.
  static std::optional<std::string> stripPathParams(absl::string_view path);

private:
  const Http::RequestHeaderMap& headers_;
  mutable std::string sanitized_path_storage_;
  mutable std::string sanitized_path_without_query_storage_;
  mutable absl::string_view path_without_query_;
  mutable absl::string_view sanitized_path_;
  mutable absl::string_view sanitized_path_without_query_;
  mutable Http::Utility::QueryParamsMulti query_params_;
  mutable absl::flat_hash_map<std::string, std::string> cookies_;
  // Keep bools at the end to reduce alignment overhead
  const bool ignore_path_params_{};
  mutable bool path_without_query_computed_ : 1 {};
  mutable bool sanitized_path_computed_ : 1 {};
  mutable bool sanitized_path_without_query_computed_ : 1 {};
  mutable bool query_params_computed_ : 1 {};
  mutable bool is_grpc_ : 1 {};
  mutable bool is_grpc_computed_ : 1 {};
  mutable bool cookies_computed_ : 1 {};
};

/**
 * Base interface for something that matches a header.
 */
class Matchable {
public:
  virtual ~Matchable() = default;

  /**
   * See if this object matches the incoming request.
   * @param route_match_context supplies pre-computed context for the request like path/query
   * values.
   * @param stream_info supplies the stream info for the request.
   * @param random_value supplies the random seed to use if a runtime choice is required. This
   *        allows stable choices between calls if desired.
   * @return true if input matches this object, false otherwise.
   */
  virtual bool matches(const RouteMatchContext& route_match_context,
                       const StreamInfo::StreamInfo& stream_info, uint64_t random_value) const PURE;

  // By default, matchers do not support null Path headers.
  virtual bool supportsPathlessHeaders() const { return false; }
};

class RouteEntryImplBase;
using RouteEntryImplBaseConstSharedPtr = std::shared_ptr<const RouteEntryImplBase>;

/**
 * Direct response entry that does an SSL redirect.
 */
class SslRedirector : public DirectResponseEntry {
public:
  // Router::DirectResponseEntry
  void finalizeResponseHeaders(Http::ResponseHeaderMap&, const Formatter::Context&,
                               const StreamInfo::StreamInfo&) const override {}
  Http::HeaderTransforms responseHeaderTransforms(const StreamInfo::StreamInfo&,
                                                  bool) const override {
    return {};
  }
  std::string newUri(const Http::RequestHeaderMap& headers,
                     const StreamInfo::StreamInfo& stream_info) const override;
  void rewritePathHeader(Http::RequestHeaderMap&, bool) const override {}
  Http::Code responseCode() const override { return Http::Code::MovedPermanently; }
  absl::string_view formatBody(const Http::RequestHeaderMap&, const Http::ResponseHeaderMap&,
                               const StreamInfo::StreamInfo&, std::string&) const override {
    return EMPTY_STRING;
  };
  absl::string_view responseContentType() const override { return EMPTY_STRING; }
};

class CommonConfigImpl;
using CommonConfigSharedPtr = std::shared_ptr<CommonConfigImpl>;
class CommonVirtualHostImpl;
using CommonVirtualHostSharedPtr = std::shared_ptr<CommonVirtualHostImpl>;

/**
 * Transient build-time context scoped to RouteMatcher construction. Stores deduplicated route
 * cluster names in CommonConfigImpl's pointer-stable pool and deduplicates identical immutable
 * RetryPolicyImpl instances across virtual hosts and routes. Never stored on constructed routes or
 * virtual hosts.
 */
class RouteConfigBuildContext {
public:
  explicit RouteConfigBuildContext(CommonConfigImpl& common_config)
      : common_config_(common_config) {}

  // Returns a reference to a stored copy of `cluster_name` owned by `common_config_`, or
  // EMPTY_STRING when `cluster_name` is empty.
  const std::string& storeClusterName(absl::string_view cluster_name);

  // Returns a shared immutable RetryPolicyImpl for `retry_policy`, reusing an existing instance
  // if an identical RetryPolicy proto was already built in this route configuration.
  absl::StatusOr<RetryPolicyConstSharedPtr>
  getOrCreateRetryPolicy(const envoy::config::route::v3::RetryPolicy& retry_policy,
                         ProtobufMessage::ValidationVisitor& validation_visitor,
                         Server::Configuration::CommonFactoryContext& factory_context);

private:
  CommonConfigImpl& common_config_;
  // Keys point into `common_config_.cluster_name_pool_`, which is pointer-stable.
  absl::flat_hash_map<absl::string_view, const std::string*> cluster_name_index_;
  absl::flat_hash_map<std::string, RetryPolicyConstSharedPtr> retry_policy_cache_;
};

/**
 * Builds routes of a virtual host for the route specifiers configured on it.
 */
class RouteBuilderImpl : public RouteBuilder {
public:
  RouteBuilderImpl(const CommonVirtualHostSharedPtr& vhost,
                   Server::Configuration::ServerFactoryContext& factory_context,
                   ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager,
                   RouteConfigBuildContext& build_context)
      : vhost_(vhost), factory_context_(factory_context), validator_(validator),
        init_manager_(init_manager), build_context_(build_context) {}

  // Router::RouteBuilder
  absl::StatusOr<MatchableRouteConstSharedPtr> build(const envoy::config::route::v3::Route& route,
                                                     bool validate_clusters) override;

private:
  const CommonVirtualHostSharedPtr vhost_;
  Server::Configuration::ServerFactoryContext& factory_context_;
  ProtobufMessage::ValidationVisitor& validator_;
  Init::Manager& init_manager_;
  RouteConfigBuildContext& build_context_;
};

class SslRedirectRoute : public Route {
public:
  SslRedirectRoute(VirtualHostConstSharedPtr virtual_host)
      : virtual_host_(std::move(virtual_host)) {}

  // Router::Route
  const DirectResponseEntry* directResponseEntry() const override { return &SSL_REDIRECTOR; }
  const RouteEntry* routeEntry() const override { return nullptr; }
  const Decorator* decorator() const override { return nullptr; }
  const RouteTracing* tracingConfig() const override { return nullptr; }
  const RouteSpecificFilterConfig* mostSpecificPerFilterConfig(absl::string_view) const override {
    return nullptr;
  }
  std::optional<bool> filterDisabled(absl::string_view) const override { return {}; }
  RouteSpecificFilterConfigs perFilterConfigs(absl::string_view) const override { return {}; }
  const envoy::config::core::v3::Metadata& metadata() const override { return metadata_; }
  const Envoy::Config::TypedMetadata& typedMetadata() const override { return typed_metadata_; }
  const std::string& routeName() const override { return EMPTY_STRING; }
  const VirtualHost& virtualHost() const override { return *virtual_host_; }
  VirtualHostConstSharedPtr virtualHostSharedPtr() const override { return virtual_host_; }

private:
  const VirtualHostConstSharedPtr virtual_host_;

  static const SslRedirector SSL_REDIRECTOR;
  static const envoy::config::core::v3::Metadata metadata_;
  static const Envoy::Config::TypedMetadataImpl<Envoy::Config::TypedMetadataFactory>
      typed_metadata_;
};

/**
 * Implementation of CorsPolicy that reads from the proto route and virtual host config.
 * TODO(wbpcode): move all cors interfaces and implementation to 'extensions/filters/http/cors'.
 */
template <class ProtoType> class CorsPolicyImplBase : public CorsPolicy {
public:
  CorsPolicyImplBase(const ProtoType& config,
                     Server::Configuration::CommonFactoryContext& factory_context)
      : filter_enabled_(
            config.has_filter_enabled()
                ? std::make_unique<const envoy::config::core::v3::RuntimeFractionalPercent>(
                      config.filter_enabled())
                : nullptr),
        shadow_enabled_(
            config.has_shadow_enabled()
                ? std::make_unique<const envoy::config::core::v3::RuntimeFractionalPercent>(
                      config.shadow_enabled())
                : nullptr),
        loader_(factory_context.runtime()), allow_methods_(config.allow_methods()),
        allow_headers_(config.allow_headers()), expose_headers_(config.expose_headers()),
        max_age_(config.max_age()),
        allow_credentials_(PROTOBUF_GET_OPTIONAL_WRAPPED(config, allow_credentials)),
        allow_private_network_access_(
            PROTOBUF_GET_OPTIONAL_WRAPPED(config, allow_private_network_access)),
        forward_not_matching_preflights_(
            PROTOBUF_GET_OPTIONAL_WRAPPED(config, forward_not_matching_preflights)) {
    allow_origins_.reserve(config.allow_origin_string_match().size());
    for (const auto& string_match : config.allow_origin_string_match()) {
      allow_origins_.emplace_back(
          std::make_unique<Matchers::StringMatcherImpl>(string_match, factory_context));
    }
  }

  // Router::CorsPolicy
  const std::vector<Matchers::StringMatcherPtr>& allowOrigins() const override {
    return allow_origins_;
  };
  const std::string& allowMethods() const override { return allow_methods_; };
  const std::string& allowHeaders() const override { return allow_headers_; };
  const std::string& exposeHeaders() const override { return expose_headers_; };
  const std::string& maxAge() const override { return max_age_; };
  const std::optional<bool>& allowCredentials() const override { return allow_credentials_; };
  const std::optional<bool>& allowPrivateNetworkAccess() const override {
    return allow_private_network_access_;
  };
  bool enabled() const override {
    if (filter_enabled_ != nullptr) {
      return loader_.snapshot().featureEnabled(filter_enabled_->runtime_key(),
                                               filter_enabled_->default_value());
    }
    return true;
  };
  bool shadowEnabled() const override {
    if (shadow_enabled_ != nullptr) {
      return loader_.snapshot().featureEnabled(shadow_enabled_->runtime_key(),
                                               shadow_enabled_->default_value());
    }
    return false;
  };
  const std::optional<bool>& forwardNotMatchingPreflights() const override {
    return forward_not_matching_preflights_;
  }

private:
  const std::unique_ptr<const envoy::config::core::v3::RuntimeFractionalPercent> filter_enabled_;
  const std::unique_ptr<const envoy::config::core::v3::RuntimeFractionalPercent> shadow_enabled_;
  Runtime::Loader& loader_;
  std::vector<Matchers::StringMatcherPtr> allow_origins_;
  const std::string allow_methods_;
  const std::string allow_headers_;
  const std::string expose_headers_;
  const std::string max_age_;
  std::optional<bool> allow_credentials_;
  std::optional<bool> allow_private_network_access_;
  std::optional<bool> forward_not_matching_preflights_;
};
using CorsPolicyImpl = CorsPolicyImplBase<envoy::config::route::v3::CorsPolicy>;

using HedgePolicyConstOptRef = const OptRef<const envoy::config::route::v3::HedgePolicy>;

class ConfigImpl;

/**
 * Implementation of VirtualHost that reads from the proto config. This class holds all shared
 * data for all routes in the virtual host.
 */
class CommonVirtualHostImpl : public VirtualHost, Logger::Loggable<Logger::Id::router> {
public:
  static absl::StatusOr<std::shared_ptr<CommonVirtualHostImpl>>
  create(const envoy::config::route::v3::VirtualHost& virtual_host,
         const CommonConfigSharedPtr& global_route_config,
         Server::Configuration::ServerFactoryContext& factory_context, Stats::ScopeSharedPtr scope,
         ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager,
         RouteConfigBuildContext& build_context);

  const VirtualCluster* virtualClusterFromEntries(const Http::HeaderMap& headers) const;
  const CommonConfigImpl& globalRouteConfig() const { return *global_route_config_; }
  const HeaderParser& requestHeaderParser() const {
    if (request_headers_parser_ != nullptr) {
      return *request_headers_parser_;
    }
    return HeaderParser::defaultParser();
  }
  const HeaderParser& responseHeaderParser() const {
    if (response_headers_parser_ != nullptr) {
      return *response_headers_parser_;
    }
    return HeaderParser::defaultParser();
  }
  std::optional<bool> filterDisabled(absl::string_view config_name) const;

  // Router::VirtualHost
  const CorsPolicy* corsPolicy() const override { return cors_policy_.get(); }
  const std::string& name() const override { return name_; }
  Stats::StatName statName() const override { return stat_name_storage_.statName(); }
  const RateLimitPolicy& rateLimitPolicy() const override {
    if (rate_limit_policy_ != nullptr) {
      return *rate_limit_policy_;
    }
    return DefaultRateLimitPolicy::get();
  }
  const CommonConfig& routeConfig() const override;
  const RouteSpecificFilterConfig* mostSpecificPerFilterConfig(absl::string_view) const override;
  bool includeAttemptCountInRequest() const override { return include_attempt_count_in_request_; }
  bool includeAttemptCountInResponse() const override { return include_attempt_count_in_response_; }
  bool includeIsTimeoutRetryHeader() const override { return include_is_timeout_retry_header_; }
  const std::vector<ShadowPolicyPtr>& shadowPolicies() const { return shadow_policies_; }
  const RetryPolicyConstSharedPtr& retryPolicy() const { return retry_policy_; }
  HedgePolicyConstOptRef hedgePolicy() const {
    if (hedge_policy_ != nullptr) {
      return *hedge_policy_;
    }
    return std::nullopt;
  }
  std::optional<uint64_t> requestBodyBufferLimit() const { return request_body_buffer_limit_; }
  std::optional<uint32_t> legacyRequestBodyBufferLimit() const { return per_request_buffer_limit_; }

  RouteSpecificFilterConfigs perFilterConfigs(absl::string_view) const override;
  const envoy::config::core::v3::Metadata& metadata() const override;
  const Envoy::Config::TypedMetadata& typedMetadata() const override;
  const VirtualCluster* virtualCluster(const Http::HeaderMap& headers) const override {
    return virtualClusterFromEntries(headers);
  }
  const Stats::ScopeSharedPtr& statsScope() const { return stats_scope_; }

private:
  CommonVirtualHostImpl(const envoy::config::route::v3::VirtualHost& virtual_host,
                        const CommonConfigSharedPtr& global_route_config,
                        Server::Configuration::ServerFactoryContext& factory_context,
                        Stats::ScopeSharedPtr scope, ProtobufMessage::ValidationVisitor& validator,
                        Init::Manager& init_manager, RouteConfigBuildContext& build_context,
                        absl::Status& creation_status);
  struct StatNameProvider {
    StatNameProvider(absl::string_view name, Stats::SymbolTable& symbol_table)
        : stat_name_storage_(name, symbol_table) {}
    Stats::StatNameManagedStorage stat_name_storage_;
  };

  struct VirtualClusterBase : public VirtualCluster {
  public:
    VirtualClusterBase(const std::optional<std::string>& name, Stats::StatName stat_name,
                       Stats::Scope& scope, const VirtualClusterStatNames& stat_names,
                       Stats::StatName vhost_stat_name)
        : name_(name), stat_name_(stat_name),
          stats_(createVclusterStats(scope, stat_names, vhost_stat_name, stat_name_)),
          code_stats_cache_(std::make_unique<Http::CodeStatsCache>(scope.getShared())) {}

    // Router::VirtualCluster
    // name_ and stat_name_ are two different representations for the same string, retained in
    // memory to avoid symbol-table locks that would be needed when converting on-the-fly.
    const std::optional<std::string>& name() const override { return name_; }
    Stats::StatName statName() const override { return stat_name_; }
    VirtualClusterStats& stats() const override { return stats_; }
    Http::CodeStatsCache& codeStatsCache() const override { return *code_stats_cache_; }

  private:
    // Creates the stats of one virtual cluster directly in the shared vhost scope, with the
    // virtual host and the virtual cluster attached as tags.
    static VirtualClusterStats createVclusterStats(Stats::Scope& scope,
                                                   const VirtualClusterStatNames& stat_names,
                                                   Stats::StatName vhost_stat_name,
                                                   Stats::StatName vcluster_stat_name);

    const std::optional<std::string> name_;
    const Stats::StatName stat_name_;
    mutable VirtualClusterStats stats_;
    // Held by pointer as the cache cannot be moved, and the virtual clusters are kept in a vector.
    std::unique_ptr<Http::CodeStatsCache> code_stats_cache_;
  };

  struct VirtualClusterEntry : public StatNameProvider, public VirtualClusterBase {
    VirtualClusterEntry(const envoy::config::route::v3::VirtualCluster& virtual_cluster,
                        Stats::Scope& scope, Server::Configuration::CommonFactoryContext& context,
                        const VirtualClusterStatNames& stat_names, Stats::StatName vhost_stat_name);
    std::vector<Http::HeaderUtility::HeaderDataPtr> headers_;
  };

  struct CatchAllVirtualCluster : public VirtualClusterBase {
    CatchAllVirtualCluster(Stats::Scope& scope, const VirtualClusterStatNames& stat_names,
                           Stats::StatName vhost_stat_name);
  };

  const std::string name_;
  const Stats::StatNameManagedStorage stat_name_storage_;
  // Owns the unprefixed scope that the virtual cluster and route stats are created in. A route
  // keeps its virtual host alive, and with it this scope, across config swaps.
  Stats::ScopeSharedPtr stats_scope_;
  std::vector<VirtualClusterEntry> virtual_clusters_;
  std::unique_ptr<const RateLimitPolicyImpl> rate_limit_policy_;
  std::vector<ShadowPolicyPtr> shadow_policies_;
  std::unique_ptr<const CorsPolicyImpl> cors_policy_;
  // Keep an copy of the shared pointer to the shared part of the route config. This is needed
  // to keep the shared part alive while the virtual host is alive.
  const CommonConfigSharedPtr global_route_config_;
  HeaderParserPtr request_headers_parser_;
  HeaderParserPtr response_headers_parser_;
  std::unique_ptr<PerFilterConfigs> per_filter_configs_;
  RetryPolicyConstSharedPtr retry_policy_;
  std::unique_ptr<envoy::config::route::v3::HedgePolicy> hedge_policy_;
  std::unique_ptr<const CatchAllVirtualCluster> virtual_cluster_catch_all_;
  RouteMetadataPackPtr metadata_;
  const std::optional<uint32_t> per_request_buffer_limit_;
  const std::optional<uint64_t> request_body_buffer_limit_;
  // Keep small members (bools and enums) at the end of class, to reduce alignment overhead.
  const bool include_attempt_count_in_request_ : 1;
  const bool include_attempt_count_in_response_ : 1;
  const bool include_is_timeout_retry_header_ : 1;
};

/**
 * The outcome of route matching within a single virtual host: the resolved route and whether the
 * route specifier chains already ran on it. The chains of all three levels run on a route entry
 * as soon as it matched.
 *
 * `route` may be nullptr while `specifiers_applied` is true: the specifiers accepted the match and
 * dropped the route, which leaves the request with no route for good.
 */
struct VirtualHostMatchResult {
  RouteConstSharedPtr route;
  bool specifiers_applied{false};
};

/**
 * Virtual host that holds a collection of routes.
 */
class VirtualHostImpl : Logger::Loggable<Logger::Id::router> {
public:
  VirtualHostImpl(const envoy::config::route::v3::VirtualHost& virtual_host,
                  const CommonConfigSharedPtr& global_route_config,
                  Server::Configuration::ServerFactoryContext& factory_context,
                  Stats::ScopeSharedPtr scope, ProtobufMessage::ValidationVisitor& validator,
                  Init::Manager& init_manager, bool validate_clusters,
                  RouteConfigBuildContext& build_context, absl::Status& creation_status);

  VirtualHostMatchResult getRouteFromEntries(const RouteCallback& cb,
                                             const Http::RequestHeaderMap& headers,
                                             const StreamInfo::StreamInfo& stream_info,
                                             uint64_t random_value) const;

  VirtualHostMatchResult
  getRouteFromRoutes(const RouteCallback& cb, const RouteMatchContext& route_match_context,
                     const StreamInfo::StreamInfo& stream_info, uint64_t random_value,
                     absl::Span<const RouteEntryImplBaseConstSharedPtr> routes) const;

  VirtualHostConstSharedPtr virtualHost() const { return shared_virtual_host_; }
  RouteSpecifierSpan routeSpecifiers() const { return route_specifiers_; }

private:
  enum class SslRequirements : uint8_t { None, ExternalOnly, All };

  CommonVirtualHostSharedPtr shared_virtual_host_;
  // Created after the shared virtual host so that the specifiers can build routes in it.
  RouteSpecifierList route_specifiers_;

  std::shared_ptr<const SslRedirectRoute> ssl_redirect_route_;
  SslRequirements ssl_requirements_;

  absl::InlinedVector<RouteEntryImplBaseConstSharedPtr, 2> routes_;
  Matcher::MatchTreeSharedPtr<Http::HttpMatchingData> matcher_;
};

using VirtualHostImplSharedPtr = std::shared_ptr<VirtualHostImpl>;
using HeaderMutationsPtr = std::unique_ptr<Http::HeaderMutations>;

/**
 * Implementation of ShadowPolicy that reads from the proto route config.
 */
class ShadowPolicyImpl : public ShadowPolicy {
public:
  using RequestMirrorPolicy = envoy::config::route::v3::RouteAction::RequestMirrorPolicy;

  static absl::StatusOr<std::shared_ptr<ShadowPolicyImpl>>
  create(const RequestMirrorPolicy& config,
         Server::Configuration::CommonFactoryContext& factory_context);

  // Router::ShadowPolicy
  const std::string& cluster() const override { return cluster_; }
  const Http::LowerCaseString& clusterHeader() const override { return cluster_header_; }
  const std::string& runtimeKey() const override { return runtime_key_; }
  const envoy::type::v3::FractionalPercent& defaultValue() const override { return default_value_; }
  std::optional<bool> traceSampled() const override { return trace_sampled_; }
  bool disableShadowHostSuffixAppend() const override {
    return disable_shadow_host_suffix_append_ || !host_rewrite_literal_.empty();
  }
  const Http::HeaderEvaluator& headerEvaluator() const override;
  absl::string_view hostRewriteLiteral() const override { return host_rewrite_literal_; }
  const ShadowPolicyStatsSharedPtr& stats() const override { return stats_; }
  const RetryPolicyConstSharedPtr& retryPolicy() const override { return retry_policy_; }
  std::optional<std::chrono::milliseconds> timeout() const override { return timeout_; }

private:
  struct ShadowPolicyStatsHolder {
    explicit ShadowPolicyStatsHolder(Stats::ScopeSharedPtr scope);

    const Stats::ScopeSharedPtr scope_;
    const ShadowPolicyStats stats_;
  };

  explicit ShadowPolicyImpl(const RequestMirrorPolicy& config,
                            Server::Configuration::CommonFactoryContext& factory_context,
                            absl::Status& creation_status);

  const std::string cluster_;
  const Http::LowerCaseString cluster_header_;
  std::string runtime_key_;
  envoy::type::v3::FractionalPercent default_value_;
  std::optional<bool> trace_sampled_;
  const bool disable_shadow_host_suffix_append_;
  const std::string host_rewrite_literal_;
  HeaderMutationsPtr request_headers_mutations_;
  ShadowPolicyStatsSharedPtr stats_;
  RetryPolicyConstSharedPtr retry_policy_;
  std::optional<std::chrono::milliseconds> timeout_;
};

/**
 * Implementation of HedgePolicy that reads from the proto route or virtual host config.
 */
class HedgePolicyImpl : public HedgePolicy {

public:
  explicit HedgePolicyImpl(const envoy::config::route::v3::HedgePolicy& hedge_policy);
  HedgePolicyImpl();

  // Router::HedgePolicy
  uint32_t initialRequests() const override { return initial_requests_; }
  const envoy::type::v3::FractionalPercent& additionalRequestChance() const override {
    return additional_request_chance_;
  }
  bool hedgeOnPerTryTimeout() const override { return hedge_on_per_try_timeout_; }

private:
  const envoy::type::v3::FractionalPercent additional_request_chance_;
  // Keep small members (bools and enums) at the end of class, to reduce alignment overhead.
  const uint32_t initial_requests_;
  const bool hedge_on_per_try_timeout_;
};
using DefaultHedgePolicy = ConstSingleton<HedgePolicyImpl>;

/**
 * Implementation of Decorator that reads from the proto route decorator.
 */
class DecoratorImpl : public Decorator {
public:
  explicit DecoratorImpl(const envoy::config::route::v3::Decorator& decorator);

  // Decorator::apply
  void apply(Tracing::Span& span) const override;

  // Decorator::getOperation
  const std::string& getOperation() const override;

  // Decorator::getOperation
  bool propagate() const override;

private:
  const std::string operation_;
  const bool propagate_;
};

/**
 * Implementation of RouteTracing that reads from the proto route tracing.
 */
class RouteTracingImpl : public RouteTracing {
public:
  explicit RouteTracingImpl(const envoy::config::route::v3::Tracing& tracing);

  // Builds a RouteTracingImpl, returning an error instead of throwing when an operation formatter
  // is invalid, so a caller that must not throw can validate the configuration.
  static absl::StatusOr<std::unique_ptr<RouteTracingImpl>>
  create(const envoy::config::route::v3::Tracing& tracing);

  // RouteTracing
  const envoy::type::v3::FractionalPercent& getClientSampling() const override;
  const envoy::type::v3::FractionalPercent& getRandomSampling() const override;
  const envoy::type::v3::FractionalPercent& getOverallSampling() const override;
  const Tracing::CustomTagMap& getCustomTags() const override;
  OptRef<const Formatter::Formatter> operation() const override {
    return makeOptRefFromPtr(operation_.get());
  }
  OptRef<const Formatter::Formatter> upstreamOperation() const override {
    return makeOptRefFromPtr(upstream_operation_.get());
  }

private:
  envoy::type::v3::FractionalPercent client_sampling_;
  envoy::type::v3::FractionalPercent random_sampling_;
  envoy::type::v3::FractionalPercent overall_sampling_;
  Tracing::CustomTagMap custom_tags_;
  Formatter::FormatterPtr operation_;
  Formatter::FormatterPtr upstream_operation_;
};

/**
 * Implementation of InternalRedirectPolicy that reads from the proto
 * InternalRedirectPolicy of the RouteAction.
 */
class InternalRedirectPolicyImpl : public InternalRedirectPolicy {
public:
  static absl::StatusOr<std::unique_ptr<InternalRedirectPolicyImpl>>
  create(const envoy::config::route::v3::InternalRedirectPolicy& policy_config,
         ProtobufMessage::ValidationVisitor& validator, absl::string_view current_route_name);
  // Constructor that enables internal redirect with policy_config controlling the configurable
  // behaviors.
  // Default constructor that disables internal redirect.
  InternalRedirectPolicyImpl() = default;

  bool enabled() const override { return enabled_; }

  bool shouldRedirectForResponseCode(const Http::Code& response_code) const override {
    return redirect_response_codes_.contains(response_code);
  }

  std::vector<InternalRedirectPredicateSharedPtr> predicates() const override;
  const std::vector<Http::LowerCaseString>& responseHeadersToCopy() const override;

  uint32_t maxInternalRedirects() const override { return max_internal_redirects_; }

  bool isCrossSchemeRedirectAllowed() const override { return allow_cross_scheme_redirect_; }

private:
  InternalRedirectPolicyImpl(const envoy::config::route::v3::InternalRedirectPolicy& policy_config,
                             ProtobufMessage::ValidationVisitor& validator,
                             absl::string_view current_route_name, absl::Status& creation_status);
  absl::flat_hash_set<Http::Code> buildRedirectResponseCodes(
      const envoy::config::route::v3::InternalRedirectPolicy& policy_config) const;

  const std::string current_route_name_;
  const absl::flat_hash_set<Http::Code> redirect_response_codes_;
  std::vector<std::pair<InternalRedirectPredicateFactory*, ProtobufTypes::MessagePtr>>
      predicate_factories_;
  // Vector of header names (as a lower case string to simplify use
  // later on), to copy from the response that triggers the redirect
  // into the following request.
  std::vector<Http::LowerCaseString> response_headers_to_copy_;
  // Keep small members (bools and enums) at the end of class, to reduce alignment overhead.
  const uint32_t max_internal_redirects_{1};
  const bool enabled_{false};
  const bool allow_cross_scheme_redirect_{false};
};
using DefaultInternalRedirectPolicy = ConstSingleton<InternalRedirectPolicyImpl>;

/**
 * Base implementation for all route entries.q
 */
class RouteEntryImplBase : public RouteEntryAndRoute,
                           public Matchable,
                           public DirectResponseEntry,
                           public PathMatchCriterion,
                           public Matcher::ActionBase<envoy::config::route::v3::Route>,
                           public std::enable_shared_from_this<RouteEntryImplBase>,
                           Logger::Loggable<Logger::Id::router> {
protected:
  /**
   * @throw EnvoyException or sets creation_status if the route configuration contains any errors
   */
  RouteEntryImplBase(const CommonVirtualHostSharedPtr& vhost,
                     const envoy::config::route::v3::Route& route,
                     Server::Configuration::ServerFactoryContext& factory_context,
                     ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager,
                     RouteConfigBuildContext& build_context, absl::Status& creation_status);

public:
  bool isDirectResponse() const { return direct_response_code_.has_value(); }

  bool isRedirect() const;

  bool matchRoute(const RouteMatchContext& route_match_context,
                  const StreamInfo::StreamInfo& stream_info, uint64_t random_value) const;
  absl::Status validateClusters(const Upstream::ClusterManager& cluster_manager) const;
  RouteSpecifierSpan routeSpecifiers() const {
    return action_fields_ != nullptr ? RouteSpecifierSpan(action_fields_->route_specifiers_)
                                     : RouteSpecifierSpan{};
  }
  // Resolves the route of a request that matched this entry, which is the entry itself unless a
  // cluster specifier plugin is configured.
  RouteConstSharedPtr clusterEntry(const Http::RequestHeaderMap& headers,
                                   const StreamInfo::StreamInfo& stream_info,
                                   uint64_t random_value) const;

  // Router::RouteEntry
  const std::string& clusterName() const override;
  void refreshRouteCluster(const Http::RequestHeaderMap&,
                           const StreamInfo::StreamInfo&) const override {}
  const RouteStatsContextOptRef routeStatsContext() const override {
    if (action_fields_ != nullptr && action_fields_->route_stats_context_ != nullptr) {
      return *action_fields_->route_stats_context_;
    }
    return RouteStatsContextOptRef();
  }
  Http::Code clusterNotFoundResponseCode() const override {
    return cluster_not_found_response_code_;
  }
  const CorsPolicy* corsPolicy() const override {
    return action_fields_ != nullptr ? action_fields_->cors_policy_.get() : nullptr;
  }
  const HeaderParser& requestHeaderParser() const {
    if (action_fields_ != nullptr && action_fields_->request_headers_parser_ != nullptr) {
      return *action_fields_->request_headers_parser_;
    }
    return HeaderParser::defaultParser();
  }
  const HeaderParser& responseHeaderParser() const {
    if (action_fields_ != nullptr && action_fields_->response_headers_parser_ != nullptr) {
      return *action_fields_->response_headers_parser_;
    }
    return HeaderParser::defaultParser();
  }
  void finalizeRequestHeaders(Http::RequestHeaderMap& headers, const Formatter::Context& context,
                              const StreamInfo::StreamInfo& stream_info,
                              bool keep_original_host_or_path) const override;

  Http::HeaderTransforms requestHeaderTransforms(const StreamInfo::StreamInfo& stream_info,
                                                 bool do_formatting = true) const override;
  void finalizeResponseHeaders(Http::ResponseHeaderMap& headers, const Formatter::Context& context,
                               const StreamInfo::StreamInfo& stream_info) const override;
  Http::HeaderTransforms responseHeaderTransforms(const StreamInfo::StreamInfo& stream_info,
                                                  bool do_formatting = true) const override;
  const Http::HashPolicy* hashPolicy() const override {
    return action_fields_ != nullptr ? action_fields_->hash_policy_.get() : nullptr;
  }

  const HedgePolicy& hedgePolicy() const override {
    if (action_fields_ != nullptr && action_fields_->hedge_policy_ != nullptr) {
      return *action_fields_->hedge_policy_;
    }
    return DefaultHedgePolicy::get();
  }

  const MetadataMatchCriteria* metadataMatchCriteria() const override {
    return action_fields_ != nullptr ? action_fields_->metadata_match_criteria_.get() : nullptr;
  }
  const TlsContextMatchCriteria* tlsContextMatchCriteria() const override {
    return match_fields_ != nullptr ? match_fields_->tls_context_match_criteria_.get() : nullptr;
  }
  Upstream::ResourcePriority priority() const override { return priority_; }
  const RateLimitPolicy& rateLimitPolicy() const override {
    if (action_fields_ != nullptr && action_fields_->rate_limit_policy_ != nullptr) {
      return *action_fields_->rate_limit_policy_;
    }
    return DefaultRateLimitPolicy::get();
  }
  const RetryPolicyConstSharedPtr& retryPolicy() const override {
    ASSERT(retry_policy_ != nullptr);
    return retry_policy_;
  }
  const InternalRedirectPolicy& internalRedirectPolicy() const override {
    if (action_fields_ != nullptr && action_fields_->internal_redirect_policy_ != nullptr) {
      return *action_fields_->internal_redirect_policy_;
    }
    return DefaultInternalRedirectPolicy::get();
  }

  const PathMatcherSharedPtr& pathMatcher() const override;
  const PathRewriterSharedPtr& pathRewriter() const override;

  uint64_t requestBodyBufferLimit() const override { return request_body_buffer_limit_; }
  const std::vector<ShadowPolicyPtr>& shadowPolicies() const override {
    if (action_fields_ != nullptr && !action_fields_->shadow_policies_.empty()) {
      return action_fields_->shadow_policies_;
    }
    return vhost_->shadowPolicies();
  }
  std::chrono::milliseconds timeout() const override { return timeout_; }
  bool usingNewTimeouts() const override { return using_new_timeouts_; }

  // `OptionalTimeouts` manages rarely set `optional` timeout values. `idle_timeout_` is stored
  // inline on RouteEntryImplBase since it is commonly configured.
  enum class OptionalTimeoutNames {
    MaxStreamDuration = 0,
    GrpcTimeoutHeaderMax,
    GrpcTimeoutHeaderOffset,
    MaxGrpcTimeout,
    GrpcTimeoutOffset,
    FlushTimeout,
  };
  using OptionalTimeouts = PackedStruct<std::chrono::milliseconds, 6, OptionalTimeoutNames>;

  std::optional<std::chrono::milliseconds> idleTimeout() const override {
    if (has_idle_timeout_) {
      return idle_timeout_;
    }
    return std::nullopt;
  }
  std::optional<std::chrono::milliseconds> flushTimeout() const override {
    return getOptionalTimeout<OptionalTimeoutNames::FlushTimeout>();
  }
  std::optional<std::chrono::milliseconds> maxStreamDuration() const override {
    return getOptionalTimeout<OptionalTimeoutNames::MaxStreamDuration>();
  }
  std::optional<std::chrono::milliseconds> grpcTimeoutHeaderMax() const override {
    return getOptionalTimeout<OptionalTimeoutNames::GrpcTimeoutHeaderMax>();
  }
  std::optional<std::chrono::milliseconds> grpcTimeoutHeaderOffset() const override {
    return getOptionalTimeout<OptionalTimeoutNames::GrpcTimeoutHeaderOffset>();
  }
  std::optional<std::chrono::milliseconds> maxGrpcTimeout() const override {
    return getOptionalTimeout<OptionalTimeoutNames::MaxGrpcTimeout>();
  }
  std::optional<std::chrono::milliseconds> grpcTimeoutOffset() const override {
    return getOptionalTimeout<OptionalTimeoutNames::GrpcTimeoutOffset>();
  }

  const VirtualHost& virtualHost() const override { return *vhost_; }
  VirtualHostConstSharedPtr virtualHostSharedPtr() const override { return vhost_; }
  bool autoHostRewrite() const override { return auto_host_rewrite_; }
  bool appendXfh() const override { return append_xfh_; }
  const std::multimap<std::string, std::string>& opaqueConfig() const override;
  bool includeVirtualHostRateLimits() const override { return include_vh_rate_limits_; }
  const envoy::config::core::v3::Metadata& metadata() const override;
  const Envoy::Config::TypedMetadata& typedMetadata() const override;
  const PathMatchCriterion& pathMatchCriterion() const override { return *this; }
  bool includeAttemptCountInRequest() const override {
    return vhost_->includeAttemptCountInRequest();
  }
  bool includeAttemptCountInResponse() const override {
    return vhost_->includeAttemptCountInResponse();
  }
  const ConnectConfigOptRef connectConfig() const override {
    if (action_fields_ != nullptr && action_fields_->connect_config_ != nullptr) {
      return *action_fields_->connect_config_;
    }
    return std::nullopt;
  }
  const UpgradeMap& upgradeMap() const override;
  const EarlyDataPolicy& earlyDataPolicy() const override;

  // Router::DirectResponseEntry
  std::string newUri(const Http::RequestHeaderMap& headers,
                     const StreamInfo::StreamInfo& stream_info) const override;
  void rewritePathHeader(Http::RequestHeaderMap&, bool) const override {}
  Http::Code responseCode() const override { return direct_response_code_.value(); }
  absl::string_view formatBody(const Http::RequestHeaderMap& request_headers,
                               const Http::ResponseHeaderMap& response_headers,
                               const StreamInfo::StreamInfo& stream_info,
                               std::string& body_out) const override;
  absl::string_view responseContentType() const override {
    return action_fields_ != nullptr
               ? absl::string_view(action_fields_->direct_response_content_type_)
               : EMPTY_STRING;
  }

  // Router::Route
  const DirectResponseEntry* directResponseEntry() const override;
  const RouteEntry* routeEntry() const override;
  const Decorator* decorator() const override {
    return action_fields_ != nullptr ? action_fields_->decorator_.get() : nullptr;
  }
  const RouteTracing* tracingConfig() const override {
    return action_fields_ != nullptr ? action_fields_->route_tracing_.get() : nullptr;
  }
  std::optional<bool> filterDisabled(absl::string_view config_name) const override;
  const RouteSpecificFilterConfig*
  mostSpecificPerFilterConfig(absl::string_view name) const override {
    auto* config = per_filter_configs_ != nullptr ? per_filter_configs_->get(name) : nullptr;
    return config ? config : vhost_->mostSpecificPerFilterConfig(name);
  }
  RouteSpecificFilterConfigs perFilterConfigs(absl::string_view) const override;
  const std::string& routeName() const override { return route_name_; }

  // Sanitizes the |path| before passing it to PathMatcher, if configured, this method makes the
  // path matching to ignore the path-parameters.
  std::string sanitizePathBeforePathMatching(const absl::string_view path) const;

protected:
  bool case_sensitive() const { return case_sensitive_; }

  // Common logic for rewritePathHeader() of DirectResponseEntry.
  void finalizePathHeaderForRedirect(Http::RequestHeaderMap& headers,
                                     absl::string_view matched_path, bool keep_old_path) const;

  void finalizePathHeader(Http::RequestHeaderMap& headers, const Formatter::Context& context,
                          const StreamInfo::StreamInfo& stream_info, bool keep_old_host) const;
  void finalizeHostHeader(Http::RequestHeaderMap& headers, const Formatter::Context& context,
                          const StreamInfo::StreamInfo& stream_info, bool keep_old_host) const;

  std::string currentUrlPathAfterRewriteWithMatchedPath(const Http::RequestHeaderMap& headers,
                                                        const Formatter::Context& context,
                                                        const StreamInfo::StreamInfo& stream_info,
                                                        absl::string_view matched_path) const;

private:
  struct RuntimeData {
    std::string fractional_runtime_key_;
    envoy::type::v3::FractionalPercent fractional_runtime_default_;
  };

  // Lazily allocated when a route configures match criteria beyond basic path/gRPC matching.
  struct MatchFields {
    PathMatcherSharedPtr path_matcher_;
    std::unique_ptr<const RuntimeData> runtime_;
    std::vector<Http::HeaderUtility::HeaderDataPtr> config_headers_;
    std::vector<ConfigUtility::QueryParameterMatcherPtr> config_query_parameters_;
    std::vector<ConfigUtility::CookieMatcherPtr> config_cookies_;
    TlsContextMatchCriteriaConstPtr tls_context_match_criteria_;
    std::vector<Envoy::Matchers::MetadataMatcher> dynamic_metadata_;
    std::vector<Envoy::Matchers::FilterStateMatcher> filter_state_;
  };

  // Lazily allocated when a route configures any path or host rewrite.
  struct RewriteFields {
    std::string prefix_rewrite_;
    Regex::CompiledMatcherPtr regex_rewrite_;
    std::string regex_rewrite_substitution_;
    PathRewriterSharedPtr path_rewriter_;
    Formatter::FormatterPtr path_rewrite_formatter_;
    std::string host_rewrite_;
    Http::LowerCaseString host_rewrite_header_{""};
    Regex::CompiledMatcherPtr host_rewrite_path_regex_;
    std::string host_rewrite_path_regex_substitution_;
    Formatter::FormatterPtr host_rewrite_formatter_;
  };

  // Lazily allocated when a route configures cold action, policy, redirect/direct-response,
  // metadata, header-parser, or specifier fields.
  struct ActionFields {
    std::unique_ptr<const CorsPolicyImpl> cors_policy_;
    RouteStatsContextPtr route_stats_context_;
    ClusterSpecifierPluginSharedPtr cluster_specifier_plugin_;
    OptionalTimeouts optional_timeouts_;
    std::unique_ptr<::Envoy::Http::Utility::RedirectConfig> redirect_config_;
    std::unique_ptr<const HedgePolicyImpl> hedge_policy_;
    std::unique_ptr<const InternalRedirectPolicyImpl> internal_redirect_policy_;
    std::unique_ptr<const RateLimitPolicyImpl> rate_limit_policy_;
    std::vector<ShadowPolicyPtr> shadow_policies_;
    UpgradeMap upgrade_map_;
    std::unique_ptr<ConnectConfig> connect_config_;
    std::unique_ptr<const Http::HashPolicyImpl> hash_policy_;
    MetadataMatchCriteriaConstPtr metadata_match_criteria_;
    HeaderParserPtr request_headers_parser_;
    HeaderParserPtr response_headers_parser_;
    RouteMetadataPackPtr metadata_;
    // TODO(danielhochman): refactor multimap into unordered_map since JSON is unordered map.
    std::multimap<std::string, std::string> opaque_config_;
    DecoratorConstPtr decorator_;
    RouteTracingConstPtr route_tracing_;
    Envoy::Config::DataSource::DataSourceProviderPtr<std::string> direct_response_body_provider_;
    Formatter::FormatterPtr direct_response_body_formatter_;
    std::string direct_response_content_type_;
    RouteSpecifierList route_specifiers_;
  };

  MatchFields& ensureMatchFields() {
    if (match_fields_ == nullptr) {
      match_fields_ = std::make_unique<MatchFields>();
    }
    return *match_fields_;
  }
  RewriteFields& ensureRewriteFields() {
    if (rewrite_fields_ == nullptr) {
      rewrite_fields_ = std::make_unique<RewriteFields>();
    }
    return *rewrite_fields_;
  }
  ActionFields& ensureActionFields() {
    if (action_fields_ == nullptr) {
      action_fields_ = std::make_unique<ActionFields>();
    }
    return *action_fields_;
  }

  /**
   * Returns an array of request header parsers which applied or will apply header transformations
   * to the request in this route.
   * @param specificity_ascend specifies whether the returned parsers will be sorted from least
   *        specific to most specific (global connection manager level header parser, virtual host
   *        level header parser and finally route-level parser.) or the reverse.
   * @return an array of request header parsers.
   */
  std::array<const HeaderParser*, 3> getRequestHeaderParsers(bool specificity_ascend) const;

  /**
   * Returns an array of response header parsers which applied or will apply header transformations
   * to the response in this route.
   * @param specificity_ascend specifies whether the returned parsers will be sorted from least
   *        specific to most specific (global connection manager level header parser, virtual host
   *        level header parser and finally route-level parser.) or the reverse.
   * @return an array of request header parsers.
   */
  std::array<const HeaderParser*, 3> getResponseHeaderParsers(bool specificity_ascend) const;

  std::unique_ptr<const RuntimeData>
  loadRuntimeData(const envoy::config::route::v3::RouteMatch& route);

  static std::multimap<std::string, std::string>
  parseOpaqueConfig(const envoy::config::route::v3::Route& route);

  static DecoratorConstPtr parseDecorator(const envoy::config::route::v3::Route& route);

  static RouteTracingConstPtr parseRouteTracing(const envoy::config::route::v3::Route& route);

  bool evaluateRuntimeMatch(const uint64_t random_value) const;

  bool evaluateTlsContextMatch(const StreamInfo::StreamInfo& stream_info) const;

  std::unique_ptr<HedgePolicyImpl>
  buildHedgePolicy(HedgePolicyConstOptRef vhost_hedge_policy,
                   const envoy::config::route::v3::RouteAction& route_config) const;

  absl::StatusOr<RetryPolicyConstSharedPtr>
  buildRetryPolicy(const RetryPolicyConstSharedPtr& vhost_retry_policy,
                   const envoy::config::route::v3::RouteAction& route_config,
                   ProtobufMessage::ValidationVisitor& validation_visitor,
                   Server::Configuration::CommonFactoryContext& factory_context,
                   RouteConfigBuildContext& build_context) const;

  absl::StatusOr<std::unique_ptr<InternalRedirectPolicyImpl>>
  buildInternalRedirectPolicy(const envoy::config::route::v3::RouteAction& route_config,
                              ProtobufMessage::ValidationVisitor& validator,
                              absl::string_view current_route_name) const;

  std::optional<OptionalTimeouts>
  buildOptionalTimeouts(const envoy::config::route::v3::RouteAction& route) const;
  template <OptionalTimeoutNames timeout_name>
  std::optional<std::chrono::milliseconds> getOptionalTimeout() const {
    if (action_fields_ == nullptr) {
      return std::nullopt;
    }
    const auto timeout = action_fields_->optional_timeouts_.get<timeout_name>();
    if (timeout.has_value()) {
      return *timeout;
    }
    return std::nullopt;
  }

  absl::StatusOr<PathMatcherSharedPtr>
  buildPathMatcher(const envoy::config::route::v3::Route& route,
                   ProtobufMessage::ValidationVisitor& validator) const;

  absl::StatusOr<PathRewriterSharedPtr>
  buildPathRewriter(const envoy::config::route::v3::Route& route,
                    ProtobufMessage::ValidationVisitor& validator) const;

  // Default timeout is 15s if nothing is specified in the route config.
  static const uint64_t DEFAULT_ROUTE_TIMEOUT_MS = 15000;

  // Keep a copy of the shared pointer to the shared part of the virtual host. This is needed
  // to keep the shared part alive while the route is alive.
  const CommonVirtualHostSharedPtr vhost_;
  // Stored in `vhost_->globalRouteConfig()` (or EMPTY_STRING when unset).
  const std::string& cluster_name_;
  const std::string route_name_;
  RetryPolicyConstSharedPtr retry_policy_;
  const std::chrono::milliseconds timeout_;
  const std::chrono::milliseconds idle_timeout_;
  std::unique_ptr<PerFilterConfigs> per_filter_configs_;
  EarlyDataPolicyPtr early_data_policy_;
  std::unique_ptr<MatchFields> match_fields_;
  std::unique_ptr<RewriteFields> rewrite_fields_;
  std::unique_ptr<ActionFields> action_fields_;

  const uint64_t request_body_buffer_limit_{std::numeric_limits<uint64_t>::max()};
  const std::optional<Http::Code> direct_response_code_;
  // Keep small members (bools and enums) at the end of class, to reduce alignment overhead.
  const Http::Code cluster_not_found_response_code_;
  const Upstream::ResourcePriority priority_;
  const bool auto_host_rewrite_ : 1;
  const bool append_xfh_ : 1;
  const bool using_new_timeouts_ : 1;
  const bool match_grpc_ : 1;
  const bool case_sensitive_ : 1;
  bool include_vh_rate_limits_ : 1;
  const bool has_idle_timeout_ : 1;
};

/**
 * Route entry implementation for uri template match based routing.
 */
class UriTemplateMatcherRouteEntryImpl : public RouteEntryImplBase {
public:
  // Router::PathMatchCriterion
  const std::string& matcher() const override { return uri_template_; }
  PathMatchType matchType() const override { return PathMatchType::Template; }

  // Router::Matchable
  bool matches(const RouteMatchContext& route_match_context,
               const StreamInfo::StreamInfo& stream_info, uint64_t random_value) const override;

  // Router::DirectResponseEntry
  void rewritePathHeader(Http::RequestHeaderMap& headers,
                         bool insert_envoy_original_path) const override;

  // Router::RouteEntry
  std::string currentUrlPathAfterRewrite(const Http::RequestHeaderMap& headers,
                                         const Formatter::Context& context,
                                         const StreamInfo::StreamInfo& stream_info) const override;

  friend class RouteCreator;

  UriTemplateMatcherRouteEntryImpl(const CommonVirtualHostSharedPtr& vhost,
                                   const envoy::config::route::v3::Route& route,
                                   Server::Configuration::ServerFactoryContext& factory_context,
                                   ProtobufMessage::ValidationVisitor& validator,
                                   Init::Manager& init_manager,
                                   RouteConfigBuildContext& build_context,
                                   absl::Status& creation_status);

private:
  const std::string uri_template_;
};

/**
 * Route entry implementation for prefix path match routing.
 */
class PrefixRouteEntryImpl : public RouteEntryImplBase {
public:
  // Router::PathMatchCriterion
  const std::string& matcher() const override { return prefix_; }
  PathMatchType matchType() const override { return PathMatchType::Prefix; }

  // Router::Matchable
  bool matches(const RouteMatchContext& route_match_context,
               const StreamInfo::StreamInfo& stream_info, uint64_t random_value) const override;

  // Router::DirectResponseEntry
  void rewritePathHeader(Http::RequestHeaderMap& headers,
                         bool insert_envoy_original_path) const override;

  // Router::RouteEntry
  std::string currentUrlPathAfterRewrite(const Http::RequestHeaderMap& headers,
                                         const Formatter::Context& context,
                                         const StreamInfo::StreamInfo& stream_info) const override;

  friend class RouteCreator;

  PrefixRouteEntryImpl(const CommonVirtualHostSharedPtr& vhost,
                       const envoy::config::route::v3::Route& route,
                       Server::Configuration::ServerFactoryContext& factory_context,
                       ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager,
                       RouteConfigBuildContext& build_context, absl::Status& creation_status);

private:
  const std::string prefix_;
};

/**
 * Route entry implementation for exact path match routing.
 */
class PathRouteEntryImpl : public RouteEntryImplBase {
public:
  // Router::PathMatchCriterion
  const std::string& matcher() const override { return path_; }
  PathMatchType matchType() const override { return PathMatchType::Exact; }

  // Router::Matchable
  bool matches(const RouteMatchContext& route_match_context,
               const StreamInfo::StreamInfo& stream_info, uint64_t random_value) const override;

  // Router::DirectResponseEntry
  void rewritePathHeader(Http::RequestHeaderMap& headers,
                         bool insert_envoy_original_path) const override;

  // Router::RouteEntry
  std::string currentUrlPathAfterRewrite(const Http::RequestHeaderMap& headers,
                                         const Formatter::Context& context,
                                         const StreamInfo::StreamInfo& stream_info) const override;

  friend class RouteCreator;

  PathRouteEntryImpl(const CommonVirtualHostSharedPtr& vhost,
                     const envoy::config::route::v3::Route& route,
                     Server::Configuration::ServerFactoryContext& factory_context,
                     ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager,
                     RouteConfigBuildContext& build_context, absl::Status& creation_status);

private:
  const std::string path_;
};

/**
 * Route entry implementation for regular expression match routing.
 */
class RegexRouteEntryImpl : public RouteEntryImplBase {
public:
  // Router::PathMatchCriterion
  const std::string& matcher() const override { return path_matcher_->stringRepresentation(); }
  PathMatchType matchType() const override { return PathMatchType::Regex; }

  // Router::Matchable
  bool matches(const RouteMatchContext& route_match_context,
               const StreamInfo::StreamInfo& stream_info, uint64_t random_value) const override;

  // Router::DirectResponseEntry
  void rewritePathHeader(Http::RequestHeaderMap& headers,
                         bool insert_envoy_original_path) const override;

  // Router::RouteEntry
  std::string currentUrlPathAfterRewrite(const Http::RequestHeaderMap& headers,
                                         const Formatter::Context& context,
                                         const StreamInfo::StreamInfo& stream_info) const override;

  friend class RouteCreator;

  RegexRouteEntryImpl(const CommonVirtualHostSharedPtr& vhost,
                      const envoy::config::route::v3::Route& route,
                      Server::Configuration::ServerFactoryContext& factory_context,
                      ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager,
                      RouteConfigBuildContext& build_context, absl::Status& creation_status);

private:
  const Matchers::PathMatcherConstSharedPtr path_matcher_;
};

/**
 * Route entry implementation for CONNECT requests.
 */
class ConnectRouteEntryImpl : public RouteEntryImplBase {
public:
  // Router::PathMatchCriterion
  const std::string& matcher() const override { return EMPTY_STRING; }
  PathMatchType matchType() const override { return PathMatchType::None; }

  // Router::Matchable
  bool matches(const RouteMatchContext& route_match_context,
               const StreamInfo::StreamInfo& stream_info, uint64_t random_value) const override;

  // Router::DirectResponseEntry
  void rewritePathHeader(Http::RequestHeaderMap&, bool) const override;

  // Router::RouteEntry
  std::string currentUrlPathAfterRewrite(const Http::RequestHeaderMap& headers,
                                         const Formatter::Context& context,
                                         const StreamInfo::StreamInfo& stream_info) const override;

  bool supportsPathlessHeaders() const override { return true; }

  friend class RouteCreator;

  ConnectRouteEntryImpl(const CommonVirtualHostSharedPtr& vhost,
                        const envoy::config::route::v3::Route& route,
                        Server::Configuration::ServerFactoryContext& factory_context,
                        ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager,
                        RouteConfigBuildContext& build_context, absl::Status& creation_status);
};

/**
 * Route entry implementation for path separated prefix match routing.
 */
class PathSeparatedPrefixRouteEntryImpl : public RouteEntryImplBase {
public:
  // Router::PathMatchCriterion
  const std::string& matcher() const override { return path_separated_prefix_; }
  PathMatchType matchType() const override { return PathMatchType::PathSeparatedPrefix; }

  // Router::Matchable
  bool matches(const RouteMatchContext& route_match_context,
               const StreamInfo::StreamInfo& stream_info, uint64_t random_value) const override;

  // Router::DirectResponseEntry
  void rewritePathHeader(Http::RequestHeaderMap& headers,
                         bool insert_envoy_original_path) const override;

  // Router::RouteEntry
  std::string currentUrlPathAfterRewrite(const Http::RequestHeaderMap& headers,
                                         const Formatter::Context& context,
                                         const StreamInfo::StreamInfo& stream_info) const override;

  friend class RouteCreator;

  PathSeparatedPrefixRouteEntryImpl(const CommonVirtualHostSharedPtr& vhost,
                                    const envoy::config::route::v3::Route& route,
                                    Server::Configuration::ServerFactoryContext& factory_context,
                                    ProtobufMessage::ValidationVisitor& validator,
                                    Init::Manager& init_manager,
                                    RouteConfigBuildContext& build_context,
                                    absl::Status& creation_status);

private:
  const std::string path_separated_prefix_;
};

// Contextual information used to construct the route actions for a match tree.
struct RouteActionContext {
  const CommonVirtualHostSharedPtr& vhost;
  Server::Configuration::ServerFactoryContext& factory_context;
  // Init manager that the routes created by the match tree should use to warm up their resources.
  // This is only valid while the route configuration is being constructed and must never be stored.
  Init::Manager& init_manager;
  // Transient build-time context for cluster name storage and retry policy deduplication.
  // Only valid while the route configuration is being constructed and must never be stored.
  RouteConfigBuildContext& build_context;
};

// Action used with the matching tree to specify route to use for an incoming stream.
class RouteMatchAction : public Matcher::ActionBase<envoy::config::route::v3::Route> {
public:
  explicit RouteMatchAction(RouteEntryImplBaseConstSharedPtr route) : route_(std::move(route)) {}

  RouteEntryImplBaseConstSharedPtr route() const { return route_; }

private:
  const RouteEntryImplBaseConstSharedPtr route_;
};

// Registered factory for RouteMatchAction.
class RouteMatchActionFactory : public Matcher::ActionFactory<RouteActionContext> {
public:
  Matcher::ActionConstSharedPtr
  createAction(const Protobuf::Message& config, RouteActionContext& context,
               ProtobufMessage::ValidationVisitor& validation_visitor) override;
  std::string name() const override { return "route"; }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<envoy::config::route::v3::Route>();
  }
};

DECLARE_FACTORY(RouteMatchActionFactory);

// Similar to RouteMatchAction, but accepts v3::RouteList instead of v3::Route.
class RouteListMatchAction : public Matcher::ActionBase<envoy::config::route::v3::RouteList> {
public:
  explicit RouteListMatchAction(std::vector<RouteEntryImplBaseConstSharedPtr> routes)
      : routes_(std::move(routes)) {}

  const std::vector<RouteEntryImplBaseConstSharedPtr>& routes() const { return routes_; }

private:
  const std::vector<RouteEntryImplBaseConstSharedPtr> routes_;
};

// Registered factory for RouteListMatchAction.
class RouteListMatchActionFactory : public Matcher::ActionFactory<RouteActionContext> {
public:
  Matcher::ActionConstSharedPtr
  createAction(const Protobuf::Message& config, RouteActionContext& context,
               ProtobufMessage::ValidationVisitor& validation_visitor) override;
  std::string name() const override { return "route_match_action"; }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<envoy::config::route::v3::RouteList>();
  }
};

DECLARE_FACTORY(RouteListMatchActionFactory);

/**
 * Wraps the route configuration which matches an incoming request headers to a backend cluster.
 * This is split out mainly to help with unit testing.
 */
class RouteMatcher {
public:
  static absl::StatusOr<std::unique_ptr<RouteMatcher>>
  create(const envoy::config::route::v3::RouteConfiguration& config,
         const CommonConfigSharedPtr& global_route_config,
         Server::Configuration::ServerFactoryContext& factory_context,
         ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager,
         bool validate_clusters);

  VirtualHostRoute route(const RouteCallback& cb, const Http::RequestHeaderMap& headers,
                         const StreamInfo::StreamInfo& stream_info, uint64_t random_value) const;

  const VirtualHostImpl* findVirtualHost(const Http::RequestHeaderMap& headers) const;
  const VirtualHostImpl* findVirtualHost(absl::string_view host) const;

private:
  RouteMatcher(const envoy::config::route::v3::RouteConfiguration& config,
               const CommonConfigSharedPtr& global_route_config,
               Server::Configuration::ServerFactoryContext& factory_context,
               ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager,
               bool validate_clusters, absl::Status& creation_status);

  using WildcardVirtualHosts =
      std::map<int64_t, absl::flat_hash_map<std::string, VirtualHostImplSharedPtr>, std::greater<>>;
  using SubstringFunction = std::function<absl::string_view(absl::string_view, int)>;
  const VirtualHostImpl* findWildcardVirtualHost(absl::string_view host,
                                                 const WildcardVirtualHosts& wildcard_virtual_hosts,
                                                 SubstringFunction substring_function) const;
  bool hasOnlyDefaultVirtualHost() const {
    return virtual_hosts_.empty() && wildcard_virtual_host_suffixes_.empty() &&
           wildcard_virtual_host_prefixes_.empty();
  }
  const VirtualHostImpl* findVirtualHostInternal(absl::string_view host) const;
  bool ignorePortInHostMatching() const { return ignore_port_in_host_matching_; }

  // Keeps the shared part of the route config alive and gives access to the route configuration
  // level extensions, which run even when no virtual host matches.
  const CommonConfigSharedPtr global_route_config_;
  // Unprefixed scope that only bounds the lifetime of the virtual cluster stats; see the
  // constructor.
  Stats::ScopeSharedPtr vhost_scope_;
  absl::flat_hash_map<std::string, VirtualHostImplSharedPtr> virtual_hosts_;
  // std::greater as a minor optimization to iterate from more to less specific
  //
  // A note on using an unordered_map versus a vector of (string, VirtualHostImplSharedPtr) pairs:
  //
  // Based on local benchmarks, each vector entry costs around 20ns for recall and (string)
  // comparison with a fixed cost of about 25ns. For unordered_map, the empty map costs about 65ns
  // and climbs to about 110ns once there are any entries.
  //
  // The break-even is 4 entries.
  WildcardVirtualHosts wildcard_virtual_host_suffixes_;
  WildcardVirtualHosts wildcard_virtual_host_prefixes_;

  VirtualHostImplSharedPtr default_virtual_host_;
  const bool ignore_port_in_host_matching_{false};
  const Http::LowerCaseString vhost_header_;
};

/**
 * Shared part of the route configuration implementation.
 */
class CommonConfigImpl : public CommonConfig {
public:
  static absl::StatusOr<std::shared_ptr<CommonConfigImpl>>
  create(const envoy::config::route::v3::RouteConfiguration& config,
         Server::Configuration::ServerFactoryContext& factory_context,
         ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager);

  const HeaderParser& requestHeaderParser() const {
    if (request_headers_parser_ != nullptr) {
      return *request_headers_parser_;
    }
    return HeaderParser::defaultParser();
  }
  const HeaderParser& responseHeaderParser() const {
    if (response_headers_parser_ != nullptr) {
      return *response_headers_parser_;
    }
    return HeaderParser::defaultParser();
  }

  const RouteSpecificFilterConfig* perFilterConfig(absl::string_view name) const {
    return per_filter_configs_ != nullptr ? per_filter_configs_->get(name) : nullptr;
  }
  std::optional<bool> filterDisabled(absl::string_view config_name) const {
    return per_filter_configs_ != nullptr ? per_filter_configs_->disabled(config_name)
                                          : std::nullopt;
  }
  RouteSpecifierSpan routeSpecifiers() const { return route_specifiers_; }
  Runtime::Loader& runtime() const { return loader_; }

  // Router::CommonConfig
  const std::vector<Http::LowerCaseString>& internalOnlyHeaders() const override {
    return internal_only_headers_;
  }
  const std::string& name() const override { return name_; }
  bool usesVhds() const override { return uses_vhds_; }
  bool mostSpecificHeaderMutationsWins() const override {
    return most_specific_header_mutations_wins_;
  }
  uint32_t maxDirectResponseBodySizeBytes() const override {
    return max_direct_response_body_size_bytes_;
  }
  const std::vector<ShadowPolicyPtr>& shadowPolicies() const { return shadow_policies_; }
  absl::StatusOr<ClusterSpecifierPluginSharedPtr>
  clusterSpecifierPlugin(absl::string_view provider) const;
  bool ignorePathParametersInPathMatching() const override {
    return ignore_path_parameters_in_path_matching_;
  }
  const envoy::config::core::v3::Metadata& metadata() const override;
  const Envoy::Config::TypedMetadata& typedMetadata() const override;

private:
  friend class RouteConfigBuildContext;

  CommonConfigImpl(const envoy::config::route::v3::RouteConfiguration& config,
                   Server::Configuration::ServerFactoryContext& factory_context,
                   ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager,
                   absl::Status& creation_status);

  // Appends a copy of `cluster_name` to the pointer-stable pool. Called only during single-threaded
  // RouteMatcher construction via RouteConfigBuildContext before this config is published.
  const std::string& addClusterNameToPool(absl::string_view cluster_name) {
    cluster_name_pool_.emplace_front(cluster_name);
    return cluster_name_pool_.front();
  }

  std::vector<Http::LowerCaseString> internal_only_headers_;
  HeaderParserPtr request_headers_parser_;
  HeaderParserPtr response_headers_parser_;
  const std::string name_;
  Stats::SymbolTable& symbol_table_;
  Runtime::Loader& loader_;
  std::vector<ShadowPolicyPtr> shadow_policies_;
  // Cluster specifier plugins/providers.
  absl::flat_hash_map<std::string, ClusterSpecifierPluginSharedPtr> cluster_specifier_plugins_;
  std::unique_ptr<PerFilterConfigs> per_filter_configs_;
  RouteMetadataPackPtr metadata_;
  RouteSpecifierList route_specifiers_;
  // Pointer-stable pool of deduplicated route cluster names scoped to this CommonConfigImpl.
  // Populated only during RouteMatcher construction (ConfigImpl snapshots are immutable), and
  // freed all at once when this CommonConfigImpl is destroyed after a new RDS/VHDS update replaces
  // it and all in-flight routes (which retain CommonVirtualHostImpl -> CommonConfigImpl) finish.
  std::forward_list<std::string> cluster_name_pool_;
  // Keep small members (bools and enums) at the end of class, to reduce alignment overhead.
  const uint32_t max_direct_response_body_size_bytes_;
  const bool uses_vhds_ : 1;
  const bool most_specific_header_mutations_wins_ : 1;
  const bool ignore_path_parameters_in_path_matching_ : 1;
};

/**
 * Implementation of Config that reads from a proto file.
 */
class ConfigImpl : public Config {
public:
  /**
   * @param init_manager the init manager that the resources owned by the new route
   * configuration, such as the route level filter configurations, should use to warm up. The route
   * configuration is only warmed up and published when the init manager is initialized. The init
   * manager is only valid for the duration of this call and must never be stored.
   */
  static absl::StatusOr<std::shared_ptr<ConfigImpl>>
  create(const envoy::config::route::v3::RouteConfiguration& config,
         Server::Configuration::ServerFactoryContext& factory_context,
         ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager,
         bool validate_clusters_default);

  bool virtualHostExists(absl::string_view domain) const {
    return route_matcher_->findVirtualHost(domain) != nullptr;
  }

  // Router::Config
  VirtualHostRoute route(const Http::RequestHeaderMap& headers,
                         const StreamInfo::StreamInfo& stream_info,
                         uint64_t random_value) const override {
    return route(nullptr, headers, stream_info, random_value);
  }
  VirtualHostRoute route(const RouteCallback& cb, const Http::RequestHeaderMap& headers,
                         const StreamInfo::StreamInfo& stream_info,
                         uint64_t random_value) const override;
  const std::vector<Http::LowerCaseString>& internalOnlyHeaders() const override {
    return shared_config_->internalOnlyHeaders();
  }
  const std::string& name() const override { return shared_config_->name(); }
  bool usesVhds() const override { return shared_config_->usesVhds(); }
  bool mostSpecificHeaderMutationsWins() const override {
    return shared_config_->mostSpecificHeaderMutationsWins();
  }
  uint32_t maxDirectResponseBodySizeBytes() const override {
    return shared_config_->maxDirectResponseBodySizeBytes();
  }
  const std::vector<ShadowPolicyPtr>& shadowPolicies() const {
    return shared_config_->shadowPolicies();
  }
  bool ignorePathParametersInPathMatching() const override {
    return shared_config_->ignorePathParametersInPathMatching();
  }
  const envoy::config::core::v3::Metadata& metadata() const override {
    return shared_config_->metadata();
  }
  const Envoy::Config::TypedMetadata& typedMetadata() const override {
    return shared_config_->typedMetadata();
  }

protected:
  ConfigImpl(const envoy::config::route::v3::RouteConfiguration& config,
             Server::Configuration::ServerFactoryContext& factory_context,
             ProtobufMessage::ValidationVisitor& validator, Init::Manager& init_manager,
             bool validate_clusters_default, absl::Status& creation_status);

private:
  CommonConfigSharedPtr shared_config_;
  std::unique_ptr<RouteMatcher> route_matcher_;
};

/**
 * Implementation of Config that is empty.
 */
class NullConfigImpl : public Config {
public:
  // Router::Config
  VirtualHostRoute route(const Http::RequestHeaderMap&, const StreamInfo::StreamInfo&,
                         uint64_t) const override {
    return {};
  }

  VirtualHostRoute route(const RouteCallback&, const Http::RequestHeaderMap&,
                         const StreamInfo::StreamInfo&, uint64_t) const override {
    return {};
  }

  const std::vector<Http::LowerCaseString>& internalOnlyHeaders() const override {
    return internal_only_headers_;
  }

  const std::string& name() const override { return name_; }
  bool usesVhds() const override { return false; }
  bool mostSpecificHeaderMutationsWins() const override { return false; }
  uint32_t maxDirectResponseBodySizeBytes() const override { return 0; }
  const envoy::config::core::v3::Metadata& metadata() const override;
  const Envoy::Config::TypedMetadata& typedMetadata() const override;
  bool ignorePathParametersInPathMatching() const override { return false; }

private:
  std::vector<Http::LowerCaseString> internal_only_headers_;
  const std::string name_;
};

} // namespace Router
} // namespace Envoy

#include "source/extensions/filters/http/ext_authz/ext_authz.h"

#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/registry/registry.h"

#include "source/common/common/assert.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/macros.h"
#include "source/common/common/matchers.h"
#include "source/common/config/utility.h"
#include "source/common/http/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/config_impl.h"
#include "source/extensions/filters/common/processing_effect/processing_effect.h"

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "utf8_validity.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ExtAuthz {

namespace {

// Default timeout for per-route gRPC client creation.
constexpr uint32_t kDefaultPerRouteTimeoutMs = 200;

using MetadataProto = ::envoy::config::core::v3::Metadata;
using Filters::Common::MutationRules::CheckOperation;
using Filters::Common::MutationRules::CheckResult;
using Filters::Common::ProcessingEffect::Effect;

// Lower cases the configured header names so mutated header names can be matched case
// insensitively.
absl::flat_hash_set<std::string>
lowerCasedHeaderSet(const Protobuf::RepeatedPtrField<std::string>& headers) {
  absl::flat_hash_set<std::string> result;
  result.reserve(headers.size());
  for (const auto& header : headers) {
    result.insert(absl::AsciiStrToLower(header));
  }
  return result;
}

// Returns whether the mutations in the response should clear the route cache. A query parameter
// mutation always clears it, since query parameters affect routing and are not covered by
// clear_headers. A header mutation clears it when clear_headers is empty, or when a mutated header
// name is one of clear_headers. Headers added via headers_to_add are not considered, matching the
// existing clear condition.
bool shouldClearRouteCache(const absl::flat_hash_set<std::string>& clear_headers,
                           const Filters::Common::ExtAuthz::Response& response) {
  if (!response.query_parameters_to_set.empty() || !response.query_parameters_to_remove.empty()) {
    return true;
  }
  const bool has_header_mutation = !response.headers_to_set.empty() ||
                                   !response.headers_to_append.empty() ||
                                   !response.headers_to_remove.empty();
  if (!has_header_mutation) {
    return false;
  }
  if (clear_headers.empty()) {
    return true;
  }
  const auto matches = [&clear_headers](absl::string_view name) {
    return clear_headers.contains(absl::AsciiStrToLower(name));
  };
  for (const auto& header : response.headers_to_set) {
    if (matches(header.first)) {
      return true;
    }
  }
  for (const auto& header : response.headers_to_append) {
    if (matches(header.first)) {
      return true;
    }
  }
  for (const auto& name : response.headers_to_remove) {
    if (matches(name)) {
      return true;
    }
  }
  return false;
}

void fillMetadataContext(const std::vector<const MetadataProto*>& source_metadata,
                         const std::vector<std::string>& metadata_context_namespaces,
                         const std::vector<std::string>& typed_metadata_context_namespaces,
                         MetadataProto& metadata_context) {
  for (const auto& context_key : metadata_context_namespaces) {
    for (const MetadataProto* metadata : source_metadata) {
      if (metadata == nullptr) {
        continue;
      }
      const auto& filter_metadata = metadata->filter_metadata();
      if (const auto metadata_it = filter_metadata.find(context_key);
          metadata_it != filter_metadata.end()) {
        (*metadata_context.mutable_filter_metadata())[metadata_it->first] = metadata_it->second;
        break;
      }
    }
  }

  for (const auto& context_key : typed_metadata_context_namespaces) {
    for (const MetadataProto* metadata : source_metadata) {
      if (metadata == nullptr) {
        continue;
      }
      const auto& typed_filter_metadata = metadata->typed_filter_metadata();
      if (const auto metadata_it = typed_filter_metadata.find(context_key);
          metadata_it != typed_filter_metadata.end()) {
        (*metadata_context.mutable_typed_filter_metadata())[metadata_it->first] =
            metadata_it->second;
        break;
      }
    }
  }
}

// Default CheckSettings for requests that are not overridden by the per-route configuration.
const envoy::extensions::filters::http::ext_authz::v3::CheckSettings& defaultCheckSettings() {
  CONSTRUCT_ON_FIRST_USE(envoy::extensions::filters::http::ext_authz::v3::CheckSettings);
}

bool headersWithinLimits(const Http::HeaderMap& headers) {
  return headers.size() <= headers.maxHeadersCount() &&
         headers.byteSize() <= headers.maxHeadersKb() * 1024;
}

Http::Code zeroHttpCode() {
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
  return static_cast<Http::Code>(0);
}

absl::StatusOr<std::optional<Http::Utility::QueryParamsMulti>> modifyQueryParameters(
    const Http::RequestHeaderMap& request_headers,
    const std::vector<std::pair<std::string, std::string>>& query_parameters_to_set,
    const std::vector<std::string>& query_parameters_to_remove, bool validate_mutations) {
  if (query_parameters_to_set.empty() && query_parameters_to_remove.empty()) {
    return std::optional<Http::Utility::QueryParamsMulti>();
  }

  if (request_headers.Path() == nullptr) {
    if (validate_mutations) {
      return absl::InvalidArgumentError("Query parameter mutations on a path-less request.");
    }
    return std::optional<Http::Utility::QueryParamsMulti>();
  }

  Http::Utility::QueryParamsMulti modified_query_parameters =
      Http::Utility::QueryParamsMulti::parseQueryString(
          request_headers.Path()->value().getStringView());

  for (const auto& [key, value] : query_parameters_to_set) {
    if (validate_mutations &&
        (!Http::Utility::PercentEncoding::queryParameterIsUrlEncoded(key) ||
         !Http::Utility::PercentEncoding::queryParameterIsUrlEncoded(value))) {
      return absl::InvalidArgumentError("Invalid query parameter " + key + "=" + value + ".");
    }
    modified_query_parameters.overwrite(key, value);
  }

  for (const auto& key : query_parameters_to_remove) {
    modified_query_parameters.remove(key);
  }

  return std::optional<Http::Utility::QueryParamsMulti>(std::move(modified_query_parameters));
}

// The HTTP authorization client builds its request from the headers of the check request, so it
// needs :method, :path and :authority. On a cache miss, the check request only holds what the cache
// put in it: the fields of the cache key and, depending on the cache, literal values. The
// pseudo-headers that are still missing get default values, which carry no data from the
// downstream request: GET, "/" (so that path_prefix and path_override still apply) and the host of
// the authorization service.
void addFixedHttpServiceHeaders(envoy::service::auth::v3::CheckRequest& request,
                                absl::string_view authority, bool headers_as_bytes) {
  auto& http = *request.mutable_attributes()->mutable_request()->mutable_http();
  const auto add = [&](const Http::LowerCaseString& name, absl::string_view value) {
    if (headers_as_bytes) {
      for (const auto& header : http.header_map().headers()) {
        if (header.key() == name.get()) {
          return false;
        }
      }
      auto& header = *http.mutable_header_map()->add_headers();
      header.set_key(name.get());
      header.set_raw_value(value);
    } else if (!http.mutable_headers()->try_emplace(name.get(), std::string(value)).second) {
      return false;
    }
    return true;
  };
  if (add(Http::Headers::get().Method, Http::Headers::get().MethodValues.Get)) {
    http.set_method(Http::Headers::get().MethodValues.Get);
  }
  if (add(Http::Headers::get().Path, "/")) {
    http.set_path("/");
  }
  if (add(Http::Headers::get().Host, authority)) {
    http.set_host(authority);
  }
}

// The headers the clients add to every check request are evaluated against the downstream request,
// on a cache miss too. With a substitution such as %REQ(...)%, the authorization server could then
// decide on data that is not part of the cache key, so only literal values are allowed.
absl::Status
validateCacheHeaderValues(const envoy::extensions::filters::http::ext_authz::v3::ExtAuthz& config) {
  const auto check =
      [](const Protobuf::RepeatedPtrField<envoy::config::core::v3::HeaderValue>& headers,
         absl::string_view field) {
        for (const auto& header : headers) {
          if (absl::StrContains(header.value(), '%') ||
              absl::StrContains(header.raw_value(), '%')) {
            return absl::InvalidArgumentError(
                absl::StrCat("ext_authz: with a cache, the values in ", field,
                             " must be literal, but ", header.key(), " contains '%'."));
          }
        }
        return absl::OkStatus();
      };
  RETURN_IF_NOT_OK(
      check(config.grpc_service().initial_metadata(), "grpc_service.initial_metadata"));
  return check(config.http_service().authorization_request().headers_to_add(),
               "http_service.authorization_request.headers_to_add");
}

} // namespace

FilterConfig::FilterConfig(const envoy::extensions::filters::http::ext_authz::v3::ExtAuthz& config,
                           Stats::Scope& scope, Stats::Scope& stats_scope,
                           const std::string& stats_prefix,
                           Server::Configuration::ServerFactoryContext& factory_context,
                           absl::Status& creation_status)
    : allow_partial_message_(config.with_request_body().allow_partial_message()),
      failure_mode_allow_(config.failure_mode_allow()),
      failure_mode_allow_header_add_(config.failure_mode_allow_header_add()),
      shadow_mode_(config.shadow_mode()), clear_route_cache_(config.clear_route_cache()),
      clear_route_cache_headers_(lowerCasedHeaderSet(config.clear_route_cache_headers())),
      max_request_bytes_(config.with_request_body().max_request_bytes()),
      max_denied_response_body_bytes_(config.max_denied_response_body_bytes()),

      // `pack_as_bytes_` should be true when configured with the HTTP service because there is no
      // difference to where the body is written in http requests, and a value of false here will
      // cause non UTF-8 body content to be changed when it doesn't need to.
      pack_as_bytes_(config.has_http_service() || config.with_request_body().pack_as_bytes()),

      encode_raw_headers_(config.encode_raw_headers()),
      read_raw_header_value_(config.read_raw_header_value()),

      status_on_error_(toErrorCode(config.status_on_error().code())),
      validate_mutations_(config.validate_mutations()), scope_(scope),
      decoder_header_mutation_checker_(
          config.has_decoder_header_mutation_rules()
              ? std::optional<Filters::Common::MutationRules::Checker>(
                    Filters::Common::MutationRules::Checker(config.decoder_header_mutation_rules(),
                                                            factory_context.regexEngine()))
              : std::nullopt),
      enable_dynamic_metadata_ingestion_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, enable_dynamic_metadata_ingestion, true)),
      runtime_(factory_context.runtime()), http_context_(factory_context.httpContext()),
      filter_metadata_(config.has_filter_metadata() ? std::optional(config.filter_metadata())
                                                    : std::nullopt),
      emit_filter_state_stats_(config.emit_filter_state_stats()),
      enforce_response_header_limits_(config.enforce_response_header_limits()),
      filter_enabled_(config.has_filter_enabled()
                          ? std::optional<Runtime::FractionalPercent>(
                                Runtime::FractionalPercent(config.filter_enabled(), runtime_))
                          : std::nullopt),
      filter_enabled_metadata_(
          config.has_filter_enabled_metadata()
              ? std::optional<Matchers::MetadataMatcher>(
                    Matchers::MetadataMatcher(config.filter_enabled_metadata(), factory_context))
              : std::nullopt),
      deny_at_disable_(config.has_deny_at_disable()
                           ? std::optional<Runtime::FeatureFlag>(
                                 Runtime::FeatureFlag(config.deny_at_disable(), runtime_))
                           : std::nullopt),
      metadata_context_namespaces_(config.metadata_context_namespaces().begin(),
                                   config.metadata_context_namespaces().end()),
      typed_metadata_context_namespaces_(config.typed_metadata_context_namespaces().begin(),
                                         config.typed_metadata_context_namespaces().end()),
      route_metadata_context_namespaces_(config.route_metadata_context_namespaces().begin(),
                                         config.route_metadata_context_namespaces().end()),
      route_typed_metadata_context_namespaces_(
          config.route_typed_metadata_context_namespaces().begin(),
          config.route_typed_metadata_context_namespaces().end()),
      include_peer_certificate_(config.include_peer_certificate()),
      include_tls_session_(config.include_tls_session()),
      charge_cluster_response_stats_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, charge_cluster_response_stats, true)),
      emit_client_span_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, emit_client_span, true)),
      stats_(generateStats(stats_prefix, config.stat_prefix(), stats_scope)),
      ext_authz_ok_(createTaggedPoolStatName(config.stat_prefix(), "ok")),
      ext_authz_denied_(createTaggedPoolStatName(config.stat_prefix(), "denied")),
      ext_authz_error_(createTaggedPoolStatName(config.stat_prefix(), "error")),
      ext_authz_invalid_(createTaggedPoolStatName(config.stat_prefix(), "invalid")),
      ext_authz_failure_mode_allowed_(
          createTaggedPoolStatName(config.stat_prefix(), "failure_mode_allowed")) {
  auto bootstrap = factory_context.bootstrap();
  auto labels_key_it =
      bootstrap.node().metadata().fields().find(config.bootstrap_metadata_labels_key());
  if (labels_key_it != bootstrap.node().metadata().fields().end()) {
    for (const auto& labels_it : labels_key_it->second.struct_value().fields()) {
      destination_labels_[labels_it.first] = labels_it.second.string_value();
    }
  }

  if (config.has_allowed_headers() &&
      config.http_service().authorization_request().has_allowed_headers()) {
    creation_status =
        absl::InvalidArgumentError("Invalid duplicate configuration for allowed_headers.");
    return;
  }

  // An unset request_headers_matchers_ means that all client request headers are allowed through
  // to the authz server; this is to preserve backwards compatibility when introducing
  // allowlisting of request headers for gRPC authz servers. Pre-existing support is for
  // HTTP authz servers only and defaults to blocking all but a few headers (i.e. Authorization,
  // Method, Path and Host).
  if (config.has_grpc_service() && config.has_allowed_headers()) {
    allowed_headers_matcher_ = Filters::Common::ExtAuthz::CheckRequestUtils::toRequestMatchers(
        config.allowed_headers(), false, factory_context);
  } else if (config.has_http_service()) {
    if (config.http_service().authorization_request().has_allowed_headers()) {
      allowed_headers_matcher_ = Filters::Common::ExtAuthz::CheckRequestUtils::toRequestMatchers(
          config.http_service().authorization_request().allowed_headers(), true, factory_context);
    } else {
      allowed_headers_matcher_ = Filters::Common::ExtAuthz::CheckRequestUtils::toRequestMatchers(
          config.allowed_headers(), true, factory_context);
    }
  }
  if (config.has_disallowed_headers()) {
    disallowed_headers_matcher_ = Filters::Common::ExtAuthz::CheckRequestUtils::toRequestMatchers(
        config.disallowed_headers(), false, factory_context);
  }

  if (config.has_cache()) {
    // The body is not part of the key and is not sent on a miss, so buffering it would only delay
    // requests.
    if (config.has_with_request_body()) {
      creation_status = absl::InvalidArgumentError(
          "ext_authz: cache can't be used with with_request_body, since the request body is not "
          "part of the cache key.");
      return;
    }
    SET_AND_RETURN_IF_NOT_OK(validateCacheHeaderValues(config), creation_status);
    absl::StatusOr<std::string> type =
        Config::Utility::getFactoryTypeOrStatus(config.cache().typed_config());
    SET_AND_RETURN_IF_NOT_OK(type.status(), creation_status);
    AuthCacheFactory* factory =
        Registry::FactoryRegistry<AuthCacheFactory>::getFactoryByType(*type);
    if (factory == nullptr) {
      creation_status = absl::InvalidArgumentError(
          fmt::format("ext_authz: didn't find a registered cache implementation for '{}' with "
                      "type URL: '{}'",
                      config.cache().name(), *type));
      return;
    }
    const ProtobufTypes::MessagePtr cache_config = factory->createEmptyConfigProto();
    SET_AND_RETURN_IF_NOT_OK(Config::Utility::translateOpaqueConfig(
                                 config.cache().typed_config(),
                                 factory_context.messageValidationVisitor(), *cache_config),
                             creation_status);
    auto cache_or_error = factory->createAuthCache(
        *cache_config,
        absl::StrCat(stats_prefix, "ext_authz.",
                     config.stat_prefix().empty() ? "" : absl::StrCat(config.stat_prefix(), "."),
                     "cache."),
        stats_scope, factory_context);
    SET_AND_RETURN_IF_NOT_OK(cache_or_error.status(), creation_status);
    auth_cache_ = std::move(cache_or_error.value());
    if (config.has_http_service()) {
      absl::string_view host, path;
      Http::Utility::extractHostPathFromUri(config.http_service().server_uri().uri(), host, path);
      cache_http_service_authority_ = std::string(host);
    }
  }
}

void FilterConfigPerRoute::merge(const FilterConfigPerRoute& other) {
  // We only merge context extensions here, and leave boolean flags untouched since those flags are
  // not used from the merged config.
  auto begin_it = other.context_extensions_.begin();
  auto end_it = other.context_extensions_.end();
  for (auto it = begin_it; it != end_it; ++it) {
    context_extensions_[it->first] = it->second;
  }
  if (other.emit_client_span_.has_value()) {
    emit_client_span_ = other.emit_client_span_;
  }
}

// Constructor used for merging configurations from different levels (vhost, route, etc.)
FilterConfigPerRoute::FilterConfigPerRoute(const FilterConfigPerRoute& less_specific,
                                           const FilterConfigPerRoute& more_specific)
    : context_extensions_(less_specific.context_extensions_),
      check_settings_(more_specific.check_settings_), disabled_(more_specific.disabled_),
      // Only use the most specific per-route override. Do not inherit overrides from less
      // specific configuration. If the more specific configuration has no override, leave both
      // unset so that the main filter configuration is used.
      grpc_service_(more_specific.grpc_service_.has_value() ? more_specific.grpc_service_
                                                            : std::nullopt),
      http_service_(more_specific.http_service_.has_value() ? more_specific.http_service_
                                                            : std::nullopt),
      emit_client_span_(more_specific.emit_client_span_.has_value()
                            ? more_specific.emit_client_span_
                            : less_specific.emit_client_span_) {
  // Merge context extensions from more specific configuration, overriding less specific ones.
  for (const auto& extension : more_specific.context_extensions_) {
    context_extensions_[extension.first] = extension.second;
  }
}

Filters::Common::ExtAuthz::ClientPtr
Filter::createPerRouteGrpcClient(const Grpc::GrpcServiceConfigWithHashKey& config_with_hash_key) {
  if (server_context_ == nullptr) {
    ENVOY_STREAM_LOG(
        debug, "ext_authz filter: server context not available for per-route gRPC client creation.",
        *decoder_callbacks_);
    return nullptr;
  }

  const envoy::config::core::v3::GrpcService& grpc_service = config_with_hash_key.config();
  // Use the timeout from the gRPC service configuration, use default if not specified.
  // A timeout of 0 means infinite (no timeout). Convert to nullopt in that case.
  const uint32_t timeout_ms =
      PROTOBUF_GET_MS_OR_DEFAULT(grpc_service, timeout, kDefaultPerRouteTimeoutMs);
  const std::optional<std::chrono::milliseconds> timeout =
      timeout_ms == 0
          ? std::nullopt
          : std::optional<std::chrono::milliseconds>(std::chrono::milliseconds(timeout_ms));

  // We can skip transport version check for per-route gRPC service here.
  // The transport version is already validated at the main configuration level.
  auto client_or_error = server_context_->clusterManager()
                             .grpcAsyncClientManager()
                             .getOrCreateRawAsyncClientWithHashKey(config_with_hash_key,
                                                                   server_context_->scope(), true);
  if (!client_or_error.ok()) {
    ENVOY_STREAM_LOG(warn,
                     "ext_authz filter: failed to create per-route gRPC client: {}. Falling back "
                     "to default client.",
                     *decoder_callbacks_, client_or_error.status().ToString());
    return nullptr;
  }

  ENVOY_STREAM_LOG(debug, "ext_authz filter: created per-route gRPC client for cluster: {}.",
                   *decoder_callbacks_,
                   grpc_service.has_envoy_grpc() ? grpc_service.envoy_grpc().cluster_name()
                                                 : "google_grpc");

  return std::make_unique<Filters::Common::ExtAuthz::GrpcClientImpl>(
      client_or_error.value(), timeout, config_->emitClientSpan(), config_->readRawHeaderValue());
}

Filters::Common::ExtAuthz::ClientPtr Filter::createPerRouteHttpClient(
    const envoy::extensions::filters::http::ext_authz::v3::HttpService& http_service) {
  if (server_context_ == nullptr) {
    ENVOY_STREAM_LOG(
        debug, "ext_authz filter: server context not available for per-route HTTP client creation.",
        *decoder_callbacks_);
    return nullptr;
  }

  // Use the timeout from the HTTP service configuration, use default if not specified.
  const uint32_t timeout_ms =
      PROTOBUF_GET_MS_OR_DEFAULT(http_service.server_uri(), timeout, kDefaultPerRouteTimeoutMs);

  ENVOY_STREAM_LOG(debug, "ext_authz filter: creating per-route HTTP client for URI: {}.",
                   *decoder_callbacks_, http_service.server_uri().uri());

  const auto client_config = std::make_shared<Extensions::Filters::Common::ExtAuthz::ClientConfig>(
      http_service, config_->headersAsBytes(), timeout_ms, *server_context_);

  return std::make_unique<Extensions::Filters::Common::ExtAuthz::RawHttpClientImpl>(
      server_context_->clusterManager(), client_config);
}

void Filter::initiateCall(const Http::RequestHeaderMap& headers) {
  if (filter_return_ == FilterReturn::StopDecoding) {
    return;
  }

  // Now that we'll definitely be making the request, add filter state stats if configured to do so.
  const Envoy::StreamInfo::FilterStateSharedPtr& filter_state =
      decoder_callbacks_->streamInfo().filterState();
  if ((config_->emitFilterStateStats() || config_->filterMetadata().has_value())) {
    if (!filter_state->hasData<ExtAuthzLoggingInfo>(decoder_callbacks_->filterConfigName())) {
      filter_state->setData(decoder_callbacks_->filterConfigName(),
                            std::make_shared<ExtAuthzLoggingInfo>(config_->filterMetadata()),
                            Envoy::StreamInfo::FilterState::LifeSpan::Request);

      // This may return nullptr (if there's a value at this name whose type doesn't match or isn't
      // mutable, for example), so we must check logging_info_ is not nullptr later.
      logging_info_ =
          filter_state->getDataMutable<ExtAuthzLoggingInfo>(decoder_callbacks_->filterConfigName());
    }
    if (logging_info_ == nullptr) {
      stats_.filter_state_name_collision_.inc();
      ENVOY_STREAM_LOG(debug,
                       "Could not find logging info at {}! (Did another filter already put data "
                       "at this name?)",
                       *decoder_callbacks_, decoder_callbacks_->filterConfigName());
    }
  }

  // Merge the per-route configs, which come from the least to the most specific. The service
  // overrides come only from the most specific config.
  const FilterConfigPerRoute* most_specific_per_route_config = nullptr;
  Protobuf::Map<std::string, std::string> context_extensions;
  std::optional<bool> per_route_emit_client_span;
  for (const FilterConfigPerRoute& cfg :
       Http::Utility::getAllPerFilterConfig<FilterConfigPerRoute>(decoder_callbacks_)) {
    for (const auto& extension : cfg.contextExtensions()) {
      context_extensions[extension.first] = extension.second;
    }
    if (cfg.emitClientSpan().has_value()) {
      per_route_emit_client_span = cfg.emitClientSpan();
    }
    most_specific_per_route_config = &cfg;
  }

  // Check if we need to use a per-route service override (gRPC or HTTP).
  Filters::Common::ExtAuthz::Client* client_to_use = client_.get();
  if (most_specific_per_route_config != nullptr) {
    if (most_specific_per_route_config->grpcService().has_value()) {
      const auto& config_with_hash_key = most_specific_per_route_config->grpcService().value();
      ENVOY_STREAM_LOG(debug, "ext_authz filter: using per-route gRPC service configuration.",
                       *decoder_callbacks_);

      // Create a new gRPC client for this route.
      per_route_client_ = createPerRouteGrpcClient(config_with_hash_key);
      if (per_route_client_ != nullptr) {
        client_to_use = per_route_client_.get();
        ENVOY_STREAM_LOG(debug, "ext_authz filter: successfully created per-route gRPC client.",
                         *decoder_callbacks_);
      } else {
        ENVOY_STREAM_LOG(
            warn,
            "ext_authz filter: failed to create per-route gRPC client, falling back to default.",
            *decoder_callbacks_);
      }
    } else if (most_specific_per_route_config->httpService().has_value()) {
      const auto& http_service = most_specific_per_route_config->httpService().value();
      ENVOY_STREAM_LOG(debug, "ext_authz filter: using per-route HTTP service configuration.",
                       *decoder_callbacks_);

      // Create a new HTTP client for this route.
      per_route_client_ = createPerRouteHttpClient(http_service);
      if (per_route_client_ != nullptr) {
        client_to_use = per_route_client_.get();
        ENVOY_STREAM_LOG(debug, "ext_authz filter: successfully created per-route HTTP client.",
                         *decoder_callbacks_);
      } else {
        ENVOY_STREAM_LOG(
            warn,
            "ext_authz filter: failed to create per-route HTTP client, falling back to default.",
            *decoder_callbacks_);
      }
    }
  }

  // If metadata_context_namespaces or typed_metadata_context_namespaces is specified,
  // pass matching filter metadata to the ext_authz service.
  // If metadata key is set in both the connection and request metadata,
  // then the value will be the request metadata value.
  envoy::config::core::v3::Metadata metadata_context;
  std::vector<const MetadataProto*> metadata_sources{
      &decoder_callbacks_->streamInfo().dynamicMetadata()};
  if (const auto connection = decoder_callbacks_->connection(); connection.has_value()) {
    metadata_sources.push_back(&connection->streamInfo().dynamicMetadata());
  }
  fillMetadataContext(metadata_sources, config_->metadataContextNamespaces(),
                      config_->typedMetadataContextNamespaces(), metadata_context);

  // Fill route_metadata_context from the selected route's metadata.
  envoy::config::core::v3::Metadata route_metadata_context;
  if (const auto route = decoder_callbacks_->route(); route) {
    fillMetadataContext({&route->metadata()}, config_->routeMetadataContextNamespaces(),
                        config_->routeTypedMetadataContextNamespaces(), route_metadata_context);
  }

  // A route that overrides the authorization service gets decisions from another server, which the
  // cache, shared by all routes, must not mix up with the decisions of the configured server. A
  // route that sends the request body gets decisions that may depend on it, and the body is not
  // part of the key.
  const bool overrides_service = most_specific_per_route_config != nullptr &&
                                 (most_specific_per_route_config->grpcService().has_value() ||
                                  most_specific_per_route_config->httpService().has_value());
  if (!overrides_service && !route_with_request_body_ &&
      lookupCache(headers, context_extensions, metadata_context, route_metadata_context)) {
    return;
  }

  // On a cache miss, the cache built the check request.
  if (cache_check_request_ == nullptr) {
    Filters::Common::ExtAuthz::CheckRequestUtils::createHttpCheck(
        decoder_callbacks_, headers, std::move(context_extensions), std::move(metadata_context),
        std::move(route_metadata_context), check_request_, max_request_bytes_,
        config_->packAsBytes(), config_->headersAsBytes(), config_->includePeerCertificate(),
        config_->includeTLSSession(), config_->destinationLabels(),
        config_->allowedHeadersMatcher(), config_->disallowedHeadersMatcher());
  }

  ENVOY_STREAM_LOG(trace, "ext_authz filter calling authorization server.", *decoder_callbacks_);
  // Store start time of ext_authz filter call
  start_time_ = decoder_callbacks_->dispatcher().timeSource().monotonicTime();

  client_to_use->setEmitClientSpan(per_route_emit_client_span.value_or(config_->emitClientSpan()));

  state_ = State::Calling;
  filter_return_ = FilterReturn::StopDecoding; // Don't let the filter chain continue as we are
                                               // going to invoke check call.
  cluster_ = decoder_callbacks_->clusterInfoSharedPtr();
  active_client_ = client_to_use;
  initiating_call_ = true;
  const envoy::service::auth::v3::CheckRequest& request =
      cache_check_request_ != nullptr ? *cache_check_request_ : *check_request_;
  client_to_use->check(*this, request, decoder_callbacks_->activeSpan(),
                       decoder_callbacks_->streamInfo());
  initiating_call_ = false;
}

bool Filter::lookupCache(const Http::RequestHeaderMap& headers,
                         const Protobuf::Map<std::string, std::string>& context_extensions,
                         const envoy::config::core::v3::Metadata& metadata_context,
                         const envoy::config::core::v3::Metadata& route_metadata_context) {
  if (config_->authCache() == nullptr) {
    return false;
  }

  AuthCacheSessionPtr session = config_->authCache()->createSession();
  LookupResult result = session->lookup(
      RequestAttributes{headers, context_extensions, metadata_context, route_metadata_context},
      *config_, *decoder_callbacks_);
  if (result.cached_response != nullptr) {
    ENVOY_STREAM_LOG(trace, "ext_authz filter found the decision in the cache.",
                     *decoder_callbacks_);
    // Apply the cached decision like a response of the authorization server that completes
    // synchronously. cluster_ stays unset, so no cluster stats are charged for a decision the
    // authorization server did not make.
    state_ = State::Calling;
    filter_return_ = FilterReturn::StopDecoding;
    initiating_call_ = true;
    onComplete(std::make_unique<Filters::Common::ExtAuthz::Response>(*result.cached_response));
    initiating_call_ = false;
    return true;
  }

  if (result.request_to_send != nullptr) {
    // The labels are the same for every request of this Envoy, so they don't need to be part of
    // the key.
    *result.request_to_send->mutable_attributes()->mutable_destination()->mutable_labels() =
        config_->destinationLabels();
    if (config_->cacheHttpServiceAuthority().has_value()) {
      addFixedHttpServiceHeaders(*result.request_to_send, *config_->cacheHttpServiceAuthority(),
                                 config_->headersAsBytes());
    }
    cache_session_ = std::move(session);
    cache_check_request_ = std::move(result.request_to_send);
  }
  return false;
}

void Filter::insertIntoCache() {
  if (cache_session_ != nullptr && cache_candidate_ != nullptr) {
    cache_session_->insert(std::move(cache_candidate_), cache_authz_response_headers_.get());
  }
  cache_session_.reset();
  cache_candidate_.reset();
  cache_authz_response_headers_.reset();
}

Http::FilterHeadersStatus Filter::decodeHeaders(Http::RequestHeaderMap& headers, bool end_stream) {
  const auto per_route_flags = getPerRouteFlags(decoder_callbacks_->route());
  skip_check_ = per_route_flags.skip_check_;
  if (skip_check_) {
    return Http::FilterHeadersStatus::Continue;
  }

  if (!config_->filterEnabled(decoder_callbacks_->streamInfo().dynamicMetadata())) {
    stats_.disabled_.inc();
    if (config_->denyAtDisable()) {
      if (config_->shadowMode()) {
        ENVOY_STREAM_LOG(trace,
                         "ext_authz filter is disabled (deny_at_disable). Shadow mode: setting "
                         "filter state and continuing.",
                         *decoder_callbacks_);
        auto response = std::make_unique<Filters::Common::ExtAuthz::Response>();
        response->status = Filters::Common::ExtAuthz::CheckStatus::Denied;
        response->status_code = config_->statusOnError();
        setShadowFilterState(*response);
        // Set the response flag so access logs reflect what enforce mode would have logged,
        // enabling operators to correlate shadow-denied-on-disable with real denials.
        decoder_callbacks_->streamInfo().setResponseFlag(
            StreamInfo::CoreResponseFlag::UnauthorizedExternalService);
        return Http::FilterHeadersStatus::Continue;
      }
      ENVOY_STREAM_LOG(trace, "ext_authz filter is disabled. Deny the request.",
                       *decoder_callbacks_);
      decoder_callbacks_->streamInfo().setResponseFlag(
          StreamInfo::CoreResponseFlag::UnauthorizedExternalService);
      decoder_callbacks_->sendLocalReply(
          config_->statusOnError(), EMPTY_STRING, nullptr, std::nullopt,
          Filters::Common::ExtAuthz::ResponseCodeDetails::get().AuthzError);
      return Http::FilterHeadersStatus::StopIteration;
    }
    return Http::FilterHeadersStatus::Continue;
  }

  request_headers_ = &headers;
  const auto& check_settings = per_route_flags.check_settings_;
  route_with_request_body_ = check_settings.has_with_request_body();
  buffer_data_ = (config_->withRequestBody() || check_settings.has_with_request_body()) &&
                 !check_settings.disable_request_body_buffering() &&
                 !(end_stream || Http::Utility::isWebSocketUpgradeRequest(headers) ||
                   Http::Utility::isH2UpgradeRequest(headers));

  max_request_bytes_ = config_->maxRequestBytes();
  if (buffer_data_) {
    ENVOY_STREAM_LOG(debug, "ext_authz filter is buffering the request", *decoder_callbacks_);

    allow_partial_message_ = check_settings.has_with_request_body()
                                 ? check_settings.with_request_body().allow_partial_message()
                                 : config_->allowPartialMessage();
    if (check_settings.has_with_request_body()) {
      max_request_bytes_ = check_settings.with_request_body().max_request_bytes();
    }
    if (!allow_partial_message_) {
      decoder_callbacks_->setBufferLimit(max_request_bytes_);
    }
    return Http::FilterHeadersStatus::StopIteration;
  }

  // Initiate a call to the authorization server since we are not disabled.
  initiateCall(headers);
  return filter_return_ == FilterReturn::StopDecoding
             ? Http::FilterHeadersStatus::StopAllIterationAndWatermark
             : Http::FilterHeadersStatus::Continue;
}

Http::FilterDataStatus Filter::decodeData(Buffer::Instance& data, bool end_stream) {
  if (buffer_data_ && !skip_check_) {
    const bool buffer_is_full = isBufferFull(data.length());
    if (end_stream || buffer_is_full) {
      ENVOY_STREAM_LOG(debug, "ext_authz filter finished buffering the request since {}",
                       *decoder_callbacks_, buffer_is_full ? "buffer is full" : "stream is ended");
      // Make sure data is available in initiateCall.
      decoder_callbacks_->addDecodedData(data, true);
      initiateCall(*request_headers_);
      return filter_return_ == FilterReturn::StopDecoding
                 ? Http::FilterDataStatus::StopIterationAndWatermark
                 : Http::FilterDataStatus::Continue;
    } else {
      return Http::FilterDataStatus::StopIterationAndBuffer;
    }
  }

  return Http::FilterDataStatus::Continue;
}

Http::FilterTrailersStatus Filter::decodeTrailers(Http::RequestTrailerMap&) {
  if (buffer_data_ && !skip_check_) {
    if (filter_return_ != FilterReturn::StopDecoding) {
      ENVOY_STREAM_LOG(debug, "ext_authz filter finished buffering the request",
                       *decoder_callbacks_);
      initiateCall(*request_headers_);
    }
    return filter_return_ == FilterReturn::StopDecoding ? Http::FilterTrailersStatus::StopIteration
                                                        : Http::FilterTrailersStatus::Continue;
  }

  return Http::FilterTrailersStatus::Continue;
}

Http::Filter1xxHeadersStatus Filter::encode1xxHeaders(Http::ResponseHeaderMap&) {
  return Http::Filter1xxHeadersStatus::Continue;
}

Http::FilterHeadersStatus Filter::encodeHeaders(Http::ResponseHeaderMap& headers, bool) {
  ENVOY_STREAM_LOG(trace,
                   "ext_authz filter has {} response header(s) to add and {} response header(s) to "
                   "set to the encoded response:",
                   *encoder_callbacks_, response_headers_to_add_.size(),
                   response_headers_to_set_.size());
  if (!response_headers_to_add_.empty()) {
    ENVOY_STREAM_LOG(
        trace, "ext_authz filter added header(s) to the encoded response:", *encoder_callbacks_);
    for (const auto& [key, value] : response_headers_to_add_) {
      ENVOY_STREAM_LOG(trace, "'{}':'{}'", *encoder_callbacks_, key.get(), value);
      headers.addCopy(key, value);
      if (config_->enforceResponseHeaderLimits() && !headersWithinLimits(headers)) {
        responseHeaderLimitsReached();
        return Http::FilterHeadersStatus::StopIteration;
      }
    }
  }

  if (!response_headers_to_set_.empty()) {
    ENVOY_STREAM_LOG(
        trace, "ext_authz filter set header(s) to the encoded response:", *encoder_callbacks_);
    for (const auto& [key, value] : response_headers_to_set_) {
      ENVOY_STREAM_LOG(trace, "'{}':'{}'", *encoder_callbacks_, key.get(), value);
      headers.setCopy(key, value);
      if (config_->enforceResponseHeaderLimits() && !headersWithinLimits(headers)) {
        responseHeaderLimitsReached();
        return Http::FilterHeadersStatus::StopIteration;
      }
    }
  }

  if (!response_headers_to_add_if_absent_.empty()) {
    for (const auto& [key, value] : response_headers_to_add_if_absent_) {
      ENVOY_STREAM_LOG(trace, "'{}':'{}'", *encoder_callbacks_, key.get(), value);
      if (auto header_entry = headers.get(key); header_entry.empty()) {
        ENVOY_STREAM_LOG(trace, "ext_authz filter added header(s) to the encoded response:",
                         *encoder_callbacks_);
        headers.addCopy(key, value);
        if (config_->enforceResponseHeaderLimits() && !headersWithinLimits(headers)) {
          responseHeaderLimitsReached();
          return Http::FilterHeadersStatus::StopIteration;
        }
      }
    }
  }

  if (!response_headers_to_overwrite_if_exists_.empty()) {
    for (const auto& [key, value] : response_headers_to_overwrite_if_exists_) {
      ENVOY_STREAM_LOG(trace, "'{}':'{}'", *encoder_callbacks_, key, value);
      if (auto header_entry = headers.get(key); !header_entry.empty()) {
        ENVOY_STREAM_LOG(
            trace, "ext_authz filter set header(s) to the encoded response:", *encoder_callbacks_);
        headers.setCopy(key, value);
        if (config_->enforceResponseHeaderLimits() && !headersWithinLimits(headers)) {
          responseHeaderLimitsReached();
          return Http::FilterHeadersStatus::StopIteration;
        }
      }
    }
  }

  return Http::FilterHeadersStatus::Continue;
}

Http::FilterDataStatus Filter::encodeData(Buffer::Instance&, bool) {
  return Http::FilterDataStatus::Continue;
}

Http::FilterTrailersStatus Filter::encodeTrailers(Http::ResponseTrailerMap&) {
  return Http::FilterTrailersStatus::Continue;
}

Http::FilterMetadataStatus Filter::encodeMetadata(Http::MetadataMap&) {
  return Http::FilterMetadataStatus::Continue;
}

void Filter::setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) {
  decoder_callbacks_ = &callbacks;
}

void Filter::updateEffect(const Effect effect) {
  if (!config_->emitFilterStateStats() || logging_info_ == nullptr) {
    return;
  }
  logging_info_->setReqProcessingEffect(effect);
}

void Filter::updateLoggingInfo(const std::optional<Grpc::Status::GrpcStatus>& grpc_status) {
  if (!config_->emitFilterStateStats()) {
    return;
  }

  if (logging_info_ == nullptr) {
    return;
  }

  if (grpc_status.has_value()) {
    logging_info_->setGrpcStatus(grpc_status.value());
  }

  // Latency is the only stat available if we aren't using envoy grpc.
  if (start_time_.has_value()) {
    logging_info_->setLatency(std::chrono::duration_cast<std::chrono::microseconds>(
        decoder_callbacks_->dispatcher().timeSource().monotonicTime() - start_time_.value()));
  }

  // Use the client that actually served this check request for stream info.
  auto const* stream_info = active_client_ ? active_client_->streamInfo() : client_->streamInfo();
  if (stream_info == nullptr) {
    return;
  }

  const auto& bytes_meter = stream_info->getUpstreamBytesMeter();
  if (bytes_meter != nullptr) {
    logging_info_->setBytesSent(bytes_meter->wireBytesSent());
    logging_info_->setBytesReceived(bytes_meter->wireBytesReceived());
  }
  if (stream_info->upstreamInfo().has_value()) {
    logging_info_->setUpstreamHost(stream_info->upstreamInfo()->upstreamHost());
  }
  if (const auto cluster_info = stream_info->upstreamClusterInfo()) {
    logging_info_->setClusterInfo(stream_info->upstreamClusterInfoSharedPtr());
  }
}

void Filter::setEncoderFilterCallbacks(Http::StreamEncoderFilterCallbacks& callbacks) {
  encoder_callbacks_ = &callbacks;
}

void Filter::onDestroy() {
  if (state_ == State::Calling) {
    state_ = State::Complete;
    if (active_client_ != nullptr) {
      active_client_->cancel();
      active_client_ = nullptr;
    }
  }
}

CheckResult Filter::validateAndCheckDecoderHeaderMutation(
    Filters::Common::MutationRules::CheckOperation operation, absl::string_view key,
    absl::string_view value) const {
  if (config_->validateMutations() && (!Http::HeaderUtility::headerNameIsValid(key) ||
                                       !Http::HeaderUtility::headerValueIsValid(value))) {
    return CheckResult::FAIL;
  }
  // Check header mutation is valid according to configured decoder mutation rules.
  return config_->checkDecoderHeaderMutation(operation, Http::LowerCaseString(key), value);
}

void Filter::onComplete(Filters::Common::ExtAuthz::ResponsePtr&& response) {
  state_ = State::Complete;
  using Filters::Common::ExtAuthz::CheckStatus;
  Stats::StatName empty_stat_name;

  updateLoggingInfo(response->grpc_status);
  active_client_ = nullptr;

  // Keep the decision of a cache miss as the authorization server returned it, since the code below
  // modifies the response. It is stored once the filter has accepted it. The headers of the
  // authorization server response are kept apart, so that the cache does not store them with the
  // decision. The body of a denial is stored already truncated, as it is sent.
  if (cache_session_ != nullptr && response->status != CheckStatus::Error) {
    cache_authz_response_headers_ = std::move(response->authz_response_headers);
    auto candidate = std::make_shared<Filters::Common::ExtAuthz::Response>(*response);
    if (config_->maxDeniedResponseBodyBytes() > 0 &&
        candidate->body.length() > config_->maxDeniedResponseBodyBytes()) {
      candidate->body.resize(config_->maxDeniedResponseBodyBytes());
    }
    cache_candidate_ = std::move(candidate);
  }

  if (response->saw_invalid_append_actions) {
    if (config_->validateMutations()) {
      ENVOY_STREAM_LOG(trace, "Rejecting response with invalid header append action.",
                       *decoder_callbacks_);
      rejectResponse();
      updateEffect(Effect::InvalidMutationRejected);
      return;
    }
    ENVOY_STREAM_LOG(trace, "Ignoring response headers with invalid header append action.",
                     *decoder_callbacks_);
  }

  if (!response->dynamic_metadata.fields().empty()) {
    if (!config_->enableDynamicMetadataIngestion()) {
      ENVOY_STREAM_LOG(trace,
                       "Response is trying to inject dynamic metadata, but dynamic metadata "
                       "ingestion is disabled. Ignoring...",
                       *decoder_callbacks_);
      stats_.ignored_dynamic_metadata_.inc();
    } else {
      // Add duration of call to dynamic metadata if applicable
      if (start_time_.has_value() && response->status == CheckStatus::OK) {
        Protobuf::Value ext_authz_duration_value;
        auto duration =
            decoder_callbacks_->dispatcher().timeSource().monotonicTime() - start_time_.value();
        ext_authz_duration_value.set_number_value(
            std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
        (*response->dynamic_metadata.mutable_fields())["ext_authz_duration"] =
            ext_authz_duration_value;
      }
      decoder_callbacks_->streamInfo().setDynamicMetadata("envoy.filters.http.ext_authz",
                                                          response->dynamic_metadata);
    }
  }

  switch (response->status) {
  case CheckStatus::OK: {
    // Any changes to request headers or query parameters can affect how the request is going to be
    // routed. If we are changing the headers we also need to clear the route
    // cache.
    if (config_->clearRouteCache() &&
        shouldClearRouteCache(config_->clearRouteCacheHeaders(), *response)) {
      ENVOY_STREAM_LOG(debug, "ext_authz is clearing route cache", *decoder_callbacks_);
      decoder_callbacks_->downstreamCallbacks()->clearRouteCache();
    }
    // Use this to track if there are any modifications to the request headers.
    bool req_header_mutations = false;
    ENVOY_STREAM_LOG(trace,
                     "ext_authz filter added header(s) to the request:", *decoder_callbacks_);
    for (const auto& [key, value] : response->headers_to_set) {
      CheckResult check_result = validateAndCheckDecoderHeaderMutation(
          Filters::Common::MutationRules::CheckOperation::SET, key, value);
      switch (check_result) {
      case CheckResult::OK:
        ENVOY_STREAM_LOG(trace, "'{}':'{}'", *decoder_callbacks_, key, value);
        request_headers_->setCopy(Http::LowerCaseString(key), value);
        req_header_mutations = true;
        if (!headersWithinLimits(*request_headers_)) {
          stats_.request_header_limits_reached_.inc();
          rejectResponse();
          updateEffect(Effect::MutationRejectedSizeLimitExceeded);
          return;
        }
        break;
      case CheckResult::IGNORE:
        ENVOY_STREAM_LOG(trace, "Ignoring invalid header to set '{}':'{}'.", *decoder_callbacks_,
                         key, value);
        break;
      case CheckResult::FAIL:
        ENVOY_STREAM_LOG(trace, "Rejecting invalid header to set '{}':'{}'.", *decoder_callbacks_,
                         key, value);
        rejectResponse();
        updateEffect(Effect::InvalidMutationRejected);
        return;
      }
    }
    for (const auto& [key, value] : response->headers_to_add) {
      CheckResult check_result = validateAndCheckDecoderHeaderMutation(
          Filters::Common::MutationRules::CheckOperation::SET, key, value);
      switch (check_result) {
      case CheckResult::OK:
        ENVOY_STREAM_LOG(trace, "'{}':'{}'", *decoder_callbacks_, key, value);
        request_headers_->addCopy(Http::LowerCaseString(key), value);
        req_header_mutations = true;
        if (!headersWithinLimits(*request_headers_)) {
          stats_.request_header_limits_reached_.inc();
          rejectResponse();
          updateEffect(Effect::MutationRejectedSizeLimitExceeded);
          return;
        }
        break;
      case CheckResult::IGNORE:
        ENVOY_STREAM_LOG(trace, "Ignoring invalid header to add '{}':'{}'.", *decoder_callbacks_,
                         key, value);
        break;
      case CheckResult::FAIL:
        ENVOY_STREAM_LOG(trace, "Rejecting invalid header to add '{}':'{}'.", *decoder_callbacks_,
                         key, value);
        rejectResponse();
        updateEffect(Effect::InvalidMutationRejected);
        return;
      }
    }
    for (const auto& [key, value] : response->headers_to_append) {
      CheckResult check_result = validateAndCheckDecoderHeaderMutation(
          Filters::Common::MutationRules::CheckOperation::APPEND, key, value);
      switch (check_result) {
      case CheckResult::OK: {
        ENVOY_STREAM_LOG(trace, "'{}':'{}'", *decoder_callbacks_, key, value);
        Http::LowerCaseString lowercase_key(key);
        const auto header_to_modify = request_headers_->get(lowercase_key);
        // TODO(dio): Add a flag to allow appending non-existent headers, without setting it
        // first (via `headers_to_add`). For example, given:
        // 1. Original headers {"original": "true"}
        // 2. Response headers from the authorization servers {{"append": "1"}, {"append":
        // "2"}}
        //
        // Currently it is not possible to add {{"append": "1"}, {"append": "2"}} (the
        // intended combined headers: {{"original": "true"}, {"append": "1"}, {"append":
        // "2"}}) to the request to upstream server by only sets `headers_to_append`.
        if (!header_to_modify.empty()) {
          ENVOY_STREAM_LOG(trace, "'{}':'{}'", *decoder_callbacks_, key, value);
          // The current behavior of appending is by combining entries with the same key,
          // into one entry. The value of that combined entry is separated by ",".
          // TODO(dio): Consider to use addCopy instead.
          request_headers_->appendCopy(lowercase_key, value);
          req_header_mutations = true;
          if (!headersWithinLimits(*request_headers_)) {
            stats_.request_header_limits_reached_.inc();
            rejectResponse();
            updateEffect(Effect::MutationRejectedSizeLimitExceeded);
            return;
          }
        }
        break;
      }
      case CheckResult::IGNORE:
        ENVOY_STREAM_LOG(trace, "Ignoring invalid header to append '{}':'{}'.", *decoder_callbacks_,
                         key, value);
        break;
      case CheckResult::FAIL:
        ENVOY_STREAM_LOG(trace, "Rejecting invalid header to append '{}':'{}'.",
                         *decoder_callbacks_, key, value);
        rejectResponse();
        updateEffect(Effect::InvalidMutationRejected);
        return;
      }
    }

    ENVOY_STREAM_LOG(trace,
                     "ext_authz filter removed header(s) from the request:", *decoder_callbacks_);
    for (const auto& key : response->headers_to_remove) {
      // If the response contains an invalid header to remove, it's the same as trying to remove a
      // header that doesn't exist, so just ignore it.
      if (config_->validateMutations() && !Http::HeaderUtility::headerNameIsValid(key)) {
        ENVOY_STREAM_LOG(trace, "Ignoring invalid header removal '{}'.", *decoder_callbacks_, key);
        continue;
      }
      // We don't allow removing any :-prefixed headers, nor Host, as removing them would make the
      // request malformed. checkDecoderHeaderMutation also performs this check, however, so only
      // perform this check explicitly if decoder header mutation rules is empty.
      if (!config_->hasDecoderHeaderMutationRules() &&
          !Http::HeaderUtility::isRemovableHeader(key)) {
        ENVOY_STREAM_LOG(trace, "Ignoring invalid header removal '{}'.", *decoder_callbacks_, key);
        continue;
      }
      // Check header mutation is valid according to configured decoder header mutation rules.
      Http::LowerCaseString lowercase_key(key);
      switch (config_->checkDecoderHeaderMutation(CheckOperation::REMOVE, lowercase_key,
                                                  EMPTY_STRING)) {
      case CheckResult::OK:
        ENVOY_STREAM_LOG(trace, "'{}'", *decoder_callbacks_, key);
        request_headers_->remove(lowercase_key);
        req_header_mutations = true;
        if (!headersWithinLimits(*request_headers_)) {
          stats_.request_header_limits_reached_.inc();
          rejectResponse();
          updateEffect(Effect::MutationRejectedSizeLimitExceeded);
          return;
        }
        break;
      case CheckResult::IGNORE:
        ENVOY_STREAM_LOG(trace, "Ignoring disallowed header removal '{}'.", *decoder_callbacks_,
                         key);
        break;
      case CheckResult::FAIL:
        ENVOY_STREAM_LOG(trace, "Rejecting disallowed header removal '{}'.", *decoder_callbacks_,
                         key);
        rejectResponse();
        updateEffect(Effect::InvalidMutationRejected);
        return;
      }
    }
    if (req_header_mutations) {
      updateEffect(Effect::MutationApplied);
    }

    if (!response->response_headers_to_add.empty()) {
      ENVOY_STREAM_LOG(trace, "ext_authz filter saving {} header(s) to add to the response:",
                       *decoder_callbacks_, response->response_headers_to_add.size());
      for (const auto& [key, value] : response->response_headers_to_add) {
        if (config_->validateMutations() && (!Http::HeaderUtility::headerNameIsValid(key) ||
                                             !Http::HeaderUtility::headerValueIsValid(value))) {
          ENVOY_STREAM_LOG(trace, "Rejected invalid header '{}':'{}'.", *decoder_callbacks_, key,
                           value);
          rejectResponse();
          return;
        }
      }
      response_headers_to_add_ = Http::HeaderVector{response->response_headers_to_add.begin(),
                                                    response->response_headers_to_add.end()};
    }

    if (!response->response_headers_to_set.empty()) {
      ENVOY_STREAM_LOG(trace, "ext_authz filter saving {} header(s) to set to the response:",
                       *decoder_callbacks_, response->response_headers_to_set.size());
      for (const auto& [key, value] : response->response_headers_to_set) {
        if (config_->validateMutations() && (!Http::HeaderUtility::headerNameIsValid(key) ||
                                             !Http::HeaderUtility::headerValueIsValid(value))) {
          ENVOY_STREAM_LOG(trace, "Rejected invalid header '{}':'{}'.", *decoder_callbacks_, key,
                           value);
          rejectResponse();
          return;
        }
      }
      response_headers_to_set_ = Http::HeaderVector{response->response_headers_to_set.begin(),
                                                    response->response_headers_to_set.end()};
    }

    if (!response->response_headers_to_add_if_absent.empty()) {
      ENVOY_STREAM_LOG(trace, "ext_authz filter saving {} header(s) to add to the response:",
                       *decoder_callbacks_, response->response_headers_to_add_if_absent.size());
      for (const auto& [key, value] : response->response_headers_to_add_if_absent) {
        if (config_->validateMutations() && (!Http::HeaderUtility::headerNameIsValid(key) ||
                                             !Http::HeaderUtility::headerValueIsValid(value))) {
          ENVOY_STREAM_LOG(trace, "Rejected invalid header '{}':'{}'.", *decoder_callbacks_, key,
                           value);
          rejectResponse();
          return;
        }
      }
      response_headers_to_add_if_absent_ =
          Http::HeaderVector{response->response_headers_to_add_if_absent.begin(),
                             response->response_headers_to_add_if_absent.end()};
    }

    if (!response->response_headers_to_overwrite_if_exists.empty()) {
      ENVOY_STREAM_LOG(trace, "ext_authz filter saving {} header(s) to set to the response:",
                       *decoder_callbacks_,
                       response->response_headers_to_overwrite_if_exists.size());
      for (const auto& [key, value] : response->response_headers_to_overwrite_if_exists) {
        if (config_->validateMutations() && (!Http::HeaderUtility::headerNameIsValid(key) ||
                                             !Http::HeaderUtility::headerValueIsValid(value))) {
          ENVOY_STREAM_LOG(trace, "Rejected invalid header '{}':'{}'.", *decoder_callbacks_, key,
                           value);
          rejectResponse();
          return;
        }
      }
      response_headers_to_overwrite_if_exists_ =
          Http::HeaderVector{response->response_headers_to_overwrite_if_exists.begin(),
                             response->response_headers_to_overwrite_if_exists.end()};
    }

    auto status_or_query_parameters =
        modifyQueryParameters(*request_headers_, response->query_parameters_to_set,
                              response->query_parameters_to_remove, config_->validateMutations());
    if (!status_or_query_parameters.ok()) {
      ENVOY_STREAM_LOG(trace, "Rejected query parameter mutations: {}", *decoder_callbacks_,
                       status_or_query_parameters.status().message());
      rejectResponse();
      updateEffect(Effect::InvalidMutationRejected);
      return;
    }

    auto& modified_query_parameters = status_or_query_parameters.value();
    if (modified_query_parameters.has_value()) {
      const auto new_path =
          modified_query_parameters->replaceQueryString(request_headers_->Path()->value());
      ENVOY_STREAM_LOG(
          trace, "ext_authz filter modified query parameter(s), using new path for request: {}",
          *decoder_callbacks_, new_path);
      request_headers_->setPath(new_path);
      if (!headersWithinLimits(*request_headers_)) {
        stats_.request_header_limits_reached_.inc();
        updateEffect(Effect::MutationRejectedSizeLimitExceeded);
        rejectResponse();
        return;
      }
    }

    if (cluster_) {
      config_->incCounter(cluster_->statsScope(), config_->ext_authz_ok_);
    }
    if (config_->shadowMode()) {
      setShadowFilterState(*response);
    }
    stats_.ok_.inc();
    insertIntoCache();
    continueDecoding();
    break;
  }

  case CheckStatus::Denied: {
    ENVOY_STREAM_LOG(trace, "ext_authz filter rejected the request. Response status code: '{}'",
                     *decoder_callbacks_, enumToInt(response->status_code));
    stats_.denied_.inc();

    if (cluster_) {
      config_->incCounter(cluster_->statsScope(), config_->ext_authz_denied_);
      if (config_->chargeClusterResponseStats()) {
        Http::CodeStats::ResponseStatInfo info{config_->scope(),
                                               cluster_->statsScope(),
                                               empty_stat_name,
                                               enumToInt(response->status_code),
                                               true,
                                               empty_stat_name,
                                               empty_stat_name,
                                               empty_stat_name,
                                               empty_stat_name,
                                               empty_stat_name,
                                               false};
        config_->httpContext().codeStats().chargeResponseStat(info, false);
      }
    }

    // In shadow mode, set the dynamic metadata and continue without sending a local reply.
    if (config_->shadowMode()) {
      setShadowFilterState(*response);
      insertIntoCache();
      continueDecoding();
      break;
    }

    // Check headers are valid.
    if (config_->validateMutations()) {
      for (const auto& [key, value] : response->headers_to_set) {
        if (!Http::HeaderUtility::headerNameIsValid(key) ||
            !Http::HeaderUtility::headerValueIsValid(value)) {
          ENVOY_STREAM_LOG(trace, "Rejected invalid header '{}':'{}'.", *decoder_callbacks_, key,
                           value);
          rejectResponse();
          return;
        }
      }
    }

    if (config_->maxDeniedResponseBodyBytes() > 0 &&
        response->body.length() > config_->maxDeniedResponseBodyBytes()) {
      ENVOY_STREAM_LOG(
          trace, "ext_authz filter is truncating the response body from {} to {} bytes.",
          *decoder_callbacks_, response->body.length(), config_->maxDeniedResponseBodyBytes());
      response->body.resize(config_->maxDeniedResponseBodyBytes());
    }

    insertIntoCache();

    // setResponseFlag must be called before sendLocalReply
    decoder_callbacks_->streamInfo().setResponseFlag(
        StreamInfo::CoreResponseFlag::UnauthorizedExternalService);
    decoder_callbacks_->sendLocalReply(
        response->status_code, response->body,
        [&headers = response->headers_to_set, &callbacks = *decoder_callbacks_,
         this](Http::HeaderMap& response_headers) -> void {
          ENVOY_STREAM_LOG(trace,
                           "ext_authz filter added header(s) to the local response:", callbacks);
          // Firstly, remove all headers requested by the ext_authz filter, to ensure that they will
          // override existing headers.
          for (const auto& [key, _] : headers) {
            response_headers.remove(Http::LowerCaseString(key));
          }
          // Then set all of the requested headers, allowing the same header to be set multiple
          // times, e.g. `Set-Cookie`.
          for (const auto& [key, value] : headers) {
            if (config_->enforceResponseHeaderLimits() &&
                response_headers.size() >= response_headers.maxHeadersCount()) {
              stats_.omitted_response_headers_.inc();
              ENVOY_LOG_EVERY_POW_2(
                  warn,
                  "Some ext_authz response headers weren't added because the header map was full.");
              break;
            }
            ENVOY_STREAM_LOG(trace, " '{}':'{}'", callbacks, key, value);
            response_headers.addCopy(Http::LowerCaseString(key), value);
          }
        },
        std::nullopt, Filters::Common::ExtAuthz::ResponseCodeDetails::get().AuthzDenied);
    break;
  }

  case CheckStatus::Error: {
    if (cluster_) {
      config_->incCounter(cluster_->statsScope(), config_->ext_authz_error_);
    }
    stats_.error_.inc();

    // In shadow mode, always continue on error (equivalent to forced fail-open).
    if (config_->shadowMode()) {
      setShadowFilterState(*response);
      continueDecoding();
      break;
    }

    // Validate error response headers and clear custom attributes if invalid.
    validateAndClearInvalidErrorResponseAttributes(response);

    // Apply max_denied_response_body_bytes limit to error response body as well.
    if (config_->maxDeniedResponseBodyBytes() > 0 &&
        response->body.length() > config_->maxDeniedResponseBodyBytes()) {
      ENVOY_STREAM_LOG(
          trace, "ext_authz filter is truncating the error response body from {} to {} bytes.",
          *decoder_callbacks_, response->body.length(), config_->maxDeniedResponseBodyBytes());
      response->body.resize(config_->maxDeniedResponseBodyBytes());
    }

    if (config_->failureModeAllow()) {
      ENVOY_STREAM_LOG(trace, "ext_authz filter allowed the request with error",
                       *decoder_callbacks_);
      stats_.failure_mode_allowed_.inc();
      if (config_->emitFilterStateStats() && logging_info_ != nullptr) {
        logging_info_->setFailedOpen();
      }
      if (cluster_) {
        config_->incCounter(cluster_->statsScope(), config_->ext_authz_failure_mode_allowed_);
      }
      if (config_->failureModeAllowHeaderAdd()) {
        request_headers_->addReferenceKey(
            Filters::Common::ExtAuthz::Headers::get().EnvoyAuthFailureModeAllowed, "true");
      }
      continueDecoding();
    } else {
      // Use custom status code from error_response if provided, otherwise use status_on_error.
      // Status code 0 means not set.
      const Http::Code status_code = response->status_code != zeroHttpCode()
                                         ? response->status_code
                                         : config_->statusOnError();
      ENVOY_STREAM_LOG(
          trace, "ext_authz filter rejected the request with an error. Response status code: {}",
          *decoder_callbacks_, enumToInt(status_code));
      decoder_callbacks_->streamInfo().setResponseFlag(
          StreamInfo::CoreResponseFlag::UnauthorizedExternalService);

      decoder_callbacks_->sendLocalReply(
          status_code, response->body,
          [&headers_to_set = response->headers_to_set,
           &headers_to_append = response->headers_to_append,
           this](Http::HeaderMap& response_headers) -> void {
            addErrorResponseHeaders(response_headers, headers_to_set, headers_to_append);
          },
          std::nullopt, Filters::Common::ExtAuthz::ResponseCodeDetails::get().AuthzError);
    }
    break;
  }
  }
}

void Filter::responseHeaderLimitsReached() {
  const Http::Code status = Http::Code::InternalServerError;
  ENVOY_LOG_EVERY_POW_2(warn,
                        "ext_authz filter couldn't add all response header mutations. "
                        "Sending local reply with response status code: {}",
                        enumToInt(status));
  stats_.response_header_limits_reached_.inc();
  encoder_callbacks_->streamInfo().setResponseFlag(
      StreamInfo::CoreResponseFlag::UnauthorizedExternalService);
  encoder_callbacks_->sendLocalReply(
      status, EMPTY_STRING, nullptr, std::nullopt,
      Filters::Common::ExtAuthz::ResponseCodeDetails::get().AuthzInvalid);
}

void Filter::rejectResponse() {
  const Http::Code status = Http::Code::InternalServerError;
  ENVOY_STREAM_LOG(trace, "ext_authz filter invalidated the response. Response status code: {}",
                   *decoder_callbacks_, enumToInt(status));
  if (cluster_) {
    config_->incCounter(cluster_->statsScope(), config_->ext_authz_invalid_);
  }
  stats_.invalid_.inc();
  decoder_callbacks_->streamInfo().setResponseFlag(
      StreamInfo::CoreResponseFlag::UnauthorizedExternalService);
  decoder_callbacks_->sendLocalReply(
      status, EMPTY_STRING, nullptr, std::nullopt,
      Filters::Common::ExtAuthz::ResponseCodeDetails::get().AuthzInvalid);
}

bool Filter::isBufferFull(uint64_t num_bytes_processing) const {
  if (!allow_partial_message_) {
    return false;
  }

  uint64_t num_bytes_buffered = num_bytes_processing;
  const auto* buffer = decoder_callbacks_->decodingBuffer();
  if (buffer != nullptr) {
    num_bytes_buffered += buffer->length();
  }

  return num_bytes_buffered >= max_request_bytes_;
}

void Filter::continueDecoding() {
  // After sending the check request, we don't need to buffer the data anymore.
  buffer_data_ = false;

  filter_return_ = FilterReturn::ContinueDecoding;
  if (!initiating_call_) {
    decoder_callbacks_->continueDecoding();
  }
}

Filter::PerRouteFlags Filter::getPerRouteFlags(OptRef<const Router::Route> route) const {
  if (!route) {
    return PerRouteFlags{true /*skip_check_*/, defaultCheckSettings()};
  }

  const auto* specific_check_settings =
      Http::Utility::resolveMostSpecificPerFilterConfig<FilterConfigPerRoute>(decoder_callbacks_);
  if (specific_check_settings != nullptr) {
    return PerRouteFlags{specific_check_settings->disabled(),
                         specific_check_settings->checkSettings()};
  }

  return PerRouteFlags{false /*skip_check_*/, defaultCheckSettings()};
}

bool Filter::validateAndClearInvalidErrorResponseAttributes(
    Filters::Common::ExtAuthz::ResponsePtr& response) {
  if (!config_->validateMutations()) {
    return true;
  }

  // Validate headers_to_set.
  for (const auto& [key, value] : response->headers_to_set) {
    if (!Http::HeaderUtility::headerNameIsValid(key) ||
        !Http::HeaderUtility::headerValueIsValid(value)) {
      ENVOY_STREAM_LOG(trace, "Rejected invalid error header '{}':'{}'.", *decoder_callbacks_, key,
                       value);
      ENVOY_STREAM_LOG(info,
                       "Custom error response from ext_authz will be ignored due to invalid "
                       "header. Falling back to generic error response.",
                       *decoder_callbacks_);
      // Fall back to generic error by clearing all custom attributes.
      response->headers_to_set.clear();
      response->headers_to_append.clear();
      response->body.clear();
      response->status_code = zeroHttpCode(); // Clear custom status.
      return false;
    }
  }

  // Validate headers_to_append.
  for (const auto& [key, value] : response->headers_to_append) {
    if (!Http::HeaderUtility::headerNameIsValid(key) ||
        !Http::HeaderUtility::headerValueIsValid(value)) {
      ENVOY_STREAM_LOG(trace, "Rejected invalid error header '{}':'{}'.", *decoder_callbacks_, key,
                       value);
      ENVOY_STREAM_LOG(info,
                       "Custom error response from ext_authz will be ignored due to invalid "
                       "header. Falling back to generic error response.",
                       *decoder_callbacks_);
      // Fall back to generic error by clearing all custom attributes.
      response->headers_to_set.clear();
      response->headers_to_append.clear();
      response->body.clear();
      response->status_code = zeroHttpCode(); // Clear custom status.
      return false;
    }
  }

  return true;
}

bool Filter::canAddResponseHeader(Http::HeaderMap& response_headers) {
  if (config_->enforceResponseHeaderLimits() &&
      response_headers.size() >= response_headers.maxHeadersCount()) {
    stats_.omitted_response_headers_.inc();
    ENVOY_LOG_EVERY_POW_2(warn, "Some ext_authz error response headers weren't added because the "
                                "header map was full.");
    return false;
  }
  return true;
}

void Filter::addErrorResponseHeaders(
    Http::HeaderMap& response_headers,
    const std::vector<std::pair<std::string, std::string>>& headers_to_set,
    const std::vector<std::pair<std::string, std::string>>& headers_to_append) {
  ENVOY_STREAM_LOG(trace,
                   "ext_authz filter added header(s) to the error response:", *decoder_callbacks_);

  // First, handle headers_to_set which should override existing headers.
  for (const auto& [key, _] : headers_to_set) {
    response_headers.remove(Http::LowerCaseString(key));
  }
  for (const auto& [key, value] : headers_to_set) {
    if (!canAddResponseHeader(response_headers)) {
      break;
    }
    ENVOY_STREAM_LOG(trace, " '{}':'{}'", *decoder_callbacks_, key, value);
    response_headers.addCopy(Http::LowerCaseString(key), value);
  }

  // Then, handle headers_to_append which should append to existing headers.
  for (const auto& [key, value] : headers_to_append) {
    if (!canAddResponseHeader(response_headers)) {
      break;
    }
    ENVOY_STREAM_LOG(trace, " '{}':'{}'", *decoder_callbacks_, key, value);
    response_headers.addCopy(Http::LowerCaseString(key), value);
  }
}

void ShadowDecisionObject::populateProto(ShadowDecisionProto& msg) const {
  msg.set_check_result(check_result_);
  if (status_code_ != zeroHttpCode()) {
    msg.set_status_code(static_cast<uint32_t>(status_code_));
  }
  for (const auto& [key, value] : response_headers_) {
    auto* hv = msg.add_response_headers();
    hv->set_key(key);
    // Proto3 string fields reject non-UTF-8 bytes during JSON serialization, so encode
    // non-UTF-8 header values in raw_value instead.
    if (utf8_range::IsStructurallyValid(value)) {
      hv->set_value(value);
    } else {
      hv->set_raw_value(value);
    }
  }
}

ProtobufTypes::MessagePtr ShadowDecisionObject::serializeAsProto() const {
  auto msg = std::make_unique<ShadowDecisionProto>();
  populateProto(*msg);
  return msg;
}

std::optional<std::string> ShadowDecisionObject::serializeAsString() const {
  ShadowDecisionProto msg;
  populateProto(msg);
  return MessageUtil::getJsonStringFromMessageOrError(msg);
}

void Filter::setShadowFilterState(Filters::Common::ExtAuthz::Response& response) {
  using Filters::Common::ExtAuthz::CheckStatus;
  using ShadowDecisionProto = envoy::extensions::filters::http::ext_authz::v3::ShadowDecision;

  ShadowDecisionProto::CheckResult check_result = ShadowDecisionProto::UNSPECIFIED;
  Http::Code status_code{};
  Filters::Common::ExtAuthz::UnsafeHeaderVector response_headers;

  switch (response.status) {
  case CheckStatus::OK:
    check_result = ShadowDecisionProto::OK;
    status_code = Http::Code::OK;
    break;
  case CheckStatus::Denied:
    check_result = ShadowDecisionProto::DENIED;
    status_code = response.status_code;
    response_headers = std::move(response.headers_to_set);
    stats_.shadow_denied_.inc();
    break;
  case CheckStatus::Error:
    check_result = ShadowDecisionProto::ERROR;
    status_code =
        response.status_code != zeroHttpCode() ? response.status_code : config_->statusOnError();
    stats_.shadow_error_.inc();
    break;
  default:                                                       // LCOV_EXCL_LINE
    IS_ENVOY_BUG("unexpected CheckStatus value in shadow mode"); // LCOV_EXCL_LINE
    return;                                                      // LCOV_EXCL_LINE
  }

  auto object = std::make_shared<ShadowDecisionObject>(check_result, status_code,
                                                       std::move(response_headers));

  // Suffix the key with ".shadow" so it doesn't collide with ExtAuthzLoggingInfo, which
  // already uses the filter's configured name as its FilterState key (with a different lifespan).
  decoder_callbacks_->streamInfo().filterState()->setData(
      absl::StrCat(decoder_callbacks_->filterConfigName(), ".shadow"), std::move(object),
      StreamInfo::FilterState::LifeSpan::FilterChain);
}

} // namespace ExtAuthz
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy

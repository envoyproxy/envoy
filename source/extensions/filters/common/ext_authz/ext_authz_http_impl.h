#pragma once

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/extensions/filters/http/ext_authz/v3/ext_authz.pb.h"
#include "envoy/router/router.h"
#include "envoy/service/auth/v3/external_auth.pb.h"
#include "envoy/tracing/tracer.h"
#include "envoy/type/matcher/v3/string.pb.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/common/logger.h"
#include "source/common/router/header_parser.h"
#include "source/extensions/filters/common/ext_authz/check_request_utils.h"
#include "source/extensions/filters/common/ext_authz/ext_authz.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace ExtAuthz {

/**
 * HTTP client configuration for the HTTP authorization (ext_authz) filter.
 */
class ClientConfig {
public:
  ClientConfig(const envoy::extensions::filters::http::ext_authz::v3::ExtAuthz& config,
               uint32_t timeout, absl::string_view path_prefix,
               Server::Configuration::CommonFactoryContext& context);

  // Build config directly from HttpService without constructing a temporary ExtAuthz.
  ClientConfig(const envoy::extensions::filters::http::ext_authz::v3::HttpService& http_service,
               bool encode_raw_headers, uint32_t timeout,
               Server::Configuration::CommonFactoryContext& context, bool emit_client_span = true);

  /**
   * Returns the name of the authorization cluster.
   */
  const std::string& cluster() { return cluster_name_; }

  /**
   * Returns the authorization request path prefix.
   */
  const std::string& pathPrefix() { return path_prefix_; }

  /**
   * Returns the authorization request path override (replaces path entirely when set).
   */
  const std::string& pathOverride() { return path_override_; }

  /**
   * Returns whether a 5xx authorization response is sent to the client with its status code, body
   * and allowed client headers instead of the filter's status_on_error.
   */
  bool propagateErrorResponse() const { return propagate_error_response_; }

  /**
   * Returns authorization request timeout.
   */
  const std::chrono::milliseconds& timeout() const { return timeout_; }

  /**
   * Returns a list of matchers used for selecting the authorization response headers that
   * should be send back to the client.
   */
  const MatcherSharedPtr& clientHeaderMatchers() const { return client_header_matchers_; }

  /**
   * Returns a list of matchers used for selecting the authorization response headers that
   * should be send back to the client on a successful (i.e. non-denied) response.
   */
  const MatcherSharedPtr& clientHeaderOnSuccessMatchers() const {
    return client_header_on_success_matchers_;
  }

  /**
   * Returns a list of matchers used for selecting the headers to emit as dynamic metadata.
   */
  const MatcherSharedPtr& dynamicMetadataMatchers() const { return to_dynamic_metadata_matchers_; }

  /**
   * Returns a list of matchers used for selecting the authorization response headers that
   * should be send to an the upstream server.
   */
  const MatcherSharedPtr& upstreamHeaderMatchers() const { return upstream_header_matchers_; }

  /**
   * Returns a list of matchers used for selecting the authorization response headers that
   * should be sent to the upstream server. The same header keys will be appended, instead of
   * be replaced.
   */
  const MatcherSharedPtr& upstreamHeaderToAppendMatchers() const {
    return upstream_header_to_append_matchers_;
  }

  /**
   * Returns the name used for tracing.
   */
  const std::string& tracingName() { return tracing_name_; }

  /**
   * Returns the configured request header parser.
   */
  const Router::HeaderParser& requestHeaderParser() const { return *request_headers_parser_; }

  /**
   * Returns whether or not to encode raw headers (i.e. use headers_map instead of headers field).
   */
  bool encodeRawHeaders() const { return encode_raw_headers_; }

  /**
   * Returns the retry policy for the authorization service.
   */
  const Router::RetryPolicyConstSharedPtr& retryPolicy() const { return retry_policy_; }

  /**
   * Returns whether to emit client span.
   */
  bool emitClientSpan() const { return emit_client_span_; }

private:
  static MatcherSharedPtr toClientMatchers(const envoy::type::matcher::v3::ListStringMatcher& list,
                                           Server::Configuration::CommonFactoryContext& context);
  static MatcherSharedPtr
  toClientMatchersOnSuccess(const envoy::type::matcher::v3::ListStringMatcher& list,
                            Server::Configuration::CommonFactoryContext& context);
  static MatcherSharedPtr
  toDynamicMetadataMatchers(const envoy::type::matcher::v3::ListStringMatcher& list,
                            Server::Configuration::CommonFactoryContext& context);
  static MatcherSharedPtr
  toUpstreamMatchers(const envoy::type::matcher::v3::ListStringMatcher& list,
                     Server::Configuration::CommonFactoryContext& context);

  const MatcherSharedPtr request_header_matchers_;
  const MatcherSharedPtr client_header_matchers_;
  const MatcherSharedPtr client_header_on_success_matchers_;
  const MatcherSharedPtr to_dynamic_metadata_matchers_;
  const MatcherSharedPtr upstream_header_matchers_;
  const MatcherSharedPtr upstream_header_to_append_matchers_;
  const std::string cluster_name_;
  const std::chrono::milliseconds timeout_;
  const std::string path_prefix_;
  const std::string path_override_;
  const bool propagate_error_response_;
  const std::string tracing_name_;
  Router::HeaderParserPtr request_headers_parser_;
  const bool encode_raw_headers_;
  const Router::RetryPolicyConstSharedPtr retry_policy_;
  const bool emit_client_span_;
};

using ClientConfigSharedPtr = std::shared_ptr<ClientConfig>;

/**
 * This client implementation is used when the Ext_Authz filter needs to communicate with an
 * HTTP authorization server. Unlike the gRPC client that allows the server to define the
 * response object, in the HTTP client, all headers and body provided in the response are
 * dispatched to the downstream, and some headers to the upstream. The HTTP client also allows
 * setting a path prefix witch is not available for gRPC.
 */
class RawHttpClientImpl : public Client,
                          public Http::AsyncClient::Callbacks,
                          Logger::Loggable<Logger::Id::config> {
public:
  explicit RawHttpClientImpl(Upstream::ClusterManager& cm, ClientConfigSharedPtr config);
  ~RawHttpClientImpl() override;

  // ExtAuthz::Client
  void cancel() override;
  void check(RequestCallbacks& callbacks, const envoy::service::auth::v3::CheckRequest& request,
             Tracing::Span& parent_span, const StreamInfo::StreamInfo& stream_info) override;

  // Http::AsyncClient::Callbacks
  void onSuccess(const Http::AsyncClient::Request&, Http::ResponseMessagePtr&& message) override;
  void onFailure(const Http::AsyncClient::Request&,
                 Http::AsyncClient::FailureReason reason) override;
  void onBeforeFinalizeUpstreamSpan(Tracing::Span& span,
                                    const Http::ResponseHeaderMap* response_headers) override;

private:
  ResponsePtr toResponse(Http::ResponseMessagePtr message,
                         const Http::AsyncClient::Request& request);
  bool propagateErrorResponse(const Http::AsyncClient::Request& request) const;

  Upstream::ClusterManager& cm_;
  ClientConfigSharedPtr config_;
  Http::AsyncClient::Request* request_{};
  RequestCallbacks* callbacks_{};
};

} // namespace ExtAuthz
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy

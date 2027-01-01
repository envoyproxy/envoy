#include "source/common/http/conn_manager_utility.h"

#include <atomic>
#include <cstdint>
#include <string>

#include "envoy/type/v3/percent.pb.h"

#include "source/common/common/empty_string.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/utility.h"
#include "source/common/http/conn_manager_config.h"
#include "source/common/http/forward_client_cert.h"
#include "source/common/http/header_utility.h"
#include "source/common/http/headers.h"
#include "source/common/http/http1/codec_impl.h"
#include "source/common/http/http2/codec_impl.h"
#include "source/common/http/matching/data_impl.h"
#include "source/common/http/path_utility.h"
#include "source/common/http/utility.h"
#include "source/common/json/json_streamer.h"
#include "source/common/matcher/matcher.h"
#include "source/common/network/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stream_info/utility.h"
#include "source/common/tracing/http_tracer_impl.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"

namespace Envoy {
namespace Http {
namespace {

absl::string_view getScheme(absl::string_view forwarded_proto, bool is_ssl) {
  if (Utility::schemeIsValid(forwarded_proto)) {
    return forwarded_proto;
  }
  return is_ssl ? Headers::get().SchemeValues.Https : Headers::get().SchemeValues.Http;
}

// Determines the scheme (http/https) based on PROXY protocol destination port if configured,
// otherwise falls back to connection's TLS status.
absl::string_view getSchemeFromProxyProtocolOrConnection(const Network::Connection& connection,
                                                         const ConnectionManagerConfig& config) {
  const auto& https_ports = config.httpsDestinationPorts();
  const auto& http_ports = config.httpDestinationPorts();

  // If the feature is configured and the local address was restored from PROXY protocol,
  // try to infer the scheme from the destination port.
  if ((!https_ports.empty() || !http_ports.empty()) &&
      connection.connectionInfoProvider().localAddressRestored()) {
    const Envoy::Network::Address::Ip* ip =
        connection.connectionInfoProvider().localAddress()->ip();
    if (ip != nullptr) {
      uint32_t port = ip->port();
      if (https_ports.contains(port)) {
        return Headers::get().SchemeValues.Https;
      }
      if (http_ports.contains(port)) {
        return Headers::get().SchemeValues.Http;
      }
    }
  }

  // Fall back to connection's TLS status.
  return connection.ssl() ? Headers::get().SchemeValues.Https : Headers::get().SchemeValues.Http;
}

} // namespace
std::string ConnectionManagerUtility::determineNextProtocol(Network::Connection& connection,
                                                            const Buffer::Instance& data) {
  std::string next_protocol = connection.nextProtocol();
  if (!next_protocol.empty()) {
    return next_protocol;
  }

  // See if the data we have so far shows the HTTP/2 prefix. We ignore the case where someone sends
  // us the first few bytes of the HTTP/2 prefix since in all public cases we use SSL/ALPN. For
  // internal cases this should practically never happen.
  if (data.startsWith(Http2::CLIENT_MAGIC_PREFIX)) {
    return Utility::AlpnNames::get().Http2;
  }

  return "";
}

ServerConnectionPtr ConnectionManagerUtility::autoCreateCodec(
    Network::Connection& connection, const Buffer::Instance& data,
    ServerConnectionCallbacks& callbacks, Stats::Scope& scope, Random::RandomGenerator& random,
    Http1::CodecStats::AtomicPtr& http1_codec_stats,
    Http2::CodecStats::AtomicPtr& http2_codec_stats, const Http1Settings& http1_settings,
    const envoy::config::core::v3::Http2ProtocolOptions& http2_options,
    uint32_t max_request_headers_kb, uint32_t max_request_headers_count,
    envoy::config::core::v3::HttpProtocolOptions::HeadersWithUnderscoresAction
        headers_with_underscores_action,
    Server::OverloadManager& overload_manager, Runtime::Loader& runtime) {
  if (determineNextProtocol(connection, data) == Utility::AlpnNames::get().Http2) {
    Http2::CodecStats& stats = Http2::CodecStats::atomicGet(http2_codec_stats, scope);
    return std::make_unique<Http2::ServerConnectionImpl>(
        connection, callbacks, stats, random, http2_options, max_request_headers_kb,
        max_request_headers_count, headers_with_underscores_action, overload_manager, runtime);
  } else {
    Http1::CodecStats& stats = Http1::CodecStats::atomicGet(http1_codec_stats, scope);
    return std::make_unique<Http1::ServerConnectionImpl>(
        connection, stats, callbacks, http1_settings, max_request_headers_kb,
        max_request_headers_count, headers_with_underscores_action, overload_manager);
  }
}

void ConnectionManagerUtility::appendXff(RequestHeaderMap& request_headers,
                                         Network::Connection& connection,
                                         ConnectionManagerConfig& config) {
  if (Network::Utility::isLoopbackAddress(*connection.connectionInfoProvider().remoteAddress())) {
    Utility::appendXff(request_headers, config.localAddress());
  } else {
    Utility::appendXff(request_headers, *connection.connectionInfoProvider().remoteAddress());
  }
}

ConnectionManagerUtility::MutateRequestHeadersResult ConnectionManagerUtility::mutateRequestHeaders(
    RequestHeaderMap& request_headers, Network::Connection& connection,
    ConnectionManagerConfig& config, const Router::Config& route_config,
    const LocalInfo::LocalInfo& local_info, const StreamInfo::StreamInfo& stream_info) {

  for (const auto& extension : config.earlyHeaderMutationExtensions()) {
    if (!extension->mutate(request_headers, stream_info)) {
      break;
    }
  }

  // If this is a Upgrade request, do not remove the Connection and Upgrade headers,
  // as we forward them verbatim to the upstream hosts.
  if (!Utility::isUpgrade(request_headers)) {
    request_headers.removeConnection();
    request_headers.removeUpgrade();

    sanitizeTEHeader(request_headers);
  }

  // Clean proxy headers.
  request_headers.removeEnvoyInternalRequest();
  request_headers.removeKeepAlive();
  request_headers.removeProxyConnection();
  request_headers.removeTransferEncoding();

  // Sanitize referer field if exists.
  auto result = request_headers.get(Http::CustomHeaders::get().Referer);
  if (!result.empty()) {
    if (result.size() > 1 || !Utility::isValidRefererValue(result[0]->value().getStringView())) {
      // A request header shouldn't have multiple referer field.
      request_headers.remove(Http::CustomHeaders::get().Referer);
    }
  }

  // If we are "using remote address" this means that we create/append to XFF with our immediate
  // peer. Cases where we don't "use remote address" include trusted double proxy where we expect
  // our peer to have already properly set XFF, etc.
  Network::Address::InstanceConstSharedPtr final_remote_address;
  bool allow_trusted_address_checks = false;
  const uint32_t xff_num_trusted_hops = config.xffNumTrustedHops();

  if (config.useRemoteAddress()) {
    allow_trusted_address_checks = request_headers.ForwardedFor() == nullptr;
    // If there are any trusted proxies in front of this Envoy instance (as indicated by
    // the xff_num_trusted_hops configuration option), get the trusted client address
    // from the XFF before we append to XFF.
    if (xff_num_trusted_hops > 0) {
      final_remote_address =
          Utility::getLastAddressFromXFF(request_headers, xff_num_trusted_hops - 1).address_;
    }
    // If there aren't any trusted proxies in front of this Envoy instance, or there
    // are but they didn't populate XFF properly, the trusted client address is the
    // source address of the immediate downstream's connection to us.
    if (final_remote_address == nullptr) {
      final_remote_address = connection.connectionInfoProvider().remoteAddress();
    }
    if (!config.skipXffAppend()) {
      appendXff(request_headers, connection, config);
    }
    // If the prior hop is not a trusted proxy, overwrite any
    // x-forwarded-proto/x-forwarded-port value it set as untrusted. Alternately if no
    // x-forwarded-proto/x-forwarded-port header exists, add one if configured.
    if (xff_num_trusted_hops == 0 || request_headers.ForwardedProto() == nullptr) {
      request_headers.setReferenceForwardedProto(
          getSchemeFromProxyProtocolOrConnection(connection, config));
    }
    if (config.appendXForwardedPort() &&
        (xff_num_trusted_hops == 0 || request_headers.ForwardedPort() == nullptr)) {
      const Envoy::Network::Address::Ip* ip =
          connection.streamInfo().downstreamAddressProvider().localAddress()->ip();
      if (ip) {
        request_headers.setForwardedPort(ip->port());
      }
    }
  } else {
    // If we are not using remote address, attempt to pull a valid IPv4 or IPv6 address out of XFF
    // or through an extension. An extension might be needed when XFF doesn't work (e.g. an
    // irregular network).
    //
    // If we find one, it will be used as the downstream address for logging. It may or may not be
    // used for determining internal/external status (see below).
    OriginalIPDetectionParams params = {request_headers,
                                        connection.connectionInfoProvider().remoteAddress()};
    for (const auto& detection_extension : config.originalIpDetectionExtensions()) {
      const auto result = detection_extension->detect(params);

      if (result.reject_options.has_value()) {
        return {nullptr, result.reject_options};
      }
      if (!result.skip_xff_append) {
        appendXff(request_headers, connection, config);
      }

      if (result.detected_remote_address) {
        final_remote_address = result.detected_remote_address;
        allow_trusted_address_checks = result.allow_trusted_address_checks;
        break;
      }
    }
  }

  // If the x-forwarded-proto header is not set, set it here, since Envoy uses it for determining
  // scheme and communicating it upstream.
  if (!request_headers.ForwardedProto()) {
    request_headers.setReferenceForwardedProto(
        getSchemeFromProxyProtocolOrConnection(connection, config));
  }

  // Usually, the x-forwarded-port header comes with x-forwarded-proto header. If the
  // x-forwarded-proto header is not set, set it here if append-x-forwarded-port is configured.
  if (config.appendXForwardedPort() && !request_headers.ForwardedPort()) {
    const Envoy::Network::Address::Ip* ip =
        connection.streamInfo().downstreamAddressProvider().localAddress()->ip();
    if (ip) {
      request_headers.setForwardedPort(ip->port());
    }
  }

  if (config.schemeToSet().has_value()) {
    request_headers.setScheme(config.schemeToSet().value());
    request_headers.setForwardedProto(config.schemeToSet().value());
  }

  // If :scheme is not set, sets :scheme based on X-Forwarded-Proto if a valid scheme,
  // else encryption level.
  // X-Forwarded-Proto and :scheme may still differ if different values are sent from downstream.
  if (!request_headers.Scheme()) {
    request_headers.setScheme(
        getScheme(request_headers.getForwardedProtoValue(), connection.ssl() != nullptr));
  }
  request_headers.setScheme(absl::AsciiStrToLower(request_headers.getSchemeValue()));

  // At this point we can determine whether this is an internal or external request. The
  // determination of internal status uses the following:
  // 1) After remote address/XFF appending, the XFF header must contain a *single* address.
  // 2) The single address must be an internal address.
  // 3) If configured to not use remote address, but no XFF header is available, even if the real
  //    remote is internal, the request is considered external.
  // HUGE WARNING: The way we do this is not optimal but is how it worked "from the beginning" so
  //               we can't change it at this point. In the future we will likely need to add
  //               additional inference modes and make this mode legacy.
  const bool internal_request =
      allow_trusted_address_checks && final_remote_address != nullptr &&
      config.internalAddressConfig().isInternalAddress(*final_remote_address);

  // After determining internal request status, if there is no final remote address, due to no XFF,
  // busted XFF, etc., use the direct connection remote address for logging.
  if (final_remote_address == nullptr) {
    final_remote_address = connection.connectionInfoProvider().remoteAddress();
  }

  // Edge request is the request from external clients to front Envoy.
  // Request from front Envoy to the internal service will be treated as not edge request.
  const bool edge_request = !internal_request && config.useRemoteAddress();

  // If internal request, set header and do other internal only modifications.
  if (internal_request) {
    request_headers.setReferenceEnvoyInternalRequest(
        Headers::get().EnvoyInternalRequestValues.True);
  } else {
    cleanInternalHeaders(request_headers, edge_request, route_config.internalOnlyHeaders());
  }

  if (config.userAgent()) {
    request_headers.setEnvoyDownstreamServiceCluster(config.userAgent().value());
    const HeaderEntry* user_agent_header = request_headers.UserAgent();
    if (!user_agent_header || user_agent_header->value().empty()) {
      // Following setReference() is safe because user agent is constant for the life of the
      // listener.
      request_headers.setReferenceUserAgent(config.userAgent().value());
    }

    // TODO(htuch): should this be under the config.userAgent() condition or in the outer scope?
    if (!local_info.nodeName().empty()) {
      // Following setReference() is safe because local info is constant for the life of the server.
      request_headers.setReferenceEnvoyDownstreamServiceNode(local_info.nodeName());
    }
  }

  if (!config.via().empty()) {
    Utility::appendVia(request_headers, config.via());
  }

  // If we are an external request, AND we are "using remote address" (see above), we set
  // x-envoy-external-address since this is our first ingress point into the trusted network.
  if (edge_request && final_remote_address->type() == Network::Address::Type::Ip) {
    request_headers.setEnvoyExternalAddress(final_remote_address->ip()->addressAsString());
  }

  // Generate x-request-id for all edge requests, or if there is none.
  if (config.generateRequestId()) {
    config.requestIDExtension()->set(request_headers, edge_request,
                                     config.preserveExternalRequestId());
  }

  if (connection.connecting() && request_headers.get(Headers::get().EarlyData).empty()) {
    // Add an Early-Data header to indicate that this is a 0-RTT request according to
    // https://datatracker.ietf.org/doc/html/rfc8470#section-5.1.
    HeaderString value;
    value.setCopy("1");
    request_headers.addViaMove(HeaderString(Headers::get().EarlyData), std::move(value));
  }
  mutateXfccRequestHeader(request_headers, stream_info, connection, config);

  return {final_remote_address, std::nullopt};
}

void ConnectionManagerUtility::sanitizeTEHeader(RequestHeaderMap& request_headers) {
  absl::string_view te_header = request_headers.getTEValue();
  if (te_header.empty()) {
    return;
  }

  // If the TE header contains the "trailers" value, set the TE header to "trailers" only.
  std::vector<absl::string_view> te_values = absl::StrSplit(te_header, ',');
  for (const absl::string_view& te_value : te_values) {
    bool is_trailers =
        absl::EqualsIgnoreCase(absl::StripAsciiWhitespace(te_value), Http::Headers::get().TEValues.Trailers)                                               Http::Headers::get().TEValues.Trailers);

    if (is_trailers) {
      request_headers.setTE(Http::Headers::get().TEValues.Trailers);
      return;
    }
  }

  // If the TE header does not contain the "trailers" value, remove the TE header.
  request_headers.removeTE();
}

void ConnectionManagerUtility::cleanInternalHeaders(
    RequestHeaderMap& request_headers, bool edge_request,
    const std::vector<Http::LowerCaseString>& internal_only_headers) {
  if (edge_request) {
    // Headers to be stripped from edge requests, i.e. to sanitize so
    // clients can't inject values.
    request_headers.removeEnvoyDecoratorOperation();
    request_headers.removeEnvoyDownstreamServiceCluster();
    request_headers.removeEnvoyDownstreamServiceNode();

    // TODO(wbpcode): Envoy may should always remove these headers from client because
    // these headers are hop by hop headers and should not be sent to upstream.
    request_headers.removeEnvoyOriginalPath();
    request_headers.removeEnvoyOriginalHost();
  }

  // Headers to be stripped from edge *and* intermediate-hop external requests.
  // TODO: some of these should only be stripped at edge, i.e. moved into
  // the block above.
  request_headers.removeEnvoyRetriableStatusCodes();
  request_headers.removeEnvoyRetriableHeaderNames();
  request_headers.removeEnvoyRetryOn();
  request_headers.removeEnvoyRetryGrpcOn();
  request_headers.removeEnvoyMaxRetries();
  request_headers.removeEnvoyUpstreamAltStatName();
  request_headers.removeEnvoyUpstreamRequestTimeoutMs();
  request_headers.removeEnvoyUpstreamRequestPerTryTimeoutMs();
  request_headers.removeEnvoyUpstreamRequestTimeoutAltResponse();
  request_headers.removeEnvoyExpectedRequestTimeoutMs();
  request_headers.removeEnvoyForceTrace();
  request_headers.removeEnvoyIpTags();
  request_headers.removeEnvoyOriginalUrl();
  request_headers.removeEnvoyHedgeOnPerTryTimeout();
  if (ENVOY_RUNTIME_FEATURE_ENABLED(
          "envoy.reloadable_features.sanitize_upstream_stream_duration_header")) {
    request_headers.removeEnvoyUpstreamStreamDurationMs();
  }

  for (const LowerCaseString& header : internal_only_headers) {
    request_headers.remove(header);
  }
}

Tracing::Reason ConnectionManagerUtility::mutateTracingRequestHeader(
    RequestHeaderMap& request_headers, Runtime::Loader& runtime, ConnectionManagerConfig& config,
    const Router::Route* route, bool* parent_sampling_allowed) {
  if (parent_sampling_allowed != nullptr) {
    *parent_sampling_allowed = false;
  }
  Tracing::Reason final_reason = Tracing::Reason::NotTraceable;
  if (!config.tracingConfig()) {
    return final_reason;
  }

  auto rid_extension = config.requestIDExtension();
  if (!rid_extension->useRequestIdForTraceSampling()) {
    return Tracing::Reason::Sampling;
  }
  const auto rid_to_integer = rid_extension->getInteger(request_headers);
  // Skip if request-id is corrupted, or non-existent
  if (!rid_to_integer.has_value()) {
    return final_reason;
  }
  const uint64_t result = rid_to_integer.value() % 10000;

  const envoy::type::v3::FractionalPercent* client_sampling =
      &config.tracingConfig()->client_sampling_;
  const envoy::type::v3::FractionalPercent* random_sampling =
      &config.tracingConfig()->random_sampling_;
  const envoy::type::v3::FractionalPercent* overall_sampling =
      &config.tracingConfig()->overall_sampling_;

  const Router::RouteTracing* route_tracing = route ? route->tracingConfig() : nullptr;
  if (route_tracing != nullptr) {
    client_sampling = &route_tracing->getClientSampling();
    random_sampling = &route_tracing->getRandomSampling();
    overall_sampling = &route_tracing->getOverallSampling();
  }

  // Do not apply tracing transformations if we are currently tracing.
  final_reason = rid_extension->getTraceReason(request_headers);
  bool not_selected_by_random_sampling = false;
  if (Tracing::Reason::NotTraceable == final_reason) {
    if (request_headers.ClientTraceId() &&
        runtime.snapshot().featureEnabled("tracing.client_enabled", *client_sampling)) {
      final_reason = Tracing::Reason::ClientForced;
      rid_extension->setTraceReason(request_headers, final_reason);
    } else if (request_headers.EnvoyForceTrace()) {
      final_reason = Tracing::Reason::ServiceForced;
      rid_extension->setTraceReason(request_headers, final_reason);
    } else if (runtime.snapshot().featureEnabled("tracing.random_sampling", *random_sampling,
                                                 result)) {
      final_reason = Tracing::Reason::Sampling;
      rid_extension->setTraceReason(request_headers, final_reason);
    } else {
      // A request that asked for client tracing and was rejected by client sampling is an explicit
      // rejection, not just a request that random sampling did not select.
      not_selected_by_random_sampling = request_headers.ClientTraceId() == nullptr;
    }
  }

  if (final_reason != Tracing::Reason::NotTraceable &&
      !runtime.snapshot().featureEnabled("tracing.global_enabled", *overall_sampling, result)) {
    final_reason = Tracing::Reason::NotTraceable;
    rid_extension->setTraceReason(request_headers, final_reason);
  }

  if (not_selected_by_random_sampling && parent_sampling_allowed != nullptr) {
    // Overall sampling still bounds a sampling decision propagated by the downstream.
    *parent_sampling_allowed =
        runtime.snapshot().featureEnabled("tracing.global_enabled", *overall_sampling, result);
  }

  return final_reason;
}

namespace {

// Helper functions to apply forward client cert logic.

// Append a single XFCC JSON object into the output string using the cert information from the
// connection. The caller is responsible for the surrounding array delimiters.
void appendXfccJsonObject(
    std::string& output, Network::Connection& connection,
    const std::vector<ClientCertDetailsType>& set_current_client_cert_details) {
  Json::StreamerBase<Json::StringOutput> streamer(output);
  {
    auto root = streamer.makeRootMap();
    const auto uri_sans_local_cert = connection.ssl()->uriSanLocalCertificate();
    if (!uri_sans_local_cert.empty()) {
      root->addKey("by");
      auto arr = root->addArray();
      for (const std::string& uri : uri_sans_local_cert) {
        arr->addString(uri);
      }
    }
    const std::string& cert_digest = connection.ssl()->sha256PeerCertificateDigest();
    if (!cert_digest.empty()) {
      root->addKey("hash");
      root->addString(cert_digest);
    }
    for (const auto& detail : set_current_client_cert_details) {
      switch (detail) {
      case ClientCertDetailsType::Cert: {
        const std::string& peer_cert = connection.ssl()->pemEncodedPeerCertificate();
        if (!peer_cert.empty()) {
          root->addKey("cert");
          root->addString(peer_cert);
        }
        break;
      }
      case ClientCertDetailsType::Chain: {
        const absl::Span<const std::string> peer_certs =
            connection.ssl()->pemEncodedPeerCertificateChain();
        if (!peer_certs.empty()) {
          root->addKey("chain");
          auto arr = root->addArray();
          for (const std::string& cert : peer_certs) {
            arr->addString(cert);
          }
        }
        break;
      }
      case ClientCertDetailsType::Subject: {
        const std::string& subject = connection.ssl()->subjectPeerCertificate();
        if (!subject.empty()) {
          root->addKey("subject");
          root->addString(subject);
        }
        break;
      }
      case ClientCertDetailsType::URI: {
        const auto uri_sans = connection.ssl()->uriSanPeerCertificate();
        if (!uri_sans.empty()) {
          root->addKey("uri");
          auto arr = root->addArray();
          for (const std::string& uri : uri_sans) {
            arr->addString(uri);
          }
        }
        break;
      }
      case ClientCertDetailsType::DNS: {
        auto dns_sans = connection.ssl()->dnsSansPeerCertificate();
        if (!dns_sans.empty()) {
          root->addKey("dns");
          auto arr = root->addArray();
          for (const std::string& dns : dns_sans) {
            arr->addString(dns);
          }
        }
        break;
      }
      case ClientCertDetailsType::Issuer: {
        const std::string& issuer = connection.ssl()->issuerPeerCertificate();
        if (!issuer.empty()) {
          root->addKey("issuer");
          root->addString(issuer);
        }
        break;
      }
      }
    }
  }
}

// Base implementation that takes the forward client cert type, details, and format directly.
void applyForwardClientCertConfig(
    RequestHeaderMap& request_headers, Network::Connection& connection,
    ForwardClientCertType forward_client_cert,
    const std::vector<ClientCertDetailsType>& set_current_client_cert_details,
    ClientCertFormat format) {
  // When AlwaysForwardOnly is set, always forward the XFCC header without modification.
  if (forward_client_cert == ForwardClientCertType::AlwaysForwardOnly) {
    return;
  }
  // When Sanitize is set, or the connection is not mutual TLS, remove the XFCC header.
  if (forward_client_cert == ForwardClientCertType::Sanitize ||
      !(connection.ssl() && connection.ssl()->peerCertificatePresented())) {
    request_headers.removeForwardedClientCert();
    return;
  }

  // When ForwardOnly is set, always forward the XFCC header without modification.
  if (forward_client_cert == ForwardClientCertType::ForwardOnly) {
    return;
  }

  // TODO(myidpt): Handle the special characters in By and URI fields.
  // TODO: Optimize client_cert_details based on perf analysis (direct string appending may be more
  // preferable).
  std::string client_cert_details_str;
  // When AppendForward or SanitizeSet is set, the client certificate information should be set into
  // the XFCC header.
  if (forward_client_cert == ForwardClientCertType::AppendForward ||
      forward_client_cert == ForwardClientCertType::SanitizeSet) {
    // Determine the effective format. For AppendForward with an existing value, match the format
    // of the existing value rather than the configured format to avoid mixing formats.
    ClientCertFormat effective_format = format;
    absl::string_view existing_xfcc;
    if (forward_client_cert == ForwardClientCertType::AppendForward) {
      existing_xfcc = request_headers.getForwardedClientCertValue();
      if (!existing_xfcc.empty()) {
        effective_format = (existing_xfcc.front() == '[' && existing_xfcc.back() == ']')
                               ? ClientCertFormat::Json
                               : ClientCertFormat::Text;
      }
    }

    if (effective_format == ClientCertFormat::Json) {
      std::string result;
      if (!existing_xfcc.empty()) {
        // Existing JSON array — splice the new object in before the closing ']'.
        result.reserve(existing_xfcc.size());
        result.append(existing_xfcc.data(), existing_xfcc.size() - 1);
        result.append(",");
      } else {
        result.append("[");
      }
      appendXfccJsonObject(result, connection, set_current_client_cert_details);
      result.append("]");
      request_headers.setForwardedClientCert(result);
      return;
    } else {
      std::vector<std::string> client_cert_details;
      const absl::Span<const std::string> uri_sans_local_cert =
          connection.ssl()->uriSanLocalCertificate();
      if (!uri_sans_local_cert.empty()) {
        for (const std::string& uri : uri_sans_local_cert) {
          client_cert_details.push_back(absl::StrCat("By=", uri));
        }
      }
      const std::string& cert_digest = connection.ssl()->sha256PeerCertificateDigest();
      if (!cert_digest.empty()) {
        client_cert_details.push_back(absl::StrCat("Hash=", cert_digest));
      }
      for (const auto& detail : set_current_client_cert_details) {
        switch (detail) {
        case ClientCertDetailsType::Cert: {
          const std::string& peer_cert = connection.ssl()->urlEncodedPemEncodedPeerCertificate();
          if (!peer_cert.empty()) {
            client_cert_details.push_back(absl::StrCat("Cert=\"", peer_cert, "\""));
          }
          break;
        }
        case ClientCertDetailsType::Chain: {
          const std::string& peer_chain =
              connection.ssl()->urlEncodedPemEncodedPeerCertificateChain();
          if (!peer_chain.empty()) {
            client_cert_details.push_back(absl::StrCat("Chain=\"", peer_chain, "\""));
          }
          break;
        }
        case ClientCertDetailsType::Subject:
          // The "Subject" key still exists even if the subject is empty.
          client_cert_details.push_back(
              absl::StrCat("Subject=\"", connection.ssl()->subjectPeerCertificate(), "\""));
          break;
        case ClientCertDetailsType::URI: {
          // The "URI" key still exists even if the URI is empty.
          const absl::Span<const std::string> sans = connection.ssl()->uriSanPeerCertificate();
          if (!sans.empty()) {
            for (const std::string& uri : sans) {
              client_cert_details.push_back(absl::StrCat("URI=", uri));
            }
          } else {
            client_cert_details.push_back("URI=");
          }
          break;
        }
        case ClientCertDetailsType::DNS: {
          const absl::Span<const std::string> dns_sans = connection.ssl()->dnsSansPeerCertificate();
          if (!dns_sans.empty()) {
            for (const std::string& dns : dns_sans) {
              client_cert_details.push_back(absl::StrCat("DNS=", dns));
            }
          }
          break;
        }
        case ClientCertDetailsType::Issuer:
          // The "Issuer" key still exists even if the issuer is empty.
          client_cert_details.push_back(
              absl::StrCat("Issuer=\"", connection.ssl()->issuerPeerCertificate(), "\""));
          break;
        }
      }
      client_cert_details_str = absl::StrJoin(client_cert_details, ";");
    }
  }

  ENVOY_BUG(forward_client_cert == ForwardClientCertType::AppendForward ||
                forward_client_cert == ForwardClientCertType::SanitizeSet,
            "error in client cert logic");
  if (forward_client_cert == ForwardClientCertType::AppendForward) {
    request_headers.appendForwardedClientCert(client_cert_details_str, ",");
  } else if (forward_client_cert == ForwardClientCertType::SanitizeSet) {
    request_headers.setForwardedClientCert(client_cert_details_str);
  }
}

} // namespace

void ConnectionManagerUtility::mutateXfccRequestHeader(RequestHeaderMap& request_headers,
                                                       const StreamInfo::StreamInfo& stream_info,
                                                       Network::Connection& connection,
                                                       ConnectionManagerConfig& config) {
  // If a matcher is configured, evaluate it to get per-request forward client cert config.
  if (const auto& matcher = config.forwardClientCertMatcher(); matcher != nullptr) {
    Matching::HttpMatchingDataImpl data(stream_info);
    data.onRequestHeaders(request_headers);
    auto match_result = Matcher::evaluateMatch<HttpMatchingData>(*matcher, data);
    if (match_result.isMatch() && match_result.action() != nullptr) {
      // Use the matched action's config via the ForwardClientCertActionConfig interface.
      const auto& forward_client_cert_action =
          match_result.action()->getTyped<ForwardClientCertActionConfig>();
      applyForwardClientCertConfig(request_headers, connection,
                                   forward_client_cert_action.forwardClientCertType(),
                                   forward_client_cert_action.setCurrentClientCertDetails(),
                                   forward_client_cert_action.clientCertFormat());
      return;
    }
  }

  // Fall back to static config if no matcher or no match.
  applyForwardClientCertConfig(request_headers, connection, config.forwardClientCert(),
                               config.setCurrentClientCertDetails(), config.clientCertFormat());
}

void ConnectionManagerUtility::mutateResponseHeaders(ResponseHeaderMap& response_headers,
                                                     const RequestHeaderMap* request_headers,
                                                     ConnectionManagerConfig& config,
                                                     const std::string& via,
                                                     const StreamInfo::StreamInfo& stream_info,
                                                     absl::string_view proxy_name,
                                                     bool clear_hop_by_hop) {
  if (request_headers != nullptr && Utility::isUpgrade(*request_headers) &&
      Utility::isUpgrade(response_headers)) {
    // As in mutateRequestHeaders, Upgrade responses have special handling.
    //
    // Unlike mutateRequestHeaders there is no explicit protocol check. If Envoy is proxying an
    // upgrade response it has already passed the protocol checks.
    const bool no_body =
        (!response_headers.TransferEncoding() && !response_headers.ContentLength());

    const bool is_1xx = CodeUtility::is1xx(Utility::getResponseStatus(response_headers));

    // We are explicitly forbidden from setting content-length for 1xx responses
    // (RFC7230, Section 3.3.2). We ignore 204 because this is an upgrade.
    if (no_body && !is_1xx) {
      response_headers.setContentLength(uint64_t(0));
    }
  } else {
    // Only clear these hop by hop headers for non-upgrade connections.
    if (clear_hop_by_hop) {
      response_headers.removeConnection();
      response_headers.removeUpgrade();
    }
  }
  if (clear_hop_by_hop) {
    response_headers.removeTransferEncoding();
    // Only preserve Keep-Alive for HTTP/1.x downstream connections when the feature is enabled.
    // Keep-Alive is an HTTP/1.1 hop-by-hop header with no meaning in HTTP/2 or HTTP/3.
    const auto protocol = stream_info.protocol();
    if (!ENVOY_RUNTIME_FEATURE_ENABLED("envoy.reloadable_features.preserve_downstream_keepalive") ||
        !protocol.has_value() || *protocol >= Protocol::Http2) {
      response_headers.removeKeepAlive();
    }
    response_headers.removeProxyConnection();
  }

  if (request_headers != nullptr &&
      (config.alwaysSetRequestIdInResponse() || request_headers->EnvoyForceTrace())) {
    config.requestIDExtension()->setInResponse(response_headers, *request_headers);
  }
  if (!via.empty()) {
    Utility::appendVia(response_headers, via);
  }

  setProxyStatusHeader(response_headers, config, stream_info, proxy_name);
}

void ConnectionManagerUtility::setProxyStatusHeader(ResponseHeaderMap& response_headers,
                                                    const ConnectionManagerConfig& config,
                                                    const StreamInfo::StreamInfo& stream_info,
                                                    absl::string_view proxy_name) {
  if (auto* proxy_status_config = config.proxyStatusConfig(); proxy_status_config != nullptr) {
    // Writing the Proxy-Status header is gated on the existence of
    // |proxy_status_config|. The |details| field and other internals are generated in
    // fromStreamInfo().
    if (std::optional<StreamInfo::ProxyStatusError> proxy_status =
            StreamInfo::ProxyStatusUtils::fromStreamInfo(stream_info);
        proxy_status.has_value()) {
      response_headers.appendProxyStatus(
          StreamInfo::ProxyStatusUtils::makeProxyStatusHeader(stream_info, *proxy_status,
                                                              proxy_name, *proxy_status_config),
          ", ");
      // Apply the recommended response code, if configured and applicable.
      if (proxy_status_config->set_recommended_response_code()) {
        if (std::optional<Http::Code> response_code =
                StreamInfo::ProxyStatusUtils::recommendedHttpStatusCode(*proxy_status);
            response_code.has_value()) {
          response_headers.setStatus(std::to_string(enumToInt(*response_code)));
        }
      }
    }
  }
}

ConnectionManagerUtility::NormalizePathAction
ConnectionManagerUtility::maybeNormalizePath(RequestHeaderMap& request_headers,
                                             const ConnectionManagerConfig& config) {
  if (!request_headers.Path()) {
    return NormalizePathAction::Continue; // It's as valid as it is going to get.
  }

  auto fragment_pos = request_headers.getPathValue().find('#');
  if (fragment_pos != absl::string_view::npos) {
    if (Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.http_reject_path_with_fragment")) {
      return NormalizePathAction::Reject;
    }
    // Check runtime override and throw away fragment from URI path
    request_headers.setPath(request_headers.getPathValue().substr(0, fragment_pos));
  }

  NormalizePathAction final_action = NormalizePathAction::Continue;
  const auto escaped_slashes_action = config.pathWithEscapedSlashesAction();
  ASSERT(escaped_slashes_action != envoy::extensions::filters::network::http_connection_manager::
                                       v3::HttpConnectionManager::IMPLEMENTATION_SPECIFIC_DEFAULT);
  if (escaped_slashes_action != envoy::extensions::filters::network::http_connection_manager::v3::
                                    HttpConnectionManager::KEEP_UNCHANGED) {
    auto escaped_slashes_result = PathUtil::unescapeSlashes(request_headers);
    if (escaped_slashes_result == PathUtil::UnescapeSlashesResult::FoundAndUnescaped) {
      if (escaped_slashes_action == envoy::extensions::filters::network::http_connection_manager::
                                        v3::HttpConnectionManager::REJECT_REQUEST) {
        return NormalizePathAction::Reject;
      } else if (escaped_slashes_action ==
                 envoy::extensions::filters::network::http_connection_manager::v3::
                     HttpConnectionManager::UNESCAPE_AND_REDIRECT) {
        final_action = NormalizePathAction::Redirect;
      } else {
        ASSERT(escaped_slashes_action ==
               envoy::extensions::filters::network::http_connection_manager::v3::
                   HttpConnectionManager::UNESCAPE_AND_FORWARD);
      }
    }
  }

  if (config.shouldNormalizePath() && !PathUtil::canonicalPath(request_headers)) {
    return NormalizePathAction::Reject;
  }

  // Merge slashes after path normalization to catch potential edge cases with percent encoding.
  if (config.shouldMergeSlashes()) {
    PathUtil::mergeSlashes(request_headers);
  }

  return final_action;
}

std::optional<uint32_t>
ConnectionManagerUtility::maybeNormalizeHost(RequestHeaderMap& request_headers,
                                             const ConnectionManagerConfig& config, uint32_t port) {
  if (config.shouldStripTrailingHostDot()) {
    HeaderUtility::stripTrailingHostDot(request_headers);
  }
  if (config.stripPortType() == Http::StripPortType::Any) {
    return HeaderUtility::stripPortFromHost(request_headers, std::nullopt);
  } else if (config.stripPortType() == Http::StripPortType::MatchingHost) {
    return HeaderUtility::stripPortFromHost(request_headers, port);
  }
  return std::nullopt;
}

} // namespace Http
} // namespace Envoy

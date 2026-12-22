#pragma once

#include <string>

#include "envoy/tracing/trace_tag.h"

#include "source/common/singleton/const_singleton.h"

namespace Envoy {
namespace Tracing {

/**
 * OpenTelemetry standard HTTP/Network semantic convention tag names.
 * Follows: https://opentelemetry.io/docs/specs/semconv/http/http-spans/
 */
class SemanticConventionTagValues {
public:
  const std::string HttpRequestMethod = "http.request.method";
  const std::string HttpResponseStatusCode = "http.response.status_code";
  const std::string UrlFull = "url.full";
  const std::string HttpRequestResendCount = "http.request.resend_count";
  const std::string HttpRequestSize = "http.request.body.size";
  const std::string HttpResponseSize = "http.response.body.size";
  const std::string NetworkPeerAddress = "network.peer.address";
  const std::string UserAgentOriginal = "user_agent.original";
};

using SemanticConventionTags = ConstSingleton<SemanticConventionTagValues>;

/**
 * Tracing tag names.
 */
class TracingTagValues {
public:
  // OpenTracing standard tag names.
  const Tag Component{"component"};
  const Tag DbInstance{"db.instance"};
  const Tag DbStatement{"db.statement"};
  const Tag DbUser{"db.user"};
  const Tag DbType{"db.type"};
  const Tag Error{"error"};
  const Tag HttpMethod{"http.method", SemanticConventionTags::get().HttpRequestMethod};
  const Tag HttpStatusCode{"http.status_code", SemanticConventionTags::get().HttpResponseStatusCode};
  const Tag HttpUrl{"http.url", SemanticConventionTags::get().UrlFull};
  const Tag MessageBusDestination{"message_bus.destination"};
  // Downstream remote address for the downstream span and upstream remote address for the upstream
  // span.
  const Tag PeerAddress{"peer.address", SemanticConventionTags::get().NetworkPeerAddress};
  const Tag PeerHostname{"peer.hostname"};
  const Tag PeerIpv4{"peer.ipv4"};
  const Tag PeerIpv6{"peer.ipv6"};
  const Tag PeerPort{"peer.port"};
  const Tag PeerService{"peer.service"};
  const Tag SpanKind{"span.kind"};

  // Non-standard tag names.
  const Tag DownstreamCluster{"downstream_cluster"};
  const Tag ErrorReason{"error.reason"};
  const Tag GrpcAuthority{"grpc.authority"};
  const Tag GrpcContentType{"grpc.content_type"};
  const Tag GrpcMessage{"grpc.message"};
  const Tag GrpcPath{"grpc.path"};
  const Tag GrpcStatusCode{"grpc.status_code"};
  const Tag GrpcTimeout{"grpc.timeout"};
  const Tag GuidXClientTraceId{"guid:x-client-trace-id"};
  const Tag GuidXRequestId{"guid:x-request-id"};
  const Tag HttpProtocol{"http.protocol"};
  const Tag NodeId{"node_id"};
  const Tag RequestSize{"request_size", SemanticConventionTags::get().HttpRequestSize};
  const Tag ResponseFlags{"response_flags"};
  const Tag ResponseSize{"response_size", SemanticConventionTags::get().HttpResponseSize};
  const Tag RetryCount{"retry.count", SemanticConventionTags::get().HttpRequestResendCount};
  const Tag Status{"status"};
  const Tag UpstreamAddress{"upstream_address"};
  const Tag UpstreamCluster{"upstream_cluster"};
  const Tag UpstreamClusterName{"upstream_cluster.name"};
  const Tag UserAgent{"user_agent", SemanticConventionTags::get().UserAgentOriginal};
  const Tag Zone{"zone"};

  // Tag values.
  const std::string Canceled = "canceled";
  const std::string Proxy = "proxy";
  const std::string True = "true";
};

using Tags = ConstSingleton<TracingTagValues>;

class TracingLogValues {
public:
  // OpenTracing standard key names.
  const std::string EventKey = "event";

  // Event names
  const std::string LastDownstreamRxByteReceived = "last_downstream_rx_byte_received";
  const std::string FirstUpstreamTxByteSent = "first_upstream_tx_byte_sent";
  const std::string LastUpstreamTxByteSent = "last_upstream_tx_byte_sent";
  const std::string FirstUpstreamRxByteReceived = "first_upstream_rx_byte_received";
  const std::string LastUpstreamRxByteReceived = "last_upstream_rx_byte_received";
  const std::string FirstDownstreamTxByteSent = "first_downstream_tx_byte_sent";
  const std::string LastDownstreamTxByteSent = "last_downstream_tx_byte_sent";
};

using Logs = ConstSingleton<TracingLogValues>;

} // namespace Tracing
} // namespace Envoy

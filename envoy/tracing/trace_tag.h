#pragma once

#include <array>
#include <cstddef>

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Tracing {

/**
 * Tracing tag names that Envoy sets on spans.
 */
enum class WellKnownTagName {
  Component,
  DbInstance,
  DbStatement,
  DbUser,
  DbType,
  Error,
  HttpMethod,
  HttpStatusCode,
  HttpUrl,
  MessageBusDestination,
  PeerAddress,
  PeerHostname,
  PeerIpv4,
  PeerIpv6,
  PeerPort,
  PeerService,
  SpanKind,
  DownstreamCluster,
  ErrorReason,
  GrpcAuthority,
  GrpcContentType,
  GrpcMessage,
  GrpcPath,
  GrpcStatusCode,
  GrpcTimeout,
  GuidXClientTraceId,
  GuidXRequestId,
  HttpProtocol,
  NodeId,
  RequestSize,
  ResponseFlags,
  ResponseSize,
  RetryCount,
  Status,
  UpstreamAddress,
  UpstreamCluster,
  UpstreamClusterName,
  UserAgent,
  Zone,
};

inline constexpr std::array<absl::string_view, 39> WellKnownTagNameViews = {
    "component",
    "db.instance",
    "db.statement",
    "db.user",
    "db.type",
    "error",
    "http.method",
    "http.status_code",
    "http.url",
    "message_bus.destination",
    "peer.address",
    "peer.hostname",
    "peer.ipv4",
    "peer.ipv6",
    "peer.port",
    "peer.service",
    "span.kind",
    "downstream_cluster",
    "error.reason",
    "grpc.authority",
    "grpc.content_type",
    "grpc.message",
    "grpc.path",
    "grpc.status_code",
    "grpc.timeout",
    "guid:x-client-trace-id",
    "guid:x-request-id",
    "http.protocol",
    "node_id",
    "request_size",
    "response_flags",
    "response_size",
    "retry.count",
    "status",
    "upstream_address",
    "upstream_cluster",
    "upstream_cluster.name",
    "user_agent",
    "zone",
};

static_assert(WellKnownTagNameViews.size() == static_cast<size_t>(WellKnownTagName::Zone) + 1);

/**
 * @return the default name of a well known tag.
 */
inline absl::string_view wellKnownTagNameToView(WellKnownTagName name) {
  return WellKnownTagNameViews[static_cast<size_t>(name)];
}

} // namespace Tracing
} // namespace Envoy

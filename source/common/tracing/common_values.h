#pragma once

#include <string>

#include "envoy/tracing/trace_tag.h"

#include "source/common/singleton/const_singleton.h"

namespace Envoy {
namespace Tracing {

/**
 * Tracing tag names.
 */
class TracingTagValues {
public:
  // OpenTracing standard tag names.
  const WellKnownTagName Component = WellKnownTagName::Component;
  const WellKnownTagName DbInstance = WellKnownTagName::DbInstance;
  const WellKnownTagName DbStatement = WellKnownTagName::DbStatement;
  const WellKnownTagName DbUser = WellKnownTagName::DbUser;
  const WellKnownTagName DbType = WellKnownTagName::DbType;
  const WellKnownTagName Error = WellKnownTagName::Error;
  const WellKnownTagName HttpMethod = WellKnownTagName::HttpMethod;
  const WellKnownTagName HttpStatusCode = WellKnownTagName::HttpStatusCode;
  const WellKnownTagName HttpUrl = WellKnownTagName::HttpUrl;
  const WellKnownTagName MessageBusDestination = WellKnownTagName::MessageBusDestination;
  // Downstream remote address for the downstream span and upstream remote address for the upstream
  // span.
  const WellKnownTagName PeerAddress = WellKnownTagName::PeerAddress;
  const WellKnownTagName PeerHostname = WellKnownTagName::PeerHostname;
  const WellKnownTagName PeerIpv4 = WellKnownTagName::PeerIpv4;
  const WellKnownTagName PeerIpv6 = WellKnownTagName::PeerIpv6;
  const WellKnownTagName PeerPort = WellKnownTagName::PeerPort;
  const WellKnownTagName PeerService = WellKnownTagName::PeerService;
  const WellKnownTagName SpanKind = WellKnownTagName::SpanKind;

  // Non-standard tag names.
  const WellKnownTagName DownstreamCluster = WellKnownTagName::DownstreamCluster;
  const WellKnownTagName ErrorReason = WellKnownTagName::ErrorReason;
  const WellKnownTagName GrpcAuthority = WellKnownTagName::GrpcAuthority;
  const WellKnownTagName GrpcContentType = WellKnownTagName::GrpcContentType;
  const WellKnownTagName GrpcMessage = WellKnownTagName::GrpcMessage;
  const WellKnownTagName GrpcPath = WellKnownTagName::GrpcPath;
  const WellKnownTagName GrpcStatusCode = WellKnownTagName::GrpcStatusCode;
  const WellKnownTagName GrpcTimeout = WellKnownTagName::GrpcTimeout;
  const WellKnownTagName GuidXClientTraceId = WellKnownTagName::GuidXClientTraceId;
  const WellKnownTagName GuidXRequestId = WellKnownTagName::GuidXRequestId;
  const WellKnownTagName HttpProtocol = WellKnownTagName::HttpProtocol;
  const WellKnownTagName NodeId = WellKnownTagName::NodeId;
  const WellKnownTagName RequestSize = WellKnownTagName::RequestSize;
  const WellKnownTagName ResponseFlags = WellKnownTagName::ResponseFlags;
  const WellKnownTagName ResponseSize = WellKnownTagName::ResponseSize;
  const WellKnownTagName RetryCount = WellKnownTagName::RetryCount;
  const WellKnownTagName Status = WellKnownTagName::Status;
  const WellKnownTagName UpstreamAddress = WellKnownTagName::UpstreamAddress;
  const WellKnownTagName UpstreamCluster = WellKnownTagName::UpstreamCluster;
  const WellKnownTagName UpstreamClusterName = WellKnownTagName::UpstreamClusterName;
  const WellKnownTagName UserAgent = WellKnownTagName::UserAgent;
  const WellKnownTagName Zone = WellKnownTagName::Zone;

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

#include "envoy/router/string_accessor.h"

#include "source/common/http/header_utility.h"
#include "source/common/http/utility.h"
#include "source/common/stats/utility.h"
#include "source/extensions/access_loggers/dynamic_modules/access_log.h"
#include "source/extensions/access_loggers/dynamic_modules/access_log_config.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/abi_context_accessors.h"

#include "access_log.h"

// NOLINT(namespace-envoy)

namespace {

namespace Http = Envoy::Http;
namespace Network = Envoy::Network;
namespace StreamInfo = Envoy::StreamInfo;
namespace Stats = Envoy::Stats;
namespace Tracing = Envoy::Tracing;

using Envoy::Extensions::AccessLoggers::DynamicModules::DynamicModuleAccessLogConfig;
using Envoy::Extensions::AccessLoggers::DynamicModules::LogEventScratch;
using Envoy::Extensions::AccessLoggers::DynamicModules::ThreadLocalLogger;
using Envoy::Extensions::DynamicModules::ContextAccessor;
using Envoy::Extensions::DynamicModules::HeadersMapOptConstRef;
using Envoy::Extensions::DynamicModules::MetricRegistry;

// The scratch of the current log event, made on its first use.
LogEventScratch& logEventScratch(ThreadLocalLogger& logger) {
  if (logger.log_event_scratch_ == nullptr) {
    logger.log_event_scratch_ = std::make_unique<LogEventScratch>();
  }
  return *logger.log_event_scratch_;
}

// Reads one ID of the active span into the log event's scratch on the first read of the event, so
// every buffer returned during the event stays valid until the log callback returns. The span
// returns its IDs by value, so they cannot be borrowed from it. An empty ID, as an untraced
// request's span returns, is not kept, so it makes no scratch.
bool getActiveSpanId(envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
                     std::optional<std::string> LogEventScratch::* slot,
                     std::string (Tracing::Span::*getter)() const,
                     envoy_dynamic_module_type_envoy_buffer* result) {
  if (result == nullptr) {
    return false;
  }
  *result = {nullptr, 0};
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  // Outside a log event there is no span to read.
  if (logger->log_context_ == nullptr) {
    return false;
  }
  if (logger->log_event_scratch_ != nullptr) {
    const std::optional<std::string>& kept = logger->log_event_scratch_.get()->*slot;
    if (kept.has_value()) {
      *result = {kept->data(), kept->size()};
      return true;
    }
  }
  const auto span = logger->log_context_->activeSpan();
  if (!span.has_value()) {
    return false;
  }
  std::string id = (span.ref().*getter)();
  if (id.empty()) {
    return false;
  }
  std::optional<std::string>& kept = logEventScratch(*logger).*slot;
  kept = std::move(id);
  *result = {kept->data(), kept->size()};
  return true;
}

} // namespace

extern "C" {

// -----------------------------------------------------------------------------
// Access Logger Callbacks - Headers
// -----------------------------------------------------------------------------

size_t envoy_dynamic_module_callback_access_logger_get_headers_size(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_http_header_type header_type) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  HeadersMapOptConstRef map = ContextAccessor::headerMapByType(*logger->log_context_, header_type);
  return map.has_value() ? map->size() : 0;
}

bool envoy_dynamic_module_callback_access_logger_get_headers(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_http_header_type header_type,
    envoy_dynamic_module_type_envoy_http_header* result_headers) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  return ContextAccessor::getHeaders(
      ContextAccessor::headerMapByType(*logger->log_context_, header_type), result_headers);
}

bool envoy_dynamic_module_callback_access_logger_get_header_value(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_http_header_type header_type,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_envoy_buffer* result,
    size_t index, size_t* total_count_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  return ContextAccessor::getHeaderValue(
      ContextAccessor::headerMapByType(*logger->log_context_, header_type), key, result, index,
      total_count_out);
}

// -----------------------------------------------------------------------------
// Access Logger Callbacks - Stream Info Basic
// -----------------------------------------------------------------------------

bool envoy_dynamic_module_callback_access_logger_has_response_flag(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_response_flag flag) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  // Convert ABI flag to Envoy flag. The enum values are expected to match CoreResponseFlag.
  return logger->stream_info_->hasResponseFlag(
      StreamInfo::ResponseFlag(static_cast<StreamInfo::CoreResponseFlag>(flag)));
}

uint64_t envoy_dynamic_module_callback_access_logger_get_response_flags(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  return logger->stream_info_->legacyResponseFlags();
}

void envoy_dynamic_module_callback_access_logger_get_timing_info(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_timing_info* timing_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  ContextAccessor::getTimingInfo(logger->stream_info_, timing_out);
}

void envoy_dynamic_module_callback_access_logger_get_timing_info_v2(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_timing_info_v2* timing_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  ContextAccessor::getTimingInfoV2(logger->stream_info_, timing_out);
}

void envoy_dynamic_module_callback_access_logger_get_bytes_info(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_bytes_info* bytes_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& info = *logger->stream_info_;
  bytes_out->bytes_received = info.bytesReceived();
  bytes_out->bytes_sent = info.bytesSent();

  const auto& upstream = info.getUpstreamBytesMeter();
  if (upstream) {
    bytes_out->wire_bytes_received = upstream->wireBytesReceived();
    bytes_out->wire_bytes_sent = upstream->wireBytesSent();
  } else {
    bytes_out->wire_bytes_received = 0;
    bytes_out->wire_bytes_sent = 0;
  }
}

void envoy_dynamic_module_callback_access_logger_get_downstream_wire_bytes(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_downstream_wire_bytes* bytes_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& downstream = logger->stream_info_->getDownstreamBytesMeter();
  if (downstream) {
    bytes_out->bytes_received = downstream->wireBytesReceived();
    bytes_out->bytes_sent = downstream->wireBytesSent();
  } else {
    bytes_out->bytes_received = 0;
    bytes_out->bytes_sent = 0;
  }
}

// -----------------------------------------------------------------------------
// Access Logger Callbacks - Address Information
// -----------------------------------------------------------------------------

bool envoy_dynamic_module_callback_access_logger_get_downstream_remote_address(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* address_out, uint32_t* port_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.remoteAddress() || provider.remoteAddress()->type() != Network::Address::Type::Ip) {
    return false;
  }

  const auto& ip = provider.remoteAddress()->ip();
  const std::string& addr_str = ip->addressAsString();
  *address_out = {const_cast<char*>(addr_str.data()), addr_str.size()};
  *port_out = ip->port();
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_local_address(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* address_out, uint32_t* port_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.localAddress() || provider.localAddress()->type() != Network::Address::Type::Ip) {
    return false;
  }

  const auto& ip = provider.localAddress()->ip();
  const std::string& addr_str = ip->addressAsString();
  *address_out = {const_cast<char*>(addr_str.data()), addr_str.size()};
  *port_out = ip->port();
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_direct_remote_address(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* address_out, uint32_t* port_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.directRemoteAddress() ||
      provider.directRemoteAddress()->type() != Network::Address::Type::Ip) {
    return false;
  }

  const auto& ip = provider.directRemoteAddress()->ip();
  const std::string& addr_str = ip->addressAsString();
  *address_out = {const_cast<char*>(addr_str.data()), addr_str.size()};
  *port_out = ip->port();
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_direct_local_address(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* address_out, uint32_t* port_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.directLocalAddress() ||
      provider.directLocalAddress()->type() != Network::Address::Type::Ip) {
    return false;
  }

  const auto& ip = provider.directLocalAddress()->ip();
  const std::string& addr_str = ip->addressAsString();
  *address_out = {const_cast<char*>(addr_str.data()), addr_str.size()};
  *port_out = ip->port();
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_remote_address(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* address_out, uint32_t* port_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamRemoteAddress()) {
    return false;
  }

  const auto& address = upstream->upstreamRemoteAddress();
  if (address->type() != Network::Address::Type::Ip) {
    return false;
  }

  const auto& ip = address->ip();
  const std::string& addr_str = ip->addressAsString();
  *address_out = {const_cast<char*>(addr_str.data()), addr_str.size()};
  *port_out = ip->port();
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_local_address(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* address_out, uint32_t* port_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamLocalAddress()) {
    return false;
  }

  const auto& address = upstream->upstreamLocalAddress();
  if (address->type() != Network::Address::Type::Ip) {
    return false;
  }

  const auto& ip = address->ip();
  const std::string& addr_str = ip->addressAsString();
  *address_out = {const_cast<char*>(addr_str.data()), addr_str.size()};
  *port_out = ip->port();
  return true;
}

// -----------------------------------------------------------------------------
// Access Logger Callbacks - Upstream Info
// -----------------------------------------------------------------------------

bool envoy_dynamic_module_callback_access_logger_get_upstream_cluster(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  // upstreamClusterInfo is on StreamInfo, not UpstreamInfo.
  const auto cluster_info = logger->stream_info_->upstreamClusterInfo();
  if (!cluster_info) {
    return false;
  }

  const auto& name = cluster_info->name();
  *result = {const_cast<char*>(name.data()), name.size()};
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_host(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamHost()) {
    return false;
  }

  const auto& hostname = upstream->upstreamHost()->hostname();
  *result = {const_cast<char*>(hostname.data()), hostname.size()};
  return true;
}

uint64_t envoy_dynamic_module_callback_access_logger_get_upstream_connection_id(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamConnectionId().has_value()) {
    return 0;
  }
  return upstream->upstreamConnectionId().value();
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_tls_cipher(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamSslConnection()) {
    return false;
  }

  const absl::string_view tls_cipher_str = upstream->upstreamSslConnection()->ciphersuiteString();
  if (tls_cipher_str.empty()) {
    return false;
  }
  *result = {const_cast<char*>(tls_cipher_str.data()), tls_cipher_str.size()};
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_tls_session_id(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamSslConnection()) {
    return false;
  }

  const std::string& session_id = upstream->upstreamSslConnection()->sessionId();
  if (session_id.empty()) {
    return false;
  }
  *result = {const_cast<char*>(session_id.data()), session_id.size()};
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_peer_issuer(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamSslConnection()) {
    return false;
  }

  const std::string& issuer = upstream->upstreamSslConnection()->issuerPeerCertificate();
  if (issuer.empty()) {
    return false;
  }
  *result = {const_cast<char*>(issuer.data()), issuer.size()};
  return true;
}

int64_t envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_v_start(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamSslConnection()) {
    return 0;
  }
  const auto valid_from = upstream->upstreamSslConnection()->validFromPeerCertificate();
  if (!valid_from.has_value()) {
    return 0;
  }
  return std::chrono::duration_cast<std::chrono::seconds>(valid_from->time_since_epoch()).count();
}

int64_t envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_v_end(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamSslConnection()) {
    return 0;
  }
  const auto expiration = upstream->upstreamSslConnection()->expirationPeerCertificate();
  if (!expiration.has_value()) {
    return 0;
  }
  return std::chrono::duration_cast<std::chrono::seconds>(expiration->time_since_epoch()).count();
}

size_t envoy_dynamic_module_callback_access_logger_get_upstream_peer_uri_san_size(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamSslConnection()) {
    return 0;
  }
  return upstream->upstreamSslConnection()->uriSanPeerCertificate().size();
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_peer_uri_san(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* sans_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamSslConnection()) {
    return false;
  }
  const auto& sans = upstream->upstreamSslConnection()->uriSanPeerCertificate();
  for (size_t i = 0; i < sans.size(); ++i) {
    sans_out[i].ptr = const_cast<char*>(sans[i].data());
    sans_out[i].length = sans[i].size();
  }
  return true;
}

size_t envoy_dynamic_module_callback_access_logger_get_upstream_local_uri_san_size(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamSslConnection()) {
    return 0;
  }
  return upstream->upstreamSslConnection()->uriSanLocalCertificate().size();
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_local_uri_san(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* sans_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamSslConnection()) {
    return false;
  }
  const auto& sans = upstream->upstreamSslConnection()->uriSanLocalCertificate();
  for (size_t i = 0; i < sans.size(); ++i) {
    sans_out[i].ptr = const_cast<char*>(sans[i].data());
    sans_out[i].length = sans[i].size();
  }
  return true;
}

size_t envoy_dynamic_module_callback_access_logger_get_upstream_peer_dns_san_size(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamSslConnection()) {
    return 0;
  }
  return upstream->upstreamSslConnection()->dnsSansPeerCertificate().size();
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_peer_dns_san(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* sans_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamSslConnection()) {
    return false;
  }
  const auto& sans = upstream->upstreamSslConnection()->dnsSansPeerCertificate();
  for (size_t i = 0; i < sans.size(); ++i) {
    sans_out[i].ptr = const_cast<char*>(sans[i].data());
    sans_out[i].length = sans[i].size();
  }
  return true;
}

size_t envoy_dynamic_module_callback_access_logger_get_upstream_local_dns_san_size(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamSslConnection()) {
    return 0;
  }
  return upstream->upstreamSslConnection()->dnsSansLocalCertificate().size();
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_local_dns_san(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* sans_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamSslConnection()) {
    return false;
  }
  const auto& sans = upstream->upstreamSslConnection()->dnsSansLocalCertificate();
  for (size_t i = 0; i < sans.size(); ++i) {
    sans_out[i].ptr = const_cast<char*>(sans[i].data());
    sans_out[i].length = sans[i].size();
  }
  return true;
}

// -----------------------------------------------------------------------------
// Access Logger Callbacks - Connection/TLS Info
// -----------------------------------------------------------------------------

bool envoy_dynamic_module_callback_access_logger_get_downstream_tls_cipher(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return false;
  }

  const absl::string_view tls_cipher_str = provider.sslConnection()->ciphersuiteString();
  if (tls_cipher_str.empty()) {
    return false;
  }
  *result = {const_cast<char*>(tls_cipher_str.data()), tls_cipher_str.size()};
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_tls_session_id(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return false;
  }

  const std::string& session_id = provider.sslConnection()->sessionId();
  if (session_id.empty()) {
    return false;
  }
  *result = {const_cast<char*>(session_id.data()), session_id.size()};
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_peer_issuer(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return false;
  }

  const std::string& issuer = provider.sslConnection()->issuerPeerCertificate();
  if (issuer.empty()) {
    return false;
  }
  *result = {const_cast<char*>(issuer.data()), issuer.size()};
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_peer_serial(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return false;
  }

  const std::string& serial = provider.sslConnection()->serialNumberPeerCertificate();
  if (serial.empty()) {
    return false;
  }
  *result = {const_cast<char*>(serial.data()), serial.size()};
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_peer_fingerprint_1(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return false;
  }

  const std::string& digest = provider.sslConnection()->sha1PeerCertificateDigest();
  if (digest.empty()) {
    return false;
  }
  *result = {const_cast<char*>(digest.data()), digest.size()};
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_presented(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return false;
  }
  return provider.sslConnection()->peerCertificatePresented();
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_validated(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return false;
  }
  return provider.sslConnection()->peerCertificateValidated();
}

int64_t envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_v_start(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return 0;
  }
  const auto valid_from = provider.sslConnection()->validFromPeerCertificate();
  if (!valid_from.has_value()) {
    return 0;
  }
  return std::chrono::duration_cast<std::chrono::seconds>(valid_from->time_since_epoch()).count();
}

int64_t envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_v_end(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return 0;
  }
  const auto expiration = provider.sslConnection()->expirationPeerCertificate();
  if (!expiration.has_value()) {
    return 0;
  }
  return std::chrono::duration_cast<std::chrono::seconds>(expiration->time_since_epoch()).count();
}

size_t envoy_dynamic_module_callback_access_logger_get_downstream_peer_uri_san_size(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return 0;
  }
  return provider.sslConnection()->uriSanPeerCertificate().size();
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_peer_uri_san(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* sans_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return false;
  }
  const auto& sans = provider.sslConnection()->uriSanPeerCertificate();
  for (size_t i = 0; i < sans.size(); ++i) {
    sans_out[i].ptr = const_cast<char*>(sans[i].data());
    sans_out[i].length = sans[i].size();
  }
  return true;
}

size_t envoy_dynamic_module_callback_access_logger_get_downstream_local_uri_san_size(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return 0;
  }
  return provider.sslConnection()->uriSanLocalCertificate().size();
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_local_uri_san(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* sans_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return false;
  }
  const auto& sans = provider.sslConnection()->uriSanLocalCertificate();
  for (size_t i = 0; i < sans.size(); ++i) {
    sans_out[i].ptr = const_cast<char*>(sans[i].data());
    sans_out[i].length = sans[i].size();
  }
  return true;
}

size_t envoy_dynamic_module_callback_access_logger_get_downstream_peer_dns_san_size(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return 0;
  }
  return provider.sslConnection()->dnsSansPeerCertificate().size();
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_peer_dns_san(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* sans_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return false;
  }
  const auto& sans = provider.sslConnection()->dnsSansPeerCertificate();
  for (size_t i = 0; i < sans.size(); ++i) {
    sans_out[i].ptr = const_cast<char*>(sans[i].data());
    sans_out[i].length = sans[i].size();
  }
  return true;
}

size_t envoy_dynamic_module_callback_access_logger_get_downstream_local_dns_san_size(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return 0;
  }
  return provider.sslConnection()->dnsSansLocalCertificate().size();
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_local_dns_san(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* sans_out) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  if (!provider.sslConnection()) {
    return false;
  }
  const auto& sans = provider.sslConnection()->dnsSansLocalCertificate();
  for (size_t i = 0; i < sans.size(); ++i) {
    sans_out[i].ptr = const_cast<char*>(sans[i].data());
    sans_out[i].length = sans[i].size();
  }
  return true;
}

// -----------------------------------------------------------------------------
// Access Logger Callbacks - Metadata and Dynamic State
// -----------------------------------------------------------------------------

bool envoy_dynamic_module_callback_access_logger_get_dynamic_metadata(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_name,
    envoy_dynamic_module_type_module_buffer path, envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  return ContextAccessor::getDynamicMetadata(*logger->stream_info_, filter_name, path, result);
}

bool envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_number(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_name,
    envoy_dynamic_module_type_module_buffer path, double* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  return ContextAccessor::getDynamicMetadataNumber(*logger->stream_info_, filter_name, path,
                                                   result);
}

bool envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_bool(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_name,
    envoy_dynamic_module_type_module_buffer path, bool* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  return ContextAccessor::getDynamicMetadataBool(*logger->stream_info_, filter_name, path, result);
}

bool envoy_dynamic_module_callback_access_logger_get_filter_state(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  // Outside a log event there is no stream to read.
  if (result == nullptr || logger->stream_info_ == nullptr) {
    return false;
  }
  const auto* object = logger->stream_info_->filterState().getDataReadOnlyGeneric(
      absl::string_view(key.ptr, key.length));
  if (object == nullptr) {
    return false;
  }
  // A bytes value is returned as stored, without a copy.
  if (const auto* bytes = dynamic_cast<const Envoy::Router::StringAccessor*>(object);
      bytes != nullptr) {
    const absl::string_view value = bytes->asString();
    *result = {value.data(), value.size()};
    return true;
  }
  // Any other object is returned as its serialized string, copied into the log event's scratch.
  auto serialized = object->serializeAsString();
  if (!serialized.has_value()) {
    return false;
  }
  const std::string& value =
      logEventScratch(*logger).filter_state_values_.emplace_back(std::move(*serialized));
  *result = {value.data(), value.size()};
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_local_reply_body(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  return ContextAccessor::getLocalReplyBody(*logger->log_context_, result);
}

bool envoy_dynamic_module_callback_access_logger_get_filter_state_field_string(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_filter_state_source source,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer field,
    envoy_dynamic_module_type_envoy_buffer* result) {
  *result = {nullptr, 0};
  const auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto value =
      ContextAccessor::getFilterStateField(*logger->stream_info_, source, key, field);
  const auto* string_value = absl::get_if<absl::string_view>(&value);
  if (string_value == nullptr) {
    return false;
  }
  *result = {string_value->data(), string_value->size()};
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_filter_state_field_int(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_filter_state_source source,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer field,
    int64_t* result) {
  const auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto value =
      ContextAccessor::getFilterStateField(*logger->stream_info_, source, key, field);
  const auto* number_value = absl::get_if<int64_t>(&value);
  if (number_value == nullptr) {
    return false;
  }
  *result = *number_value;
  return true;
}

// -----------------------------------------------------------------------------
// Access Logger Callbacks - Tracing
// -----------------------------------------------------------------------------

bool envoy_dynamic_module_callback_access_logger_get_trace_id(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return getActiveSpanId(logger_envoy_ptr, &LogEventScratch::trace_id_, &Tracing::Span::getTraceId,
                         result);
}

bool envoy_dynamic_module_callback_access_logger_get_span_id(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return getActiveSpanId(logger_envoy_ptr, &LogEventScratch::span_id_, &Tracing::Span::getSpanId,
                         result);
}

bool envoy_dynamic_module_callback_access_logger_is_trace_sampled(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  // Note: The Span interface doesn't expose a sampled() method. We check trace reason instead.
  return logger->stream_info_->traceReason() != Tracing::Reason::NotTraceable;
}

// -----------------------------------------------------------------------------
// Access Logger Callbacks - Additional Stream Info
// -----------------------------------------------------------------------------

bool envoy_dynamic_module_callback_access_logger_get_ja3_hash(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  const auto& hash = provider.ja3Hash();
  if (hash.empty()) {
    return false;
  }
  *result = {const_cast<char*>(hash.data()), hash.size()};
  return true;
}

bool envoy_dynamic_module_callback_access_logger_get_ja4_hash(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& provider = logger->stream_info_->downstreamAddressProvider();
  const auto& hash = provider.ja4Hash();
  if (hash.empty()) {
    return false;
  }
  *result = {const_cast<char*>(hash.data()), hash.size()};
  return true;
}

uint64_t envoy_dynamic_module_callback_access_logger_get_request_headers_bytes(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& headers = logger->log_context_->requestHeaders();
  return headers.has_value() ? headers->byteSize() : 0;
}

uint64_t envoy_dynamic_module_callback_access_logger_get_response_headers_bytes(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& headers = logger->log_context_->responseHeaders();
  return headers.has_value() ? headers->byteSize() : 0;
}

uint64_t envoy_dynamic_module_callback_access_logger_get_response_trailers_bytes(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto& trailers = logger->log_context_->responseTrailers();
  return trailers.has_value() ? trailers->byteSize() : 0;
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_protocol(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value() || !upstream->upstreamProtocol().has_value()) {
    return false;
  }
  const auto& protocol_str = Http::Utility::getProtocolString(upstream->upstreamProtocol().value());
  *result = {const_cast<char*>(protocol_str.data()), protocol_str.size()};
  return true;
}

int64_t envoy_dynamic_module_callback_access_logger_get_upstream_pool_ready_duration_ns(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  const auto upstream = logger->stream_info_->upstreamInfo();
  if (!upstream.has_value()) {
    return -1;
  }
  const auto& latency = upstream->upstreamTiming().connectionPoolCallbackLatency();
  if (!latency.has_value()) {
    return -1;
  }
  return std::chrono::duration_cast<std::chrono::nanoseconds>(latency.value()).count();
}

// -----------------------------------------------------------------------------
// Generic Attribute Accessors
// -----------------------------------------------------------------------------

bool envoy_dynamic_module_callback_access_logger_get_attribute_string(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_attribute_id attribute_id,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  return ContextAccessor::getAttributeString(*logger->stream_info_, attribute_id, result);
}

bool envoy_dynamic_module_callback_access_logger_get_attribute_int(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_attribute_id attribute_id, uint64_t* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  return ContextAccessor::getAttributeInt(*logger->stream_info_, *logger->log_context_,
                                          attribute_id, result);
}

bool envoy_dynamic_module_callback_access_logger_get_attribute_bool(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_attribute_id attribute_id, bool* result) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  return ContextAccessor::getAttributeBool(*logger->stream_info_, attribute_id, result);
}

// -----------------------------------------------------------------------------
// Deprecated ABI Wrappers
// -----------------------------------------------------------------------------
// These functions are deprecated and delegate to the generic attribute accessors.
// They are kept for backward compatibility with modules compiled against the
// previous ABI version (1.37). Use the generic attribute accessors instead.

uint32_t envoy_dynamic_module_callback_access_logger_get_response_code(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  uint64_t result = 0;
  if (envoy_dynamic_module_callback_access_logger_get_attribute_int(
          logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_ResponseCode, &result)) {
    return static_cast<uint32_t>(result);
  }
  return 0;
}

bool envoy_dynamic_module_callback_access_logger_get_response_code_details(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_ResponseCodeDetails, result);
}

bool envoy_dynamic_module_callback_access_logger_get_protocol(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_RequestProtocol, result);
}

bool envoy_dynamic_module_callback_access_logger_get_route_name(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_XdsRouteName, result);
}

bool envoy_dynamic_module_callback_access_logger_get_virtual_cluster_name(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_XdsVirtualClusterName, result);
}

uint32_t envoy_dynamic_module_callback_access_logger_get_attempt_count(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  uint64_t result = 0;
  envoy_dynamic_module_callback_access_logger_get_attribute_int(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_UpstreamRequestAttemptCount,
      &result);
  return static_cast<uint32_t>(result);
}

bool envoy_dynamic_module_callback_access_logger_get_connection_termination_details(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_ConnectionTerminationDetails,
      result);
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_transport_failure_reason(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_UpstreamTransportFailureReason,
      result);
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_tls_version(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_UpstreamTlsVersion, result);
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_peer_subject(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_UpstreamSubjectPeerCertificate,
      result);
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_local_subject(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_UpstreamSubjectLocalCertificate,
      result);
}

bool envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_digest(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_UpstreamSha256PeerCertificateDigest,
      result);
}

uint64_t envoy_dynamic_module_callback_access_logger_get_connection_id(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  uint64_t result = 0;
  envoy_dynamic_module_callback_access_logger_get_attribute_int(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_ConnectionId, &result);
  return result;
}

bool envoy_dynamic_module_callback_access_logger_is_mtls(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  bool result = false;
  if (envoy_dynamic_module_callback_access_logger_get_attribute_bool(
          logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_ConnectionMtls, &result)) {
    return result;
  }
  return false;
}

bool envoy_dynamic_module_callback_access_logger_get_requested_server_name(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_ConnectionRequestedServerName,
      result);
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_tls_version(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_ConnectionTlsVersion, result);
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_peer_subject(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_ConnectionSubjectPeerCertificate,
      result);
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_digest(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr,
      envoy_dynamic_module_type_attribute_id_ConnectionSha256PeerCertificateDigest, result);
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_local_subject(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_ConnectionSubjectLocalCertificate,
      result);
}

bool envoy_dynamic_module_callback_access_logger_get_request_id(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_RequestId, result);
}

bool envoy_dynamic_module_callback_access_logger_get_downstream_transport_failure_reason(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  return envoy_dynamic_module_callback_access_logger_get_attribute_string(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_ConnectionTransportFailureReason,
      result);
}

bool envoy_dynamic_module_callback_access_logger_is_health_check(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  bool result = false;
  envoy_dynamic_module_callback_access_logger_get_attribute_bool(
      logger_envoy_ptr, envoy_dynamic_module_type_attribute_id_HealthCheck, &result);
  return result;
}

// -----------------------------------------------------------------------------
// Metrics Callbacks
// -----------------------------------------------------------------------------

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_access_logger_config_define_counter(
    envoy_dynamic_module_type_access_logger_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name, size_t* counter_id_ptr) {
  auto* config = static_cast<DynamicModuleAccessLogConfig*>(config_envoy_ptr);
  if (config->stat_creation_frozen_) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  Stats::StatName main_stat_name =
      config->metrics().statNamePool().add(absl::string_view(name.ptr, name.length));
  Stats::Counter& c =
      Stats::Utility::counterFromStatNames(config->metrics().scope(), {main_stat_name});
  *counter_id_ptr = config->metrics().addCounter(MetricRegistry::CounterHandle(c));
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_access_logger_increment_counter(
    envoy_dynamic_module_type_access_logger_config_envoy_ptr config_envoy_ptr, size_t id,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleAccessLogConfig*>(config_envoy_ptr);
  auto counter = config->metrics().getCounterById(id);
  if (!counter.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  counter->add(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_access_logger_config_define_gauge(
    envoy_dynamic_module_type_access_logger_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name, size_t* gauge_id_ptr) {
  auto* config = static_cast<DynamicModuleAccessLogConfig*>(config_envoy_ptr);
  if (config->stat_creation_frozen_) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  Stats::StatName main_stat_name =
      config->metrics().statNamePool().add(absl::string_view(name.ptr, name.length));
  Stats::Gauge& g = Stats::Utility::gaugeFromStatNames(config->metrics().scope(), {main_stat_name},
                                                       Stats::Gauge::ImportMode::Accumulate);
  *gauge_id_ptr = config->metrics().addGauge(MetricRegistry::GaugeHandle(g));
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result envoy_dynamic_module_callback_access_logger_set_gauge(
    envoy_dynamic_module_type_access_logger_config_envoy_ptr config_envoy_ptr, size_t id,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleAccessLogConfig*>(config_envoy_ptr);
  auto gauge = config->metrics().getGaugeById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  gauge->set(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_access_logger_increment_gauge(
    envoy_dynamic_module_type_access_logger_config_envoy_ptr config_envoy_ptr, size_t id,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleAccessLogConfig*>(config_envoy_ptr);
  auto gauge = config->metrics().getGaugeById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  gauge->increase(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_access_logger_decrement_gauge(
    envoy_dynamic_module_type_access_logger_config_envoy_ptr config_envoy_ptr, size_t id,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleAccessLogConfig*>(config_envoy_ptr);
  auto gauge = config->metrics().getGaugeById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  gauge->decrease(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_access_logger_config_define_histogram(
    envoy_dynamic_module_type_access_logger_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name, size_t* histogram_id_ptr) {
  auto* config = static_cast<DynamicModuleAccessLogConfig*>(config_envoy_ptr);
  if (config->stat_creation_frozen_) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  Stats::StatName main_stat_name =
      config->metrics().statNamePool().add(absl::string_view(name.ptr, name.length));
  Stats::Histogram& h = Stats::Utility::histogramFromStatNames(
      config->metrics().scope(), {main_stat_name}, Stats::Histogram::Unit::Unspecified);
  *histogram_id_ptr = config->metrics().addHistogram(MetricRegistry::HistogramHandle(h));
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_access_logger_record_histogram_value(
    envoy_dynamic_module_type_access_logger_config_envoy_ptr config_envoy_ptr, size_t id,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleAccessLogConfig*>(config_envoy_ptr);
  auto histogram = config->metrics().getHistogramById(id);
  if (!histogram.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  histogram->recordValue(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

// -----------------------------------------------------------------------------
// Misc Callbacks
// -----------------------------------------------------------------------------
uint32_t envoy_dynamic_module_callback_access_logger_get_worker_index(
    envoy_dynamic_module_type_access_logger_envoy_ptr logger_envoy_ptr) {
  auto* logger = static_cast<ThreadLocalLogger*>(logger_envoy_ptr);
  return logger->worker_index_;
}

} // extern "C"

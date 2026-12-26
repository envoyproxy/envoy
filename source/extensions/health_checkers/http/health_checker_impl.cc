#include "source/extensions/health_checkers/http/health_checker_impl.h"

#include <cstdint>
#include <iterator>
#include <memory>

#include "envoy/config/core/v3/health_check.pb.h"
#include "envoy/data/core/v3/health_check_event.pb.h"
#include "envoy/server/health_checker_config.h"
#include "envoy/type/v3/http.pb.h"
#include "envoy/type/v3/range.pb.h"

#include "source/common/buffer/zero_copy_input_stream_impl.h"
#include "source/common/common/empty_string.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/macros.h"
#include "source/common/config/utility.h"
#include "source/common/config/well_known_names.h"
#include "source/common/grpc/common.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/header_utility.h"
#include "source/common/http/utility.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/socket_impl.h"
#include "source/common/network/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/router.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/upstream/host_utility.h"

#include "absl/container/flat_hash_map.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Upstream {

namespace {

// The health check metadata key under which HDS reports the response status code.
constexpr absl::string_view kReservedHealthMetadataKey = "http_status_code";
// Longest response header value kept as health check metadata; longer values are truncated.
constexpr size_t kMaxResponseHeaderMetadataValueSize = 256;

envoy::config::core::v3::RequestMethod
getMethod(const envoy::config::core::v3::RequestMethod config_method) {
  if (config_method == envoy::config::core::v3::METHOD_UNSPECIFIED) {
    return envoy::config::core::v3::GET;
  }

  return config_method;
}

// Maps the protocol negotiated by ALPN to a codec type: `h2` is HTTP/2 and `http/1.1` is HTTP/1.1.
// Anything else, including nothing negotiated at all, is `fallback`; with the default HTTP/1.1
// that is the same mapping as the data plane's HttpConnPoolImplMixed.
Http::CodecType codecTypeFromAlpn(absl::string_view alpn, Http::CodecType fallback) {
  if (alpn == Http::Utility::AlpnNames::get().Http2) {
    return Http::CodecType::HTTP2;
  }
  if (alpn == Http::Utility::AlpnNames::get().Http11) {
    return Http::CodecType::HTTP1;
  }
  return fallback;
}

std::vector<Http::LowerCaseString>
lowerCaseHeaderNames(const Protobuf::RepeatedPtrField<std::string>& names) {
  return {names.begin(), names.end()};
}

} // namespace

Upstream::HealthCheckerSharedPtr HttpHealthCheckerFactory::createCustomHealthChecker(
    const envoy::config::core::v3::HealthCheck& config,
    Server::Configuration::HealthCheckerFactoryContext& context) {
  return std::make_shared<ProdHttpHealthCheckerImpl>(context.cluster(), config, context,
                                                     context.eventLogger());
}

REGISTER_FACTORY(HttpHealthCheckerFactory, Server::Configuration::CustomHealthCheckerFactory);

HttpHealthCheckerImpl::HttpHealthCheckerImpl(
    const Cluster& cluster, const envoy::config::core::v3::HealthCheck& config,
    Server::Configuration::HealthCheckerFactoryContext& context,
    HealthCheckEventLoggerPtr&& event_logger)
    : HealthCheckerImplBase(cluster, config, context.mainThreadDispatcher(), context.runtime(),
                            context.api().randomGenerator(), std::move(event_logger),
                            context.healthFlagCallbacks()),
      path_(config.http_health_check().path()), host_value_(config.http_health_check().host()),
      method_(getMethod(config.http_health_check().method())),
      response_buffer_size_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config.http_health_check(), response_buffer_size, kDefaultMaxBytesInBuffer)),
      request_headers_parser_(THROW_OR_RETURN_VALUE(
          Router::HeaderParser::configure(config.http_health_check().request_headers_to_add(),
                                          config.http_health_check().request_headers_to_remove()),
          Router::HeaderParserPtr)),
      http_status_checker_(config.http_health_check().expected_statuses(),
                           config.http_health_check().retriable_statuses(),
                           static_cast<uint64_t>(Http::Code::OK)),
      response_headers_to_metadata_(
          lowerCaseHeaderNames(config.http_health_check().response_headers_to_metadata())),
      codec_client_type_(codecClientType(config.http_health_check().codec_client_type())),
      negotiate_codec_(config.http_health_check().use_alpn_protocol()),
      random_generator_(context.api().randomGenerator()) {
  // TODO(boteng): introduce additional validation for the authority and path headers
  // based on the default UHV when it is available.

  if (negotiate_codec_) {
    // The negotiating connection is TCP, so HTTP/3 is neither negotiable nor a usable fallback.
    if (codec_client_type_ == Http::CodecType::HTTP3) {
      throw EnvoyException(
          fmt::format("use_alpn_protocol cannot be combined with codec_client_type HTTP3 for the "
                      "health check of cluster {}",
                      cluster.info()->name()));
    }
    // ALPN needs a transport socket that negotiates it, so reject a cluster whose transport
    // sockets cannot, the same as the cluster's `auto_config` is rejected. Otherwise every probe
    // would silently fall back to HTTP/1.1. The same runtime key that lets `auto_config` load on
    // such a cluster applies here too, for a non-ALPN match that data connections never select.
    if (!cluster.info()->transportSocketMatcher().allMatchesSupportAlpn() &&
        !runtime_.snapshot().featureEnabled("config.do_not_validate_alpn_support", 0)) {
      throw EnvoyException(
          fmt::format("use_alpn_protocol configured for the health check of cluster {} "
                      "which has a non-ALPN transport socket",
                      cluster.info()->name()));
    }
  }

  for (const Http::LowerCaseString& header : response_headers_to_metadata_) {
    // A header under this key would overwrite the status code that HDS reports.
    if (header.get() == kReservedHealthMetadataKey) {
      throw EnvoyException(fmt::format("response_headers_to_metadata of the health check of "
                                       "cluster {} cannot contain the reserved name '{}'",
                                       cluster.info()->name(), kReservedHealthMetadataKey));
    }
  }

  // Process send payload.
  if (config.http_health_check().has_send()) {
    // Validate that the method supports a request body when payload is specified.
    // Use the same logic as HeaderUtility::requestShouldHaveNoBody(), except CONNECT is already
    // disallowed by proto validation.
    if (method_ == envoy::config::core::v3::GET || method_ == envoy::config::core::v3::HEAD ||
        method_ == envoy::config::core::v3::DELETE || method_ == envoy::config::core::v3::TRACE) {
      throw EnvoyException(
          fmt::format("HTTP health check cannot specify a request payload with method '{}'. "
                      "Only methods that support a request body (POST, PUT, PATCH, OPTIONS) can be "
                      "used with payload.",
                      envoy::config::core::v3::RequestMethod_Name(method_)));
    }

    // Process the payload and store it in the buffer once during construction.
    auto send_bytes_or_error = PayloadMatcher::loadProtoBytes(config.http_health_check().send());
    THROW_IF_NOT_OK_REF(send_bytes_or_error.status());

    // Copy the processed payload into the buffer once.
    for (const auto& segment : send_bytes_or_error.value()) {
      request_payload_.add(segment.data(), segment.size());
    }
  }

  auto bytes_or_error = PayloadMatcher::loadProtoBytes(config.http_health_check().receive());
  THROW_IF_NOT_OK_REF(bytes_or_error.status());
  receive_bytes_ = bytes_or_error.value();
  if (config.http_health_check().has_service_name_matcher()) {
    service_name_matcher_.emplace(config.http_health_check().service_name_matcher(),
                                  context.serverFactoryContext());
  }

  if (response_buffer_size_ != 0 && !receive_bytes_.empty()) {
    uint64_t total = 0;
    for (auto const& bytes : receive_bytes_) {
      total += bytes.size();
    }
    if (total > response_buffer_size_) {
      throw EnvoyException(fmt::format(
          "The expected response length '{}' is over than http health response buffer size '{}'",
          total, response_buffer_size_));
    }
  }
}

HttpHealthCheckerImpl::HttpStatusChecker::HttpStatusChecker(
    const Protobuf::RepeatedPtrField<envoy::type::v3::Int64Range>& expected_statuses,
    const Protobuf::RepeatedPtrField<envoy::type::v3::Int64Range>& retriable_statuses,
    uint64_t default_expected_status) {
  for (const auto& status_range : expected_statuses) {
    const auto start = static_cast<uint64_t>(status_range.start());
    const auto end = static_cast<uint64_t>(status_range.end());

    validateRange(start, end, "expected");

    expected_ranges_.emplace_back(std::make_pair(start, end));
  }

  if (expected_ranges_.empty()) {
    expected_ranges_.emplace_back(
        std::make_pair(default_expected_status, default_expected_status + 1));
  }

  for (const auto& status_range : retriable_statuses) {
    const auto start = static_cast<uint64_t>(status_range.start());
    const auto end = static_cast<uint64_t>(status_range.end());

    validateRange(start, end, "retriable");

    retriable_ranges_.emplace_back(std::make_pair(start, end));
  }
}

void HttpHealthCheckerImpl::HttpStatusChecker::validateRange(uint64_t start, uint64_t end,
                                                             absl::string_view range_type) {
  if (start >= end) {
    throw EnvoyException(fmt::format("Invalid http {} status range: expecting start < "
                                     "end, but found start={} and end={}",
                                     range_type, start, end));
  }

  if (start < 100) {
    throw EnvoyException(
        fmt::format("Invalid http {} status range: expecting start >= 100, but found start={}",
                    range_type, start));
  }

  if (end > 600) {
    throw EnvoyException(fmt::format(
        "Invalid http {} status range: expecting end <= 600, but found end={}", range_type, end));
  }
}

bool HttpHealthCheckerImpl::HttpStatusChecker::inRetriableRanges(uint64_t http_status) const {
  return inRanges(http_status, retriable_ranges_);
}

bool HttpHealthCheckerImpl::HttpStatusChecker::inExpectedRanges(uint64_t http_status) const {
  return inRanges(http_status, expected_ranges_);
}

bool HttpHealthCheckerImpl::HttpStatusChecker::inRanges(
    uint64_t http_status, const std::vector<std::pair<uint64_t, uint64_t>>& ranges) {
  for (const auto& range : ranges) {
    if (http_status >= range.first && http_status < range.second) {
      return true;
    }
  }

  return false;
}

Http::Protocol codecClientTypeToProtocol(Http::CodecType codec_client_type) {
  switch (codec_client_type) {
  case Http::CodecType::HTTP1:
    return Http::Protocol::Http11;
  case Http::CodecType::HTTP2:
    return Http::Protocol::Http2;
  case Http::CodecType::HTTP3:
    return Http::Protocol::Http3;
  }
  PANIC_DUE_TO_CORRUPT_ENUM
}

Http::Protocol HttpHealthCheckerImpl::configuredProtocol() const {
  return codecClientTypeToProtocol(codec_client_type_);
}

HttpHealthCheckerImpl::HttpActiveHealthCheckSession::HttpActiveHealthCheckSession(
    HttpHealthCheckerImpl& parent, const HostSharedPtr& host)
    : ActiveHealthCheckSession(parent, host), parent_(parent),
      response_body_(std::make_unique<Buffer::OwnedImpl>()),
      hostname_(
          HealthCheckerFactory::getHostname(host, parent_.host_value_, parent_.cluster_.info())),
      local_connection_info_provider_(std::make_shared<Network::ConnectionInfoSetterImpl>(
          Network::Utility::getCanonicalIpv4LoopbackAddress(),
          Network::Utility::getCanonicalIpv4LoopbackAddress())),
      protocol_(codecClientTypeToProtocol(parent_.codec_client_type_)),
      collects_response_headers_(!parent_.response_headers_to_metadata_.empty()) {}

HttpHealthCheckerImpl::HttpActiveHealthCheckSession::~HttpActiveHealthCheckSession() {
  ASSERT(client_ == nullptr);
  ASSERT(negotiating_connection_ == nullptr);
}

void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::onDeferredDelete() {
  // The host outlives this session and may be reused by a health checker that does not collect
  // response headers, so do not leave the metadata of this session's responses on it.
  if (collects_response_headers_) {
    host_->setHealthCheckMetadata({});
  }
  abortNegotiatingConnection();
  if (client_) {
    // If there is an active request it will get reset, so make sure we ignore the reset.
    expect_reset_ = true;
    client_->close(Network::ConnectionCloseType::Abort);
  }
  // close() does not raise another event when the socket is already going away in this same
  // callback (the health-check connection failure that raced with cluster removal). The client
  // would otherwise still be owned here and destroyed on the connection's stack.
  if (client_ != nullptr) {
    parent_.dispatcher_.deferredDelete(std::move(client_));
  }
}

void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::abortNegotiatingConnection() {
  if (negotiating_connection_ == nullptr) {
    return;
  }
  negotiating_connection_->removeConnectionCallbacks(negotiating_connection_callback_impl_);
  negotiating_connection_->close(Network::ConnectionCloseType::Abort);
  parent_.dispatcher_.deferredDelete(std::move(negotiating_connection_));
}

void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::decodeHeaders(
    Http::ResponseHeaderMapPtr&& headers, bool end_stream) {
  ASSERT(!response_headers_);
  response_headers_ = std::move(headers);
  if (end_stream) {
    onResponseComplete();
  }
}

void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::decodeData(Buffer::Instance& data,
                                                                     bool end_stream) {
  if (parent_.response_buffer_size_ != 0) {
    if (!parent_.receive_bytes_.empty() &&
        response_body_->length() < parent_.response_buffer_size_) {
      response_body_->move(data, parent_.response_buffer_size_ - response_body_->length());
    }
  } else {
    if (!parent_.receive_bytes_.empty()) {
      response_body_->move(data, data.length());
    }
  }

  if (end_stream) {
    onResponseComplete();
  }
}

void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::onEvent(Network::ConnectionEvent event) {
  if (event == Network::ConnectionEvent::RemoteClose ||
      event == Network::ConnectionEvent::LocalClose) {
    // For the raw disconnect event, we are either between intervals in which case we already have
    // a timer setup, or we did the close or got a reset, in which case we already setup a new
    // timer. There is nothing to do here other than blow away the client.
    response_headers_.reset();
    response_body_->drain(response_body_->length());
    // Teardown may already have released the client, and the parent health checker with it. Do not
    // touch the parent when there is nothing left to delete.
    if (client_ == nullptr) {
      return;
    }
    parent_.dispatcher_.deferredDelete(std::move(client_));
  }
}

// TODO(lilika) : Support connection pooling
void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::onInterval() {
  if (!client_) {
    ASSERT(negotiating_connection_ == nullptr);
    Upstream::Host::CreateConnectionData conn =
        host_->createHealthCheckConnection(parent_.dispatcher_, parent_.transportSocketOptions(),
                                           parent_.transportSocketMatchMetadata().get());
    // Connection creation can fail, e.g. when binding to a configured network namespace that is
    // no longer available. Treat this as a network failure rather than crashing on a null
    // dereference below.
    if (conn.connection_ == nullptr) {
      handleFailure(envoy::data::core::v3::NETWORK);
      return;
    }

    // With `use_alpn_protocol` the codec is unknown until the handshake completes, so only connect
    // here; onNegotiatingConnectionEvent() chooses the codec and sends the request once Connected
    // arrives. A pinned codec builds the codec client now and sends immediately.
    if (parent_.negotiate_codec_) {
      expect_reset_ = false;
      reuse_connection_ = parent_.reuse_connection_;
      negotiating_connection_ = std::move(conn.connection_);
      negotiating_connection_->addConnectionCallbacks(negotiating_connection_callback_impl_);
      // Apply the connection settings that the codec client would otherwise have applied before
      // connecting, so that the connect and the handshake behave as they did when the codec client
      // was created up front.
      negotiating_connection_->detectEarlyCloseWhenReadDisabled(false);
      negotiating_connection_->noDelay(true);
      negotiating_connection_->connect();
      return;
    }

    initCodecClient(conn, parent_.codec_client_type_);
    expect_reset_ = false;
    reuse_connection_ = parent_.reuse_connection_;
  }

  sendRequest();
}

void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::initCodecClient(
    Upstream::Host::CreateConnectionData& data, Http::CodecType codec_type) {
  client_.reset(parent_.createCodecClient(data, codec_type));
  client_->addConnectionCallbacks(connection_callback_impl_);
  client_->setCodecConnectionCallbacks(http_connection_callback_impl_);
  protocol_ = codecClientTypeToProtocol(codec_type);
}

void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::onNegotiatingConnectionEvent(
    Network::ConnectionEvent event) {
  ASSERT(negotiating_connection_ != nullptr);

  if (event == Network::ConnectionEvent::RemoteClose ||
      event == Network::ConnectionEvent::LocalClose) {
    ENVOY_CONN_LOG(debug, "connect failure reason={} health_flags={}", *negotiating_connection_,
                   negotiating_connection_->transportFailureReason(),
                   HostUtility::healthFlagsToString(*host_));
    negotiating_connection_->removeConnectionCallbacks(negotiating_connection_callback_impl_);
    parent_.dispatcher_.deferredDelete(std::move(negotiating_connection_));
    handleFailure(envoy::data::core::v3::NETWORK);
    return;
  }

  // Proceed once the handshake has completed and the negotiated protocol is known.
  if (event != Network::ConnectionEvent::Connected) {
    return;
  }

  const std::string alpn = negotiating_connection_->nextProtocol();
  const Http::CodecType codec_type = codecTypeFromAlpn(alpn, parent_.codec_client_type_);
  ENVOY_CONN_LOG(debug, "health check negotiated alpn='{}', using {}", *negotiating_connection_,
                 alpn, Http::Utility::getProtocolString(codecClientTypeToProtocol(codec_type)));

  // The handshake completed, so the negotiated protocol is finally known. Choose the codec from
  // it, hand the live connection to a codec client, and send the request.
  negotiating_connection_->removeConnectionCallbacks(negotiating_connection_callback_impl_);
  Upstream::Host::CreateConnectionData data{std::move(negotiating_connection_), host_};
  initCodecClient(data, codec_type);
  sendRequest();
}

void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::sendRequest() {
  Http::RequestEncoder* request_encoder = &client_->newStream(*this);
  request_encoder->getStream().addCallbacks(*this);
  request_in_flight_ = true;

  const auto request_headers = Http::createHeaderMap<Http::RequestHeaderMapImpl>(
      {{Http::Headers::get().Method, envoy::config::core::v3::RequestMethod_Name(parent_.method_)},
       {Http::Headers::get().Host, hostname_},
       {Http::Headers::get().Path, parent_.path_},
       {Http::Headers::get().UserAgent, Http::Headers::get().UserAgentValues.EnvoyHealthChecker}});
  Router::FilterUtility::setUpstreamScheme(
      *request_headers,
      // Here there is no downstream connection so scheme will be based on
      // upstream crypto
      false, host_->transportSocketFactory().implementsSecureTransport(), true);
  StreamInfo::StreamInfoImpl stream_info(protocol_, parent_.dispatcher_.timeSource(),
                                         local_connection_info_provider_,
                                         StreamInfo::FilterState::LifeSpan::FilterChain);
  stream_info.setUpstreamInfo(std::make_shared<StreamInfo::UpstreamInfoImpl>());
  stream_info.upstreamInfo()->setUpstreamHost(host_);
  parent_.request_headers_parser_->evaluateHeaders(*request_headers, stream_info);

  // Check if we have a payload to send.
  const bool has_payload = parent_.request_payload_.length() > 0;
  if (has_payload) {
    // Set Content-Length header for the payload.
    request_headers->setContentLength(parent_.request_payload_.length());
  }

  auto status = request_encoder->encodeHeaders(*request_headers, !has_payload);
  // Encoding will only fail if required request headers are missing.
  ASSERT(status.ok());

  // Send the payload as request body if specified.
  if (has_payload) {
    // Copy the payload buffer to send (we need to preserve the original for reuse).
    Buffer::OwnedImpl payload_copy;
    payload_copy.add(parent_.request_payload_);
    request_encoder->encodeData(payload_copy, true);
  }
}

void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::onResetStream(Http::StreamResetReason,
                                                                        absl::string_view) {
  // Cluster teardown sets this before close, and a same-iteration socket error can reset the
  // stream after client_ has already been released. Do not log through the connection or record
  // another failure in that case.
  if (expect_reset_ || detached()) {
    request_in_flight_ = false;
    return;
  }

  request_in_flight_ = false;
  if (client_ == nullptr) {
    return;
  }
  ENVOY_CONN_LOG(debug, "connection/stream error health_flags={}", *client_,
                 HostUtility::healthFlagsToString(*host_));

  if (client_ && !reuse_connection_) {
    client_->close(Network::ConnectionCloseType::Abort);
  }

  handleFailure(envoy::data::core::v3::NETWORK);
}

void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::onGoAway(
    Http::GoAwayErrorCode error_code) {
  ENVOY_CONN_LOG(debug, "connection going away goaway_code={}, health_flags={}", *client_,
                 static_cast<int>(error_code), HostUtility::healthFlagsToString(*host_));

  if (request_in_flight_ && error_code == Http::GoAwayErrorCode::NoError) {
    // The server is starting a graceful shutdown. Allow the in flight request
    // to finish without treating this as a health check error, and then
    // reconnect.
    reuse_connection_ = false;
    return;
  }

  if (request_in_flight_) {
    // Record this as a failed health check.
    handleFailure(envoy::data::core::v3::NETWORK);
  }

  if (client_) {
    expect_reset_ = true;
    client_->close(Network::ConnectionCloseType::Abort);
  }
}

HttpHealthCheckerImpl::HttpActiveHealthCheckSession::HealthCheckResult
HttpHealthCheckerImpl::HttpActiveHealthCheckSession::healthCheckResult(uint64_t response_code) {
  ENVOY_CONN_LOG(debug, "hc response_code={} health_flags={}", *client_, response_code,
                 HostUtility::healthFlagsToString(*host_));

  if (!parent_.receive_bytes_.empty()) {
    // If the expected response is set, check the first 1024 bytes of actual response if contains
    // the expected response.
    if (!PayloadMatcher::match(parent_.receive_bytes_, *response_body_)) {
      if (response_headers_->EnvoyImmediateHealthCheckFail() != nullptr) {
        parent_.health_flag_callbacks_.set(*host_,
                                           Host::HealthFlag::EXCLUDED_VIA_IMMEDIATE_HC_FAIL);
      }
      return HealthCheckResult::Failed;
    }
    ENVOY_CONN_LOG(debug, "hc http response body healthcheck passed", *client_);
  }

  if (!parent_.http_status_checker_.inExpectedRanges(response_code)) {
    // If the HTTP response code would indicate failure AND the immediate health check
    // failure header is set, exclude the host from LB.
    // TODO(mattklein123): We could consider doing this check for any HTTP response code, but this
    // seems like the least surprising behavior and we could consider relaxing this in the future.
    // TODO(mattklein123): This will not force a host set rebuild of the host was already failed.
    // This is something we could do in the future but seems unnecessary right now.
    if (response_headers_->EnvoyImmediateHealthCheckFail() != nullptr) {
      parent_.health_flag_callbacks_.set(*host_, Host::HealthFlag::EXCLUDED_VIA_IMMEDIATE_HC_FAIL);
    }

    if (parent_.http_status_checker_.inRetriableRanges(response_code)) {
      return HealthCheckResult::Retriable;
    } else {
      return HealthCheckResult::Failed;
    }
  }

  const auto degraded = response_headers_->EnvoyDegraded() != nullptr;

  if (parent_.service_name_matcher_.has_value() &&
      parent_.runtime_.snapshot().featureEnabled("health_check.verify_cluster", 100UL)) {
    parent_.stats_.verify_cluster_.inc();
    std::string service_cluster_healthchecked =
        response_headers_->EnvoyUpstreamHealthCheckedCluster()
            ? std::string(response_headers_->getEnvoyUpstreamHealthCheckedClusterValue())
            : EMPTY_STRING;
    if (parent_.service_name_matcher_->match(service_cluster_healthchecked)) {
      return degraded ? HealthCheckResult::Degraded : HealthCheckResult::Succeeded;
    } else {
      return HealthCheckResult::Failed;
    }
  }

  return degraded ? HealthCheckResult::Degraded : HealthCheckResult::Succeeded;
}

void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::onResponseComplete() {
  request_in_flight_ = false;

  // Extract the HTTP response code for inclusion in health check events.
  const uint64_t response_code =
      response_headers_ != nullptr ? Http::Utility::getResponseStatus(*response_headers_) : 0;

  // Store the raw HTTP response code on the host for HDS metadata reporting.
  if (response_headers_ != nullptr) {
    host_->setLastHealthCheckHttpStatus(response_code);
    // Only touch the host's health check metadata when response headers are configured.
    if (collects_response_headers_) {
      absl::flat_hash_map<std::string, std::string> metadata;
      for (const Http::LowerCaseString& header : parent_.response_headers_to_metadata_) {
        const auto value = Http::HeaderUtility::getAllOfHeaderAsString(*response_headers_, header);
        if (value.result().has_value()) {
          // The value comes from the upstream and is reported in a protobuf string, so it must be
          // valid UTF-8, and it is bounded in size.
          metadata.emplace(header.get(),
                           MessageUtil::sanitizeUtf8String(value.result().value().substr(
                               0, kMaxResponseHeaderMetadataValueSize)));
        }
      }
      host_->setHealthCheckMetadata(std::move(metadata));
    }
  }

  switch (healthCheckResult(response_code)) {
  case HealthCheckResult::Succeeded:
    handleSuccess(false);
    break;
  case HealthCheckResult::Degraded:
    handleSuccess(true);
    break;
  case HealthCheckResult::Failed:
    handleFailure(envoy::data::core::v3::ACTIVE, /*retriable=*/false,
                  /*http_status_code=*/response_code);
    break;
  case HealthCheckResult::Retriable:
    handleFailure(envoy::data::core::v3::ACTIVE, /*retriable=*/true,
                  /*http_status_code=*/response_code);
    break;
  }

  if (shouldClose()) {
    client_->close(Network::ConnectionCloseType::Abort);
  }

  response_headers_.reset();
  response_body_->drain(response_body_->length());
}

// It is possible for this session to have been deferred destroyed inline in handleFailure()
// above so make sure we still have a connection that we might need to close.
bool HttpHealthCheckerImpl::HttpActiveHealthCheckSession::shouldClose() const {
  if (client_ == nullptr) {
    return false;
  }

  if (!reuse_connection_) {
    return true;
  }

  return Http::HeaderUtility::shouldCloseConnection(client_->protocol(), *response_headers_);
}

void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::onNetworkFailure() {
  // There is no response to take header values from, so do not let HDS keep reporting those of an
  // earlier response.
  if (collects_response_headers_) {
    host_->setHealthCheckMetadata({});
  }
}

void HttpHealthCheckerImpl::HttpActiveHealthCheckSession::onTimeout() {
  request_in_flight_ = false;
  if (negotiating_connection_) {
    ENVOY_CONN_LOG(debug, "connect timeout health_flags={}", *negotiating_connection_,
                   HostUtility::healthFlagsToString(*host_));
    // The caller records the timeout as a failure. abortNegotiatingConnection() detaches the
    // callbacks before closing, so the close it triggers is not reported a second time.
    abortNegotiatingConnection();
    return;
  }

  if (client_) {
    ENVOY_CONN_LOG(debug, "connection/stream timeout health_flags={}", *client_,
                   HostUtility::healthFlagsToString(*host_));

    // If there is an active request it will get reset, so make sure we ignore the reset.
    expect_reset_ = true;

    client_->close(Network::ConnectionCloseType::Abort);
  }
}

Http::CodecType
HttpHealthCheckerImpl::codecClientType(const envoy::type::v3::CodecClientType& type) {
  switch (type) {
    PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
  case envoy::type::v3::HTTP3:
    return Http::CodecType::HTTP3;
  case envoy::type::v3::HTTP2:
    return Http::CodecType::HTTP2;
  case envoy::type::v3::HTTP1:
    return Http::CodecType::HTTP1;
  }
  PANIC_DUE_TO_CORRUPT_ENUM
}

Http::CodecClient*
ProdHttpHealthCheckerImpl::createCodecClient(Upstream::Host::CreateConnectionData& data,
                                             Http::CodecType codec_type) {
  return new Http::CodecClientProd(codec_type, std::move(data.connection_), data.host_description_,
                                   dispatcher_, random_generator_, transportSocketOptions());
}

} // namespace Upstream
} // namespace Envoy

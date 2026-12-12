#include "contrib/ldap_starttls_inspector/filters/listener/source/ldap_starttls_inspector.h"

#include <string>

#include "envoy/network/listen_socket.h"
#include "envoy/stats/scope.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/assert.h"
#include "source/common/protobuf/utility.h"

namespace Envoy {
namespace Extensions {
namespace ListenerFilters {
namespace LdapStartTlsInspector {

Config::Config(Stats::Scope& scope, const ProtoConfig& proto_config)
    : stats_(LdapStartTlsInspectorStats{ALL_LDAP_STARTTLS_INSPECTOR_STATS(
          POOL_COUNTER_PREFIX(scope, "ldap_starttls_inspector"),
          POOL_HISTOGRAM_PREFIX(scope, "ldap_starttls_inspector"))}),
      max_message_size_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(proto_config, max_message_size,
                                                        DEFAULT_MAX_MESSAGE_SIZE)),
      timeout_(std::chrono::milliseconds(
          PROTOBUF_GET_MS_OR_DEFAULT(proto_config, timeout, DEFAULT_TIMEOUT_MS))) {}

Filter::Filter(const ConfigSharedPtr& config) : config_(config) {}

Network::FilterStatus Filter::onAccept(Network::ListenerFilterCallbacks& cb) {
  ENVOY_LOG(trace, "ldap starttls inspector: new connection accepted");
  cb_ = &cb;

  if (config_->timeout().count() > 0) {
    timeout_timer_ = cb.dispatcher().createTimer([this]() { onTimeout(); });
    timeout_timer_->enableTimer(config_->timeout());
  }

  return Network::FilterStatus::StopIteration;
}

Network::FilterStatus Filter::onData(Network::ListenerFilterBuffer& buffer) {
  switch (state_) {
  case FilterState::Initial:
    break;
  case FilterState::Done:
    return Network::FilterStatus::Continue;
  case FilterState::Error:
    return closeSocket();
  }

  const auto raw_slice = buffer.rawSlice();
  ENVOY_LOG(trace, "ldap starttls inspector: onData called with {} bytes", raw_slice.len_);

  StartTlsRequest request;
  const ParseResult result =
      parseStartTlsRequest(static_cast<const uint8_t*>(raw_slice.mem_), raw_slice.len_,
                           config_->maxMessageSize(), request);

  switch (result) {
  case ParseResult::NeedMoreData:
    return Network::FilterStatus::StopIteration;
  case ParseResult::StartTls:
    return respond(buffer, request, buildStartTlsResponse(request.message_id_tlv),
                   config_->stats().starttls_requested_);
  case ParseResult::CriticalControl:
    // Not supporting any control, the request must not be performed (RFC 4511 section 4.1.11).
    ENVOY_LOG(debug, "ldap starttls inspector: unsupported critical control in the request");
    return respond(buffer, request,
                   buildUnavailableCriticalExtensionResponse(request.message_id_tlv),
                   config_->stats().critical_control_rejected_);
  case ParseResult::NotStartTls:
    ENVOY_LOG(debug, "ldap starttls inspector: not a StartTLS request");
    config_->stats().starttls_not_requested_.inc();
    break;
  case ParseResult::TooLarge:
    ENVOY_LOG(debug, "ldap starttls inspector: message exceeds {} bytes",
              config_->maxMessageSize());
    config_->stats().message_too_large_.inc();
    break;
  case ParseResult::ProtocolError:
    ENVOY_LOG(debug, "ldap starttls inspector: malformed BER");
    config_->stats().protocol_error_.inc();
    break;
  }

  // Leave the connection untouched for the rest of the filter chain.
  done(raw_slice.len_);
  return Network::FilterStatus::Continue;
}

Network::FilterStatus Filter::respond(Network::ListenerFilterBuffer& buffer,
                                      const StartTlsRequest& request, const std::string& message,
                                      Stats::Counter& counter) {
  // Consume the request first so that the next listener filter (tls_inspector) only sees what
  // the client sends after our response, i.e. the ClientHello.
  if (!buffer.drain(request.message_length)) {
    ENVOY_LOG(debug, "ldap starttls inspector: failed to drain the StartTLS request");
    config_->stats().protocol_error_.inc();
    return closeSocket();
  }

  Buffer::OwnedImpl response(message);
  const uint64_t response_size = response.length();
  const auto result = cb_->socket().ioHandle().write(response);
  if (!result.ok() || result.return_value_ != response_size) {
    ENVOY_LOG(debug, "ldap starttls inspector: failed to write the StartTLS response");
    config_->stats().write_failed_.inc();
    return closeSocket();
  }

  ENVOY_LOG(debug, "ldap starttls inspector: answered StartTLS request");
  counter.inc();
  done(request.message_length);
  return Network::FilterStatus::Continue;
}

Network::FilterStatus Filter::closeSocket() {
  state_ = FilterState::Error;
  if (timeout_timer_) {
    timeout_timer_->disableTimer();
    timeout_timer_.reset();
  }
  cb_->socket().ioHandle().close();
  return Network::FilterStatus::StopIteration;
}

void Filter::onTimeout() {
  ENVOY_LOG(debug, "ldap starttls inspector: timeout waiting for the first LDAP message");
  if (state_ != FilterState::Initial) {
    return;
  }
  config_->stats().message_timeout_.inc();
  state_ = FilterState::Error;
  cb_->socket().ioHandle().close();
  // Closing the socket from a timer doesn't reach the listener filter manager, so tell it that
  // this filter failed. Otherwise the pending socket stays around until the listener filter
  // timeout, which is never when that is 0.
  cb_->continueFilterChain(false);
}

void Filter::done(uint64_t bytes_processed) {
  if (timeout_timer_) {
    timeout_timer_->disableTimer();
    timeout_timer_.reset();
  }
  state_ = FilterState::Done;
  config_->stats().bytes_processed_.recordValue(bytes_processed);
}

} // namespace LdapStartTlsInspector
} // namespace ListenerFilters
} // namespace Extensions
} // namespace Envoy

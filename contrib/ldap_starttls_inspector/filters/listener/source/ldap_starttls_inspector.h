#pragma once

#include <chrono>
#include <cstdint>
#include <memory>

#include "envoy/event/timer.h"
#include "envoy/network/filter.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"

#include "source/common/common/logger.h"

#include "contrib/envoy/extensions/filters/listener/ldap_starttls_inspector/v3alpha/ldap_starttls_inspector.pb.h"
#include "contrib/ldap_starttls_inspector/filters/listener/source/ldap_message_parser.h"

namespace Envoy {
namespace Extensions {
namespace ListenerFilters {
namespace LdapStartTlsInspector {

using ProtoConfig =
    envoy::extensions::filters::listener::ldap_starttls_inspector::v3alpha::LdapStartTlsInspector;

/**
 * All stats for the LDAP StartTLS inspector. @see stats_macros.h
 */
#define ALL_LDAP_STARTTLS_INSPECTOR_STATS(COUNTER, HISTOGRAM)                                      \
  COUNTER(starttls_requested)                                                                      \
  COUNTER(starttls_not_requested)                                                                  \
  COUNTER(message_too_large)                                                                       \
  COUNTER(message_timeout)                                                                         \
  COUNTER(protocol_error)                                                                          \
  COUNTER(critical_control_rejected)                                                               \
  COUNTER(write_failed)                                                                            \
  HISTOGRAM(bytes_processed, Bytes)

/**
 * Definition of all stats for the LDAP StartTLS inspector. @see stats_macros.h
 */
struct LdapStartTlsInspectorStats {
  ALL_LDAP_STARTTLS_INSPECTOR_STATS(GENERATE_COUNTER_STRUCT, GENERATE_HISTOGRAM_STRUCT)
};

enum class FilterState {
  // Waiting for the first LDAP message.
  Initial,
  // Inspection is finished, the rest of the listener filter chain takes over.
  Done,
  // Unrecoverable error, the socket was closed.
  Error
};

/**
 * Global configuration for the LDAP StartTLS inspector.
 */
class Config {
public:
  Config(Stats::Scope& scope, const ProtoConfig& proto_config);

  const LdapStartTlsInspectorStats& stats() const { return stats_; }
  uint32_t maxMessageSize() const { return max_message_size_; }
  std::chrono::milliseconds timeout() const { return timeout_; }

  // A StartTLS request is 31 bytes. 512 leaves room for a few controls.
  static constexpr uint32_t DEFAULT_MAX_MESSAGE_SIZE = 512;
  static constexpr uint32_t DEFAULT_TIMEOUT_MS = 10000;

private:
  LdapStartTlsInspectorStats stats_;
  const uint32_t max_message_size_;
  const std::chrono::milliseconds timeout_;
};

using ConfigSharedPtr = std::shared_ptr<Config>;

/**
 * LDAP StartTLS inspector listener filter.
 */
class Filter : public Network::ListenerFilter, Logger::Loggable<Logger::Id::filter> {
public:
  Filter(const ConfigSharedPtr& config);

  // Network::ListenerFilter
  Network::FilterStatus onAccept(Network::ListenerFilterCallbacks& cb) override;
  Network::FilterStatus onData(Network::ListenerFilterBuffer& buffer) override;
  size_t maxReadBytes() const override { return config_->maxMessageSize(); }

private:
  Network::FilterStatus respond(Network::ListenerFilterBuffer& buffer,
                                const StartTlsRequest& request, const std::string& message,
                                Stats::Counter& counter);
  Network::FilterStatus closeSocket();
  void onTimeout();
  void done(uint64_t bytes_processed);

  ConfigSharedPtr config_;
  Network::ListenerFilterCallbacks* cb_{nullptr};
  FilterState state_{FilterState::Initial};
  Event::TimerPtr timeout_timer_;
};

} // namespace LdapStartTlsInspector
} // namespace ListenerFilters
} // namespace Extensions
} // namespace Envoy

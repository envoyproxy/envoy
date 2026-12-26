#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace ListenerFilters {
namespace LdapStartTlsInspector {

// Object identifier of the LDAP StartTLS extended operation (RFC 4511 section 4.14.1).
constexpr absl::string_view START_TLS_OID = "1.3.6.1.4.1.1466.20037";

enum class ParseResult {
  // Not enough bytes yet to decide.
  NeedMoreData,
  // A complete StartTLS ExtendedRequest.
  StartTls,
  // A complete StartTLS ExtendedRequest carrying a control with criticality TRUE. The filter
  // supports no controls, so RFC 4511 section 4.1.11 requires unavailableCriticalExtension.
  CriticalControl,
  // Not LDAP, or an LDAP message that is not a StartTLS request.
  NotStartTls,
  // Starts like an LDAP message but the BER is malformed.
  ProtocolError,
  // The message claims to be larger than the configured limit.
  TooLarge,
};

struct StartTlsRequest {
  // Total size of the LDAPMessage on the wire, including the outer SEQUENCE header.
  size_t message_length{0};
  // The messageID INTEGER as received, tag and length included, so it can be echoed back as is.
  std::string message_id_tlv;
};

/**
 * Minimal BER decoder that recognises an LDAP v3 StartTLS ExtendedRequest at the start of
 * data. It never reads past data + len and never looks at more than max_message_size bytes.
 * request is only filled in when StartTls or CriticalControl is returned.
 */
ParseResult parseStartTlsRequest(const uint8_t* data, size_t len, uint32_t max_message_size,
                                 StartTlsRequest& request);

/**
 * Builds the LDAPMessage carrying a successful StartTLS ExtendedResponse.
 * @param message_id_tlv the messageID INTEGER of the request, tag and length included.
 */
std::string buildStartTlsResponse(const std::string& message_id_tlv);

/**
 * Builds the LDAPMessage answering a StartTLS request that carries an unsupported critical
 * control: an ExtendedResponse with resultCode unavailableCriticalExtension(12).
 * @param message_id_tlv the messageID INTEGER of the request, tag and length included.
 */
std::string buildUnavailableCriticalExtensionResponse(const std::string& message_id_tlv);

} // namespace LdapStartTlsInspector
} // namespace ListenerFilters
} // namespace Extensions
} // namespace Envoy

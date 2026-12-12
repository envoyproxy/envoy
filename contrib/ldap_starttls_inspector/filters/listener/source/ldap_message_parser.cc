#include "contrib/ldap_starttls_inspector/filters/listener/source/ldap_message_parser.h"

#include <cstring>

namespace Envoy {
namespace Extensions {
namespace ListenerFilters {
namespace LdapStartTlsInspector {
namespace {

// BER tags used by the StartTLS exchange.
constexpr uint8_t TAG_SEQUENCE = 0x30;          // LDAPMessage
constexpr uint8_t TAG_BOOLEAN = 0x01;           // criticality
constexpr uint8_t TAG_INTEGER = 0x02;           // messageID
constexpr uint8_t TAG_ENUMERATED = 0x0a;        // resultCode
constexpr uint8_t TAG_OCTET_STRING = 0x04;      // matchedDN, diagnosticMessage
constexpr uint8_t TAG_EXTENDED_REQUEST = 0x77;  // [APPLICATION 23], constructed
constexpr uint8_t TAG_EXTENDED_RESPONSE = 0x78; // [APPLICATION 24], constructed
constexpr uint8_t TAG_CONTROLS = 0xa0;          // [0] constructed
constexpr uint8_t TAG_REQUEST_NAME = 0x80;      // [0] primitive
constexpr uint8_t TAG_RESPONSE_NAME = 0x8a;     // [10] primitive

// LDAPResult resultCode values (RFC 4511 appendix A).
constexpr uint8_t RESULT_SUCCESS = 0;
constexpr uint8_t RESULT_UNAVAILABLE_CRITICAL_EXTENSION = 12;

// A messageID is an INTEGER 0..2^31-1, so at most 4 content bytes.
constexpr size_t MAX_MESSAGE_ID_CONTENT = 4;
// Length of the length field is capped at 4 bytes, anything above is "too large" anyway.
constexpr size_t MAX_LENGTH_OCTETS = 4;

enum class LengthResult { Ok, NeedMoreData, Invalid, TooLarge };

// Decodes a BER definite length starting at p. On Ok, value is the content length and consumed
// the number of bytes the length field takes.
LengthResult readLength(const uint8_t* p, size_t avail, uint64_t& value, size_t& consumed) {
  if (avail < 1) {
    return LengthResult::NeedMoreData;
  }
  const uint8_t first = p[0];
  if (first < 0x80) {
    value = first;
    consumed = 1;
    return LengthResult::Ok;
  }
  if (first == 0x80) {
    // Indefinite length, not allowed in LDAP (RFC 4511 section 5.1).
    return LengthResult::Invalid;
  }
  if (first == 0xff) {
    // Reserved by X.690.
    return LengthResult::Invalid;
  }
  const size_t octets = first & 0x7f;
  if (octets > MAX_LENGTH_OCTETS) {
    return LengthResult::TooLarge;
  }
  if (avail < 1 + octets) {
    return LengthResult::NeedMoreData;
  }
  uint64_t v = 0;
  for (size_t i = 0; i < octets; i++) {
    v = (v << 8) | p[1 + i];
  }
  value = v;
  consumed = 1 + octets;
  return LengthResult::Ok;
}

// Reads the header of the TLV at p and checks that its content fits in avail. header is the size
// of tag plus length field.
bool readTlv(const uint8_t* p, size_t avail, uint8_t& tag, size_t& header, size_t& content_len) {
  if (avail < 1) {
    return false;
  }
  uint64_t value = 0;
  size_t consumed = 0;
  if (readLength(p + 1, avail - 1, value, consumed) != LengthResult::Ok ||
      value > avail - 1 - consumed) {
    return false;
  }
  tag = p[0];
  header = 1 + consumed;
  content_len = static_cast<size_t>(value);
  return true;
}

enum class ControlsResult { NoCriticalControl, CriticalControl, Malformed };

// Scans the optional [0] Controls that follow the protocolOp (RFC 4511 section 4.1.11) for a
// control with criticality TRUE. This filter implements no control, so any such control makes the
// request unavailable.
//   Control ::= SEQUENCE { controlType LDAPOID, criticality BOOLEAN DEFAULT FALSE,
//                          controlValue OCTET STRING OPTIONAL }
ControlsResult scanControls(const uint8_t* p, size_t len) {
  if (len == 0) {
    return ControlsResult::NoCriticalControl;
  }
  uint8_t tag = 0;
  size_t header = 0;
  size_t content_len = 0;
  if (!readTlv(p, len, tag, header, content_len) || tag != TAG_CONTROLS ||
      header + content_len != len) {
    return ControlsResult::Malformed;
  }
  bool critical = false;
  size_t pos = header;
  while (pos < len) {
    if (!readTlv(p + pos, len - pos, tag, header, content_len) || tag != TAG_SEQUENCE) {
      return ControlsResult::Malformed;
    }
    const uint8_t* control = p + pos + header;
    const size_t control_len = content_len;
    pos += header + content_len;

    size_t cpos = 0;
    if (!readTlv(control, control_len, tag, header, content_len) || tag != TAG_OCTET_STRING) {
      return ControlsResult::Malformed;
    }
    cpos += header + content_len;
    if (cpos < control_len) {
      if (!readTlv(control + cpos, control_len - cpos, tag, header, content_len)) {
        return ControlsResult::Malformed;
      }
      if (tag == TAG_BOOLEAN) {
        if (content_len != 1) {
          return ControlsResult::Malformed;
        }
        critical = critical || control[cpos + header] != 0;
      }
    }
  }
  return critical ? ControlsResult::CriticalControl : ControlsResult::NoCriticalControl;
}

} // namespace

ParseResult parseStartTlsRequest(const uint8_t* data, size_t len, uint32_t max_message_size,
                                 StartTlsRequest& request) {
  if (len < 1) {
    return ParseResult::NeedMoreData;
  }
  if (data[0] != TAG_SEQUENCE) {
    return ParseResult::NotStartTls;
  }

  // LDAPMessage ::= SEQUENCE { messageID, protocolOp, controls OPTIONAL }
  uint64_t message_content_len = 0;
  size_t len_octets = 0;
  switch (readLength(data + 1, len - 1, message_content_len, len_octets)) {
  case LengthResult::Ok:
    break;
  case LengthResult::NeedMoreData:
    return ParseResult::NeedMoreData;
  case LengthResult::Invalid:
    return ParseResult::ProtocolError;
  case LengthResult::TooLarge:
    return ParseResult::TooLarge;
  }
  const size_t header_len = 1 + len_octets;
  if (message_content_len > max_message_size ||
      header_len + message_content_len > max_message_size) {
    return ParseResult::TooLarge;
  }
  const size_t message_len = header_len + static_cast<size_t>(message_content_len);

  // messageID INTEGER, 1 to 4 content bytes. The length itself may use the BER long form.
  size_t pos = header_len;
  if (len < pos + 1) {
    return ParseResult::NeedMoreData;
  }
  if (data[pos] != TAG_INTEGER) {
    return ParseResult::ProtocolError;
  }
  uint64_t id_len = 0;
  size_t id_len_octets = 0;
  switch (readLength(data + pos + 1, len - pos - 1, id_len, id_len_octets)) {
  case LengthResult::Ok:
    break;
  case LengthResult::NeedMoreData:
    return ParseResult::NeedMoreData;
  case LengthResult::Invalid:
  case LengthResult::TooLarge:
    return ParseResult::ProtocolError;
  }
  if (id_len < 1 || id_len > MAX_MESSAGE_ID_CONTENT) {
    return ParseResult::ProtocolError;
  }
  const size_t id_tlv_len = 1 + id_len_octets + static_cast<size_t>(id_len);
  const size_t id_end = pos + id_tlv_len;
  if (id_end > message_len) {
    return ParseResult::ProtocolError;
  }
  if (len < id_end + 1) {
    return ParseResult::NeedMoreData;
  }

  // protocolOp: anything but [APPLICATION 23] is a different LDAP operation and can be decided
  // without waiting for the rest of the message.
  if (data[id_end] != TAG_EXTENDED_REQUEST) {
    return ParseResult::NotStartTls;
  }
  if (len < message_len) {
    return ParseResult::NeedMoreData;
  }

  uint64_t op_content_len = 0;
  size_t op_len_octets = 0;
  if (id_end + 1 >= message_len) {
    return ParseResult::ProtocolError;
  }
  switch (readLength(data + id_end + 1, message_len - id_end - 1, op_content_len, op_len_octets)) {
  case LengthResult::Ok:
    break;
  case LengthResult::NeedMoreData: // The whole message is present, so this is truncated BER.
  case LengthResult::Invalid:
  case LengthResult::TooLarge:
    return ParseResult::ProtocolError;
  }
  const size_t op_start = id_end + 1 + op_len_octets;
  if (op_content_len > message_len - op_start) {
    return ParseResult::ProtocolError;
  }
  const size_t op_end = op_start + static_cast<size_t>(op_content_len);

  // ExtendedRequest ::= [APPLICATION 23] SEQUENCE { requestName [0] LDAPOID, requestValue [1]
  // OPTIONAL }
  if (op_end - op_start < 2) {
    return ParseResult::ProtocolError;
  }
  if (data[op_start] != TAG_REQUEST_NAME) {
    return ParseResult::ProtocolError;
  }
  uint64_t name_len = 0;
  size_t name_len_octets = 0;
  if (readLength(data + op_start + 1, op_end - op_start - 1, name_len, name_len_octets) !=
          LengthResult::Ok ||
      name_len > op_end - op_start - 1 - name_len_octets) {
    return ParseResult::ProtocolError;
  }
  const size_t name_start = op_start + 1 + name_len_octets;
  if (name_len != START_TLS_OID.size() ||
      std::memcmp(data + name_start, START_TLS_OID.data(), START_TLS_OID.size()) != 0) {
    return ParseResult::NotStartTls;
  }

  // Whatever follows the ExtendedRequest can only be the optional controls.
  const ControlsResult controls = scanControls(data + op_end, message_len - op_end);
  if (controls == ControlsResult::Malformed) {
    return ParseResult::ProtocolError;
  }

  request.message_length = message_len;
  request.message_id_tlv.assign(reinterpret_cast<const char*>(data + pos), id_tlv_len);
  return controls == ControlsResult::CriticalControl ? ParseResult::CriticalControl
                                                     : ParseResult::StartTls;
}

namespace {

// Builds the LDAPMessage carrying an ExtendedResponse. All lengths stay under 128 bytes, so they
// are all short form.
std::string buildExtendedResponse(const std::string& message_id_tlv, uint8_t result_code,
                                  bool with_response_name) {
  // resultCode (3) + matchedDN (2) + diagnosticMessage (2) + optional responseName (2 + OID).
  const size_t response_len = 3 + 2 + 2 + (with_response_name ? 2 + START_TLS_OID.size() : 0);
  const size_t message_content_len = message_id_tlv.size() + 2 + response_len;

  std::string out;
  out.reserve(2 + message_content_len);
  out.push_back(static_cast<char>(TAG_SEQUENCE));
  out.push_back(static_cast<char>(message_content_len));
  out.append(message_id_tlv);
  out.push_back(static_cast<char>(TAG_EXTENDED_RESPONSE));
  out.push_back(static_cast<char>(response_len));
  // resultCode: ENUMERATED
  out.push_back(static_cast<char>(TAG_ENUMERATED));
  out.push_back(0x01);
  out.push_back(static_cast<char>(result_code));
  // matchedDN: empty OCTET STRING
  out.push_back(static_cast<char>(TAG_OCTET_STRING));
  out.push_back(0x00);
  // diagnosticMessage: empty OCTET STRING
  out.push_back(static_cast<char>(TAG_OCTET_STRING));
  out.push_back(0x00);
  if (with_response_name) {
    // responseName [10]: the StartTLS OID
    out.push_back(static_cast<char>(TAG_RESPONSE_NAME));
    out.push_back(static_cast<char>(START_TLS_OID.size()));
    out.append(START_TLS_OID.data(), START_TLS_OID.size());
  }
  return out;
}

} // namespace

std::string buildStartTlsResponse(const std::string& message_id_tlv) {
  return buildExtendedResponse(message_id_tlv, RESULT_SUCCESS, true);
}

std::string buildUnavailableCriticalExtensionResponse(const std::string& message_id_tlv) {
  return buildExtendedResponse(message_id_tlv, RESULT_UNAVAILABLE_CRITICAL_EXTENSION, false);
}

} // namespace LdapStartTlsInspector
} // namespace ListenerFilters
} // namespace Extensions
} // namespace Envoy

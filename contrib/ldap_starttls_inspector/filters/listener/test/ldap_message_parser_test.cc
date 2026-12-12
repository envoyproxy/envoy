#include <cstdint>
#include <string>
#include <vector>

#include "contrib/ldap_starttls_inspector/filters/listener/source/ldap_message_parser.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace ListenerFilters {
namespace LdapStartTlsInspector {
namespace {

constexpr uint32_t MaxSize = 512;

// A StartTLS request for messageID 1, built by hand.
std::vector<uint8_t> startTlsRequest() {
  return {
      0x30, 0x1d,       // LDAPMessage SEQUENCE, 29 content bytes
      0x02, 0x01, 0x01, // messageID INTEGER, length 1, value 1
      0x77, 0x18,       // [APPLICATION 23] ExtendedRequest, 24 content bytes
      0x80, 0x16,       // requestName [0], 22 bytes
      '1',  '.',  '3',  '.', '6', '.', '1', '.', '4', '.', '1', '.', // OID text
      '1',  '4',  '6',  '6', '.', '2', '0', '0', '3', '7',
  };
}

ParseResult parse(const std::vector<uint8_t>& bytes, StartTlsRequest& request,
                  uint32_t max = MaxSize) {
  return parseStartTlsRequest(bytes.data(), bytes.size(), max, request);
}

// The request with the given Control SEQUENCE items appended as the [0] controls of the message.
std::vector<uint8_t> withControls(const std::vector<std::vector<uint8_t>>& controls) {
  auto bytes = startTlsRequest();
  std::vector<uint8_t> content;
  for (const auto& control : controls) {
    content.insert(content.end(), control.begin(), control.end());
  }
  bytes.push_back(0xa0);
  bytes.push_back(static_cast<uint8_t>(content.size()));
  bytes.insert(bytes.end(), content.begin(), content.end());
  bytes[1] = static_cast<uint8_t>(bytes.size() - 2);
  return bytes;
}

// Control { controlType "1.2.3", criticality, controlValue }.
const std::vector<uint8_t> NonCriticalControl = {0x30, 0x0a, 0x04, 0x05, '1',  '.',
                                                 '2',  '.',  '3',  0x01, 0x01, 0x00};
const std::vector<uint8_t> CriticalControl = {0x30, 0x0a, 0x04, 0x05, '1',  '.',
                                              '2',  '.',  '3',  0x01, 0x01, 0xff};
// criticality omitted, so FALSE by default.
const std::vector<uint8_t> DefaultCriticalityControl = {0x30, 0x07, 0x04, 0x05, '1',
                                                        '.',  '2',  '.',  '3'};

TEST(LdapMessageParserTest, ValidStartTls) {
  StartTlsRequest request;
  EXPECT_EQ(ParseResult::StartTls, parse(startTlsRequest(), request));
  EXPECT_EQ(31, request.message_length);
  EXPECT_EQ(std::string("\x02\x01\x01", 3), request.message_id_tlv);
}

TEST(LdapMessageParserTest, MultiByteMessageId) {
  auto bytes = startTlsRequest();
  // messageID 0x0102: INTEGER of length 2.
  bytes[1] = 0x1e;
  bytes[3] = 0x02;
  bytes.insert(bytes.begin() + 5, 0x02);
  bytes[4] = 0x01;
  StartTlsRequest request;
  EXPECT_EQ(ParseResult::StartTls, parse(bytes, request));
  EXPECT_EQ(std::string("\x02\x02\x01\x02", 4), request.message_id_tlv);
}

TEST(LdapMessageParserTest, ExtraMessageContentAfterRequestIsIgnored) {
  // Trailing [0] controls after the ExtendedRequest are allowed by RFC 4511.
  auto bytes = startTlsRequest();
  bytes[1] = 0x1f;
  bytes.push_back(0xa0);
  bytes.push_back(0x00);
  StartTlsRequest request;
  EXPECT_EQ(ParseResult::StartTls, parse(bytes, request));
  EXPECT_EQ(33, request.message_length);
}

TEST(LdapMessageParserTest, NonCriticalControlsAreIgnored) {
  StartTlsRequest request;
  EXPECT_EQ(ParseResult::StartTls, parse(withControls({NonCriticalControl}), request));
  EXPECT_EQ(ParseResult::StartTls, parse(withControls({DefaultCriticalityControl}), request));
  EXPECT_EQ(ParseResult::StartTls,
            parse(withControls({DefaultCriticalityControl, NonCriticalControl}), request));
}

TEST(LdapMessageParserTest, CriticalControl) {
  StartTlsRequest request;
  auto bytes = withControls({CriticalControl});
  EXPECT_EQ(ParseResult::CriticalControl, parse(bytes, request));
  EXPECT_EQ(bytes.size(), request.message_length);
  EXPECT_EQ(std::string("\x02\x01\x01", 3), request.message_id_tlv);
  // A critical control anywhere in the list counts.
  EXPECT_EQ(ParseResult::CriticalControl,
            parse(withControls({NonCriticalControl, CriticalControl}), request));
}

TEST(LdapMessageParserTest, CriticalControlWithValue) {
  StartTlsRequest request;
  // criticality TRUE followed by a controlValue.
  const std::vector<uint8_t> control = {0x30, 0x0c, 0x04, 0x05, '1',  '.',  '2',
                                        '.',  '3',  0x01, 0x01, 0xff, 0x04, 0x00};
  EXPECT_EQ(ParseResult::CriticalControl, parse(withControls({control}), request));
}

TEST(LdapMessageParserTest, ControlsMalformed) {
  StartTlsRequest request;
  // Not a [0] tag after the ExtendedRequest.
  auto bytes = startTlsRequest();
  bytes[1] = 0x1f;
  bytes.push_back(0xa1);
  bytes.push_back(0x00);
  EXPECT_EQ(ParseResult::ProtocolError, parse(bytes, request));
  // Controls length doesn't match what is left of the message.
  bytes = withControls({NonCriticalControl});
  bytes[bytes.size() - NonCriticalControl.size() - 1] += 1;
  EXPECT_EQ(ParseResult::ProtocolError, parse(bytes, request));
  // A control that is not a SEQUENCE.
  EXPECT_EQ(ParseResult::ProtocolError, parse(withControls({{0x04, 0x00}}), request));
  // controlType missing.
  EXPECT_EQ(ParseResult::ProtocolError, parse(withControls({{0x30, 0x00}}), request));
  // criticality that is not one byte.
  EXPECT_EQ(ParseResult::ProtocolError, parse(withControls({{0x30, 0x0b, 0x04, 0x05, '1', '.', '2',
                                                             '.', '3', 0x01, 0x02, 0xff, 0xff}}),
                                              request));
}

TEST(LdapMessageParserTest, LongFormMessageIdLength) {
  // 02 81 01 01 is a long form encoding of messageID 1.
  auto bytes = startTlsRequest();
  bytes[1] = 0x1e;
  bytes.insert(bytes.begin() + 3, 0x81);
  StartTlsRequest request;
  EXPECT_EQ(ParseResult::StartTls, parse(bytes, request));
  EXPECT_EQ(32, request.message_length);
  EXPECT_EQ(std::string("\x02\x81\x01\x01", 4), request.message_id_tlv);
  // Every truncation still waits for more data.
  for (size_t len = 0; len < bytes.size(); len++) {
    EXPECT_EQ(ParseResult::NeedMoreData, parseStartTlsRequest(bytes.data(), len, MaxSize, request))
        << "len=" << len;
  }
  // More than four content bytes is still not a messageID.
  bytes = startTlsRequest();
  bytes.insert(bytes.begin() + 3, 0x81);
  bytes[4] = 0x05;
  EXPECT_EQ(ParseResult::ProtocolError, parse(bytes, request));
}

TEST(LdapMessageParserTest, LongFormRequestNameLength) {
  // 80 81 16 is a long form encoding of a 22 byte requestName.
  auto bytes = startTlsRequest();
  bytes[1] = 0x1e;
  bytes[6] = 0x19;
  bytes.insert(bytes.begin() + 8, 0x81);
  StartTlsRequest request;
  EXPECT_EQ(ParseResult::StartTls, parse(bytes, request));
  EXPECT_EQ(32, request.message_length);
  // A long form length of a different size is another operation.
  bytes[9] = 0x15;
  bytes[6] = 0x18;
  bytes.pop_back();
  bytes[1] = 0x1d;
  EXPECT_EQ(ParseResult::NotStartTls, parse(bytes, request));
  // A long form length that runs past the operation.
  bytes = startTlsRequest();
  bytes[1] = 0x1e;
  bytes[6] = 0x19;
  bytes.insert(bytes.begin() + 8, 0x81);
  bytes[9] = 0x17;
  EXPECT_EQ(ParseResult::ProtocolError, parse(bytes, request));
}

TEST(LdapMessageParserTest, EveryTruncationNeedsMoreData) {
  const auto full = startTlsRequest();
  for (size_t len = 0; len < full.size(); len++) {
    StartTlsRequest request;
    EXPECT_EQ(ParseResult::NeedMoreData, parseStartTlsRequest(full.data(), len, MaxSize, request))
        << "len=" << len;
  }
}

TEST(LdapMessageParserTest, TrailingBytesAfterMessageAreNotConsumed) {
  auto bytes = startTlsRequest();
  bytes.push_back(0x16); // First byte of a TLS record.
  StartTlsRequest request;
  EXPECT_EQ(ParseResult::StartTls, parse(bytes, request));
  EXPECT_EQ(31, request.message_length);
}

TEST(LdapMessageParserTest, LongFormLengthOnOuterSequence) {
  // 0x81 0x1d: long form encoding of 29 in one octet. Legal BER, 1 byte longer.
  std::vector<uint8_t> bytes = {0x30, 0x81, 0x1d};
  const auto full = startTlsRequest();
  bytes.insert(bytes.end(), full.begin() + 2, full.end());
  StartTlsRequest request;
  EXPECT_EQ(ParseResult::StartTls, parse(bytes, request));
  EXPECT_EQ(32, request.message_length);

  // Long form with two octets, 0x00 0x1d.
  bytes = {0x30, 0x82, 0x00, 0x1d};
  bytes.insert(bytes.end(), full.begin() + 2, full.end());
  EXPECT_EQ(ParseResult::StartTls, parse(bytes, request));
  EXPECT_EQ(33, request.message_length);
}

TEST(LdapMessageParserTest, LongFormLengthTruncated) {
  StartTlsRequest request;
  EXPECT_EQ(ParseResult::NeedMoreData, parse({0x30, 0x82, 0x00}, request));
  EXPECT_EQ(ParseResult::NeedMoreData, parse({0x30, 0x84}, request));
}

TEST(LdapMessageParserTest, IndefiniteLengthIsError) {
  StartTlsRequest request;
  EXPECT_EQ(ParseResult::ProtocolError, parse({0x30, 0x80, 0x02, 0x01, 0x01}, request));
}

TEST(LdapMessageParserTest, ReservedLengthIsError) {
  StartTlsRequest request;
  EXPECT_EQ(ParseResult::ProtocolError, parse({0x30, 0xff, 0x02}, request));
}

TEST(LdapMessageParserTest, OversizedLength) {
  StartTlsRequest request;
  // Short form can't exceed 127, so use a small limit.
  EXPECT_EQ(ParseResult::TooLarge, parse({0x30, 0x7f}, request, 32));
  // 0x84 0x7f 0xff 0xff 0xff: about 2 GiB.
  EXPECT_EQ(ParseResult::TooLarge, parse({0x30, 0x84, 0x7f, 0xff, 0xff, 0xff}, request));
  // More length octets than we ever accept.
  EXPECT_EQ(ParseResult::TooLarge, parse({0x30, 0x85, 0x01, 0x00, 0x00, 0x00, 0x00}, request));
  // The header counts towards the limit: 31 bytes in total do not fit in 30.
  EXPECT_EQ(ParseResult::TooLarge, parse(startTlsRequest(), request, 30));
  EXPECT_EQ(ParseResult::StartTls, parse(startTlsRequest(), request, 31));
}

TEST(LdapMessageParserTest, MessageIdMalformed) {
  StartTlsRequest request;
  // Not an INTEGER.
  EXPECT_EQ(ParseResult::ProtocolError, parse({0x30, 0x05, 0x04, 0x01, 0x01, 0x77, 0x00}, request));
  // Zero length INTEGER.
  EXPECT_EQ(ParseResult::ProtocolError, parse({0x30, 0x04, 0x02, 0x00, 0x77, 0x00}, request));
  // INTEGER of 5 bytes, more than a messageID can be.
  EXPECT_EQ(ParseResult::ProtocolError,
            parse({0x30, 0x09, 0x02, 0x05, 0x01, 0x00, 0x00, 0x00, 0x00, 0x77, 0x00}, request));
  // INTEGER runs past the end of the SEQUENCE.
  EXPECT_EQ(ParseResult::ProtocolError, parse({0x30, 0x03, 0x02, 0x04, 0x01, 0x77}, request));
}

TEST(LdapMessageParserTest, NotStartTlsOperations) {
  StartTlsRequest request;
  // BindRequest, [APPLICATION 0], decided without waiting for the rest of the message.
  EXPECT_EQ(ParseResult::NotStartTls, parse({0x30, 0x0c, 0x02, 0x01, 0x01, 0x60}, request));
  // A different extended operation (WhoAmI, 1.3.6.1.4.1.4203.1.11.3).
  std::vector<uint8_t> whoami = {0x30, 0x1c, 0x02, 0x01, 0x02, 0x77, 0x17, 0x80, 0x15};
  for (char c : std::string("1.3.6.1.4.1.4203.1.11.3")) {
    whoami.push_back(c);
  }
  whoami[1] = static_cast<uint8_t>(whoami.size() - 2);
  whoami[6] = static_cast<uint8_t>(whoami.size() - 7);
  whoami[8] = static_cast<uint8_t>(whoami.size() - 9);
  EXPECT_EQ(ParseResult::NotStartTls, parse(whoami, request));
}

TEST(LdapMessageParserTest, NotLdap) {
  StartTlsRequest request;
  // TLS ClientHello record header.
  EXPECT_EQ(ParseResult::NotStartTls, parse({0x16, 0x03, 0x01, 0x02, 0x00}, request));
  // HTTP.
  EXPECT_EQ(ParseResult::NotStartTls, parse({'G', 'E', 'T', ' ', '/'}, request));
}

TEST(LdapMessageParserTest, ExtendedRequestMalformed) {
  StartTlsRequest request;
  // Operation length runs past the message.
  EXPECT_EQ(ParseResult::ProtocolError, parse({0x30, 0x05, 0x02, 0x01, 0x01, 0x77, 0x40}, request));
  // Operation length field is cut off by the end of the message.
  EXPECT_EQ(ParseResult::ProtocolError, parse({0x30, 0x04, 0x02, 0x01, 0x01, 0x77}, request));
  // requestName has the wrong tag.
  auto bytes = startTlsRequest();
  bytes[7] = 0x04;
  EXPECT_EQ(ParseResult::ProtocolError, parse(bytes, request));
  // requestName length runs past the operation.
  bytes = startTlsRequest();
  bytes[8] = 0x17;
  EXPECT_EQ(ParseResult::ProtocolError, parse(bytes, request));
  // Empty ExtendedRequest.
  EXPECT_EQ(ParseResult::ProtocolError, parse({0x30, 0x05, 0x02, 0x01, 0x01, 0x77, 0x00}, request));
}

TEST(LdapMessageParserTest, OidMustMatchExactly) {
  StartTlsRequest request;
  auto bytes = startTlsRequest();
  bytes.back() = '8';
  EXPECT_EQ(ParseResult::NotStartTls, parse(bytes, request));
}

TEST(LdapMessageParserTest, BuildResponse) {
  const std::string expected("\x30\x24"     // LDAPMessage SEQUENCE, 36 content bytes
                             "\x02\x01\x01" // messageID 1, echoed
                             "\x78\x1f"     // [APPLICATION 24] ExtendedResponse, 31 bytes
                             "\x0a\x01\x00" // resultCode ENUMERATED success(0)
                             "\x04\x00"     // matchedDN ""
                             "\x04\x00"     // diagnosticMessage ""
                             "\x8a\x16"     // responseName [10], 22 bytes
                             "1.3.6.1.4.1.1466.20037",
                             38);
  EXPECT_EQ(expected, buildStartTlsResponse(std::string("\x02\x01\x01", 3)));
}

TEST(LdapMessageParserTest, BuildResponseEchoesMultiByteMessageId) {
  const std::string response = buildStartTlsResponse(std::string("\x02\x02\x01\x02", 4));
  EXPECT_EQ(39, response.size());
  EXPECT_EQ(0x25, static_cast<uint8_t>(response[1]));
  EXPECT_EQ(std::string("\x02\x02\x01\x02", 4), response.substr(2, 4));
}

TEST(LdapMessageParserTest, BuildUnavailableCriticalExtensionResponse) {
  const std::string expected(
      "\x30\x0c"     // LDAPMessage SEQUENCE, 12 content bytes
      "\x02\x01\x01" // messageID 1, echoed
      "\x78\x07"     // [APPLICATION 24] ExtendedResponse, 7 bytes
      "\x0a\x01\x0c" // resultCode ENUMERATED unavailableCriticalExtension(12)
      "\x04\x00"     // matchedDN ""
      "\x04\x00",    // diagnosticMessage ""
      14);
  EXPECT_EQ(expected, buildUnavailableCriticalExtensionResponse(std::string("\x02\x01\x01", 3)));
}

} // namespace
} // namespace LdapStartTlsInspector
} // namespace ListenerFilters
} // namespace Extensions
} // namespace Envoy

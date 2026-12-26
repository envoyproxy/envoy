#include "source/common/tls/utility.h"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <cstdint>
#include <vector>

#include "source/common/common/assert.h"
#include "source/common/common/byte_order.h"
#include "source/common/common/empty_string.h"
#include "source/common/common/fmt.h"
#include "source/common/common/hex.h"
#include "source/common/common/safe_memcpy.h"
#include "source/common/crypto/utility.h"
#include "source/common/network/address_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/common/ssl/ssl.h"

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "openssl/err.h"
#include "openssl/evp.h"
#include "openssl/pem.h"
#include "openssl/tls1.h"
#include "openssl/x509v3.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

SINGLETON_MANAGER_REGISTRATION(crl_cache);
SINGLETON_MANAGER_REGISTRATION(ca_cert_cache);
SINGLETON_MANAGER_REGISTRATION(cert_chain_cache);
SINGLETON_MANAGER_REGISTRATION(private_key_cache);

static constexpr int MAX_OID_LENGTH = 256;

static constexpr absl::string_view SSL_ERROR_UNKNOWN_ERROR_MESSAGE = "UNKNOWN_ERROR";

Envoy::Ssl::CertificateDetailsPtr Utility::certificateDetails(X509* cert, const std::string& path,
                                                              TimeSource& time_source) {
  Envoy::Ssl::CertificateDetailsPtr certificate_details =
      std::make_unique<envoy::admin::v3::CertificateDetails>();
  certificate_details->set_path(path);
  certificate_details->set_serial_number(Utility::getSerialNumberFromCertificate(*cert));
  const auto days_until_expiry = Utility::getDaysUntilExpiration(cert, time_source).value_or(0);
  certificate_details->set_days_until_expiration(days_until_expiry);

  Protobuf::Timestamp* valid_from = certificate_details->mutable_valid_from();
  TimestampUtil::systemClockToTimestamp(Utility::getValidFrom(*cert), *valid_from);
  Protobuf::Timestamp* expiration_time = certificate_details->mutable_expiration_time();
  TimestampUtil::systemClockToTimestamp(Utility::getExpirationTime(*cert), *expiration_time);

  for (auto& dns_san : Utility::getSubjectAltNames(*cert, GEN_DNS)) {
    envoy::admin::v3::SubjectAlternateName& subject_alt_name =
        *certificate_details->add_subject_alt_names();
    subject_alt_name.set_dns(dns_san);
  }
  for (auto& uri_san : Utility::getSubjectAltNames(*cert, GEN_URI)) {
    envoy::admin::v3::SubjectAlternateName& subject_alt_name =
        *certificate_details->add_subject_alt_names();
    subject_alt_name.set_uri(uri_san);
  }
  for (auto& ip_san : Utility::getSubjectAltNames(*cert, GEN_IPADD)) {
    envoy::admin::v3::SubjectAlternateName& subject_alt_name =
        *certificate_details->add_subject_alt_names();
    subject_alt_name.set_ip_address(ip_san);
  }
  return certificate_details;
}

bool Utility::labelWildcardMatch(absl::string_view dns_label, absl::string_view pattern) {
  constexpr char glob = '*';
  // Check the special case of a single * pattern, as it's common.
  if (pattern.size() == 1 && pattern[0] == glob) {
    return true;
  }
  // Only valid if wildcard character appear once.
  if (std::count(pattern.begin(), pattern.end(), glob) == 1) {
    std::vector<absl::string_view> split_pattern = absl::StrSplit(pattern, glob);
    return (pattern.size() <= dns_label.size() + 1) &&
           absl::StartsWith(dns_label, split_pattern[0]) &&
           absl::EndsWith(dns_label, split_pattern[1]);
  }
  return false;
}

bool Utility::dnsNameMatch(absl::string_view dns_name, absl::string_view pattern) {
  // A-label ACE prefix https://www.rfc-editor.org/rfc/rfc5890#section-2.3.2.5.
  constexpr absl::string_view ACE_prefix = "xn--";
  const std::string lower_case_dns_name = absl::AsciiStrToLower(dns_name);
  const std::string lower_case_pattern = absl::AsciiStrToLower(pattern);
  if (lower_case_dns_name == lower_case_pattern) {
    return true;
  }

  std::vector<absl::string_view> split_pattern =
      absl::StrSplit(lower_case_pattern, absl::MaxSplits('.', 1));
  std::vector<absl::string_view> split_dns_name =
      absl::StrSplit(lower_case_dns_name, absl::MaxSplits('.', 1));

  // dns name and pattern should contain more than 1 label to match.
  if (split_pattern.size() < 2 || split_dns_name.size() < 2) {
    return false;
  }
  // Only the left-most label in the pattern contains wildcard '*' and is not an A-label.
  if ((split_pattern[0].find('*') != absl::string_view::npos) &&
      (split_pattern[1].find('*') == absl::string_view::npos) &&
      (!absl::StartsWith(split_pattern[0], ACE_prefix))) {
    return (split_dns_name[1] == split_pattern[1]) &&
           labelWildcardMatch(split_dns_name[0], split_pattern[0]);
  }

  return false;
}

namespace {

constexpr size_t MAX_DNS_HOSTNAME_LENGTH = 253;
constexpr size_t MAX_DNS_LABEL_LENGTH = 63;

absl::string_view stripOptionalTrailingDot(absl::string_view hostname) {
  if (!hostname.empty() && hostname.back() == '.') {
    hostname.remove_suffix(1);
  }
  return hostname;
}

} // namespace

bool Utility::isValidDnsHostname(absl::string_view hostname) {
  hostname = stripOptionalTrailingDot(hostname);
  if (hostname.empty() || hostname.size() > MAX_DNS_HOSTNAME_LENGTH) {
    return false;
  }

  size_t label_start = 0;
  bool label_all_digits = true;
  for (size_t i = 0; i <= hostname.size(); ++i) {
    const bool at_end = (i == hostname.size());
    if (at_end || hostname[i] == '.') {
      const size_t label_len = i - label_start;
      if (label_len == 0 || label_len > MAX_DNS_LABEL_LENGTH) {
        return false;
      }
      const absl::string_view label = hostname.substr(label_start, label_len);
      if (!absl::ascii_isalnum(static_cast<unsigned char>(label.front())) ||
          !absl::ascii_isalnum(static_cast<unsigned char>(label.back()))) {
        return false;
      }
      if (!at_end) {
        label_all_digits = true;
      }
      label_start = i + 1;
    } else {
      const auto c = static_cast<unsigned char>(hostname[i]);
      if (!absl::ascii_isalnum(c) && c != '-') {
        return false;
      }
      if (label_all_digits && !absl::ascii_isdigit(c)) {
        label_all_digits = false;
      }
    }
  }

  // Per RFC 3696 section 2 and RFC 6066 section 3, reject IP literals: IPv6 addresses are already
  // rejected by the character set check above; dotted-quad IPv4 and numeric literals always end
  // with an all-digit label.
  return !label_all_digits;
}

std::optional<std::string> Utility::normalizeDnsHostname(absl::string_view hostname) {
  if (!isValidDnsHostname(hostname)) {
    return std::nullopt;
  }
  return absl::AsciiStrToLower(stripOptionalTrailingDot(hostname));
}

namespace {

enum class CertName { Issuer, Subject };

/**
 * Retrieves a name from a certificate and formats it as an RFC 2253 name.
 * @param cert the certificate.
 * @param desired_name the desired name (Issuer or Subject) to retrieve from the certificate.
 * @return std::string returns the desired name formatted as an RFC 2253 name.
 */
std::string getRFC2253NameFromCertificate(X509& cert, CertName desired_name) {
  bssl::UniquePtr<BIO> buf(BIO_new(BIO_s_mem()));
  RELEASE_ASSERT(buf != nullptr, "");

  const X509_NAME* name = nullptr;
  switch (desired_name) {
  case CertName::Issuer:
    name = X509_get_issuer_name(&cert);
    break;
  case CertName::Subject:
    name = X509_get_subject_name(&cert);
    break;
  }

  // flags=XN_FLAG_RFC2253 is the documented parameter for single-line output in RFC 2253 format.
  // Example from the RFC:
  //   * Single value per Relative Distinguished Name (RDN): CN=Steve Kille,O=Isode Limited,C=GB
  //   * Multivalue output in first RDN: OU=Sales+CN=J. Smith,O=Widget Inc.,C=US
  //   * Quoted comma in Organization: CN=L. Eagle,O=Sue\, Grabbit and Runn,C=GB
  X509_NAME_print_ex(buf.get(), name, 0 /* indent */, XN_FLAG_RFC2253);

  const uint8_t* data;
  size_t data_len;
  int rc = BIO_mem_contents(buf.get(), &data, &data_len);
  ASSERT(rc == 1);
  return {reinterpret_cast<const char*>(data), data_len};
}

/**
 * Parse well-known attribute values from a X509 distinguished name in certificate
 * @param cert the certificate.
 * @param desired_name the desired name (Issuer or Subject) to parse from the certificate.
 * @return Envoy::Ssl::ParsedX509NamePtr returns the struct contains the parsed values.
 */
Envoy::Ssl::ParsedX509NamePtr parseX509NameFromCertificate(X509& cert, CertName desired_name) {
  const X509_NAME* name = nullptr;
  switch (desired_name) {
  case CertName::Issuer:
    name = X509_get_issuer_name(&cert);
    break;
  case CertName::Subject:
    name = X509_get_subject_name(&cert);
    break;
  }

  auto parsed = std::make_unique<Envoy::Ssl::ParsedX509Name>();
  int cnt = X509_NAME_entry_count(name);
  for (int i = 0; i < cnt; i++) {
    const X509_NAME_ENTRY* ent = X509_NAME_get_entry(name, i);

    const ASN1_OBJECT* fn = X509_NAME_ENTRY_get_object(ent);
    int fn_nid = OBJ_obj2nid(fn);
    if (fn_nid != NID_commonName && fn_nid != NID_organizationName) {
      continue;
    }

    const ASN1_STRING* val = X509_NAME_ENTRY_get_data(ent);
    unsigned char* text = nullptr;
    int len = ASN1_STRING_to_UTF8(&text, val);
    // Len < 0 means we could not encode as UTF-8, just ignore it
    // len = 0 is empty string already, also ignore it
    if (len > 0) {
      auto str = std::string(reinterpret_cast<const char*>(text), len);
      switch (fn_nid) {
      case NID_commonName:
        parsed->commonName_ = std::move(str);
        break;
      case NID_organizationName:
        parsed->organizationName_.push_back(std::move(str));
        break;
      }
    }
    OPENSSL_free(text);
  }
  return parsed;
}

} // namespace

const ASN1_TIME& epochASN1Time() {
  static ASN1_TIME* e = []() -> ASN1_TIME* {
    ASN1_TIME* epoch = ASN1_TIME_new();
    const time_t epoch_time = 0;
    RELEASE_ASSERT(ASN1_TIME_set(epoch, epoch_time) != nullptr, "");
    return epoch;
  }();
  return *e;
}

inline bssl::UniquePtr<ASN1_TIME> currentASN1Time(TimeSource& time_source) {
  bssl::UniquePtr<ASN1_TIME> current_asn_time(ASN1_TIME_new());
  const time_t current_time = std::chrono::system_clock::to_time_t(time_source.systemTime());
  RELEASE_ASSERT(ASN1_TIME_set(current_asn_time.get(), current_time) != nullptr, "");
  return current_asn_time;
}

std::string Utility::getSerialNumberFromCertificate(X509& cert) {
  ASN1_INTEGER* serial_number = X509_get_serialNumber(&cert);
  bssl::UniquePtr<BIGNUM> num_bn{BN_new()};
  ASN1_INTEGER_to_BN(serial_number, num_bn.get());
  char* char_serial_number = BN_bn2hex(num_bn.get());
  if (char_serial_number != nullptr) {
    std::string serial_number(char_serial_number);
    OPENSSL_free(char_serial_number);
    return serial_number;
  }
  return "";
}

std::string Utility::getSha256DigestFromCertificate(X509& cert) {
  std::vector<uint8_t> computed_hash(SHA256_DIGEST_LENGTH);
  unsigned int n;
  X509_digest(&cert, EVP_sha256(), computed_hash.data(), &n);
  RELEASE_ASSERT(n == computed_hash.size(), "");
  return Hex::encode(computed_hash);
}

std::string Utility::getSha1DigestFromCertificate(X509& cert) {
  std::vector<uint8_t> computed_hash(SHA_DIGEST_LENGTH);
  unsigned int n;
  X509_digest(&cert, EVP_sha1(), computed_hash.data(), &n);
  RELEASE_ASSERT(n == computed_hash.size(), "");
  return Hex::encode(computed_hash);
}

std::string Utility::generateCertificateHash(absl::string_view data) {
  return Hex::encode(Envoy::Common::Crypto::UtilitySingleton::get().getSha256Digest(data))
      .substr(0, 8);
}

std::vector<std::string> Utility::getSubjectAltNames(X509& cert, int type) {
  std::vector<std::string> subject_alt_names;
  bssl::UniquePtr<GENERAL_NAMES> san_names(
      static_cast<GENERAL_NAMES*>(X509_get_ext_d2i(&cert, NID_subject_alt_name, nullptr, nullptr)));
  if (san_names == nullptr) {
    return subject_alt_names;
  }
  for (const GENERAL_NAME* san : san_names.get()) {
    if (san->type == type) {
      subject_alt_names.push_back(generalNameAsString(san));
    }
  }
  return subject_alt_names;
}

std::string Utility::generalNameAsString(const GENERAL_NAME* general_name) {
  std::string san;
  const ASN1_STRING* str = nullptr;
  switch (general_name->type) {
  case GEN_DNS:
    str = general_name->d.dNSName;
    san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(str)), ASN1_STRING_length(str));
    break;
  case GEN_URI:
    str = general_name->d.uniformResourceIdentifier;
    san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(str)), ASN1_STRING_length(str));
    break;
  case GEN_EMAIL:
    str = general_name->d.rfc822Name;
    san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(str)), ASN1_STRING_length(str));
    break;
  case GEN_IPADD: {
    if (ASN1_STRING_length(general_name->d.ip) == 4) {
      sockaddr_in sin;
      memset(&sin, 0, sizeof(sin));
      sin.sin_port = 0;
      sin.sin_family = AF_INET;
      safeMemcpyUnsafeSrc(&sin.sin_addr, ASN1_STRING_get0_data(general_name->d.ip));
      san = Network::Address::Ipv4Instance::sockaddrToString(sin);
    } else if (ASN1_STRING_length(general_name->d.ip) == 16) {
      sockaddr_in6 sin6;
      memset(&sin6, 0, sizeof(sin6));
      sin6.sin6_port = 0;
      sin6.sin6_family = AF_INET6;
      safeMemcpyUnsafeSrc(&sin6.sin6_addr, ASN1_STRING_get0_data(general_name->d.ip));
      san = Network::Address::Ipv6Instance::sockaddrToString(sin6);
    }
    break;
  }
  case GEN_OTHERNAME: {
    const ASN1_TYPE* value = general_name->d.otherName->value;
    if (value == nullptr) {
      break;
    }
    switch (value->type) {
    case V_ASN1_NULL:
      break;
    case V_ASN1_BOOLEAN:
      san = value->value.boolean ? "true" : "false";
      break;
    case V_ASN1_ENUMERATED:
    case V_ASN1_INTEGER: {
      bssl::UniquePtr<BIGNUM> san_bn{BN_new()};
      value->type == V_ASN1_ENUMERATED
          ? ASN1_ENUMERATED_to_BN(value->value.enumerated, san_bn.get())
          : ASN1_INTEGER_to_BN(value->value.integer, san_bn.get());
      char* san_char = BN_bn2dec(san_bn.get());
      if (san_char != nullptr) {
        san.assign(san_char);
        OPENSSL_free(san_char);
      }
      break;
    }
    case V_ASN1_OBJECT: {
      char tmp_obj[MAX_OID_LENGTH];
      int obj_len = OBJ_obj2txt(tmp_obj, MAX_OID_LENGTH, value->value.object, 1);
      if (obj_len > MAX_OID_LENGTH || obj_len < 0) {
        break;
      }
      san.assign(tmp_obj);
      break;
    }
    case V_ASN1_BIT_STRING: {
      const ASN1_BIT_STRING* tmp_str = value->value.bit_string;
      san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(tmp_str)),
                 ASN1_STRING_length(tmp_str));
      break;
    }
    case V_ASN1_OCTET_STRING: {
      const ASN1_OCTET_STRING* tmp_str = value->value.octet_string;
      san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(tmp_str)),
                 ASN1_STRING_length(tmp_str));
      break;
    }
    case V_ASN1_PRINTABLESTRING: {
      const ASN1_PRINTABLESTRING* tmp_str = value->value.printablestring;
      san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(tmp_str)),
                 ASN1_STRING_length(tmp_str));
      break;
    }
    case V_ASN1_T61STRING: {
      const ASN1_T61STRING* tmp_str = value->value.t61string;
      san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(tmp_str)),
                 ASN1_STRING_length(tmp_str));
      break;
    }
    case V_ASN1_IA5STRING: {
      const ASN1_IA5STRING* tmp_str = value->value.ia5string;
      san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(tmp_str)),
                 ASN1_STRING_length(tmp_str));
      break;
    }
    case V_ASN1_GENERALSTRING: {
      const ASN1_GENERALSTRING* tmp_str = value->value.generalstring;
      san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(tmp_str)),
                 ASN1_STRING_length(tmp_str));
      break;
    }
    case V_ASN1_BMPSTRING: {
      // `ASN1_BMPSTRING` is encoded using `UTF-16`, which needs conversion to UTF-8.
      unsigned char* tmp = nullptr;
      int length = ASN1_STRING_to_UTF8(&tmp, value->value.bmpstring);
      if (length < 0) {
        break;
      }
      san.assign(reinterpret_cast<const char*>(tmp), length);
      OPENSSL_free(tmp);
      break;
    }
    case V_ASN1_UNIVERSALSTRING: {
      // `ASN1_UNIVERSALSTRING` is encoded using `UCS-4`, which needs conversion to UTF-8.
      unsigned char* tmp = nullptr;
      int length = ASN1_STRING_to_UTF8(&tmp, value->value.universalstring);
      if (length < 0) {
        break;
      }
      san.assign(reinterpret_cast<const char*>(tmp), length);
      OPENSSL_free(tmp);
      break;
    }
    case V_ASN1_UTCTIME: {
      const ASN1_UTCTIME* tmp_str = value->value.utctime;
      san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(tmp_str)),
                 ASN1_STRING_length(tmp_str));
      break;
    }
    case V_ASN1_GENERALIZEDTIME: {
      const ASN1_GENERALIZEDTIME* tmp_str = value->value.generalizedtime;
      san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(tmp_str)),
                 ASN1_STRING_length(tmp_str));
      break;
    }
    case V_ASN1_VISIBLESTRING: {
      const ASN1_VISIBLESTRING* tmp_str = value->value.visiblestring;
      san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(tmp_str)),
                 ASN1_STRING_length(tmp_str));
      break;
    }
    case V_ASN1_UTF8STRING: {
      const ASN1_UTF8STRING* tmp_str = value->value.utf8string;
      san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(tmp_str)),
                 ASN1_STRING_length(tmp_str));
      break;
    }
    case V_ASN1_SET: {
      const ASN1_STRING* tmp_str = value->value.set;
      san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(tmp_str)),
                 ASN1_STRING_length(tmp_str));
      break;
    }
    case V_ASN1_SEQUENCE: {
      const ASN1_STRING* tmp_str = value->value.sequence;
      san.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(tmp_str)),
                 ASN1_STRING_length(tmp_str));
      break;
    }
    default:
      break;
    }
  }
  }
  return san;
}

std::string Utility::getIssuerFromCertificate(X509& cert) {
  return getRFC2253NameFromCertificate(cert, CertName::Issuer);
}

std::string Utility::getSubjectFromCertificate(X509& cert) {
  return getRFC2253NameFromCertificate(cert, CertName::Subject);
}

Envoy::Ssl::ParsedX509NamePtr Utility::parseIssuerFromCertificate(X509& cert) {
  return parseX509NameFromCertificate(cert, CertName::Issuer);
}

Envoy::Ssl::ParsedX509NamePtr Utility::parseSubjectFromCertificate(X509& cert) {
  return parseX509NameFromCertificate(cert, CertName::Subject);
}

std::chrono::seconds Utility::getExpirationUnixTime(const X509* cert) {
  if (cert == nullptr) {
    return std::chrono::seconds::max();
  }
  // Obtain the expiration time as system time
  SystemTime expiration_time = Utility::getExpirationTime(*cert);

  // Convert the time to duration since epoch
  return std::chrono::duration_cast<std::chrono::seconds>(expiration_time.time_since_epoch());
}

std::optional<uint32_t> Utility::getDaysUntilExpiration(const X509* cert, TimeSource& time_source) {
  if (cert == nullptr) {
    return std::make_optional(std::numeric_limits<uint32_t>::max());
  }
  int days, seconds;
  if (ASN1_TIME_diff(&days, &seconds, currentASN1Time(time_source).get(),
                     X509_get0_notAfter(cert))) {
    if (days >= 0 && seconds >= 0) {
      return std::make_optional(days);
    }
  }
  return std::nullopt;
}

std::vector<std::string> Utility::getCertificateExtensionOids(X509& cert) {
  std::vector<std::string> extension_oids;

  int count = X509_get_ext_count(&cert);
  for (int pos = 0; pos < count; pos++) {
    const X509_EXTENSION* extension = X509_get_ext(&cert, pos);
    RELEASE_ASSERT(extension != nullptr, "");

    char oid[MAX_OID_LENGTH];
    int obj_len = OBJ_obj2txt(oid, MAX_OID_LENGTH, X509_EXTENSION_get_object(extension),
                              1 /* always_return_oid */);
    if (obj_len > 0 && obj_len < MAX_OID_LENGTH) {
      extension_oids.push_back(oid);
    }
  }
  return extension_oids;
}

absl::string_view Utility::getCertificateExtensionValue(X509& cert,
                                                        absl::string_view extension_name) {
  bssl::UniquePtr<ASN1_OBJECT> oid(
      OBJ_txt2obj(std::string(extension_name).c_str(), 1 /* don't search names */));
  if (oid == nullptr) {
    return {};
  }

  int pos = X509_get_ext_by_OBJ(&cert, oid.get(), -1);
  if (pos < 0) {
    return {};
  }

  const X509_EXTENSION* extension = X509_get_ext(&cert, pos);
  if (extension == nullptr) {
    return {};
  }

  const ASN1_OCTET_STRING* octet_string = X509_EXTENSION_get_data(extension);
  RELEASE_ASSERT(octet_string != nullptr, "");

  // Return the entire DER-encoded value for this extension. Correct decoding depends on
  // knowledge of the expected structure of the extension's value.
  const unsigned char* octet_string_data = ASN1_STRING_get0_data(octet_string);
  const int octet_string_length = ASN1_STRING_length(octet_string);

  return {reinterpret_cast<const char*>(octet_string_data),
          static_cast<absl::string_view::size_type>(octet_string_length)};
}

SystemTime Utility::getValidFrom(const X509& cert) {
  int days, seconds;
  int rc = ASN1_TIME_diff(&days, &seconds, &epochASN1Time(), X509_get0_notBefore(&cert));
  ASSERT(rc == 1);
  // Casting to <time_t (64bit)> to prevent multiplication overflow when certificate valid-from date
  // beyond 2038-01-19T03:14:08Z.
  return std::chrono::system_clock::from_time_t(static_cast<time_t>(days) * 24 * 60 * 60 + seconds);
}

SystemTime Utility::getExpirationTime(const X509& cert) {
  int days, seconds;
  int rc = ASN1_TIME_diff(&days, &seconds, &epochASN1Time(), X509_get0_notAfter(&cert));
  ASSERT(rc == 1);
  // Casting to <time_t (64bit)> to prevent multiplication overflow when certificate not-after date
  // beyond 2038-01-19T03:14:08Z.
  return std::chrono::system_clock::from_time_t(static_cast<time_t>(days) * 24 * 60 * 60 + seconds);
}

std::optional<std::string> Utility::getLastCryptoError() {
  auto err = ERR_get_error();

  if (err != 0) {
    char errbuf[256];

    ERR_error_string_n(err, errbuf, sizeof(errbuf));
    return std::string(errbuf);
  }

  return std::nullopt;
}

void Utility::updateDigestForSessionIdField(bssl::ScopedEVP_MD_CTX& md, bool prefix_type_and_length,
                                            uint8_t type, const void* data, size_t length) {
  int rc;
  if (prefix_type_and_length) {
    rc = EVP_DigestUpdate(md.get(), &type, sizeof(type));
    RELEASE_ASSERT(rc == 1, getLastCryptoError().value_or(""));
    const uint64_t field_length = toEndianness<ByteOrder::BigEndian>(static_cast<uint64_t>(length));
    rc = EVP_DigestUpdate(md.get(), &field_length, sizeof(field_length));
    RELEASE_ASSERT(rc == 1, getLastCryptoError().value_or(""));
  }
  rc = EVP_DigestUpdate(md.get(), data, length);
  RELEASE_ASSERT(rc == 1, getLastCryptoError().value_or(""));
}

absl::string_view Utility::getErrorDescription(int err) {
  const char* description = SSL_error_description(err);
  if (description) {
    return description;
  }

  IS_ENVOY_BUG("BoringSSL error had occurred: SSL_error_description() returned nullptr");
  return SSL_ERROR_UNKNOWN_ERROR_MESSAGE;
}

std::string Utility::getX509VerificationErrorInfo(X509_STORE_CTX* ctx) {
  const int n = X509_STORE_CTX_get_error(ctx);
  const int depth = X509_STORE_CTX_get_error_depth(ctx);
  std::string error_details =
      absl::StrCat("X509_verify_cert: certificate verification error at depth ", depth, ": ");

  if (n == X509_V_ERR_UNABLE_TO_GET_CRL || n == X509_V_ERR_CRL_NOT_YET_VALID ||
      n == X509_V_ERR_CRL_HAS_EXPIRED || n == X509_V_ERR_CERT_REVOKED) {
    const std::string crl_error_msg =
        fmt::format("certificate revocation check against provided CRLs failed: {}",
                    X509_verify_cert_error_string(n));
    absl::StrAppend(&error_details, crl_error_msg);
    X509* cert = X509_STORE_CTX_get_current_cert(ctx);
    if (cert != nullptr) {
      std::vector<std::string> crldps = getCertificateCrlDpsForLogging(cert);
      if (!crldps.empty()) {
        const std::string error_msg =
            fmt::format(", certificate CRL distribution points: [{}]", fmt::join(crldps, ", "));
        absl::StrAppend(&error_details, error_msg);
      }
    }
  } else {
    absl::StrAppend(&error_details, X509_verify_cert_error_string(n));
  }

  return error_details;
}

std::vector<std::string> Utility::mapX509Stack(stack_st_X509& stack,
                                               std::function<std::string(X509&)> field_extractor) {
  std::vector<std::string> result;
  if (sk_X509_num(&stack) <= 0) {
    IS_ENVOY_BUG("x509 stack is empty or NULL");
    return result;
  }
  if (field_extractor == nullptr) {
    IS_ENVOY_BUG("field_extractor is nullptr");
    return result;
  }

  for (uint64_t i = 0; i < sk_X509_num(&stack); i++) {
    X509* cert = sk_X509_value(&stack, i);
    if (!cert) {
      result.push_back(""); // Add an empty string so it's clear something was omitted.
    } else {
      result.push_back(field_extractor(*cert));
    }
  }

  return result;
}

std::vector<std::string> Utility::getCertificateSansForLogging(X509* cert) {
  std::vector<std::string> sans;
  // X509_get_ext_d2i should be available in all supported BoringSSL versions.
  bssl::UniquePtr<GENERAL_NAMES> san_names(
      static_cast<GENERAL_NAMES*>(X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr)));
  if (san_names != nullptr) {
    for (const GENERAL_NAME* general_name : san_names.get()) {
      sans.push_back(Utility::generalNameAsString(general_name));
    }
  }
  return sans;
}

std::vector<std::string> Utility::getCertificateCrlDpsForLogging(X509* cert) {
  std::vector<std::string> crldps;
  bssl::UniquePtr<CRL_DIST_POINTS> dist_points(static_cast<CRL_DIST_POINTS*>(
      X509_get_ext_d2i(cert, NID_crl_distribution_points, nullptr, nullptr)));
  if (dist_points != nullptr) {
    for (const DIST_POINT* dp : dist_points.get()) {
      if (dp->distpoint != nullptr && dp->distpoint->type == 0) {
        GENERAL_NAMES* names =
            ENVOY_OPENSSL_CAST(reinterpret_cast<GENERAL_NAMES*>, dp->distpoint->name.fullname);
        if (names != nullptr) {
          for (const GENERAL_NAME* general_name : names) {
            crldps.push_back(Utility::generalNameAsString(general_name));
          }
        }
      }
    }
  }
  return crldps;
}

std::optional<envoy::extensions::transport_sockets::tls::v3::TlsParameters::CompliancePolicy>
Utility::compliancePolicyFromProto(
    const envoy::extensions::transport_sockets::tls::v3::TlsParameters& params) {
  switch (params.compliance_policies_size()) {
  case 0:
    return std::nullopt;
  case 1:
    return params.compliance_policies(0);
  default:
    IS_ENVOY_BUG("more than one policies are not supported");
    return std::nullopt;
  }
}

absl::StatusOr<ssl_compliance_policy_t> Utility::compliancePolicyToSslPolicy(
    envoy::extensions::transport_sockets::tls::v3::TlsParameters::CompliancePolicy policy) {
  using TlsProto = envoy::extensions::transport_sockets::tls::v3::TlsParameters;
  switch (policy) {
    PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
  case TlsProto::FIPS_202205:
    return ssl_compliance_policy_fips_202205;
  case TlsProto::CNSA2_202603:
    return ssl_compliance_policy_cnsa2_202603;
  case TlsProto::CNSA1_202603:
    return ssl_compliance_policy_cnsa1_202603;
  }
  return absl::InvalidArgumentError(
      absl::StrCat("Unknown compliance policy: ", static_cast<int>(policy)));
}

unsigned Utility::tlsVersionFromProto(
    envoy::extensions::transport_sockets::tls::v3::TlsParameters::TlsProtocol version,
    unsigned default_version) {
  using TlsProto = envoy::extensions::transport_sockets::tls::v3::TlsParameters;
  switch (version) {
    PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
  case TlsProto::TLS_AUTO:
    return default_version;
  case TlsProto::TLSv1_0:
    return TLS1_VERSION;
  case TlsProto::TLSv1_1:
    return TLS1_1_VERSION;
  case TlsProto::TLSv1_2:
    return TLS1_2_VERSION;
  case TlsProto::TLSv1_3:
    return TLS1_3_VERSION;
  }
  IS_ENVOY_BUG("unexpected tls version");
  return default_version;
}

absl::Status Utility::validateCipherCurveAndSigalgsOnSslCtx(absl::string_view cipher_suites,
                                                            absl::string_view ecdh_curves,
                                                            absl::string_view signature_algorithms,
                                                            SSL_CTX* ssl_ctx) {
  if (!cipher_suites.empty() &&
      !SSL_CTX_set_strict_cipher_list(ssl_ctx, std::string(cipher_suites).c_str())) {
    // Retry each token individually to identify which ciphers are bad.
    // "-" is both a leading operator (-ALL) and a name separator (ECDHE-RSA-AES128). Don't split
    // on it; strip the leading "-" from any token that starts with it.
    std::vector<absl::string_view> ciphers = StringUtil::splitToken(cipher_suites, ":+![|]", false);
    std::vector<std::string> bad_ciphers;
    for (const auto& cipher : ciphers) {
      std::string cipher_str(cipher);
      if (absl::StartsWith(cipher_str, "-")) {
        cipher_str.erase(cipher_str.begin());
      }
      if (!SSL_CTX_set_strict_cipher_list(ssl_ctx, cipher_str.c_str())) {
        bad_ciphers.push_back(cipher_str);
      }
    }
    return absl::InvalidArgumentError(fmt::format(
        "Failed to initialize cipher suites {}. The following ciphers were rejected when tried "
        "individually: {}",
        cipher_suites, absl::StrJoin(bad_ciphers, ", ")));
  }
  if (!ecdh_curves.empty() &&
      !SSL_CTX_set1_curves_list(ssl_ctx, std::string(ecdh_curves).c_str())) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to initialize ECDH curves ", ecdh_curves));
  }
  if (!signature_algorithms.empty() &&
      !SSL_CTX_set1_sigalgs_list(ssl_ctx, std::string(signature_algorithms).c_str())) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to initialize TLS signature algorithms ", signature_algorithms));
  }
  return absl::OkStatus();
}

absl::Status Utility::applyCompliancePolicyToSslCtx(
    envoy::extensions::transport_sockets::tls::v3::TlsParameters::CompliancePolicy policy,
    SSL_CTX* ssl_ctx) {
  auto ssl_policy_or_error = compliancePolicyToSslPolicy(policy);
  if (!ssl_policy_or_error.ok()) {
    return ssl_policy_or_error.status();
  }
  if (SSL_CTX_set_compliance_policy(ssl_ctx, *ssl_policy_or_error) != 1) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to apply compliance policy: ", getLastCryptoError().value_or("")));
  }
  return absl::OkStatus();
}

absl::Status Utility::applyCompliancePolicyToSsl(
    envoy::extensions::transport_sockets::tls::v3::TlsParameters::CompliancePolicy policy,
    SSL* ssl) {
  auto ssl_policy_or_error = compliancePolicyToSslPolicy(policy);
  if (!ssl_policy_or_error.ok()) {
    return ssl_policy_or_error.status();
  }
  if (SSL_set_compliance_policy(ssl, *ssl_policy_or_error) != 1) {
    return absl::InternalError(
        absl::StrCat("Failed to apply compliance policy: ", getLastCryptoError().value_or("")));
  }
  return absl::OkStatus();
}

absl::Status Utility::applyTlsParamsToSsl(const Ssl::TlsParams& params,
                                          bool provides_ciphers_and_curves, bool provides_sigalgs,
                                          SSL* ssl) {
  using TlsProto = envoy::extensions::transport_sockets::tls::v3::TlsParameters;
  if (params.min_protocol_version != TlsProto::TLS_AUTO &&
      SSL_set_min_proto_version(ssl, tlsVersionFromProto(params.min_protocol_version, 0)) != 1) {
    return absl::InternalError(
        absl::StrCat("Failed to set min TLS version: ", getLastCryptoError().value_or("")));
  }
  if (params.max_protocol_version != TlsProto::TLS_AUTO &&
      SSL_set_max_proto_version(ssl, tlsVersionFromProto(params.max_protocol_version, 0)) != 1) {
    return absl::InternalError(
        absl::StrCat("Failed to set max TLS version: ", getLastCryptoError().value_or("")));
  }
  const EffectiveTlsParams effective =
      effectiveTlsParams(params, provides_ciphers_and_curves, provides_sigalgs);
  if (!effective.cipher_suites.empty() &&
      SSL_set_strict_cipher_list(ssl, effective.cipher_suites.c_str()) != 1) {
    return absl::InternalError(
        absl::StrCat("Failed to set cipher suites: ", getLastCryptoError().value_or("")));
  }
  if (!effective.ecdh_curves.empty() &&
      SSL_set1_curves_list(ssl, effective.ecdh_curves.c_str()) != 1) {
    return absl::InternalError(
        absl::StrCat("Failed to set ECDH curves: ", getLastCryptoError().value_or("")));
  }
  if (!effective.signature_algorithms.empty() &&
      SSL_set1_sigalgs_list(ssl, effective.signature_algorithms.c_str()) != 1) {
    return absl::InternalError(
        absl::StrCat("Failed to set signature algorithms: ", getLastCryptoError().value_or("")));
  }
  if (params.compliance_policy.has_value()) {
    return applyCompliancePolicyToSsl(params.compliance_policy.value(), ssl);
  }
  return absl::OkStatus();
}

absl::Status Utility::applyTlsParamsToSslOrFailHandshake(const Ssl::TlsParams& params,
                                                         bool provides_ciphers_and_curves,
                                                         bool provides_sigalgs, SSL* ssl) {
  const absl::Status status =
      applyTlsParamsToSsl(params, provides_ciphers_and_curves, provides_sigalgs, ssl);
  if (!status.ok()) {
    // An empty version range fails the handshake. On QUIC, BoringSSL raises the minimum to TLS 1.3,
    // which leaves the range empty. The context validated these params at config load, so only a
    // bug reaches this.
    SSL_set_min_proto_version(ssl, TLS1_3_VERSION);
    SSL_set_max_proto_version(ssl, TLS1_2_VERSION);
  }
  return status;
}

Utility::EffectiveTlsParams Utility::effectiveTlsParams(const Ssl::TlsParams& params,
                                                        bool provides_ciphers_and_curves,
                                                        bool provides_sigalgs) {
  return EffectiveTlsParams{
      .cipher_suites = provides_ciphers_and_curves ? EMPTY_STRING : params.cipher_suites,
      .ecdh_curves = provides_ciphers_and_curves ? EMPTY_STRING : params.ecdh_curves,
      .signature_algorithms = provides_sigalgs ? EMPTY_STRING : params.signature_algorithms,
  };
}

absl::StatusOr<std::unique_ptr<CrlList>> parseCrlList(absl::string_view crl_pem,
                                                      absl::string_view crl_path) {
  bssl::UniquePtr<BIO> bio(BIO_new_mem_buf(const_cast<char*>(crl_pem.data()), crl_pem.size()));
  RELEASE_ASSERT(bio != nullptr, "");
  // Based on BoringSSL's X509_load_cert_crl_file().
  bssl::UniquePtr<STACK_OF(X509_INFO)> list(
      PEM_X509_INFO_read_bio(bio.get(), nullptr, nullptr, nullptr));
  if (list == nullptr) {
    return absl::InvalidArgumentError(absl::StrCat("Failed to load CRL from ", crl_path));
  }

  auto crl_list = std::make_unique<CrlList>();
  for (const X509_INFO* item : list.get()) {
    if (item->crl) {
      crl_list->push_back(bssl::UpRef(item->crl));
    }
  }
  return crl_list;
}

std::shared_ptr<CrlCache> getCrlCache(Singleton::Manager& singleton_manager) {
  return singleton_manager.getTyped<CrlCache>(SINGLETON_MANAGER_REGISTERED_NAME(crl_cache),
                                              [] { return std::make_shared<CrlCache>(); });
}

absl::StatusOr<std::unique_ptr<CaCertList>> parseCaCertList(absl::string_view ca_pem,
                                                            absl::string_view ca_path) {
  bssl::UniquePtr<BIO> bio(BIO_new_mem_buf(const_cast<char*>(ca_pem.data()), ca_pem.size()));
  RELEASE_ASSERT(bio != nullptr, "");
  // Based on BoringSSL's X509_load_cert_crl_file().
  bssl::UniquePtr<STACK_OF(X509_INFO)> list(
      PEM_X509_INFO_read_bio(bio.get(), nullptr, nullptr, nullptr));
  if (list == nullptr) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to load trusted CA certificates from ", ca_path));
  }

  auto ca_cert_list = std::make_unique<CaCertList>();
  for (const X509_INFO* item : list.get()) {
    if (item->x509) {
      ca_cert_list->certs.push_back(bssl::UpRef(item->x509));
    }
    if (item->crl) {
      ca_cert_list->crls.push_back(bssl::UpRef(item->crl));
    }
  }
  // A blob that parses but carries no certificate is not a usable trust bundle.
  if (ca_cert_list->certs.empty()) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to load trusted CA certificates from ", ca_path));
  }
  return ca_cert_list;
}

void fillCaStore(X509_STORE* store, const CaCertList& ca_certs, bool allow_expired,
                 bool only_verify_leaf_crl) {
  X509_STORE_set_flags(store, X509_V_FLAG_PARTIAL_CHAIN);
  // X509_STORE_add_cert and X509_STORE_add_crl take their own references.
  for (const auto& cert : ca_certs.certs) {
    X509_STORE_add_cert(store, cert.get());
  }
  for (const auto& crl : ca_certs.crls) {
    X509_STORE_add_crl(store, crl.get());
  }
  if (!ca_certs.crls.empty()) {
    X509_STORE_set_flags(store, only_verify_leaf_crl
                                    ? X509_V_FLAG_CRL_CHECK
                                    : X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL);
  }
  if (allow_expired) {
    X509_STORE_set_flags(store, X509_V_FLAG_NO_CHECK_TIME);
  }
}

bssl::UniquePtr<X509_STORE> CaCertList::sharedStore(bool allow_expired, bool only_verify_leaf_crl) {
  const size_t index = (allow_expired ? 2 : 0) | (only_verify_leaf_crl ? 1 : 0);
  absl::MutexLock lock(&stores_mutex_);
  bssl::UniquePtr<X509_STORE>& store = stores_[index];
  if (store == nullptr) {
    store.reset(X509_STORE_new());
    RELEASE_ASSERT(store != nullptr, "");
    fillCaStore(store.get(), *this, allow_expired, only_verify_leaf_crl);
  }
  return bssl::UpRef(store);
}

std::shared_ptr<CaCertCache> getCaCertCache(Singleton::Manager& singleton_manager) {
  return singleton_manager.getTyped<CaCertCache>(SINGLETON_MANAGER_REGISTERED_NAME(ca_cert_cache),
                                                 [] { return std::make_shared<CaCertCache>(); });
}

absl::StatusOr<std::unique_ptr<CertChain>> parseCertChain(absl::string_view cert_pem,
                                                          absl::string_view cert_path) {
  bssl::UniquePtr<BIO> bio(BIO_new_mem_buf(const_cast<char*>(cert_pem.data()), cert_pem.size()));
  RELEASE_ASSERT(bio != nullptr, "");
  auto cert_chain = std::make_unique<CertChain>();
  cert_chain->leaf.reset(PEM_read_bio_X509_AUX(bio.get(), nullptr, nullptr, nullptr));
  if (cert_chain->leaf == nullptr) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to load certificate chain from ", cert_path));
  }
  // Read rest of the certificate chain.
  while (true) {
    bssl::UniquePtr<X509> cert(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr));
    if (cert == nullptr) {
      break;
    }
    cert_chain->intermediates.push_back(std::move(cert));
  }
  // Check for EOF.
  const uint32_t err = ERR_peek_last_error();
  if (ERR_GET_LIB(err) == ERR_LIB_PEM && ERR_GET_REASON(err) == PEM_R_NO_START_LINE) {
    ERR_clear_error();
  } else {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to load certificate chain from ", cert_path));
  }
  return cert_chain;
}

std::shared_ptr<CertChainCache> getCertChainCache(Singleton::Manager& singleton_manager) {
  return singleton_manager.getTyped<CertChainCache>(
      SINGLETON_MANAGER_REGISTERED_NAME(cert_chain_cache),
      [] { return std::make_shared<CertChainCache>(); });
}

absl::StatusOr<bssl::UniquePtr<EVP_PKEY>> parsePrivateKey(absl::string_view key_pem,
                                                          absl::string_view key_path,
                                                          const std::string& password,
                                                          bool fips_mode) {
  bssl::UniquePtr<BIO> bio(BIO_new_mem_buf(const_cast<char*>(key_pem.data()), key_pem.size()));
  RELEASE_ASSERT(bio != nullptr, "");
  bssl::UniquePtr<EVP_PKEY> pkey(
      PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr,
                              !password.empty() ? const_cast<char*>(password.c_str()) : nullptr));
  if (pkey == nullptr) {
    return absl::InvalidArgumentError(
        fmt::format("Failed to load private key from {}, Cause: {}", key_path,
                    Utility::getLastCryptoError().value_or("unknown")));
  }
  absl::Status status = checkPrivateKey(pkey, key_path, fips_mode);
  if (!status.ok()) {
    return status;
  }
  return pkey;
}

absl::Status checkPrivateKey(const bssl::UniquePtr<EVP_PKEY>& pkey, absl::string_view key_path,
                             bool fips_mode) {
  if (fips_mode) {
    // Verify that private keys are passing FIPS pairwise consistency tests.
    switch (EVP_PKEY_id(pkey.get())) {
    case EVP_PKEY_EC: {
      const EC_KEY* ecdsa_private_key = EVP_PKEY_get0_EC_KEY(pkey.get());
      if (!EC_KEY_check_fips(ecdsa_private_key)) {
        return absl::InvalidArgumentError(
            fmt::format("Failed to load private key from {}, ECDSA key failed "
                        "pairwise consistency test required in FIPS mode",
                        key_path));
      }
    } break;
    case EVP_PKEY_RSA: {
      RSA* rsa_private_key = EVP_PKEY_get0_RSA(pkey.get());
      if (!RSA_check_fips(rsa_private_key)) {
        return absl::InvalidArgumentError(
            fmt::format("Failed to load private key from {}, RSA key failed "
                        "pairwise consistency test required in FIPS mode",
                        key_path));
      }
    } break;
    }
  }
  return absl::OkStatus();
}

std::shared_ptr<PrivateKeyCache> getPrivateKeyCache(Singleton::Manager& singleton_manager) {
  return singleton_manager.getTyped<PrivateKeyCache>(
      SINGLETON_MANAGER_REGISTERED_NAME(private_key_cache),
      [] { return std::make_shared<PrivateKeyCache>(); });
}

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy

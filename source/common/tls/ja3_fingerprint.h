#pragma once

#include <string>

#include "absl/strings/string_view.h"
#include "openssl/ssl.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

/**
 * Utility class for creating ``JA3`` fingerprints from TLS ClientHello messages.
 *
 * Format: `SSLVersion,Ciphers,Extensions,EllipticCurves,EllipticCurvePointFormats`, each list
 * joined with ``-`` and GREASE values (RFC 8701) left out of the cipher and extension lists.
 * The ``JA3`` hash is the hex-encoded MD5 digest of that string.
 *
 * See: https://github.com/salesforce/ja3
 */
class JA3Fingerprinter {
public:
  /**
   * Creates the ``JA3`` fingerprint string from a TLS ClientHello message.
   * @param ssl_client_hello The SSL ClientHello message
   * @return The ``JA3`` fingerprint string, before hashing
   */
  static std::string create(const SSL_CLIENT_HELLO* ssl_client_hello);

  /**
   * Hashes a ``JA3`` fingerprint string.
   * @param fingerprint The fingerprint string returned by create()
   * @return The hex-encoded MD5 digest of the fingerprint, the ``JA3`` hash
   */
  static std::string hash(absl::string_view fingerprint);
};

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy

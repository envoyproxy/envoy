#pragma once

#include <array>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "envoy/common/pure.h"
#include "envoy/extensions/transport_sockets/tls/v3/common.pb.h"
#include "envoy/ssl/certificate_validation_context_config.h"
#include "envoy/ssl/handshaker.h"
#include "envoy/ssl/tls_certificate_config.h"

#include "source/common/network/cidr_range.h"

namespace Envoy {
namespace Ssl {

/**
 * Supplies the configuration for an SSL context.
 */
class ContextConfig {
public:
  virtual ~ContextConfig() = default;

  /**
   * The list of supported protocols exposed via ALPN. Client connections will send these
   * protocols to the server. Server connections will use these protocols to select the next
   * protocol if the client supports ALPN.
   */
  virtual const std::string& alpnProtocols() const PURE;

  /**
   * The ':' delimited list of supported cipher suites for TLS 1.2 and earlier.
   */
  virtual const std::string& cipherSuites() const PURE;

  /** Colon-separated TLS 1.3 cipher suites, or an empty string for library defaults. */
  virtual const std::string& tls13CipherSuites() const PURE;

  /**
   * The ':' delimited list of supported ECDH curves.
   */
  virtual const std::string& ecdhCurves() const PURE;

  /**
   * The ':' delimited list of supported signature algorithms.
   * See https://www.rfc-editor.org/rfc/rfc8446#page-41 for the names.
   */
  virtual const std::string& signatureAlgorithms() const PURE;

  /** Colon-separated signature algorithms for client authentication, or empty to inherit. */
  virtual const std::string& clientSignatureAlgorithms() const PURE;

  /**
   * @return std::vector<std::reference_wrapper<const TlsCertificateConfig>> TLS
   * certificate configs.
   */
  virtual std::vector<std::reference_wrapper<const TlsCertificateConfig>>
  tlsCertificates() const PURE;

  /**
   * @return CertificateValidationContextConfig the certificate validation context config.
   */
  virtual const CertificateValidationContextConfig* certificateValidationContext() const PURE;

  /**
   * @return true if a certificate validation context is configured. Unlike
   * certificateValidationContext(), which is null until a validation context delivered over SDS
   * has been downloaded, this reflects the configuration itself and never changes, so it is safe
   * to read from any thread.
   */
  virtual bool validationContextConfigured() const PURE;

  /**
   * @return The minimum TLS protocol version to negotiate.
   */
  virtual unsigned minProtocolVersion() const PURE;

  /**
   * @return The maximum TLS protocol version to negotiate.
   */
  virtual unsigned maxProtocolVersion() const PURE;

  /**
   * @return the maximum number of plaintext bytes in each TLS record sent, or nullopt to use the
   * TLS library default of 16384.
   */
  virtual std::optional<uint32_t> maxSendFragment() const PURE;

  /**
   * @return true if the ContextConfig is able to provide secrets to create SSL context,
   * and false if dynamic secrets are expected but are not downloaded from SDS server yet.
   */
  virtual bool isReady() const PURE;

  /**
   * Add secret callback into context config. When dynamic secrets are in use and new secrets
   * are downloaded from SDS server, this callback is invoked to update SSL context.
   * @param callback callback that is executed by context config.
   */
  virtual void setSecretUpdateCallback(std::function<absl::Status()> callback) PURE;

  /**
   * @return a callback which can be used to create Handshaker instances.
   */
  virtual HandshakerFactoryCb createHandshaker() const PURE;

  /**
   * @return the set of capabilities for handshaker instances created by this context.
   */
  virtual HandshakerCapabilities capabilities() const PURE;

  /**
   * @return a callback for configuring an SSL_CTX before use.
   */
  virtual SslCtxCb sslctxCb() const PURE;

  /**
   * @return the TLS key log local filter.
   */
  virtual const Network::Address::IpList& tlsKeyLogLocal() const PURE;

  /**
   * @return the TLS key log remote filter.
   */
  virtual const Network::Address::IpList& tlsKeyLogRemote() const PURE;

  /**
   * @return the TLS key log path
   */
  virtual const std::string& tlsKeyLogPath() const PURE;

  /**
   * @return the access log manager object reference
   */
  virtual AccessLog::AccessLogManager& accessLogManager() const PURE;

  /**
   * @return the compliance policy for the TLS context.
   */
  virtual std::optional<
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::CompliancePolicy>
  compliancePolicy() const PURE;

  virtual const envoy::extensions::transport_sockets::tls::v3::CertificateCompression&
  certificateCompression() const PURE;
};

class ClientContextConfig : public virtual ContextConfig {
public:
  /**
   * @return The server name indication if it's set and ssl enabled
   * Otherwise, ""
   */
  virtual const std::string& serverNameIndication() const PURE;

  /**
   * If true, replaces the SNI for the connection with the hostname of the upstream host, if
   * the hostname is known.
   */
  virtual bool autoHostServerNameIndication() const PURE;

  /**
   * If true, replace any Subject Alternative Name validations with a validation for a DNS SAN
   * matching the SNI value sent. Note that the validation will be against the actual requested SNI,
   * regardless of how it is configured.
   */
  virtual bool autoSniSanMatch() const PURE;

  /**
   * @return true if server-initiated TLS renegotiation will be allowed.
   */
  virtual bool allowRenegotiation() const PURE;

  /**
   * @return The maximum number of session keys to store.
   */
  virtual size_t maxSessionKeys() const PURE;

  /**
   * @return an optional factory which can be used to create TLS context provider instances.
   */
  virtual OptRef<UpstreamTlsCertificateSelectorFactory> tlsCertificateSelectorFactory() const PURE;
};

using ClientContextConfigPtr = std::unique_ptr<ClientContextConfig>;

class ServerContextConfig : public virtual ContextConfig {
public:
  struct SessionTicketKey {
    std::array<uint8_t, 16> name_;         // 16 == SSL_TICKET_KEY_NAME_LEN
    std::array<uint8_t, 32> hmac_key_;     // 32 == SHA256_DIGEST_LENGTH
    std::array<uint8_t, 256 / 8> aes_key_; // AES256 key size, in bytes
  };

  enum class OcspStaplePolicy {
    LenientStapling,
    StrictStapling,
    MustStaple,
  };

  /**
   * @return True if client certificate is required, false otherwise.
   */
  virtual bool requireClientCertificate() const PURE;

  /**
   * @return OcspStaplePolicy The rule for determining whether to staple OCSP
   * responses on new connections.
   */
  virtual OcspStaplePolicy ocspStaplePolicy() const PURE;

  /**
   * @return The keys to use for encrypting and decrypting session tickets.
   * The first element is used for encrypting new tickets, and all elements
   * are candidates for decrypting received tickets.
   */
  virtual const std::vector<SessionTicketKey>& sessionTicketKeys() const PURE;

  /**
   * @return timeout in seconds for the session.
   * Session timeout is used to specify lifetime hint of tls tickets.
   */
  virtual std::optional<std::chrono::seconds> sessionTimeout() const PURE;

  /**
   * @return True if stateless TLS session resumption is disabled, false otherwise.
   */
  virtual bool disableStatelessSessionResumption() const PURE;

  /**
   * @return True if stateful TLS session resumption is disabled, false otherwise.
   */
  virtual bool disableStatefulSessionResumption() const PURE;

  /**
   * @return True if we allow full scan certificates when there is no cert matching SNI during
   * downstream TLS handshake, false otherwise.
   */
  virtual bool fullScanCertsOnSNIMismatch() const PURE;

  /**
   * @return true if the client cipher preference is enabled, false otherwise.
   */
  virtual bool preferClientCiphers() const PURE;

  /**
   * @return a factory which can be used to create TLS context provider instances.
   */
  virtual TlsCertificateSelectorFactory& tlsCertificateSelectorFactory() const PURE;

  /**
   * @return reference to the server names configured on the socket factory.
   */
  virtual const std::vector<std::string>& serverNames() const PURE;
};

using ServerContextConfigPtr = std::unique_ptr<ServerContextConfig>;

} // namespace Ssl
} // namespace Envoy

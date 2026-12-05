#pragma once

#include <openssl/ssl.h>

#include "envoy/ssl/handshaker.h"

#include "source/common/tls/context_impl.h"
#include "source/common/tls/server_context_impl.h"
#include "source/common/tls/stats.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

// Defined in server_context_impl.h
class ServerContextImpl;

Ssl::OcspStapleAction
ocspStapleAction(const Ssl::TlsContext& ctx, bool client_ocsp_capable,
                 Ssl::ServerContextConfig::OcspStaplePolicy ocsp_staple_policy);

/**
 * The default TLS context provider, selecting certificate based on SNI.
 */
class DefaultTlsCertificateSelector : public Ssl::TlsCertificateSelector,
                                      protected Logger::Loggable<Logger::Id::connection> {
public:
  DefaultTlsCertificateSelector(const Ssl::ServerContextConfig& config,
                                Ssl::TlsCertificateSelectorContext& selector_ctx);

  Ssl::SelectionResult selectTlsContext(const SSL_CLIENT_HELLO& ssl_client_hello,
                                        Ssl::CertificateSelectionCallbackPtr cb) override;

  // Finds the best matching context. The returned context will have the same lifetime as
  // ``ServerContextImpl``. This is also the QUIC entry point, which has no ClientHello to tell the
  // signature algorithms of the client, so it is handled like a client that does not use TLS 1.3.
  std::pair<const Ssl::TlsContext&, Ssl::OcspStapleAction>
  findTlsContext(absl::string_view sni, const Ssl::CurveNIDVector& client_ecdsa_capabilities,
                 bool client_ocsp_capable, bool* cert_matched_sni) override;

private:
  using TlsContextRef = std::reference_wrapper<const Ssl::TlsContext>;

  // Like findTlsContext(), for a client that can also verify TLS 1.3 handshake signatures from the
  // keys in `client_tls13_key_types`. It is null for a client that does not use TLS 1.3, which is
  // assumed to support RSA but no key type other than RSA and ECDSA.
  std::pair<const Ssl::TlsContext&, Ssl::OcspStapleAction>
  findTlsContextImpl(absl::string_view sni, const Ssl::CurveNIDVector& client_ecdsa_capabilities,
                     const Ssl::PkeyTypeVector* client_tls13_key_types, bool client_ocsp_capable,
                     bool* cert_matched_sni);

  // Returns the place of the certificate's key in the order of preference, compared
  // lexicographically, higher being preferred. With key_preference_, ECDSA with P-384 or P-521 is
  // preferred, then RSA with 4096-bit or larger keys, then the weaker ones: RSA with 3072-bit keys,
  // ECDSA with P-256, any other key type such as Ed25519, and smaller RSA keys. Larger keys are
  // preferred over smaller ones in the same position. Without key_preference_, ECDSA keys are
  // preferred over all others.
  std::pair<int, int> keyPreference(const Ssl::TlsContext& ctx) const;

  // Returns the type of the certificate's key. At most one certificate of each type is used for
  // each server name. With key_preference_, keys of different sizes are of different types.
  std::pair<int, int> keyType(const Ssl::TlsContext& ctx) const;

  // The certificates for each exact server name or wildcard domain name, in order of preference.
  // Both exact server names and wildcard domains are part of the same map, in which wildcard
  // domains are prefixed with "." (i.e. ".example.com" for "*.example.com") to differentiate
  // between exact and wildcard entries.
  using ServerNamesMap = absl::flat_hash_map<std::string, std::vector<TlsContextRef>>;

  void populateServerNamesMap(const Ssl::TlsContext& ctx);

  // ServerContext own this selector, it's safe to use itself here.
  ServerContextImpl& server_ctx_;
  const std::vector<Ssl::TlsContext>& tls_contexts_;
  // Whether envoy.reloadable_features.tls_certificate_key_preference was enabled when the selector
  // was created.
  const bool key_preference_;

  // tls_contexts_ in order of preference, and in configuration order for the same preference.
  std::vector<TlsContextRef> preference_order_;
  ServerNamesMap server_names_map_;
  bool has_rsa_{false};

  const Ssl::ServerContextConfig::OcspStaplePolicy ocsp_staple_policy_;
  bool full_scan_certs_on_sni_mismatch_;
};

class DefaultTlsCertificateSelectorFactory : public Ssl::TlsCertificateSelectorFactory {
public:
  explicit DefaultTlsCertificateSelectorFactory(const Ssl::ServerContextConfig& config)
      : config_(config) {}
  Ssl::TlsCertificateSelectorPtr create(Ssl::TlsCertificateSelectorContext& selector_ctx) override {
    return std::make_unique<DefaultTlsCertificateSelector>(config_, selector_ctx);
  };
  absl::Status onConfigUpdate() override { return absl::OkStatus(); }

private:
  // TLS context config owns this factory instance.
  const Ssl::ServerContextConfig& config_;
};

class TlsCertificateSelectorConfigFactoryImpl : public Ssl::TlsCertificateSelectorConfigFactory {
public:
  std::string name() const override { return "envoy.tls.certificate_selectors.default"; }
  absl::StatusOr<Ssl::TlsCertificateSelectorFactoryPtr>
  createTlsCertificateSelectorFactory(const Protobuf::Message&,
                                      Server::Configuration::GenericFactoryContext&,
                                      const Ssl::ServerContextConfig& config, bool) override {
    return std::make_unique<DefaultTlsCertificateSelectorFactory>(config);
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }

  static Ssl::TlsCertificateSelectorConfigFactory* getDefaultTlsCertificateSelectorConfigFactory() {
    static TlsCertificateSelectorConfigFactoryImpl default_tls_certificate_selector_config_factory;
    return &default_tls_certificate_selector_config_factory;
  }
};

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy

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
  // signature algorithms of the client. As QUIC uses TLS 1.3, whose clients must support
  // `rsa_pss_rsae_sha256` (RFC 8446 section 9.1), the client is assumed to support RSA, but no key
  // type other than ECDSA and RSA.
  std::pair<const Ssl::TlsContext&, Ssl::OcspStapleAction>
  findTlsContext(absl::string_view sni, const Ssl::CurveNIDVector& client_ecdsa_capabilities,
                 bool client_ocsp_capable, bool* cert_matched_sni) override;

private:
  using TlsContextRef = std::reference_wrapper<const Ssl::TlsContext>;

  // The certificates for each exact server name or wildcard domain name, in order of preference.
  // Both exact server names and wildcard domains are part of the same map, in which wildcard
  // domains are prefixed with "." (i.e. ".example.com" for "*.example.com") to differentiate
  // between exact and wildcard entries.
  using ServerNamesMap = absl::flat_hash_map<std::string, std::vector<TlsContextRef>>;

  // The certificates in one order of preference, with or without the key preference.
  struct SelectionOrder {
    // tls_contexts_ in order of preference, and in configuration order for the same preference.
    std::vector<TlsContextRef> preference_order_;
    ServerNamesMap server_names_map_;
    // Only with the key preference: the indexes in preference_order_ of the certificates with each
    // type and size of key, in order of preference, for selecting several of all the certificates.
    // The TLS library can use a certificate depending only on the type and size of its key, so the
    // first of each that adheres to the OCSP policy is enough, which bounds the selection by the
    // number of types and sizes of keys rather than the number of certificates.
    // TODO(ggreenway): also group by the trust anchors of the certificates, once they have them.
    std::vector<std::vector<size_t>> key_classes_;
  };

  // Like findTlsContext(), for a client that supports the keys of the types in `client_key_types`
  // other than ECDSA, which are only used with `key_preference`.
  std::pair<const Ssl::TlsContext&, Ssl::OcspStapleAction>
  findTlsContextImpl(absl::string_view sni, const Ssl::CurveNIDVector& client_ecdsa_capabilities,
                     const Ssl::PkeyTypeVector& client_key_types, bool client_ocsp_capable,
                     bool key_preference, bool* cert_matched_sni);

  // Selects the certificates for `sni` that adhere to the OCSP policy, in order of preference, of
  // which the TLS library uses the first that the client supports. Only if the certificates have
  // credentials and same_tls_params_.
  Ssl::SelectionResult selectCertificates(absl::string_view sni, bool client_ocsp_capable);

  // Returns whether the certificates have credentials, so that the handshaker applies a selection
  // of them as credentials when envoy.reloadable_features.tls_certificate_selection_v2 is enabled.
  // The context builds them after creating the selector, for all of its certificates or none.
  bool hasCredentials() const { return tls_contexts_.front().credential_ != nullptr; }

  // Returns the place of the certificate's key in the order of preference, as a class of keys and
  // then a size, higher being preferred. With `key_preference`, ECDSA with P-384 or P-521 is
  // preferred, then RSA with 3072-bit or larger keys, then the weaker ones: ECDSA with P-256, any
  // other key type such as Ed25519, and smaller RSA keys. Larger keys are preferred over smaller
  // ones in the same position. Without `key_preference`, ECDSA keys are preferred over all others.
  static std::pair<int, int> keyPreference(const Ssl::TlsContext& ctx, bool key_preference);

  // Returns whether the keys of `a` and `b` have the same type, and with `key_preference`, the
  // same size. At most one certificate with each type and size of key is used for each server
  // name.
  static bool sameKeyType(const Ssl::TlsContext& a, const Ssl::TlsContext& b, bool key_preference);

  // Returns tls_contexts_ in the order of preference, with or without the key preference.
  SelectionOrder buildSelectionOrder(bool key_preference) const;

  static void populateServerNamesMap(const Ssl::TlsContext& ctx, bool key_preference,
                                     ServerNamesMap& server_names_map);

  // ServerContext own this selector, it's safe to use itself here.
  ServerContextImpl& server_ctx_;
  const std::vector<Ssl::TlsContext>& tls_contexts_;
  // envoy.reloadable_features.tls_certificate_selection_v2 is read for each handshake, so that
  // flipping it applies to existing contexts. The selection order for each of its values is built
  // up front.
  const SelectionOrder key_preference_order_;
  const SelectionOrder legacy_order_;
  bool has_rsa_{false};
  // True if the certificates have the same per-certificate TLS params, which then apply whichever
  // the TLS library selects.
  // TODO(ggreenway): compare the effective params, after inheriting the context's, so that a
  // certificate whose params only repeat the context's doesn't keep the TLS library from selecting
  // among the certificates.
  bool same_tls_params_{false};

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

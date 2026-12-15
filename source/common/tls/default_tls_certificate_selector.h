#pragma once

#include <openssl/ssl.h>

#include <utility>
#include <vector>

#include "envoy/extensions/transport_sockets/tls/cert_selectors/default_selector/v3/default_selector.pb.h"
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

using DefaultTlsCertificateSelectorConfig =
    envoy::extensions::transport_sockets::tls::cert_selectors::default_selector::v3::Config;
// The key types in order of priority, highest first.
using KeyTypePriority = std::vector<DefaultTlsCertificateSelectorConfig::KeyType>;

Ssl::OcspStapleAction
ocspStapleAction(const Ssl::TlsContext& ctx, bool client_ocsp_capable,
                 Ssl::ServerContextConfig::OcspStaplePolicy ocsp_staple_policy);

/**
 * The default TLS context provider, selecting certificate based on SNI.
 */
class DefaultTlsCertificateSelector : public Ssl::TlsCertificateSelector,
                                      protected Logger::Loggable<Logger::Id::connection> {
public:
  // With `key_type_priority`, the key preference is used regardless of
  // envoy.reloadable_features.tls_certificate_key_preference, with those key types first.
  DefaultTlsCertificateSelector(const Ssl::ServerContextConfig& config,
                                Ssl::TlsCertificateSelectorContext& selector_ctx,
                                const KeyTypePriority& key_type_priority = {});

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
  };

  // Like findTlsContext(), for a client that supports the keys of the types in `client_key_types`
  // other than ECDSA, which are only used with `key_preference`.
  std::pair<const Ssl::TlsContext&, Ssl::OcspStapleAction>
  findTlsContextImpl(absl::string_view sni, const Ssl::CurveNIDVector& client_ecdsa_capabilities,
                     const Ssl::PkeyTypeVector& client_key_types, bool client_ocsp_capable,
                     bool key_preference, bool* cert_matched_sni);

  // Returns whether to use the key preference: if a key type priority is configured, or else if
  // envoy.reloadable_features.tls_certificate_key_preference is enabled.
  bool useKeyPreference() const;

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
  // Whether key_type_priority_ starts with a configured priority.
  const bool key_type_priority_configured_;
  // Every key type, in order of priority: the configured ones, then the others in the default
  // order.
  const KeyTypePriority key_type_priority_;
  // envoy.reloadable_features.tls_certificate_key_preference is read for each handshake, so that
  // flipping it applies to existing contexts. The selection order for each of its values is built
  // up front.
  const SelectionOrder key_preference_order_;
  const SelectionOrder legacy_order_;
  bool has_rsa_{false};

  const Ssl::ServerContextConfig::OcspStaplePolicy ocsp_staple_policy_;
  bool full_scan_certs_on_sni_mismatch_;
};

class DefaultTlsCertificateSelectorFactory : public Ssl::TlsCertificateSelectorFactory {
public:
  explicit DefaultTlsCertificateSelectorFactory(const Ssl::ServerContextConfig& config,
                                                KeyTypePriority key_type_priority = {})
      : config_(config), key_type_priority_(std::move(key_type_priority)) {}
  Ssl::TlsCertificateSelectorPtr create(Ssl::TlsCertificateSelectorContext& selector_ctx) override {
    return std::make_unique<DefaultTlsCertificateSelector>(config_, selector_ctx,
                                                           key_type_priority_);
  };
  absl::Status onConfigUpdate() override { return absl::OkStatus(); }

private:
  // TLS context config owns this factory instance.
  const Ssl::ServerContextConfig& config_;
  const KeyTypePriority key_type_priority_;
};

class TlsCertificateSelectorConfigFactoryImpl : public Ssl::TlsCertificateSelectorConfigFactory {
public:
  std::string name() const override { return "envoy.tls.certificate_selectors.default"; }
  absl::StatusOr<Ssl::TlsCertificateSelectorFactoryPtr>
  createTlsCertificateSelectorFactory(const Protobuf::Message& proto_config,
                                      Server::Configuration::GenericFactoryContext& factory_context,
                                      const Ssl::ServerContextConfig& config, bool) override;

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<DefaultTlsCertificateSelectorConfig>();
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

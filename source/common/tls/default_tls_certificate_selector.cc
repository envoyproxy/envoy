#include "source/common/tls/default_tls_certificate_selector.h"

#include <algorithm>

#include "source/common/runtime/runtime_features.h"
#include "source/common/tls/utility.h"

#include "absl/algorithm/container.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

DefaultTlsCertificateSelector::DefaultTlsCertificateSelector(
    const Ssl::ServerContextConfig& config, Ssl::TlsCertificateSelectorContext& selector_ctx)
    : server_ctx_(dynamic_cast<ServerContextImpl&>(selector_ctx)),
      tls_contexts_(selector_ctx.getTlsContexts()),
      key_preference_(Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.tls_certificate_key_preference")),
      ocsp_staple_policy_(config.ocspStaplePolicy()),
      full_scan_certs_on_sni_mismatch_(config.fullScanCertsOnSNIMismatch()) {
  preference_order_.assign(tls_contexts_.begin(), tls_contexts_.end());
  std::stable_sort(preference_order_.begin(), preference_order_.end(),
                   [this](const Ssl::TlsContext& a, const Ssl::TlsContext& b) {
                     return keyPreference(a) > keyPreference(b);
                   });
  // Populate the server names in order of preference, so that the certificates of each are too.
  for (const Ssl::TlsContext& ctx : preference_order_) {
    if (ctx.cert_chain_ == nullptr) {
      continue;
    }
    // Load DNS SAN entries and Subject Common Name as server name patterns after certificate
    // chain loaded, and populate ServerNamesMap which will be used to match SNI.
    has_rsa_ |= (ctx.pkey_type_ == EVP_PKEY_RSA);
    populateServerNamesMap(ctx);
  }
};

std::pair<int, int> DefaultTlsCertificateSelector::keyPreference(const Ssl::TlsContext& ctx) const {
  const bool ecdsa = ctx.ec_group_curve_name_ != Ssl::EC_CURVE_INVALID_NID;
  if (!key_preference_) {
    return {ecdsa ? 1 : 0, 0};
  }

  // The classes of keys, from least to most preferred. ECDSA with P-384 or larger curves and RSA
  // with 4096-bit or larger keys are preferred over the weaker ones, which are only used if a
  // client supports nothing else.
  enum KeyClass : int {
    WeakRsa = 1,
    OtherKeyType,
    WeakEcdsa,
    Rsa3072,
    Rsa4096,
    Ecdsa,
  };
  const bool rsa = ctx.pkey_type_ == EVP_PKEY_RSA;
  KeyClass key_class;
  if (ecdsa) {
    key_class = ctx.pkey_bits_ >= 384 ? Ecdsa : WeakEcdsa;
  } else if (rsa && ctx.pkey_bits_ >= 4096) {
    key_class = Rsa4096;
  } else if (rsa && ctx.pkey_bits_ >= 3072) {
    key_class = Rsa3072;
  } else if (rsa) {
    key_class = WeakRsa;
  } else {
    // Ed25519, which is like P-256 in strength, or a key type without a place in the order yet.
    key_class = OtherKeyType;
  }
  // Of keys of the same class, larger ones are preferred.
  return {key_class, ctx.pkey_bits_};
}

std::pair<int, int> DefaultTlsCertificateSelector::keyType(const Ssl::TlsContext& ctx) const {
  return {ctx.pkey_type_, key_preference_ ? ctx.pkey_bits_ : 0};
}

void DefaultTlsCertificateSelector::populateServerNamesMap(const Ssl::TlsContext& ctx) {
  if (ctx.cert_chain_ == nullptr) {
    return;
  }

  auto populate = [&](const std::string& sn) {
    std::string sn_pattern = sn;
    if (absl::StartsWith(sn, "*.")) {
      sn_pattern = sn.substr(1);
    }
    // Multiple certs with different key type are allowed for one server name pattern.
    std::vector<TlsContextRef>& contexts = server_names_map_[sn_pattern];
    const std::pair<int, int> key_type = keyType(ctx);
    for (const Ssl::TlsContext& existing : contexts) {
      if (keyType(existing) == key_type) {
        // When there are duplicate names, prefer the earlier one.
        //
        // If all of the SANs in a certificate are unused due to duplicates, it could be useful
        // to issue a warning, but that would require additional tracking that hasn't been
        // implemented.
        return;
      }
    }
    contexts.push_back(ctx);
  };

  bssl::UniquePtr<GENERAL_NAMES> san_names(static_cast<GENERAL_NAMES*>(
      X509_get_ext_d2i(ctx.cert_chain_.get(), NID_subject_alt_name, nullptr, nullptr)));
  if (san_names != nullptr) {
    auto dns_sans = Utility::getSubjectAltNames(*ctx.cert_chain_, GEN_DNS);
    // https://www.rfc-editor.org/rfc/rfc6066#section-3
    // Currently, the only server names supported are DNS hostnames, so we
    // only save dns san entries to match SNI.
    for (const auto& san : dns_sans) {
      populate(san);
    }
  } else {
    // https://www.rfc-editor.org/rfc/rfc6125#section-6.4.4
    // As noted, a client MUST NOT seek a match for a reference identifier
    // of CN-ID if the presented identifiers include a DNS-ID, SRV-ID,
    // URI-ID, or any application-specific identifier types supported by the
    // client.
    const X509_NAME* cert_subject = X509_get_subject_name(ctx.cert_chain_.get());
    const int cn_index = X509_NAME_get_index_by_NID(cert_subject, NID_commonName, -1);
    if (cn_index >= 0) {
      const X509_NAME_ENTRY* cn_entry = X509_NAME_get_entry(cert_subject, cn_index);
      if (cn_entry) {
        const ASN1_STRING* cn_asn1 = X509_NAME_ENTRY_get_data(cn_entry);
        if (ASN1_STRING_length(cn_asn1) > 0) {
          std::string subject_cn(reinterpret_cast<const char*>(ASN1_STRING_get0_data(cn_asn1)),
                                 ASN1_STRING_length(cn_asn1));
          populate(subject_cn);
        }
      }
    }
  }
}

Ssl::SelectionResult
DefaultTlsCertificateSelector::selectTlsContext(const SSL_CLIENT_HELLO& ssl_client_hello,
                                                Ssl::CertificateSelectionCallbackPtr) {
  absl::string_view sni =
      absl::NullSafeStringView(SSL_get_servername(ssl_client_hello.ssl, TLSEXT_NAMETYPE_host_name));
  const Ssl::CurveNIDVector client_ecdsa_capabilities =
      server_ctx_.getClientEcdsaCapabilities(ssl_client_hello);
  const bool client_ocsp_capable = isClientOcspCapable(ssl_client_hello);
  const std::optional<Ssl::PkeyTypeVector> client_tls13_key_types =
      key_preference_ ? server_ctx_.getClientTls13KeyTypes(ssl_client_hello) : std::nullopt;

  auto [selected_ctx, ocsp_staple_action] = findTlsContextImpl(
      sni, client_ecdsa_capabilities,
      client_tls13_key_types.has_value() ? &client_tls13_key_types.value() : nullptr,
      client_ocsp_capable, nullptr);

  auto stats = server_ctx_.stats();
  if (client_ocsp_capable) {
    stats.ocsp_staple_requests_.inc();
  }

  switch (ocsp_staple_action) {
  case Ssl::OcspStapleAction::Staple:
    stats.ocsp_staple_responses_.inc();
    break;
  case Ssl::OcspStapleAction::NoStaple:
    stats.ocsp_staple_omitted_.inc();
    break;
  case Ssl::OcspStapleAction::Fail:
    stats.ocsp_staple_failed_.inc();
    return {Ssl::SelectionResult::SelectionStatus::Failed, nullptr, false};
  case Ssl::OcspStapleAction::ClientNotCapable:
    // This happens when client does not support OCSP, do nothing.
    break;
  }

  return {Ssl::SelectionResult::SelectionStatus::Success, &selected_ctx,
          ocsp_staple_action == Ssl::OcspStapleAction::Staple};
}

Ssl::OcspStapleAction
ocspStapleAction(const Ssl::TlsContext& ctx, bool client_ocsp_capable,
                 Ssl::ServerContextConfig::OcspStaplePolicy ocsp_staple_policy) {
  if (!client_ocsp_capable) {
    return Ssl::OcspStapleAction::ClientNotCapable;
  }

  auto& response = ctx.ocsp_response_;

  auto policy = ocsp_staple_policy;
  if (ctx.is_must_staple_) {
    // The certificate has the must-staple extension, so upgrade the policy to match.
    policy = Ssl::ServerContextConfig::OcspStaplePolicy::MustStaple;
  }

  const bool valid_response = response && !response->isExpired();

  switch (policy) {
  case Ssl::ServerContextConfig::OcspStaplePolicy::LenientStapling:
    if (!valid_response) {
      return Ssl::OcspStapleAction::NoStaple;
    }
    return Ssl::OcspStapleAction::Staple;

  case Ssl::ServerContextConfig::OcspStaplePolicy::StrictStapling:
    if (valid_response) {
      return Ssl::OcspStapleAction::Staple;
    }
    if (response) {
      // Expired response.
      return Ssl::OcspStapleAction::Fail;
    }
    return Ssl::OcspStapleAction::NoStaple;

  case Ssl::ServerContextConfig::OcspStaplePolicy::MustStaple:
    if (!valid_response) {
      return Ssl::OcspStapleAction::Fail;
    }
    return Ssl::OcspStapleAction::Staple;
  }
  PANIC_DUE_TO_CORRUPT_ENUM;
}

std::pair<const Ssl::TlsContext&, Ssl::OcspStapleAction>
DefaultTlsCertificateSelector::findTlsContext(absl::string_view sni,
                                              const Ssl::CurveNIDVector& client_ecdsa_capabilities,
                                              bool client_ocsp_capable, bool* cert_matched_sni) {
  return findTlsContextImpl(sni, client_ecdsa_capabilities, nullptr, client_ocsp_capable,
                            cert_matched_sni);
}

std::pair<const Ssl::TlsContext&, Ssl::OcspStapleAction>
DefaultTlsCertificateSelector::findTlsContextImpl(
    absl::string_view sni, const Ssl::CurveNIDVector& client_ecdsa_capabilities,
    const Ssl::PkeyTypeVector* client_tls13_key_types, bool client_ocsp_capable,
    bool* cert_matched_sni) {
  bool unused = false;
  if (cert_matched_sni == nullptr) {
    // Avoid need for nullptr checks when this is set.
    cert_matched_sni = &unused;
  }

  // Certificate-level tls_params are deliberately not consulted here. They are applied to the
  // per-connection SSL object once a certificate is chosen, so a certificate whose params cannot
  // serve this client fails the handshake rather than being skipped. Skipping it instead would
  // require evaluating each candidate's effective protocol range, ciphers, groups and signature
  // algorithms against the ClientHello, which findTlsContext does not receive (it is also the QUIC
  // entry point, where there is no ClientHello).

  // If the capabilities list vector is not empty, then the client is ECDSA-capable.
  const bool client_ecdsa_capable = !client_ecdsa_capabilities.empty();

  // Returns whether the client supports the key of `ctx`.
  auto supports_key = [&](const Ssl::TlsContext& ctx) -> bool {
    // An ECDSA certificate requires its curve.
    if (ctx.ec_group_curve_name_ != Ssl::EC_CURVE_INVALID_NID) {
      return absl::c_linear_search(client_ecdsa_capabilities, ctx.ec_group_curve_name_);
    }
    if (!key_preference_) {
      return true;
    }
    // A client that uses TLS 1.3 tells the keys it supports in its signature algorithms. Any
    // other client is assumed to support RSA, but no newer key type.
    if (client_tls13_key_types == nullptr) {
      return ctx.pkey_type_ == EVP_PKEY_RSA;
    }
    return absl::c_linear_search(*client_tls13_key_types, ctx.pkey_type_);
  };

  // selected_ctx represents the final selected certificate.
  const Ssl::TlsContext* selected_ctx = nullptr;
  Ssl::OcspStapleAction ocsp_staple_action;

  // Selects the first of `contexts`, which are in order of preference, that adheres to the OCSP
  // policy and has a key that the client supports. Returns whether one was selected.
  auto select_from = [&](const std::vector<TlsContextRef>& contexts) -> bool {
    for (const Ssl::TlsContext& ctx : contexts) {
      const Ssl::OcspStapleAction action =
          ocspStapleAction(ctx, client_ocsp_capable, ocsp_staple_policy_);
      // The selected ctx must adhere to OCSP policy.
      if (action != Ssl::OcspStapleAction::Fail && supports_key(ctx)) {
        selected_ctx = &ctx;
        ocsp_staple_action = action;
        return true;
      }
    }
    return false;
  };

  auto select_from_map = [this, &select_from](absl::string_view server_name) -> bool {
    auto it = server_names_map_.find(server_name);
    return it != server_names_map_.end() && select_from(it->second);
  };

  auto select_first = [&]() {
    selected_ctx = &tls_contexts_[0];
    ocsp_staple_action = ocspStapleAction(*selected_ctx, client_ocsp_capable, ocsp_staple_policy_);
  };

  // Select cert based on SNI if SNI is provided by client.
  if (!sni.empty()) {
    // Match on exact server name, i.e. "www.example.com" for "www.example.com".
    bool matched = select_from_map(sni);

    if (!matched) {
      // Match on wildcard domain, i.e. ".example.com" for "www.example.com".
      // https://datatracker.ietf.org/doc/html/rfc6125#section-6.4
      size_t pos = sni.find('.', 1);
      if (pos < sni.size() - 1 && pos != std::string::npos) {
        absl::string_view wildcard = sni.substr(pos);
        matched = select_from_map(wildcard);
      }
    }
    *cert_matched_sni = matched;
    if (!matched && !full_scan_certs_on_sni_mismatch_) {
      select_first();
    }
  }
  // Full scan certs if SNI is not provided by client;
  // Full scan certs if client provides SNI but no cert matches to it,
  // it requires full_scan_certs_on_sni_mismatch is enabled.
  if (selected_ctx == nullptr) {
    // Without key_preference_, skip loop when there is no cert compatible to key type.
    if (key_preference_ || client_ecdsa_capable || has_rsa_) {
      select_from(preference_order_);
    }
    if (selected_ctx == nullptr) {
      select_first();
    }
  }

  ASSERT(selected_ctx != nullptr);
  return {*selected_ctx, ocsp_staple_action};
}

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy

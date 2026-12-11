#include "source/common/tls/default_tls_certificate_selector.h"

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
      tls_contexts_(selector_ctx.getTlsContexts()), ocsp_staple_policy_(config.ocspStaplePolicy()),
      full_scan_certs_on_sni_mismatch_(config.fullScanCertsOnSNIMismatch()) {
  for (auto& ctx : tls_contexts_) {
    if (ctx.cert_chain_ == nullptr) {
      continue;
    }
    bssl::UniquePtr<EVP_PKEY> public_key(X509_get_pubkey(ctx.cert_chain_.get()));
    const int pkey_id = EVP_PKEY_id(public_key.get());
    // Load DNS SAN entries and Subject Common Name as server name patterns after certificate
    // chain loaded, and populate ServerNamesMap which will be used to match SNI.
    has_rsa_ |= (pkey_id == EVP_PKEY_RSA);
    populateServerNamesMap(ctx, pkey_id);
  }
};

void DefaultTlsCertificateSelector::populateServerNamesMap(const Ssl::TlsContext& ctx,
                                                           int pkey_id) {
  if (ctx.cert_chain_ == nullptr) {
    return;
  }

  auto populate = [&](const std::string& sn) {
    std::string sn_pattern = sn;
    if (absl::StartsWith(sn, "*.")) {
      sn_pattern = sn.substr(1);
    }
    PkeyTypesMap pkey_types_map;
    // Multiple certs with different key type are allowed for one server name pattern.
    auto sn_match = server_names_map_.try_emplace(sn_pattern, pkey_types_map).first;
    auto pt_match = sn_match->second.find(pkey_id);
    if (pt_match != sn_match->second.end()) {
      // When there are duplicate names, prefer the earlier one.
      //
      // If all of the SANs in a certificate are unused due to duplicates, it could be useful
      // to issue a warning, but that would require additional tracking that hasn't been
      // implemented.
      return;
    }
    sn_match->second.emplace(
        std::pair<int, std::reference_wrapper<const Ssl::TlsContext>>(pkey_id, ctx));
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
  Ssl::MlDsaPkeyTypeVector client_mldsa_capabilities;
  const bool mldsa_selection =
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.tls_mldsa_certificate_selection");
  if (mldsa_selection) {
    client_mldsa_capabilities = server_ctx_.getClientMlDsaCapabilities(ssl_client_hello);
  }

  auto [selected_ctx, ocsp_staple_action] = findTlsContextImpl(
      sni, client_ecdsa_capabilities, mldsa_selection ? &client_mldsa_capabilities : nullptr,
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
  const Ssl::MlDsaPkeyTypeVector no_mldsa_capabilities;
  return findTlsContextImpl(
      sni, client_ecdsa_capabilities,
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.tls_mldsa_certificate_selection")
          ? &no_mldsa_capabilities
          : nullptr,
      client_ocsp_capable, cert_matched_sni);
}

std::pair<const Ssl::TlsContext&, Ssl::OcspStapleAction>
DefaultTlsCertificateSelector::findTlsContextImpl(
    absl::string_view sni, const Ssl::CurveNIDVector& client_ecdsa_capabilities,
    const Ssl::MlDsaPkeyTypeVector* client_mldsa_capabilities, bool client_ocsp_capable,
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
  const bool client_mldsa_capable =
      client_mldsa_capabilities != nullptr && !client_mldsa_capabilities->empty();

  // The ranks of the certificates for the client, from unusable to most preferred. kRsa is also
  // the rank of any other key type that is neither ECDSA nor ML-DSA.
  constexpr int kUnusable = 0;
  constexpr int kRsa = 1;
  constexpr int kEcdsa = 2;
  constexpr int kMlDsa = 3;
  const int best_rank = client_mldsa_capable ? kMlDsa : (client_ecdsa_capable ? kEcdsa : kRsa);

  auto rank = [&](const Ssl::TlsContext& ctx) -> int {
    // An ML-DSA certificate is usable if the client offers the signature algorithm of its key.
    if (client_mldsa_capabilities != nullptr && isMlDsaKeyType(ctx.pkey_type_)) {
      return absl::c_linear_search(*client_mldsa_capabilities, ctx.pkey_type_) ? kMlDsa : kUnusable;
    }
    // An ECDSA certificate is usable if the client supports its curve.
    if (ctx.ec_group_curve_name_ != Ssl::EC_CURVE_INVALID_NID) {
      return absl::c_linear_search(client_ecdsa_capabilities, ctx.ec_group_curve_name_) ? kEcdsa
                                                                                        : kUnusable;
    }
    return kRsa;
  };

  // selected_ctx represents the best certificate found so far, the final selected certificate
  // once the search ends.
  const Ssl::TlsContext* selected_ctx = nullptr;
  int selected_rank = kUnusable;
  Ssl::OcspStapleAction ocsp_staple_action;

  // Considers `ctx` for the selection. Returns true if no certificate can suit the client better
  // than the selected one.
  auto consider = [&](const Ssl::TlsContext& ctx) -> bool {
    auto action = ocspStapleAction(ctx, client_ocsp_capable, ocsp_staple_policy_);
    if (action == Ssl::OcspStapleAction::Fail) {
      // The selected ctx must adhere to OCSP policy
      return false;
    }
    const int ctx_rank = rank(ctx);
    // The first certificate of the highest rank is selected. Several ML-DSA certificates, of
    // different parameter sets, can match the same server name, so prefer the first configured.
    if (ctx_rank > selected_rank ||
        (ctx_rank == kMlDsa && selected_rank == kMlDsa && &ctx < selected_ctx)) {
      selected_ctx = &ctx;
      selected_rank = ctx_rank;
      ocsp_staple_action = action;
    }
    return selected_rank == best_rank;
  };

  auto select_from_map = [this, &consider](absl::string_view server_name) -> void {
    auto it = server_names_map_.find(server_name);
    if (it == server_names_map_.end()) {
      return;
    }
    // The map is unordered, so consider all of its certificates, at most one for each key type.
    const auto& pkey_types_map = it->second;
    for (const auto& entry : pkey_types_map) {
      consider(entry.second.get());
    }
  };

  auto select_first = [&]() {
    selected_ctx = &tls_contexts_[0];
    ocsp_staple_action = ocspStapleAction(*selected_ctx, client_ocsp_capable, ocsp_staple_policy_);
  };

  // Select cert based on SNI if SNI is provided by client.
  if (!sni.empty()) {
    // Match on exact server name, i.e. "www.example.com" for "www.example.com".
    select_from_map(sni);

    if (selected_ctx == nullptr) {
      // Match on wildcard domain, i.e. ".example.com" for "www.example.com".
      // https://datatracker.ietf.org/doc/html/rfc6125#section-6.4
      size_t pos = sni.find('.', 1);
      if (pos < sni.size() - 1 && pos != std::string::npos) {
        absl::string_view wildcard = sni.substr(pos);
        select_from_map(wildcard);
      }
    }
    *cert_matched_sni = selected_ctx != nullptr;
    if (selected_ctx == nullptr && !full_scan_certs_on_sni_mismatch_) {
      select_first();
    }
  }
  // Full scan certs if SNI is not provided by client;
  // Full scan certs if client provides SNI but no cert matches to it,
  // it requires full_scan_certs_on_sni_mismatch is enabled.
  if (selected_ctx == nullptr) {
    // Skip loop when there is no cert compatible to key type
    if (client_ecdsa_capable || client_mldsa_capable || has_rsa_) {
      for (const auto& ctx : tls_contexts_) {
        if (consider(ctx)) {
          break;
        }
      }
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

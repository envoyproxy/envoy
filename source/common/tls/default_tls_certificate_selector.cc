#include "source/common/tls/default_tls_certificate_selector.h"

#include <algorithm>

#include "source/common/runtime/runtime_features.h"
#include "source/common/tls/utility.h"

#include "absl/algorithm/container.h"
#include "absl/container/inlined_vector.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

namespace {

// Read for each handshake, so that flipping the guard applies to existing contexts.
bool selectionV2Enabled() {
  return Runtime::runtimeFeatureEnabled("envoy.reloadable_features.tls_certificate_selection_v2");
}

} // namespace

DefaultTlsCertificateSelector::DefaultTlsCertificateSelector(
    const Ssl::ServerContextConfig& config, Ssl::TlsCertificateSelectorContext& selector_ctx)
    : server_ctx_(dynamic_cast<ServerContextImpl&>(selector_ctx)),
      tls_contexts_(selector_ctx.getTlsContexts()),
      key_preference_order_(buildSelectionOrder(true)), legacy_order_(buildSelectionOrder(false)),
      ocsp_staple_policy_(config.ocspStaplePolicy()),
      full_scan_certs_on_sni_mismatch_(config.fullScanCertsOnSNIMismatch()) {
  for (const Ssl::TlsContext& ctx : tls_contexts_) {
    has_rsa_ |= (ctx.cert_chain_ != nullptr && ctx.pkey_type_ == EVP_PKEY_RSA);
  }
  same_tls_params_ = absl::c_all_of(tls_contexts_, [this](const Ssl::TlsContext& ctx) {
    return ctx.tls_params_ == tls_contexts_.front().tls_params_;
  });
};

DefaultTlsCertificateSelector::SelectionOrder
DefaultTlsCertificateSelector::buildSelectionOrder(bool key_preference) const {
  SelectionOrder order;
  order.preference_order_.assign(tls_contexts_.begin(), tls_contexts_.end());
  std::stable_sort(order.preference_order_.begin(), order.preference_order_.end(),
                   [key_preference](const Ssl::TlsContext& a, const Ssl::TlsContext& b) {
                     return keyPreference(a, key_preference) > keyPreference(b, key_preference);
                   });
  // Populate the server names in order of preference, so that the certificates of each are too.
  for (const Ssl::TlsContext& ctx : order.preference_order_) {
    // Load DNS SAN entries and Subject Common Name as server name patterns after certificate
    // chain loaded, and populate ServerNamesMap which will be used to match SNI.
    populateServerNamesMap(ctx, key_preference, order.server_names_map_);
  }
  if (key_preference) {
    for (size_t i = 0; i < order.preference_order_.size(); ++i) {
      const Ssl::TlsContext& ctx = order.preference_order_[i];
      auto key_class =
          absl::c_find_if(order.key_classes_, [&](const std::vector<size_t>& certificates) {
            return sameKeyType(order.preference_order_[certificates.front()], ctx, key_preference);
          });
      if (key_class == order.key_classes_.end()) {
        order.key_classes_.push_back({i});
      } else {
        key_class->push_back(i);
      }
    }
  }
  return order;
}

std::pair<int, int> DefaultTlsCertificateSelector::keyPreference(const Ssl::TlsContext& ctx,
                                                                 bool key_preference) {
  const bool ecdsa = ctx.ec_group_curve_name_ != Ssl::EC_CURVE_INVALID_NID;
  if (!key_preference) {
    return {ecdsa ? 1 : 0, 0};
  }

  // The classes of keys, from least to most preferred. ECDSA with P-384 or larger curves and RSA
  // with 3072-bit or larger keys are preferred over the weaker ones, which are only used if a
  // client supports nothing else.
  enum KeyClass : int {
    WeakRsa = 1,
    OtherKeyType,
    WeakEcdsa,
    Rsa,
    Ecdsa,
  };
  KeyClass key_class;
  if (ecdsa) {
    key_class = ctx.pkey_bits_ >= 384 ? Ecdsa : WeakEcdsa;
  } else if (ctx.pkey_type_ == EVP_PKEY_RSA) {
    key_class = ctx.pkey_bits_ >= 3072 ? Rsa : WeakRsa;
  } else {
    // Ed25519, which is like P-256 in strength, or a key type without a place in the order yet.
    key_class = OtherKeyType;
  }
  // Of keys of the same class, larger ones are preferred.
  return {key_class, ctx.pkey_bits_};
}

bool DefaultTlsCertificateSelector::sameKeyType(const Ssl::TlsContext& a, const Ssl::TlsContext& b,
                                                bool key_preference) {
  return a.pkey_type_ == b.pkey_type_ && (!key_preference || a.pkey_bits_ == b.pkey_bits_);
}

void DefaultTlsCertificateSelector::populateServerNamesMap(const Ssl::TlsContext& ctx,
                                                           bool key_preference,
                                                           ServerNamesMap& server_names_map) {
  if (ctx.cert_chain_ == nullptr) {
    return;
  }

  auto populate = [&](const std::string& sn) {
    std::string sn_pattern = sn;
    if (absl::StartsWith(sn, "*.")) {
      sn_pattern = sn.substr(1);
    }
    // Multiple certs with different types of key, and with `key_preference` different sizes, are
    // allowed for one server name pattern.
    std::vector<TlsContextRef>& contexts = server_names_map[sn_pattern];
    for (const Ssl::TlsContext& existing : contexts) {
      if (sameKeyType(existing, ctx, key_preference)) {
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
  const bool client_ocsp_capable = isClientOcspCapable(ssl_client_hello);
  const bool selection_v2 = selectionV2Enabled();
  // The handshaker applies a selection as credentials, so the TLS library can select from several
  // certificates, and counts whether it staples the OCSP response of the one it selects.
  const bool credentials = selection_v2 && hasCredentials();
  if (credentials && same_tls_params_) {
    return selectCertificates(sni, client_ocsp_capable);
  }

  const Ssl::CurveNIDVector client_ecdsa_capabilities =
      server_ctx_.getClientEcdsaCapabilities(ssl_client_hello);
  const Ssl::PkeyTypeVector client_key_types =
      selection_v2 ? server_ctx_.getClientKeyTypes(ssl_client_hello) : Ssl::PkeyTypeVector{};

  auto [selected_ctx, ocsp_staple_action] = findTlsContextImpl(
      sni, client_ecdsa_capabilities, client_key_types, client_ocsp_capable, selection_v2, nullptr);

  auto stats = server_ctx_.stats();
  // With envoy.reloadable_features.tls_certificate_selection_v2, the server context counts the
  // requests.
  if (client_ocsp_capable && !selection_v2) {
    stats.ocsp_staple_requests_.inc();
  }

  switch (ocsp_staple_action) {
  case Ssl::OcspStapleAction::Staple:
    if (!credentials) {
      stats.ocsp_staple_responses_.inc();
    }
    break;
  case Ssl::OcspStapleAction::NoStaple:
    if (!credentials) {
      stats.ocsp_staple_omitted_.inc();
    }
    break;
  case Ssl::OcspStapleAction::Fail:
    stats.ocsp_staple_failed_.inc();
    return {Ssl::SelectionResult::SelectionStatus::Failed};
  case Ssl::OcspStapleAction::ClientNotCapable:
    // This happens when client does not support OCSP, do nothing.
    break;
  }

  return {Ssl::SelectionResult::SelectionStatus::Success,
          {{&selected_ctx, ocsp_staple_action == Ssl::OcspStapleAction::Staple}}};
}

Ssl::SelectionResult DefaultTlsCertificateSelector::selectCertificates(absl::string_view sni,
                                                                       bool client_ocsp_capable) {
  const SelectionOrder& order = key_preference_order_;
  std::vector<Ssl::SelectedCertificate> certificates;

  // Selects `ctx` if it adheres to the OCSP policy.
  const auto select = [&](const Ssl::TlsContext& ctx) {
    const Ssl::OcspStapleAction action =
        ocspStapleAction(ctx, client_ocsp_capable, ocsp_staple_policy_);
    if (action != Ssl::OcspStapleAction::Fail) {
      certificates.push_back({&ctx, action == Ssl::OcspStapleAction::Staple});
    }
  };
  // Selects the certificates for `server_name` that adhere to the OCSP policy, unless they are
  // selected already.
  const auto select_for_name = [&](absl::string_view server_name) {
    const auto it = order.server_names_map_.find(server_name);
    if (it == order.server_names_map_.end()) {
      return;
    }
    const size_t selected = certificates.size();
    for (const Ssl::TlsContext& ctx : it->second) {
      if (std::none_of(certificates.begin(), certificates.begin() + selected,
                       [&ctx](const Ssl::SelectedCertificate& certificate) {
                         return certificate.tls_context == &ctx;
                       })) {
        select(ctx);
      }
    }
  };

  if (!sni.empty()) {
    // The certificates for the exact server name, then for its wildcard domain, i.e. ".example.com"
    // for "www.example.com". If the client supports none of them, the handshake fails: a
    // certificate for another name would fail the client's check of the name, so a fallback
    // certificate would only delay that failure. One would also be selected when no certificate
    // matches the client's requested trust anchors, keeping the TLS library from answering with the
    // trust domains the certificates are available under, which lets the client retry with a
    // matching certificate.
    // https://datatracker.ietf.org/doc/html/rfc6125#section-6.4
    select_for_name(sni);
    const size_t pos = sni.find('.', 1);
    if (pos < sni.size() - 1 && pos != std::string::npos) {
      select_for_name(sni.substr(pos));
    }
  }
  // Without SNI, or if no certificate for the server name adheres to the OCSP policy, all the
  // certificates, but with SNI only if full_scan_certs_on_sni_mismatch is enabled, and otherwise
  // the first. Of all the certificates, the first of each type and size of key that adheres to the
  // OCSP policy is enough, as the TLS library would select no other.
  if (certificates.empty()) {
    if (sni.empty() || full_scan_certs_on_sni_mismatch_) {
      // The indexes in preference_order_ of the selected certificates, and whether to staple them.
      absl::InlinedVector<std::pair<size_t, bool>, 8> selected;
      for (const std::vector<size_t>& key_class : order.key_classes_) {
        for (const size_t i : key_class) {
          const Ssl::OcspStapleAction action = ocspStapleAction(
              order.preference_order_[i], client_ocsp_capable, ocsp_staple_policy_);
          if (action != Ssl::OcspStapleAction::Fail) {
            selected.emplace_back(i, action == Ssl::OcspStapleAction::Staple);
            break;
          }
        }
      }
      // In order of preference, as a key class is in the order of its most preferred certificate,
      // which may fail the OCSP policy.
      absl::c_sort(selected);
      for (const auto& [i, staple] : selected) {
        certificates.push_back({&order.preference_order_[i].get(), staple});
      }
    } else {
      select(tls_contexts_.front());
    }
  }

  // The server context counts the request, and whether the response is stapled is counted once
  // the TLS library selects a certificate.
  if (certificates.empty()) {
    server_ctx_.stats().ocsp_staple_failed_.inc();
    return {Ssl::SelectionResult::SelectionStatus::Failed};
  }
  return {Ssl::SelectionResult::SelectionStatus::Success, std::move(certificates)};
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
  return findTlsContextImpl(sni, client_ecdsa_capabilities, Ssl::PkeyTypeVector{EVP_PKEY_RSA},
                            client_ocsp_capable, selectionV2Enabled(), cert_matched_sni);
}

std::pair<const Ssl::TlsContext&, Ssl::OcspStapleAction>
DefaultTlsCertificateSelector::findTlsContextImpl(
    absl::string_view sni, const Ssl::CurveNIDVector& client_ecdsa_capabilities,
    const Ssl::PkeyTypeVector& client_key_types, bool client_ocsp_capable, bool key_preference,
    bool* cert_matched_sni) {
  bool unused = false;
  if (cert_matched_sni == nullptr) {
    // Avoid need for nullptr checks when this is set.
    cert_matched_sni = &unused;
  }
  const SelectionOrder& order = key_preference ? key_preference_order_ : legacy_order_;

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
    if (!key_preference) {
      return true;
    }
    return absl::c_linear_search(client_key_types, ctx.pkey_type_);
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

  auto select_first = [&]() {
    selected_ctx = &tls_contexts_[0];
    ocsp_staple_action = ocspStapleAction(*selected_ctx, client_ocsp_capable, ocsp_staple_policy_);
  };

  // The certificate to use if the client supports none of the certificates for the exact or
  // wildcard server name: the most preferred one for the exact name, or else for the wildcard
  // name, that adheres to the OCSP policy and is not ECDSA. The client's support for keys other
  // than ECDSA is inferred from the ClientHello, so a certificate for the name is used rather than
  // one for another name. ECDSA certificates for curves that the client does not support are not
  // used, as before the key preference. Without `key_preference`, the client supports every key
  // other than ECDSA, so there is nothing to fall back to.
  const Ssl::TlsContext* sni_fallback_ctx = nullptr;
  Ssl::OcspStapleAction sni_fallback_action{};

  auto select_from_map = [&](absl::string_view server_name) -> bool {
    auto it = order.server_names_map_.find(server_name);
    if (it == order.server_names_map_.end()) {
      return false;
    }
    if (select_from(it->second)) {
      return true;
    }
    if (sni_fallback_ctx != nullptr) {
      return false;
    }
    for (const Ssl::TlsContext& ctx : it->second) {
      const Ssl::OcspStapleAction action =
          ocspStapleAction(ctx, client_ocsp_capable, ocsp_staple_policy_);
      if (action != Ssl::OcspStapleAction::Fail &&
          ctx.ec_group_curve_name_ == Ssl::EC_CURVE_INVALID_NID) {
        sni_fallback_ctx = &ctx;
        sni_fallback_action = action;
        break;
      }
    }
    return false;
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
    if (!matched && sni_fallback_ctx != nullptr) {
      selected_ctx = sni_fallback_ctx;
      ocsp_staple_action = sni_fallback_action;
      matched = true;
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
    // Without `key_preference`, skip loop when there is no cert compatible to key type.
    if (key_preference || client_ecdsa_capable || has_rsa_) {
      select_from(order.preference_order_);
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

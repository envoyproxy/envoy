#include "source/common/tls/default_tls_certificate_selector.h"

#include <algorithm>
#include <iterator>

#include "envoy/extensions/transport_sockets/tls/cert_selectors/default_selector/v3/default_selector.pb.validate.h"

#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/tls/utility.h"

#include "absl/algorithm/container.h"
#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

namespace {

// Read for each handshake, so that flipping the guard applies to existing contexts.
bool keyPreferenceEnabled() {
  return Runtime::runtimeFeatureEnabled("envoy.reloadable_features.tls_certificate_key_preference");
}

// Returns the key type of an RSA key of `bits` bits: the one with the largest size that the key
// has, or OTHER if it's smaller than all of them.
DefaultTlsCertificateSelectorConfig::KeyType rsaKeyType(int bits) {
  if (bits >= 8192) {
    return DefaultTlsCertificateSelectorConfig::RSA_8192;
  }
  if (bits >= 4096) {
    return DefaultTlsCertificateSelectorConfig::RSA_4096;
  }
  if (bits >= 3072) {
    return DefaultTlsCertificateSelectorConfig::RSA_3072;
  }
  if (bits >= 2048) {
    return DefaultTlsCertificateSelectorConfig::RSA_2048;
  }
  return DefaultTlsCertificateSelectorConfig::OTHER;
}

// Returns the key type of the certificate of `ctx`, which is OTHER if it has no other value in the
// configuration.
DefaultTlsCertificateSelectorConfig::KeyType configKeyType(const Ssl::TlsContext& ctx) {
  switch (ctx.ec_group_curve_name_) {
  case Ssl::EC_CURVE_INVALID_NID:
    break;
  case NID_X9_62_prime256v1:
    return DefaultTlsCertificateSelectorConfig::ECDSA_P256;
  case NID_secp384r1:
    return DefaultTlsCertificateSelectorConfig::ECDSA_P384;
  case NID_secp521r1:
    return DefaultTlsCertificateSelectorConfig::ECDSA_P521;
  default:
    return DefaultTlsCertificateSelectorConfig::OTHER;
  }
  switch (ctx.pkey_type_) {
  case EVP_PKEY_RSA:
    return rsaKeyType(ctx.pkey_bits_);
  case EVP_PKEY_ED25519:
    return DefaultTlsCertificateSelectorConfig::ED25519;
  default:
    return DefaultTlsCertificateSelectorConfig::OTHER;
  }
}

// The default order of key types, highest priority first, as documented on the key_type_priority
// field.
constexpr DefaultTlsCertificateSelectorConfig::KeyType kDefaultKeyTypePriority[] = {
    DefaultTlsCertificateSelectorConfig::ECDSA_P521,
    DefaultTlsCertificateSelectorConfig::ECDSA_P384,
    DefaultTlsCertificateSelectorConfig::RSA_8192,
    DefaultTlsCertificateSelectorConfig::RSA_4096,
    DefaultTlsCertificateSelectorConfig::RSA_3072,
    DefaultTlsCertificateSelectorConfig::ECDSA_P256,
    DefaultTlsCertificateSelectorConfig::ED25519,
    DefaultTlsCertificateSelectorConfig::OTHER,
    DefaultTlsCertificateSelectorConfig::RSA_2048,
};
static_assert(std::size(kDefaultKeyTypePriority) ==
                  DefaultTlsCertificateSelectorConfig::KeyType_ARRAYSIZE - 1,
              "Every key type other than KEY_TYPE_UNSPECIFIED needs a place in the default order");

// Returns `configured`, followed by the key types of the default order that it doesn't list.
KeyTypePriority withDefaultKeyTypePriority(const KeyTypePriority& configured) {
  KeyTypePriority priority = configured;
  for (const DefaultTlsCertificateSelectorConfig::KeyType key_type : kDefaultKeyTypePriority) {
    if (!absl::c_linear_search(configured, key_type)) {
      priority.push_back(key_type);
    }
  }
  return priority;
}

} // namespace

DefaultTlsCertificateSelector::DefaultTlsCertificateSelector(
    const Ssl::ServerContextConfig& config, Ssl::TlsCertificateSelectorContext& selector_ctx,
    const KeyTypePriority& key_type_priority)
    : server_ctx_(dynamic_cast<ServerContextImpl&>(selector_ctx)),
      tls_contexts_(selector_ctx.getTlsContexts()),
      key_type_priority_configured_(!key_type_priority.empty()),
      key_type_priority_(withDefaultKeyTypePriority(key_type_priority)),
      key_preference_order_(buildSelectionOrder(true)), legacy_order_(buildSelectionOrder(false)),
      ocsp_staple_policy_(config.ocspStaplePolicy()),
      full_scan_certs_on_sni_mismatch_(config.fullScanCertsOnSNIMismatch()) {
  for (const Ssl::TlsContext& ctx : tls_contexts_) {
    has_rsa_ |= (ctx.cert_chain_ != nullptr && ctx.pkey_type_ == EVP_PKEY_RSA);
  }
};

DefaultTlsCertificateSelector::SelectionOrder
DefaultTlsCertificateSelector::buildSelectionOrder(bool key_preference) const {
  // Each certificate goes in the bucket of its key's place in the order, which keeps the
  // configuration order within a bucket. With `key_preference`, there's a bucket for each key type
  // of key_type_priority_. Without it, ECDSA keys go before all others.
  std::vector<std::vector<TlsContextRef>> buckets(key_preference ? key_type_priority_.size() : 2);
  for (const Ssl::TlsContext& ctx : tls_contexts_) {
    if (!key_preference) {
      buckets[ctx.ec_group_curve_name_ != Ssl::EC_CURVE_INVALID_NID ? 0 : 1].push_back(ctx);
      continue;
    }
    const auto it = absl::c_find(key_type_priority_, configKeyType(ctx));
    ASSERT(it != key_type_priority_.end());
    buckets[it - key_type_priority_.begin()].push_back(ctx);
  }

  SelectionOrder order;
  for (const std::vector<TlsContextRef>& bucket : buckets) {
    order.preference_order_.insert(order.preference_order_.end(), bucket.begin(), bucket.end());
  }
  // Populate the server names in order of preference, so that the certificates of each are too.
  for (const Ssl::TlsContext& ctx : order.preference_order_) {
    // Load DNS SAN entries and Subject Common Name as server name patterns after certificate
    // chain loaded, and populate ServerNamesMap which will be used to match SNI.
    populateServerNamesMap(ctx, key_preference, order.server_names_map_);
  }
  return order;
}

bool DefaultTlsCertificateSelector::useKeyPreference() const {
  return key_type_priority_configured_ || keyPreferenceEnabled();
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
  const Ssl::CurveNIDVector client_ecdsa_capabilities =
      server_ctx_.getClientEcdsaCapabilities(ssl_client_hello);
  const bool client_ocsp_capable = isClientOcspCapable(ssl_client_hello);
  const bool key_preference = useKeyPreference();
  const Ssl::PkeyTypeVector client_key_types =
      key_preference ? server_ctx_.getClientKeyTypes(ssl_client_hello) : Ssl::PkeyTypeVector{};

  auto [selected_ctx, ocsp_staple_action] =
      findTlsContextImpl(sni, client_ecdsa_capabilities, client_key_types, client_ocsp_capable,
                         key_preference, nullptr);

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
  return findTlsContextImpl(sni, client_ecdsa_capabilities, Ssl::PkeyTypeVector{EVP_PKEY_RSA},
                            client_ocsp_capable, useKeyPreference(), cert_matched_sni);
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

absl::StatusOr<Ssl::TlsCertificateSelectorFactoryPtr>
TlsCertificateSelectorConfigFactoryImpl::createTlsCertificateSelectorFactory(
    const Protobuf::Message& proto_config,
    Server::Configuration::GenericFactoryContext& factory_context,
    const Ssl::ServerContextConfig& config, bool) {
  const auto& selector_config =
      MessageUtil::downcastAndValidate<const DefaultTlsCertificateSelectorConfig&>(
          proto_config, factory_context.messageValidationVisitor());
  KeyTypePriority key_type_priority;
  for (const int key_type : selector_config.key_type_priority()) {
    const auto typed_key_type = static_cast<DefaultTlsCertificateSelectorConfig::KeyType>(key_type);
    if (absl::c_linear_search(key_type_priority, typed_key_type)) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Key type ", DefaultTlsCertificateSelectorConfig::KeyType_Name(typed_key_type),
          " is listed more than once in key_type_priority"));
    }
    key_type_priority.push_back(typed_key_type);
  }
  return std::make_unique<DefaultTlsCertificateSelectorFactory>(config,
                                                                std::move(key_type_priority));
}

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy

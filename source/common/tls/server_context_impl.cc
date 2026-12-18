#include "source/common/tls/server_context_impl.h"

#include <openssl/ssl.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/admin/v3/certs.pb.h"
#include "envoy/common/exception.h"
#include "envoy/common/platform.h"
#include "envoy/ssl/ssl_socket_extended_info.h"
#include "envoy/stats/scope.h"
#include "envoy/type/matcher/v3/string.pb.h"

#include "source/common/common/assert.h"
#include "source/common/common/base64.h"
#include "source/common/common/fmt.h"
#include "source/common/common/hex.h"
#include "source/common/common/utility.h"
#include "source/common/network/address_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stats/utility.h"
#include "source/common/tls/cert_compression.h"
#include "source/common/tls/cert_validator/factory.h"
#include "source/common/tls/stats.h"
#include "source/common/tls/utility.h"

#include "absl/algorithm/container.h"
#include "absl/container/node_hash_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_join.h"
#include "cert_validator/cert_validator.h"
#include "openssl/evp.h"
#include "openssl/hmac.h"
#include "openssl/pkcs12.h"
#include "openssl/rand.h"

namespace Envoy {

namespace Extensions {
namespace TransportSockets {
namespace Tls {

Ssl::CurveNIDVector getClientCurveNIDSupported(CBS& cbs) {
  Ssl::CurveNIDVector cnsv{};
  while (CBS_len(&cbs) > 0) {
    uint16_t v;
    if (!CBS_get_u16(&cbs, &v)) {
      break;
    }
    // Check for values that refer to the `sigalgs` used in TLSv1.3 negotiation (left)
    // or their equivalent curve expressed in TLSv1.2 `TLSEXT_TYPE_supported_groups`
    // present in ClientHello (right).
    if (v == SSL_SIGN_ECDSA_SECP256R1_SHA256 || v == SSL_CURVE_SECP256R1) {
      cnsv.push_back(NID_X9_62_prime256v1);
    }
    if (v == SSL_SIGN_ECDSA_SECP384R1_SHA384 || v == SSL_CURVE_SECP384R1) {
      cnsv.push_back(NID_secp384r1);
    }
    if (v == SSL_SIGN_ECDSA_SECP521R1_SHA512 || v == SSL_CURVE_SECP521R1) {
      cnsv.push_back(NID_secp521r1);
    }
  }
  return cnsv;
}

namespace {

// RFC 8446 section 4.2.1 allows a TLS 1.2 client to send supported_versions without 0x0304.
bool supportedVersionsIncludesTls13(const uint8_t* data, size_t len) {
  CBS ext, versions;
  CBS_init(&ext, data, len);
  if (!CBS_get_u8_length_prefixed(&ext, &versions) || CBS_len(&ext) != 0) {
    return false;
  }
  while (CBS_len(&versions) > 0) {
    uint16_t version;
    if (!CBS_get_u16(&versions, &version)) {
      return false;
    }
    if (version == TLS1_3_VERSION) {
      return true;
    }
  }
  return false;
}

// Sets `signature_algorithms` to the list in the signature_algorithms extension of the ClientHello.
// Returns false if the extension is absent or malformed.
bool getSignatureAlgorithms(const SSL_CLIENT_HELLO& ssl_client_hello, CBS& signature_algorithms) {
  const uint8_t* data;
  size_t len;
  if (!SSL_early_callback_ctx_extension_get(&ssl_client_hello, TLSEXT_TYPE_signature_algorithms,
                                            &data, &len)) {
    return false;
  }
  CBS ext;
  CBS_init(&ext, data, len);
  return CBS_get_u16_length_prefixed(&ext, &signature_algorithms) && CBS_len(&ext) == 0;
}

// Returns the type of the key that signs with `signature_algorithm` in a TLS 1.3 handshake, or
// EVP_PKEY_NONE if it cannot be used for that.
int tls13KeyType(uint16_t signature_algorithm) {
  switch (signature_algorithm) {
  // RFC 8446 section 4.2.3: PKCS#1 v1.5 and SHA-1 are not used for handshake signatures.
  case SSL_SIGN_RSA_PKCS1_MD5_SHA1:
  case SSL_SIGN_RSA_PKCS1_SHA1:
  case SSL_SIGN_RSA_PKCS1_SHA256:
  case SSL_SIGN_RSA_PKCS1_SHA256_LEGACY:
  case SSL_SIGN_RSA_PKCS1_SHA384:
  case SSL_SIGN_RSA_PKCS1_SHA512:
  case SSL_SIGN_ECDSA_SHA1:
    return EVP_PKEY_NONE;
  default:
    return SSL_get_signature_algorithm_key_type(signature_algorithm);
  }
}

} // namespace

int ServerContextImpl::alpnSelectCallback(const unsigned char** out, unsigned char* outlen,
                                          const unsigned char* in, unsigned int inlen) {
  // Currently this uses the standard selection algorithm in priority order.
  const uint8_t* alpn_data = parsed_alpn_protocols_.data();
  size_t alpn_data_size = parsed_alpn_protocols_.size();

  if (SSL_select_next_proto(const_cast<unsigned char**>(out), outlen, alpn_data, alpn_data_size, in,
                            inlen) != OPENSSL_NPN_NEGOTIATED) {
    return SSL_TLSEXT_ERR_NOACK;
  } else {
    return SSL_TLSEXT_ERR_OK;
  }
}

absl::StatusOr<std::unique_ptr<ServerContextImpl>>
ServerContextImpl::create(Stats::Scope& scope, const Envoy::Ssl::ServerContextConfig& config,
                          Server::Configuration::CommonFactoryContext& factory_context,
                          Ssl::ContextAdditionalInitFunc additional_init) {
  absl::Status creation_status = absl::OkStatus();
  auto ret = std::unique_ptr<ServerContextImpl>(
      new ServerContextImpl(scope, config, config.tlsCertificates(), true, factory_context,
                            additional_init, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

ServerContextImpl::ServerContextImpl(
    Stats::Scope& scope, const Envoy::Ssl::ServerContextConfig& config,
    const std::vector<std::reference_wrapper<const Ssl::TlsCertificateConfig>>& tls_certificates,
    bool add_selector, Server::Configuration::CommonFactoryContext& factory_context,
    Ssl::ContextAdditionalInitFunc additional_init, absl::Status& creation_status)
    : ContextImpl(scope, config, tls_certificates, factory_context, additional_init,
                  creation_status),
      session_ticket_keys_(config.sessionTicketKeys()),
      ocsp_staple_policy_(config.ocspStaplePolicy()) {
  if (!creation_status.ok()) {
    return;
  }

  const CertCompression::Algorithms cert_compression =
      CertCompression::enabledAlgorithms(config.certificateCompression(), /*quic=*/false);
  for (const Ssl::TlsContext& ctx : tls_contexts_) {
    CertCompression::registerAlgorithms(ctx.ssl_ctx_.get(), CertCompression::Mode::Compress,
                                        cert_compression);
  }

  // Validate certificate-level tls_params so bad values are rejected at config load rather than
  // failing every handshake. Validation happens here, and not while parsing the shared certificate
  // config, because client contexts ignore tls_params and must not be rejected for it.
  //
  // Nothing is applied to the SSL_CTX. Per-certificate params belong to the per-connection SSL
  // object, which is where they are set once a certificate has been selected. Mutating a
  // certificate's SSL_CTX would also leak its restrictions to other certificates, since
  // connections are created from tls_contexts_[0] and SSL_new snapshots the group list and version
  // bounds from it. So validation uses a throwaway SSL_CTX.
  for (const Ssl::TlsContext& ctx : tls_contexts_) {
    if (!ctx.tls_params_.has_value()) {
      continue;
    }
    const Ssl::TlsParams& params = ctx.tls_params_.value();
    const Utility::EffectiveTlsParams effective = Utility::effectiveTlsParams(
        params, ctx.provides_ciphers_and_curves_, ctx.provides_sigalgs_);
    bssl::UniquePtr<SSL_CTX> validation_ctx(SSL_CTX_new(TLS_method()));
    creation_status = Utility::validateCipherCurveAndSigalgsOnSslCtx(
        effective.cipher_suites, effective.ecdh_curves, effective.signature_algorithms,
        validation_ctx.get());
    RETURN_ONLY_IF_NOT_OK_REF(creation_status);
    if (params.compliance_policy.has_value()) {
      creation_status = Utility::applyCompliancePolicyToSslCtx(params.compliance_policy.value(),
                                                               validation_ctx.get());
      RETURN_ONLY_IF_NOT_OK_REF(creation_status);
    }
  }

  // Count the selections of each certificate, both by the certificate selector of TLS over TCP and
  // by the QUIC proof source. The counters are set before the selector is created, so that they are
  // also in the contexts of a selector that copies them.
  if (!config.capabilities().provides_certificates) {
    for (size_t i = 0; i < tls_certificates.size(); ++i) {
      tls_contexts_[i].selected_counter_ = &createCertificateSelectedCounter(
          certificateStatsScope(), tls_certificates[i].get().certificateName());
    }
  }

  // If creation failed, do not create the selector.
  if (add_selector) {
    tls_certificate_selector_ = config.tlsCertificateSelectorFactory().create(*this);
  }

  if (tls_certificates.empty() && !config.capabilities().provides_certificates &&
      !(tls_certificate_selector_ && tls_certificate_selector_->providesCertificates())) {
    creation_status =
        absl::InvalidArgumentError("Server TlsCertificates must have a certificate specified");
    return;
  }

  // First, configure the base context for ClientHello interception.
  // TODO(htuch): replace with SSL_IDENTITY when we have this as a means to do multi-cert in
  // BoringSSL.
  if (add_selector && !config.capabilities().provides_certificates) {
    SSL_CTX_set_select_certificate_cb(
        tls_contexts_[0].ssl_ctx_.get(),
        [](const SSL_CLIENT_HELLO* client_hello) -> ssl_select_cert_result_t {
          return static_cast<ServerContextImpl*>(
                     SSL_CTX_get_app_data(SSL_get_SSL_CTX(client_hello->ssl)))
              ->selectTlsContext(client_hello);
        });
  }

  // Apply the client authentication policy before hashing it for session resumption.
  if (!config.capabilities().verifies_peer_certificates) {
    for (auto& ctx : tls_contexts_) {
      SET_AND_RETURN_IF_NOT_OK(cert_validator_->addClientValidationContext(
                                   ctx.ssl_ctx_.get(), config.requireClientCertificate()),
                               creation_status);
    }
  }

  // Disable session resumption if the certificate validator can't reflect everything that affects
  // whether a peer certificate is accepted in the session context ID.
  const bool supports_session_resumption = cert_validator_->supportsSessionResumption();

  // Compute the session context ID hash. We use all the certificate identities,
  // since we should have a common ID for session resumption no matter what cert
  // is used. We do this early because it can fail.
  // TODO(kuat): TLS selectors do not support resumption, so session ID is not populated.
  if (!tls_certificates.empty()) {
    absl::StatusOr<SessionContextID> id_or_error = generateHashForSessionContextId(config);
    SET_AND_RETURN_IF_NOT_OK(id_or_error.status(), creation_status);
    // Leaving the ID unset also makes QUIC refuse resumption.
    if (supports_session_resumption) {
      session_context_id_ = *id_or_error;
    }
  }

  for (uint32_t i = 0; i < tls_contexts_.size(); ++i) {
    auto& ctx = tls_contexts_[i];

    if (!parsed_alpn_protocols_.empty() && !config.capabilities().handles_alpn_selection) {
      SSL_CTX_set_alpn_select_cb(
          ctx.ssl_ctx_.get(),
          [](SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in,
             unsigned int inlen, void* arg) -> int {
            return static_cast<ServerContextImpl*>(arg)->alpnSelectCallback(out, outlen, in, inlen);
          },
          this);
    }

    if (!config.preferClientCiphers()) {
      // Use server cipher preference based on config.
      SSL_CTX_set_options(ctx.ssl_ctx_.get(), SSL_OP_CIPHER_SERVER_PREFERENCE);
    }

    // If the handshaker handles session tickets natively, don't call
    // `SSL_CTX_set_tlsext_ticket_key_cb`.
    if (config.disableStatelessSessionResumption() || !supports_session_resumption) {
      SSL_CTX_set_options(ctx.ssl_ctx_.get(), SSL_OP_NO_TICKET);
    } else if (!session_ticket_keys_.empty() && !config.capabilities().handles_session_resumption) {
      SSL_CTX_set_tlsext_ticket_key_cb(
          ctx.ssl_ctx_.get(),
          [](SSL* ssl, uint8_t* key_name, uint8_t* iv, EVP_CIPHER_CTX* ctx, HMAC_CTX* hmac_ctx,
             int encrypt) -> int {
            ContextImpl* context_impl =
                static_cast<ContextImpl*>(SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl)));
            ServerContextImpl* server_context_impl = dynamic_cast<ServerContextImpl*>(context_impl);
            RELEASE_ASSERT(server_context_impl != nullptr, ""); // for Coverity
            return server_context_impl->sessionTicketProcess(ssl, key_name, iv, ctx, hmac_ctx,
                                                             encrypt);
          });
    }

    if (config.disableStatefulSessionResumption() || !supports_session_resumption) {
      SSL_CTX_set_session_cache_mode(ctx.ssl_ctx_.get(), SSL_SESS_CACHE_OFF);
    }

    if (config.sessionTimeout() && !config.capabilities().handles_session_resumption) {
      auto timeout = config.sessionTimeout().value().count();
      SSL_CTX_set_timeout(ctx.ssl_ctx_.get(), uint32_t(timeout));
    }

    if (session_context_id_.has_value()) {
      int rc = SSL_CTX_set_session_id_context(ctx.ssl_ctx_.get(), session_context_id_->data(),
                                              session_context_id_->size());
      RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
    }

    // tls_contexts_ is resized to be max(1, tls_certificates.size()) to it may be larger than
    // the number of certificates.
    if (i < tls_certificates.size()) {
      auto& ocsp_resp_bytes = tls_certificates[i].get().ocspStaple();
      if (ocsp_resp_bytes.empty()) {
        if (ctx.is_must_staple_) {
          creation_status =
              absl::InvalidArgumentError("OCSP response is required for must-staple certificate");
          return;
        }
        if (ocsp_staple_policy_ == Ssl::ServerContextConfig::OcspStaplePolicy::MustStaple) {
          creation_status =
              absl::InvalidArgumentError("Required OCSP response is missing from TLS context");
          return;
        }
      } else {
        auto response_or_error =
            Ocsp::OcspResponseWrapperImpl::create(ocsp_resp_bytes, factory_context_.timeSource());
        SET_AND_RETURN_IF_NOT_OK(response_or_error.status(), creation_status);
        if (!response_or_error.value()->matchesCertificate(*ctx.cert_chain_)) {
          creation_status =
              absl::InvalidArgumentError("OCSP response does not match its TLS certificate");
          return;
        }
        ctx.ocsp_response_ = std::move(response_or_error.value());
      }
    }
  }

  // Build the credentials from which the TLS library selects certificates. A credential signs
  // with the TLS library's default signing algorithms, since it doesn't inherit the signing
  // algorithms set on the SSL_CTX, by `signature_algorithms` or a compliance policy. So a context
  // that changes them, or whose handshaker provides them, gets no credentials. Nor does a context
  // whose handshaker configures the SSL_CTX, since a credential doesn't inherit what that sets on
  // the SSL_CTX's certificate either, such as a private key method or an OCSP response. All the
  // certificates of a context get credentials, or none do, so that the context selects them all
  // the same way.
  bool build_credentials =
      config.signatureAlgorithms().empty() && !config.compliancePolicy().has_value() &&
      !config.capabilities().provides_sigalgs && !config.capabilities().provides_certificates &&
      config.sslctxCb() == nullptr;
  for (size_t i = 0; build_credentials && i < tls_certificates.size(); ++i) {
    const Ssl::TlsContext& ctx = tls_contexts_[i];
    build_credentials =
        !ctx.tls_params_.has_value() || (ctx.tls_params_->signature_algorithms.empty() &&
                                         !ctx.tls_params_->compliance_policy.has_value());
  }
  for (size_t i = 0; build_credentials && i < tls_certificates.size(); ++i) {
    if (absl::Status status = tls_contexts_[i].buildCredentials(); !status.ok()) {
      // The certificates can still be selected without credentials.
      ENVOY_LOG(warn, "Selecting TLS certificates without SSL_CREDENTIAL: {}", status.message());
      for (Ssl::TlsContext& ctx : tls_contexts_) {
        ctx.credential_.reset();
        ctx.stapling_credential_.reset();
      }
      break;
    }
  }
}

namespace {

// The type of a session context ID field. The values are part of every session context ID, so
// changing one stops the resumption of the sessions that were established before.
enum class SessionContextIdField : uint8_t {
  CommonName = 1,
  DnsSubjectAltName = 2,
  UriSubjectAltName = 3,
  IpSubjectAltName = 4,
  IssuerDigest = 5,
  CertificateValidationDigest = 6,
  ServerName = 7,
  RequireClientCertificate = 8,
};

// Hashes a field of the session context ID. With prefix_type_and_length, the type and the length
// of the field precede its bytes, so that no two different sequences of fields hash the same bytes.
void updateDigestForSessionContextIdField(bssl::ScopedEVP_MD_CTX& md, bool prefix_type_and_length,
                                          SessionContextIdField field, const void* data,
                                          size_t length) {
  Utility::updateDigestForSessionIdField(md, prefix_type_and_length, static_cast<uint8_t>(field),
                                         data, length);
}

} // namespace

absl::StatusOr<ServerContextImpl::SessionContextID>
ServerContextImpl::generateHashForSessionContextId(const Envoy::Ssl::ServerContextConfig& config) {
  const bool prefix_type_and_length = Runtime::runtimeFeatureEnabled(
      "envoy.reloadable_features.unambiguous_tls_session_context_id");
  uint8_t hash_buffer[EVP_MAX_MD_SIZE];
  unsigned hash_length = 0;

  bssl::ScopedEVP_MD_CTX md;

  int rc = EVP_DigestInit(md.get(), EVP_sha256());
  RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));

  // Hash the CommonName/SANs of all the server certificates. This makes sure that sessions can only
  // be resumed to certificate(s) for the same name(s), but allows resuming to unique certs in the
  // case that different Envoy instances each have their own certs. All certificates in a
  // ServerContextImpl context are hashed together, since they all constitute a match on a filter
  // chain for resumption purposes.
  if (!capabilities_.provides_certificates) {
    for (const auto& ctx : tls_contexts_) {
      X509* cert = SSL_CTX_get0_certificate(ctx.ssl_ctx_.get());
      RELEASE_ASSERT(cert != nullptr, "TLS context should have an active certificate");
      const X509_NAME* cert_subject = X509_get_subject_name(cert);
      RELEASE_ASSERT(cert_subject != nullptr, "TLS certificate should have a subject");

      const int cn_index = X509_NAME_get_index_by_NID(cert_subject, NID_commonName, -1);
      if (cn_index >= 0) {
        const X509_NAME_ENTRY* cn_entry = X509_NAME_get_entry(cert_subject, cn_index);
        RELEASE_ASSERT(cn_entry != nullptr, "certificate subject CN should be present");

        const ASN1_STRING* cn_asn1 = X509_NAME_ENTRY_get_data(cn_entry);
        if (ASN1_STRING_length(cn_asn1) <= 0) {
          return absl::InvalidArgumentError("Invalid TLS context has an empty subject CN");
        }

        updateDigestForSessionContextIdField(
            md, prefix_type_and_length, SessionContextIdField::CommonName,
            ASN1_STRING_get0_data(cn_asn1), ASN1_STRING_length(cn_asn1));
      }

      unsigned san_count = 0;
      bssl::UniquePtr<GENERAL_NAMES> san_names(static_cast<GENERAL_NAMES*>(
          X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr)));

      if (san_names != nullptr) {
        for (const GENERAL_NAME* san : san_names.get()) {
          switch (san->type) {
          case GEN_IPADD:
            updateDigestForSessionContextIdField(
                md, prefix_type_and_length, SessionContextIdField::IpSubjectAltName,
                ASN1_STRING_get0_data(san->d.iPAddress), ASN1_STRING_length(san->d.iPAddress));
            ++san_count;
            break;
          case GEN_DNS:
            updateDigestForSessionContextIdField(
                md, prefix_type_and_length, SessionContextIdField::DnsSubjectAltName,
                ASN1_STRING_get0_data(san->d.dNSName), ASN1_STRING_length(san->d.dNSName));
            ++san_count;
            break;
          case GEN_URI:
            updateDigestForSessionContextIdField(
                md, prefix_type_and_length, SessionContextIdField::UriSubjectAltName,
                ASN1_STRING_get0_data(san->d.uniformResourceIdentifier),
                ASN1_STRING_length(san->d.uniformResourceIdentifier));
            ++san_count;
            break;
          }
        }
      }

      // It's possible that the certificate doesn't have a subject, but
      // does have SANs. Make sure that we have one or the other.
      if (cn_index < 0 && san_count == 0) {
        return absl::InvalidArgumentError(
            "Invalid TLS context has neither subject CN nor SAN names");
      }

      rc = X509_NAME_digest(X509_get_issuer_name(cert), EVP_sha256(), hash_buffer, &hash_length);
      RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
      RELEASE_ASSERT(hash_length == SHA256_DIGEST_LENGTH,
                     fmt::format("invalid SHA256 hash length {}", hash_length));

      updateDigestForSessionContextIdField(md, prefix_type_and_length,
                                           SessionContextIdField::IssuerDigest, hash_buffer,
                                           hash_length);
    }
  }

  if (prefix_type_and_length) {
    // The certificate validator hashes settings of varying length, so its digest is one field.
    bssl::ScopedEVP_MD_CTX validation_md;
    rc = EVP_DigestInit(validation_md.get(), EVP_sha256());
    RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
    cert_validator_->updateDigestForSessionId(validation_md, hash_buffer, hash_length);
    rc = EVP_DigestFinal(validation_md.get(), hash_buffer, &hash_length);
    RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
    updateDigestForSessionContextIdField(md, prefix_type_and_length,
                                         SessionContextIdField::CertificateValidationDigest,
                                         hash_buffer, hash_length);
  } else {
    cert_validator_->updateDigestForSessionId(md, hash_buffer, hash_length);
  }

  // Hash whether a client certificate is required, so that a session established without a client
  // certificate cannot be resumed after a client certificate becomes required.
  if (Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.tls_session_context_id_covers_client_validation")) {
    const bool require_client_certificate = config.requireClientCertificate();
    updateDigestForSessionContextIdField(
        md, prefix_type_and_length, SessionContextIdField::RequireClientCertificate,
        &require_client_certificate, sizeof(require_client_certificate));
  }

  // Hash configured SNIs for this context, so that sessions cannot be resumed across different
  // filter chains, even when using the same server certificate.
  for (const auto& name : config.serverNames()) {
    updateDigestForSessionContextIdField(
        md, prefix_type_and_length, SessionContextIdField::ServerName, name.data(), name.size());
  }

  SessionContextID session_id;

  // Ensure that the output size of the hash we are using is no greater than
  // TLS session ID length that we want to generate.
  static_assert(session_id.size() == SHA256_DIGEST_LENGTH, "hash size mismatch");
  static_assert(session_id.size() == SSL_MAX_SSL_SESSION_ID_LENGTH, "TLS session ID size mismatch");

  rc = EVP_DigestFinal(md.get(), session_id.data(), &hash_length);
  RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
  RELEASE_ASSERT(hash_length == session_id.size(),
                 "SHA256 hash length must match TLS Session ID size");

  return session_id;
}

int ServerContextImpl::sessionTicketProcess(SSL*, uint8_t* key_name, uint8_t* iv,
                                            EVP_CIPHER_CTX* ctx, HMAC_CTX* hmac_ctx, int encrypt) {
  const EVP_MD* hmac = EVP_sha256();
  const EVP_CIPHER* cipher = EVP_aes_256_cbc();

  if (encrypt == 1) {
    // Encrypt
    // A certificate selector can switch the handshake to a context without keys, which sends no
    // ticket.
    if (session_ticket_keys_.empty()) {
      return 0;
    }

    const Envoy::Ssl::ServerContextConfig::SessionTicketKey& key = session_ticket_keys_.front();

    static_assert(std::tuple_size<decltype(key.name_)>::value == SSL_TICKET_KEY_NAME_LEN,
                  "Expected key.name length");
    std::copy_n(key.name_.begin(), SSL_TICKET_KEY_NAME_LEN, key_name);

    const int rc = RAND_bytes(iv, EVP_CIPHER_iv_length(cipher));
    ASSERT(rc);

    // This RELEASE_ASSERT is logically a static_assert, but we can't actually get
    // EVP_CIPHER_key_length(cipher) at compile-time
    RELEASE_ASSERT(key.aes_key_.size() == EVP_CIPHER_key_length(cipher), "");
    if (!EVP_EncryptInit_ex(ctx, cipher, nullptr, key.aes_key_.data(), iv)) {
      return -1;
    }

    if (!HMAC_Init_ex(hmac_ctx, key.hmac_key_.data(), key.hmac_key_.size(), hmac, nullptr)) {
      return -1;
    }

    return 1; // success
  } else {
    // Decrypt
    bool is_enc_key = true; // first element is the encryption key
    for (const Envoy::Ssl::ServerContextConfig::SessionTicketKey& key : session_ticket_keys_) {
      static_assert(std::tuple_size<decltype(key.name_)>::value == SSL_TICKET_KEY_NAME_LEN,
                    "Expected key.name length");
      if (std::equal(key.name_.begin(), key.name_.end(), key_name)) {
        if (!HMAC_Init_ex(hmac_ctx, key.hmac_key_.data(), key.hmac_key_.size(), hmac, nullptr)) {
          return -1;
        }

        RELEASE_ASSERT(key.aes_key_.size() == EVP_CIPHER_key_length(cipher), "");
        if (!EVP_DecryptInit_ex(ctx, cipher, nullptr, key.aes_key_.data(), iv)) {
          return -1;
        }

        // If our current encryption was not the decryption key, renew
        return is_enc_key ? 1  // success; do not renew
                          : 2; // success: renew key
      }
      is_enc_key = false;
    }

    return 0; // decryption failed
  }
}

// Returns a list of client capabilities for ECDSA curves as NIDs. An empty vector indicates
// a client that is unable to handle ECDSA.
Ssl::CurveNIDVector
ServerContextImpl::getClientEcdsaCapabilities(const SSL_CLIENT_HELLO& ssl_client_hello) const {
  CBS client_hello;
  CBS_init(&client_hello, ssl_client_hello.client_hello, ssl_client_hello.client_hello_len);

  // This is the TLSv1.3 case (TLSv1.2 on the wire and the supported_versions extensions present).
  // We just need to look at signature algorithms.
  const uint16_t client_version = ssl_client_hello.version;
  if (client_version == TLS1_2_VERSION && tls_max_version_ == TLS1_3_VERSION) {
    // If the supported_versions extension lists TLS 1.3, the client can negotiate it and just
    // checking the signature_algorithms is sufficient.
    const uint8_t* supported_versions_data;
    size_t supported_versions_len;
    if (SSL_early_callback_ctx_extension_get(&ssl_client_hello, TLSEXT_TYPE_supported_versions,
                                             &supported_versions_data, &supported_versions_len) &&
        (!Runtime::runtimeFeatureEnabled(
             "envoy.reloadable_features.tls_ecdsa_selection_check_supported_versions") ||
         supportedVersionsIncludesTls13(supported_versions_data, supported_versions_len))) {
      CBS signature_algorithms;
      if (!getSignatureAlgorithms(ssl_client_hello, signature_algorithms)) {
        return Ssl::CurveNIDVector{};
      }
      return getClientCurveNIDSupported(signature_algorithms);
    }
  }

  // Otherwise we are < TLSv1.3 and need to look at both the curves in the supported_groups for
  // ECDSA and also for a compatible cipher suite. https://tools.ietf.org/html/rfc4492#section-5.1.1
  const uint8_t* curvelist_data;
  size_t curvelist_len;
  if (!SSL_early_callback_ctx_extension_get(&ssl_client_hello, TLSEXT_TYPE_supported_groups,
                                            &curvelist_data, &curvelist_len)) {
    return Ssl::CurveNIDVector{};
  }

  CBS curvelist;
  CBS_init(&curvelist, curvelist_data, curvelist_len);

  Ssl::CurveNIDVector client_capabilities = getClientCurveNIDSupported(curvelist);
  // if we haven't got any curves in common with the client, return empty CurveNIDVector.
  if (client_capabilities.empty()) {
    return Ssl::CurveNIDVector{};
  }

  // The client must have offered an ECDSA ciphersuite that we like.
  CBS cipher_suites;
  CBS_init(&cipher_suites, ssl_client_hello.cipher_suites, ssl_client_hello.cipher_suites_len);

  while (CBS_len(&cipher_suites) > 0) {
    uint16_t cipher_id;
    if (!CBS_get_u16(&cipher_suites, &cipher_id)) {
      return Ssl::CurveNIDVector{};
    }
    // All tls_context_ share the same set of enabled ciphers, so we can just look at the base
    // context. Per-certificate cipher_suites are applied to the per-connection SSL object after
    // selection, so they are not considered here; see the TODO in getClientKeyTypes().
    const SSL_CIPHER* cipher = tls_contexts_[0].getEnabledCipher(cipher_id, client_version);
    if (cipher != nullptr && SSL_CIPHER_get_auth_nid(cipher) == NID_auth_ecdsa) {
      return client_capabilities;
    }
  }

  return Ssl::CurveNIDVector{};
}

Ssl::PkeyTypeVector
ServerContextImpl::getClientKeyTypes(const SSL_CLIENT_HELLO& ssl_client_hello) const {
  Ssl::PkeyTypeVector key_types;
  CBS signature_algorithms;
  const bool has_signature_algorithms =
      getSignatureAlgorithms(ssl_client_hello, signature_algorithms);
  uint16_t signature_algorithm;

  // A ClientHello that offers TLS 1.3 has the TLS 1.2 legacy version and lists TLS 1.3 in the
  // supported_versions extension.
  const uint8_t* supported_versions_data;
  size_t supported_versions_len;
  if (ssl_client_hello.version == TLS1_2_VERSION && tls_max_version_ == TLS1_3_VERSION &&
      SSL_early_callback_ctx_extension_get(&ssl_client_hello, TLSEXT_TYPE_supported_versions,
                                           &supported_versions_data, &supported_versions_len) &&
      supportedVersionsIncludesTls13(supported_versions_data, supported_versions_len)) {
    // TLS 1.3 requires signature_algorithms to authenticate with a certificate, so without it the
    // client supports no key.
    while (has_signature_algorithms && CBS_get_u16(&signature_algorithms, &signature_algorithm)) {
      const int key_type = tls13KeyType(signature_algorithm);
      if (key_type != EVP_PKEY_NONE && key_type != EVP_PKEY_EC &&
          !absl::c_linear_search(key_types, key_type)) {
        key_types.push_back(key_type);
      }
    }
    return key_types;
  }

  // Before TLS 1.3, the cipher suite tells the type of the key. An RSA key also needs a signature
  // algorithm that the client offers, or before TLS 1.2 or without signature_algorithms, SHA-1
  // (RFC 5246 section 7.4.1.4.1). RSA key exchange, which signs nothing, is not an exception, so
  // that the selection is the same with OpenSSL.
  bool rsa_signature = ssl_client_hello.version < TLS1_2_VERSION || !has_signature_algorithms;
  while (!rsa_signature && CBS_get_u16(&signature_algorithms, &signature_algorithm)) {
    // The legacy code point of PKCS#1 v1.5 with SHA-256 is only for TLS 1.3.
    rsa_signature = signature_algorithm != SSL_SIGN_RSA_PKCS1_SHA256_LEGACY &&
                    SSL_get_signature_algorithm_key_type(signature_algorithm) == EVP_PKEY_RSA;
  }
  if (!rsa_signature) {
    return key_types;
  }
  CBS cipher_suites;
  CBS_init(&cipher_suites, ssl_client_hello.cipher_suites, ssl_client_hello.cipher_suites_len);
  uint16_t cipher_id;
  while (CBS_get_u16(&cipher_suites, &cipher_id)) {
    // As in getClientEcdsaCapabilities(), only the ciphers of the base context are checked.
    // TODO(ggreenway): also check the cipher suites of each certificate, which its tls_params can
    // override, here and in getClientEcdsaCapabilities(), before
    // envoy.reloadable_features.tls_certificate_selection_v2 is enabled by default.
    const SSL_CIPHER* cipher =
        tls_contexts_[0].getEnabledCipher(cipher_id, ssl_client_hello.version);
    if (cipher != nullptr && SSL_CIPHER_get_auth_nid(cipher) == NID_auth_rsa) {
      key_types.push_back(EVP_PKEY_RSA);
      break;
    }
  }
  return key_types;
}

bool isClientOcspCapable(const SSL_CLIENT_HELLO& ssl_client_hello) {
  const uint8_t* status_request_data;
  size_t status_request_len;
  if (SSL_early_callback_ctx_extension_get(&ssl_client_hello, TLSEXT_TYPE_status_request,
                                           &status_request_data, &status_request_len)) {
    return true;
  }

  return false;
}

std::pair<const Ssl::TlsContext&, Ssl::OcspStapleAction>
ServerContextImpl::findTlsContext(absl::string_view sni,
                                  const Ssl::CurveNIDVector& client_ecdsa_capabilities,
                                  bool client_ocsp_capable, bool* cert_matched_sni) {
  ASSERT(tls_certificate_selector_ != nullptr);
  return tls_certificate_selector_->findTlsContext(sni, client_ecdsa_capabilities,
                                                   client_ocsp_capable, cert_matched_sni);
}

enum ssl_select_cert_result_t
ServerContextImpl::selectTlsContext(const SSL_CLIENT_HELLO* ssl_client_hello) {
  ASSERT(tls_certificate_selector_ != nullptr);

  auto* extended_socket_info = reinterpret_cast<Envoy::Ssl::SslExtendedSocketInfo*>(
      SSL_get_ex_data(ssl_client_hello->ssl, ContextImpl::sslExtendedSocketInfoIndex()));

  auto selection_result = extended_socket_info->certificateSelectionResult();
  switch (selection_result) {
  case Ssl::CertificateSelectionStatus::NotStarted:
    // continue
    break;

  case Ssl::CertificateSelectionStatus::Pending:
    ENVOY_LOG(trace, "already waiting certificate");
    return ssl_select_cert_retry;

  case Ssl::CertificateSelectionStatus::Successful:
    ENVOY_LOG(trace, "wait certificate success");
    return ssl_select_cert_success;

  default:
    ENVOY_LOG(trace, "wait certificate failed");
    return ssl_select_cert_error;
  }

  ENVOY_LOG(trace, "TLS context selection result: {}, before selectTlsContext",
            static_cast<int>(selection_result));

  // With the TLS library selecting certificates, OCSP stapling requests are counted here for any
  // certificate selector, and whether the response was stapled once the TLS library selects one.
  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.tls_certificate_selection_v2") &&
      isClientOcspCapable(*ssl_client_hello)) {
    stats_.ocsp_staple_requests_.inc();
  }

  const auto result = tls_certificate_selector_->selectTlsContext(
      *ssl_client_hello, extended_socket_info->createCertificateSelectionCallback());

  ENVOY_LOG(trace,
            "TLS context selection result: {}, after selectTlsContext, selection result status: {}",
            static_cast<int>(extended_socket_info->certificateSelectionResult()),
            static_cast<int>(result.status));
  ASSERT(extended_socket_info->certificateSelectionResult() ==
             Ssl::CertificateSelectionStatus::Pending,
         "invalid selection result");

  extended_socket_info->setCertSelectionHandle(std::move(result.handle));
  switch (result.status) {
  case Ssl::SelectionResult::SelectionStatus::Success:
    extended_socket_info->onCertificateSelectionCompleted(result.certificates, false);
    return extended_socket_info->certificateSelectionResult() ==
                   Ssl::CertificateSelectionStatus::Successful
               ? ssl_select_cert_success
               : ssl_select_cert_error;
  case Ssl::SelectionResult::SelectionStatus::Pending:
    return ssl_select_cert_retry;
  case Ssl::SelectionResult::SelectionStatus::Failed:
    extended_socket_info->onCertificateSelectionCompleted({}, false);
    return ssl_select_cert_error;
  }
  PANIC_DUE_TO_CORRUPT_ENUM;
}

absl::StatusOr<Ssl::ServerContextSharedPtr> ServerContextFactoryImpl::createServerContext(
    Stats::Scope& scope, const Envoy::Ssl::ServerContextConfig& config,
    Server::Configuration::CommonFactoryContext& factory_context,
    Ssl::ContextAdditionalInitFunc additional_init) {
  return ServerContextImpl::create(scope, config, factory_context, std::move(additional_init));
}

REGISTER_FACTORY(ServerContextFactoryImpl, ServerContextFactory);

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy

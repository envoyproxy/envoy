#include "source/common/tls/context_impl.h"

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

#include "absl/container/node_hash_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_join.h"
#include "cert_validator/cert_validator.h"
#include "openssl/crypto.h"
#include "openssl/evp.h"
#include "openssl/hmac.h"
#include "openssl/pkcs12.h"
#include "openssl/rand.h"

namespace Envoy {
namespace {

void logSslErrorChain() {
  while (uint64_t err = ERR_get_error()) {
    ENVOY_LOG_MISC(debug, "SSL error: {}:{}:{}:{}", err,
                   absl::NullSafeStringView(ERR_lib_error_string(err)),
                   absl::NullSafeStringView(ERR_func_error_string(err)), ERR_GET_REASON(err),
                   absl::NullSafeStringView(ERR_reason_error_string(err)));
  }
}

} // namespace

namespace Extensions {
namespace TransportSockets {
namespace Tls {

int ContextImpl::sslExtendedSocketInfoIndex() {
  CONSTRUCT_ON_FIRST_USE(int, []() -> int {
    int ssl_context_index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    RELEASE_ASSERT(ssl_context_index >= 0, "");
    return ssl_context_index;
  }());
}

ContextImpl::ContextImpl(
    Stats::Scope& scope, const Envoy::Ssl::ContextConfig& config,
    const std::vector<std::reference_wrapper<const Ssl::TlsCertificateConfig>>& tls_certificates,
    Server::Configuration::CommonFactoryContext& factory_context,
    Ssl::ContextAdditionalInitFunc additional_init, absl::Status& creation_status)
    : certificate_stats_scope_(
          Runtime::runtimeFeatureEnabled("envoy.reloadable_features.tls_certificate_stats_scope")
              ? scope.createScope("")
              : nullptr),
      scope_(scope), stats_(generateSslStats(scope)), factory_context_(factory_context),
      tls_max_version_(config.maxProtocolVersion()),
      builtin_stat_names_(getTlsBuiltinStatNames(factory_context)),
      capabilities_(config.capabilities()), tls_keylog_local_(config.tlsKeyLogLocal()),
      tls_keylog_remote_(config.tlsKeyLogRemote()) {

  auto cert_validator_name = getCertValidatorName(config.certificateValidationContext());
  auto cert_validator_factory =
      Registry::FactoryRegistry<CertValidatorFactory>::getFactory(cert_validator_name);

  if (!cert_validator_factory) {
    creation_status = absl::InvalidArgumentError(
        absl::StrCat("Failed to get certificate validator factory for ", cert_validator_name));
    return;
  }

  // Validators only use the scope for the stats of their CA certificates.
  auto validator_or_error = cert_validator_factory->createCertValidator(
      config.certificateValidationContext(), stats_, factory_context_, certificateStatsScope());
  SET_AND_RETURN_IF_NOT_OK(validator_or_error.status(), creation_status);
  cert_validator_ = std::move(*validator_or_error);

  tls_contexts_.resize(std::max(static_cast<size_t>(1), tls_certificates.size()));

  std::vector<SSL_CTX*> ssl_contexts(tls_contexts_.size());
  for (size_t i = 0; i < tls_contexts_.size(); i++) {
    auto& ctx = tls_contexts_[i];
    ctx.ssl_ctx_.reset(SSL_CTX_new(TLS_method()));
    ssl_contexts[i] = ctx.ssl_ctx_.get();

    int rc = SSL_CTX_set_app_data(ctx.ssl_ctx_.get(), this);
    RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
    SSL_CTX_set_info_callback(ctx.ssl_ctx_.get(), infoCallback);

    ctx.provides_ciphers_and_curves_ = capabilities_.provides_ciphers_and_curves;
    ctx.provides_sigalgs_ = capabilities_.provides_sigalgs;
    if (i < tls_certificates.size()) {
      if (const Ssl::TlsParams* params = tls_certificates[i].get().tlsParams(); params != nullptr) {
        ctx.tls_params_ = *params;
        using TlsProto = envoy::extensions::transport_sockets::tls::v3::TlsParameters;
        if (params->compliance_policy.has_value() &&
            params->compliance_policy.value() == TlsProto::FIPS_202205 && !FIPS_mode()) {
          ENVOY_LOG(warn, "Per-certificate FIPS conformance policy applied on a non-FIPS build");
        }
        // Cross-validate cert-level min and max against the context floor and ceiling. A cert-only
        // override of one bound is merged with the inherited context bound here, where both values
        // are available as resolved version constants.
        const unsigned ctx_min = config.minProtocolVersion();
        const unsigned ctx_max = config.maxProtocolVersion();
        const unsigned cert_min =
            params->min_protocol_version != TlsProto::TLS_AUTO
                ? Utility::tlsVersionFromProto(params->min_protocol_version, ctx_min)
                : ctx_min;
        const unsigned cert_max =
            params->max_protocol_version != TlsProto::TLS_AUTO
                ? Utility::tlsVersionFromProto(params->max_protocol_version, ctx_max)
                : ctx_max;
        if (cert_min > cert_max) {
          creation_status = absl::InvalidArgumentError(
              "Per-certificate tls_params: effective min protocol version exceeds effective max "
              "(considering inherited context bounds)");
          return;
        }
      }
    }

    rc = SSL_CTX_set_min_proto_version(ctx.ssl_ctx_.get(), config.minProtocolVersion());
    RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));

    rc = SSL_CTX_set_max_proto_version(ctx.ssl_ctx_.get(), config.maxProtocolVersion());
    RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));

    // Caps the plaintext of every record sent, handshake messages included.
    if (const std::optional<uint32_t> max_send_fragment = config.maxSendFragment();
        max_send_fragment.has_value()) {
      rc = SSL_CTX_set_max_send_fragment(ctx.ssl_ctx_.get(), max_send_fragment.value());
      RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
    }

    if (!capabilities_.provides_ciphers_and_curves || !capabilities_.provides_sigalgs) {
      creation_status = Utility::validateCipherCurveAndSigalgsOnSslCtx(
          capabilities_.provides_ciphers_and_curves ? "" : config.cipherSuites(),
          capabilities_.provides_ciphers_and_curves ? "" : config.ecdhCurves(),
          capabilities_.provides_sigalgs ? "" : config.signatureAlgorithms(), ctx.ssl_ctx_.get());
      RETURN_ONLY_IF_NOT_OK_REF(creation_status);
    }

    // Register certificate compression algorithms to reduce TLS handshake size (RFC 8879).
    // Priority: brotli > zlib (brotli generally provides best compression for certs).
    if (Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.tls_certificate_compression_brotli")) {
      CertCompression::registerBrotli(ctx.ssl_ctx_.get());
      CertCompression::registerZlib(ctx.ssl_ctx_.get());
    }
  }

  auto verify_mode_or_error = cert_validator_->initializeSslContexts(
      ssl_contexts, config.capabilities().provides_certificates, certificateStatsScope());
  SET_AND_RETURN_IF_NOT_OK(verify_mode_or_error.status(), creation_status);
  auto verify_mode = verify_mode_or_error.value();

  if (!capabilities_.verifies_peer_certificates) {
    for (auto ctx : ssl_contexts) {
      if (verify_mode != SSL_VERIFY_NONE) {
        // TODO(danzh) Envoy's use of SSL_VERIFY_NONE does not quite match the actual semantics as
        // a client. As a client, SSL_VERIFY_NONE means to verify the certificate (which will fail
        // without trust anchors), save the result in the session ticket, but otherwise continue
        // with the handshake. But Envoy actually wants it to accept all certificates. The
        // disadvantage of using SSL_VERIFY_NONE is that it records the verify_result, which Envoy
        // never queries but gets saved in session tickets, and tries to find an anchor that isn't
        // there. And also it differs from server side behavior of SSL_VERIFY_NONE which won't
        // even request client certs. So, instead, we should configure a callback to skip
        // validation and always supply the callback to boring SSL.
        SSL_CTX_set_custom_verify(ctx, verify_mode, customVerifyCallback);
        SSL_CTX_set_reverify_on_resume(ctx, /*reverify_on_resume_enabled)=*/1);
      }
    }
  }

  const bool fips_mode = FIPS_mode();

  if (fips_mode) {
    if (!capabilities_.is_fips_compliant) {
      creation_status = absl::InvalidArgumentError(
          "Can't load a FIPS noncompliant custom handshaker while running in FIPS compliant mode.");
      return;
    }
  }

  // Share parsed certificate material across contexts referencing identical PEM,
  // so a cluster carrying a distinct certificate per endpoint - or a resend of
  // such a cluster - parses each distinct certificate only once. Null caches
  // select the per-context parse.
  CertChainCache* cert_chain_cache = nullptr;
  PrivateKeyCache* private_key_cache = nullptr;
  std::shared_ptr<CertChainCache> cert_chain_cache_holder;
  std::shared_ptr<PrivateKeyCache> private_key_cache_holder;
  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.cache_parsed_tls_certificates")) {
    cert_chain_cache_holder = getCertChainCache(factory_context.singletonManager());
    private_key_cache_holder = getPrivateKeyCache(factory_context.singletonManager());
    cert_chain_cache = cert_chain_cache_holder.get();
    private_key_cache = private_key_cache_holder.get();
  }

  if (!capabilities_.provides_certificates) {
    for (uint32_t i = 0; i < tls_certificates.size(); ++i) {
      auto& ctx = tls_contexts_[i];
      // Load certificate chain.
      const auto& tls_certificate = tls_certificates[i].get();
      if (!tls_certificate.pkcs12().empty()) {
        creation_status = ctx.loadPkcs12(tls_certificate.pkcs12(), tls_certificate.pkcs12Path(),
                                         tls_certificate.password(), fips_mode);
      } else {
        creation_status =
            ctx.loadCertificateChain(tls_certificate.certificateChain(),
                                     tls_certificate.certificateChainPath(), cert_chain_cache);
      }
      if (!creation_status.ok()) {
        return;
      }

      // Create and set the certificate expiration gauge.
      ctx.certificate_name_ = tls_certificate.certificateName();
      Stats::Gauge& expiration_gauge =
          Extensions::TransportSockets::Tls::createCertificateExpirationGauge(
              certificateStatsScope(), ctx.certificate_name_);
      expiration_gauge.set(Utility::getExpirationUnixTime(ctx.cert_chain_.get()).count());

      // The must staple extension means the certificate promises to carry
      // with it an OCSP staple. https://tools.ietf.org/html/rfc7633#section-6
      constexpr absl::string_view tls_feature_ext = "1.3.6.1.5.5.7.1.24";
      constexpr absl::string_view must_staple_ext_value = "\x30\x3\x02\x01\x05";
      auto must_staple = Utility::getCertificateExtensionValue(*ctx.cert_chain_, tls_feature_ext);
      if (must_staple == must_staple_ext_value) {
        ctx.is_must_staple_ = true;
      }

      bssl::UniquePtr<EVP_PKEY> public_key(X509_get_pubkey(ctx.cert_chain_.get()));
      const int pkey_id = EVP_PKEY_id(public_key.get());
      ctx.pkey_type_ = pkey_id;
      ctx.pkey_bits_ = EVP_PKEY_bits(public_key.get());
      switch (pkey_id) {
      case EVP_PKEY_EC: {
        // We only support P-256, P-384 or P-521 ECDSA today.
        const EC_KEY* ecdsa_public_key = EVP_PKEY_get0_EC_KEY(public_key.get());
        // Since we checked the key type above, this should be valid.
        ASSERT(ecdsa_public_key != nullptr);
        const EC_GROUP* ecdsa_group = EC_KEY_get0_group(ecdsa_public_key);
        const int ec_group_curve_name = EC_GROUP_get_curve_name(ecdsa_group);
        if (ecdsa_group == nullptr ||
            (ec_group_curve_name != NID_X9_62_prime256v1 && ec_group_curve_name != NID_secp384r1 &&
             ec_group_curve_name != NID_secp521r1)) {
          creation_status = absl::InvalidArgumentError(
              fmt::format("Failed to load certificate chain from {}, only P-256, "
                          "P-384 or P-521 ECDSA certificates are supported",
                          ctx.cert_chain_file_path_));
          return;
        }
        ctx.ec_group_curve_name_ = ec_group_curve_name;
      } break;
      case EVP_PKEY_RSA: {
        // We require RSA certificates with 2048-bit or larger keys.
        const RSA* rsa_public_key = EVP_PKEY_get0_RSA(public_key.get());
        // Since we checked the key type above, this should be valid.
        ASSERT(rsa_public_key != nullptr);
        const unsigned rsa_key_length = RSA_bits(rsa_public_key);
        if (fips_mode) {
          if (rsa_key_length != 2048 && rsa_key_length != 3072 && rsa_key_length != 4096) {
            creation_status = absl::InvalidArgumentError(
                fmt::format("Failed to load certificate chain from {}, only RSA certificates with "
                            "2048-bit, 3072-bit or 4096-bit keys are supported in FIPS mode",
                            ctx.cert_chain_file_path_));
            return;
          }
        } else {
          if (rsa_key_length < 2048) {
            creation_status = absl::InvalidArgumentError(
                fmt::format("Failed to load certificate chain from {}, only RSA "
                            "certificates with 2048-bit or larger keys are supported",
                            ctx.cert_chain_file_path_));
            return;
          }
        }
      } break;
      default:
        if (fips_mode) {
          creation_status = absl::InvalidArgumentError(
              fmt::format("Failed to load certificate chain from {}, only RSA and "
                          "ECDSA certificates are supported in FIPS mode",
                          ctx.cert_chain_file_path_));
          return;
        }
      }

      Envoy::Ssl::PrivateKeyMethodProviderSharedPtr private_key_method_provider =
          tls_certificate.privateKeyMethod();
      // We either have a private key or a BoringSSL private key method provider.
      if (private_key_method_provider) {
        ctx.private_key_method_provider_ = private_key_method_provider;
        // The provider has a reference to the private key method for the context lifetime.
        Ssl::BoringSslPrivateKeyMethodSharedPtr private_key_method =
            private_key_method_provider->getBoringSslPrivateKeyMethod();
        if (private_key_method == nullptr) {
          creation_status = absl::InvalidArgumentError(
              fmt::format("Failed to get BoringSSL private key method from provider"));
          return;
        }
        if (fips_mode) {
          if (!ctx.private_key_method_provider_->checkFips()) {
            creation_status = absl::InvalidArgumentError(fmt::format(
                "Private key method doesn't support FIPS mode with current parameters"));
            return;
          }
        }
        SSL_CTX_set_private_key_method(ctx.ssl_ctx_.get(), private_key_method.get());
      } else if (!tls_certificate.privateKey().empty()) {
        // Load private key.
        creation_status =
            ctx.loadPrivateKey(tls_certificate.privateKey(), tls_certificate.privateKeyPath(),
                               tls_certificate.password(), fips_mode, private_key_cache);
        if (!creation_status.ok()) {
          return;
        }
      }

      if (additional_init != nullptr) {
        SET_AND_RETURN_IF_NOT_OK(additional_init(ctx, tls_certificate), creation_status);
      }
    }
  }

  parsed_alpn_protocols_ = parseAlpnProtocols(config.alpnProtocols(), creation_status);
  RETURN_ONLY_IF_NOT_OK_REF(creation_status);

  // As late as possible, run the custom SSL_CTX configuration callback on each
  // SSL_CTX, if set.
  if (auto sslctx_cb = config.sslctxCb(); sslctx_cb) {
    for (Ssl::TlsContext& ctx : tls_contexts_) {
      sslctx_cb(ctx.ssl_ctx_.get());
    }
  }

  if (!config.tlsKeyLogPath().empty()) {
    ENVOY_LOG(debug, "Enable tls key log");
    auto file_or_error = config.accessLogManager().createAccessLog(
        Filesystem::FilePathAndType{Filesystem::DestinationType::File, config.tlsKeyLogPath()});
    SET_AND_RETURN_IF_NOT_OK(file_or_error.status(), creation_status);
    tls_keylog_file_ = file_or_error.value();
    for (auto& context : tls_contexts_) {
      SSL_CTX* ctx = context.ssl_ctx_.get();
      ASSERT(ctx != nullptr);
      SSL_CTX_set_keylog_callback(ctx, keylogCallback);
    }
  }

  // Compliance policy must be applied last to have a defined behavior.
  if (const auto policy = config.compliancePolicy(); policy.has_value()) {
    using TlsProto = envoy::extensions::transport_sockets::tls::v3::TlsParameters;
    if (policy.value() == TlsProto::FIPS_202205 && !fips_mode) {
      ENVOY_LOG(warn, "FIPS conformance policy applied on a non-FIPS build");
    }
    creation_status = setCompliancePolicy(policy.value());
    if (!creation_status.ok()) {
      return;
    }
  }
}

absl::Status ContextImpl::setCompliancePolicy(
    envoy::extensions::transport_sockets::tls::v3::TlsParameters::CompliancePolicy policy) {
  for (auto& tls_context : tls_contexts_) {
    RETURN_IF_NOT_OK(Utility::applyCompliancePolicyToSslCtx(policy, tls_context.ssl_ctx_.get()));
  }

  return absl::OkStatus();
}

void ContextImpl::keylogCallback(const SSL* ssl, const char* line) {
  ASSERT(ssl != nullptr);
  auto callbacks =
      static_cast<Network::TransportSocketCallbacks*>(SSL_get_ex_data(ssl, sslSocketIndex()));
  auto ctx = static_cast<ContextImpl*>(SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl)));
  ASSERT(callbacks != nullptr);
  ASSERT(ctx != nullptr);
  ctx->maybeWriteKeyLog(line, callbacks->connection().connectionInfoProvider().localAddress().get(),
                        callbacks->connection().connectionInfoProvider().remoteAddress().get());
}

void ContextImpl::infoCallback(const SSL* ssl, int type, int) {
  if (type == SSL_CB_ACCEPT_LOOP) {
    // Count the certificate that the TLS library selected from credentials, once it has. The
    // selected credential is only available during the handshake.
    const Ssl::TlsContext* selected =
        Ssl::TlsContext::fromCredential(SSL_get0_selected_credential(ssl));
    if (selected != nullptr) {
      reinterpret_cast<Envoy::Ssl::SslExtendedSocketInfo*>(
          SSL_get_ex_data(ssl, ContextImpl::sslExtendedSocketInfoIndex()))
          ->onCredentialSelected(*selected);
    }
    return;
  }
  // A resumed TLS 1.2 handshake still reports the signature algorithm it would have used.
  if (type != SSL_CB_HANDSHAKE_DONE || SSL_session_reused(ssl)) {
    return;
  }
  auto* extended_socket_info = reinterpret_cast<Envoy::Ssl::SslExtendedSocketInfo*>(
      SSL_get_ex_data(ssl, ContextImpl::sslExtendedSocketInfoIndex()));
  extended_socket_info->setLocalSignatureAlgorithm(SSL_get_signature_algorithm_used(ssl));
}

void ContextImpl::maybeWriteKeyLog(const char* line, const Network::Address::Instance* local_addr,
                                   const Network::Address::Instance* remote_addr) const {
  if (tls_keylog_file_ == nullptr) {
    return;
  }
  if ((tls_keylog_local_.getIpListSize() == 0 ||
       (local_addr != nullptr && tls_keylog_local_.contains(*local_addr))) &&
      (tls_keylog_remote_.getIpListSize() == 0 ||
       (remote_addr != nullptr && tls_keylog_remote_.contains(*remote_addr)))) {
    tls_keylog_file_->write(absl::StrCat(line, "\n"));
  }
}

int ContextImpl::sslSocketIndex() {
  CONSTRUCT_ON_FIRST_USE(int, []() -> int {
    int ssl_socket_index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    RELEASE_ASSERT(ssl_socket_index >= 0, "");
    return ssl_socket_index;
  }());
}

std::vector<uint8_t> ContextImpl::parseAlpnProtocols(const std::string& alpn_protocols,
                                                     absl::Status& parse_status) {
  if (alpn_protocols.empty()) {
    return {};
  }

  if (alpn_protocols.size() >= 65535) {
    parse_status = absl::InvalidArgumentError("Invalid ALPN protocol string");
    return {};
  }

  std::vector<uint8_t> out(alpn_protocols.size() + 1);
  size_t start = 0;
  for (size_t i = 0; i <= alpn_protocols.size(); i++) {
    if (i == alpn_protocols.size() || alpn_protocols[i] == ',') {
      if (i - start > 255) {
        parse_status = absl::InvalidArgumentError("Invalid ALPN protocol string");
        return {};
      }

      out[start] = i - start;
      start = i + 1;
    } else {
      out[i + 1] = alpn_protocols[i];
    }
  }

  return out;
}

absl::StatusOr<bssl::UniquePtr<SSL>>
ContextImpl::newSsl(const Network::TransportSocketOptionsConstSharedPtr& options,
                    Upstream::HostDescriptionConstSharedPtr) {
  // We use the first certificate for a new SSL object, later in the
  // SSL_CTX_set_select_certificate_cb() callback following ClientHello, we replace with the
  // selected certificate via SSL_set_SSL_CTX().
  auto ssl_con = bssl::UniquePtr<SSL>(SSL_new(tls_contexts_[0].ssl_ctx_.get()));
  SSL_set_app_data(ssl_con.get(), &options);
  return ssl_con;
}

enum ssl_verify_result_t ContextImpl::customVerifyCallback(SSL* ssl, uint8_t* out_alert) {
  auto* extended_socket_info = reinterpret_cast<Envoy::Ssl::SslExtendedSocketInfo*>(
      SSL_get_ex_data(ssl, ContextImpl::sslExtendedSocketInfoIndex()));
  if (extended_socket_info->certificateValidationResult() != Ssl::ValidateStatus::NotStarted) {
    if (extended_socket_info->certificateValidationResult() == Ssl::ValidateStatus::Pending) {
      return ssl_verify_retry;
    }
    ENVOY_LOG(trace, "Already has a result: {}",
              static_cast<int>(extended_socket_info->certificateValidationStatus()));
    // Already has a binary result, return immediately.
    *out_alert = extended_socket_info->certificateValidationAlert();
    return extended_socket_info->certificateValidationResult() == Ssl::ValidateStatus::Successful
               ? ssl_verify_ok
               : ssl_verify_invalid;
  }
  // Hasn't kicked off any validation for this connection yet.
  SSL_CTX* ssl_ctx = SSL_get_SSL_CTX(ssl);
  ContextImpl* context_impl = static_cast<ContextImpl*>(SSL_CTX_get_app_data(ssl_ctx));
  auto transport_socket_options_shared_ptr_ptr =
      static_cast<const Network::TransportSocketOptionsConstSharedPtr*>(SSL_get_app_data(ssl));
  ASSERT(transport_socket_options_shared_ptr_ptr);
  ValidationResults result = context_impl->customVerifyCertChain(
      extended_socket_info, *transport_socket_options_shared_ptr_ptr, ssl);
  switch (result.status) {
  case ValidationResults::ValidationStatus::Successful:
    return ssl_verify_ok;
  case ValidationResults::ValidationStatus::Pending:
    return ssl_verify_retry;
  case ValidationResults::ValidationStatus::Failed: {
    if (result.tls_alert.has_value() && out_alert) {
      *out_alert = result.tls_alert.value();
    }
    // Store detailed error information for access log reporting.
    if (result.error_details.has_value()) {
      extended_socket_info->setCertificateValidationError(result.error_details.value());
    }
    return ssl_verify_invalid;
  }
  }
  PANIC("not reached");
}

ValidationResults ContextImpl::customVerifyCertChain(
    Envoy::Ssl::SslExtendedSocketInfo* extended_socket_info,
    const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options, SSL* ssl) {
  ASSERT(extended_socket_info);
  STACK_OF(X509)* cert_chain = SSL_get_peer_full_cert_chain(ssl);
  if (cert_chain == nullptr) {
    extended_socket_info->setCertificateValidationStatus(Ssl::ClientValidationStatus::NotValidated);
    stats_.fail_verify_error_.inc();
    ENVOY_LOG(debug, "verify cert failed: no cert chain");
    return {ValidationResults::ValidationStatus::Failed, Ssl::ClientValidationStatus::NotValidated,
            SSL_AD_INTERNAL_ERROR, std::nullopt};
  }
  ASSERT(cert_validator_);
  const char* host_name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);

  CertValidator::ExtraValidationContext validation_ctx;
  validation_ctx.callbacks =
      static_cast<Network::TransportSocketCallbacks*>(SSL_get_ex_data(ssl, sslSocketIndex()));

  ValidationResults result = cert_validator_->doVerifyCertChain(
      *cert_chain, extended_socket_info->createValidateResultCallback(), transport_socket_options,
      *SSL_get_SSL_CTX(ssl), validation_ctx, SSL_is_server(ssl),
      absl::NullSafeStringView(host_name));
  if (result.status != ValidationResults::ValidationStatus::Pending) {
    extended_socket_info->setCertificateValidationStatus(result.detailed_status);
    extended_socket_info->setValidatedCertChain(std::move(result.validated_chain));
    extended_socket_info->onCertificateValidationCompleted(
        result.status == ValidationResults::ValidationStatus::Successful, false);
  }
  return result;
}

void ContextImpl::incCounter(const Stats::StatName name, const Stats::StatName tag_name,
                             absl::string_view value, const Stats::StatName fallback) const {
  const Stats::StatName value_stat_name =
      builtin_stat_names_->statNameSet().getBuiltin(value, fallback);
  ENVOY_BUG(value_stat_name != fallback,
            absl::StrCat("Unexpected ", scope_.symbolTable().toString(name), " value: ", value));
  // The flat name is "<name>.<value>" and the value is the stat's tag, leaving the tag-extracted
  // name "<name>".
  const Stats::StatNameJoiner flat_name({name, value_stat_name}, scope_.symbolTable());
  const Stats::StatNameTag tag{tag_name, value_stat_name};
  scope_.counterFromTaggedName(name, Stats::StatNameTagSpan{tag}, flat_name.statName()).inc();
}

void ContextImpl::logHandshake(SSL* ssl) const {
  stats_.handshake_.inc();

  if (SSL_session_reused(ssl)) {
    stats_.session_reused_.inc();
  }

  // The cipher tag name of the legacy extraction rules differs between the server (listener) and
  // client (cluster) sides; the other tag names are shared.
  incCounter(builtin_stat_names_->ssl_ciphers_,
             SSL_is_server(ssl) ? builtin_stat_names_->ssl_cipher_tag_name_
                                : builtin_stat_names_->ssl_cipher_suite_tag_name_,
             SSL_get_cipher_name(ssl), builtin_stat_names_->unknown_ssl_cipher_);
  incCounter(builtin_stat_names_->ssl_versions_, builtin_stat_names_->ssl_version_tag_name_,
             SSL_get_version(ssl), builtin_stat_names_->unknown_ssl_version_);

  const uint16_t curve_id = SSL_get_curve_id(ssl);
  if (curve_id) {
    const char* curve_name = SSL_get_curve_name(curve_id);
    incCounter(builtin_stat_names_->ssl_curves_, builtin_stat_names_->ssl_curve_tag_name_,
               curve_name, builtin_stat_names_->unknown_ssl_curve_);
    // The handshake took an extra round trip for a HelloRetryRequest. As a server, BoringSSL only
    // sends one when the first ClientHello had no key share for this group. A client also counts
    // one that only asks for a cookie.
    if (SSL_used_hello_retry_request(ssl)) {
      incCounter(builtin_stat_names_->ssl_hello_retry_requests_,
                 builtin_stat_names_->ssl_curve_tag_name_, curve_name,
                 builtin_stat_names_->unknown_ssl_curve_);
    }
  }

  const uint16_t sigalg_id = SSL_get_peer_signature_algorithm(ssl);
  if (sigalg_id) {
    const char* sigalg = SSL_get_signature_algorithm_name(sigalg_id, 1 /* include curve */);
    incCounter(builtin_stat_names_->ssl_sigalgs_, builtin_stat_names_->ssl_sigalg_tag_name_, sigalg,
               builtin_stat_names_->unknown_ssl_algorithm_);
  }

  // The SSL objects that QUIC uses have no SslExtendedSocketInfo, so only TCP TLS connections count
  // the local signature algorithm.
  const auto* extended_socket_info = reinterpret_cast<const Envoy::Ssl::SslExtendedSocketInfo*>(
      SSL_get_ex_data(ssl, ContextImpl::sslExtendedSocketInfoIndex()));
  const uint16_t local_sigalg_id =
      extended_socket_info != nullptr ? extended_socket_info->localSignatureAlgorithm() : 0;
  if (local_sigalg_id) {
    incCounter(builtin_stat_names_->ssl_local_sigalgs_, builtin_stat_names_->ssl_sigalg_tag_name_,
               absl::NullSafeStringView(
                   SSL_get_signature_algorithm_name(local_sigalg_id, 1 /* include curve */)),
               builtin_stat_names_->unknown_ssl_algorithm_);
  }

  // Check the CRYPTO_BUFFER chain rather than SSL_get_peer_certificate(): the latter is always
  // null on the CRYPTO_BUFFER-based SSL objects that QUIC uses. BoringSSL leaves the chain null
  // when the peer sends no certificate.
  if (SSL_get0_peer_certificates(ssl) == nullptr) {
    stats_.no_certificate_.inc();
  }
}

std::vector<Ssl::PrivateKeyMethodProviderSharedPtr> ContextImpl::getPrivateKeyMethodProviders() {
  std::vector<Envoy::Ssl::PrivateKeyMethodProviderSharedPtr> providers;

  for (auto& tls_context : tls_contexts_) {
    Envoy::Ssl::PrivateKeyMethodProviderSharedPtr provider =
        tls_context.getPrivateKeyMethodProvider();
    if (provider) {
      providers.push_back(provider);
    }
  }
  return providers;
}

std::optional<uint32_t> ContextImpl::daysUntilFirstCertExpires() const {
  std::optional<uint32_t> daysUntilExpiration = cert_validator_->daysUntilFirstCertExpires();
  if (!daysUntilExpiration.has_value()) {
    return std::nullopt;
  }
  for (auto& ctx : tls_contexts_) {
    const std::optional<uint32_t> tmp =
        Utility::getDaysUntilExpiration(ctx.cert_chain_.get(), factory_context_.timeSource());
    if (!tmp.has_value()) {
      return std::nullopt;
    }
    daysUntilExpiration = std::min<uint32_t>(tmp.value(), daysUntilExpiration.value());
  }
  return daysUntilExpiration;
}

std::optional<uint64_t> ContextImpl::secondsUntilFirstOcspResponseExpires() const {
  std::optional<uint64_t> secs_until_expiration;
  for (auto& ctx : tls_contexts_) {
    if (ctx.ocsp_response_) {
      uint64_t next_expiration = ctx.ocsp_response_->secondsUntilExpiration();
      secs_until_expiration = std::min<uint64_t>(
          next_expiration, secs_until_expiration.value_or(std::numeric_limits<uint64_t>::max()));
    }
  }

  return secs_until_expiration;
}

std::vector<Envoy::Ssl::CertificateDetailsPtr> ContextImpl::getCaCertInformation() const {
  return cert_validator_->getCaCertInformation();
}

std::vector<Envoy::Ssl::CertificateDetailsPtr> ContextImpl::getCertChainInformation() const {
  std::vector<Envoy::Ssl::CertificateDetailsPtr> cert_details;
  for (const auto& ctx : tls_contexts_) {
    if (ctx.cert_chain_ == nullptr) {
      continue;
    }

    auto detail = Utility::certificateDetails(ctx.cert_chain_.get(), ctx.getCertChainFileName(),
                                              factory_context_.timeSource());
    detail->set_name(ctx.certificate_name_);
    auto ocsp_resp = ctx.ocsp_response_.get();
    if (ocsp_resp) {
      auto* ocsp_details = detail->mutable_ocsp_details();
      Protobuf::Timestamp* valid_from = ocsp_details->mutable_valid_from();
      TimestampUtil::systemClockToTimestamp(ocsp_resp->getThisUpdate(), *valid_from);
      Protobuf::Timestamp* expiration = ocsp_details->mutable_expiration();
      TimestampUtil::systemClockToTimestamp(ocsp_resp->getNextUpdate(), *expiration);
    }
    cert_details.push_back(std::move(detail));
  }
  return cert_details;
}

bool ContextImpl::parseAndSetAlpn(const std::vector<std::string>& alpn, SSL& ssl,
                                  absl::Status& parse_status) {
  std::vector<uint8_t> parsed_alpn = parseAlpnProtocols(absl::StrJoin(alpn, ","), parse_status);
  if (!parse_status.ok()) {
    return false;
  }
  if (!parsed_alpn.empty()) {
    const int rc = SSL_set_alpn_protos(&ssl, parsed_alpn.data(), parsed_alpn.size());
    // This should only if memory allocation fails, e.g. OOM.
    RELEASE_ASSERT(rc == 0, Utility::getLastCryptoError().value_or(""));
    return true;
  }

  return false;
}

ValidationResults ContextImpl::customVerifyCertChainForQuic(
    STACK_OF(X509)& cert_chain, Ssl::ValidateResultCallbackPtr callback, bool is_server,
    const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options,
    const CertValidator::ExtraValidationContext& validation_context, const std::string& host_name) {
  ASSERT(!tls_contexts_.empty());
  // It doesn't matter which SSL context is used, because they share the same cert validation
  // config.
  SSL_CTX* ssl_ctx = tls_contexts_[0].ssl_ctx_.get();
  if (SSL_CTX_get_verify_mode(ssl_ctx) == SSL_VERIFY_NONE) {
    // Skip validation if the TLS is configured SSL_VERIFY_NONE.
    return {ValidationResults::ValidationStatus::Successful,
            Envoy::Ssl::ClientValidationStatus::NotValidated, std::nullopt, std::nullopt};
  }
  ValidationResults result =
      cert_validator_->doVerifyCertChain(cert_chain, std::move(callback), transport_socket_options,
                                         *ssl_ctx, validation_context, is_server, host_name);
  return result;
}

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions

namespace Ssl {

const SSL_CIPHER* TlsContext::getEnabledCipher(uint16_t cipher_id, uint16_t client_version) const {
  const SSL_CIPHER* c = SSL_get_cipher_by_value(cipher_id);
  if (c == nullptr) {
    return nullptr;
  }
  // Skip TLS 1.2 only ciphersuites unless the client supports it.
  if (SSL_CIPHER_get_min_version(c) > client_version) {
    return nullptr;
  }
  for (const SSL_CIPHER* our_c : SSL_CTX_get_ciphers(ssl_ctx_.get())) {
    if (SSL_CIPHER_get_id(our_c) == SSL_CIPHER_get_id(c)) {
      return c;
    }
  }
  return nullptr;
}

absl::Status
TlsContext::loadCertificateChain(const std::string& data, const std::string& data_path,
                                 Extensions::TransportSockets::Tls::CertChainCache* cache) {
  cert_chain_file_path_ = data_path;
  auto parse = [&] { return Extensions::TransportSockets::Tls::parseCertChain(data, data_path); };
  absl::StatusOr<Extensions::TransportSockets::Tls::CertChainSharedPtr> chain_or_error;
  if (cache != nullptr) {
    chain_or_error = cache->getOrCreate(data, parse);
  } else {
    chain_or_error = parse();
  }
  if (!chain_or_error.ok()) {
    logSslErrorChain();
    return chain_or_error.status();
  }
  shared_cert_chain_ = std::move(*chain_or_error);

  cert_chain_ = bssl::UpRef(shared_cert_chain_->leaf.get());
  if (!SSL_CTX_use_certificate(ssl_ctx_.get(), cert_chain_.get())) {
    logSslErrorChain();
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to load certificate chain from ", cert_chain_file_path_));
  }
  for (const bssl::UniquePtr<X509>& intermediate : shared_cert_chain_->intermediates) {
    bssl::UniquePtr<X509> cert = bssl::UpRef(intermediate.get());
    if (!SSL_CTX_add_extra_chain_cert(ssl_ctx_.get(), cert.get())) {
      logSslErrorChain();
      return absl::InvalidArgumentError(
          absl::StrCat("Failed to load certificate chain from ", cert_chain_file_path_));
    }
    // SSL_CTX_add_extra_chain_cert() takes ownership.
    cert.release();
  }
  return absl::OkStatus();
}

absl::Status TlsContext::loadPrivateKey(const std::string& data, const std::string& data_path,
                                        const std::string& password, bool fips_mode,
                                        Extensions::TransportSockets::Tls::PrivateKeyCache* cache) {
  auto parse = [&] {
    return Extensions::TransportSockets::Tls::parsePrivateKey(data, data_path, password, fips_mode);
  };
  absl::StatusOr<Extensions::TransportSockets::Tls::PrivateKeySharedPtr> pkey_or_error;
  // Only unencrypted keys are shared through the cache.
  if (cache != nullptr && password.empty()) {
    pkey_or_error = cache->getOrCreate(data, parse);
  } else {
    pkey_or_error = parse();
  }
  RETURN_IF_NOT_OK_REF(pkey_or_error.status());
  shared_private_key_ = std::move(*pkey_or_error);

  if (!SSL_CTX_use_PrivateKey(ssl_ctx_.get(), shared_private_key_.get())) {
    return absl::InvalidArgumentError(fmt::format(
        "Failed to load private key from {}, Cause: {}", data_path,
        Extensions::TransportSockets::Tls::Utility::getLastCryptoError().value_or("unknown")));
  }
  return absl::OkStatus();
}

absl::Status TlsContext::loadPkcs12(const std::string& data, const std::string& data_path,
                                    const std::string& password, bool fips_mode) {
  cert_chain_file_path_ = data_path;
  bssl::UniquePtr<BIO> bio(BIO_new_mem_buf(const_cast<char*>(data.data()), data.size()));
  RELEASE_ASSERT(bio != nullptr, "");
  bssl::UniquePtr<PKCS12> pkcs12(d2i_PKCS12_bio(bio.get(), nullptr));

  EVP_PKEY* temp_private_key = nullptr;
  X509* temp_cert = nullptr;
  STACK_OF(X509)* temp_ca_certs = nullptr;
  if (pkcs12 == nullptr ||
      !PKCS12_parse(pkcs12.get(), !password.empty() ? const_cast<char*>(password.c_str()) : nullptr,
                    &temp_private_key, &temp_cert, &temp_ca_certs)) {
    logSslErrorChain();
    return absl::InvalidArgumentError(absl::StrCat("Failed to load pkcs12 from ", data_path));
  }
  cert_chain_.reset(temp_cert);
  bssl::UniquePtr<EVP_PKEY> pkey(temp_private_key);
  bssl::UniquePtr<STACK_OF(X509)> ca_certificates(temp_ca_certs);
  // Keep the chain, in the order it's sent, and the key, for buildCredentials().
  auto chain = std::make_shared<Extensions::TransportSockets::Tls::CertChain>();
  chain->leaf = bssl::UpRef(cert_chain_.get());
  if (ca_certificates != nullptr) {
    X509* ca_cert = nullptr;
    while ((ca_cert = sk_X509_pop(ca_certificates.get())) != nullptr) {
      chain->intermediates.push_back(bssl::UpRef(ca_cert));
      // This transfers ownership to ssl_ctx therefore ca_cert does not need to be freed.
      SSL_CTX_add_extra_chain_cert(ssl_ctx_.get(), ca_cert);
    }
  }
  shared_cert_chain_ = std::move(chain);
  if (!SSL_CTX_use_certificate(ssl_ctx_.get(), cert_chain_.get())) {
    logSslErrorChain();
    return absl::InvalidArgumentError(absl::StrCat("Failed to load certificate from ", data_path));
  }
  if (temp_private_key == nullptr || !SSL_CTX_use_PrivateKey(ssl_ctx_.get(), pkey.get())) {
    return absl::InvalidArgumentError(fmt::format(
        "Failed to load private key from {}, Cause: {}", data_path,
        Extensions::TransportSockets::Tls::Utility::getLastCryptoError().value_or("unknown")));
  }
  shared_private_key_ = Extensions::TransportSockets::Tls::PrivateKeySharedPtr(bssl::UpRef(pkey));

  return Extensions::TransportSockets::Tls::checkPrivateKey(pkey, data_path, fips_mode);
}

namespace {

// The index of the ex_data of the SSL_CREDENTIALs of TlsContext::buildCredentials(), which points
// to their TlsContext.
int credentialExDataIndex() {
  CONSTRUCT_ON_FIRST_USE(int, []() -> int {
    const int index = SSL_CREDENTIAL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    RELEASE_ASSERT(index >= 0, "");
    return index;
  }());
}

// Returns the DER encoding of `cert`, or nullptr on failure.
bssl::UniquePtr<CRYPTO_BUFFER> certificateBuffer(X509* cert) {
  uint8_t* der = nullptr;
  const int length = i2d_X509(cert, &der);
  if (length < 0) {
    return nullptr;
  }
  bssl::UniquePtr<CRYPTO_BUFFER> buffer(CRYPTO_BUFFER_new(der, length, nullptr));
  OPENSSL_free(der);
  return buffer;
}

} // namespace

absl::Status TlsContext::buildCredentials() {
  if (cert_chain_ == nullptr || shared_cert_chain_ == nullptr) {
    return absl::OkStatus();
  }

  std::vector<bssl::UniquePtr<CRYPTO_BUFFER>> chain;
  chain.push_back(certificateBuffer(cert_chain_.get()));
  for (const bssl::UniquePtr<X509>& intermediate : shared_cert_chain_->intermediates) {
    chain.push_back(certificateBuffer(intermediate.get()));
  }
  std::vector<CRYPTO_BUFFER*> chain_buffers;
  for (const bssl::UniquePtr<CRYPTO_BUFFER>& buffer : chain) {
    if (buffer == nullptr) {
      return absl::InternalError("Failed to encode the certificate chain for a TLS credential");
    }
    chain_buffers.push_back(buffer.get());
  }

  Ssl::BoringSslPrivateKeyMethodSharedPtr private_key_method =
      private_key_method_provider_ != nullptr
          ? private_key_method_provider_->getBoringSslPrivateKeyMethod()
          : nullptr;

  // Returns a credential, with `ocsp_response` if it's not null.
  const auto build = [&](const OcspResponseWrapper* ocsp_response)
      -> absl::StatusOr<bssl::UniquePtr<SSL_CREDENTIAL>> {
    // Returns the error of `step` failing.
    const auto error = [this](absl::string_view step) {
      return absl::InternalError(absl::StrCat(
          "Failed to create a TLS credential for ", cert_chain_file_path_, ": failed to ", step,
          ": ",
          Extensions::TransportSockets::Tls::Utility::getLastCryptoError().value_or("unknown")));
    };
    bssl::UniquePtr<SSL_CREDENTIAL> credential(SSL_CREDENTIAL_new_x509());
    RELEASE_ASSERT(credential != nullptr, "");
    if (!SSL_CREDENTIAL_set1_cert_chain(credential.get(), chain_buffers.data(),
                                        chain_buffers.size())) {
      return error("set the certificate chain");
    }
    if (private_key_method != nullptr) {
      if (!SSL_CREDENTIAL_set_private_key_method(credential.get(), private_key_method.get())) {
        return error("set the private key method");
      }
    } else if (shared_private_key_ == nullptr) {
      return absl::InternalError(absl::StrCat("Failed to create a TLS credential for ",
                                              cert_chain_file_path_, ": no private key"));
    } else {
      if (!SSL_CREDENTIAL_set1_private_key(credential.get(), shared_private_key_.get())) {
        return error("set the private key");
      }
    }

    if (ocsp_response != nullptr) {
      const std::vector<uint8_t>& response = ocsp_response->rawBytes();
      bssl::UniquePtr<CRYPTO_BUFFER> buffer(
          CRYPTO_BUFFER_new(response.data(), response.size(), nullptr));
      RELEASE_ASSERT(buffer != nullptr, "");
      if (!SSL_CREDENTIAL_set1_ocsp_response(credential.get(), buffer.get())) {
        return error("set the OCSP response");
      }
    }
    RELEASE_ASSERT(SSL_CREDENTIAL_set_ex_data(credential.get(), credentialExDataIndex(), this), "");
    return credential;
  };

  absl::StatusOr<bssl::UniquePtr<SSL_CREDENTIAL>> credential = build(nullptr);
  RETURN_IF_NOT_OK_REF(credential.status());
  bssl::UniquePtr<SSL_CREDENTIAL> stapling_credential;
  if (ocsp_response_ != nullptr) {
    absl::StatusOr<bssl::UniquePtr<SSL_CREDENTIAL>> built = build(ocsp_response_.get());
    RETURN_IF_NOT_OK_REF(built.status());
    stapling_credential = std::move(*built);
  }
  credential_ = std::move(*credential);
  stapling_credential_ = std::move(stapling_credential);
  return absl::OkStatus();
}

const TlsContext* TlsContext::fromCredential(const SSL_CREDENTIAL* credential) {
  if (credential == nullptr) {
    return nullptr;
  }
  return static_cast<const TlsContext*>(
      SSL_CREDENTIAL_get_ex_data(credential, credentialExDataIndex()));
}

} // namespace Ssl
} // namespace Envoy

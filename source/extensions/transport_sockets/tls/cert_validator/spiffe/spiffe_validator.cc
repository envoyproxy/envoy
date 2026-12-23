#include "source/extensions/transport_sockets/tls/cert_validator/spiffe/spiffe_validator.h"

#include <openssl/safestack.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <cstdint>

#include "envoy/common/exception.h"
#include "envoy/extensions/transport_sockets/tls/v3/common.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/tls_spiffe_validator_config.pb.h"
#include "envoy/network/transport_socket.h"
#include "envoy/registry/registry.h"
#include "envoy/router/string_accessor.h"
#include "envoy/ssl/context_config.h"
#include "envoy/ssl/ssl_socket_extended_info.h"

#include "source/common/common/base64.h"
#include "source/common/common/utility.h"
#include "source/common/config/utility.h"
#include "source/common/json/json_loader.h"
#include "source/common/protobuf/message_validator_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/tls/cert_validator/default_validator.h"
#include "source/common/tls/cert_validator/factory.h"
#include "source/common/tls/stats.h"
#include "source/common/tls/utility.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

using SPIFFEConfig = envoy::extensions::transport_sockets::tls::v3::SPIFFECertValidatorConfig;

namespace {
void digestInit(EVP_MD_CTX* md) {
  const int rc = EVP_DigestInit(md, EVP_sha256());
  RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
}

void digestUpdate(EVP_MD_CTX* md, const void* data, size_t length) {
  const int rc = EVP_DigestUpdate(md, data, length);
  RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
}

// Adds a length-prefixed value to the digest, so that adjacent values cannot be confused.
void digestUpdateWithLength(EVP_MD_CTX* md, absl::string_view value) {
  const uint64_t length = value.size();
  digestUpdate(md, &length, sizeof(length));
  digestUpdate(md, value.data(), value.size());
}

void digestFinal(EVP_MD_CTX* md, std::array<uint8_t, SHA256_DIGEST_LENGTH>& out) {
  unsigned length = 0;
  const int rc = EVP_DigestFinal(md, out.data(), &length);
  RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
  RELEASE_ASSERT(length == SHA256_DIGEST_LENGTH,
                 fmt::format("invalid SHA256 hash length {}", length));
}

// The trust bundle map is reloaded when its file is modified.
constexpr Config::DataSource::ProviderOptions TrustBundlesProviderOptions{.modify_watch = true,
                                                                          .hash_content = true};

absl::StatusOr<std::shared_ptr<SpiffeData>>
parseTrustBundles(absl::string_view trust_bundle_mapping_str) {
  ENVOY_LOG_TO_LOGGER(Logger::Registry::getLog(Logger::Id::secret), info, "Parsing trust_bundles");

  auto json_parse_result =
      Envoy::Json::Factory::loadFromString(std::string(trust_bundle_mapping_str));
  if (!json_parse_result.ok()) {
    return absl::InvalidArgumentError("Invalid JSON found in SPIFFE bundle");
  }

  Json::ObjectSharedPtr parsed_json_bundle = json_parse_result.value();

  std::shared_ptr<SpiffeData> spiffe_data = std::make_shared<SpiffeData>();
  // The raw bundle map contains the whole trust domain to bundle mapping.
  SHA256(reinterpret_cast<const uint8_t*>(trust_bundle_mapping_str.data()),
         trust_bundle_mapping_str.size(), spiffe_data->trust_bundles_digest_.data());

  const auto trust_domains = parsed_json_bundle->getObject("trust_domains");

  if (!trust_domains.ok() || *trust_domains == nullptr || (*trust_domains)->empty()) {
    return absl::InvalidArgumentError("No trust domains found in SPIFFE bundle");
  }

  absl::Status parsing_status;

  auto status =
      (*trust_domains)
          ->iterate([&spiffe_data,
                     &parsing_status](const std::string& domain_name,
                                      const Envoy::Json::Object& domain_object) -> bool {
            // TODO: Duplicates are currently ignored and only the last value is used.
            // This is because our json parser auto de-dupes keys in the dict and
            // only include the last one in this iteration function.
            spiffe_data->trust_bundle_stores_[domain_name][""] = X509StorePtr(X509_STORE_new());

            ENVOY_LOG_TO_LOGGER(Logger::Registry::getLog(Logger::Id::secret), info,
                                "Loading domain '{}' from SPIFFE bundle map", domain_name);

            const auto keys = domain_object.getObjectArray("keys");

            if (!keys.ok() || keys->empty()) {
              parsing_status = absl::InvalidArgumentError(
                  fmt::format("No keys found in SPIFFE bundle for domain '{}'", domain_name));
              return false;
            }

            ENVOY_LOG_TO_LOGGER(Logger::Registry::getLog(Logger::Id::secret), info,
                                "Found '{}' keys for domain '{}'", keys->size(), domain_name);

            for (const auto& key : *keys) {
              const auto use = key->getString("use");
              // Currently only support x509, not jwt.
              if (!use.ok() || *use != "x509-svid") {
                parsing_status = absl::InvalidArgumentError(fmt::format(
                    "missing or invalid 'use' field found in cert for domain '{}'", domain_name));
                return false;
              }
              const auto& certs = key->getStringArray("x5c");
              if (!certs.ok() || (*certs).empty()) {
                parsing_status = absl::InvalidArgumentError(fmt::format(
                    "missing or empty 'x5c' field found in keys for domain: '{}'", domain_name));
                return false;
              }
              for (const auto& cert : *certs) {
                std::string decoded_cert = Envoy::Base64::decode(cert);
                if (decoded_cert.empty()) {
                  parsing_status = absl::InvalidArgumentError(
                      fmt::format("Failed to create x509 object while loading certs in domain '{}'",
                                  domain_name));
                  return false;
                }

                const unsigned char* cert_data =
                    reinterpret_cast<const unsigned char*>(decoded_cert.data());
                bssl::UniquePtr<X509> x509(d2i_X509(nullptr, &cert_data, decoded_cert.size()));
                if (!x509) {
                  parsing_status = absl::InvalidArgumentError(
                      fmt::format("Invalid x509 object in certs for domain '{}'", domain_name));
                  return false;
                }
                if (X509_STORE_add_cert(spiffe_data->trust_bundle_stores_[domain_name][""].get(),
                                        x509.get()) != 1) {
                  parsing_status = absl::InternalError(
                      fmt::format("Failed to add x509 object while loading certs for domain '{}'",
                                  domain_name));
                  return false;
                }
                spiffe_data->ca_certs_.push_back(std::move(x509));
              }
            }

            return true;
          });

  RETURN_IF_NOT_OK_REF(status);
  RETURN_IF_NOT_OK_REF(parsing_status);

  ENVOY_LOG_TO_LOGGER(Logger::Registry::getLog(Logger::Id::secret), info,
                      "Successfully loaded SPIFFE bundle map");
  return spiffe_data;
}

} // namespace

SINGLETON_MANAGER_REGISTRATION(spiffe_trust_bundles);

SPIFFEValidator::SPIFFEValidator(const Envoy::Ssl::CertificateValidationContextConfig* config,
                                 const SPIFFEConfig& message, SslStats& stats,
                                 Server::Configuration::CommonFactoryContext& context,
                                 Stats::Scope& scope, absl::Status& creation_status)
    : allow_optional_client_certificate_(message.allow_optional_client_certificate()),
      stats_(stats), time_source_(context.timeSource()) {
  ASSERT(config != nullptr);
  ca_cert_name_ = config->caCertName();
  allow_expired_certificate_ = config->allowExpiredCertificate();
  suppress_client_ca_list_ = config->suppressClientCaList();

  // Hash the settings, other than the trust bundles, that affect whether a peer certificate is
  // accepted, for the TLS session ID context.
  bssl::ScopedEVP_MD_CTX config_md;
  digestInit(config_md.get());
  uint64_t matcher_count = 0;
  if (!config->subjectAltNameMatchers().empty()) {
    for (const auto& matcher : config->subjectAltNameMatchers()) {
      if (matcher.san_type() ==
          envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher::URI) {
        // Only match against URI SAN since SPIFFE specification does not restrict values in other
        // SAN types. See the discussion: https://github.com/envoyproxy/envoy/issues/15392
        // TODO(pradeepcrao): Throw an exception when a non-URI matcher is encountered after the
        // deprecated field match_subject_alt_names is removed
        auto status_or_matcher = createStringSanMatcher(matcher, context);
        SET_AND_RETURN_IF_NOT_OK(status_or_matcher.status(), creation_status);

        subject_alt_name_matchers_.emplace_back(std::move(*status_or_matcher));
        digestUpdateWithLength(config_md.get(), MessageUtil::serializeDeterministically(matcher));
        ++matcher_count;
      }
    }
  }
  digestUpdate(config_md.get(), &matcher_count, sizeof(matcher_count));
  digestUpdate(config_md.get(), &allow_expired_certificate_, sizeof(allow_expired_certificate_));
  digestUpdate(config_md.get(), &suppress_client_ca_list_, sizeof(suppress_client_ca_list_));
  digestUpdate(config_md.get(), &allow_optional_client_certificate_,
               sizeof(allow_optional_client_certificate_));
  digestFinal(config_md.get(), config_digest_);

  // Sessions can't be resumed if the trust bundles can change without this validator being
  // recreated, or are selected per connection, since the session ID context reflects neither.
  const bool disable_resumption_for_dynamic_trust = Runtime::runtimeFeatureEnabled(
      "envoy.reloadable_features.spiffe_validator_disable_resumption_for_dynamic_trust");

  // If a trust bundle map is provided, use that...
  if (message.has_trust_bundles()) {
    bundle_map_ = context.singletonManager().getTyped<SpiffeTrustBundles>(
        SINGLETON_MANAGER_REGISTERED_NAME(spiffe_trust_bundles), [&]() {
          return std::make_shared<SpiffeTrustBundles>(
              context.mainThreadDispatcher(), context.threadLocal(), context.api(),
              parseTrustBundles, TrustBundlesProviderOptions);
        });
    auto provider_status = bundle_map_->getOrCreate(message.trust_bundles());
    SET_AND_RETURN_IF_NOT_OK(provider_status.status(), creation_status);
    bundle_provider_ = *std::move(provider_status);
    // A watched trust bundle map file is updated in place.
    supports_session_resumption_ =
        !disable_resumption_for_dynamic_trust ||
        !Config::DataSource::usesFileWatching(message.trust_bundles(), TrustBundlesProviderOptions);
    initializeCertExpirationStats(scope);
    return;
  }

  // User configured "trust_domains", not "trust_bundles"
  spiffe_data_ = std::make_shared<SpiffeData>();
  spiffe_data_->trust_bundle_stores_.reserve(message.trust_domains().size());
  // Trust bundles are parsed through a process-wide cache so that identical PEM
  // content - the common case when many trust domains or many clusters reference
  // the same bundle - is parsed and materialized in memory only once. Each entry
  // is shared with every other cert validator using the same content, including
  // the default validator.
  std::shared_ptr<CaCertCache> ca_cert_cache = getCaCertCache(context.singletonManager());
  const bool reject_empty_trust_bundle = Runtime::runtimeFeatureEnabled(
      "envoy.reloadable_features.spiffe_validator_reject_empty_trust_bundle");
  bssl::ScopedEVP_MD_CTX trust_bundles_md;
  digestInit(trust_bundles_md.get());
  for (auto& domain : message.trust_domains()) {
    if (auto it = spiffe_data_->trust_bundle_stores_.find(domain.name());
        it != spiffe_data_->trust_bundle_stores_.end()) {
      if (auto local_it = it->second.find(domain.workload_trust_domain());
          local_it != it->second.end()) {
        creation_status = absl::InvalidArgumentError(
            absl::StrCat("Multiple trust bundles are given for one trust domain for ",
                         domain.name(), ", workload: ", domain.workload_trust_domain()));
        return;
      }
    }

    auto cert = Config::DataSource::read(domain.trust_bundle(), true, config->api());
    SET_AND_RETURN_IF_NOT_OK(cert.status(), creation_status);
    // Hash which trust domain and workload the bundle applies to, and the raw bundle, which
    // includes any CRLs.
    digestUpdateWithLength(trust_bundles_md.get(), domain.name());
    digestUpdateWithLength(trust_bundles_md.get(), domain.workload_trust_domain());
    digestUpdateWithLength(trust_bundles_md.get(), *cert);
    // The trust bundle for a workload trust domain is selected per connection.
    if (disable_resumption_for_dynamic_trust && !domain.workload_trust_domain().empty()) {
      supports_session_resumption_ = false;
    }

    absl::StatusOr<CaCertListSharedPtr> ca_cert_list = ca_cert_cache->getOrCreate(
        *cert, [&]() { return parseCaCertList(*cert, domain.trust_bundle().filename()); });
    if (!ca_cert_list.ok()) {
      // The cache rejects a bundle that cannot be parsed as well as one that
      // parses but carries no certificate, and reports both with a path-based
      // message. Keep reporting the trust domain instead, which is what
      // identifies the offending entry in a SPIFFE configuration.
      if (reject_empty_trust_bundle) {
        creation_status = absl::InvalidArgumentError(
            absl::StrCat("Failed to load trusted CA certificate for ", domain.name()));
        return;
      }
      // Legacy behavior, retained until the runtime guard above is removed: a
      // bundle holding PEM objects but no certificate (for example only a CRL)
      // was accepted and produced a trust bundle store with no trust anchors, so
      // every handshake for this trust domain failed at verification time
      // instead of the configuration being rejected here.
      bssl::UniquePtr<BIO> bio(BIO_new_mem_buf(const_cast<char*>(cert->data()), cert->size()));
      RELEASE_ASSERT(bio != nullptr, "");
      bssl::UniquePtr<STACK_OF(X509_INFO)> list(
          PEM_X509_INFO_read_bio(bio.get(), nullptr, nullptr, nullptr));
      if (list == nullptr || sk_X509_INFO_num(list.get()) == 0) {
        creation_status = absl::InvalidArgumentError(
            absl::StrCat("Failed to load trusted CA certificate for ", domain.name()));
        return;
      }
      // The cache only fails with a non-empty list when no certificate parsed
      // out of it, so there is nothing but CRLs to load here.
      auto legacy_store = X509StorePtr(X509_STORE_new());
      bool legacy_has_crl = false;
      for (const X509_INFO* item : list.get()) {
        if (item->crl) {
          legacy_has_crl = true;
          X509_STORE_add_crl(legacy_store.get(), item->crl);
        }
      }
      if (legacy_has_crl) {
        X509_STORE_set_flags(legacy_store.get(), X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL);
      }
      spiffe_data_->trust_bundle_stores_[domain.name()][domain.workload_trust_domain()] =
          std::move(legacy_store);
      continue;
    }

    auto store = X509StorePtr(X509_STORE_new());
    bool ca_loaded = false;
    for (const auto& ca_cert : (*ca_cert_list)->certs) {
      // X509_STORE_add_cert takes its own reference, so the shared certificate
      // stays valid for this store's lifetime independently of the cache.
      X509_STORE_add_cert(store.get(), ca_cert.get());
      spiffe_data_->ca_certs_.push_back(bssl::UpRef(ca_cert));
      if (!ca_loaded) {
        // TODO: With the current interface, we cannot return the multiple
        // cert information on getCaCertInformation method.
        // So temporarily we return the first CA's info here.
        ca_loaded = true;
        ca_file_name_ = absl::StrCat(domain.name(), ": ",
                                     domain.trust_bundle().filename().empty()
                                         ? "<inline>"
                                         : domain.trust_bundle().filename());
      }
    }

    // A trust bundle is allowed to carry CRLs alongside the certificates.
    for (const auto& crl : (*ca_cert_list)->crls) {
      X509_STORE_add_crl(store.get(), crl.get());
    }
    if (!(*ca_cert_list)->crls.empty()) {
      X509_STORE_set_flags(store.get(), X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL);
    }

    spiffe_data_->ca_cert_lists_.push_back(*std::move(ca_cert_list));
    spiffe_data_->trust_bundle_stores_[domain.name()][domain.workload_trust_domain()] =
        std::move(store);
  }

  digestFinal(trust_bundles_md.get(), spiffe_data_->trust_bundles_digest_);

  initializeCertExpirationStats(scope);
}

absl::Status SPIFFEValidator::addClientValidationContext(SSL_CTX* ctx, bool require_client_cert) {
  require_client_certificate_ = !allow_optional_client_certificate_ || require_client_cert;
  if (!require_client_certificate_) {
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
  }

  // When suppressed, CAs are still used for validation (loaded via the trust bundle
  // in initializeSslContexts) but their names are not advertised in the TLS
  // CertificateRequest. Skip building the name stack entirely — this is the common
  // case for deployments with very large CA sets.
  if (suppress_client_ca_list_) {
    return absl::OkStatus();
  }

  // Use a generic lambda to be compatible with BoringSSL before and after
  // https://boringssl-review.googlesource.com/c/boringssl/+/56190
  bssl::UniquePtr<STACK_OF(X509_NAME)> list(
      sk_X509_NAME_new([](auto* a, auto* b) -> int { return X509_NAME_cmp(*a, *b); }));

  auto spiffe_data = getSpiffeData();
  for (auto& ca : spiffe_data->ca_certs_) {
    const X509_NAME* name = X509_get_subject_name(ca.get());

    // Check for duplicates.
    if (sk_X509_NAME_find(list.get(), nullptr, name)) {
      continue;
    }

    bssl::UniquePtr<X509_NAME> name_dup(X509_NAME_dup(name));
    if (name_dup == nullptr || !sk_X509_NAME_push(list.get(), name_dup.release())) {
      return absl::InvalidArgumentError("Failed to load trusted client CA certificate");
    }
  }
  SSL_CTX_set_client_CA_list(ctx, list.release());
  return absl::OkStatus();
}

void SPIFFEValidator::updateDigestForSessionId(bssl::ScopedEVP_MD_CTX& md,
                                               uint8_t hash_buffer[EVP_MAX_MD_SIZE],
                                               unsigned hash_length) {
  auto spiffe_data = getSpiffeData();
  if (Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.tls_session_context_id_covers_client_validation")) {
    digestUpdate(md.get(), spiffe_data->trust_bundles_digest_.data(),
                 spiffe_data->trust_bundles_digest_.size());
    digestUpdate(md.get(), config_digest_.data(), config_digest_.size());
    // Hash the effective client certificate requirement, which `allow_optional_client_certificate`
    // and `require_client_certificate` determine together.
    digestUpdate(md.get(), &require_client_certificate_, sizeof(require_client_certificate_));
    return;
  }

  // Legacy behavior, retained until the runtime guard above is removed.
  int rc;
  for (auto& ca : spiffe_data->ca_certs_) {
    rc = X509_digest(ca.get(), EVP_sha256(), hash_buffer, &hash_length);
    RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
    RELEASE_ASSERT(hash_length == SHA256_DIGEST_LENGTH,
                   fmt::format("invalid SHA256 hash length {}", hash_length));
    rc = EVP_DigestUpdate(md.get(), hash_buffer, hash_length);
    RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
  }
  // Only hash when the flag is enabled, so session IDs for existing deployments
  // (where the flag defaults to false) stay byte-identical to pre-feature behavior.
  if (suppress_client_ca_list_) {
    bool suppress = true;
    rc = EVP_DigestUpdate(md.get(), &suppress, sizeof(suppress));
    RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
  }
  // Hash the effective requirement so anonymous sessions cannot resume where certificates are
  // required. Keep the digest unchanged for existing deployments that have not opted in.
  if (allow_optional_client_certificate_) {
    constexpr absl::string_view option = "allow_optional_client_certificate";
    rc = EVP_DigestUpdate(md.get(), option.data(), option.size());
    RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
    rc = EVP_DigestUpdate(md.get(), &require_client_certificate_,
                          sizeof(require_client_certificate_));
    RELEASE_ASSERT(rc == 1, Utility::getLastCryptoError().value_or(""));
  }
}

absl::StatusOr<int> SPIFFEValidator::initializeSslContexts(std::vector<SSL_CTX*>, bool,
                                                           Stats::Scope&) {
  return SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT;
}

bool SPIFFEValidator::verifyCertChainUsingTrustBundleStore(
    X509& leaf_cert, STACK_OF(X509)* cert_chain, X509_VERIFY_PARAM* verify_param,
    absl::string_view workload_trust_domain, absl::Span<const std::string> verify_san_list,
    std::string& error_details, std::vector<bssl::UniquePtr<X509>>& validated_chain) {
  if (!SPIFFEValidator::certificatePrecheck(&leaf_cert)) {
    error_details = "verify cert failed: cert precheck";
    stats_.fail_verify_error_.inc();
    return false;
  }

  auto trust_bundle = getTrustBundleStore(&leaf_cert, workload_trust_domain);
  if (!trust_bundle) {
    error_details = "verify cert failed: no trust bundle store";
    stats_.fail_verify_error_.inc();
    return false;
  }

  // Set the trust bundle's certificate store on a copy of the context, and do the verification.
  bssl::UniquePtr<X509_STORE_CTX> new_store_ctx(X509_STORE_CTX_new());
  if (!X509_STORE_CTX_init(new_store_ctx.get(), trust_bundle, &leaf_cert, cert_chain) ||
      !X509_VERIFY_PARAM_set1(X509_STORE_CTX_get0_param(new_store_ctx.get()), verify_param)) {
    error_details = "verify cert failed: init and setup X509_STORE_CTX";
    stats_.fail_verify_error_.inc();
    return false;
  }
  if (allow_expired_certificate_) {
    X509_STORE_CTX_set_flags(new_store_ctx.get(), X509_V_FLAG_NO_CHECK_TIME);
  }
  auto ret = X509_verify_cert(new_store_ctx.get());
  if (!ret) {
    error_details = absl::StrCat("verify cert failed: ",
                                 Utility::getX509VerificationErrorInfo(new_store_ctx.get()));
    stats_.fail_verify_error_.inc();
    return false;
  }

  // Capture the validated chain built by X509_verify_cert.
  STACK_OF(X509)* verified_chain = X509_STORE_CTX_get0_chain(new_store_ctx.get());
  if (verified_chain != nullptr) {
    for (size_t i = 0; i < sk_X509_num(verified_chain); i++) {
      X509* cert = sk_X509_value(verified_chain, i);
      validated_chain.emplace_back(bssl::UpRef(cert));
    }
  }

  // Do SAN matching.
  if (!verify_san_list.empty()) {
    bool san_match = DefaultCertValidator::verifySubjectAltName(&leaf_cert, verify_san_list);
    if (!san_match) {
      error_details =
          absl::StrCat("verify cert failed: URI SAN peer identity mismatches, expected SANs: ",
                       absl::StrJoin(verify_san_list, ", "));
      stats_.fail_verify_san_.inc();
      return false;
    }
  }
  if (!subject_alt_name_matchers_.empty()) {
    bool san_match = matchSubjectAltName(leaf_cert);
    if (!san_match) {
      error_details = "verify cert failed: SAN match";
      stats_.fail_verify_san_.inc();
      return false;
    }
  }
  return true;
}

constexpr absl::string_view WorkloadTrustDomainKey =
    "envoy.tls.cert_validator.spiffe.workload_trust_domain";

ValidationResults SPIFFEValidator::doVerifyCertChain(
    STACK_OF(X509)& cert_chain, Ssl::ValidateResultCallbackPtr /*callback*/,
    const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options, SSL_CTX& ssl_ctx,
    const CertValidator::ExtraValidationContext& validation_context, bool is_server,
    absl::string_view /*host_name*/) {
  if (sk_X509_num(&cert_chain) == 0) {
    stats_.fail_verify_error_.inc();
    return {ValidationResults::ValidationStatus::Failed,
            Envoy::Ssl::ClientValidationStatus::NotValidated, std::nullopt,
            "verify cert failed: empty cert chain"};
  }
  X509* leaf_cert = sk_X509_value(&cert_chain, 0);
  const Router::StringAccessor* obj = nullptr;
  absl::Span<const std::string> verify_san_list;
  if (is_server) {
    if (auto* cb = validation_context.callbacks; cb) {
      const StreamInfo::StreamInfo& info = cb->connection().streamInfo();
      obj = info.filterState().getDataReadOnly<Router::StringAccessor>(WorkloadTrustDomainKey);
    }
  } else {
    if (transport_socket_options) {
      for (const auto& obj_meta : transport_socket_options->downstreamSharedFilterStateObjects()) {
        if (obj_meta.name_ == WorkloadTrustDomainKey) {
          obj = dynamic_cast<const Router::StringAccessor*>(obj_meta.data_.get());
          break;
        }
      }
      if (Runtime::runtimeFeatureEnabled(
              "envoy.reloadable_features.spiffe_validator_use_upstream_subject_alt_names")) {
        verify_san_list = transport_socket_options->verifySubjectAltNameListOverride();
      }
    }
  }
  absl::string_view workload_trust_domain = obj ? obj->asString() : "";
  std::string error_details;
  std::vector<bssl::UniquePtr<X509>> validated_chain;
  bool verified = verifyCertChainUsingTrustBundleStore(
      *leaf_cert, &cert_chain, SSL_CTX_get0_param(&ssl_ctx), workload_trust_domain, verify_san_list,
      error_details, validated_chain);
  return verified ? ValidationResults{ValidationResults::ValidationStatus::Successful,
                                      Envoy::Ssl::ClientValidationStatus::Validated, std::nullopt,
                                      std::nullopt, std::move(validated_chain)}
                  : ValidationResults{ValidationResults::ValidationStatus::Failed,
                                      Envoy::Ssl::ClientValidationStatus::Failed, std::nullopt,
                                      error_details};
}

X509_STORE* SPIFFEValidator::getTrustBundleStore(X509* leaf_cert,
                                                 absl::string_view workload_trust_domain) {
  bssl::UniquePtr<GENERAL_NAMES> san_names(static_cast<GENERAL_NAMES*>(
      X509_get_ext_d2i(leaf_cert, NID_subject_alt_name, nullptr, nullptr)));
  if (!san_names) {
    return nullptr;
  }

  std::string trust_domain;
  for (const GENERAL_NAME* general_name : san_names.get()) {
    if (general_name->type != GEN_URI) {
      continue;
    }

    const std::string san = Utility::generalNameAsString(general_name);
    trust_domain = SPIFFEValidator::extractTrustDomain(san);
    // We can assume that valid SVID has only one URI san.
    break;
  }

  if (trust_domain.empty()) {
    return nullptr;
  }

  auto spiffe_data = getSpiffeData();
  auto target_store = spiffe_data->trust_bundle_stores_.find(trust_domain);
  if (target_store == spiffe_data->trust_bundle_stores_.end()) {
    return nullptr;
  }
  auto it = target_store->second.find(workload_trust_domain);
  if (it == target_store->second.end()) {
    return nullptr;
  }
  return it->second.get();
}

bool SPIFFEValidator::certificatePrecheck(X509* leaf_cert) {
  // Check basic constraints and key usage.
  // https://github.com/spiffe/spiffe/blob/master/standards/X509-SVID.md#52-leaf-validation
  const auto ext = X509_get_extension_flags(leaf_cert);
  if (ext & EXFLAG_CA) {
    return false;
  }

  const auto us = X509_get_key_usage(leaf_cert);
  return (us & (KU_CRL_SIGN | KU_KEY_CERT_SIGN)) == 0;
}

bool SPIFFEValidator::matchSubjectAltName(X509& leaf_cert) {
  bssl::UniquePtr<GENERAL_NAMES> san_names(static_cast<GENERAL_NAMES*>(
      X509_get_ext_d2i(&leaf_cert, NID_subject_alt_name, nullptr, nullptr)));
  // We must not have san_names == nullptr here because this function is called after the
  // SPIFFE cert validation algorithm succeeded, which requires exactly one URI SAN in the leaf
  // cert.
  ASSERT(san_names != nullptr,
         "san_names should have at least one name after SPIFFE cert validation");

  for (const GENERAL_NAME* general_name : san_names.get()) {
    for (const auto& config_san_matcher : subject_alt_name_matchers_) {
      if (config_san_matcher->match(general_name)) {
        return true;
      }
    }
  }
  return false;
}

std::string SPIFFEValidator::extractTrustDomain(const std::string& san) {
  static const std::string prefix = "spiffe://";
  if (!absl::StartsWith(san, prefix)) {
    return "";
  }

  auto pos = san.find('/', prefix.size());
  if (pos != std::string::npos) {
    return san.substr(prefix.size(), pos - prefix.size());
  }
  return "";
}

std::string SPIFFEValidator::caCertName(size_t idx) const {
  // The underscore between the name and the index avoids collisions.
  return absl::StrCat(ca_cert_name_, "_", idx);
}

void SPIFFEValidator::initializeCertExpirationStats(Stats::Scope& scope) {
  // TODO(peterl328): Due to current interface, we only receive one cert name.
  // Since we may have multiple certificates here, we will use the provided cert name and append
  // an index to it. Assumes the order in the ca_certs_ vector doesn't change.
  size_t idx = 0;
  OptRef<SpiffeData> spiffe_data = getSpiffeData();
  if (!spiffe_data) {
    return;
  }
  for (bssl::UniquePtr<X509>& cert : spiffe_data->ca_certs_) {
    Stats::Gauge& expiration_gauge = createCertificateExpirationGauge(scope, caCertName(idx));
    expiration_gauge.set(Utility::getExpirationUnixTime(cert.get()).count());

    idx++;
  }
}

std::optional<uint32_t> SPIFFEValidator::daysUntilFirstCertExpires() const {
  auto spiffe_data = getSpiffeData();
  if (spiffe_data->ca_certs_.empty()) {
    return std::make_optional(std::numeric_limits<uint32_t>::max());
  }
  std::optional<uint32_t> ret = std::make_optional(std::numeric_limits<uint32_t>::max());
  for (auto& cert : spiffe_data->ca_certs_) {
    const std::optional<uint32_t> tmp = Utility::getDaysUntilExpiration(cert.get(), time_source_);
    if (!tmp.has_value()) {
      return std::nullopt;
    } else if (tmp.value() < ret.value()) {
      ret = tmp;
    }
  }
  return ret;
}

std::vector<Envoy::Ssl::CertificateDetailsPtr> SPIFFEValidator::getCaCertInformation() const {
  auto spiffe_data = getSpiffeData();
  std::vector<Envoy::Ssl::CertificateDetailsPtr> ca_details;
  for (const auto& cert : spiffe_data->ca_certs_) {
    ca_details.push_back(Utility::certificateDetails(cert.get(), getCaFileName(), time_source_));
    ca_details.back()->set_name(caCertName(ca_details.size() - 1));
  }
  return ca_details;
};

class SPIFFEValidatorFactory : public CertValidatorFactory {
public:
  absl::StatusOr<CertValidatorPtr>
  createCertValidator(const Envoy::Ssl::CertificateValidationContextConfig* config, SslStats& stats,
                      Server::Configuration::CommonFactoryContext& context,
                      Stats::Scope& scope) override {
    ASSERT(config != nullptr);
    SPIFFEConfig message;
    RETURN_IF_NOT_OK(Config::Utility::translateOpaqueConfig(
        config->customValidatorConfig().value().typed_config(),
        ProtobufMessage::getStrictValidationVisitor(), message));
    absl::Status creation_status = absl::OkStatus();
    auto validator =
        std::make_unique<SPIFFEValidator>(config, message, stats, context, scope, creation_status);
    RETURN_IF_NOT_OK(creation_status);
    return validator;
  }

  std::string name() const override { return "envoy.tls.cert_validator.spiffe"; }
};

REGISTER_FACTORY(SPIFFEValidatorFactory, CertValidatorFactory);

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy

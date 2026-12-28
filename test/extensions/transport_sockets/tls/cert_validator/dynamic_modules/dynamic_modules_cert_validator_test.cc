#include <filesystem>
#include <fstream>

#include "envoy/extensions/transport_sockets/tls/cert_validator/dynamic_modules/v3/dynamic_modules.pb.h"
#include "envoy/router/string_accessor.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/hex.h"
#include "source/common/crypto/utility.h"
#include "source/common/tls/cert_validator/cert_validator.h"
#include "source/common/tls/stats.h"
#include "source/extensions/transport_sockets/tls/cert_validator/dynamic_modules/config.h"

#include "test/common/tls/cert_validator/test_common.h"
#include "test/common/tls/ssl_test_utility.h"
#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/environment.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"
#include "openssl/ssl.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {
namespace DynamicModules {
namespace {

using ::Envoy::StatusHelpers::HasStatusMessage;
using ::Envoy::StatusHelpers::IsOk;
using ::Envoy::StatusHelpers::IsOkAndHolds;
using ::testing::NiceMock;
using ::testing::Not;

class DynamicModuleCertValidatorTest : public testing::Test {
protected:
  DynamicModuleCertValidatorTest()
      : api_(Api::createApiForTest()), stats_(generateSslStats(*store_.rootScope())) {
    Envoy::Extensions::DynamicModules::DynamicModulesTestEnvironment::setModulesSearchPath();
  }

  // Helper to create a config that loads the dynamic module by the C test program name and
  // creates the in-module config. Returns the shared config pointer or an error.
  absl::StatusOr<DynamicModuleCertValidatorConfigSharedPtr>
  createConfig(const std::string& module_name, const std::string& validator_name = "test",
               const std::string& validator_config = "") {
    auto module =
        Envoy::Extensions::DynamicModules::newDynamicModuleByName(module_name, false, false);
    if (!module.ok()) {
      return module.status();
    }
    return newDynamicModuleCertValidatorConfig(validator_name, validator_config,
                                               std::move(module.value()));
  }

  // Returns the verify mode that ContextImpl and ServerContextImpl leave on an SSL_CTX for the
  // cert_validator_verify_mode module configured to ask for `module_mode`. ContextImpl reads the
  // module's mode through initializeSslContexts before ServerContextImpl calls
  // addClientValidationContext, so the helper runs them in that order.
  int appliedVerifyMode(const std::string& module_mode, bool require_client_cert) {
    auto config_or_error = createConfig("cert_validator_verify_mode", "test", module_mode);
    if (!config_or_error.ok()) {
      ADD_FAILURE() << config_or_error.status();
      return -1;
    }
    DynamicModuleCertValidator validator(config_or_error.value(), stats_);
    CSmartPtr<SSL_CTX, SSL_CTX_free> ssl_ctx(SSL_CTX_new(TLS_method()));
    auto verify_mode = validator.initializeSslContexts({ssl_ctx.get()}, false, *store_.rootScope());
    if (!verify_mode.ok()) {
      ADD_FAILURE() << verify_mode.status();
      return -1;
    }
    // ContextImpl installs the module's mode with its custom verify callback, unless the module
    // asks for no verification.
    if (*verify_mode != SSL_VERIFY_NONE) {
      SSL_CTX_set_custom_verify(
          ssl_ctx.get(), *verify_mode,
          [](SSL*, uint8_t*)->enum ssl_verify_result_t { return ssl_verify_ok; });
    }
    EXPECT_OK(validator.addClientValidationContext(ssl_ctx.get(), require_client_cert));
    return SSL_CTX_get_verify_mode(ssl_ctx.get());
  }

  Api::ApiPtr api_;
  Stats::TestUtil::TestStore store_;
  SslStats stats_;
  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context_;
};

// =============================================================================
// Config creation tests.
// =============================================================================

// Pull the shared dynamic-modules test helper into scope.
using ::Envoy::Extensions::DynamicModules::appliedMemoryLimit;
using ::Envoy::Extensions::DynamicModules::failureCounter;

TEST_F(DynamicModuleCertValidatorTest, ConfigNewSuccess) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);
  EXPECT_NE(config_or_error.value()->in_module_config_, nullptr);
}

TEST_F(DynamicModuleCertValidatorTest, ConfigNewReturnsNull) {
  auto config_or_error = createConfig("cert_validator_config_new_fail");
  ASSERT_THAT(config_or_error, HasStatusMessage(testing::HasSubstr(
                                   "Failed to initialize dynamic module cert validator config")));
}

TEST_F(DynamicModuleCertValidatorTest, ConfigNewModuleNotFound) {
  auto module =
      Envoy::Extensions::DynamicModules::newDynamicModuleByName("nonexistent_module", false, false);
  EXPECT_THAT(module, Not(IsOk()));
}

TEST_F(DynamicModuleCertValidatorTest, ConfigNewMissingSymbol) {
  // The "no_op" module does not implement cert validator functions.
  auto config_or_error = createConfig("no_op");
  ASSERT_THAT(config_or_error, Not(IsOk()));
}

// =============================================================================
// doVerifyCertChain tests.
// =============================================================================

TEST_F(DynamicModuleCertValidatorTest, VerifyCertChainSuccess) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);

  // Load a real certificate for the chain.
  bssl::UniquePtr<X509> cert = readCertFromFile(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));

  bssl::UniquePtr<STACK_OF(X509)> cert_chain(sk_X509_new_null());
  // Transfer ownership to the stack which frees elements via `sk_X509_pop_free`.
  sk_X509_push(cert_chain.get(), cert.release());

  CSmartPtr<SSL_CTX, SSL_CTX_free> ssl_ctx(SSL_CTX_new(TLS_method()));
  auto results = validator.doVerifyCertChain(*cert_chain, nullptr, nullptr, *ssl_ctx, {}, false,
                                             "example.com");
  EXPECT_EQ(ValidationResults::ValidationStatus::Successful, results.status);
  EXPECT_EQ(Envoy::Ssl::ClientValidationStatus::Validated, results.detailed_status);
  EXPECT_FALSE(results.tls_alert.has_value());
  EXPECT_FALSE(results.error_details.has_value());
}

TEST_F(DynamicModuleCertValidatorTest, VerifyCertChainFailure) {
  auto config_or_error = createConfig("cert_validator_fail");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);

  bssl::UniquePtr<X509> cert = readCertFromFile(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));

  bssl::UniquePtr<STACK_OF(X509)> cert_chain(sk_X509_new_null());
  sk_X509_push(cert_chain.get(), cert.release());

  CSmartPtr<SSL_CTX, SSL_CTX_free> ssl_ctx(SSL_CTX_new(TLS_method()));
  auto results = validator.doVerifyCertChain(*cert_chain, nullptr, nullptr, *ssl_ctx, {}, false,
                                             "example.com");
  EXPECT_EQ(ValidationResults::ValidationStatus::Failed, results.status);
  EXPECT_EQ(Envoy::Ssl::ClientValidationStatus::Failed, results.detailed_status);
  ASSERT_TRUE(results.tls_alert.has_value());
  // SSL_AD_BAD_CERTIFICATE = 42.
  EXPECT_EQ(42, results.tls_alert.value());
  ASSERT_TRUE(results.error_details.has_value());
  EXPECT_EQ("certificate rejected by module", results.error_details.value());
  EXPECT_EQ(1, stats_.fail_verify_error_.value());
}

TEST_F(DynamicModuleCertValidatorTest, VerifyCertChainEmptyChain) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);

  bssl::UniquePtr<STACK_OF(X509)> cert_chain(sk_X509_new_null());

  CSmartPtr<SSL_CTX, SSL_CTX_free> ssl_ctx(SSL_CTX_new(TLS_method()));
  auto results =
      validator.doVerifyCertChain(*cert_chain, nullptr, nullptr, *ssl_ctx, {}, false, "");
  EXPECT_EQ(ValidationResults::ValidationStatus::Failed, results.status);
  EXPECT_EQ(Envoy::Ssl::ClientValidationStatus::NoClientCertificate, results.detailed_status);
  EXPECT_EQ(1, stats_.fail_verify_error_.value());
}

TEST_F(DynamicModuleCertValidatorTest, VerifyCertChainDerEncodingError) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);

  // Push a null X509 pointer into the chain to trigger a DER encoding failure.
  bssl::UniquePtr<STACK_OF(X509)> cert_chain(sk_X509_new_null());
  sk_X509_push(cert_chain.get(), nullptr);

  CSmartPtr<SSL_CTX, SSL_CTX_free> ssl_ctx(SSL_CTX_new(TLS_method()));
  auto results =
      validator.doVerifyCertChain(*cert_chain, nullptr, nullptr, *ssl_ctx, {}, false, "");
  EXPECT_EQ(ValidationResults::ValidationStatus::Failed, results.status);
  EXPECT_EQ(Envoy::Ssl::ClientValidationStatus::Failed, results.detailed_status);
  EXPECT_FALSE(results.tls_alert.has_value());
  ASSERT_TRUE(results.error_details.has_value());
  EXPECT_EQ("verify cert failed: DER encoding error", results.error_details.value());
  EXPECT_EQ(1, stats_.fail_verify_error_.value());
}

TEST_F(DynamicModuleCertValidatorTest, VerifyCertChainNoClientCertificateStatus) {
  auto config_or_error = createConfig("cert_validator_no_client_cert");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);

  bssl::UniquePtr<X509> cert = readCertFromFile(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));

  bssl::UniquePtr<STACK_OF(X509)> cert_chain(sk_X509_new_null());
  sk_X509_push(cert_chain.get(), cert.release());

  CSmartPtr<SSL_CTX, SSL_CTX_free> ssl_ctx(SSL_CTX_new(TLS_method()));
  auto results = validator.doVerifyCertChain(*cert_chain, nullptr, nullptr, *ssl_ctx, {}, false,
                                             "example.com");
  EXPECT_EQ(ValidationResults::ValidationStatus::Failed, results.status);
  EXPECT_EQ(Envoy::Ssl::ClientValidationStatus::NoClientCertificate, results.detailed_status);
  EXPECT_EQ(1, stats_.fail_verify_error_.value());
}

TEST_F(DynamicModuleCertValidatorTest, VerifyCertChainNotValidatedDefaultStatus) {
  auto config_or_error = createConfig("cert_validator_not_validated");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);

  bssl::UniquePtr<X509> cert = readCertFromFile(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));

  bssl::UniquePtr<STACK_OF(X509)> cert_chain(sk_X509_new_null());
  sk_X509_push(cert_chain.get(), cert.release());

  CSmartPtr<SSL_CTX, SSL_CTX_free> ssl_ctx(SSL_CTX_new(TLS_method()));
  auto results = validator.doVerifyCertChain(*cert_chain, nullptr, nullptr, *ssl_ctx, {}, false,
                                             "example.com");
  EXPECT_EQ(ValidationResults::ValidationStatus::Successful, results.status);
  // Module explicitly returns NotValidated detailed status.
  EXPECT_EQ(Envoy::Ssl::ClientValidationStatus::NotValidated, results.detailed_status);
}

TEST_F(DynamicModuleCertValidatorTest, VerifyCertChainMultipleCerts) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);

  bssl::UniquePtr<X509> cert1 = readCertFromFile(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  bssl::UniquePtr<X509> cert2 = readCertFromFile(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));

  bssl::UniquePtr<STACK_OF(X509)> cert_chain(sk_X509_new_null());
  sk_X509_push(cert_chain.get(), cert1.release());
  sk_X509_push(cert_chain.get(), cert2.release());

  CSmartPtr<SSL_CTX, SSL_CTX_free> ssl_ctx(SSL_CTX_new(TLS_method()));
  auto results = validator.doVerifyCertChain(*cert_chain, nullptr, nullptr, *ssl_ctx, {}, false,
                                             "example.com");
  EXPECT_EQ(ValidationResults::ValidationStatus::Successful, results.status);
  EXPECT_EQ(Envoy::Ssl::ClientValidationStatus::Validated, results.detailed_status);
}

TEST_F(DynamicModuleCertValidatorTest, VerifyCertChainWithIsServerTrue) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);

  bssl::UniquePtr<X509> cert = readCertFromFile(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));

  bssl::UniquePtr<STACK_OF(X509)> cert_chain(sk_X509_new_null());
  sk_X509_push(cert_chain.get(), cert.release());

  CSmartPtr<SSL_CTX, SSL_CTX_free> ssl_ctx(SSL_CTX_new(TLS_method()));
  auto results =
      validator.doVerifyCertChain(*cert_chain, nullptr, nullptr, *ssl_ctx, {}, true, "example.com");
  EXPECT_EQ(ValidationResults::ValidationStatus::Successful, results.status);
}

// =============================================================================
// initializeSslContexts tests.
// =============================================================================

TEST_F(DynamicModuleCertValidatorTest, InitializeSslContextsReturnsVerifyMode) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);

  Stats::Scope& scope = *store_.rootScope();
  auto result = validator.initializeSslContexts({}, false, scope);
  // cert_validator_no_op returns SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT = 0x03.
  ASSERT_THAT(result, IsOkAndHolds(0x03));
}

TEST_F(DynamicModuleCertValidatorTest, InitializeSslContextsHandshakerProvidesCerts) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);

  Stats::Scope& scope = *store_.rootScope();
  auto result = validator.initializeSslContexts({}, true, scope);
  ASSERT_THAT(result, IsOkAndHolds(0x03));
}

// =============================================================================
// updateDigestForSessionId tests.
// =============================================================================

TEST_F(DynamicModuleCertValidatorTest, UpdateDigestForSessionId) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);

  bssl::ScopedEVP_MD_CTX md;
  EVP_DigestInit(md.get(), EVP_sha256());
  uint8_t hash_buffer[EVP_MAX_MD_SIZE];
  unsigned hash_length = 0;

  // Should not crash and should update the digest.
  EXPECT_NO_THROW(validator.updateDigestForSessionId(md, hash_buffer, hash_length));

  // Finalize and verify the digest is non-trivial.
  unsigned final_length = 0;
  EVP_DigestFinal(md.get(), hash_buffer, &final_length);
  EXPECT_GT(final_length, 0u);
}

TEST_F(DynamicModuleCertValidatorTest, UpdateDigestForSessionIdEmptyDigest) {
  auto config_or_error = createConfig("cert_validator_empty_digest");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);

  bssl::ScopedEVP_MD_CTX md;
  EVP_DigestInit(md.get(), EVP_sha256());
  uint8_t hash_buffer[EVP_MAX_MD_SIZE];
  unsigned hash_length = 0;

  // Should not crash even when the module returns empty digest data.
  EXPECT_NO_THROW(validator.updateDigestForSessionId(md, hash_buffer, hash_length));

  // Finalize and verify the digest is non-trivial (name and config are still hashed).
  unsigned final_length = 0;
  EVP_DigestFinal(md.get(), hash_buffer, &final_length);
  EXPECT_GT(final_length, 0u);
}

// =============================================================================
// Other CertValidator interface tests.
// =============================================================================

TEST_F(DynamicModuleCertValidatorTest, DaysUntilFirstCertExpiresReturnsNullopt) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);
  EXPECT_FALSE(validator.daysUntilFirstCertExpires().has_value());
}

TEST_F(DynamicModuleCertValidatorTest, GetCaFileNameReturnsEmpty) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);
  EXPECT_EQ("", validator.getCaFileName());
}

TEST_F(DynamicModuleCertValidatorTest, GetCaCertInformationReturnsEmpty) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);
  EXPECT_TRUE(validator.getCaCertInformation().empty());
}

// =============================================================================
// addClientValidationContext tests.
// =============================================================================

// A module that asks for a mandatory client certificate keeps it when the listener leaves
// require_client_certificate unset, since only a certificate the module sees can be validated.
TEST_F(DynamicModuleCertValidatorTest, AddClientValidationContextKeepsMandatoryModuleMode) {
  EXPECT_EQ(SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, appliedVerifyMode("3", false));
  EXPECT_EQ(SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, appliedVerifyMode("3", true));
}

// A module that asks for an optional client certificate keeps it, and require_client_certificate
// makes it mandatory.
TEST_F(DynamicModuleCertValidatorTest, AddClientValidationContextKeepsOptionalModuleMode) {
  EXPECT_EQ(SSL_VERIFY_PEER, appliedVerifyMode("1", false));
  EXPECT_EQ(SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, appliedVerifyMode("1", true));
}

// A module that asks for no verification gets no client certificate request, rather than the
// SSL_VERIFY_PEER request the validator used to add. With require_client_certificate set, Envoy
// still demands a certificate.
TEST_F(DynamicModuleCertValidatorTest, AddClientValidationContextModuleModeNone) {
  EXPECT_EQ(SSL_VERIFY_NONE, appliedVerifyMode("0", false));
  EXPECT_EQ(SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, appliedVerifyMode("0", true));
}

// BoringSSL ignores SSL_VERIFY_FAIL_IF_NO_PEER_CERT on a server that does not also ask for
// SSL_VERIFY_PEER, so a module that returns only the first flag still gets a certificate request.
TEST_F(DynamicModuleCertValidatorTest, AddClientValidationContextModuleModeFailIfNoPeerCertOnly) {
  EXPECT_EQ(SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, appliedVerifyMode("2", false));
  EXPECT_EQ(SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, appliedVerifyMode("2", true));
}

// =============================================================================
// Factory tests.
// =============================================================================

TEST_F(DynamicModuleCertValidatorTest, FactoryCreateCertValidator) {
  // Build a TypedExtensionConfig that wraps our DynamicModuleCertValidatorConfig proto.
  const std::string yaml = R"EOF(
name: envoy.tls.cert_validator.dynamic_modules
typed_config:
  "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.cert_validator.dynamic_modules.v3.DynamicModuleCertValidatorConfig
  dynamic_module_config:
    name: cert_validator_no_op
  validator_name: test
)EOF";
  envoy::config::core::v3::TypedExtensionConfig typed_conf;
  TestUtility::loadFromYaml(yaml, typed_conf);
  TestCertificateValidationContextConfig validation_config(typed_conf);

  DynamicModuleCertValidatorFactory factory;
  EXPECT_EQ("envoy.tls.cert_validator.dynamic_modules", factory.name());

  auto result = factory.createCertValidator(&validation_config, stats_, factory_context_,
                                            *store_.rootScope());
  ASSERT_THAT(result, IsOkAndHolds(::testing::NotNull()));

  // The happy path emits no load-failure counters.
  EXPECT_EQ(0U, failureCounter(factory_context_.serverScope(), "module_load_error", "test"));
  EXPECT_EQ(0U, failureCounter(factory_context_.serverScope(), "config_init_error", "test"));
}

// Load the module via the ``module.local.filename`` data source instead of by name.
TEST_F(DynamicModuleCertValidatorTest, FactoryCreateCertValidatorWithLocalFile) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
name: envoy.tls.cert_validator.dynamic_modules
typed_config:
  "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.cert_validator.dynamic_modules.v3.DynamicModuleCertValidatorConfig
  dynamic_module_config:
    module:
      local:
        filename: {{ test_rundir }}/test/extensions/dynamic_modules/test_data/c/libcert_validator_no_op.so
  validator_name: test
)EOF");
  envoy::config::core::v3::TypedExtensionConfig typed_conf;
  TestUtility::loadFromYaml(yaml, typed_conf);
  TestCertificateValidationContextConfig validation_config(typed_conf);

  DynamicModuleCertValidatorFactory factory;
  auto result = factory.createCertValidator(&validation_config, stats_, factory_context_,
                                            *store_.rootScope());
  ASSERT_THAT(result, IsOkAndHolds(::testing::NotNull()));
}

// Remote module sources are not supported for cert validators, which have no server factory
// context.
TEST_F(DynamicModuleCertValidatorTest, FactoryCreateCertValidatorRemoteSourceRejected) {
  const std::string yaml = R"EOF(
name: envoy.tls.cert_validator.dynamic_modules
typed_config:
  "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.cert_validator.dynamic_modules.v3.DynamicModuleCertValidatorConfig
  dynamic_module_config:
    module:
      remote:
        http_uri:
          uri: https://example.com/module.so
          cluster: cluster_1
          timeout: 5s
        sha256: abc123
  validator_name: test
)EOF";
  envoy::config::core::v3::TypedExtensionConfig typed_conf;
  TestUtility::loadFromYaml(yaml, typed_conf);
  TestCertificateValidationContextConfig validation_config(typed_conf);

  DynamicModuleCertValidatorFactory factory;
  auto result = factory.createCertValidator(&validation_config, stats_, factory_context_,
                                            *store_.rootScope());
  EXPECT_THAT(result, Not(IsOk()));
  EXPECT_EQ(1U, failureCounter(factory_context_.serverScope(), "remote_fetch_error", "test"));
  EXPECT_EQ(0U, failureCounter(factory_context_.serverScope(), "module_load_error", "test"));
}

// A remote module source is rejected even when a module with its SHA-256 is already cached.
TEST_F(DynamicModuleCertValidatorTest, FactoryCreateCertValidatorCachedRemoteSourceRejected) {
  const std::string module_path =
      Envoy::Extensions::DynamicModules::testSharedObjectPath("cert_validator_no_op", "c");
  std::ifstream input(module_path, std::ios::binary);
  ASSERT_TRUE(input.good());
  Buffer::OwnedImpl module_bytes(
      std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>()));
  const std::string sha256 =
      Hex::encode(Envoy::Common::Crypto::UtilitySingleton::get().getSha256Digest(module_bytes));
  const std::filesystem::path cached = Envoy::Extensions::DynamicModules::moduleTempPath(sha256);
  std::filesystem::create_directories(cached.parent_path());
  std::filesystem::copy_file(module_path, cached,
                             std::filesystem::copy_options::overwrite_existing);
  // The copy keeps the read-only attribute of the Bazel output on Windows, which would prevent
  // removing the cached file later.
  std::filesystem::permissions(cached, std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::add);

  const std::string yaml = fmt::format(R"EOF(
name: envoy.tls.cert_validator.dynamic_modules
typed_config:
  "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.cert_validator.dynamic_modules.v3.DynamicModuleCertValidatorConfig
  dynamic_module_config:
    module:
      remote:
        http_uri:
          uri: https://example.com/module.so
          cluster: cluster_1
          timeout: 5s
        sha256: {}
  validator_name: test
)EOF",
                                       sha256);
  envoy::config::core::v3::TypedExtensionConfig typed_conf;
  TestUtility::loadFromYaml(yaml, typed_conf);
  TestCertificateValidationContextConfig validation_config(typed_conf);

  DynamicModuleCertValidatorFactory factory;
  auto result = factory.createCertValidator(&validation_config, stats_, factory_context_,
                                            *store_.rootScope());
  EXPECT_THAT(result, HasStatusMessage(testing::HasSubstr("does not support remote module")));
  EXPECT_EQ(1U, failureCounter(factory_context_.serverScope(), "remote_fetch_error", "test"));
  EXPECT_EQ(0U, failureCounter(factory_context_.serverScope(), "module_load_error", "test"));
  std::filesystem::remove(cached);
}

TEST_F(DynamicModuleCertValidatorTest, FactoryCreateCertValidatorWithValidatorConfig) {
  const std::string yaml = R"EOF(
name: envoy.tls.cert_validator.dynamic_modules
typed_config:
  "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.cert_validator.dynamic_modules.v3.DynamicModuleCertValidatorConfig
  dynamic_module_config:
    name: cert_validator_no_op
  validator_name: test
  validator_config:
    "@type": type.googleapis.com/google.protobuf.StringValue
    value: "some_config"
)EOF";
  envoy::config::core::v3::TypedExtensionConfig typed_conf;
  TestUtility::loadFromYaml(yaml, typed_conf);
  TestCertificateValidationContextConfig validation_config(typed_conf);

  DynamicModuleCertValidatorFactory factory;
  auto result = factory.createCertValidator(&validation_config, stats_, factory_context_,
                                            *store_.rootScope());
  ASSERT_THAT(result, IsOkAndHolds(::testing::NotNull()));
}

TEST_F(DynamicModuleCertValidatorTest, FactoryCreateCertValidatorInvalidValidatorConfig) {
  // The module loads successfully, but the validator_config Any cannot be unpacked, so the failure
  // is counted as config_init_error (not module_load_error). This is built programmatically because
  // a malformed Any cannot be expressed in YAML.
  envoy::extensions::transport_sockets::tls::cert_validator::dynamic_modules::v3::
      DynamicModuleCertValidatorConfig dm_config;
  dm_config.mutable_dynamic_module_config()->set_name("cert_validator_no_op");
  dm_config.set_validator_name("test");
  // Claims to be a StringValue but the value is not a valid encoding, so knownAnyToBytes fails.
  auto* any = dm_config.mutable_validator_config();
  any->set_type_url("type.googleapis.com/google.protobuf.StringValue");
  any->set_value("invalid_binary_data_that_cannot_be_unpacked_as_string_value");

  envoy::config::core::v3::TypedExtensionConfig typed_conf;
  typed_conf.set_name("envoy.tls.cert_validator.dynamic_modules");
  std::ignore = typed_conf.mutable_typed_config()->PackFrom(dm_config);
  TestCertificateValidationContextConfig validation_config(typed_conf);

  DynamicModuleCertValidatorFactory factory;
  auto result = factory.createCertValidator(&validation_config, stats_, factory_context_,
                                            *store_.rootScope());
  ASSERT_THAT(result, Not(IsOk()));

  EXPECT_EQ(1U, failureCounter(factory_context_.serverScope(), "config_init_error", "test"));
  EXPECT_EQ(0U, failureCounter(factory_context_.serverScope(), "module_load_error", "test"));
}

TEST_F(DynamicModuleCertValidatorTest, FactoryCreateCertValidatorConfigNewFails) {
  const std::string yaml = R"EOF(
name: envoy.tls.cert_validator.dynamic_modules
typed_config:
  "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.cert_validator.dynamic_modules.v3.DynamicModuleCertValidatorConfig
  dynamic_module_config:
    name: cert_validator_config_new_fail
  validator_name: test
)EOF";
  envoy::config::core::v3::TypedExtensionConfig typed_conf;
  TestUtility::loadFromYaml(yaml, typed_conf);
  TestCertificateValidationContextConfig validation_config(typed_conf);

  DynamicModuleCertValidatorFactory factory;
  auto result = factory.createCertValidator(&validation_config, stats_, factory_context_,
                                            *store_.rootScope());
  ASSERT_THAT(result, HasStatusMessage(testing::HasSubstr(
                          "Failed to initialize dynamic module cert validator config")));

  // The module loads fine but its config creation fails, counted as config_init_error.
  EXPECT_EQ(1U, failureCounter(factory_context_.serverScope(), "config_init_error", "test"));
  EXPECT_EQ(0U, failureCounter(factory_context_.serverScope(), "module_load_error", "test"));
}

TEST_F(DynamicModuleCertValidatorTest, FactoryCreateCertValidatorMemoryLimitAccepted) {
  const std::string yaml = R"EOF(
name: envoy.tls.cert_validator.dynamic_modules
typed_config:
  "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.cert_validator.dynamic_modules.v3.DynamicModuleCertValidatorConfig
  dynamic_module_config:
    name: cert_validator_no_op
    memory_limit_bytes: 1048576
  validator_name: test
)EOF";
  envoy::config::core::v3::TypedExtensionConfig typed_conf;
  TestUtility::loadFromYaml(yaml, typed_conf);
  TestCertificateValidationContextConfig validation_config(typed_conf);

  DynamicModuleCertValidatorFactory factory;
  auto result = factory.createCertValidator(&validation_config, stats_, factory_context_,
                                            *store_.rootScope());
  ASSERT_THAT(result, IsOkAndHolds(::testing::NotNull()));
  EXPECT_EQ(0U, failureCounter(factory_context_.serverScope(), "memory_limit_error", "test"));
  // The validator holds the limit that its configuration requests for as long as it lives.
  EXPECT_EQ(1U << 20, appliedMemoryLimit("cert_validator_no_op"));
  result->reset();
  EXPECT_EQ(0U, appliedMemoryLimit("cert_validator_no_op").value_or(0));
}

TEST_F(DynamicModuleCertValidatorTest, FactoryCreateCertValidatorMemoryLimitUnsupported) {
  const std::string yaml = R"EOF(
name: envoy.tls.cert_validator.dynamic_modules
typed_config:
  "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.cert_validator.dynamic_modules.v3.DynamicModuleCertValidatorConfig
  dynamic_module_config:
    name: cert_validator_fail
    memory_limit_bytes: 1048576
  validator_name: test
)EOF";
  envoy::config::core::v3::TypedExtensionConfig typed_conf;
  TestUtility::loadFromYaml(yaml, typed_conf);
  TestCertificateValidationContextConfig validation_config(typed_conf);

  DynamicModuleCertValidatorFactory factory;
  auto result = factory.createCertValidator(&validation_config, stats_, factory_context_,
                                            *store_.rootScope());
  ASSERT_THAT(result, HasStatusMessage(testing::HasSubstr(
                          "does not export envoy_dynamic_module_on_program_set_memory_limit")));

  // The module loads fine but does not accept the limit, counted as memory_limit_error.
  EXPECT_EQ(1U, failureCounter(factory_context_.serverScope(), "memory_limit_error", "test"));
  EXPECT_EQ(0U, failureCounter(factory_context_.serverScope(), "module_load_error", "test"));
}

TEST_F(DynamicModuleCertValidatorTest, FactoryCreateCertValidatorModuleNotFound) {
  const std::string yaml = R"EOF(
name: envoy.tls.cert_validator.dynamic_modules
typed_config:
  "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.cert_validator.dynamic_modules.v3.DynamicModuleCertValidatorConfig
  dynamic_module_config:
    name: nonexistent_module
  validator_name: test
)EOF";
  envoy::config::core::v3::TypedExtensionConfig typed_conf;
  TestUtility::loadFromYaml(yaml, typed_conf);
  TestCertificateValidationContextConfig validation_config(typed_conf);

  DynamicModuleCertValidatorFactory factory;
  auto result = factory.createCertValidator(&validation_config, stats_, factory_context_,
                                            *store_.rootScope());
  ASSERT_THAT(result, Not(IsOk()));

  EXPECT_EQ(1U, failureCounter(factory_context_.serverScope(), "module_load_error", "test"));
}

// =============================================================================
// Filter state callback tests.
// =============================================================================

TEST_F(DynamicModuleCertValidatorTest, FilterStateSetAndGet) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  // Set up mock transport socket callbacks to provide filter state access.
  NiceMock<Network::MockTransportSocketCallbacks> transport_callbacks;
  CertValidatorCallContext call_context;
  call_context.callbacks = &transport_callbacks;

  const std::string key = "test.key";
  const std::string value = "test.value";

  bool ok = envoy_dynamic_module_callback_cert_validator_set_filter_state(
      static_cast<void*>(&call_context), {const_cast<char*>(key.data()), key.size()},
      {const_cast<char*>(value.data()), value.size()});
  EXPECT_TRUE(ok);

  // Verify by reading it back.
  envoy_dynamic_module_type_envoy_buffer result_buf;
  ok = envoy_dynamic_module_callback_cert_validator_get_filter_state(
      static_cast<void*>(&call_context), {const_cast<char*>(key.data()), key.size()}, &result_buf);
  EXPECT_TRUE(ok);
  EXPECT_EQ(value.size(), result_buf.length);
  EXPECT_EQ(value, std::string(result_buf.ptr, result_buf.length));
}

TEST_F(DynamicModuleCertValidatorTest, FilterStateGetNonExisting) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  NiceMock<Network::MockTransportSocketCallbacks> transport_callbacks;
  CertValidatorCallContext call_context;
  call_context.callbacks = &transport_callbacks;

  const std::string key = "nonexistent.key";
  envoy_dynamic_module_type_envoy_buffer result_buf;
  bool ok = envoy_dynamic_module_callback_cert_validator_get_filter_state(
      static_cast<void*>(&call_context), {const_cast<char*>(key.data()), key.size()}, &result_buf);
  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, result_buf.ptr);
  EXPECT_EQ(0, result_buf.length);
}

TEST_F(DynamicModuleCertValidatorTest, FilterStateSetNullCallbacks) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  // The call context has no callbacks, so filter state is unavailable.
  CertValidatorCallContext call_context;
  const std::string key = "test.key";
  const std::string value = "test.value";

  bool ok = envoy_dynamic_module_callback_cert_validator_set_filter_state(
      static_cast<void*>(&call_context), {const_cast<char*>(key.data()), key.size()},
      {const_cast<char*>(value.data()), value.size()});
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleCertValidatorTest, FilterStateGetNullCallbacks) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  // The call context has no callbacks, so filter state is unavailable.
  CertValidatorCallContext call_context;
  const std::string key = "test.key";
  envoy_dynamic_module_type_envoy_buffer result_buf;
  bool ok = envoy_dynamic_module_callback_cert_validator_get_filter_state(
      static_cast<void*>(&call_context), {const_cast<char*>(key.data()), key.size()}, &result_buf);
  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, result_buf.ptr);
  EXPECT_EQ(0, result_buf.length);
}

TEST_F(DynamicModuleCertValidatorTest, FilterStateSetNullKey) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  NiceMock<Network::MockTransportSocketCallbacks> transport_callbacks;
  CertValidatorCallContext call_context;
  call_context.callbacks = &transport_callbacks;

  const std::string value = "test.value";
  bool ok = envoy_dynamic_module_callback_cert_validator_set_filter_state(
      static_cast<void*>(&call_context), {nullptr, 0},
      {const_cast<char*>(value.data()), value.size()});
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleCertValidatorTest, FilterStateSetNullValue) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  NiceMock<Network::MockTransportSocketCallbacks> transport_callbacks;
  CertValidatorCallContext call_context;
  call_context.callbacks = &transport_callbacks;

  const std::string key = "test.key";
  bool ok = envoy_dynamic_module_callback_cert_validator_set_filter_state(
      static_cast<void*>(&call_context), {const_cast<char*>(key.data()), key.size()}, {nullptr, 0});
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleCertValidatorTest, FilterStateGetNullKey) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  NiceMock<Network::MockTransportSocketCallbacks> transport_callbacks;
  CertValidatorCallContext call_context;
  call_context.callbacks = &transport_callbacks;

  envoy_dynamic_module_type_envoy_buffer result_buf;
  bool ok = envoy_dynamic_module_callback_cert_validator_get_filter_state(
      static_cast<void*>(&call_context), {nullptr, 0}, &result_buf);
  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, result_buf.ptr);
  EXPECT_EQ(0, result_buf.length);
}

TEST_F(DynamicModuleCertValidatorTest, FilterStateSetEmptyValue) {
  auto config_or_error = createConfig("cert_validator_no_op");
  ASSERT_OK(config_or_error);

  NiceMock<Network::MockTransportSocketCallbacks> transport_callbacks;
  CertValidatorCallContext call_context;
  call_context.callbacks = &transport_callbacks;

  const std::string key = "test.key";
  const std::string empty_value = "";

  bool ok = envoy_dynamic_module_callback_cert_validator_set_filter_state(
      static_cast<void*>(&call_context), {const_cast<char*>(key.data()), key.size()},
      {const_cast<char*>(empty_value.data()), empty_value.size()});
  // Empty value has a non-null pointer but zero length, so ptr check passes.
  EXPECT_TRUE(ok);

  // Verify by reading it back.
  envoy_dynamic_module_type_envoy_buffer result_buf;
  ok = envoy_dynamic_module_callback_cert_validator_get_filter_state(
      static_cast<void*>(&call_context), {const_cast<char*>(key.data()), key.size()}, &result_buf);
  EXPECT_TRUE(ok);
  EXPECT_EQ(0, result_buf.length);
}

TEST_F(DynamicModuleCertValidatorTest, FilterStateViaDoVerifyCertChain) {
  // This test uses the cert_validator_filter_state C module which sets and reads
  // filter state during do_verify_cert_chain.
  auto config_or_error = createConfig("cert_validator_filter_state");
  ASSERT_OK(config_or_error);

  DynamicModuleCertValidator validator(config_or_error.value(), stats_);

  bssl::UniquePtr<X509> cert = readCertFromFile(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));

  bssl::UniquePtr<STACK_OF(X509)> cert_chain(sk_X509_new_null());
  sk_X509_push(cert_chain.get(), cert.release());

  CSmartPtr<SSL_CTX, SSL_CTX_free> ssl_ctx(SSL_CTX_new(TLS_method()));

  NiceMock<Network::MockTransportSocketCallbacks> transport_callbacks;
  CertValidator::ExtraValidationContext validation_context{&transport_callbacks};

  auto results = validator.doVerifyCertChain(*cert_chain, nullptr, nullptr, *ssl_ctx,
                                             validation_context, false, "example.com");
  EXPECT_EQ(ValidationResults::ValidationStatus::Successful, results.status);
  EXPECT_EQ(Envoy::Ssl::ClientValidationStatus::Validated, results.detailed_status);

  // Verify the filter state was set on the connection's stream info.
  const auto* accessor = transport_callbacks.connection_.streamInfo()
                             .filterState()
                             ->getDataReadOnly<Router::StringAccessor>("cert_validator.test_key");
  ASSERT_NE(nullptr, accessor);
  EXPECT_EQ("cert_validator.test_value", accessor->asString());
}

} // namespace
} // namespace DynamicModules
} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy

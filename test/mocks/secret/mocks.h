#pragma once

#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"
#include "envoy/secret/secret_callbacks.h"
#include "envoy/secret/secret_manager.h"
#include "envoy/server/transport_socket_config.h"
#include "envoy/ssl/tls_certificate_config.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Secret {

class MockSecretManager : public SecretManager {
public:
  MockSecretManager();
  ~MockSecretManager() override;

  MOCK_METHOD(absl::Status, addStaticSecret,
              (const envoy::extensions::transport_sockets::tls::v3::Secret& secret));
  MOCK_METHOD(TlsCertificateConfigProviderSharedPtr, findStaticTlsCertificateProvider,
              (const std::string& name), (const));
  MOCK_METHOD(CertificateValidationContextConfigProviderSharedPtr,
              findStaticCertificateValidationContextProvider, (const std::string& name), (const));
  MOCK_METHOD(TlsSessionTicketKeysConfigProviderSharedPtr,
              findStaticTlsSessionTicketKeysContextProvider, (const std::string& name), (const));
  MOCK_METHOD(GenericSecretConfigProviderSharedPtr, findStaticGenericSecretProvider,
              (const std::string& name), (const));
  MOCK_METHOD(
      TlsCertificateConfigProviderSharedPtr, createInlineTlsCertificateProvider,
      (const envoy::extensions::transport_sockets::tls::v3::TlsCertificate& tls_certificate));
  MOCK_METHOD(CertificateValidationContextConfigProviderSharedPtr,
              createInlineCertificateValidationContextProvider,
              (const envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext&
                   certificate_validation_context));
  MOCK_METHOD(TlsSessionTicketKeysConfigProviderSharedPtr, createInlineTlsSessionTicketKeysProvider,
              (const envoy::extensions::transport_sockets::tls::v3::TlsSessionTicketKeys&
                   tls_session_ticket_keys));
  MOCK_METHOD(GenericSecretConfigProviderSharedPtr, createInlineGenericSecretProvider,
              (const envoy::extensions::transport_sockets::tls::v3::GenericSecret& generic_secret));
  MOCK_METHOD(TlsCertificateConfigProviderSharedPtr, findOrCreateTlsCertificateProvider,
              (const envoy::config::core::v3::ConfigSource&, const std::string&,
               Server::Configuration::ServerFactoryContext&, OptRef<Init::Manager> init_manager,
               bool warm));
  MOCK_METHOD(CertificateValidationContextConfigProviderSharedPtr,
              findOrCreateCertificateValidationContextProvider,
              (const envoy::config::core::v3::ConfigSource& config_source,
               const std::string& config_name,
               Server::Configuration::ServerFactoryContext& server_context,
               Init::Manager& init_manager));
  MOCK_METHOD(TlsSessionTicketKeysConfigProviderSharedPtr,
              findOrCreateTlsSessionTicketKeysContextProvider,
              (const envoy::config::core::v3::ConfigSource&, const std::string&,
               Server::Configuration::ServerFactoryContext&, Init::Manager& init_manager));
  MOCK_METHOD(GenericSecretConfigProviderSharedPtr, findOrCreateGenericSecretProvider,
              (const envoy::config::core::v3::ConfigSource&, const std::string&,
               Server::Configuration::ServerFactoryContext&, OptRef<Init::Manager> init_manager,
               bool warm));
  MOCK_METHOD(std::vector<absl::string_view>, dynamicActiveSecretNames, (), (const));
  MOCK_METHOD(Common::CallbackHandlePtr, addSecretLifecycleCallbacks,
              (SecretLifecycleCallbacks & callbacks));
};

class MockSecretLifecycleCallbacks : public SecretLifecycleCallbacks {
public:
  MockSecretLifecycleCallbacks();
  ~MockSecretLifecycleCallbacks() override;
  MOCK_METHOD(void, onSecretAddOrUpdate, (absl::string_view name));
  MOCK_METHOD(void, onSecretRemoval, (absl::string_view name));
};

class MockSecretCallbacks : public SecretCallbacks {
public:
  MockSecretCallbacks();
  ~MockSecretCallbacks() override;
  MOCK_METHOD(absl::Status, onAddOrUpdateSecret, ());
};

class MockGenericSecretConfigProvider : public GenericSecretConfigProvider {
public:
  MockGenericSecretConfigProvider();
  ~MockGenericSecretConfigProvider() override;

  using SecretType = envoy::extensions::transport_sockets::tls::v3::GenericSecret;

  MOCK_METHOD(SecretType*, secret, (), (const));
  MOCK_METHOD(Common::CallbackHandlePtr, addValidationCallback,
              (std::function<absl::Status(const SecretType&)>));
  MOCK_METHOD(Common::CallbackHandlePtr, addUpdateCallback, (std::function<absl::Status()>));
  MOCK_METHOD(Common::CallbackHandlePtr, addRemoveCallback, (std::function<absl::Status()>));
  MOCK_METHOD(Common::CallbackHandlePtr, addUpdateFailureCallback, (std::function<void()>));
  MOCK_METHOD(const Init::Target*, initTarget, ());
  void start() override {}
};

} // namespace Secret
} // namespace Envoy

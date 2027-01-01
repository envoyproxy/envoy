#include "source/extensions/common/wasm/generic_secrets.h"

#include "source/common/common/assert.h"
#include "source/common/common/fmt.h"

namespace Envoy {
namespace Extensions {
namespace Common {
namespace Wasm {

absl::StatusOr<GenericSecretsSharedPtr>
GenericSecrets::create(const envoy::extensions::wasm::v3::PluginConfig& config,
                       Server::Configuration::ServerFactoryContext& context,
                       OptRef<Init::Manager> init_manager) {
  if (config.generic_secrets().empty()) {
    return nullptr;
  }
  // The secret manager and the thread local slot allocator are main thread only.
  ASSERT_IS_MAIN_OR_TEST_THREAD();

  // The proto constraints reject secret names and map keys that are empty or contain a NUL byte.
  auto secrets = std::make_shared<GenericSecrets>();
  for (const auto& [name, sds_secret_config] : config.generic_secrets()) {
    Secret::GenericSecretConfigProviderSharedPtr provider;
    if (sds_secret_config.has_sds_config()) {
      // Only a provider that joins an init manager may warm. Without one the secret manager starts
      // the provider right away, which would mark the init target it shares with every other
      // warming user of the secret as ready before the secret is delivered.
      provider = context.secretManager().findOrCreateGenericSecretProvider(
          sds_secret_config.sds_config(), sds_secret_config.name(), context, init_manager,
          /*warm=*/init_manager.has_value());
    } else {
      provider = context.secretManager().findStaticGenericSecretProvider(sds_secret_config.name());
      if (provider == nullptr) {
        return absl::InvalidArgumentError(
            fmt::format("generic secret '{}' refers to an unknown static secret '{}'", name,
                        sds_secret_config.name()));
      }
    }

    auto thread_local_provider = Secret::ThreadLocalGenericSecretProvider::create(
        std::move(provider), context.threadLocal(), context.api(), context.mainThreadDispatcher());
    if (!thread_local_provider.ok()) {
      return absl::Status(
          thread_local_provider.status().code(),
          fmt::format("generic secret '{}': {}", name, thread_local_provider.status().message()));
    }
    secrets->secrets_.emplace(name, std::move(thread_local_provider.value()));
  }
  return secrets;
}

OptRef<const std::string> GenericSecrets::get(absl::string_view name,
                                              absl::string_view entry) const {
  const auto it = secrets_.find(name);
  if (it == secrets_.end()) {
    return std::nullopt;
  }
  return entry.empty() ? it->second->secret() : it->second->secret(entry);
}

} // namespace Wasm
} // namespace Common
} // namespace Extensions
} // namespace Envoy

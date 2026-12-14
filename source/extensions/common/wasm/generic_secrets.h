#pragma once

#include <memory>
#include <string>

#include "envoy/common/optref.h"
#include "envoy/extensions/wasm/v3/wasm.pb.h"
#include "envoy/init/manager.h"
#include "envoy/server/factory_context.h"

#include "source/common/secret/secret_provider_impl.h"

#include "absl/container/flat_hash_map.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace Common {
namespace Wasm {

class GenericSecrets;
using GenericSecretsSharedPtr = std::shared_ptr<const GenericSecrets>;

/**
 * The generic secrets declared in ``PluginConfig.generic_secrets``, which the plugin reads through
 * the ``get_generic_secret`` foreign function.
 *
 * The secrets are subscribed on the main thread when the plugin configuration is created, and each
 * update is copied to every worker through a thread local slot, so reads are lock free. Destruction
 * is handed to the main thread when the last reference is dropped on a worker.
 */
class GenericSecrets {
public:
  /**
   * Subscribes to the secrets declared in the plugin configuration. Must be called on the main
   * thread.
   * @param init_manager the init manager that SDS secrets join, so that its owner does not finish
   * initializing until they are delivered. std::nullopt when the owner has already initialized,
   * in which case the subscriptions start right away, without warming.
   * @return the secrets, nullptr when the configuration declares none, or an error when a name
   * contains a NUL byte or a static secret does not exist.
   * @throw EnvoyException when an SDS subscription cannot be created from its config source.
   */
  static absl::StatusOr<GenericSecretsSharedPtr>
  create(const envoy::extensions::wasm::v3::PluginConfig& config,
         Server::Configuration::ServerFactoryContext& context, OptRef<Init::Manager> init_manager);

  /**
   * Reads a secret from the calling thread's copy. Can be called on the main thread or on a
   * worker.
   * @param name the key of the secret in ``PluginConfig.generic_secrets``.
   * @param entry the name of an entry of a multi-entry secret, or empty for a single-value secret.
   * @return no value when the name is not declared. Otherwise the current value, which is empty
   * while the secret has not been delivered or when the entry does not exist. The value refers to
   * the thread local copy, which the next secret update replaces, so callers must use or copy it
   * right away and not retain the reference.
   */
  OptRef<const std::string> get(absl::string_view name, absl::string_view entry) const;

private:
  absl::flat_hash_map<std::string, Secret::ThreadLocalGenericSecretProviderPtr> secrets_;
};

} // namespace Wasm
} // namespace Common
} // namespace Extensions
} // namespace Envoy

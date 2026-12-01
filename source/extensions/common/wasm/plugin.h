#pragma once

#include <memory>

#include "envoy/extensions/wasm/v3/wasm.pb.validate.h"
#include "envoy/local_info/local_info.h"

#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"

#include "include/proxy-wasm/wasm.h"

namespace Envoy {
namespace Extensions {
namespace Common {
namespace Wasm {

// clang-format off
using EnvironmentVariableMap = std::unordered_map<std::string, std::string>;
// clang-format on

class GenericSecrets;
using GenericSecretsSharedPtr = std::shared_ptr<const GenericSecrets>;

class WasmConfig {
public:
  WasmConfig(const envoy::extensions::wasm::v3::PluginConfig& config);
  const envoy::extensions::wasm::v3::PluginConfig& config() { return config_; }
  proxy_wasm::AllowedCapabilitiesMap& allowedCapabilities() { return allowed_capabilities_; }
  EnvironmentVariableMap& environmentVariables() { return envs_; }

private:
  const envoy::extensions::wasm::v3::PluginConfig config_;
  proxy_wasm::AllowedCapabilitiesMap allowed_capabilities_;
  EnvironmentVariableMap envs_;
};

using WasmConfigPtr = std::unique_ptr<WasmConfig>;

// Plugin contains the information for a filter/service.
class Plugin : public proxy_wasm::PluginBase {
public:
  /**
   * @param generic_secrets the secrets declared in the plugin configuration, see
   * GenericSecrets::create(). nullptr when the plugin declares none.
   */
  Plugin(const envoy::extensions::wasm::v3::PluginConfig& config,
         const LocalInfo::LocalInfo& local_info, GenericSecretsSharedPtr generic_secrets = nullptr)
      : PluginBase(
            config.name(), config.root_id(), config.vm_config().vm_id(),
            config.vm_config().runtime(),
            THROW_OR_RETURN_VALUE(MessageUtil::anyToBytes(config.configuration()), std::string),
            config.fail_open(), createPluginKey(config)),
        local_info_(local_info), wasm_config_(std::make_unique<WasmConfig>(config)),
        generic_secrets_(std::move(generic_secrets)) {}

  const LocalInfo::LocalInfo& localInfo() { return local_info_; }
  WasmConfig& wasmConfig() { return *wasm_config_; }
  // The secrets this plugin may read, or nullptr when it declares none. They are plugin specific,
  // so they are kept here rather than in the WasmConfig, which is shared by every plugin of a VM.
  const GenericSecrets* genericSecrets() const { return generic_secrets_.get(); }

private:
  static std::string createPluginKey(const envoy::extensions::wasm::v3::PluginConfig& config);

private:
  const LocalInfo::LocalInfo& local_info_;
  WasmConfigPtr wasm_config_;
  const GenericSecretsSharedPtr generic_secrets_;
};

using PluginSharedPtr = std::shared_ptr<Plugin>;

} // namespace Wasm
} // namespace Common
} // namespace Extensions
} // namespace Envoy

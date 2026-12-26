// NOLINT(namespace-envoy)
#include <string>
#include <tuple>

#ifndef NULL_PLUGIN
#include "proxy_wasm_intrinsics.h"

#include "source/extensions/common/wasm/ext/envoy_proxy_wasm_api.h"
#else
#include "source/extensions/common/wasm/ext/envoy_null_plugin.h"
#endif

#include "source/extensions/common/wasm/ext/redis_call.pb.h"

START_WASM_PLUGIN(RedisCallNullPlugin)

// A minimal module exercising the real redis_call delivery path through a loaded module's
// exported envoy_on_redis_call_result -- which the lighter-weight RedisCallForeignTest fixture
// never exercises, since it invokes the host-side Context's callback plumbing directly instead
// of going through a loaded module.
class RedisCallNullPluginRootContext : public EnvoyRootContext {
public:
  explicit RedisCallNullPluginRootContext(uint32_t id, std::string_view root_id)
      : EnvoyRootContext(id, root_id) {}

  bool onConfigure(size_t configuration_size) override;
  void onRedisCallResult(uint32_t call_id, uint32_t data_size) override;
};

static RegisterContextFactory
    register_RedisCallNullPluginRootContext(CONTEXT_FACTORY(EnvoyContext),
                                             ROOT_FACTORY(RedisCallNullPluginRootContext));

// Exercises the real proxy_call_foreign_function ABI boundary from guest code -- guest-side
// protobuf serialization of RedisCallArguments, the foreign-function lookup/invocation itself,
// and guest-side parsing of the returned RedisCallStartResult -- rather than the host-side-direct
// invocation RedisCallNullVmTest/RedisCallForeignTest's callRedis() test helpers use. Only runs
// when the plugin is configured with a serialized RedisCallArguments payload; tests that load
// this plugin with an empty configuration (and drive calls via callRedis() instead) are
// unaffected.
bool RedisCallNullPluginRootContext::onConfigure(size_t configuration_size) {
  if (configuration_size == 0) {
    return true;
  }
  auto configuration = getBufferBytes(WasmBufferType::PluginConfiguration, 0, configuration_size);
  envoy::source::extensions::common::wasm::RedisCallArguments args;
  if (!args.ParseFromString(configuration->toString())) {
    logWarn("RedisCallNullPluginRootContext::onConfigure parse_failure");
    return true;
  }
  std::string serialized_args;
  std::ignore = args.SerializeToString(&serialized_args);
  std::string function_name = "redis_call";
  char* response = nullptr;
  size_t response_size = 0;
  WasmResult call_result = proxy_call_foreign_function(
      function_name.data(), function_name.size(), serialized_args.data(), serialized_args.size(),
      &response, &response_size);
  if (call_result != WasmResult::Ok) {
    logWarn("RedisCallNullPluginRootContext::onConfigure start_status=" +
            std::to_string(static_cast<int>(call_result)));
    return true;
  }
  envoy::source::extensions::common::wasm::RedisCallStartResult start_result;
  if (!start_result.ParseFromString(std::string(response, response_size))) {
    logWarn("RedisCallNullPluginRootContext::onConfigure start_parse_failure");
  } else {
    logWarn("RedisCallNullPluginRootContext::onConfigure start_ok call_id=" +
            std::to_string(start_result.call_id()));
  }
  if (response != nullptr) {
    ::free(response);
  }
  return true;
}

void RedisCallNullPluginRootContext::onRedisCallResult(uint32_t call_id, uint32_t data_size) {
  auto data = getBufferBytes(WasmBufferType::CallData, 0, data_size);
  envoy::source::extensions::common::wasm::RedisCallResult result;
  if (!result.ParseFromString(data->toString())) {
    logWarn("RedisCallNullPluginRootContext::onRedisCallResult parse_failure");
    return;
  }
  logWarn("RedisCallNullPluginRootContext::onRedisCallResult call_id=" +
          std::to_string(call_id) + " status=" + std::to_string(static_cast<int>(result.status())) +
          " response=" + result.response());
}

END_WASM_PLUGIN

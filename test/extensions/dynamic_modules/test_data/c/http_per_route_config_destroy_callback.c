#include "source/extensions/dynamic_modules/abi/abi.h"

// The test passes an object that starts with this function pointer as the configuration bytes, and
// keeps it alive until the destroy hook has called it.
typedef void (*DestroyCallback)(const void* config);

envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

envoy_dynamic_module_type_http_filter_per_route_config_module_ptr
envoy_dynamic_module_on_http_filter_per_route_config_new(
    envoy_dynamic_module_type_envoy_buffer name, envoy_dynamic_module_type_envoy_buffer config) {
  return config.ptr;
}

void envoy_dynamic_module_on_http_filter_per_route_config_destroy(
    envoy_dynamic_module_type_http_filter_per_route_config_module_ptr filter_config_ptr) {
  (*(const DestroyCallback*)filter_config_ptr)(filter_config_ptr);
}

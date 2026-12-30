#include <stdbool.h>
#include <stddef.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

// A local address selector module without the config_new hook.
envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

void envoy_dynamic_module_on_local_address_selector_config_destroy(
    envoy_dynamic_module_type_local_address_selector_config_module_ptr config_module_ptr) {}

bool envoy_dynamic_module_on_local_address_selector_select(
    envoy_dynamic_module_type_local_address_selector_config_module_ptr config_module_ptr,
    envoy_dynamic_module_type_local_address_selector_envoy_ptr selector_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer endpoint_address, uint32_t endpoint_port) {
  return true;
}

#include <stdatomic.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

// A module that reports 2048 reserved bytes and counts the calls of its resource monitor hooks.
static atomic_int resource_monitor_hook_calls = 0;
static int config_dummy = 0;

envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

bool envoy_dynamic_module_on_program_get_memory_usage(
    envoy_dynamic_module_type_memory_usage* usage) {
  usage->reserved_bytes = 2048;
  usage->refused_allocations = 0;
  return true;
}

envoy_dynamic_module_type_resource_monitor_config_module_ptr
envoy_dynamic_module_on_resource_monitor_config_new(
    envoy_dynamic_module_type_resource_monitor_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer name, envoy_dynamic_module_type_envoy_buffer config) {
  (void)config_envoy_ptr;
  (void)name;
  (void)config;
  atomic_fetch_add(&resource_monitor_hook_calls, 1);
  return &config_dummy;
}

void envoy_dynamic_module_on_resource_monitor_config_destroy(
    envoy_dynamic_module_type_resource_monitor_config_module_ptr config_module_ptr) {
  (void)config_module_ptr;
  atomic_fetch_add(&resource_monitor_hook_calls, 1);
}

envoy_dynamic_module_type_resource_monitor_update_status
envoy_dynamic_module_on_resource_monitor_update_resource_usage(
    envoy_dynamic_module_type_resource_monitor_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_resource_monitor_config_module_ptr config_module_ptr,
    double* resource_pressure) {
  (void)config_envoy_ptr;
  (void)config_module_ptr;
  atomic_fetch_add(&resource_monitor_hook_calls, 1);
  *resource_pressure = 0;
  return envoy_dynamic_module_type_resource_monitor_update_status_Success;
}

double envoy_dynamic_module_on_resource_monitor_get_resource_usage(
    envoy_dynamic_module_type_resource_monitor_config_module_ptr config_module_ptr) {
  (void)config_module_ptr;
  atomic_fetch_add(&resource_monitor_hook_calls, 1);
  return 0;
}

void envoy_dynamic_module_on_resource_monitor_load_accepted(
    envoy_dynamic_module_type_resource_monitor_config_module_ptr config_module_ptr,
    envoy_dynamic_module_type_envoy_buffer load_shed_point_name) {
  (void)config_module_ptr;
  (void)load_shed_point_name;
  atomic_fetch_add(&resource_monitor_hook_calls, 1);
}

int get_resource_monitor_hook_calls(void) { return atomic_load(&resource_monitor_hook_calls); }

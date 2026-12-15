#include <stddef.h>
#include <stdint.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

// Opts in to on_lb_config_server_initialized.

static int config_marker = 0;
static int called = 0;
static int signal_on_init = 0;
static int init_mode = envoy_dynamic_module_type_lb_config_init_mode_AsyncPending;

int lb_server_initialized_test_called(void) { return called; }

void lb_server_initialized_test_set_signal_on_init(int signal) { signal_on_init = signal; }

void lb_server_initialized_test_set_init_mode(int mode) { init_mode = mode; }

void lb_server_initialized_test_reset(void) {
  called = 0;
  signal_on_init = 0;
  init_mode = envoy_dynamic_module_type_lb_config_init_mode_AsyncPending;
}

envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

envoy_dynamic_module_type_lb_config_module_ptr envoy_dynamic_module_on_lb_config_new(
    envoy_dynamic_module_type_lb_config_envoy_ptr lb_config_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer name, envoy_dynamic_module_type_envoy_buffer config) {
  (void)name;
  (void)config;
  envoy_dynamic_module_callback_lb_config_schedule_on_server_initialized(
      lb_config_envoy_ptr, (envoy_dynamic_module_type_lb_config_init_mode)init_mode);
  return &config_marker;
}

void envoy_dynamic_module_on_lb_config_destroy(
    envoy_dynamic_module_type_lb_config_module_ptr config_module_ptr) {
  (void)config_module_ptr;
}

void envoy_dynamic_module_on_lb_config_server_initialized(
    envoy_dynamic_module_type_lb_config_envoy_ptr lb_config_envoy_ptr,
    envoy_dynamic_module_type_lb_config_module_ptr lb_config_module_ptr) {
  (void)lb_config_module_ptr;
  called++;
  if (signal_on_init) {
    envoy_dynamic_module_callback_lb_config_signal_init_complete(lb_config_envoy_ptr);
  }
}

envoy_dynamic_module_type_lb_module_ptr
envoy_dynamic_module_on_lb_new(envoy_dynamic_module_type_lb_config_module_ptr config_module_ptr,
                               envoy_dynamic_module_type_lb_envoy_ptr lb_envoy_ptr) {
  (void)config_module_ptr;
  (void)lb_envoy_ptr;
  return &config_marker;
}

bool envoy_dynamic_module_on_lb_choose_host(
    envoy_dynamic_module_type_lb_envoy_ptr lb_envoy_ptr,
    envoy_dynamic_module_type_lb_module_ptr lb_module_ptr,
    envoy_dynamic_module_type_lb_context_envoy_ptr context_envoy_ptr, uint32_t* result_priority,
    uint32_t* result_index) {
  (void)lb_module_ptr;
  (void)context_envoy_ptr;
  size_t healthy_count = envoy_dynamic_module_callback_lb_get_healthy_hosts_count(lb_envoy_ptr, 0);
  if (healthy_count == 0) {
    return false;
  }
  *result_priority = 0;
  *result_index = 0;
  return true;
}

void envoy_dynamic_module_on_lb_on_host_membership_update(
    envoy_dynamic_module_type_lb_envoy_ptr lb_envoy_ptr,
    envoy_dynamic_module_type_lb_module_ptr lb_module_ptr, size_t num_hosts_added,
    size_t num_hosts_removed) {
  (void)lb_envoy_ptr;
  (void)lb_module_ptr;
  (void)num_hosts_added;
  (void)num_hosts_removed;
}

void envoy_dynamic_module_on_lb_destroy(envoy_dynamic_module_type_lb_module_ptr lb_module_ptr) {
  (void)lb_module_ptr;
}

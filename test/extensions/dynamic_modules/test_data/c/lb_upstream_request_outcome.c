#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

// Enables on_lb_config_upstream_request_outcome, unless its configuration is "no_enable", and
// records the last outcome.

static int config_marker = 0;
static int enable_result = 0;
static int outcome_count = 0;
static char last_host_address[64];
static uint32_t last_response_code = 0;
static uint64_t last_latency_ns = 0;

int lb_upstream_request_outcome_enable_result(void) { return enable_result; }
int lb_upstream_request_outcome_count(void) { return outcome_count; }
const char* lb_upstream_request_outcome_last_host_address(void) { return last_host_address; }
uint32_t lb_upstream_request_outcome_last_response_code(void) { return last_response_code; }
uint64_t lb_upstream_request_outcome_last_latency_ns(void) { return last_latency_ns; }

void lb_upstream_request_outcome_reset(void) {
  enable_result = 0;
  outcome_count = 0;
  last_host_address[0] = '\0';
  last_response_code = 0;
  last_latency_ns = 0;
}

envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

envoy_dynamic_module_type_lb_config_module_ptr envoy_dynamic_module_on_lb_config_new(
    envoy_dynamic_module_type_lb_config_envoy_ptr lb_config_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer name, envoy_dynamic_module_type_envoy_buffer config) {
  (void)name;
  // A module that exports the hook without enabling it, as every Rust SDK module can.
  if (config.length == 9 && memcmp(config.ptr, "no_enable", 9) == 0) {
    return &config_marker;
  }
  enable_result =
      envoy_dynamic_module_callback_lb_config_enable_upstream_request_outcomes(
          lb_config_envoy_ptr)
          ? 1
          : 0;
  return &config_marker;
}

void envoy_dynamic_module_on_lb_config_destroy(
    envoy_dynamic_module_type_lb_config_module_ptr config_module_ptr) {
  (void)config_module_ptr;
}

void envoy_dynamic_module_on_lb_config_upstream_request_outcome(
    envoy_dynamic_module_type_lb_config_envoy_ptr lb_config_envoy_ptr,
    envoy_dynamic_module_type_lb_config_module_ptr lb_config_module_ptr,
    envoy_dynamic_module_type_envoy_buffer host_address, uint32_t response_code,
    uint64_t latency_ns) {
  (void)lb_config_envoy_ptr;
  (void)lb_config_module_ptr;
  size_t length = host_address.length;
  if (length >= sizeof(last_host_address)) {
    length = sizeof(last_host_address) - 1;
  }
  memcpy(last_host_address, host_address.ptr, length);
  last_host_address[length] = '\0';
  last_response_code = response_code;
  last_latency_ns = latency_ns;
  outcome_count++;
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
  if (envoy_dynamic_module_callback_lb_get_healthy_hosts_count(lb_envoy_ptr, 0) == 0) {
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

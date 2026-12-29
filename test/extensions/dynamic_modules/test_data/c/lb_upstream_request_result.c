#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

// Enables on_lb_config_upstream_request_result, unless its configuration is "no_enable", and
// records the last result. A worker writes the record and the test thread reads it, so the hook
// publishes it with a release store of the count and a reader loads the count first.

static int config_marker = 0;
static int lb_marker = 0;
static int enable_result = 0;
static atomic_int result_count = 0;
static char last_host_address[64];
static atomic_uint_least32_t last_response_code = 0;
static atomic_uint_least64_t last_latency_ns = 0;
// Reports whose config pointers are not the ones on_lb_config_new got and returned.
static atomic_int bad_pointer_count = 0;
// The config pointer of the on_lb_config_new call whose enable succeeded.
static atomic_uintptr_t enabled_config_envoy_ptr = 0;
static atomic_int destroy_count = 0;

int lb_upstream_request_result_enabled(void) { return enable_result; }
int lb_upstream_request_result_count(void) {
  return atomic_load_explicit(&result_count, memory_order_acquire);
}
const char* lb_upstream_request_result_last_host_address(void) { return last_host_address; }
uint32_t lb_upstream_request_result_last_response_code(void) {
  return atomic_load_explicit(&last_response_code, memory_order_relaxed);
}
uint64_t lb_upstream_request_result_last_latency_ns(void) {
  return atomic_load_explicit(&last_latency_ns, memory_order_relaxed);
}
int lb_upstream_request_result_bad_pointer_count(void) {
  return atomic_load_explicit(&bad_pointer_count, memory_order_relaxed);
}
int lb_upstream_request_result_destroy_count(void) {
  return atomic_load_explicit(&destroy_count, memory_order_relaxed);
}

void lb_upstream_request_result_reset(void) {
  enable_result = 0;
  last_host_address[0] = '\0';
  atomic_store_explicit(&last_response_code, 0, memory_order_relaxed);
  atomic_store_explicit(&last_latency_ns, 0, memory_order_relaxed);
  atomic_store_explicit(&bad_pointer_count, 0, memory_order_relaxed);
  atomic_store_explicit(&enabled_config_envoy_ptr, 0, memory_order_relaxed);
  atomic_store_explicit(&destroy_count, 0, memory_order_relaxed);
  atomic_store_explicit(&result_count, 0, memory_order_release);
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
      envoy_dynamic_module_callback_lb_config_enable_upstream_request_results(
          lb_config_envoy_ptr)
          ? 1
          : 0;
  if (enable_result) {
    atomic_store_explicit(&enabled_config_envoy_ptr, (uintptr_t)lb_config_envoy_ptr,
                          memory_order_relaxed);
  }
  return &config_marker;
}

void envoy_dynamic_module_on_lb_config_destroy(
    envoy_dynamic_module_type_lb_config_module_ptr config_module_ptr) {
  (void)config_module_ptr;
  atomic_fetch_add_explicit(&destroy_count, 1, memory_order_relaxed);
}

void envoy_dynamic_module_on_lb_config_upstream_request_result(
    envoy_dynamic_module_type_lb_config_envoy_ptr lb_config_envoy_ptr,
    envoy_dynamic_module_type_lb_config_module_ptr lb_config_module_ptr,
    envoy_dynamic_module_type_envoy_buffer host_address, uint32_t response_code,
    uint64_t latency_ns) {
  if ((uintptr_t)lb_config_envoy_ptr !=
          atomic_load_explicit(&enabled_config_envoy_ptr, memory_order_relaxed) ||
      lb_config_module_ptr != &config_marker) {
    atomic_fetch_add_explicit(&bad_pointer_count, 1, memory_order_relaxed);
  }
  size_t length = host_address.length;
  if (length >= sizeof(last_host_address)) {
    length = sizeof(last_host_address) - 1;
  }
  memcpy(last_host_address, host_address.ptr, length);
  last_host_address[length] = '\0';
  atomic_store_explicit(&last_response_code, response_code, memory_order_relaxed);
  atomic_store_explicit(&last_latency_ns, latency_ns, memory_order_relaxed);
  atomic_fetch_add_explicit(&result_count, 1, memory_order_release);
}

envoy_dynamic_module_type_lb_module_ptr
envoy_dynamic_module_on_lb_new(envoy_dynamic_module_type_lb_config_module_ptr config_module_ptr,
                               envoy_dynamic_module_type_lb_envoy_ptr lb_envoy_ptr) {
  (void)config_module_ptr;
  (void)lb_envoy_ptr;
  return &lb_marker;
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

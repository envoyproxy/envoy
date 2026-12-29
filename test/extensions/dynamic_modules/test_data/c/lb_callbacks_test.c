#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

// Test load balancer that exercises all callback functions for coverage.

typedef struct {
  size_t next_index;
  // Track callback invocation for testing.
  int callbacks_tested;
} lb_state;

static int config_marker = 0;

envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

envoy_dynamic_module_type_lb_config_module_ptr envoy_dynamic_module_on_lb_config_new(
    envoy_dynamic_module_type_lb_config_envoy_ptr lb_config_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer name, envoy_dynamic_module_type_envoy_buffer config) {
  (void)lb_config_envoy_ptr;
  (void)name;
  (void)config;
  return &config_marker;
}

void envoy_dynamic_module_on_lb_config_destroy(
    envoy_dynamic_module_type_lb_config_module_ptr config_module_ptr) {
  (void)config_module_ptr;
}

envoy_dynamic_module_type_lb_module_ptr
envoy_dynamic_module_on_lb_new(envoy_dynamic_module_type_lb_config_module_ptr config_module_ptr,
                               envoy_dynamic_module_type_lb_envoy_ptr lb_envoy_ptr) {
  (void)config_module_ptr;

  lb_state* state = (lb_state*)malloc(sizeof(lb_state));
  if (state == NULL) {
    return NULL;
  }
  state->next_index = 0;
  state->callbacks_tested = 0;

  // Test callbacks during initialization.
  envoy_dynamic_module_type_envoy_buffer cluster_name_result = {NULL, 0};
  envoy_dynamic_module_callback_lb_get_cluster_name(lb_envoy_ptr, &cluster_name_result);

  // Test priority set size.
  size_t priority_size =
      envoy_dynamic_module_callback_lb_get_priority_set_size(lb_envoy_ptr);
  (void)priority_size;

  return state;
}

bool envoy_dynamic_module_on_lb_choose_host(
    envoy_dynamic_module_type_lb_envoy_ptr lb_envoy_ptr,
    envoy_dynamic_module_type_lb_module_ptr lb_module_ptr,
    envoy_dynamic_module_type_lb_context_envoy_ptr context_envoy_ptr, uint32_t* result_priority,
    uint32_t* result_index) {
  lb_state* state = (lb_state*)lb_module_ptr;

  // Test all host-related callbacks.
  size_t host_count =
      envoy_dynamic_module_callback_lb_get_hosts_count(lb_envoy_ptr, 0);
  size_t healthy_count =
      envoy_dynamic_module_callback_lb_get_healthy_hosts_count(lb_envoy_ptr, 0);
  size_t degraded_count =
      envoy_dynamic_module_callback_lb_get_degraded_hosts_count(lb_envoy_ptr, 0);
  (void)host_count;
  (void)degraded_count;

  // Test healthy host address callback.
  if (healthy_count > 0) {
    envoy_dynamic_module_type_envoy_buffer address_result = {NULL, 0};
    bool found = envoy_dynamic_module_callback_lb_get_healthy_host_address(
        lb_envoy_ptr, 0, 0, &address_result);
    (void)found;

    // Test healthy host weight callback.
    uint32_t weight = envoy_dynamic_module_callback_lb_get_healthy_host_weight(
        lb_envoy_ptr, 0, 0);
    (void)weight;

    // Test healthy host stats (counters and gauges).
    uint64_t healthy_active_rq = envoy_dynamic_module_callback_lb_get_healthy_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqActive);
    (void)healthy_active_rq;
    uint64_t healthy_active_cx = envoy_dynamic_module_callback_lb_get_healthy_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_CxActive);
    (void)healthy_active_cx;
    uint64_t healthy_cx_total = envoy_dynamic_module_callback_lb_get_healthy_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_CxTotal);
    (void)healthy_cx_total;
    uint64_t healthy_rq_total = envoy_dynamic_module_callback_lb_get_healthy_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqTotal);
    (void)healthy_rq_total;
    uint64_t healthy_rq_error = envoy_dynamic_module_callback_lb_get_healthy_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqError);
    (void)healthy_rq_error;
    uint64_t healthy_rq_success = envoy_dynamic_module_callback_lb_get_healthy_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqSuccess);
    (void)healthy_rq_success;
    uint64_t healthy_rq_timeout = envoy_dynamic_module_callback_lb_get_healthy_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqTimeout);
    (void)healthy_rq_timeout;
    uint64_t healthy_cx_fail = envoy_dynamic_module_callback_lb_get_healthy_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_CxConnectFail);
    (void)healthy_cx_fail;

    // Test host health callback.
    envoy_dynamic_module_type_host_health health =
        envoy_dynamic_module_callback_lb_get_host_health(lb_envoy_ptr, 0, 0);
    (void)health;
  }

  // Test O(1) host health lookup by address.
  if (host_count > 0) {
    // Get the address of the first host to use for the by-address lookup.
    envoy_dynamic_module_type_envoy_buffer first_host_addr = {NULL, 0};
    envoy_dynamic_module_callback_lb_get_host_address(lb_envoy_ptr, 0, 0, &first_host_addr);
    if (first_host_addr.ptr != NULL && first_host_addr.length > 0) {
      envoy_dynamic_module_type_host_health health_by_addr =
          envoy_dynamic_module_type_host_health_Unhealthy;
      envoy_dynamic_module_type_module_buffer addr_buf = {first_host_addr.ptr,
                                                          first_host_addr.length};
      bool found_by_addr = envoy_dynamic_module_callback_lb_get_host_health_by_address(
          lb_envoy_ptr, addr_buf, &health_by_addr);
      (void)found_by_addr;
    }

    // Test with a non-existent address.
    envoy_dynamic_module_type_host_health not_found_health =
        envoy_dynamic_module_type_host_health_Unhealthy;
    envoy_dynamic_module_type_module_buffer bad_addr = {"1.2.3.4:9999", 12};
    bool not_found = envoy_dynamic_module_callback_lb_get_host_health_by_address(
        lb_envoy_ptr, bad_addr, &not_found_health);
    (void)not_found;
  }

  // Test all-hosts callbacks (address, weight, active requests, connections, locality).
  if (host_count > 0) {
    envoy_dynamic_module_type_envoy_buffer host_address_result = {NULL, 0};
    bool host_found = envoy_dynamic_module_callback_lb_get_host_address(
        lb_envoy_ptr, 0, 0, &host_address_result);
    (void)host_found;

    uint32_t host_weight = envoy_dynamic_module_callback_lb_get_host_weight(
        lb_envoy_ptr, 0, 0);
    (void)host_weight;

    // Test host stats (counters and gauges).
    uint64_t active_rq = envoy_dynamic_module_callback_lb_get_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqActive);
    (void)active_rq;
    uint64_t active_cx = envoy_dynamic_module_callback_lb_get_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_CxActive);
    (void)active_cx;
    uint64_t cx_total = envoy_dynamic_module_callback_lb_get_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_CxTotal);
    (void)cx_total;
    uint64_t rq_total = envoy_dynamic_module_callback_lb_get_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqTotal);
    (void)rq_total;
    uint64_t rq_error = envoy_dynamic_module_callback_lb_get_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqError);
    (void)rq_error;
    uint64_t rq_success = envoy_dynamic_module_callback_lb_get_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqSuccess);
    (void)rq_success;
    uint64_t rq_timeout = envoy_dynamic_module_callback_lb_get_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_RqTimeout);
    (void)rq_timeout;
    uint64_t cx_fail = envoy_dynamic_module_callback_lb_get_host_stat(
        lb_envoy_ptr, 0, 0, envoy_dynamic_module_type_host_stat_CxConnectFail);
    (void)cx_fail;

    envoy_dynamic_module_type_envoy_buffer region = {NULL, 0};
    envoy_dynamic_module_type_envoy_buffer zone = {NULL, 0};
    envoy_dynamic_module_type_envoy_buffer sub_zone = {NULL, 0};
    bool locality_found = envoy_dynamic_module_callback_lb_get_host_locality(
        lb_envoy_ptr, 0, 0, &region, &zone, &sub_zone);
    (void)locality_found;

    // Test per-host data storage.
    uintptr_t test_data = 42;
    bool set_ok = envoy_dynamic_module_callback_lb_set_host_data(
        lb_envoy_ptr, 0, 0, test_data);
    (void)set_ok;
    uintptr_t retrieved_data = 0;
    bool get_ok = envoy_dynamic_module_callback_lb_get_host_data(
        lb_envoy_ptr, 0, 0, &retrieved_data);
    (void)get_ok;

    // Test host metadata (string, number, bool).
    envoy_dynamic_module_type_module_buffer filter_name = {"envoy.lb", 8};
    envoy_dynamic_module_type_module_buffer meta_key = {"version", 7};
    envoy_dynamic_module_type_envoy_buffer meta_result = {NULL, 0};
    bool meta_found = envoy_dynamic_module_callback_lb_get_host_metadata_string(
        lb_envoy_ptr, 0, 0, filter_name, meta_key, &meta_result);
    (void)meta_found;

    envoy_dynamic_module_type_module_buffer num_key = {"weight_factor", 13};
    double num_val = 0.0;
    bool num_found = envoy_dynamic_module_callback_lb_get_host_metadata_number(
        lb_envoy_ptr, 0, 0, filter_name, num_key, &num_val);
    (void)num_found;

    envoy_dynamic_module_type_module_buffer bool_key = {"enabled", 7};
    bool bool_val = false;
    bool bool_found = envoy_dynamic_module_callback_lb_get_host_metadata_bool(
        lb_envoy_ptr, 0, 0, filter_name, bool_key, &bool_val);
    (void)bool_found;
  }

  // Test locality-related callbacks.
  size_t locality_count = envoy_dynamic_module_callback_lb_get_locality_count(lb_envoy_ptr, 0);
  if (locality_count > 0) {
    size_t loc_host_count =
        envoy_dynamic_module_callback_lb_get_locality_host_count(lb_envoy_ptr, 0, 0);
    (void)loc_host_count;
    if (loc_host_count > 0) {
      envoy_dynamic_module_type_envoy_buffer loc_addr = {NULL, 0};
      bool loc_found = envoy_dynamic_module_callback_lb_get_locality_host_address(
          lb_envoy_ptr, 0, 0, 0, &loc_addr);
      (void)loc_found;
    }
    uint32_t loc_weight = envoy_dynamic_module_callback_lb_get_locality_weight(lb_envoy_ptr, 0, 0);
    (void)loc_weight;
  }

  // Test context callbacks if context is available.
  if (context_envoy_ptr != NULL) {
    // Test hash key computation.
    uint64_t hash = 0;
    bool has_hash =
        envoy_dynamic_module_callback_lb_context_compute_hash_key(context_envoy_ptr, &hash);
    (void)has_hash;

    // Test downstream headers size and get all headers.
    size_t headers_size =
        envoy_dynamic_module_callback_lb_context_get_downstream_headers_size(context_envoy_ptr);

    // Test getting all headers at once.
    if (headers_size > 0) {
      envoy_dynamic_module_type_envoy_http_header all_headers[16];
      bool success = envoy_dynamic_module_callback_lb_context_get_downstream_headers(
          context_envoy_ptr, all_headers);
      (void)success;
    }

    // Test getting a header by key.
    envoy_dynamic_module_type_module_buffer method_key = {":method", 7};
    envoy_dynamic_module_type_envoy_buffer method_result = {NULL, 0};
    size_t method_count = 0;
    bool header_found = envoy_dynamic_module_callback_lb_context_get_downstream_header(
        context_envoy_ptr, method_key, &method_result, 0, &method_count);
    (void)header_found;

    // Test host selection retry count.
    uint32_t retry_count =
        envoy_dynamic_module_callback_lb_context_get_host_selection_retry_count(context_envoy_ptr);
    (void)retry_count;

    // Test should_select_another_host for the first host.
    bool should_retry = envoy_dynamic_module_callback_lb_context_should_select_another_host(
        lb_envoy_ptr, context_envoy_ptr, 0, 0);
    (void)should_retry;

    // Test should_select_another_healthy_host for the first healthy host.
    bool should_retry_healthy =
        envoy_dynamic_module_callback_lb_context_should_select_another_healthy_host(
            lb_envoy_ptr, context_envoy_ptr, 0, 0);
    (void)should_retry_healthy;

    // Test override host.
    envoy_dynamic_module_type_envoy_buffer override_addr = {NULL, 0};
    bool strict = false;
    bool has_override = envoy_dynamic_module_callback_lb_context_get_override_host(
        context_envoy_ptr, &override_addr, &strict);
    (void)has_override;
  }

  if (healthy_count == 0) {
    return false;
  }

  size_t index = state->next_index % healthy_count;
  state->next_index++;
  *result_priority = 0;
  *result_index = (uint32_t)index;
  return true;
}

void envoy_dynamic_module_on_lb_on_host_membership_update(
    envoy_dynamic_module_type_lb_envoy_ptr lb_envoy_ptr,
    envoy_dynamic_module_type_lb_module_ptr lb_module_ptr, size_t num_hosts_added,
    size_t num_hosts_removed) {
  (void)lb_module_ptr;

  // Test accessing added host addresses.
  for (size_t i = 0; i < num_hosts_added; i++) {
    envoy_dynamic_module_type_envoy_buffer addr = {NULL, 0};
    bool found = envoy_dynamic_module_callback_lb_get_member_update_host_address(
        lb_envoy_ptr, i, true, &addr);
    (void)found;
  }

  // Test accessing removed host addresses.
  for (size_t i = 0; i < num_hosts_removed; i++) {
    envoy_dynamic_module_type_envoy_buffer addr = {NULL, 0};
    bool found = envoy_dynamic_module_callback_lb_get_member_update_host_address(
        lb_envoy_ptr, i, false, &addr);
    (void)found;
  }

  // Test out-of-bounds index.
  envoy_dynamic_module_type_envoy_buffer oob_result = {NULL, 0};
  bool oob = envoy_dynamic_module_callback_lb_get_member_update_host_address(
      lb_envoy_ptr, num_hosts_added, true, &oob_result);
  (void)oob;
}

void envoy_dynamic_module_on_lb_destroy(envoy_dynamic_module_type_lb_module_ptr lb_module_ptr) {
  free((void*)lb_module_ptr);
}


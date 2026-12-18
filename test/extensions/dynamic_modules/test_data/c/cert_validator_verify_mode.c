#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

// This is a cert validator module that accepts all certificates and returns the SSL verify mode
// named by the first character of its configuration, one of '0', '1', '2' or '3', as the value of
// the SSL_VERIFY_* flags. An empty or any other configuration gives 0.

envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

envoy_dynamic_module_type_cert_validator_config_module_ptr
envoy_dynamic_module_on_cert_validator_config_new(
    envoy_dynamic_module_type_cert_validator_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer name, envoy_dynamic_module_type_envoy_buffer config) {
  (void)config_envoy_ptr;
  (void)name;
  int* verify_mode = (int*)malloc(sizeof(int));
  *verify_mode = 0;
  if (config.length > 0 && config.ptr[0] >= '0' && config.ptr[0] <= '3') {
    *verify_mode = config.ptr[0] - '0';
  }
  return verify_mode;
}

void envoy_dynamic_module_on_cert_validator_config_destroy(
    envoy_dynamic_module_type_cert_validator_config_module_ptr config_module_ptr) {
  free((void*)config_module_ptr);
}

envoy_dynamic_module_type_cert_validator_validation_result
envoy_dynamic_module_on_cert_validator_do_verify_cert_chain(
    envoy_dynamic_module_type_cert_validator_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_cert_validator_config_module_ptr config_module_ptr,
    envoy_dynamic_module_type_envoy_buffer* certs, size_t certs_count,
    envoy_dynamic_module_type_envoy_buffer host_name, bool is_server) {
  (void)config_envoy_ptr;
  (void)config_module_ptr;
  (void)certs;
  (void)certs_count;
  (void)host_name;
  (void)is_server;

  envoy_dynamic_module_type_cert_validator_validation_result result;
  result.status = envoy_dynamic_module_type_cert_validator_validation_status_Successful;
  result.detailed_status =
      envoy_dynamic_module_type_cert_validator_client_validation_status_Validated;
  result.tls_alert = 0;
  result.has_tls_alert = false;
  return result;
}

int envoy_dynamic_module_on_cert_validator_get_ssl_verify_mode(
    envoy_dynamic_module_type_cert_validator_config_module_ptr config_module_ptr,
    bool handshaker_provides_certificates) {
  (void)handshaker_provides_certificates;
  return *(const int*)config_module_ptr;
}

static const char digest_data[] = "cert_validator_verify_mode";

void envoy_dynamic_module_on_cert_validator_update_digest(
    envoy_dynamic_module_type_cert_validator_config_module_ptr config_module_ptr,
    envoy_dynamic_module_type_module_buffer* out_data) {
  (void)config_module_ptr;
  out_data->ptr = digest_data;
  out_data->length = sizeof(digest_data) - 1;
}

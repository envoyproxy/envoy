#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

// This is a cert validator module that accepts the first certificate chain it is asked to verify
// and rejects every later one, so its answer changes while its configuration stays the same.

typedef struct {
  atomic_bool accepted;
} accept_once_config;

envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

envoy_dynamic_module_type_cert_validator_config_module_ptr
envoy_dynamic_module_on_cert_validator_config_new(
    envoy_dynamic_module_type_cert_validator_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer name, envoy_dynamic_module_type_envoy_buffer config) {
  (void)config_envoy_ptr;
  (void)name;
  (void)config;
  accept_once_config* module_config = (accept_once_config*)malloc(sizeof(accept_once_config));
  atomic_init(&module_config->accepted, false);
  return module_config;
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
  (void)certs;
  (void)certs_count;
  (void)host_name;
  (void)is_server;

  accept_once_config* module_config = (accept_once_config*)config_module_ptr;
  const bool reject = atomic_exchange(&module_config->accepted, true);

  envoy_dynamic_module_type_cert_validator_validation_result result;
  result.status = reject ? envoy_dynamic_module_type_cert_validator_validation_status_Failed
                         : envoy_dynamic_module_type_cert_validator_validation_status_Successful;
  result.detailed_status =
      reject ? envoy_dynamic_module_type_cert_validator_client_validation_status_Failed
             : envoy_dynamic_module_type_cert_validator_client_validation_status_Validated;
  result.tls_alert = 0;
  result.has_tls_alert = false;
  return result;
}

int envoy_dynamic_module_on_cert_validator_get_ssl_verify_mode(
    envoy_dynamic_module_type_cert_validator_config_module_ptr config_module_ptr,
    bool handshaker_provides_certificates) {
  (void)config_module_ptr;
  (void)handshaker_provides_certificates;
  // SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT = 0x01 | 0x02 = 0x03.
  return 0x03;
}

static const char digest_data[] = "cert_validator_accept_once";

void envoy_dynamic_module_on_cert_validator_update_digest(
    envoy_dynamic_module_type_cert_validator_config_module_ptr config_module_ptr,
    envoy_dynamic_module_type_module_buffer* out_data) {
  (void)config_module_ptr;
  out_data->ptr = digest_data;
  out_data->length = sizeof(digest_data) - 1;
}

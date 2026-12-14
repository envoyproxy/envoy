#include <stdatomic.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

static atomic_bool tracks_memory = true;
static atomic_uint_fast64_t allocated_bytes = 1234;
static atomic_uint_fast64_t refused_allocations = 5;

envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

bool envoy_dynamic_module_on_program_get_memory_usage(
    envoy_dynamic_module_type_memory_usage* usage) {
  if (!atomic_load(&tracks_memory)) {
    return false;
  }
  usage->allocated_bytes = atomic_load(&allocated_bytes);
  usage->refused_allocations = atomic_load(&refused_allocations);
  return true;
}

void set_memory_usage(bool tracks, uint64_t allocated, uint64_t refused) {
  atomic_store(&tracks_memory, tracks);
  atomic_store(&allocated_bytes, allocated);
  atomic_store(&refused_allocations, refused);
}

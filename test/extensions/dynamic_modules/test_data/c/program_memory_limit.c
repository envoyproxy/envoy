#include <stdatomic.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

// The module rejects a limit below the memory that it holds, like an allocator would.
static const uint64_t allocated_bytes = 4096;
static atomic_uint_fast64_t memory_limit = 0;

envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

bool envoy_dynamic_module_on_program_get_memory_usage(
    envoy_dynamic_module_type_memory_usage* usage) {
  usage->allocated_bytes = allocated_bytes;
  usage->refused_allocations = 0;
  return true;
}

bool envoy_dynamic_module_on_program_set_memory_limit(uint64_t limit_bytes) {
  if (limit_bytes < allocated_bytes) {
    return false;
  }
  atomic_store(&memory_limit, limit_bytes);
  return true;
}

uint64_t program_memory_limit_get_limit(void) { return atomic_load(&memory_limit); }

#include <stdatomic.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

static atomic_bool tracks_memory = true;
static atomic_uint_fast64_t reserved_bytes = 1234;
static atomic_uint_fast64_t refused_allocations = 5;

envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

bool envoy_dynamic_module_on_program_get_memory_usage(
    envoy_dynamic_module_type_memory_usage* usage) {
  if (!atomic_load(&tracks_memory)) {
    return false;
  }
  usage->reserved_bytes = atomic_load(&reserved_bytes);
  usage->refused_allocations = atomic_load(&refused_allocations);
  return true;
}

// Stopping only clears tracks, and a report stores the counts before it sets tracks, so a
// concurrent reader that sees tracks set also sees counts that were reported.
void set_memory_usage(bool tracks, uint64_t reserved, uint64_t refused) {
  if (!tracks) {
    atomic_store(&tracks_memory, false);
    return;
  }
  atomic_store(&reserved_bytes, reserved);
  atomic_store(&refused_allocations, refused);
  atomic_store(&tracks_memory, true);
}

void add_refused_allocations(uint64_t refused) { atomic_fetch_add(&refused_allocations, refused); }

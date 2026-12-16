#include <stdbool.h>
#include <stdint.h>

// Exports the memory limit hook as a module of another SDK does, and no operator new, so that a
// module loaded globally after it is still the one that the modules loaded later reach.
bool envoy_dynamic_module_on_program_set_memory_limit(uint64_t limit_bytes) {
  (void)limit_bytes;
  return true;
}

// NOLINT(namespace-envoy)
#include <cstdint>
#include <cstdio>
#include <new>

#include "source/extensions/dynamic_modules/abi/abi.h"

extern "C" void envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level,
                                                     envoy_dynamic_module_type_module_buffer,
                                                     envoy_dynamic_module_type_module_buffer,
                                                     uint32_t) {}

// Has a main of its own, since the test registration of a test framework allocates before main.
int main() {
  envoy_dynamic_module_type_memory_usage usage{};
  if (envoy_dynamic_module_on_program_get_memory_usage(&usage)) {
    std::fprintf(stderr, "the module reported its memory before it allocated\n");
    return 1;
  }
  void* memory = ::operator new(16);
  const bool reported = envoy_dynamic_module_on_program_get_memory_usage(&usage);
  ::operator delete(memory);
  if (!reported || usage.reserved_bytes < 16 || usage.refused_allocations != 0) {
    std::fprintf(stderr, "the module did not report its first allocation\n");
    return 1;
  }
  return 0;
}

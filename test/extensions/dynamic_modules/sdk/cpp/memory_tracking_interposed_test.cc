#include <dlfcn.h>

#include <cstdint>
#include <cstdlib>
#include <string>

#include "source/extensions/dynamic_modules/abi/abi.h"

#include "gtest/gtest.h"

// The messages that the module logged.
std::string logged_messages;

extern "C" void envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level,
                                                     envoy_dynamic_module_type_module_buffer message,
                                                     envoy_dynamic_module_type_module_buffer,
                                                     uint32_t) {
  logged_messages.append(message.ptr, message.length);
}

namespace Envoy {
namespace DynamicModules {
namespace {

// The module is linked without -Bsymbolic-functions and this test exports its own operator new, so
// the module allocates through the operator new of this test, as a module would through the one
// that Envoy exports.
TEST(MemoryTrackingInterposedTest, FailsClosedWhenModuleUsesAnotherOperatorNew) {
  const char* path = std::getenv("MEMORY_TRACKING_INTERPOSED_MODULE");
  ASSERT_NE(nullptr, path);
  void* handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  ASSERT_NE(nullptr, handle) << dlerror();
  // The module says why it tracks nothing when it loads.
  EXPECT_NE(std::string::npos, logged_messages.find("-Wl,-Bsymbolic-functions"));
  auto* set_memory_limit = reinterpret_cast<bool (*)(uint64_t)>(
      dlsym(handle, "envoy_dynamic_module_on_program_set_memory_limit"));
  auto* get_memory_usage = reinterpret_cast<bool (*)(envoy_dynamic_module_type_memory_usage*)>(
      dlsym(handle, "envoy_dynamic_module_on_program_get_memory_usage"));
  ASSERT_NE(nullptr, set_memory_limit);
  ASSERT_NE(nullptr, get_memory_usage);

  // Nothing would enforce the limit, so the module rejects it, and it reports no memory.
  EXPECT_FALSE(set_memory_limit(uint64_t{1} << 30));
  envoy_dynamic_module_type_memory_usage usage{};
  EXPECT_FALSE(get_memory_usage(&usage));
}

} // namespace
} // namespace DynamicModules
} // namespace Envoy

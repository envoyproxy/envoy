#include <dlfcn.h>

#include <cstdint>
#include <cstdlib>

#include "source/extensions/dynamic_modules/abi/abi.h"

#include "gtest/gtest.h"

// The modules log through this callback, which this test exports alone, as Envoy exports only its
// callbacks and not its operator new.
extern "C" void envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level,
                                                     envoy_dynamic_module_type_module_buffer,
                                                     envoy_dynamic_module_type_module_buffer,
                                                     uint32_t) {}

namespace Envoy {
namespace DynamicModules {
namespace {

using SetMemoryLimit = bool (*)(uint64_t);

void* load(const char* variable, int mode) {
  const char* path = std::getenv(variable);
  return path == nullptr ? nullptr : dlopen(path, RTLD_NOW | mode);
}

SetMemoryLimit loadSetMemoryLimit(const char* variable, int mode) {
  void* handle = load(variable, mode);
  if (handle == nullptr) {
    return nullptr;
  }
  return reinterpret_cast<SetMemoryLimit>(
      dlsym(handle, "envoy_dynamic_module_on_program_set_memory_limit"));
}

// A module loaded locally takes a limit.
TEST(MemoryTrackingGlobalTest, TakesLimitWhenLoadedLocally) {
  SetMemoryLimit set_memory_limit = loadSetMemoryLimit("MEMORY_TRACKING_LOCAL_MODULE", RTLD_LOCAL);
  ASSERT_NE(nullptr, set_memory_limit);
  EXPECT_TRUE(set_memory_limit(uint64_t{1} << 30));
  EXPECT_TRUE(set_memory_limit(0));
}

// A module loaded globally puts its operators in the global scope, where the modules loaded after
// it would reach them, so it rejects every limit and still takes the removal of one. Objects loaded
// globally before it that export the same hook, as a module of another SDK does, only some forms of
// operator new, as a module linked with a static libstdc++ does, or every form, as a module that
// Envoy can unload and so leave this module's operators first does, do not change that. A second
// module that links the library and is loaded globally after it stays behind it, whose operators
// the later modules reach, so the second one takes a limit.
TEST(MemoryTrackingGlobalTest, RejectsLimitWhenLoadedGlobally) {
  ASSERT_NE(nullptr, loadSetMemoryLimit("MEMORY_TRACKING_HOOK_ONLY_MODULE", RTLD_GLOBAL));
  ASSERT_NE(nullptr, load("MEMORY_TRACKING_NEW_ONLY_MODULE", RTLD_GLOBAL));
  ASSERT_NE(nullptr, load("MEMORY_TRACKING_ALL_OPERATORS_MODULE", RTLD_GLOBAL));
  SetMemoryLimit set_memory_limit =
      loadSetMemoryLimit("MEMORY_TRACKING_GLOBAL_MODULE", RTLD_GLOBAL);
  ASSERT_NE(nullptr, set_memory_limit);
  EXPECT_FALSE(set_memory_limit(uint64_t{1} << 30));
  EXPECT_TRUE(set_memory_limit(0));

  SetMemoryLimit second_set_memory_limit =
      loadSetMemoryLimit("MEMORY_TRACKING_SECOND_GLOBAL_MODULE", RTLD_GLOBAL);
  ASSERT_NE(nullptr, second_set_memory_limit);
  EXPECT_TRUE(second_set_memory_limit(uint64_t{1} << 30));
  EXPECT_TRUE(second_set_memory_limit(0));
}

} // namespace
} // namespace DynamicModules
} // namespace Envoy

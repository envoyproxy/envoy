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

// A module whose version script hides the library's marker rejects every limit, even loaded
// locally, since a lookup in the global scope would miss it, and still takes the removal of one. A
// module loaded locally that exports the marker still takes a limit, and keeps it for the next
// test. The tests run in this order, since a module stays loaded.
TEST(MemoryTrackingGlobalTest, RejectsLimitWhenItHidesTheMarker) {
  SetMemoryLimit set_memory_limit =
      loadSetMemoryLimit("MEMORY_TRACKING_HIDDEN_MARKER_MODULE", RTLD_LOCAL);
  ASSERT_NE(nullptr, set_memory_limit);
  EXPECT_FALSE(set_memory_limit(uint64_t{1} << 30));
  EXPECT_TRUE(set_memory_limit(0));

  SetMemoryLimit local_set_memory_limit =
      loadSetMemoryLimit("MEMORY_TRACKING_LOCAL_MODULE", RTLD_LOCAL);
  ASSERT_NE(nullptr, local_set_memory_limit);
  EXPECT_TRUE(local_set_memory_limit(uint64_t{1} << 30));
}

// Once a module that links the library is loaded globally, the modules loaded after it bind its
// operators and template instantiations, so every module that links the library rejects a stricter
// limit: the one loaded globally, a second one loaded globally after it, and one loaded locally.
// Each still takes a looser limit and the removal of one, which hold less. Objects loaded globally
// before it that export the same hook, as a module of another SDK does, only some forms of operator
// new, as a module linked with a static libstdc++ does, or every form, as a module that does not
// link the library does, do not change that.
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
  EXPECT_FALSE(second_set_memory_limit(uint64_t{1} << 30));
  EXPECT_TRUE(second_set_memory_limit(0));

  // The local module holds the limit of the previous test.
  SetMemoryLimit local_set_memory_limit =
      loadSetMemoryLimit("MEMORY_TRACKING_LOCAL_MODULE", RTLD_LOCAL);
  ASSERT_NE(nullptr, local_set_memory_limit);
  EXPECT_FALSE(local_set_memory_limit(uint64_t{1} << 29));
  EXPECT_TRUE(local_set_memory_limit(uint64_t{1} << 31));
  EXPECT_TRUE(local_set_memory_limit(0));
}

} // namespace
} // namespace DynamicModules
} // namespace Envoy

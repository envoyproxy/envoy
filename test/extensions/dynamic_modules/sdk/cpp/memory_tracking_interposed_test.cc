#include <dlfcn.h>

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>

#include "source/extensions/dynamic_modules/abi/abi.h"

#include "gtest/gtest.h"

// The messages that the module logged.
std::string logged_messages;

extern "C" void
envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level,
                                     envoy_dynamic_module_type_module_buffer message,
                                     envoy_dynamic_module_type_module_buffer, uint32_t) {
  logged_messages.append(message.ptr, message.length);
}

// The std::get_new_handler that the shared runtime module reaches in place of its own.
extern "C" std::new_handler __wrap__ZSt15get_new_handlerv() { return std::get_new_handler(); }

namespace Envoy {
namespace DynamicModules {
namespace {

// The module is linked without -Bsymbolic and this test exports its own operator new, so
// the module allocates through the operator new of this test, as a module would through the one
// that Envoy exports.
TEST(MemoryTrackingInterposedTest, FailsClosedWhenModuleUsesAnotherOperatorNew) {
  const char* path = std::getenv("MEMORY_TRACKING_INTERPOSED_MODULE");
  ASSERT_NE(nullptr, path);
  void* handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  ASSERT_NE(nullptr, handle) << dlerror();
  // The module says why it tracks nothing when it loads.
  EXPECT_NE(std::string::npos, logged_messages.find("Link the module with -Wl,-Bsymbolic."));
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
  dlclose(handle);
}

// This test makes shared strings too, so it exports the vtable of their control block, as Envoy
// built with -Wl,-E exports what it instantiates. The module still frees its own shared strings
// through its own operator delete, so its counts come back.
TEST(MemoryTrackingInterposedTest, CountsBalanceWhenTheHostExportsTheSameVtable) {
  const auto host_value = std::make_shared<std::string>(64, 'y');
  const char* path = std::getenv("MEMORY_TRACKING_CHURN_MODULE");
  ASSERT_NE(nullptr, path);
  void* handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  ASSERT_NE(nullptr, handle) << dlerror();
  auto* churn = reinterpret_cast<void (*)(uint64_t)>(dlsym(handle, "churnSharedStrings"));
  auto* get_memory_usage = reinterpret_cast<bool (*)(envoy_dynamic_module_type_memory_usage*)>(
      dlsym(handle, "envoy_dynamic_module_on_program_get_memory_usage"));
  ASSERT_NE(nullptr, churn);
  ASSERT_NE(nullptr, get_memory_usage);

  churn(1);
  envoy_dynamic_module_type_memory_usage before{};
  ASSERT_TRUE(get_memory_usage(&before));
  churn(100000);
  envoy_dynamic_module_type_memory_usage after{};
  ASSERT_TRUE(get_memory_usage(&after));
  // The idle credit of a thread moves the reserved bytes by at most two batches of 64 KiB.
  EXPECT_LE(after.reserved_bytes, before.reserved_bytes + (uint64_t{1} << 20));
  EXPECT_EQ(64, host_value->size());
  dlclose(handle);
}

// A module linked with -Wl,-Bsymbolic and a static C++ standard library reaches its own
// operator new even though this test exports another, so it tracks its memory and takes a limit.
TEST(MemoryTrackingInterposedTest, TracksWhenModuleUsesItsOwnOperatorNew) {
  const char* path = std::getenv("MEMORY_TRACKING_SYMBOLIC_MODULE");
  ASSERT_NE(nullptr, path);
  void* handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  ASSERT_NE(nullptr, handle) << dlerror();
  auto* set_memory_limit = reinterpret_cast<bool (*)(uint64_t)>(
      dlsym(handle, "envoy_dynamic_module_on_program_set_memory_limit"));
  ASSERT_NE(nullptr, set_memory_limit);

  EXPECT_TRUE(set_memory_limit(uint64_t{1} << 30));
  EXPECT_TRUE(set_memory_limit(0));
  dlclose(handle);
}

// The module reaches a function of the C++ standard library in this test, as it would in a shared
// standard library, whose allocations the module cannot count.
TEST(MemoryTrackingInterposedTest, FailsClosedWhenModuleUsesAnotherStandardLibrary) {
  const char* path = std::getenv("MEMORY_TRACKING_SHARED_RUNTIME_MODULE");
  ASSERT_NE(nullptr, path);
  void* handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  ASSERT_NE(nullptr, handle) << dlerror();
  EXPECT_NE(std::string::npos, logged_messages.find("C++ standard library statically"));
  auto* set_memory_limit = reinterpret_cast<bool (*)(uint64_t)>(
      dlsym(handle, "envoy_dynamic_module_on_program_set_memory_limit"));
  auto* get_memory_usage = reinterpret_cast<bool (*)(envoy_dynamic_module_type_memory_usage*)>(
      dlsym(handle, "envoy_dynamic_module_on_program_get_memory_usage"));
  ASSERT_NE(nullptr, set_memory_limit);
  ASSERT_NE(nullptr, get_memory_usage);

  EXPECT_FALSE(set_memory_limit(uint64_t{1} << 30));
  envoy_dynamic_module_type_memory_usage usage{};
  EXPECT_FALSE(get_memory_usage(&usage));
  dlclose(handle);
}

// Threads that allocated through the module run its code when they exit, so closing the module
// leaves it loaded. The other tests close their handles, so this one holds the only reference.
TEST(MemoryTrackingInterposedTest, ModuleStaysLoadedAfterClose) {
  const char* path = std::getenv("MEMORY_TRACKING_SHARED_RUNTIME_MODULE");
  ASSERT_NE(nullptr, path);
  void* handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  ASSERT_NE(nullptr, handle) << dlerror();
  ASSERT_EQ(0, dlclose(handle));
  void* still_loaded = dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
  EXPECT_NE(nullptr, still_loaded);
  if (still_loaded != nullptr) {
    dlclose(still_loaded);
  }
}

} // namespace
} // namespace DynamicModules
} // namespace Envoy

#include <dlfcn.h>

#include <cstdint>
#include <cstdlib>
#include <latch>
#include <memory>
#include <new>
#include <string>
#include <thread>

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

// Loads the module that the variable names and checks that it logs the message, rejects a limit,
// and reports no memory usage even after it allocated through its own operator new. Returns the
// handle.
void* expectTrackingOff(const char* variable, const char* message) {
  const char* path = std::getenv(variable);
  EXPECT_NE(nullptr, path);
  if (path == nullptr) {
    return nullptr;
  }
  void* handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  EXPECT_NE(nullptr, handle) << dlerror();
  if (handle == nullptr) {
    return nullptr;
  }
  EXPECT_NE(std::string::npos, logged_messages.find(message)) << logged_messages;
  auto* set_memory_limit = reinterpret_cast<bool (*)(uint64_t)>(
      dlsym(handle, "envoy_dynamic_module_on_program_set_memory_limit"));
  auto* get_memory_usage = reinterpret_cast<bool (*)(envoy_dynamic_module_type_memory_usage*)>(
      dlsym(handle, "envoy_dynamic_module_on_program_get_memory_usage"));
  EXPECT_NE(nullptr, set_memory_limit);
  EXPECT_NE(nullptr, get_memory_usage);
  auto* module_new = reinterpret_cast<void* (*)(size_t)>(dlsym(handle, "_Znwm"));
  auto* module_delete = reinterpret_cast<void (*)(void*)>(dlsym(handle, "_ZdlPv"));
  EXPECT_NE(nullptr, module_new);
  EXPECT_NE(nullptr, module_delete);
  if (set_memory_limit != nullptr && get_memory_usage != nullptr && module_new != nullptr &&
      module_delete != nullptr) {
    EXPECT_FALSE(set_memory_limit(uint64_t{1} << 30));
    module_delete(module_new(64));
    envoy_dynamic_module_type_memory_usage usage{};
    EXPECT_FALSE(get_memory_usage(&usage));
  }
  return handle;
}

// The module reaches a function of the C++ standard library in this test, as it would in a shared
// standard library, whose allocations the module cannot count.
TEST(MemoryTrackingInterposedTest, FailsClosedWhenModuleUsesAnotherStandardLibrary) {
  void* handle =
      expectTrackingOff("MEMORY_TRACKING_SHARED_RUNTIME_MODULE", "C++ standard library statically");
  if (handle != nullptr) {
    dlclose(handle);
  }
}

// -Bsymbolic-functions binds the functions of the module inside it but not its virtual tables,
// through which it would free with the operator delete of this test, so the module tracks nothing.
TEST(MemoryTrackingInterposedTest, FailsClosedWhenModuleLacksBsymbolic) {
  void* handle = expectTrackingOff("MEMORY_TRACKING_SYMBOLIC_FUNCTIONS_MODULE",
                                   "is not linked with -Wl,-Bsymbolic, so it reports no memory");
  if (handle != nullptr) {
    dlclose(handle);
  }
}

// A module whose version script hides the library's marker would not show in the global scope, so
// it tracks nothing.
TEST(MemoryTrackingInterposedTest, FailsClosedWhenModuleHidesTheMarker) {
  void* handle = expectTrackingOff("MEMORY_TRACKING_HIDDEN_MARKER_MODULE",
                                   "does not export envoy_dynamic_module_cpp_memory_tracking");
  if (handle != nullptr) {
    dlclose(handle);
  }
}

// A module linked without -Wl,-z,nodelete keeps itself loaded, so a thread that allocated through
// it before Envoy closed it exits without running unmapped code, and it still tracks its memory.
TEST(MemoryTrackingInterposedTest, StaysLoadedWithoutNodelete) {
  const char* path = std::getenv("MEMORY_TRACKING_WITHOUT_NODELETE_MODULE");
  ASSERT_NE(nullptr, path);
  void* handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  ASSERT_NE(nullptr, handle) << dlerror();
  auto* module_new = reinterpret_cast<void* (*)(size_t)>(dlsym(handle, "_Znwm"));
  auto* module_delete = reinterpret_cast<void (*)(void*)>(dlsym(handle, "_ZdlPv"));
  auto* get_memory_usage = reinterpret_cast<bool (*)(envoy_dynamic_module_type_memory_usage*)>(
      dlsym(handle, "envoy_dynamic_module_on_program_get_memory_usage"));
  ASSERT_NE(nullptr, module_new);
  ASSERT_NE(nullptr, module_delete);
  ASSERT_NE(nullptr, get_memory_usage);

  // The thread takes a slot of the module, whose release runs when the thread exits.
  std::latch allocated(1);
  std::latch closed(1);
  std::thread thread([&] {
    module_delete(module_new(64));
    allocated.count_down();
    closed.wait();
  });
  allocated.wait();
  envoy_dynamic_module_type_memory_usage usage{};
  EXPECT_TRUE(get_memory_usage(&usage));
  // The thread holds a batch of credit in its slot, so it did take one.
  EXPECT_GE(usage.reserved_bytes, uint64_t{32} << 10);
  ASSERT_EQ(0, dlclose(handle));
  void* still_loaded = dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
  EXPECT_NE(nullptr, still_loaded);
  closed.count_down();
  thread.join();
  if (still_loaded != nullptr) {
    dlclose(still_loaded);
  }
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

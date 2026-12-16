#include <algorithm>
#include <fstream>
#include <limits>
#include <optional>
#include <vector>

#include "envoy/extensions/dynamic_modules/v3/dynamic_modules.pb.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/hex.h"
#include "source/common/crypto/utility.h"
#include "source/common/http/headers.h"
#include "source/common/json/json_loader.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/dynamic_module_stats.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/dynamic_modules/module_registry.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/init/mocks.h"
#include "test/mocks/server/admin_stream.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

using ::Envoy::StatusHelpers::HasStatus;
using ::Envoy::StatusHelpers::HasStatusCode;
using ::Envoy::StatusHelpers::HasStatusMessage;

namespace {

// Returns the object that the registry of loaded modules records under the given name.
std::optional<LoadedModule> findLoadedModule(absl::string_view name) {
  std::optional<LoadedModule> found;
  for (LoadedModule& module : loadedModules()) {
    if (module.description.name == name) {
      EXPECT_FALSE(found.has_value()) << "more than one loaded object is named " << name;
      found = std::move(module);
    }
  }
  return found;
}

// Sets what the program_memory_usage test module reports.
void setMemoryUsage(const DynamicModule& module, bool tracks_memory, uint64_t reserved_bytes,
                    uint64_t refused_allocations) {
  const auto set_memory_usage =
      module.getFunctionPointer<void (*)(bool, uint64_t, uint64_t)>("set_memory_usage");
  ASSERT_OK(set_memory_usage);
  (*set_memory_usage)(tracks_memory, reserved_bytes, refused_allocations);
}

// Returns the memory limit that the program_memory_limit test module enforces, 0 for none.
uint64_t enforcedMemoryLimit(const DynamicModule& module) {
  const auto get_limit =
      module.getFunctionPointer<uint64_t (*)()>("program_memory_limit_get_limit");
  EXPECT_OK(get_limit);
  return get_limit.ok() ? (*get_limit)() : 0;
}

// Returns how many times Envoy called the memory limit hook of the program_memory_limit test
// module.
uint64_t memoryLimitCalls(const DynamicModule& module) {
  const auto get_calls =
      module.getFunctionPointer<uint64_t (*)()>("program_memory_limit_get_calls");
  EXPECT_OK(get_calls);
  return get_calls.ok() ? (*get_calls)() : 0;
}

// Builds a config that loads the given local file under the given name, with the given memory
// limit if it is not 0.
ProtoDynamicModuleConfig memoryLimitConfig(const std::string& path, absl::string_view name,
                                           uint64_t memory_limit_bytes) {
  ProtoDynamicModuleConfig config;
  config.set_name(std::string(name));
  config.mutable_module()->mutable_local()->set_filename(path);
  if (memory_limit_bytes != 0) {
    config.mutable_memory_limit_bytes()->set_value(memory_limit_bytes);
  }
  return config;
}

} // namespace

TEST(DynamicModuleTestGeneral, InvalidPath) {
  EXPECT_LOG_CONTAINS("error", "Unable to load dynamic module invalid_name", {
    EXPECT_THAT(newDynamicModule("invalid_name", false),
                HasStatusCode(absl::StatusCode::kInvalidArgument));
  });
}

// A shared object that is truncated mid-copy has a valid ELF header but is unusable. The failure
// must be logged so that a corrupt module can be told apart from a healthy one.
TEST(DynamicModuleTestGeneral, TruncatedSharedObject) {
  std::ifstream input(testSharedObjectPath("no_op", "c"), std::ios::binary);
  ASSERT_TRUE(input.good());
  std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  ASSERT_GT(bytes.size(), 128);

  const std::filesystem::path truncated =
      std::filesystem::temp_directory_path() / "envoy_truncated_module.so";
  {
    std::ofstream out(truncated, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), 128);
  }

  EXPECT_LOG_CONTAINS("error", absl::StrCat("Unable to load dynamic module ", truncated.string()), {
    EXPECT_THAT(newDynamicModule(truncated, false),
                HasStatusCode(absl::StatusCode::kInvalidArgument));
  });
  std::filesystem::remove(truncated);
}

// The parameter is the value of the dynamic_modules_rerun_failed_program_init runtime guard.
class RerunFailedProgramInitTest : public testing::TestWithParam<bool> {
protected:
  RerunFailedProgramInitTest() {
    scoped_runtime_.mergeValues(
        {{"envoy.reloadable_features.dynamic_modules_rerun_failed_program_init",
          GetParam() ? "true" : "false"}});
  }

  TestScopedRuntime scoped_runtime_;
};

INSTANTIATE_TEST_SUITE_P(RuntimeGuard, RerunFailedProgramInitTest, testing::Bool(),
                         testing::PrintToStringParamName());

TEST_P(RerunFailedProgramInitTest, NextLoadAfterAFailedProgramInit) {
  // Every run loads a copy of its own, since do_not_close keeps the module loaded after its program
  // init function fails.
  static int runs = 0;
  const std::filesystem::path path =
      TestEnvironment::temporaryPath(absl::StrCat("program_init_fail_once_", ++runs, ".so"));
  // A copy that an earlier process left behind is read-only, like the shared object that it copies.
  std::filesystem::remove(path);
  std::filesystem::copy_file(testSharedObjectPath("program_init_fail_once", "c"), path);
  EXPECT_LOG_CONTAINS("error", "envoy_dynamic_module_on_program_init returned null", {
    EXPECT_THAT(newDynamicModule(path, /*do_not_close=*/true),
                HasStatusCode(absl::StatusCode::kInvalidArgument));
  });
  absl::StatusOr<DynamicModulePtr> module = newDynamicModule(path, /*do_not_close=*/true);
  ASSERT_OK(module);
  const auto get_init_calls = (*module)->getFunctionPointer<int (*)()>("get_init_calls");
  ASSERT_OK(get_init_calls);
  // Without the runtime guard, the next load uses the module without its program init function.
  EXPECT_EQ(GetParam() ? 2 : 1, (*get_init_calls)());
  // Only a module whose program init succeeded is in the registry of loaded modules.
  EXPECT_EQ(GetParam(), findLoadedModule(moduleNameFromPath(path)).has_value());
}

// Without the runtime guard, a load of a module whose program init failed returns the module
// without running it again, and Envoy sets a memory limit only after a program init succeeded.
TEST(DynamicModuleTestGeneral, MemoryLimitNeedsASuccessfulProgramInit) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.dynamic_modules_rerun_failed_program_init", "false"}});
  // A copy of its own, since do_not_close keeps the module loaded after its program init fails.
  const std::filesystem::path path =
      TestEnvironment::temporaryPath("program_init_fail_once_memory_limit.so");
  std::filesystem::remove(path);
  std::filesystem::copy_file(testSharedObjectPath("program_init_fail_once", "c"), path);
  EXPECT_LOG_CONTAINS("error", "envoy_dynamic_module_on_program_init returned null", {
    EXPECT_THAT(newDynamicModule(path, /*do_not_close=*/true),
                HasStatusCode(absl::StatusCode::kInvalidArgument));
  });

  ProtoDynamicModuleConfig config = memoryLimitConfig(path.string(), "init_failed", 1 << 20);
  config.set_do_not_close(true);
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  EXPECT_THAT(newDynamicModuleByConfig(config, "test_module", context),
              HasStatus(absl::StatusCode::kFailedPrecondition,
                        "Failed to set the memory limit of 1048576 bytes: the program init of the "
                        "dynamic module did not succeed"));
  EXPECT_EQ(1U, failureCounter(context.scope(), ModuleLoadErrorStat, "test_module"));
  EXPECT_EQ(0U, failureCounter(context.scope(), MemoryLimitErrorStat, "test_module"));
}

TEST(DynamicModuleTestGeneral, ProgramInitRunsAgainAfterTheModuleIsUnloaded) {
  for (int load = 0; load < 2; ++load) {
    SCOPED_TRACE(load);
    absl::StatusOr<DynamicModulePtr> module =
        newDynamicModule(testSharedObjectPath("program_init_count", "c"), /*do_not_close=*/false);
    ASSERT_OK(module);
    const auto get_init_calls = (*module)->getFunctionPointer<int (*)()>("get_init_calls");
    ASSERT_OK(get_init_calls);
    // The previous load unloaded its copy, so every load initializes a fresh one.
    EXPECT_EQ(1, (*get_init_calls)());
  }
}

INSTANTIATE_TEST_SUITE_P(LanguageTests, DynamicModuleTestLanguages, testing::Values("c", "rust"),
                         DynamicModuleTestLanguages::languageParamToTestName);

TEST_P(DynamicModuleTestLanguages, DoNotClose) {
  std::string language = GetParam();
  using GetSomeVariableFuncType = int (*)(void);
  absl::StatusOr<DynamicModulePtr> module =
      newDynamicModule(testSharedObjectPath("no_op", language), false);
  EXPECT_OK(module);
  const auto getSomeVariable =
      module->get()->getFunctionPointer<GetSomeVariableFuncType>("getSomeVariable");
  EXPECT_OK(getSomeVariable);
  EXPECT_EQ(getSomeVariable.value()(), 1);
  EXPECT_EQ(getSomeVariable.value()(), 2);
  EXPECT_EQ(getSomeVariable.value()(), 3);

  // Release the module, and reload it.
  module->reset();
  module = newDynamicModule(testSharedObjectPath("no_op", language), true);
  EXPECT_OK(module);

  // This module must be reloaded and the variable must be reset.
  const auto getSomeVariable2 =
      (module->get()->getFunctionPointer<GetSomeVariableFuncType>("getSomeVariable"));
  EXPECT_OK(getSomeVariable2);
  EXPECT_EQ(getSomeVariable2.value()(), 1); // Start from 1 again.
  EXPECT_EQ(getSomeVariable2.value()(), 2);
  EXPECT_EQ(getSomeVariable2.value()(), 3);

  // Release the module, and reload it.
  module->reset();
  module = newDynamicModule(testSharedObjectPath("no_op", language), false);
  EXPECT_OK(module);

  // This module must be the already loaded one, and the variable must be kept.
  const auto getSomeVariable3 =
      module->get()->getFunctionPointer<GetSomeVariableFuncType>("getSomeVariable");
  EXPECT_OK(getSomeVariable3);
  EXPECT_EQ(getSomeVariable3.value()(), 4); // Start from 4.
}

TEST(DynamicModuleTestLanguages, InitFunctionOnlyCalledOnce) {
  const auto path = testSharedObjectPath("program_init_assert", "c");
  absl::StatusOr<DynamicModulePtr> m1 = newDynamicModule(path, false);
  EXPECT_OK(m1);
  // At this point, m1 is alive, so the init function should have been called.
  // When creating a new module with the same path, the init function should not be called again.
  absl::StatusOr<DynamicModulePtr> m2 = newDynamicModule(path, false);
  EXPECT_OK(m2);
  m1->reset();
  m2->reset();

  // Even with the do_not_close=true, init function should only be called once.
  m1 = newDynamicModule(path, true);
  EXPECT_OK(m1);
  m1->reset(); // Closing the module, but the module is still alive in the process.
  // This m2 should point to the same module as m1 whose handle is already freed, but
  // the init function should not be called again.
  m2 = newDynamicModule(path, true);
  EXPECT_OK(m2);
}

TEST(DynamicModuleTestLanguages, LoadLibGlobally) {
  const auto path = testSharedObjectPath("program_global", "c");
  absl::StatusOr<DynamicModulePtr> module = newDynamicModule(path, false, true);
  EXPECT_OK(module);

  // The child module should be able to access the symbol from the global module.
  const auto child_path = testSharedObjectPath("program_child", "c");
  absl::StatusOr<DynamicModulePtr> child_module = newDynamicModule(child_path, false, false);
  EXPECT_OK(child_module);

  using GetSomeVariableFuncType = int (*)(void);
  const auto getSomeVariable =
      child_module->get()->getFunctionPointer<GetSomeVariableFuncType>("getSomeVariable");
  EXPECT_OK(getSomeVariable);
  EXPECT_EQ(getSomeVariable.value()(), 42);
}

// By default the loader binds now (RTLD_NOW), resolving every referenced symbol at load. The
// runtime guard reverts it to lazy binding (RTLD_LAZY). A self-contained module loads under both
// bindings, so loading it in each mode exercises both branches of the binding-mode selection.
TEST(DynamicModuleTestLanguages, RtldNowIsDefaultAndRuntimeGuardReverts) {
  // Default: RTLD_NOW. A self-contained module resolves every symbol at load.
  absl::StatusOr<DynamicModulePtr> now_module =
      newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(now_module);

  // The runtime guard reverts the loader to RTLD_LAZY. The module still loads with lazy binding.
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.dynamic_modules_rtld_now", "false"}});
  absl::StatusOr<DynamicModulePtr> lazy_module =
      newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(lazy_module);
}

TEST_P(DynamicModuleTestLanguages, NoProgramInit) {
  std::string language = GetParam();
  EXPECT_LOG_CONTAINS("error", "Failed to resolve symbol envoy_dynamic_module_on_program_init", {
    EXPECT_THAT(newDynamicModule(testSharedObjectPath("no_program_init", language), false),
                HasStatus(absl::StatusCode::kInvalidArgument,
                          testing::HasSubstr("Failed to resolve symbol "
                                             "envoy_dynamic_module_on_program_"
                                             "init")));
  });
}

TEST_P(DynamicModuleTestLanguages, ProgramInitFail) {
  std::string language = GetParam();
  EXPECT_LOG_CONTAINS("error", "envoy_dynamic_module_on_program_init returned null", {
    EXPECT_THAT(newDynamicModule(testSharedObjectPath("program_init_fail", language), false),
                HasStatus(absl::StatusCode::kInvalidArgument,
                          testing::HasSubstr("Failed to initialize dynamic module:")));
  });
}

TEST_P(DynamicModuleTestLanguages, ABIVersionMismatch) {
  // We expect a warning log for ABI version mismatch but still load the module successfully. The
  // log carries the module version string, which confirms it was copied out of module memory. This
  // module has a dedicated version so it is loaded fresh and on_program_init runs the check.
  std::string language = GetParam();
  EXPECT_LOG_CONTAINS("warn", "invalid-version-hash is deprecated", {
    absl::StatusOr<DynamicModulePtr> result =
        newDynamicModule(testSharedObjectPath("abi_version_mismatch", language), false);
    EXPECT_OK(result);
  });
}

TEST(DynamicModuleMemoryUsage, ModuleReportsItsMemoryUsage) {
  absl::StatusOr<DynamicModulePtr> module =
      newDynamicModule(testSharedObjectPath("program_memory_usage", "c"), false);
  ASSERT_OK(module);
  setMemoryUsage(**module, true, 4096, 3);
  std::optional<LoadedModule> loaded = findLoadedModule("program_memory_usage");
  ASSERT_TRUE(loaded.has_value());
  ASSERT_TRUE(loaded->memory_usage.has_value());
  EXPECT_EQ(4096U, loaded->memory_usage->reserved_bytes);
  EXPECT_EQ(3U, loaded->memory_usage->refused_allocations);

  // A module whose hook returns false reports nothing.
  setMemoryUsage(**module, false, 4096, 3);
  loaded = findLoadedModule("program_memory_usage");
  ASSERT_TRUE(loaded.has_value());
  EXPECT_FALSE(loaded->memory_usage.has_value());
}

// The Rust SDK exports the memory usage hook from every module, and it returns false until the
// module registers a source, while the C module does not export it.
TEST_P(DynamicModuleTestLanguages, ModuleWithoutMemoryTrackingReportsNoMemoryUsage) {
  absl::StatusOr<DynamicModulePtr> module =
      newDynamicModule(testSharedObjectPath("no_op", GetParam()), false);
  ASSERT_OK(module);
  EXPECT_EQ(GetParam() == "rust",
            (*module)
                ->getFunctionPointer<decltype(&envoy_dynamic_module_on_program_get_memory_usage)>(
                    "envoy_dynamic_module_on_program_get_memory_usage")
                .ok());
  const std::optional<LoadedModule> loaded = findLoadedModule("no_op");
  ASSERT_TRUE(loaded.has_value());
  EXPECT_FALSE(loaded->memory_usage.has_value());
}

TEST(LoadedModuleRegistry, ModuleNameFromPath) {
  EXPECT_EQ("foo", moduleNameFromPath("/path/to/libfoo.so"));
  EXPECT_EQ("foo", moduleNameFromPath("foo.so"));
  EXPECT_EQ("library", moduleNameFromPath("liblibrary.so"));
  EXPECT_EQ("envoy_dynamic_module_abc", moduleNameFromPath("/tmp/envoy_dynamic_module_abc.so"));
  // A name that the prefix and the extension leave empty keeps the whole file name.
  EXPECT_EQ("lib.so", moduleNameFromPath("/path/to/lib.so"));
}

TEST(LoadedModuleRegistry, RecordsEachLoadedObjectOnce) {
  const std::string path = testSharedObjectPath("program_memory_usage", "c");
  EXPECT_FALSE(findLoadedModule("program_memory_usage").has_value());

  absl::StatusOr<DynamicModulePtr> first = newDynamicModule(path, false);
  ASSERT_OK(first);
  absl::StatusOr<DynamicModulePtr> second = newDynamicModule(path, false);
  ASSERT_OK(second);
  // Without a configured name, the registry names the object after its file.
  std::optional<LoadedModule> loaded = findLoadedModule("program_memory_usage");
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(2U, loaded->references);

  first->reset();
  loaded = findLoadedModule("program_memory_usage");
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(1U, loaded->references);

  // The last holder removes the object.
  second->reset();
  EXPECT_FALSE(findLoadedModule("program_memory_usage").has_value());
}

// Registering a module again does not count another reference, which its destructor would never
// release.
TEST(LoadedModuleRegistry, RegisteringAgainDoesNothing) {
  absl::StatusOr<DynamicModulePtr> module =
      newDynamicModule(testSharedObjectPath("program_memory_usage", "c"), false);
  ASSERT_OK(module);
  (*module)->registerLoaded({"another_name", "", "", false, false});
  std::optional<LoadedModule> loaded = findLoadedModule("program_memory_usage");
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(1U, loaded->references);
  EXPECT_FALSE(findLoadedModule("another_name").has_value());
  module->reset();
  EXPECT_FALSE(findLoadedModule("program_memory_usage").has_value());
}

namespace {

// A memory limit hook that records its calls, for registry tests with a fake loaded object.
struct FakeMemoryLimitHook {
  std::vector<uint64_t> calls;
  // The hook rejects a limit below this.
  uint64_t rejected_below{0};
  // Whether the hook refuses a looser limit or a removal.
  bool refuses_to_loosen{false};
  uint64_t enforced{0};
};

FakeMemoryLimitHook fake_memory_limit_hook;

bool fakeSetMemoryLimit(uint64_t limit_bytes) {
  FakeMemoryLimitHook& hook = fake_memory_limit_hook;
  hook.calls.push_back(limit_bytes);
  const bool looser = limit_bytes == 0 || (hook.enforced != 0 && limit_bytes > hook.enforced);
  if ((limit_bytes != 0 && limit_bytes < hook.rejected_below) ||
      (looser && hook.refuses_to_loosen)) {
    return false;
  }
  hook.enforced = limit_bytes;
  return true;
}

} // namespace

// The registry applies the strictest limit that the live holders of an object request, calls the
// hook only when that limit changes, and keeps no limit for an object after its last holder.
TEST(LoadedModuleRegistry, AppliesTheStrictestRequestOfLiveHolders) {
  // Only the address identifies the fake object, so no loader or module is involved.
  static const int fake_object = 0;
  const void* handle = &fake_object;
  FakeMemoryLimitHook& hook = fake_memory_limit_hook;
  hook = FakeMemoryLimitHook{};
  constexpr uint64_t MiB = uint64_t{1} << 20;
  for (int holder = 0; holder < 4; ++holder) {
    registerLoadedModule(handle, "", {"fake_limited", "", "", false, false}, nullptr);
  }
  EXPECT_TRUE(requestLoadedModuleMemoryLimit(handle, "", fakeSetMemoryLimit, 4 * MiB));
  EXPECT_TRUE(requestLoadedModuleMemoryLimit(handle, "", fakeSetMemoryLimit, 8 * MiB));
  hook.rejected_below = 2 * MiB;
  EXPECT_FALSE(requestLoadedModuleMemoryLimit(handle, "", fakeSetMemoryLimit, 1 * MiB));
  EXPECT_EQ(4 * MiB, findLoadedModule("fake_limited").value().memory_limit_bytes);
  EXPECT_TRUE(requestLoadedModuleMemoryLimit(handle, "", fakeSetMemoryLimit, 2 * MiB));
  EXPECT_EQ(2 * MiB, findLoadedModule("fake_limited").value().memory_limit_bytes);

  releaseLoadedModuleMemoryLimit(handle, "", 2 * MiB);
  EXPECT_EQ(4 * MiB, findLoadedModule("fake_limited").value().memory_limit_bytes);
  // A module that refuses a looser limit keeps the one that Envoy applied.
  hook.refuses_to_loosen = true;
  EXPECT_LOG_CONTAINS("warn",
                      "Dynamic module fake_limited refused to raise its memory limit from 4194304 "
                      "to 8388608 bytes",
                      releaseLoadedModuleMemoryLimit(handle, "", 4 * MiB));
  EXPECT_EQ(4 * MiB, findLoadedModule("fake_limited").value().memory_limit_bytes);
  hook.refuses_to_loosen = false;
  releaseLoadedModuleMemoryLimit(handle, "", 8 * MiB);
  EXPECT_EQ(0U, findLoadedModule("fake_limited").value().memory_limit_bytes);
  EXPECT_THAT(hook.calls,
              testing::ElementsAre(4 * MiB, 1 * MiB, 2 * MiB, 4 * MiB, 8 * MiB, uint64_t{0}));

  for (int holder = 0; holder < 4; ++holder) {
    unregisterLoadedModule(handle, "");
  }
  EXPECT_FALSE(findLoadedModule("fake_limited").has_value());

  // A handle that a later object reuses starts without a limit.
  registerLoadedModule(handle, "", {"fake_limited", "", "", false, false}, nullptr);
  EXPECT_EQ(0U, findLoadedModule("fake_limited").value().memory_limit_bytes);
  EXPECT_TRUE(requestLoadedModuleMemoryLimit(handle, "", fakeSetMemoryLimit, 8 * MiB));
  EXPECT_EQ(8 * MiB, hook.calls.back());

  // A module that refuses to remove the limit when its last holder releases it keeps the limit,
  // which the next registration of the object sees.
  hook.refuses_to_loosen = true;
  EXPECT_LOG_CONTAINS("warn",
                      "Dynamic module fake_limited refused to remove its memory limit of 8388608 "
                      "bytes",
                      releaseLoadedModuleMemoryLimit(handle, "", 8 * MiB));
  unregisterLoadedModule(handle, "");
  EXPECT_FALSE(findLoadedModule("fake_limited").has_value());
  registerLoadedModule(handle, "", {"fake_limited", "", "", false, false}, nullptr);
  EXPECT_EQ(8 * MiB, findLoadedModule("fake_limited").value().memory_limit_bytes);
  // A looser request does not call the hook, and its release tries the removal again.
  const size_t calls = hook.calls.size();
  EXPECT_TRUE(requestLoadedModuleMemoryLimit(handle, "", fakeSetMemoryLimit, 16 * MiB));
  EXPECT_EQ(calls, hook.calls.size());
  EXPECT_LOG_CONTAINS("warn", "refused to remove its memory limit of 8388608 bytes",
                      releaseLoadedModuleMemoryLimit(handle, "", 16 * MiB));
  EXPECT_EQ(uint64_t{0}, hook.calls.back());
  unregisterLoadedModule(handle, "");

  // The loader forgets the limit when it opens another object at the handle.
  forgetRetainedMemoryLimit(handle);
  registerLoadedModule(handle, "", {"fake_limited", "", "", false, false}, nullptr);
  EXPECT_EQ(0U, findLoadedModule("fake_limited").value().memory_limit_bytes);
  unregisterLoadedModule(handle, "");
}

// The holders that request memory limits can release them on any thread, which raises and removes
// the limit there, while the main thread reads the registry.
TEST(LoadedModuleRegistry, HoldersReleaseTheirMemoryLimitsOnOtherThreads) {
  const std::string path = testSharedObjectPath("program_memory_limit", "c");
  auto keeper = newDynamicModuleByConfig(memoryLimitConfig(path, "threaded_limits", 0), "test");
  ASSERT_OK(keeper);
  constexpr uint32_t holders = 8;
  std::vector<DynamicModulePtr> modules;
  for (uint32_t i = 0; i < holders; ++i) {
    auto module = newDynamicModuleByConfig(
        memoryLimitConfig(path, "threaded_limits", uint64_t{i + 1} << 20), "test");
    ASSERT_OK(module);
    modules.push_back(std::move(module->loaded));
  }
  EXPECT_EQ(1U << 20, enforcedMemoryLimit(*keeper->loaded));

  std::vector<Thread::ThreadPtr> threads;
  for (size_t i = 0; i < modules.size(); ++i) {
    threads.push_back(
        Thread::threadFactoryForTest().createThread([&modules, i] { modules[i].reset(); }));
  }
  for (int read = 0; read < 100; ++read) {
    const std::optional<LoadedModule> loaded = findLoadedModule("threaded_limits");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_LE(loaded->references, holders + 1);
  }
  for (Thread::ThreadPtr& thread : threads) {
    thread->join();
  }
  EXPECT_EQ(0U, findLoadedModule("threaded_limits").value().memory_limit_bytes);
  EXPECT_EQ(0U, enforcedMemoryLimit(*keeper->loaded));
}

// The last holder of a module can release it on any thread while the main thread reads the
// registry, which calls into the module.
TEST(LoadedModuleRegistry, HoldersReleaseTheModuleOnOtherThreads) {
  const std::string path = testSharedObjectPath("program_memory_usage", "c");
  constexpr uint32_t holders = 8;
  std::vector<DynamicModulePtr> modules;
  for (uint32_t i = 0; i < holders; ++i) {
    absl::StatusOr<DynamicModulePtr> module = newDynamicModule(path, false);
    ASSERT_OK(module);
    modules.push_back(std::move(*module));
  }

  std::vector<Thread::ThreadPtr> threads;
  for (size_t i = 0; i < modules.size(); ++i) {
    threads.push_back(
        Thread::threadFactoryForTest().createThread([&modules, i] { modules[i].reset(); }));
  }
  for (int read = 0; read < 100; ++read) {
    const std::optional<LoadedModule> loaded = findLoadedModule("program_memory_usage");
    if (loaded.has_value()) {
      EXPECT_LE(loaded->references, holders);
      EXPECT_TRUE(loaded->memory_usage.has_value());
    }
  }
  for (Thread::ThreadPtr& thread : threads) {
    thread->join();
  }
  EXPECT_FALSE(findLoadedModule("program_memory_usage").has_value());
}

TEST(CreateDynamicModulesByName, EnvoyDynamicModulesSearchPathSet) {
  TestEnvironment::setEnvVar(
      "ENVOY_DYNAMIC_MODULES_SEARCH_PATH",
      TestEnvironment::substitute(
          "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/rust"),
      1);

  absl::StatusOr<DynamicModulePtr> module = newDynamicModuleByName("no_op", false);
  EXPECT_OK(module) << "Failed to load module";
  TestEnvironment::unsetEnvVar("ENVOY_DYNAMIC_MODULES_SEARCH_PATH");
}

TEST(CreateDynamicModulesByName, EnvoyDynamicModulesSearchPathNotSetFallbackToCwd) {
  std::filesystem::path test_lib = testSharedObjectPath("no_op", "c");
  std::filesystem::path staged_lib = TestEnvironment::substitute("{{ test_rundir }}/libfoo.so");
  std::filesystem::copy(test_lib, staged_lib);
  absl::StatusOr<DynamicModulePtr> module = newDynamicModuleByName("foo", false);
  EXPECT_OK(module) << "Failed to load module";
  // Unload the module first, since Windows cannot delete a loaded DLL.
  if (module.ok()) {
    module->reset();
  }
  std::filesystem::remove(staged_lib);
}

TEST(CreateDynamicModulesByName, DlopenDefaultSearchPath) {
  TestEnvironment::setEnvVar("ENVOY_DYNAMIC_MODULES_SEARCH_PATH", "/should/not/find/this/path", 1);

  std::filesystem::path test_lib = testSharedObjectPath("no_op", "c");
  std::filesystem::path staged_lib =
      TestEnvironment::substitute("{{ test_rundir }}/libwhatever.so");
  std::filesystem::copy(test_lib, staged_lib);
  absl::StatusOr<DynamicModulePtr> module = newDynamicModuleByName("whatever", false);
  EXPECT_OK(module) << "Failed to load module";

  TestEnvironment::unsetEnvVar("ENVOY_DYNAMIC_MODULES_SEARCH_PATH");
  // Unload the module first, since Windows cannot delete a loaded DLL.
  if (module.ok()) {
    module->reset();
  }
  std::filesystem::remove(staged_lib);
}

TEST(StaticModule, LoadSuccess) {
  absl::StatusOr<DynamicModulePtr> result = newStaticModule("matcher_no_op_static");
  EXPECT_OK(result);
}

TEST(StaticModule, SymbolNotFound) {
  // "nonexistent_module" has no prefixed symbols in the binary.
  EXPECT_LOG_CONTAINS("error", "Unable to load dynamic module nonexistent_module", {
    EXPECT_THAT(newStaticModule("nonexistent_module"),
                HasStatus(absl::StatusCode::kInvalidArgument,
                          testing::HasSubstr("Failed to resolve symbol "
                                             "envoy_dynamic_module_on_program_init")));
  });
}

TEST(StaticModule, ProgramInitFail) {
  EXPECT_LOG_CONTAINS("error",
                      "Unable to load dynamic module program_init_fail_static: "
                      "envoy_dynamic_module_on_program_init returned null",
                      {
                        EXPECT_THAT(
                            newStaticModule("program_init_fail_static"),
                            HasStatus(absl::StatusCode::kInvalidArgument,
                                      testing::HasSubstr("Failed to initialize static module:")));
                      });
}

TEST(StaticModule, MultipleLoads) {
  absl::StatusOr<DynamicModulePtr> c_module =
      newDynamicModuleByName("matcher_no_op_static", /*do_not_close=*/false);
  EXPECT_OK(c_module);

  absl::StatusOr<DynamicModulePtr> c_module_2 =
      newDynamicModuleByName("matcher_no_op_static", /*do_not_close=*/false);
  EXPECT_OK(c_module_2);
}

TEST(StaticModule, MultipleRustModules) {
  auto http_module = newDynamicModuleByName("no_op_static", /*do_not_close=*/true);
  ASSERT_OK(http_module);
  auto listener_module = newDynamicModuleByName("listener_no_op_static", /*do_not_close=*/true);
  ASSERT_OK(listener_module);

  // These hooks live in the SDK, not in the module crates. Each module must have
  // its own SDK hooks and factory state, while sharing the Rust runtime.
  using NewHttpConfig = decltype(&envoy_dynamic_module_on_http_filter_config_new);
  const auto http_config_new = http_module.value()->getFunctionPointer<NewHttpConfig>(
      "envoy_dynamic_module_on_http_filter_config_new");
  ASSERT_OK(http_config_new);
  const auto other_http_config_new = listener_module.value()->getFunctionPointer<NewHttpConfig>(
      "envoy_dynamic_module_on_http_filter_config_new");
  ASSERT_OK(other_http_config_new);
  EXPECT_NE(http_config_new.value(), other_http_config_new.value());

  const envoy_dynamic_module_type_envoy_buffer name = {"foo", 3};
  const envoy_dynamic_module_type_envoy_buffer config = {"bar", 3};
  auto http_config = http_config_new.value()(nullptr, name, config);
  ASSERT_NE(http_config, nullptr);
  const auto http_config_destroy =
      http_module.value()
          ->getFunctionPointer<decltype(&envoy_dynamic_module_on_http_filter_config_destroy)>(
              "envoy_dynamic_module_on_http_filter_config_destroy");
  ASSERT_OK(http_config_destroy);
  http_config_destroy.value()(http_config);

  const auto listener_config_new =
      listener_module.value()
          ->getFunctionPointer<decltype(&envoy_dynamic_module_on_listener_filter_config_new)>(
              "envoy_dynamic_module_on_listener_filter_config_new");
  ASSERT_OK(listener_config_new);
  auto listener_config = listener_config_new.value()(nullptr, name, config);
  ASSERT_NE(listener_config, nullptr);
  const auto listener_config_destroy =
      listener_module.value()
          ->getFunctionPointer<decltype(&envoy_dynamic_module_on_listener_filter_config_destroy)>(
              "envoy_dynamic_module_on_listener_filter_config_destroy");
  ASSERT_OK(listener_config_destroy);
  listener_config_destroy.value()(listener_config);
}

TEST(StaticModule, RegistryRecordsEveryLoad) {
  absl::StatusOr<DynamicModulePtr> first = newStaticModule("program_memory_usage_static");
  ASSERT_OK(first);
  absl::StatusOr<DynamicModulePtr> second = newStaticModule("program_memory_usage_static");
  ASSERT_OK(second);
  std::optional<LoadedModule> loaded = findLoadedModule("program_memory_usage_static");
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(2U, loaded->references);
  // The hook of a static module is resolved with its prefix.
  ASSERT_TRUE(loaded->memory_usage.has_value());
  EXPECT_EQ(1234U, loaded->memory_usage->reserved_bytes);
  EXPECT_EQ(5U, loaded->memory_usage->refused_allocations);

  first->reset();
  second->reset();
  EXPECT_FALSE(findLoadedModule("program_memory_usage_static").has_value());
}

TEST(CreateDynamicModulesByName, ModuleNotFound) {
  EXPECT_LOG_CONTAINS("error", "Unable to load dynamic module", {
    absl::StatusOr<DynamicModulePtr> module = newDynamicModuleByName("no_op", false);
    EXPECT_THAT(
        module,
        HasStatus(absl::StatusCode::kInvalidArgument,
                  testing::HasSubstr(
                      "Failed to load dynamic module: libno_op.so not found in any search path")));
  });
}

TEST(CreateDynamicModulesByName, ModuleNotFoundIncrementsCounter) {
  Stats::IsolatedStoreImpl store;
  Stats::Scope& scope = *store.rootScope();
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context, scope()).WillByDefault(testing::ReturnRef(scope));

  EXPECT_LOG_CONTAINS("error", "Unable to load dynamic module", {
    EXPECT_THAT(newDynamicModuleByName("no_op", false, false, context, "my-bridge"),
                HasStatusCode(absl::StatusCode::kInvalidArgument));
  });
  EXPECT_EQ(1U, failureCounter(scope, ModuleLoadErrorStat, "my-bridge"));
}

TEST(CreateDynamicModulesByName, RegistryRecordsTheModuleName) {
  DynamicModulesTestEnvironment::setModulesSearchPath();
  absl::StatusOr<DynamicModulePtr> module = newDynamicModuleByName("program_memory_usage", false);
  ASSERT_OK(module);
  EXPECT_TRUE(findLoadedModule("program_memory_usage").has_value());
  TestEnvironment::unsetEnvVar("ENVOY_DYNAMIC_MODULES_SEARCH_PATH");
}

// A load reads the reporting interval from the bootstrap configuration, since a bootstrap extension
// loads its module before the server creates its stats configuration.
TEST(CreateDynamicModulesByName, LoadWithContextStartsMemoryStatsReporter) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  context.bootstrap_.mutable_stats_flush_interval()->set_seconds(3);
  EXPECT_CALL(context, statsConfig()).Times(0);
  auto* timer = new testing::NiceMock<Event::MockTimer>(&context.dispatcher_);
  EXPECT_CALL(*timer, enableTimer(std::chrono::milliseconds(3000), testing::_));
  EXPECT_LOG_CONTAINS("error", "Unable to load dynamic module", {
    EXPECT_THAT(newDynamicModuleByName("no_op", false, false, context, "my-bridge"),
                HasStatusCode(absl::StatusCode::kInvalidArgument));
  });
}

TEST(NewDynamicModuleFromBytes, Success) {
  std::filesystem::path test_lib = testSharedObjectPath("no_op", "c");
  std::ifstream input(test_lib, std::ios::binary);
  ASSERT_TRUE(input.good()) << "Failed to open test shared object file: " << test_lib;
  const std::string module_bytes((std::istreambuf_iterator<char>(input)),
                                 std::istreambuf_iterator<char>());

  const std::string sha256 = "deadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeef";
  // Ensure no leftover from previous runs.
  const std::filesystem::path temp_path =
      std::filesystem::temp_directory_path() / fmt::format("envoy_dynamic_module_{}.so", sha256);
  std::filesystem::remove(temp_path);

  absl::StatusOr<DynamicModulePtr> module =
      newDynamicModuleFromBytes(module_bytes, sha256, false, false, "remote_module");
  EXPECT_OK(module) << "Failed to load module from bytes";
  EXPECT_TRUE(std::filesystem::exists(temp_path));
  EXPECT_TRUE(findLoadedModule("remote_module").has_value());

  // Cleanup.
  module->reset();
  std::filesystem::remove(temp_path);
}

TEST(NewDynamicModuleFromBytes, InvalidBytes) {
  const std::string garbage = "this is not a valid shared object";
  const std::string sha256 = "0000000000000000000000000000000000000000000000000000000000000000";
  const std::filesystem::path temp_path =
      std::filesystem::temp_directory_path() / fmt::format("envoy_dynamic_module_{}.so", sha256);
  std::filesystem::remove(temp_path);

  absl::StatusOr<DynamicModulePtr> module =
      newDynamicModuleFromBytes(garbage, sha256, false, false);
  EXPECT_THAT(module, HasStatusCode(absl::StatusCode::kInvalidArgument));

  // The invalid file should have been cleaned up.
  EXPECT_FALSE(std::filesystem::exists(temp_path));
}

TEST(VerifyFileSha256, RoundTripWithComputedDigest) {
  const std::filesystem::path tmp =
      std::filesystem::temp_directory_path() / "envoy_verify_sha256_round_trip.bin";
  const std::string contents = "the quick brown fox jumps over the lazy dog";
  {
    std::ofstream out(tmp, std::ios::binary);
    out << contents;
  }
  Buffer::OwnedImpl hash_buffer(contents);
  const std::string expected_hex =
      Hex::encode(::Envoy::Common::Crypto::UtilitySingleton::get().getSha256Digest(hash_buffer));
  EXPECT_OK(verifyFileSha256(tmp, expected_hex));
  std::filesystem::remove(tmp);
}

TEST(VerifyFileSha256, MismatchReturnsFailedPrecondition) {
  const std::filesystem::path tmp =
      std::filesystem::temp_directory_path() / "envoy_verify_sha256_mismatch.bin";
  {
    std::ofstream out(tmp, std::ios::binary);
    out << "envoy";
  }
  const std::string wrong_sha = "0000000000000000000000000000000000000000000000000000000000000000";
  auto status = verifyFileSha256(tmp, wrong_sha);
  EXPECT_THAT(status, HasStatus(absl::StatusCode::kFailedPrecondition,
                                testing::HasSubstr("SHA256 mismatch")));
  EXPECT_THAT(std::string(status.message()), testing::HasSubstr(wrong_sha));
  std::filesystem::remove(tmp);
}

TEST(VerifyFileSha256, MissingFileReturnsInternal) {
  const std::filesystem::path missing =
      std::filesystem::temp_directory_path() / "envoy_verify_sha256_missing.bin";
  std::filesystem::remove(missing);
  ASSERT_FALSE(std::filesystem::exists(missing));
  auto status =
      verifyFileSha256(missing, "0000000000000000000000000000000000000000000000000000000000000000");
  EXPECT_THAT(status, HasStatus(absl::StatusCode::kInternal,
                                testing::HasSubstr("Failed to open file for SHA256 verification")));
}

TEST(VerifyFileSha256, EmptyFileMatchesEmptyDigest) {
  const std::filesystem::path tmp =
      std::filesystem::temp_directory_path() / "envoy_verify_sha256_empty.bin";
  {
    std::ofstream out(tmp, std::ios::binary);
  }
  // SHA256 of the empty input.
  const std::string empty_sha = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  EXPECT_OK(verifyFileSha256(tmp, empty_sha));
  std::filesystem::remove(tmp);
}

TEST(VerifyFileSha256, LargeFileExceedingChunkSize) {
  // Force the helper through multiple iterations of its 64 KiB read loop. 200 KiB picks up
  // three full chunks plus a partial tail, exercising the streaming `SHA256_Update` path.
  const std::filesystem::path tmp =
      std::filesystem::temp_directory_path() / "envoy_verify_sha256_large.bin";
  std::string contents(200 * 1024, '\0');
  for (size_t i = 0; i < contents.size(); ++i) {
    contents[i] = static_cast<char>(i & 0xFF);
  }
  {
    std::ofstream out(tmp, std::ios::binary);
    out.write(contents.data(), contents.size());
  }
  Buffer::OwnedImpl hash_buffer(contents);
  const std::string expected_hex =
      Hex::encode(::Envoy::Common::Crypto::UtilitySingleton::get().getSha256Digest(hash_buffer));
  EXPECT_OK(verifyFileSha256(tmp, expected_hex));
  std::filesystem::remove(tmp);
}

TEST(VerifyFileSha256, MixedCaseExpectedHexNormalised) {
  const std::filesystem::path tmp =
      std::filesystem::temp_directory_path() / "envoy_verify_sha256_mixed_case.bin";
  const std::string contents = "case-insensitive-hash";
  {
    std::ofstream out(tmp, std::ios::binary);
    out << contents;
  }
  Buffer::OwnedImpl hash_buffer(contents);
  std::string expected_hex =
      Hex::encode(::Envoy::Common::Crypto::UtilitySingleton::get().getSha256Digest(hash_buffer));
  // Upper-case the expected hex and verify it still matches (the helper lower-cases before
  // comparing).
  for (char& c : expected_hex) {
    c = absl::ascii_toupper(c);
  }
  EXPECT_OK(verifyFileSha256(tmp, expected_hex));
  std::filesystem::remove(tmp);
}

TEST(NewDynamicModuleFromBytes, RepeatedLoadReusesDlopenHandle) {
  std::filesystem::path test_lib = testSharedObjectPath("no_op", "c");
  std::ifstream input(test_lib, std::ios::binary);
  ASSERT_TRUE(input.good());
  const std::string module_bytes((std::istreambuf_iterator<char>(input)),
                                 std::istreambuf_iterator<char>());

  const std::string sha256 = "1111111111111111111111111111111111111111111111111111111111111111";
  const std::filesystem::path temp_path =
      std::filesystem::temp_directory_path() / fmt::format("envoy_dynamic_module_{}.so", sha256);
  std::filesystem::remove(temp_path);

#ifdef WIN32
  // Windows cannot delete a loaded DLL, so let the module unload once both handles are released
  // instead of pinning it for the rest of the process.
  constexpr bool do_not_close = false;
#else
  constexpr bool do_not_close = true;
#endif

  // First load writes and loads the module.
  absl::StatusOr<DynamicModulePtr> module1 =
      newDynamicModuleFromBytes(module_bytes, sha256, do_not_close, false);
  ASSERT_OK(module1);
  ASSERT_TRUE(std::filesystem::exists(temp_path));

  // Second load with the same sha256 — writes again but the RTLD_NOLOAD check in
  // newDynamicModule returns the existing handle, so the init function is not called twice.
  absl::StatusOr<DynamicModulePtr> module2 =
      newDynamicModuleFromBytes(module_bytes, sha256, do_not_close, false);
  ASSERT_OK(module2);

  // Cleanup.
  module1->reset();
  module2->reset();
  std::filesystem::remove(temp_path);
}

namespace {

// Returns the hex-encoded SHA256 of the given bytes.
std::string sha256Hex(const std::string& bytes) {
  Buffer::OwnedImpl buffer(bytes);
  return Hex::encode(::Envoy::Common::Crypto::UtilitySingleton::get().getSha256Digest(buffer));
}

// Reads the raw bytes of the test shared object at the given path.
std::string readModuleBytes(const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  EXPECT_TRUE(input.good()) << "failed to open " << path;
  return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

// Unit tests for newDynamicModuleByConfig(), covering every sourcing branch: by-name, local file,
// the various invalid-config rejections, and all of the remote HTTP source paths (no context, cache
// hit, tampered cache, cache-load failure, NACK, missing init manager, missing callback, and the
// asynchronous fetch).
class NewDynamicModuleByConfigTest : public testing::Test {
protected:
  NewDynamicModuleByConfigTest() {
    TestEnvironment::setEnvVar("ENVOY_DYNAMIC_MODULES_SEARCH_PATH",
                               TestEnvironment::substitute(
                                   "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/c"),
                               1);
  }
  ~NewDynamicModuleByConfigTest() override {
    TestEnvironment::unsetEnvVar("ENVOY_DYNAMIC_MODULES_SEARCH_PATH");
  }

  // Builds a config whose module is sourced from a remote HTTP data source with the given SHA256.
  ProtoDynamicModuleConfig makeRemoteConfig(absl::string_view sha256) {
    ProtoDynamicModuleConfig config;
    auto* remote = config.mutable_module()->mutable_remote();
    remote->mutable_http_uri()->set_uri("https://example.com/module.so");
    remote->mutable_http_uri()->set_cluster("cluster_1");
    remote->mutable_http_uri()->mutable_timeout()->set_seconds(5);
    remote->set_sha256(std::string(sha256));
    return config;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
};

// Neither name nor module set: the config is rejected. No context is needed for this path.
TEST_F(NewDynamicModuleByConfigTest, NoModuleNorName) {
  ProtoDynamicModuleConfig config;
  auto result = newDynamicModuleByConfig(config, "test_module");
  EXPECT_THAT(result,
              HasStatusMessage(testing::HasSubstr("Either 'name' or 'module' must be specified")));
}

// By-name loading succeeds synchronously and requires no context (the context-less caller path).
TEST_F(NewDynamicModuleByConfigTest, ByNameSuccess) {
  ProtoDynamicModuleConfig config;
  config.set_name("no_op");
  auto result = newDynamicModuleByConfig(config, "test_module");
  ASSERT_OK(result);
  EXPECT_NE(result->loaded, nullptr);
  EXPECT_EQ(result->async, nullptr);
}

// By-name loading of a missing module reports a load error.
TEST_F(NewDynamicModuleByConfigTest, ByNameFailure) {
  ProtoDynamicModuleConfig config;
  config.set_name("nonexistent_module");
  EXPECT_LOG_CONTAINS("error", "Unable to load dynamic module", {
    auto result = newDynamicModuleByConfig(config, "test_module", context_);
    EXPECT_THAT(result, HasStatusMessage(testing::HasSubstr("Failed to load dynamic module")));
  });
  EXPECT_EQ(1U, failureCounter(context_.scope(), ModuleLoadErrorStat, "test_module"));
}

// Local-file loading succeeds synchronously and requires no context (the context-less caller path).
TEST_F(NewDynamicModuleByConfigTest, LocalFileSuccess) {
  ProtoDynamicModuleConfig config;
  config.mutable_module()->mutable_local()->set_filename(testSharedObjectPath("no_op", "c"));
  auto result = newDynamicModuleByConfig(config, "test_module");
  ASSERT_OK(result);
  EXPECT_NE(result->loaded, nullptr);
  EXPECT_EQ(result->async, nullptr);
}

// A local file with a configured name is recorded under that name.
TEST_F(NewDynamicModuleByConfigTest, LocalFileRecordsTheConfiguredName) {
  const std::string path = testSharedObjectPath("program_memory_usage", "c");
  ProtoDynamicModuleConfig config;
  config.set_name("configured_name");
  config.mutable_module()->mutable_local()->set_filename(path);
  auto result = newDynamicModuleByConfig(config, "test_module");
  ASSERT_OK(result);
  EXPECT_TRUE(findLoadedModule("configured_name").has_value());
  EXPECT_FALSE(findLoadedModule("program_memory_usage").has_value());
}

// A load with a server factory context starts the memory statistics at the stats flush interval of
// the bootstrap configuration, without reading the stats configuration of the server.
TEST_F(NewDynamicModuleByConfigTest, LoadWithContextStartsMemoryStatsReporter) {
  context_.bootstrap_.mutable_stats_flush_interval()->set_seconds(2);
  EXPECT_CALL(context_, statsConfig()).Times(0);
  auto* timer = new NiceMock<Event::MockTimer>(&context_.dispatcher_);
  EXPECT_CALL(*timer, enableTimer(std::chrono::milliseconds(2000), testing::_));
  ProtoDynamicModuleConfig config;
  config.mutable_module()->mutable_local()->set_filename(testSharedObjectPath("no_op", "c"));
  ASSERT_OK(newDynamicModuleByConfig(config, "test_module", context_));
  // The server keeps one reporter.
  EXPECT_CALL(context_.dispatcher_, createTimer_(testing::_)).Times(0);
  ASSERT_OK(newDynamicModuleByConfig(config, "test_module", context_));
}

// Local-file loading of a missing path reports a load error.
TEST_F(NewDynamicModuleByConfigTest, LocalFileFailure) {
  ProtoDynamicModuleConfig config;
  config.mutable_module()->mutable_local()->set_filename("/nonexistent/path/to/module.so");
  auto result = newDynamicModuleByConfig(config, "test_module");
  EXPECT_THAT(result, HasStatusMessage(testing::HasSubstr("Failed to load dynamic module")));
}

// A module data source that is neither a local file path nor a remote source is rejected.
TEST_F(NewDynamicModuleByConfigTest, ModuleWithoutLocalFileOrRemoteRejected) {
  ProtoDynamicModuleConfig config;
  config.mutable_module()->mutable_local()->set_inline_bytes("AAAA");
  auto result = newDynamicModuleByConfig(config, "test_module");
  EXPECT_THAT(result, HasStatusMessage(testing::HasSubstr(
                          "Only local file path or remote HTTP source is supported")));
}

// A remote source without a factory context is rejected (the context-less caller cannot fetch).
TEST_F(NewDynamicModuleByConfigTest, RemoteWithoutContextRejected) {
  auto result = newDynamicModuleByConfig(makeRemoteConfig("abc123"), "test_module");
  EXPECT_THAT(result, HasStatusMessage(
                          testing::HasSubstr("Remote module sources require a factory context")));
}

// A cached file whose contents match the expected SHA256 is loaded directly (cache hit).
TEST_F(NewDynamicModuleByConfigTest, RemoteCacheHitLoads) {
  const std::string module_path = testSharedObjectPath("no_op", "c");
  const std::string sha = sha256Hex(readModuleBytes(module_path));
  const auto cached = moduleTempPath(sha);
  std::filesystem::create_directories(cached.parent_path());
  std::filesystem::copy_file(module_path, cached,
                             std::filesystem::copy_options::overwrite_existing);
  // The copy keeps the read-only attribute of the Bazel output on Windows, which would prevent
  // removing or overwriting the cached file later.
  std::filesystem::permissions(cached, std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::add);

  auto result = newDynamicModuleByConfig(makeRemoteConfig(sha), "test_module", context_);
  ASSERT_OK(result);
  EXPECT_NE(result->loaded, nullptr);
  EXPECT_EQ(result->async, nullptr);
  // Without a configured name, a remote module is named after its cached file, which holds its
  // SHA-256.
  EXPECT_TRUE(findLoadedModule(absl::StrCat("envoy_dynamic_module_", sha)).has_value());

  // Unload the module first, since Windows cannot delete a loaded DLL.
  result->loaded.reset();
  std::filesystem::remove(cached);
}

// A cached remote module with a configured name is recorded under that name.
TEST_F(NewDynamicModuleByConfigTest, RemoteCacheHitRecordsTheConfiguredName) {
  const std::string module_path = testSharedObjectPath("no_op", "c");
  const std::string sha = sha256Hex(readModuleBytes(module_path));
  const auto cached = moduleTempPath(sha);
  std::filesystem::create_directories(cached.parent_path());
  std::filesystem::copy_file(module_path, cached,
                             std::filesystem::copy_options::overwrite_existing);
  std::filesystem::permissions(cached, std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::add);

  ProtoDynamicModuleConfig config = makeRemoteConfig(sha);
  config.set_name("remote_name");
  auto result = newDynamicModuleByConfig(config, "test_module", context_);
  ASSERT_OK(result);
  EXPECT_TRUE(findLoadedModule("remote_name").has_value());

  // Unload the module first, since Windows cannot delete a loaded DLL.
  result->loaded.reset();
  std::filesystem::remove(cached);
}

// A cached file whose contents do not match the expected SHA256 is removed and the code falls
// through to the fetch path (which here rejects because no init manager is supplied).
TEST_F(NewDynamicModuleByConfigTest, RemoteCacheHitTamperedRemoved) {
  const std::string expected_sha = sha256Hex(readModuleBytes(testSharedObjectPath("no_op", "c")));
  const auto cached = moduleTempPath(expected_sha);
  std::filesystem::create_directories(cached.parent_path());
  {
    std::ofstream out(cached, std::ios::binary);
    out << "tampered bytes that do not match the expected sha256";
  }
  ASSERT_TRUE(std::filesystem::exists(cached));

  auto result = newDynamicModuleByConfig(makeRemoteConfig(expected_sha), "test_module", context_);
  EXPECT_THAT(result, HasStatusMessage(
                          testing::HasSubstr("Remote module sources require an init manager")));
  // The tampered cache entry must have been removed.
  EXPECT_FALSE(std::filesystem::exists(cached));
}

// A cached file whose contents match the expected SHA256 but is not a valid shared object reports
// a clear load error without re-fetching.
TEST_F(NewDynamicModuleByConfigTest, RemoteCacheHitValidShaButLoadFails) {
  const std::string garbage = "this is not a valid shared object";
  const std::string sha = sha256Hex(garbage);
  const auto cached = moduleTempPath(sha);
  std::filesystem::create_directories(cached.parent_path());
  {
    std::ofstream out(cached, std::ios::binary);
    out << garbage;
  }

  auto result = newDynamicModuleByConfig(makeRemoteConfig(sha), "test_module", context_);
  EXPECT_THAT(result, HasStatusMessage(testing::HasSubstr("Cached remote module failed to load")));

  std::filesystem::remove(cached);
}

// In NACK mode a cache miss is rejected and a background fetch is kicked off.
TEST_F(NewDynamicModuleByConfigTest, RemoteNackOnCacheMiss) {
  const std::string sha = "deadbeef1234567890abcdef1234567890abcdef1234567890abcdef12345678";
  std::filesystem::remove(moduleTempPath(sha));

  auto config = makeRemoteConfig(sha);
  config.set_nack_on_cache_miss(true);
  // The cluster is not initialized in the mock, so the background fetch fails fast; the config is
  // still rejected as a cache miss.
  auto result = newDynamicModuleByConfig(config, "test_module", context_);
  EXPECT_THAT(result, HasStatusMessage(testing::HasSubstr("not cached")));
}

// A remote source with a context but no init manager is rejected.
TEST_F(NewDynamicModuleByConfigTest, RemoteNoCacheNoInitManager) {
  const std::string sha = "1111111111111111111111111111111111111111111111111111111111111111";
  std::filesystem::remove(moduleTempPath(sha));

  auto result = newDynamicModuleByConfig(makeRemoteConfig(sha), "test_module", context_);
  EXPECT_THAT(result, HasStatusMessage(
                          testing::HasSubstr("Remote module sources require an init manager")));
}

// A remote source with a context and init manager but no on_loaded callback is rejected.
TEST_F(NewDynamicModuleByConfigTest, RemoteNoOnLoadedCallbackRejected) {
  const std::string sha = "2222222222222222222222222222222222222222222222222222222222222222";
  std::filesystem::remove(moduleTempPath(sha));

  NiceMock<Init::MockManager> init_manager;
  auto result =
      newDynamicModuleByConfig(makeRemoteConfig(sha), "test_module", context_, init_manager,
                               /*on_loaded=*/nullptr);
  EXPECT_THAT(result, HasStatusMessage(testing::HasSubstr(
                          "Remote module sources require an on_loaded callback")));
}

// A remote source with a context, init manager, and on_loaded callback starts an asynchronous
// fetch and returns the async loading state (the callback is only invoked once the fetch resolves).
TEST_F(NewDynamicModuleByConfigTest, RemoteAsyncReturnsAsyncState) {
  const std::string sha = "3333333333333333333333333333333333333333333333333333333333333333";
  std::filesystem::remove(moduleTempPath(sha));

  NiceMock<Init::MockManager> init_manager;
  bool on_loaded_called = false;
  auto result =
      newDynamicModuleByConfig(makeRemoteConfig(sha), "test_module", context_, init_manager,
                               [&on_loaded_called](DynamicModulePtr) { on_loaded_called = true; });
  ASSERT_OK(result);
  EXPECT_EQ(result->loaded, nullptr);
  ASSERT_NE(result->async, nullptr);
  EXPECT_NE(result->async->remote_provider, nullptr);
  // The fetch has not been initialized, so the callback has not run yet.
  EXPECT_FALSE(on_loaded_called);
}

TEST_F(NewDynamicModuleByConfigTest, MemoryLimitIsApplied) {
  auto result = newDynamicModuleByConfig(
      memoryLimitConfig(testSharedObjectPath("program_memory_limit", "c"), "limited", 1 << 20),
      "test_module", context_);
  ASSERT_OK(result);
  EXPECT_EQ(1U << 20, enforcedMemoryLimit(*result->loaded));
  const std::optional<LoadedModule> loaded = findLoadedModule("limited");
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(1U << 20, loaded->memory_limit_bytes);
  EXPECT_EQ(0U, failureCounter(context_.scope(), MemoryLimitErrorStat, "test_module"));
}

// The test module holds 4096 bytes, so it rejects a lower limit.
TEST_F(NewDynamicModuleByConfigTest, RejectedMemoryLimitFailsTheLoad) {
  EXPECT_THAT(
      newDynamicModuleByConfig(
          memoryLimitConfig(testSharedObjectPath("program_memory_limit", "c"), "limited", 1024),
          "test_module", context_),
      HasStatus(absl::StatusCode::kInvalidArgument,
                "Failed to set the memory limit of 1024 bytes: the dynamic module does not "
                "support memory limits or rejected it"));
  EXPECT_EQ(1U, failureCounter(context_.scope(), MemoryLimitErrorStat, "test_module"));
  EXPECT_FALSE(findLoadedModule("limited").has_value());
}

TEST_F(NewDynamicModuleByConfigTest, MemoryLimitFailsTheLoadOfAModuleWithoutTheHook) {
  EXPECT_THAT(newDynamicModuleByConfig(
                  memoryLimitConfig(testSharedObjectPath("no_op", "c"), "no_hook", 1 << 20),
                  "test_module", context_),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        "Failed to set the memory limit of 1048576 bytes: the dynamic module does "
                        "not export envoy_dynamic_module_on_program_set_memory_limit, so it does "
                        "not support memory limits"));
  EXPECT_EQ(1U, failureCounter(context_.scope(), MemoryLimitErrorStat, "test_module"));
}

// The module enforces the strictest limit that its holders request, whatever the order of their
// loads, and a request that does not make it stricter does not call the hook.
TEST_F(NewDynamicModuleByConfigTest, StrictestRequestedMemoryLimitWins) {
  const std::string path = testSharedObjectPath("program_memory_limit", "c");
  for (const bool stricter_first : {true, false}) {
    SCOPED_TRACE(stricter_first);
    const uint64_t first_limit = stricter_first ? 1 << 20 : 2 << 20;
    const uint64_t second_limit = stricter_first ? 2 << 20 : 1 << 20;
    auto first =
        newDynamicModuleByConfig(memoryLimitConfig(path, "limited", first_limit), "test_module");
    ASSERT_OK(first);
    const uint64_t calls = memoryLimitCalls(*first->loaded);
    auto second =
        newDynamicModuleByConfig(memoryLimitConfig(path, "limited", second_limit), "test_module");
    ASSERT_OK(second);
    EXPECT_EQ(1U << 20, enforcedMemoryLimit(*first->loaded));
    EXPECT_EQ(stricter_first ? calls : calls + 1, memoryLimitCalls(*first->loaded));
    auto unlimited = newDynamicModuleByConfig(memoryLimitConfig(path, "limited", 0), "test_module");
    ASSERT_OK(unlimited);
    EXPECT_EQ(1U << 20, enforcedMemoryLimit(*first->loaded));
    const std::optional<LoadedModule> loaded = findLoadedModule("limited");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(3U, loaded->references);
    EXPECT_EQ(1U << 20, loaded->memory_limit_bytes);
  }
}

// Releasing the holder that requested the strictest limit raises the limit to the next strictest
// one, and releasing the last holder that requests a limit removes it, while a holder without a
// request keeps the module loaded.
TEST_F(NewDynamicModuleByConfigTest, ReleasedRequestsRaiseAndRemoveTheMemoryLimit) {
  const std::string path = testSharedObjectPath("program_memory_limit", "c");
  auto unlimited = newDynamicModuleByConfig(memoryLimitConfig(path, "limited", 0), "test_module");
  ASSERT_OK(unlimited);
  const uint64_t calls = memoryLimitCalls(*unlimited->loaded);
  // Envoy never set a limit on this module, so it has nothing to remove.
  {
    auto other = newDynamicModuleByConfig(memoryLimitConfig(path, "limited", 0), "test_module");
    ASSERT_OK(other);
  }
  EXPECT_EQ(calls, memoryLimitCalls(*unlimited->loaded));
  auto loose = newDynamicModuleByConfig(memoryLimitConfig(path, "limited", 2 << 20), "test_module");
  ASSERT_OK(loose);
  auto strict =
      newDynamicModuleByConfig(memoryLimitConfig(path, "limited", 1 << 20), "test_module");
  ASSERT_OK(strict);
  EXPECT_EQ(1U << 20, enforcedMemoryLimit(*unlimited->loaded));

  strict->loaded.reset();
  EXPECT_EQ(2U << 20, enforcedMemoryLimit(*unlimited->loaded));
  EXPECT_EQ(2U << 20, findLoadedModule("limited").value().memory_limit_bytes);
  loose->loaded.reset();
  EXPECT_EQ(0U, enforcedMemoryLimit(*unlimited->loaded));
  EXPECT_EQ(0U, findLoadedModule("limited").value().memory_limit_bytes);
  // One call for each request that made the limit stricter, one to raise it and one to remove it.
  EXPECT_EQ(calls + 4, memoryLimitCalls(*unlimited->loaded));
}

// A request that the module rejects fails its load and leaves the limit of the other holders.
TEST_F(NewDynamicModuleByConfigTest, RejectedStricterRequestKeepsTheMemoryLimit) {
  const std::string path = testSharedObjectPath("program_memory_limit", "c");
  auto held = newDynamicModuleByConfig(memoryLimitConfig(path, "limited", 1 << 20), "test_module");
  ASSERT_OK(held);
  EXPECT_THAT(
      newDynamicModuleByConfig(memoryLimitConfig(path, "limited", 1024), "test_module", context_),
      HasStatusCode(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(1U, failureCounter(context_.scope(), MemoryLimitErrorStat, "test_module"));
  EXPECT_EQ(1U << 20, enforcedMemoryLimit(*held->loaded));
  EXPECT_EQ(1U << 20, findLoadedModule("limited").value().memory_limit_bytes);
}

// The last holder of a module that stays loaded removes the limit that Envoy set, so that the next
// load starts without one.
TEST_F(NewDynamicModuleByConfigTest, ResidentModuleLosesTheMemoryLimitWithItsLastHolder) {
  // A copy of its own, since do_not_close keeps the module loaded for the rest of the process.
  const std::filesystem::path path =
      TestEnvironment::temporaryPath("program_memory_limit_resident.so");
  std::filesystem::remove(path);
  std::filesystem::copy_file(testSharedObjectPath("program_memory_limit", "c"), path);
  ProtoDynamicModuleConfig config = memoryLimitConfig(path.string(), "resident", 1 << 20);
  config.set_do_not_close(true);
  auto resident = newDynamicModuleByConfig(config, "test_module");
  ASSERT_OK(resident);
  resident->loaded.reset();

  config.clear_memory_limit_bytes();
  resident = newDynamicModuleByConfig(config, "test_module");
  ASSERT_OK(resident);
  EXPECT_EQ(0U, enforcedMemoryLimit(*resident->loaded));
  EXPECT_EQ(2U, memoryLimitCalls(*resident->loaded));
  EXPECT_EQ(0U, findLoadedModule("resident").value().memory_limit_bytes);
}

// A configuration that skipped validation cannot request a limit of 0, which removes a limit, or a
// limit above the bound of the field.
TEST_F(NewDynamicModuleByConfigTest, OutOfRangeMemoryLimitFailsTheLoad) {
  const std::string path = testSharedObjectPath("program_memory_limit", "c");
  ProtoDynamicModuleConfig config = memoryLimitConfig(path, "limited", 0);
  config.mutable_memory_limit_bytes()->set_value(0);
  EXPECT_THAT(newDynamicModuleByConfig(config, "test_module", context_),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        "Failed to set the memory limit of 0 bytes: it must be between 1 and "
                        "4611686018427387904 bytes"));
  config.mutable_memory_limit_bytes()->set_value(MaxMemoryLimitBytes + 1);
  EXPECT_THAT(newDynamicModuleByConfig(config, "test_module", context_),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        "Failed to set the memory limit of 4611686018427387905 bytes: it must be "
                        "between 1 and 4611686018427387904 bytes"));
  EXPECT_EQ(2U, failureCounter(context_.scope(), MemoryLimitErrorStat, "test_module"));
}

// A module that refuses to remove its limit when its last holder releases it keeps the limit, and
// the next load of the module, which stays loaded, sees it.
TEST_F(NewDynamicModuleByConfigTest, RefusedRemovalKeepsTheMemoryLimitOfAResidentModule) {
  // A copy of its own, since do_not_close keeps the module loaded for the rest of the process.
  const std::filesystem::path path =
      TestEnvironment::temporaryPath("program_memory_limit_refuses_removal.so");
  std::filesystem::remove(path);
  std::filesystem::copy_file(testSharedObjectPath("program_memory_limit", "c"), path);
  ProtoDynamicModuleConfig config = memoryLimitConfig(path.string(), "keeps_limit", 1 << 20);
  config.set_do_not_close(true);
  auto resident = newDynamicModuleByConfig(config, "test_module");
  ASSERT_OK(resident);
  const auto set_refuses_removal = resident->loaded->getFunctionPointer<void (*)(bool)>(
      "program_memory_limit_set_refuses_removal");
  ASSERT_OK(set_refuses_removal);
  (*set_refuses_removal)(true);
  EXPECT_LOG_CONTAINS(
      "warn", "Dynamic module keeps_limit refused to remove its memory limit of 1048576 bytes",
      resident->loaded.reset());

  config.clear_memory_limit_bytes();
  resident = newDynamicModuleByConfig(config, "test_module");
  ASSERT_OK(resident);
  EXPECT_EQ(1U << 20, findLoadedModule("keeps_limit").value().memory_limit_bytes);
  EXPECT_EQ(1U << 20, enforcedMemoryLimit(*resident->loaded));

  // A later request and its release remove the limit once the module accepts the removal.
  (*set_refuses_removal)(false);
  auto limited =
      newDynamicModuleByConfig(memoryLimitConfig(path.string(), "keeps_limit", 2 << 20), "test");
  ASSERT_OK(limited);
  limited->loaded.reset();
  EXPECT_EQ(0U, findLoadedModule("keeps_limit").value().memory_limit_bytes);
  EXPECT_EQ(0U, enforcedMemoryLimit(*resident->loaded));
}

TEST_F(NewDynamicModuleByConfigTest, StaticModuleMemoryLimit) {
  ProtoDynamicModuleConfig config;
  config.set_name("program_memory_limit_static");
  config.mutable_memory_limit_bytes()->set_value(1 << 20);
  auto result = newDynamicModuleByConfig(config, "test_module", context_);
  ASSERT_OK(result);

  config.mutable_memory_limit_bytes()->set_value(1024);
  EXPECT_THAT(newDynamicModuleByConfig(config, "test_module", context_),
              HasStatusCode(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(1U, failureCounter(context_.scope(), MemoryLimitErrorStat, "test_module"));
  std::optional<LoadedModule> loaded = findLoadedModule("program_memory_limit_static");
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(1U << 20, loaded->memory_limit_bytes);

  // A statically linked module stays loaded, and its last holder removes the limit.
  result->loaded.reset();
  config.clear_memory_limit_bytes();
  result = newDynamicModuleByConfig(config, "test_module", context_);
  ASSERT_OK(result);
  loaded = findLoadedModule("program_memory_limit_static");
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(0U, loaded->memory_limit_bytes);
}

TEST_F(NewDynamicModuleByConfigTest, RemoteCacheHitAppliesMemoryLimit) {
  const std::string module_path = testSharedObjectPath("no_op", "c");
  const std::string sha = sha256Hex(readModuleBytes(module_path));
  const auto cached = moduleTempPath(sha);
  std::filesystem::create_directories(cached.parent_path());
  std::filesystem::copy_file(module_path, cached,
                             std::filesystem::copy_options::overwrite_existing);
  std::filesystem::permissions(cached, std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::add);

  ProtoDynamicModuleConfig config = makeRemoteConfig(sha);
  config.mutable_memory_limit_bytes()->set_value(1 << 20);
  EXPECT_THAT(newDynamicModuleByConfig(config, "test_module", context_),
              HasStatusMessage(testing::HasSubstr(
                  "does not export envoy_dynamic_module_on_program_set_memory_limit")));
  EXPECT_EQ(1U, failureCounter(context_.scope(), MemoryLimitErrorStat, "test_module"));
  std::filesystem::remove(cached);
}

} // namespace

TEST(MemoryStatsReporter, ReportsTheMemoryOfEachModuleName) {
  const std::string path = testSharedObjectPath("program_memory_usage", "c");
  // The registry counts only the refusals after the first load, here 5.
  absl::StatusOr<DynamicModulePtr> module = newDynamicModule(path, false, false, "memory_module");
  ASSERT_OK(module);
  setMemoryUsage(**module, true, 1000, 8);
  absl::StatusOr<DynamicModulePtr> no_hook =
      newDynamicModule(testSharedObjectPath("no_op", "c"), false, false, "no_hook_module");
  ASSERT_OK(no_hook);

  Stats::IsolatedStoreImpl store;
  Stats::Scope& scope = *store.rootScope();
  testing::NiceMock<Event::MockDispatcher> dispatcher;
  auto* timer = new testing::NiceMock<Event::MockTimer>(&dispatcher);
  const std::chrono::milliseconds interval(5000);
  // Once when the reporter starts, and again after each of the six reports below.
  EXPECT_CALL(*timer, enableTimer(interval, testing::_)).Times(7);
  MemoryStatsReporter reporter(dispatcher, scope, interval);
  EXPECT_EQ(nullptr, TestUtility::findGauge(
                         store, "dynamic_modules.memory.reserved_bytes.module_name.memory_module"));

  timer->invokeCallback();
  Stats::GaugeSharedPtr gauge = TestUtility::findGauge(
      store, "dynamic_modules.memory.reserved_bytes.module_name.memory_module");
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(1000U, gauge->value());
  EXPECT_EQ("dynamic_modules.memory.reserved_bytes", gauge->tagExtractedName());
  EXPECT_THAT(gauge->tags(), testing::ElementsAre(Stats::Tag{"module_name", "memory_module"}));
  EXPECT_EQ(3U, memoryRefusedAllocations(scope, "memory_module"));
  // A module without the hook has no statistics.
  EXPECT_EQ(nullptr,
            TestUtility::findGauge(
                store, "dynamic_modules.memory.reserved_bytes.module_name.no_hook_module"));

  // A later report adds only the new refusals.
  setMemoryUsage(**module, true, 1500, 12);
  timer->invokeCallback();
  EXPECT_EQ(1500U, memoryReservedBytes(scope, "memory_module"));
  EXPECT_EQ(7U, memoryRefusedAllocations(scope, "memory_module"));

  // Another object whose name sanitizes the same adds its memory and refusals. A copy of the file
  // is another object with its own state, which counts its refusals after its load, here 5.
  const std::filesystem::path copy_path =
      TestEnvironment::temporaryPath("program_memory_usage_copy.so");
  std::filesystem::remove(copy_path);
  std::filesystem::copy_file(path, copy_path);
  absl::StatusOr<DynamicModulePtr> copy =
      newDynamicModule(copy_path, false, false, "memory_module.");
  ASSERT_OK(copy);
  setMemoryUsage(**copy, true, 500, 7);
  timer->invokeCallback();
  EXPECT_EQ(2000U, memoryReservedBytes(scope, "memory_module"));
  EXPECT_EQ(9U, memoryRefusedAllocations(scope, "memory_module"));

  // A module that stops reporting for a while does not count its refusals again.
  setMemoryUsage(**module, false, 0, 0);
  timer->invokeCallback();
  EXPECT_EQ(500U, memoryReservedBytes(scope, "memory_module"));
  EXPECT_EQ(9U, memoryRefusedAllocations(scope, "memory_module"));
  setMemoryUsage(**module, true, 1500, 13);
  timer->invokeCallback();
  EXPECT_EQ(2000U, memoryReservedBytes(scope, "memory_module"));
  EXPECT_EQ(10U, memoryRefusedAllocations(scope, "memory_module"));

  // The refusals that an object makes before its last holder releases it count in the next report,
  // and the gauge of a name whose objects are all unloaded goes back to 0.
  setMemoryUsage(**copy, true, 500, 9);
  module->reset();
  copy->reset();
  timer->invokeCallback();
  EXPECT_EQ(0U, gauge->value());
  EXPECT_EQ(12U, memoryRefusedAllocations(scope, "memory_module"));
  std::filesystem::remove(copy_path);
}

// A module that stays loaded after its last holder releases it keeps its refusals, so a later load
// counts only the refusals after it.
TEST(MemoryStatsReporter, ResidentModuleCountsOnlyNewRefusals) {
  // A copy of its own, since do_not_close keeps the module loaded for the rest of the process.
  const std::filesystem::path path =
      TestEnvironment::temporaryPath("program_memory_usage_resident.so");
  // A copy that an earlier process left behind is read-only, like the shared object that it copies.
  std::filesystem::remove(path);
  std::filesystem::copy_file(testSharedObjectPath("program_memory_usage", "c"), path);
  absl::StatusOr<DynamicModulePtr> module =
      newDynamicModule(path, /*do_not_close=*/true, false, "resident_module");
  ASSERT_OK(module);
  setMemoryUsage(**module, true, 100, 10);

  Stats::IsolatedStoreImpl store;
  Stats::Scope& scope = *store.rootScope();
  testing::NiceMock<Event::MockDispatcher> dispatcher;
  auto* timer = new testing::NiceMock<Event::MockTimer>(&dispatcher);
  MemoryStatsReporter reporter(dispatcher, scope, std::chrono::milliseconds(5000));
  timer->invokeCallback();
  EXPECT_EQ(5U, memoryRefusedAllocations(scope, "resident_module"));

  // The module stays loaded, so the next load reuses it with its refusals.
  module->reset();
  module = newDynamicModule(path, /*do_not_close=*/true, false, "resident_module");
  ASSERT_OK(module);
  timer->invokeCallback();
  EXPECT_EQ(5U, memoryRefusedAllocations(scope, "resident_module"));

  setMemoryUsage(**module, true, 100, 12);
  timer->invokeCallback();
  EXPECT_EQ(7U, memoryRefusedAllocations(scope, "resident_module"));
}

// A module that stops reporting before a later load reuses it gets its baseline from its first
// report after that load, so the refusals that it made earlier are not counted again.
TEST(MemoryStatsReporter, BaselineOfAModuleThatReportsNothingAtItsLoadIsItsFirstReport) {
  // A copy of its own, since do_not_close keeps the module loaded for the rest of the process.
  const std::filesystem::path path =
      TestEnvironment::temporaryPath("program_memory_usage_resident_untracked.so");
  // A copy that an earlier process left behind is read-only, like the shared object that it copies.
  std::filesystem::remove(path);
  std::filesystem::copy_file(testSharedObjectPath("program_memory_usage", "c"), path);
  absl::StatusOr<DynamicModulePtr> module =
      newDynamicModule(path, /*do_not_close=*/true, false, "untracked_module");
  ASSERT_OK(module);
  setMemoryUsage(**module, true, 100, 10);

  Stats::IsolatedStoreImpl store;
  Stats::Scope& scope = *store.rootScope();
  testing::NiceMock<Event::MockDispatcher> dispatcher;
  auto* timer = new testing::NiceMock<Event::MockTimer>(&dispatcher);
  MemoryStatsReporter reporter(dispatcher, scope, std::chrono::milliseconds(5000));
  timer->invokeCallback();
  EXPECT_EQ(5U, memoryRefusedAllocations(scope, "untracked_module"));

  // The module reports nothing when the next load reuses it.
  setMemoryUsage(**module, false, 100, 10);
  module->reset();
  module = newDynamicModule(path, /*do_not_close=*/true, false, "untracked_module");
  ASSERT_OK(module);
  setMemoryUsage(**module, true, 100, 12);
  timer->invokeCallback();
  EXPECT_EQ(5U, memoryRefusedAllocations(scope, "untracked_module"));

  setMemoryUsage(**module, true, 100, 14);
  timer->invokeCallback();
  EXPECT_EQ(7U, memoryRefusedAllocations(scope, "untracked_module"));
}

// The refusals that a server did not report do not reach the next server of the process.
TEST(MemoryStatsReporter, DestroyedReporterDropsTheRefusalsThatItDidNotReport) {
  absl::StatusOr<DynamicModulePtr> module = newDynamicModule(
      testSharedObjectPath("program_memory_usage", "c"), false, false, "dropped_module");
  ASSERT_OK(module);
  {
    Stats::IsolatedStoreImpl store;
    testing::NiceMock<Event::MockDispatcher> dispatcher;
    new testing::NiceMock<Event::MockTimer>(&dispatcher);
    MemoryStatsReporter reporter(dispatcher, *store.rootScope(), std::chrono::milliseconds(5000));
    setMemoryUsage(**module, true, 100, 8);
    module->reset();
  }

  Stats::IsolatedStoreImpl store;
  Stats::Scope& scope = *store.rootScope();
  testing::NiceMock<Event::MockDispatcher> dispatcher;
  auto* timer = new testing::NiceMock<Event::MockTimer>(&dispatcher);
  MemoryStatsReporter reporter(dispatcher, scope, std::chrono::milliseconds(5000));
  timer->invokeCallback();
  EXPECT_EQ(0U, memoryRefusedAllocations(scope, "dropped_module"));
}

// Reports on the main thread while holders refuse allocations and release the module on other
// threads count every refusal exactly once.
TEST(MemoryStatsReporter, ReportsWhileHoldersReleaseOnOtherThreads) {
  const std::string path = testSharedObjectPath("program_memory_usage", "c");
  constexpr uint64_t holders = 8;
  constexpr uint64_t refusals_per_holder = 10;
  std::vector<DynamicModulePtr> modules;
  for (uint64_t i = 0; i < holders; ++i) {
    absl::StatusOr<DynamicModulePtr> module =
        newDynamicModule(path, false, false, "concurrent_module");
    ASSERT_OK(module);
    modules.push_back(std::move(*module));
  }
  const auto add_refused_allocations =
      modules[0]->getFunctionPointer<void (*)(uint64_t)>("add_refused_allocations");
  ASSERT_OK(add_refused_allocations);

  Stats::IsolatedStoreImpl store;
  Stats::Scope& scope = *store.rootScope();
  testing::NiceMock<Event::MockDispatcher> dispatcher;
  auto* timer = new testing::NiceMock<Event::MockTimer>(&dispatcher);
  MemoryStatsReporter reporter(dispatcher, scope, std::chrono::milliseconds(5000));

  std::vector<Thread::ThreadPtr> threads;
  for (size_t i = 0; i < modules.size(); ++i) {
    threads.push_back(
        Thread::threadFactoryForTest().createThread([&modules, &add_refused_allocations, i] {
          (*add_refused_allocations)(refusals_per_holder);
          modules[i].reset();
        }));
  }
  for (int report = 0; report < 100; ++report) {
    timer->invokeCallback();
  }
  for (Thread::ThreadPtr& thread : threads) {
    thread->join();
  }
  timer->invokeCallback();
  EXPECT_FALSE(findLoadedModule("concurrent_module").has_value());
  EXPECT_EQ(holders * refusals_per_holder, memoryRefusedAllocations(scope, "concurrent_module"));
}

// A load without a server factory context starts the reporter from the server context of the
// process, as the loads of a resource monitor do.
TEST(MemoryStatsReporter, LoadWithoutContextStartsFromTheServerContextOfTheProcess) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ScopedThreadLocalServerContextSetter server_context_setter(context);
  auto* timer = new testing::NiceMock<Event::MockTimer>(&context.dispatcher_);
  EXPECT_CALL(*timer, enableTimer(std::chrono::milliseconds(5000), testing::_));
  ProtoDynamicModuleConfig config;
  config.mutable_module()->mutable_local()->set_filename(testSharedObjectPath("no_op", "c"));
  ASSERT_OK(newDynamicModuleByConfig(config, "resource_monitor"));
}

// A load can start the reporter before the server creates its stats configuration.
TEST(MemoryStatsReporter, StartsOncePerServer) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  EXPECT_CALL(context, statsConfig()).Times(0);
  auto* timer = new testing::NiceMock<Event::MockTimer>(&context.dispatcher_);
  // Without a stats_flush_interval, the bootstrap configuration flushes every 5 seconds.
  EXPECT_CALL(*timer, enableTimer(std::chrono::milliseconds(5000), testing::_));
  MemoryStatsReporter::startIfNeeded(context);
  EXPECT_CALL(context.dispatcher_, createTimer_(testing::_)).Times(0);
  MemoryStatsReporter::startIfNeeded(context);
  // A load without a factory context starts nothing.
  MemoryStatsReporter::startIfNeeded(std::nullopt);
}

namespace {

// A server whose first module load started the memory statistics, which registered the
// /dynamic_modules handler. The server keeps its reporter, whose destructor counts the pending
// refusals, until this is destroyed.
class LoadedModulesAdminServer {
public:
  LoadedModulesAdminServer() {
    EXPECT_CALL(context_.admin_, addHandler(std::string(LoadedModulesAdminPath), testing::_,
                                            testing::_, false, false, testing::_))
        .WillOnce(testing::DoAll(testing::SaveArg<2>(&handler_), testing::Return(true)));
    MemoryStatsReporter::startIfNeeded(context_);
  }

  // Returns the response body of a /dynamic_modules request.
  std::string response() {
    EXPECT_TRUE(handler_);
    if (!handler_) {
      return "";
    }
    Http::TestResponseHeaderMapImpl response_headers;
    Buffer::OwnedImpl response;
    testing::NiceMock<Server::MockAdminStream> admin_stream;
    EXPECT_EQ(Http::Code::OK, handler_(response_headers, response, admin_stream));
    EXPECT_EQ(Http::Headers::get().ContentTypeValues.Json, response_headers.getContentTypeValue());
    return response.toString();
  }

private:
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Server::Admin::HandlerCb handler_;
};

// Returns the JSON entry of a module that does not report its memory.
std::string loadedModuleEntry(absl::string_view name, absl::string_view path, bool is_static,
                              uint32_t references, absl::string_view abi_version, bool do_not_close,
                              bool load_globally) {
  return absl::StrCat(
      R"({"name":")", name, R"(","path":")", path, R"(","static":)", is_static ? "true" : "false",
      R"(,"references":)", references, R"(,"abi_version":")", abi_version, R"(","do_not_close":)",
      do_not_close ? "true" : "false", R"(,"load_globally":)", load_globally ? "true" : "false");
}

} // namespace

TEST(LoadedModulesAdmin, RegistersOncePerServer) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  EXPECT_CALL(context.admin_, addHandler("/dynamic_modules", "list the loaded dynamic modules",
                                         testing::_, false, false, testing::_))
      .WillOnce(testing::Return(true));
  MemoryStatsReporter::startIfNeeded(context);
  MemoryStatsReporter::startIfNeeded(context);
}

// A server without an admin interface still starts the memory statistics.
TEST(LoadedModulesAdmin, ServerWithoutAdminInterface) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context, admin()).WillByDefault(testing::Return(OptRef<Server::Admin>{}));
  EXPECT_CALL(context.admin_,
              addHandler(testing::_, testing::_, testing::_, testing::_, testing::_, testing::_))
      .Times(0);
  auto* timer = new testing::NiceMock<Event::MockTimer>(&context.dispatcher_);
  EXPECT_CALL(*timer, enableTimer(std::chrono::milliseconds(5000), testing::_));
  MemoryStatsReporter::startIfNeeded(context);
}

// A load that fails still registers the endpoint, so that a 404 means that no configuration reached
// the loader.
TEST(LoadedModulesAdmin, FailedLoadRegistersTheEndpoint) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  EXPECT_CALL(context.admin_,
              addHandler("/dynamic_modules", testing::_, testing::_, false, false, testing::_))
      .WillOnce(testing::Return(true));
  new testing::NiceMock<Event::MockTimer>(&context.dispatcher_);
  ProtoDynamicModuleConfig config;
  config.mutable_module()->mutable_local()->set_filename(
      TestEnvironment::temporaryPath("no_such_module.so"));
  EXPECT_FALSE(newDynamicModuleByConfig(config, "test_module", context).ok());
}

// An extension that is not a dynamic module can take the path first, and the memory statistics
// still start.
TEST(LoadedModulesAdmin, PathTakenByAnotherHandler) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  EXPECT_CALL(context.admin_,
              addHandler("/dynamic_modules", testing::_, testing::_, false, false, testing::_))
      .WillOnce(testing::Return(false));
  auto* timer = new testing::NiceMock<Event::MockTimer>(&context.dispatcher_);
  EXPECT_CALL(*timer, enableTimer(std::chrono::milliseconds(5000), testing::_));
  EXPECT_LOG_CONTAINS("warn",
                      "Did not register the /dynamic_modules admin endpoint, since its path is "
                      "taken.",
                      MemoryStatsReporter::startIfNeeded(context));
}

TEST(LoadedModulesAdmin, ListsStaticAndSharedModules) {
  absl::StatusOr<DynamicModulePtr> static_module = newStaticModule("program_memory_usage_static");
  ASSERT_OK(static_module);
  absl::StatusOr<DynamicModulePtr> static_module_again =
      newStaticModule("program_memory_usage_static");
  ASSERT_OK(static_module_again);
  // A copy of its own, since another test keeps the shared no_op module loaded with do_not_close,
  // and a resident module keeps the open flags of its first load.
  const std::string no_hook_path = TestEnvironment::temporaryPath("listed_no_op.so");
  // A copy that an earlier process left behind is read-only, like the shared object that it copies.
  std::filesystem::remove(no_hook_path);
  std::filesystem::copy_file(testSharedObjectPath("no_op", "c"), no_hook_path);
  absl::StatusOr<DynamicModulePtr> no_hook =
      newDynamicModule(no_hook_path, /*do_not_close=*/false, /*load_globally=*/false, "listed_a");
  ASSERT_OK(no_hook);
  const std::string limited_path = testSharedObjectPath("program_memory_limit", "c");
  auto limited =
      newDynamicModuleByConfig(memoryLimitConfig(limited_path, "listed_b", 1 << 20), "test_module");
  ASSERT_OK(limited);
  const std::string global_path = testSharedObjectPath("program_global", "c");
  absl::StatusOr<DynamicModulePtr> global =
      newDynamicModule(global_path, /*do_not_close=*/false, /*load_globally=*/true, "listed_c");
  ASSERT_OK(global);

  const std::string body = LoadedModulesAdminServer().response();
  EXPECT_THAT(body, testing::StartsWith(R"({"modules":[)"));
  EXPECT_THAT(body, testing::HasSubstr(absl::StrCat(
                        loadedModuleEntry("program_memory_usage_static", "", true, 2,
                                          ENVOY_DYNAMIC_MODULES_ABI_VERSION, false, false),
                        R"(,"memory":{"reserved_bytes":1234,"refused_allocations":5,)",
                        R"("limit_bytes":0}})")));
  // A module without the memory usage hook has no memory.
  EXPECT_THAT(body, testing::HasSubstr(absl::StrCat(
                        loadedModuleEntry("listed_a", no_hook_path, false, 1,
                                          ENVOY_DYNAMIC_MODULES_ABI_VERSION, false, false),
                        "}")));
  EXPECT_THAT(body, testing::HasSubstr(absl::StrCat(
                        loadedModuleEntry("listed_b", limited_path, false, 1,
                                          ENVOY_DYNAMIC_MODULES_ABI_VERSION, false, false),
                        R"(,"memory":{"reserved_bytes":4096,"refused_allocations":0,)",
                        R"("limit_bytes":1048576}})")));
  EXPECT_THAT(body, testing::HasSubstr(absl::StrCat(
                        loadedModuleEntry("listed_c", global_path, false, 1,
                                          ENVOY_DYNAMIC_MODULES_ABI_VERSION, false, true),
                        "}")));

  // The entries are sorted by name.
  absl::StatusOr<Json::ObjectSharedPtr> json = Json::Factory::loadFromString(body);
  ASSERT_OK(json);
  absl::StatusOr<std::vector<Json::ObjectSharedPtr>> entries = (*json)->getObjectArray("modules");
  ASSERT_OK(entries);
  std::vector<std::string> names;
  for (const Json::ObjectSharedPtr& entry : *entries) {
    absl::StatusOr<std::string> name = entry->getString("name");
    ASSERT_OK(name);
    names.push_back(*name);
  }
  EXPECT_TRUE(std::is_sorted(names.begin(), names.end()));
  EXPECT_THAT(names, testing::IsSupersetOf(
                         {"listed_a", "listed_b", "listed_c", "program_memory_usage_static"}));
}

// A module that stays loaded after its last holder releases it keeps the ABI version and the open
// flags of the load that opened it, although a later load reuses it without its program init.
TEST(LoadedModulesAdmin, ResidentModuleKeepsTheValuesOfItsFirstOpen) {
  // Every run loads a copy of its own, since do_not_close keeps the module loaded for the rest of
  // the process.
  static int runs = 0;
  const std::filesystem::path path =
      TestEnvironment::temporaryPath(absl::StrCat("abi_version_mismatch_resident_", ++runs, ".so"));
  std::filesystem::remove(path);
  std::filesystem::copy_file(testSharedObjectPath("abi_version_mismatch", "c"), path);
  absl::StatusOr<DynamicModulePtr> module;
  EXPECT_LOG_CONTAINS("warn", "invalid-version-hash is deprecated", {
    module = newDynamicModule(path, /*do_not_close=*/true, /*load_globally=*/false, "resident_abi");
  });
  ASSERT_OK(module);
  module->reset();
  EXPECT_FALSE(findLoadedModule("resident_abi").has_value());

  EXPECT_LOG_NOT_CONTAINS("warn", "invalid-version-hash is deprecated", {
    module = newDynamicModule(path, /*do_not_close=*/false, /*load_globally=*/true, "resident_abi");
  });
  ASSERT_OK(module);
  EXPECT_THAT(
      LoadedModulesAdminServer().response(),
      testing::HasSubstr(absl::StrCat(loadedModuleEntry("resident_abi", path.string(), false, 1,
                                                        "invalid-version-hash", true, false),
                                      "}")));
}

// Listing the modules reads their memory without counting their refusals, which the memory
// statistics count.
TEST(LoadedModulesAdmin, ListingLeavesRefusalsToTheMemoryStatistics) {
  absl::StatusOr<DynamicModulePtr> module = newDynamicModule(
      testSharedObjectPath("program_memory_usage", "c"), false, false, "listed_refusals");
  ASSERT_OK(module);
  setMemoryUsage(**module, true, 1000, 8);

  Stats::IsolatedStoreImpl store;
  testing::NiceMock<Event::MockDispatcher> dispatcher;
  auto* timer = new testing::NiceMock<Event::MockTimer>(&dispatcher);
  MemoryStatsReporter reporter(dispatcher, *store.rootScope(), std::chrono::milliseconds(5000));
  LoadedModulesAdminServer server;
  EXPECT_THAT(server.response(),
              testing::HasSubstr(R"("memory":{"reserved_bytes":1000,"refused_allocations":8,)"));
  timer->invokeCallback();
  // The registry counts only the refusals after the load, here 3.
  EXPECT_EQ(3U, memoryRefusedAllocations(*store.rootScope(), "listed_refusals"));
}

// A module that reports no memory lists the limit that Envoy applied to it, including one that it
// refused to remove when its last holder released it, which its next registration keeps.
TEST(LoadedModulesAdmin, ListsTheLimitOfAModuleWithoutMemoryUsage) {
  static const int fake_object = 0;
  const void* handle = &fake_object;
  FakeMemoryLimitHook& hook = fake_memory_limit_hook;
  hook = FakeMemoryLimitHook{};
  registerLoadedModule(handle, "", {"listed_limit_only", "", "v-test", false, false}, nullptr);
  ASSERT_TRUE(requestLoadedModuleMemoryLimit(handle, "", fakeSetMemoryLimit, 1 << 20));
  const std::string entry =
      absl::StrCat(loadedModuleEntry("listed_limit_only", "", false, 1, "v-test", false, false),
                   R"(,"memory":{"limit_bytes":1048576}})");
  EXPECT_THAT(LoadedModulesAdminServer().response(), testing::HasSubstr(entry));

  hook.refuses_to_loosen = true;
  EXPECT_LOG_CONTAINS("warn",
                      "Dynamic module listed_limit_only refused to remove its memory limit of "
                      "1048576 bytes",
                      releaseLoadedModuleMemoryLimit(handle, "", 1 << 20));
  unregisterLoadedModule(handle, "");
  registerLoadedModule(handle, "", {"listed_limit_only", "", "v-test", false, false}, nullptr);
  EXPECT_THAT(LoadedModulesAdminServer().response(), testing::HasSubstr(entry));
  unregisterLoadedModule(handle, "");
  forgetRetainedMemoryLimit(handle);
}

// A statically linked module and a shared object loaded under its name share the statistics of the
// name.
TEST(MemoryStatsReporter, ReportsTheMemoryLimitOfEachModuleName) {
  constexpr char name[] = "program_memory_limit_static";
  constexpr char gauge_name[] =
      "dynamic_modules.memory.limit_bytes.module_name.program_memory_limit_static";
  ProtoDynamicModuleConfig static_config;
  static_config.set_name(name);
  static_config.mutable_memory_limit_bytes()->set_value(1 << 20);
  auto static_module = newDynamicModuleByConfig(static_config, "test_module");
  ASSERT_OK(static_module);

  Stats::IsolatedStoreImpl store;
  testing::NiceMock<Event::MockDispatcher> dispatcher;
  auto* timer = new testing::NiceMock<Event::MockTimer>(&dispatcher);
  MemoryStatsReporter reporter(dispatcher, *store.rootScope(), std::chrono::milliseconds(5000));
  timer->invokeCallback();
  Stats::GaugeSharedPtr gauge = TestUtility::findGauge(store, gauge_name);
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(1U << 20, gauge->value());
  EXPECT_EQ("dynamic_modules.memory.limit_bytes", gauge->tagExtractedName());
  EXPECT_THAT(gauge->tags(), testing::ElementsAre(Stats::Tag{"module_name", name}));

  // The name has no limit while one of its objects has none.
  const std::string path = testSharedObjectPath("program_memory_limit", "c");
  auto shared_object = newDynamicModuleByConfig(memoryLimitConfig(path, name, 0), "test_module");
  ASSERT_OK(shared_object);
  timer->invokeCallback();
  EXPECT_EQ(0U, gauge->value());
  auto limited = newDynamicModuleByConfig(memoryLimitConfig(path, name, 2 << 20), "test_module");
  ASSERT_OK(limited);
  timer->invokeCallback();
  EXPECT_EQ(3U << 20, gauge->value());

  // The gauge of a name whose objects are all unloaded goes back to 0.
  static_module->loaded.reset();
  shared_object->loaded.reset();
  limited->loaded.reset();
  timer->invokeCallback();
  EXPECT_EQ(0U, gauge->value());
}

// A module that reports no memory still reports the limit that Envoy applied to it.
TEST(MemoryStatsReporter, ReportsTheLimitOfAModuleWithoutMemoryUsage) {
  static const int fake_object = 0;
  const void* handle = &fake_object;
  fake_memory_limit_hook = FakeMemoryLimitHook{};
  registerLoadedModule(handle, "", {"fake_limit_only", "", "", false, false}, nullptr);
  ASSERT_TRUE(requestLoadedModuleMemoryLimit(handle, "", fakeSetMemoryLimit, 1 << 20));

  Stats::IsolatedStoreImpl store;
  testing::NiceMock<Event::MockDispatcher> dispatcher;
  auto* timer = new testing::NiceMock<Event::MockTimer>(&dispatcher);
  MemoryStatsReporter reporter(dispatcher, *store.rootScope(), std::chrono::milliseconds(5000));
  timer->invokeCallback();
  Stats::GaugeSharedPtr gauge = TestUtility::findGauge(
      store, "dynamic_modules.memory.limit_bytes.module_name.fake_limit_only");
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(1U << 20, gauge->value());
  EXPECT_EQ(nullptr,
            TestUtility::findGauge(
                store, "dynamic_modules.memory.reserved_bytes.module_name.fake_limit_only"));

  releaseLoadedModuleMemoryLimit(handle, "", 1 << 20);
  unregisterLoadedModule(handle, "");
  timer->invokeCallback();
  EXPECT_EQ(0U, gauge->value());
}

TEST(MemoryStatsReporter, CombinedMemoryLimitsSaturate) {
  constexpr uint64_t max = std::numeric_limits<uint64_t>::max();
  EXPECT_EQ(3U, combineMemoryLimits(1, 2));
  EXPECT_EQ(0U, combineMemoryLimits(0, 2));
  EXPECT_EQ(0U, combineMemoryLimits(2, 0));
  EXPECT_EQ(max, combineMemoryLimits(max - 1, 2));
  EXPECT_EQ(max, combineMemoryLimits(max, max));
}

TEST(DynamicModuleStats, IncrementConfigLoadFailure) {
  Stats::IsolatedStoreImpl store;
  Stats::Scope& scope = *store.rootScope();
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context, scope()).WillByDefault(testing::ReturnRef(scope));

  // Repeated failures with the same config_name accumulate on one series.
  incrementLoadFailure(context, "my-filter", ModuleLoadErrorStat);
  incrementLoadFailure(context, "my-filter", ModuleLoadErrorStat);
  EXPECT_EQ(2U, failureCounter(scope, ModuleLoadErrorStat, "my-filter"));

  // Distinct leaves and distinct config_names are independent series.
  EXPECT_EQ(0U, failureCounter(scope, RemoteFetchErrorStat, "my-filter"));
  EXPECT_EQ(0U, failureCounter(scope, ModuleLoadErrorStat, "other"));

  // An empty config_name falls back to "default".
  incrementLoadFailure(context, "", RemoteFetchErrorStat);
  EXPECT_EQ(1U, failureCounter(scope, RemoteFetchErrorStat, "default"));

  // An absent context is a no-op (the context-less caller path).
  incrementLoadFailure(std::nullopt, "my-filter", ModuleLoadErrorStat);
  EXPECT_EQ(2U, failureCounter(scope, ModuleLoadErrorStat, "my-filter"));
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy

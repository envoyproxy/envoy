load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library", "cc_test")
load("//bazel:envoy_build_system.bzl", "envoy_benchmark_test", "envoy_cc_test", "envoy_package")

licenses(["notice"])  # Apache 2

envoy_package()

# Mock implementations for plugin handle interfaces.
# Used for testing.
cc_library(
    name = "sdk_mocks",
    testonly = 1,
    hdrs = ["sdk_mocks.h"],
    visibility = ["//visibility:public"],
    deps = [
        "//source/extensions/dynamic_modules/sdk/cpp:sdk",
        "@googletest//:gtest",
    ],
)

cc_test(
    name = "sdk_mocks_test",
    srcs = ["sdk_mocks_test.cc"],
    tags = [
        "no_san",
        "nocoverage",
    ],
    deps = [
        ":sdk_mocks",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "sdk_fake_test",
    srcs = ["sdk_fake_test.cc"],
    tags = [
        "no_san",
        "nocoverage",
    ],
    deps = [
        "//source/extensions/dynamic_modules/sdk/cpp:sdk_fake",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "sdk_utility_test",
    srcs = ["sdk_utility_test.cc"],
    tags = [
        "no_san",
        "nocoverage",
    ],
    deps = [
        "//source/extensions/dynamic_modules/sdk/cpp:sdk",
        "@googletest//:gtest_main",
    ],
)

envoy_cc_test(
    name = "sdk_utility_envoy_test",
    srcs = ["sdk_utility_envoy_test.cc"],
    tags = [
        "no_san",
        "nocoverage",
    ],
    deps = [
        "//source/common/http:header_utility_lib",
        "//source/extensions/dynamic_modules/sdk/cpp:sdk",
    ],
)

cc_test(
    name = "memory_tracking_test",
    srcs = ["memory_tracking_test.cc"],
    linkstatic = True,
    tags = [
        "no_san",
        "nocoverage",
    ],
    deps = [
        "//source/extensions/dynamic_modules/sdk/cpp:memory_tracking_with_test_hooks",
        "//source/extensions/dynamic_modules/sdk/cpp:sdk_internal_common",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "memory_tracking_first_allocation_test",
    srcs = ["memory_tracking_first_allocation_test.cc"],
    linkstatic = True,
    tags = [
        "no_san",
        "nocoverage",
    ],
    deps = [
        "//source/extensions/dynamic_modules/abi",
        "//source/extensions/dynamic_modules/sdk/cpp:memory_tracking",
    ],
)

cc_binary(
    name = "libmemory_tracking_interposed.so",
    testonly = True,
    linkshared = True,
    deps = ["//source/extensions/dynamic_modules/sdk/cpp:memory_tracking_without_symbolic"],
)

# A module that links the memory tracking library and frees objects through virtual functions, for
# the test whose host exports the same template instantiations.
cc_binary(
    name = "libmemory_tracking_churn.so",
    testonly = True,
    srcs = ["memory_tracking_churn.cc"],
    linkshared = True,
    deps = ["//source/extensions/dynamic_modules/sdk/cpp:memory_tracking"],
)

# A module linked as the memory tracking library asks, which tracks its memory even though the test
# exports its own operator new.
cc_binary(
    name = "libmemory_tracking_symbolic.so",
    testonly = True,
    linkshared = True,
    deps = ["//source/extensions/dynamic_modules/sdk/cpp:memory_tracking"],
)

# A module linked with -Wl,-Bsymbolic-functions in place of -Wl,-Bsymbolic, which binds its
# functions inside it but not its vtables.
cc_binary(
    name = "libmemory_tracking_symbolic_functions.so",
    testonly = True,
    linkopts = ["-Wl,-Bsymbolic-functions"],
    linkshared = True,
    deps = ["//source/extensions/dynamic_modules/sdk/cpp:memory_tracking_without_symbolic"],
)

# A module linked without -Wl,-z,nodelete, which the library keeps loaded itself.
cc_binary(
    name = "libmemory_tracking_without_nodelete.so",
    testonly = True,
    linkshared = True,
    deps = ["//source/extensions/dynamic_modules/sdk/cpp:memory_tracking_without_nodelete"],
)

# A module that reaches std::get_new_handler in the test instead of in itself, as a module reaches
# a shared C++ standard library. The toolchain links the C++ standard library statically into every
# module, so the module wraps the function and the test exports the wrapper.
cc_binary(
    name = "libmemory_tracking_shared_runtime.so",
    testonly = True,
    linkopts = ["-Wl,--wrap=_ZSt15get_new_handlerv"],
    linkshared = True,
    deps = ["//source/extensions/dynamic_modules/sdk/cpp:memory_tracking"],
)

cc_test(
    name = "memory_tracking_interposed_test",
    srcs = ["memory_tracking_interposed_test.cc"],
    data = [
        ":libmemory_tracking_churn.so",
        ":libmemory_tracking_hidden_marker.so",
        ":libmemory_tracking_interposed.so",
        ":libmemory_tracking_shared_runtime.so",
        ":libmemory_tracking_symbolic.so",
        ":libmemory_tracking_symbolic_functions.so",
        ":libmemory_tracking_without_nodelete.so",
    ],
    env = {
        "MEMORY_TRACKING_CHURN_MODULE": "$(rootpath :libmemory_tracking_churn.so)",
        "MEMORY_TRACKING_HIDDEN_MARKER_MODULE": "$(rootpath :libmemory_tracking_hidden_marker.so)",
        "MEMORY_TRACKING_INTERPOSED_MODULE": "$(rootpath :libmemory_tracking_interposed.so)",
        "MEMORY_TRACKING_SHARED_RUNTIME_MODULE": "$(rootpath :libmemory_tracking_shared_runtime.so)",
        "MEMORY_TRACKING_SYMBOLIC_FUNCTIONS_MODULE": "$(rootpath :libmemory_tracking_symbolic_functions.so)",
        "MEMORY_TRACKING_SYMBOLIC_MODULE": "$(rootpath :libmemory_tracking_symbolic.so)",
        "MEMORY_TRACKING_WITHOUT_NODELETE_MODULE": "$(rootpath :libmemory_tracking_without_nodelete.so)",
    },
    # Exports the log callback, the operator new and the std::get_new_handler wrapper of the test,
    # which the interposed and shared runtime modules reach in place of their own.
    linkopts = [
        "-rdynamic",
        "-ldl",
    ],
    linkstatic = True,
    tags = [
        "no_san",
        "nocoverage",
    ],
    deps = [
        "//source/extensions/dynamic_modules/abi",
        "@googletest//:gtest_main",
    ],
)

# A module that links the memory tracking library, for the test that loads it globally. It is its
# own object, since loading a module globally also makes every later load of it global, and its
# soname keeps its bytes apart from the module that the test loads locally, so that an executor
# that hardlinks identical files never makes the two one object.
cc_binary(
    name = "libmemory_tracking_global.so",
    testonly = True,
    linkopts = ["-Wl,-soname,libmemory_tracking_global.so"],
    linkshared = True,
    deps = ["//source/extensions/dynamic_modules/sdk/cpp:memory_tracking"],
)

# An object that exports the memory limit hook and no operator new, as a module of another SDK
# does, for the test that loads it globally before the memory tracking module.
cc_binary(
    name = "libmemory_tracking_hook_only.so",
    testonly = True,
    srcs = ["memory_tracking_hook_only.c"],
    linkshared = True,
)

# An object that exports operator new and delete and does not link the memory tracking library, as
# a C++ module of another SDK does, for the test that loads it globally before the memory tracking
# module.
cc_binary(
    name = "libmemory_tracking_all_operators.so",
    testonly = True,
    srcs = ["memory_tracking_all_operators.cc"],
    linkshared = True,
)

# A module that links the memory tracking library and whose version script exports its hooks and
# operators and hides the library's marker, for the test that it tracks nothing.
cc_binary(
    name = "libmemory_tracking_hidden_marker.so",
    testonly = True,
    additional_linker_inputs = ["memory_tracking_hidden_marker.map"],
    linkopts = [
        "-Wl,-soname,libmemory_tracking_hidden_marker.so",
        "-Wl,--version-script=$(location memory_tracking_hidden_marker.map)",
    ],
    linkshared = True,
    deps = ["//source/extensions/dynamic_modules/sdk/cpp:memory_tracking"],
)

# A second module that links the memory tracking library, for the test that loads it globally after
# the first, with its own soname so that its bytes differ from the first's.
cc_binary(
    name = "libmemory_tracking_second_global.so",
    testonly = True,
    linkopts = ["-Wl,-soname,libmemory_tracking_second_global.so"],
    linkshared = True,
    deps = ["//source/extensions/dynamic_modules/sdk/cpp:memory_tracking"],
)

# An object that exports operator new and operator new[] and no other form, as a module linked with
# a static libstdc++ exports only the forms it uses, for the test that loads it globally before the
# memory tracking module.
cc_binary(
    name = "libmemory_tracking_new_only.so",
    testonly = True,
    srcs = ["memory_tracking_new_only.cc"],
    linkshared = True,
)

cc_test(
    name = "memory_tracking_global_test",
    srcs = ["memory_tracking_global_test.cc"],
    data = [
        ":libmemory_tracking_all_operators.so",
        ":libmemory_tracking_global.so",
        ":libmemory_tracking_hook_only.so",
        ":libmemory_tracking_new_only.so",
        ":libmemory_tracking_second_global.so",
        ":libmemory_tracking_symbolic.so",
    ],
    env = {
        "MEMORY_TRACKING_ALL_OPERATORS_MODULE": "$(rootpath :libmemory_tracking_all_operators.so)",
        "MEMORY_TRACKING_GLOBAL_MODULE": "$(rootpath :libmemory_tracking_global.so)",
        "MEMORY_TRACKING_HOOK_ONLY_MODULE": "$(rootpath :libmemory_tracking_hook_only.so)",
        "MEMORY_TRACKING_NEW_ONLY_MODULE": "$(rootpath :libmemory_tracking_new_only.so)",
        "MEMORY_TRACKING_SECOND_GLOBAL_MODULE": "$(rootpath :libmemory_tracking_second_global.so)",
        "MEMORY_TRACKING_LOCAL_MODULE": "$(rootpath :libmemory_tracking_symbolic.so)",
    },
    # Exports the log callback alone, as Envoy exports its callbacks and not its operator new.
    linkopts = [
        "-Wl,--export-dynamic-symbol=envoy_dynamic_module_callback_log_v2",
        "-ldl",
    ],
    linkstatic = True,
    tags = [
        "no_san",
        "nocoverage",
    ],
    deps = [
        "//source/extensions/dynamic_modules/abi",
        "@googletest//:gtest_main",
    ],
)

# Measures what the memory tracking library adds to an allocation. It is a plain binary since the
# library replaces operator new, which the allocator of Envoy's test binaries also defines.
cc_binary(
    name = "memory_tracking_speed_test",
    testonly = True,
    srcs = ["memory_tracking_speed_test.cc"],
    linkstatic = True,
    deps = [
        "//source/extensions/dynamic_modules/abi",
        "//source/extensions/dynamic_modules/sdk/cpp:memory_tracking",
        "@benchmark",
    ],
)

envoy_benchmark_test(
    name = "memory_tracking_speed_test_benchmark_test",
    benchmark_binary = "memory_tracking_speed_test",
)

cc_test(
    name = "sdk_barrier_test",
    srcs = ["sdk_barrier_test.cc"],
    tags = [
        "no_san",
        "nocoverage",
    ],
    deps = [
        "//source/extensions/dynamic_modules/sdk/cpp:sdk_internal_common",
        "@googletest//:gtest_main",
    ],
)

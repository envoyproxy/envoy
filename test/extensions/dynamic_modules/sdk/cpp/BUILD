load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library", "cc_test")
load("//bazel:envoy_build_system.bzl", "envoy_cc_test", "envoy_package")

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
    deps = ["//source/extensions/dynamic_modules/sdk/cpp:memory_tracking_without_symbolic_functions"],
)

cc_test(
    name = "memory_tracking_interposed_test",
    srcs = ["memory_tracking_interposed_test.cc"],
    data = [":libmemory_tracking_interposed.so"],
    env = {"MEMORY_TRACKING_INTERPOSED_MODULE": "$(rootpath :libmemory_tracking_interposed.so)"},
    # Exports the operator new of the test, which the module then reaches.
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

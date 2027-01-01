load("@rules_cc//cc:defs.bzl", "cc_library")

licenses(["notice"])  # Apache 2

# All necessary abstractions for creating plugins.
cc_library(
    name = "sdk",
    srcs = [
        "sdk.cc",
        "sdk_early_header_mutation.cc",
        "sdk_header_formatter.cc",
        "sdk_listener.cc",
        "sdk_network.cc",
    ],
    hdrs = [
        "sdk.h",
        "sdk_common.h",
        "sdk_early_header_mutation.h",
        "sdk_header_formatter.h",
        "sdk_listener.h",
        "sdk_network.h",
    ],
    visibility = ["//visibility:public"],
    alwayslink = True,
)

# Shared helpers for the ABI export implementations, including the exception barrier. Header only so
# it can be linked into unit tests without pulling in the ABI exports.
cc_library(
    name = "sdk_internal_common",
    hdrs = [
        "sdk_internal_common.h",
    ],
    visibility = ["//visibility:public"],
    deps = [
        ":sdk",
        "//source/extensions/dynamic_modules/abi",
    ],
)

# SDK implementation and underlying ABI selection.
# Link this library and the :sdk to final output binaries.
# The example practice is to link against :sdk only in plugins,
# then you can test the plugins with mocks.
# And then you a new bazel target to link the :sdk_abi and
# the plugins lib.
cc_library(
    name = "sdk_abi",
    srcs = [
        "sdk_internal.cc",
        "sdk_internal_early_header_mutation.cc",
        "sdk_internal_header_formatter.cc",
        "sdk_internal_listener.cc",
        "sdk_internal_network.cc",
    ],
    visibility = ["//visibility:public"],
    deps = [
        ":sdk",
        ":sdk_internal_common",
        "//source/extensions/dynamic_modules/abi",
    ],
    alwayslink = True,
)

# -Bsymbolic makes the module reach its own operator new when Envoy or an object loaded before the
# module exports one, without which the library tracks nothing and rejects every limit, and its own
# vtables, through which a virtual destructor or release would otherwise free with another operator
# delete when Envoy or such an object exports the same template instantiation.
# -z nodelete keeps the module loaded, since the threads that allocated through it run its code when
# they exit. The library keeps per-thread state in pthread keys, and pins the module itself when
# it loads, so a module built without the flag stays loaded too.
MEMORY_TRACKING_LINKOPTS = [
    "-Wl,-Bsymbolic",
    "-Wl,-z,nodelete",
    "-ldl",
    "-pthread",
]

# Replaces the global operator new and delete of the module to report its heap memory to Envoy and
# enforce the memory limit that Envoy sets, and exports
# envoy_dynamic_module_on_program_get_memory_usage and
# envoy_dynamic_module_on_program_set_memory_limit. Link it only into a module that is loaded as a
# shared object and not globally, with the C++ standard library and every C++ library that the
# module uses linked statically, so that exactly the allocations of the module go through it. Link
# it into no shared object that a module depends on, since Envoy finds the hooks of such an object
# through the module.
cc_library(
    name = "memory_tracking",
    srcs = ["memory_tracking.cc"],
    linkopts = MEMORY_TRACKING_LINKOPTS,
    target_compatible_with = ["@platforms//os:linux"],
    visibility = ["//visibility:public"],
    deps = ["//source/extensions/dynamic_modules/abi"],
    alwayslink = True,
)

# The memory tracking library with the race points that its tests use to order threads.
cc_library(
    name = "memory_tracking_with_test_hooks",
    testonly = True,
    srcs = ["memory_tracking.cc"],
    hdrs = ["memory_tracking_test_hooks.h"],
    linkopts = MEMORY_TRACKING_LINKOPTS,
    local_defines = ["ENVOY_DYNAMIC_MODULES_MEMORY_TRACKING_TEST_HOOKS"],
    target_compatible_with = ["@platforms//os:linux"],
    visibility = ["//test/extensions/dynamic_modules/sdk/cpp:__pkg__"],
    deps = ["//source/extensions/dynamic_modules/abi"],
    alwayslink = True,
)

# The memory tracking library without -Bsymbolic, for the test of a module that reaches another
# operator new.
cc_library(
    name = "memory_tracking_without_symbolic",
    testonly = True,
    srcs = ["memory_tracking.cc"],
    linkopts = [opt for opt in MEMORY_TRACKING_LINKOPTS if opt != "-Wl,-Bsymbolic"],
    target_compatible_with = ["@platforms//os:linux"],
    visibility = ["//test/extensions/dynamic_modules/sdk/cpp:__pkg__"],
    deps = ["//source/extensions/dynamic_modules/abi"],
    alwayslink = True,
)

# The memory tracking library without -z nodelete, for the test of a module that the library keeps
# loaded itself.
cc_library(
    name = "memory_tracking_without_nodelete",
    testonly = True,
    srcs = ["memory_tracking.cc"],
    linkopts = [opt for opt in MEMORY_TRACKING_LINKOPTS if opt != "-Wl,-z,nodelete"],
    target_compatible_with = ["@platforms//os:linux"],
    visibility = ["//test/extensions/dynamic_modules/sdk/cpp:__pkg__"],
    deps = ["//source/extensions/dynamic_modules/abi"],
    alwayslink = True,
)

# Fake implementations for simple type like header map or buffer.
# Used for testing.
cc_library(
    name = "sdk_fake",
    hdrs = ["sdk_fake.h"],
    visibility = ["//visibility:public"],
    deps = [
        ":sdk",
    ],
)

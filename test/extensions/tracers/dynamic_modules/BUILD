load(
    "//bazel:envoy_build_system.bzl",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_cc_dyn_module_test",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:no_op",
        "//test/extensions/dynamic_modules/test_data/c:tracer_config_fail",
        "//test/extensions/dynamic_modules/test_data/c:tracer_no_op",
    ],
    extension_names = ["envoy.tracers.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/stats:custom_stat_namespaces_lib",
        "//source/extensions/tracers/dynamic_modules:config",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/server:tracer_factory_context_mocks",
        "//test/test_common:environment_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/tracers/dynamic_modules/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_dyn_module_test(
    name = "tracer_test",
    srcs = ["tracer_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:no_op",
        "//test/extensions/dynamic_modules/test_data/c:tracer_config_fail",
        "//test/extensions/dynamic_modules/test_data/c:tracer_no_op",
        "//test/extensions/dynamic_modules/test_data/c:tracer_no_op_no_reserve_tags",
        "//test/extensions/dynamic_modules/test_data/c:tracer_with_values",
        "//test/extensions/dynamic_modules/test_data/go:tracer_integration_test",
        "//test/extensions/dynamic_modules/test_data/rust:tracer_integration_test",
    ],
    env = {"GODEBUG": "cgocheck=0"},
    extension_names = ["envoy.tracers.dynamic_modules"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "coverage": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/extensions/tracers/dynamic_modules:abi_impl",
        "//source/extensions/tracers/dynamic_modules:tracer_config_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/mocks/tracing:tracing_mocks",
        "//test/test_common:environment_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "abi_impl_test",
    srcs = ["abi_impl_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:tracer_no_op",
    ],
    extension_names = ["envoy.tracers.dynamic_modules"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "coverage": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/extensions/tracers/dynamic_modules:abi_impl",
        "//source/extensions/tracers/dynamic_modules:tracer_config_lib",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/mocks/tracing:tracing_mocks",
        "//test/test_common:environment_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

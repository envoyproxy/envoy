load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_test_library",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_cc_dyn_module_test",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_cc_test_library(
    name = "test_util_lib",
    hdrs = ["test_util.h"],
    deps = ["//test/mocks/stats:stats_mocks"],
)

envoy_extension_cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:stat_sink_config_new_fail",
        "//test/extensions/dynamic_modules/test_data/c:stat_sink_missing_config_destroy",
        "//test/extensions/dynamic_modules/test_data/c:stat_sink_missing_config_new",
        "//test/extensions/dynamic_modules/test_data/c:stat_sink_missing_flush",
        "//test/extensions/dynamic_modules/test_data/c:stat_sink_missing_histogram_complete",
        "//test/extensions/dynamic_modules/test_data/c:stat_sink_no_op",
    ],
    extension_names = ["envoy.stat_sinks.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/registry",
        "//source/extensions/stat_sinks/dynamic_modules:config",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/stat_sinks/dynamic_modules/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_dyn_module_test(
    name = "sink_test",
    srcs = ["sink_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:stat_sink_config_new_fail",
        "//test/extensions/dynamic_modules/test_data/c:stat_sink_missing_config_new",
        "//test/extensions/dynamic_modules/test_data/c:stat_sink_no_op",
        "//test/extensions/dynamic_modules/test_data/go:stat_sink_integration_test",
    ],
    env = {
        "GODEBUG": "cgocheck=0",
    },
    extension_names = ["envoy.stat_sinks.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        ":test_util_lib",
        "//source/extensions/dynamic_modules:dynamic_modules_lib",
        "//source/extensions/dynamic_modules/abi",
        "//source/extensions/stat_sinks/dynamic_modules:abi_impl",
        "//source/extensions/stat_sinks/dynamic_modules:sink_config_lib",
        "//source/extensions/stat_sinks/dynamic_modules:sink_lib",
        "//test/extensions/dynamic_modules:pending_task_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stats:stats_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/synchronization",
    ],
)

envoy_extension_cc_test(
    name = "abi_impl_test",
    srcs = ["abi_impl_test.cc"],
    extension_names = ["envoy.stat_sinks.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        ":test_util_lib",
        "//source/common/stats:histogram_lib",
        "//source/extensions/dynamic_modules/abi",
        "//source/extensions/stat_sinks/dynamic_modules:abi_impl",
        "//source/extensions/stat_sinks/dynamic_modules:sink_config_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stats:stats_mocks",
        "//test/test_common:utility_lib",
        "@libcircllhist",
    ],
)

envoy_extension_cc_dyn_module_test(
    name = "integration_test",
    srcs = ["integration_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:stat_sink_integration_test",
        "//test/extensions/dynamic_modules/test_data/go:stat_sink_integration_test",
        "//test/extensions/dynamic_modules/test_data/rust:stat_sink_integration_test",
    ],
    env = {
        "GODEBUG": "cgocheck=0",
    },
    extension_names = ["envoy.stat_sinks.dynamic_modules"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/extensions/filters/http/dynamic_modules:abi_impl",
        "//source/extensions/stat_sinks/dynamic_modules:config",
        "//test/extensions/dynamic_modules:util",
        "//test/integration:http_integration_lib",
        "//test/test_common:environment_lib",
        "//test/test_common:logging_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/bootstrap/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/stat_sinks/dynamic_modules/v3:pkg_cc_proto",
    ],
)

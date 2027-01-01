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

envoy_extension_cc_dyn_module_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:access_log_missing_config_destroy",
        "//test/extensions/dynamic_modules/test_data/c:access_log_missing_config_new",
        "//test/extensions/dynamic_modules/test_data/c:access_log_missing_logger_destroy",
        "//test/extensions/dynamic_modules/test_data/c:access_log_missing_logger_log",
        "//test/extensions/dynamic_modules/test_data/c:access_log_missing_logger_new",
        "//test/extensions/dynamic_modules/test_data/c:access_log_no_op",
        "//test/extensions/dynamic_modules/test_data/rust:access_log_integration_test",
    ],
    extension_names = ["envoy.access_loggers.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/registry",
        "//source/extensions/access_loggers/dynamic_modules:config",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/access_log:access_log_mocks",
        "//test/mocks/server:options_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "access_log_test",
    srcs = ["access_log_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:access_log_config_new_fail",
        "//test/extensions/dynamic_modules/test_data/c:access_log_missing_config_new",
        "//test/extensions/dynamic_modules/test_data/c:access_log_no_op",
    ],
    extension_names = ["envoy.access_loggers.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/router:string_accessor_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/access_loggers/dynamic_modules:access_log_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/mocks/thread_local:thread_local_mocks",
        "//test/mocks/tracing:tracing_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "abi_impl_test",
    srcs = ["abi_impl_test.cc"],
    extension_names = ["envoy.access_loggers.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "cto": {"build": "default"},
        "openssl": {"build": "default"},
        "coverage": {
            "build": "default",
            "link": "linux_x64_small",
        },
        "tsan": {"build": "default"},
    },
    deps = [
        "//source/common/router:string_accessor_lib",
        "//source/common/stream_info:filter_state_lib",
        "//source/extensions/access_loggers/dynamic_modules:access_log_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/router:router_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/mocks/tracing:tracing_mocks",
        "//test/mocks/upstream:cluster_info_mocks",
        "//test/mocks/upstream:host_mocks",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_dyn_module_test(
    name = "integration_test",
    srcs = ["integration_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/rust:access_log_integration_test",
    ],
    extension_names = ["envoy.access_loggers.dynamic_modules"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/extensions/access_loggers/dynamic_modules:config",
        "//test/integration:http_integration_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/access_loggers/dynamic_modules/v3:pkg_cc_proto",
    ],
)

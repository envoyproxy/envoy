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
    name = "splice_pump_test",
    srcs = ["splice_pump_test.cc"],
    extension_names = ["envoy.transport_sockets.dynamic_modules"],
    deps = [
        "//source/extensions/transport_sockets/dynamic_modules:splice_pump_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_dyn_module_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:no_op",
        "//test/extensions/dynamic_modules/test_data/rust:transport_socket_integration_test",
        "//test/extensions/dynamic_modules/test_data/rust:transport_socket_splice",
    ],
    extension_names = ["envoy.transport_sockets.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/event:file_event_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/network:io_socket_error_lib",
        "//source/common/network:transport_socket_options_lib",
        "//source/common/network:utility_lib",
        "//source/extensions/dynamic_modules:abi_impl",
        "//source/extensions/transport_sockets/dynamic_modules:abi_impl",
        "//source/extensions/transport_sockets/dynamic_modules:config",
        "//source/extensions/transport_sockets/dynamic_modules:transport_socket_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/network:io_handle_mocks",
        "//test/mocks/network:transport_socket_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/test_common:environment_lib",
        "//test/test_common:logging_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/transport_sockets/dynamic_modules/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_dyn_module_test(
    name = "integration_test",
    size = "large",
    srcs = ["integration_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/rust:transport_socket_integration_test",
        "//test/extensions/dynamic_modules/test_data/rust:transport_socket_splice",
    ],
    extension_names = ["envoy.transport_sockets.dynamic_modules"],
    rbe_pool = {
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/extensions/dynamic_modules:abi_impl",
        "//source/extensions/filters/network/set_filter_state:config",
        "//source/extensions/filters/network/tcp_proxy:config",
        "//source/extensions/transport_sockets/dynamic_modules:config",
        "//source/extensions/transport_sockets/raw_buffer:config",
        "//test/integration:integration_lib",
        "//test/test_common:logging_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/tcp_proxy/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/transport_sockets/dynamic_modules/v3:pkg_cc_proto",
    ],
)

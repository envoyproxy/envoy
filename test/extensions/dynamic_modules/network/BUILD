load(
    "//bazel:envoy_build_system.bzl",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_benchmark_test",
    "envoy_extension_cc_benchmark_binary",
    "envoy_extension_cc_dyn_module_test",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_dyn_module_test(
    name = "filter_test",
    srcs = ["filter_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:network_config_new_fail",
        "//test/extensions/dynamic_modules/test_data/c:network_filter_new_fail",
        "//test/extensions/dynamic_modules/test_data/c:network_no_op",
        "//test/extensions/dynamic_modules/test_data/c:network_stop_iteration",
        "//test/extensions/dynamic_modules/test_data/c:no_op",
        "//test/extensions/dynamic_modules/test_data/cpp:network_integration_test",
        "//test/extensions/dynamic_modules/test_data/go:network_integration_test",
        "//test/extensions/dynamic_modules/test_data/rust:network_integration_test",
    ],
    env = {"GODEBUG": "cgocheck=0"},
    extension_names = ["envoy.filters.network.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/http:message_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/common/stream_info:stream_id_provider_lib",
        "//source/extensions/dynamic_modules:abi_impl",
        "//source/extensions/filters/network/dynamic_modules:config",
        "//source/extensions/filters/network/dynamic_modules:filter_lib",
        "//test/extensions/dynamic_modules:pending_task_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks:common_lib",
        "//test/mocks/access_log:access_log_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/mocks/upstream:thread_local_cluster_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:status_utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "factory_test",
    srcs = ["factory_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:network_config_new_fail",
        "//test/extensions/dynamic_modules/test_data/c:network_no_op",
        "//test/extensions/dynamic_modules/test_data/c:no_op",
    ],
    extension_names = ["envoy.filters.network.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/formatter:formatter_extension_lib",
        "//source/common/stats:custom_stat_namespaces_lib",
        "//source/extensions/access_loggers/stream:config",
        "//source/extensions/filters/network/dynamic_modules:config",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/event:event_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/filters/network/dynamic_modules/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "abi_impl_test",
    srcs = ["abi_impl_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:network_no_op",
    ],
    extension_names = ["envoy.filters.network.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
        "asan": {
            "build": "linux_x64_small",
            "test": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/registry",
        "//source/common/buffer:buffer_lib",
        "//source/common/buffer:watermark_buffer_lib",
        "//source/common/router:string_accessor_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/common/stream_info:stream_info_lib",
        "//source/common/upstream:host_lookup_map_lib",
        "//source/extensions/filters/network/dynamic_modules:config",
        "//source/extensions/filters/network/dynamic_modules:filter_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/access_log:access_log_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/http:stream_reset_handler_mock",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:overload_manager_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:status_utility_lib",
        "@abseil-cpp//absl/synchronization",
        "@envoy_api//envoy/config/overload/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_benchmark_binary(
    name = "abi_impl_speed_test",
    srcs = ["abi_impl_speed_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:network_no_op",
    ],
    extension_names = ["envoy.filters.network.dynamic_modules"],
    rbe_pool = {"build": "linux_x64_small"},
    deps = [
        "//bazel:cpp_runfiles",
        "//source/common/buffer:buffer_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/filters/network/dynamic_modules:config",
        "//source/extensions/filters/network/dynamic_modules:filter_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/event:event_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/test_common:environment_lib",
        "@benchmark",
    ],
)

envoy_extension_benchmark_test(
    name = "abi_impl_speed_test_benchmark_test",
    benchmark_binary = "abi_impl_speed_test",
    extension_names = ["envoy.filters.network.dynamic_modules"],
)

# Not a dynamic module test: those link the weak ABI stubs, which define every callback a second
# time under the same name, and llvm-cov then reports the callbacks as uncovered.
envoy_extension_cc_test(
    name = "timer_test",
    srcs = ["timer_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:network_no_op",
    ],
    extension_names = ["envoy.filters.network.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/api:api_interface",
        "//envoy/event:dispatcher_interface",
        "//envoy/event:dispatcher_thread_deletable",
        "//source/common/buffer:buffer_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/filters/network/dynamic_modules:config",
        "//source/extensions/filters/network/dynamic_modules:filter_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/event:event_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:thread_factory_for_test_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "write_buffer_drained_test",
    srcs = ["write_buffer_drained_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:network_no_op",
    ],
    extension_names = ["envoy.filters.network.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
        "asan": {
            "build": "linux_x64_small",
            "test": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/common/buffer:watermark_buffer_lib",
        "//source/common/network:connection_lib",
        "//source/common/network:listen_socket_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/common/stream_info:stream_info_lib",
        "//source/extensions/filters/network/dynamic_modules:config",
        "//source/extensions/filters/network/dynamic_modules:filter_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/event:event_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/test_common:network_utility_lib",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:status_utility_lib",
    ],
)

envoy_extension_cc_dyn_module_test(
    name = "integration_test",
    srcs = ["integration_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:network_no_op",
        "//test/extensions/dynamic_modules/test_data/c:network_stop_iteration",
        "//test/extensions/dynamic_modules/test_data/cpp:network_integration_test",
        "//test/extensions/dynamic_modules/test_data/go:network_integration_test",
        "//test/extensions/dynamic_modules/test_data/rust:network_integration_test",
    ],
    env = {"GODEBUG": "cgocheck=0"},
    extension_names = ["envoy.filters.network.dynamic_modules"],
    rbe_pool = {
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/extensions/access_loggers/file:config",
        "//source/extensions/dynamic_modules:abi_impl",
        "//source/extensions/filters/http/dynamic_modules:abi_impl",
        "//source/extensions/filters/network/dynamic_modules:config",
        "//source/extensions/filters/network/tcp_proxy:config",
        "//test/integration:base_overload_integration_test_lib",
        "//test/integration:integration_lib",
        "@envoy_api//envoy/extensions/access_loggers/file/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/dynamic_modules/v3:pkg_cc_proto",
    ],
)

load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_benchmark_dyn_module_binary",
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

envoy_extension_cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:no_http_config_new",
        "//test/extensions/dynamic_modules/test_data/c:no_op",
    ],
    extension_names = ["envoy.filters.http.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
        "tsan": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/common/common:hex_lib",
        "//source/common/crypto:utility_lib",
        "//source/common/http:message_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/dynamic_modules:dynamic_modules_lib",
        "//source/extensions/filters/http/dynamic_modules:factory_lib",
        "//source/extensions/filters/http/dynamic_modules:filter_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_mocks",
        "//test/test_common:environment_lib",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/filters/http/dynamic_modules/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "factory_test",
    srcs = ["factory_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:http_filter_config_new_fail",
        "//test/extensions/dynamic_modules/test_data/c:http_filter_per_route_config_new_fail",
        "//test/extensions/dynamic_modules/test_data/c:no_http_config_destroy",
        "//test/extensions/dynamic_modules/test_data/c:no_http_config_new",
        "//test/extensions/dynamic_modules/test_data/c:no_http_filter_destroy",
        "//test/extensions/dynamic_modules/test_data/c:no_http_filter_new",
        "//test/extensions/dynamic_modules/test_data/c:no_http_filter_per_route_config_destroy",
        "//test/extensions/dynamic_modules/test_data/c:no_http_filter_per_route_config_new",
        "//test/extensions/dynamic_modules/test_data/c:no_http_filter_request_body",
        "//test/extensions/dynamic_modules/test_data/c:no_http_filter_request_headers",
        "//test/extensions/dynamic_modules/test_data/c:no_http_filter_request_trailers",
        "//test/extensions/dynamic_modules/test_data/c:no_http_filter_response_body",
        "//test/extensions/dynamic_modules/test_data/c:no_http_filter_response_headers",
        "//test/extensions/dynamic_modules/test_data/c:no_http_filter_response_trailers",
        "//test/extensions/dynamic_modules/test_data/c:no_http_filter_stream_complete",
        "//test/extensions/dynamic_modules/test_data/c:no_op",
        "//test/extensions/dynamic_modules/test_data/c:no_op_no_optional_abi",
    ],
    extension_names = ["envoy.filters.http.dynamic_modules"],
    # factory_context_mocks needs this.
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/extensions/filters/http/dynamic_modules:factory_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/server:factory_context_mocks",
        "//test/test_common:status_utility_lib",
        "@envoy_api//envoy/extensions/filters/http/dynamic_modules/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_dyn_module_test(
    name = "filter_test",
    srcs = ["filter_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:http_disabled_hooks",
        "//test/extensions/dynamic_modules/test_data/c:http_per_route_config_destroy_callback",
        "//test/extensions/dynamic_modules/test_data/c:no_op",
        "//test/extensions/dynamic_modules/test_data/c:no_op_no_optional_abi",
        "//test/extensions/dynamic_modules/test_data/go:http",
        "//test/extensions/dynamic_modules/test_data/go:http_integration_test",
        "//test/extensions/dynamic_modules/test_data/rust:http",
        "//test/extensions/dynamic_modules/test_data/rust:http_disabled_hooks",
        "//test/extensions/dynamic_modules/test_data/rust:http_integration_test",
        "//test/extensions/dynamic_modules/test_data/rust:no_op",
    ] + select({
        "//bazel:asan_build": [],
        "//conditions:default": [
            "//test/extensions/dynamic_modules/test_data/cpp:http",
            "//test/extensions/dynamic_modules/test_data/cpp:http_integration_test",
        ],
    }),
    env = {
        "GODEBUG": "cgocheck=0",
    },
    extension_names = ["envoy.filters.http.dynamic_modules"],
    # http_mocks needs this.
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "gcc": {"build": "linux_x64_large"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/registry",
        "//source/common/network:utility_lib",
        "//source/common/router:string_accessor_lib",
        "//source/extensions/dynamic_modules:abi_impl",
        "//source/extensions/filters/http/dynamic_modules:abi_impl",
        "//source/extensions/filters/http/dynamic_modules:filter_lib",
        "//test/extensions/dynamic_modules:pending_task_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/http:http_mocks",
        "//test/mocks/server:overload_manager_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/mocks/upstream:thread_local_cluster_mocks",
        "//test/test_common:logging_lib",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/transport_sockets/tls/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "abi_impl_test",
    srcs = ["abi_impl_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:no_op",
    ],
    extension_names = ["envoy.filters.http.dynamic_modules"],
    # http_mocks needs this.
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "gcc": {"build": "linux_x64_large"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/common:logger",
        "//envoy/registry",
        "//source/common/memory:stats_lib",
        "//source/common/network:address_lib",
        "//source/common/router:string_accessor_lib",
        "//source/common/stats:allocator_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/common/stats:thread_local_store_lib",
        "//source/common/thread_local:thread_local_lib",
        "//source/extensions/dynamic_modules:abi_context_accessors_lib",
        "//source/extensions/dynamic_modules:abi_impl",
        "//source/extensions/filters/http/dynamic_modules:abi_impl",
        "//source/extensions/filters/http/dynamic_modules:filter_lib",
        "//test/common/memory:memory_test_utility_lib",
        "//test/common/stats:stat_test_utility_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/event:event_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/router:router_mocks",
        "//test/mocks/server:overload_manager_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/mocks/tracing:tracing_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/mocks/upstream:host_set_mocks",
        "//test/mocks/upstream:priority_set_mocks",
        "//test/mocks/upstream:thread_local_cluster_mocks",
        "//test/test_common:logging_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/cleanup",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/synchronization",
        "@envoy_api//envoy/extensions/transport_sockets/tls/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_benchmark_binary(
    name = "abi_impl_speed_test",
    srcs = ["abi_impl_speed_test.cc"],
    extension_names = ["envoy.filters.http.dynamic_modules"],
    rbe_pool = {"build": "linux_x64_small"},
    deps = [
        "//source/common/event:libevent_lib",
        "//source/common/stats:allocator_lib",
        "//source/common/stats:symbol_table_lib",
        "//source/common/stats:tag_producer_lib",
        "//source/common/stats:thread_local_store_lib",
        "//source/common/thread_local:thread_local_lib",
        "//source/extensions/dynamic_modules:abi_impl",
        "//source/extensions/dynamic_modules/abi",
        "//source/extensions/filters/http/dynamic_modules:abi_impl",
        "//source/extensions/filters/http/dynamic_modules:filter_config_lib",
        "//source/extensions/filters/http/dynamic_modules:filter_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/strings",
        "@benchmark",
        "@envoy_api//envoy/config/metrics/v3:pkg_cc_proto",
    ],
)

envoy_extension_benchmark_test(
    name = "abi_impl_speed_test_benchmark_test",
    benchmark_binary = "abi_impl_speed_test",
    extension_names = ["envoy.filters.http.dynamic_modules"],
)

envoy_extension_cc_dyn_module_test(
    name = "integration_test",
    srcs = ["integration_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/go:http",
        "//test/extensions/dynamic_modules/test_data/go:http_integration_test",
        "//test/extensions/dynamic_modules/test_data/rust:http",
        "//test/extensions/dynamic_modules/test_data/rust:http_integration_test",
    ] + select({
        "//bazel:asan_build": [],
        "//conditions:default": [
            "//test/extensions/dynamic_modules/test_data/cpp:http",
            "//test/extensions/dynamic_modules/test_data/cpp:http_integration_test",
        ],
    }),
    env = {
        "GODEBUG": "cgocheck=0",
    },
    extension_names = [
        "envoy.filters.http.composite",
        "envoy.filters.http.dynamic_modules",
    ],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        "//envoy/registry",
        "//envoy/server:tracer_config_interface",
        "//envoy/tracing:trace_driver_interface",
        "//source/common/common:cleanup_lib",
        "//source/common/common:minimal_logger_lib",
        "//source/common/protobuf",
        "//source/extensions/dynamic_modules:abi_impl",
        "//source/extensions/filters/http/composite:config",
        "//source/extensions/filters/http/dynamic_modules:abi_impl",
        "//source/extensions/filters/http/dynamic_modules:factory_registration",
        "//test/extensions/dynamic_modules:util",
        "//test/extensions/dynamic_modules/test_data/rust:http_integration_test_static",
        "//test/integration:base_overload_integration_test_lib",
        "//test/integration:http_integration_lib",
        "//test/integration/filters:add_encode_metadata_filter_lib",
        "//test/integration/filters:local_reply_during_decoding_filter_lib",
        "//test/integration/filters:request_metadata_filter_config_lib",
        "//test/test_common:logging_lib",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/dynamic_modules/v3:pkg_cc_proto",
    ],
)

# The Rust module calls into Envoy, so the binary exports Envoy's symbols to the modules it loads.
envoy_cc_benchmark_dyn_module_binary(
    name = "filter_speed_test",
    srcs = ["filter_speed_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:http_disabled_hooks",
        "//test/extensions/dynamic_modules/test_data/rust:http_disabled_hooks",
    ],
    rbe_pool = {"build": "linux_x64_small"},
    deps = [
        "//bazel:cpp_runfiles",
        "//source/common/buffer:buffer_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/dynamic_modules:abi_impl",
        "//source/extensions/dynamic_modules:dynamic_modules_lib",
        "//source/extensions/filters/http/dynamic_modules:abi_impl",
        "//source/extensions/filters/http/dynamic_modules:filter_config_lib",
        "//source/extensions/filters/http/dynamic_modules:filter_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:environment_lib",
        "//test/test_common:utility_lib",
        "@benchmark",
    ],
)

envoy_extension_benchmark_test(
    name = "filter_speed_test_benchmark_test",
    benchmark_binary = "filter_speed_test",
    extension_names = ["envoy.filters.http.dynamic_modules"],
)

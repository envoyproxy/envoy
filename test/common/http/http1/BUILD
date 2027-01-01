load(
    "//bazel:envoy_build_system.bzl",
    "envoy_benchmark_test",
    "envoy_cc_benchmark_binary",
    "envoy_cc_fuzz_test",
    "envoy_cc_test",
    "envoy_package",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_cc_test(
    name = "header_formatter_test",
    srcs = ["header_formatter_test.cc"],
    deps = [
        "//source/common/http/http1:header_formatter_lib",
    ],
)

envoy_cc_test(
    name = "codec_impl_test",
    srcs = ["codec_impl_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/buffer:buffer_interface",
        "//envoy/event:dispatcher_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/event:dispatcher_lib",
        "//source/common/http:exception_lib",
        "//source/common/http:header_map_lib",
        "//source/common/http/http1:codec_lib",
        "//source/common/http/http1:legacy_parser_lib",
        "//source/common/network:address_lib",
        "//source/common/websocket:handshake_lib",
        "//source/extensions/http/header_validators/envoy_default:http1_header_validator",
        "//test/common/memory:memory_test_utility_lib",
        "//test/common/stats:stat_test_utility_lib",
        "//test/mocks/buffer:buffer_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:overload_manager_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/mocks/upstream:upstream_mocks",
        "//test/test_common:logging_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "@envoy_api//envoy/extensions/http/header_validators/envoy_default/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "balsa_parser_test",
    srcs = ["balsa_parser_test.cc"],
    deps = [
        "//source/common/http/http1:balsa_parser_lib",
        "//test/test_common:test_runtime_lib",
    ],
)

envoy_cc_benchmark_binary(
    name = "balsa_parser_benchmark",
    srcs = ["balsa_parser_benchmark_test.cc"],
    deps = [
        "//source/common/http/http1:balsa_parser_lib",
        "@benchmark",
    ],
)

envoy_benchmark_test(
    name = "balsa_parser_benchmark_test",
    benchmark_binary = "balsa_parser_benchmark",
)

envoy_cc_test(
    name = "conn_pool_test",
    srcs = ["conn_pool_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "cto": {"build": "default"},
        "openssl": {"build": "default"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
        "tsan": {"build": "default"},
    },
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/common/event:dispatcher_lib",
        "//source/common/http:codec_client_lib",
        "//source/common/http:conn_pool_base_lib",
        "//source/common/http/http1:conn_pool_lib",
        "//source/common/network:utility_lib",
        "//source/common/upstream:upstream_includes",
        "//source/common/upstream:upstream_lib",
        "//test/common/http:common_lib",
        "//test/common/upstream:utility_lib",
        "//test/mocks/event:event_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/runtime:runtime_mocks",
        "//test/mocks/server:overload_manager_mocks",
        "//test/mocks/upstream:cluster_info_mocks",
        "//test/mocks/upstream:transport_socket_match_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_cc_fuzz_test(
    name = "http1_connection_fuzz_test",
    srcs = ["http1_connection_fuzz_test.cc"],
    corpus = "http1_connection_corpus",
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "cto": {"build": "default"},
        "openssl": {"build": "default"},
        "tsan": {"build": "default"},
        "msan": {"build": "default"},
        "fuzz_coverage": {
            "build": "default",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/http:conn_manager_lib",
        "//source/common/http:header_map_lib",
        "//source/common/http/http1:codec_lib",
        "//test/fuzz:utility_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:overload_manager_mocks",
        "//test/test_common:test_runtime_lib",
    ],
)

envoy_cc_benchmark_binary(
    name = "codec_impl_speed_test",
    srcs = ["codec_impl_speed_test.cc"],
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/common/http:header_map_lib",
        "//source/common/http/http1:codec_lib",
        "//source/common/stats:isolated_store_lib",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:overload_manager_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:utility_lib",
        "@benchmark",
    ],
)

envoy_benchmark_test(
    name = "codec_impl_speed_test_benchmark_test",
    benchmark_binary = "codec_impl_speed_test",
)

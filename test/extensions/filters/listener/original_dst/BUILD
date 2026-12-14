load(
    "//bazel:envoy_build_system.bzl",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_cc_fuzz_test",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_fuzz_test(
    name = "original_dst_fuzz_test",
    srcs = ["original_dst_fuzz_test.cc"],
    corpus = "original_dst_corpus",
    extension_names = ["envoy.filters.listener.original_dst"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "fuzz_coverage": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/filters/listener/original_dst:original_dst_lib",
        "//test/extensions/filters/listener/common/fuzz:listener_filter_fuzzer_lib",
    ],
)

envoy_extension_cc_test(
    name = "original_dst_integration_test",
    size = "large",
    srcs = [
        "original_dst_integration_test.cc",
    ],
    extension_names = ["envoy.filters.listener.original_dst"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/common/http:header_map_lib",
        "//source/extensions/clusters/original_dst:original_dst_cluster_lib",
        "//source/extensions/filters/http/buffer:config",
        "//source/extensions/filters/listener/original_dst:config",
        "//source/extensions/filters/listener/set_filter_state:config",
        "//source/extensions/filters/network/tcp_proxy:config",
        "//source/extensions/transport_sockets/proxy_protocol:upstream_config",
        "//source/extensions/transport_sockets/raw_buffer:config",
        "//test/integration:http_protocol_integration_lib",
        "//test/test_common:logging_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/bootstrap/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/listener/original_dst/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/transport_sockets/proxy_protocol/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/transport_sockets/raw_buffer/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "original_dst_test",
    srcs = ["original_dst_test.cc"],
    extension_names = ["envoy.filters.listener.original_dst"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "coverage": {"link": "linux_x64_small"},
    },
    deps = [
        "//envoy/registry",
        "//envoy/stream_info:uint32_accessor_interface",
        "//source/common/network:filter_state_dst_address_lib",
        "//source/common/network:listener_filter_buffer_lib",
        "//source/common/network:utility_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/common/stream_info:uint32_accessor_lib",
        "//source/extensions/filters/listener/original_dst:config",
        "//source/extensions/filters/listener/original_dst:original_dst_lib",
        "//test/mocks/network:network_mocks",
        "//test/test_common:logging_lib",
        "//test/test_common:utility_lib",
    ],
)

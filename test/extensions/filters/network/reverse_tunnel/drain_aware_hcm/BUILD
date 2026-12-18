load(
    "//bazel:envoy_build_system.bzl",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_test(
    name = "drain_aware_read_filter_test",
    srcs = ["drain_aware_read_filter_test.cc"],
    extension_names = [
        "envoy.filters.network.reverse_tunnel_drain_aware_http_connection_manager",
    ],
    rbe_pool = "linux_x64_small",
    deps = [
        "//source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface:reverse_connection_io_handle_lib",
        "//source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface:reverse_tunnel_extension_lib",
        "//source/extensions/filters/network/reverse_tunnel/drain_aware_hcm:drain_aware_config",
        "//test/mocks/event:event_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:test_runtime_lib",
        "@envoy_api//envoy/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "drain_aware_server_connection_test",
    srcs = ["drain_aware_server_connection_test.cc"],
    extension_names = [
        "envoy.filters.network.reverse_tunnel_drain_aware_http_connection_manager",
    ],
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
        "//source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface:reverse_tunnel_acceptor_lib",
        "//source/extensions/filters/network/reverse_tunnel/drain_aware_hcm:drain_aware_config",
        "//test/mocks/event:event_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
    ],
)

envoy_extension_cc_test(
    name = "drain_aware_config_test",
    srcs = ["drain_aware_config_test.cc"],
    extension_names = [
        "envoy.filters.network.reverse_tunnel_drain_aware_http_connection_manager",
    ],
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
        "//source/common/http:conn_manager_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface:reverse_connection_io_handle_lib",
        "//source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface:reverse_tunnel_extension_lib",
        "//source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface:reverse_tunnel_acceptor_lib",
        "//source/extensions/filters/http/router:config",
        "//source/extensions/filters/network/http_connection_manager:config",
        "//source/extensions/filters/network/reverse_tunnel/drain_aware_hcm:drain_aware_config",
        "//source/extensions/request_id/uuid:config",
        "//test/mocks/event:event_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/server:overload_manager_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/v3:pkg_cc_proto",
    ],
)

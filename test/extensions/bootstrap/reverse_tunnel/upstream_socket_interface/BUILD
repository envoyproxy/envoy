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
    name = "reverse_tunnel_acceptor_test",
    size = "medium",
    srcs = ["reverse_tunnel_acceptor_test.cc"],
    extension_names = ["envoy.bootstrap.reverse_tunnel.upstream_socket_interface"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/network:utility_lib",
        "//source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface:reverse_tunnel_acceptor_lib",
        "//test/mocks/event:event_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/thread_local:thread_local_mocks",
        "//test/mocks/upstream:load_balancer_mocks",
        "//test/mocks/upstream:thread_local_cluster_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "reverse_tunnel_acceptor_extension_test",
    size = "medium",
    srcs = ["reverse_tunnel_acceptor_extension_test.cc"],
    extension_names = ["envoy.bootstrap.reverse_tunnel.upstream_socket_interface"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/network:socket_interface_lib",
        "//source/common/network:utility_lib",
        "//source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface:reverse_tunnel_acceptor_lib",
        "//test/mocks/event:event_mocks",
        "//test/mocks/reverse_tunnel_reporting_service:reporter_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/stats:stats_mocks",
        "//test/mocks/thread_local:thread_local_mocks",
        "//test/test_common:logging_lib",
        "//test/test_common:registry_lib",
        "@envoy_api//envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "reverse_tunnel_upstream_lifecycle_test",
    size = "medium",
    srcs = ["reverse_tunnel_upstream_lifecycle_test.cc"],
    extension_names = ["envoy.bootstrap.reverse_tunnel.upstream_socket_interface"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/router:string_accessor_interface",
        "//envoy/stream_info:uint64_accessor_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/network:utility_lib",
        "//source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface:reverse_tunnel_acceptor_lib",
        "//test/mocks/access_log:access_log_mocks",
        "//test/mocks/event:event_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/thread_local:thread_local_mocks",
        "@envoy_api//envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "upstream_socket_manager_test",
    size = "large",
    srcs = ["upstream_socket_manager_test.cc"],
    extension_names = ["envoy.bootstrap.reverse_tunnel.upstream_socket_interface"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/api:io_error_interface",
        "//envoy/buffer:buffer_interface",
        "//envoy/event:file_event_interface",
        "//envoy/router:string_accessor_interface",
        "//envoy/stream_info:uint64_accessor_interface",
        "//source/common/init:manager_lib",
        "//source/common/network:utility_lib",
        "//source/extensions/bootstrap/reverse_tunnel/common:reverse_connection_utility_lib",
        "//source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface:reverse_tunnel_acceptor_lib",
        "//test/mocks/access_log:access_log_mocks",
        "//test/mocks/event:event_mocks",
        "//test/mocks/init:init_mocks",
        "//test/mocks/network:io_handle_mocks",
        "//test/mocks/reverse_tunnel_reporting_service:reporter_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/stats:stats_mocks",
        "//test/mocks/thread_local:thread_local_mocks",
        "//test/mocks/upstream:load_balancer_mocks",
        "//test/mocks/upstream:thread_local_cluster_mocks",
        "//test/test_common:logging_lib",
        "//test/test_common:registry_lib",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "upstream_reverse_connection_io_handle_test",
    size = "medium",
    srcs = ["upstream_reverse_connection_io_handle_test.cc"],
    extension_names = ["envoy.bootstrap.reverse_tunnel.upstream_socket_interface"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/network:utility_lib",
        "//source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface:reverse_tunnel_acceptor_lib",
        "//test/mocks/event:event_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/server:instance_mocks",
        "//test/mocks/stats:stats_mocks",
        "//test/mocks/thread_local:thread_local_mocks",
        "//test/test_common:logging_lib",
    ],
)

envoy_extension_cc_test(
    name = "config_validation_test",
    size = "small",
    srcs = ["config_validation_test.cc"],
    extension_names = ["envoy.bootstrap.reverse_tunnel.upstream_socket_interface"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/extensions/access_loggers/stream:config",
        "//source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface:reverse_tunnel_acceptor_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/access_loggers/stream/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3:pkg_cc_proto",
    ],
)

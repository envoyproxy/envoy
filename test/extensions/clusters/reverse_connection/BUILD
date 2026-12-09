load(
    "//bazel:envoy_build_system.bzl",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_benchmark_test",
    "envoy_extension_cc_benchmark_binary",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_test(
    name = "reverse_connection_cluster_test",
    srcs = ["reverse_connection_cluster_test.cc"],
    extension_names = ["envoy.clusters.reverse_connection"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    tags = ["skip_on_windows"],
    deps = [
        "//envoy/registry",
        "//source/common/formatter:formatter_extension_lib",
        "//source/extensions/clusters/reverse_connection:reverse_connection_lib",
        "//source/extensions/load_balancing_policies/cluster_provided:config",
        "//test/common/upstream:utility_lib",
        "//test/mocks/network:network_mocks",
        "//test/mocks/protobuf:protobuf_mocks",
        "//test/mocks/server:admin_mocks",
        "//test/mocks/server:instance_mocks",
        "//test/test_common:logging_lib",
        "//test/test_common:registry_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:threadsafe_singleton_injector_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/cluster/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/clusters/reverse_connection/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_benchmark_binary(
    name = "reverse_connection_cluster_speed_test",
    srcs = ["reverse_connection_cluster_speed_test.cc"],
    extension_names = ["envoy.clusters.reverse_connection"],
    rbe_pool = {"build": "linux_x64_small"},
    tags = ["skip_on_windows"],
    deps = [
        "//source/common/formatter:formatter_extension_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface:reverse_tunnel_acceptor_lib",
        "//source/extensions/clusters/reverse_connection:reverse_connection_lib",
        "//source/extensions/load_balancing_policies/cluster_provided:config",
        "//test/common/upstream:utility_lib",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/thread_local:thread_local_mocks",
        "//test/test_common:utility_lib",
        "@benchmark",
        "@envoy_api//envoy/config/cluster/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/clusters/reverse_connection/v3:pkg_cc_proto",
    ],
)

envoy_extension_benchmark_test(
    name = "reverse_connection_cluster_speed_test_benchmark_test",
    benchmark_binary = "reverse_connection_cluster_speed_test",
    extension_names = ["envoy.clusters.reverse_connection"],
    tags = ["skip_on_windows"],
)

envoy_extension_cc_test(
    name = "reverse_connection_cluster_integration_test",
    size = "large",
    srcs = ["reverse_connection_cluster_integration_test.cc"],
    extension_names = [
        "envoy.clusters.reverse_connection",
        "envoy.filters.network.reverse_tunnel",
        "envoy.filters.http.lua",
        "envoy.bootstrap.reverse_tunnel.upstream_socket_interface",
        "envoy.bootstrap.reverse_tunnel.downstream_socket_interface",
        "envoy.resolvers.reverse_connection",
        "envoy.transport_sockets.tls",
        "envoy.access_loggers.file",
        "envoy.upstreams.http.reverse_tunnel",
        "envoy.filters.network.reverse_tunnel_drain_aware_http_connection_manager",
    ],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/common/protobuf:utility_lib",
        "//source/extensions/access_loggers/file:config",
        "//source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface:reverse_connection_resolver_lib",
        "//source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface:reverse_tunnel_initiator_lib",
        "//source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface:reverse_tunnel_acceptor_lib",
        "//source/extensions/clusters/reverse_connection:reverse_connection_lib",
        "//source/extensions/filters/http/lua:config",
        "//source/extensions/filters/http/router:config",
        "//source/extensions/filters/network/http_connection_manager:config",
        "//source/extensions/filters/network/reverse_tunnel:config",
        "//source/extensions/filters/network/reverse_tunnel/drain_aware_hcm:drain_aware_config",
        "//source/extensions/transport_sockets/tls:config",
        "//source/extensions/upstreams/http/reverse_tunnel:config",
        "//test/integration:http_integration_lib",
        "//test/integration:integration_lib",
        "//test/test_common:environment_lib",
        "//test/test_common:logging_lib",
        "//test/test_common:network_utility_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/strings",
        "@envoy_api//envoy/config/bootstrap/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/access_loggers/file/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/clusters/reverse_connection/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/lua/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/reverse_tunnel/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/transport_sockets/internal_upstream/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/transport_sockets/tls/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/upstreams/http/reverse_tunnel/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/upstreams/http/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/discovery/v3:pkg_cc_proto",
    ],
)

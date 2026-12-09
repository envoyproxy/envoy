load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_library",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_cc_library(
    name = "jwt_test_data_lib",
    hdrs = ["jwt_test_data.h"],
)

envoy_extension_cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    extension_names = ["envoy.filters.network.reverse_tunnel"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/common:cleanup_lib",
        "//source/common/protobuf:utility_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/bootstrap/reverse_tunnel/common:handshake_responder_lib",
        "//source/extensions/bootstrap/reverse_tunnel/http1:http1_handshake_responder_lib",
        "//source/extensions/filters/network/reverse_tunnel:config",
        "//source/extensions/formatter/cel:config",
        "//test/mocks/init:init_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/upstream:cluster_info_mocks",
        "//test/test_common:registry_lib",
        "//test/test_common:status_utility_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/clusters/reverse_connection/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "filter_unit_test",
    srcs = ["filter_unit_test.cc"],
    extension_names = ["envoy.filters.network.reverse_tunnel"],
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
    shard_count = 4,
    deps = [
        ":jwt_test_data_lib",
        "//source/common/jwt:jwt_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/common/stream_info:uint64_accessor_lib",
        "//source/extensions/bootstrap/reverse_tunnel/http1:http1_handshake_responder_lib",
        "//source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface:reverse_tunnel_acceptor_lib",
        "//source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface:upstream_socket_manager_lib",
        "//source/extensions/filters/http/common:jwks_fetcher_lib",
        "//source/extensions/filters/network/reverse_tunnel:reverse_tunnel_filter_lib",
        "//test/common/tls:mock_ssl_handshaker_lib",
        "//test/extensions/filters/http/common:mock_lib",
        "//test/mocks/event:event_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/reverse_tunnel_reporting_service:reporter_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/server:overload_manager_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/mocks/thread_local:thread_local_mocks",
        "//test/test_common:logging_lib",
        "//test/test_common:registry_lib",
        "//test/test_common:status_utility_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/clusters/reverse_connection/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/common/jwks/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/jwt_authn/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/reverse_tunnel/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "integration_test",
    size = "large",
    srcs = ["integration_test.cc"],
    extension_names = [
        "envoy.clusters.reverse_connection",
        "envoy.filters.http.router",
        "envoy.filters.network.reverse_tunnel",
        "envoy.filters.network.reverse_tunnel_drain_aware_http_connection_manager",
        "envoy.bootstrap.reverse_tunnel.upstream_socket_interface",
        "envoy.bootstrap.reverse_tunnel.downstream_socket_interface",
        "envoy.bootstrap.internal_listener",
        "envoy.resolvers.reverse_connection",
        "envoy.filters.network.echo",
        "envoy.upstreams.http.reverse_tunnel",
        "envoy.filters.listener.proxy_protocol",
    ],
    rbe_pool = {
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        ":jwt_test_data_lib",
        "//envoy/upstream:cluster_manager_interface",
        "//source/extensions/bootstrap/internal_listener:config",
        "//source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface:reverse_connection_resolver_lib",
        "//source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface:reverse_tunnel_initiator_lib",
        "//source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface:reverse_tunnel_acceptor_lib",
        "//source/extensions/clusters/reverse_connection:reverse_connection_lib",
        "//source/extensions/filters/http/router:config",
        "//source/extensions/filters/listener/proxy_protocol:config",
        "//source/extensions/filters/network/echo:config",
        "//source/extensions/filters/network/reverse_tunnel:config",
        "//source/extensions/filters/network/reverse_tunnel/drain_aware_hcm:drain_aware_config",
        "//source/extensions/filters/network/set_filter_state:config",
        "//source/extensions/transport_sockets/internal_upstream:config",
        "//source/extensions/upstreams/http/reverse_tunnel:config",
        "//test/common/http/http2:http2_frame",
        "//test/integration:integration_lib",
        "//test/test_common:logging_lib",
        "//test/test_common:network_utility_lib",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/synchronization",
        "@envoy_api//envoy/config/bootstrap/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/listener/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/clusters/reverse_connection/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/reverse_tunnel/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/transport_sockets/internal_upstream/v3:pkg_cc_proto",
    ],
)

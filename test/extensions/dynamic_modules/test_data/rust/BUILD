load("//test/extensions/dynamic_modules/test_data/rust:test_data.bzl", "test_program")

licenses(["notice"])  # Apache 2

package(default_visibility = [
    "//test/extensions/access_loggers/dynamic_modules:__pkg__",
    "//test/extensions/clusters/dynamic_modules:__pkg__",
    "//test/extensions/config/validators/dynamic_modules:__pkg__",
    "//test/extensions/dynamic_modules:__pkg__",
    "//test/extensions/dynamic_modules/bootstrap:__pkg__",
    "//test/extensions/dynamic_modules/http:__pkg__",
    "//test/extensions/dynamic_modules/listener:__pkg__",
    "//test/extensions/dynamic_modules/network:__pkg__",
    "//test/extensions/dynamic_modules/stat_sink:__pkg__",
    # For regression test for a deadlock between the bootstrap init target and AWS credential resolution.
    "//test/extensions/filters/http/aws_request_signing:__pkg__",
    "//test/extensions/formatter/dynamic_modules:__pkg__",
    "//test/extensions/health_checkers/dynamic_modules:__pkg__",
    "//test/extensions/http/early_header_mutation/dynamic_modules:__pkg__",
    "//test/extensions/http/header_formatters/dynamic_modules:__pkg__",
    "//test/extensions/local_address_selectors/dynamic_modules:__pkg__",
    "//test/extensions/resource_monitors/dynamic_modules:__pkg__",
    "//test/extensions/network/socket_interface/dynamic_modules:__pkg__",
    "//test/extensions/router/cluster_specifiers/dynamic_modules:__pkg__",
    "//test/extensions/router/route_specifiers/dynamic_modules:__pkg__",
    "//test/extensions/tracers/dynamic_modules:__pkg__",
    "//test/extensions/transport_sockets/dynamic_modules:__pkg__",
    "//test/extensions/transport_sockets/tls/cert_selectors/dynamic_modules:__pkg__",
    "//test/extensions/upstreams/http/dynamic_modules:__pkg__",
])

exports_files(["Cargo.toml"])

test_program(name = "no_op")

test_program(name = "network_no_op")

test_program(name = "listener_no_op")

test_program(name = "local_address_selector_integration_test")

test_program(name = "no_program_init")

test_program(name = "program_init_fail")

test_program(name = "abi_version_mismatch")

test_program(name = "http")

test_program(name = "http_integration_test")

test_program(name = "http_disabled_hooks")

test_program(name = "http_stream_callouts_test")

test_program(name = "bootstrap_integration_test")

test_program(name = "bootstrap_stats_test")

test_program(name = "bootstrap_iterate_panic_test")

test_program(name = "bootstrap_function_registry_test")

test_program(name = "bootstrap_shared_data_test")

test_program(name = "bootstrap_init_target_test")

test_program(name = "bootstrap_timer_test")

test_program(name = "bootstrap_signed_callout_test")

test_program(name = "bootstrap_file_watcher_test")

test_program(name = "bootstrap_admin_handler_test")

test_program(name = "bootstrap_ecds_test")

test_program(name = "bootstrap_cluster_lifecycle_test")

test_program(name = "bootstrap_cluster_writer_test")

test_program(name = "bootstrap_config_names_test")

test_program(name = "bootstrap_config_snapshot_test")

test_program(name = "bootstrap_listener_lifecycle_test")

test_program(name = "bootstrap_runtime_update_test")

test_program(name = "bootstrap_secret_lifecycle_test")

test_program(name = "bootstrap_writer_test")

test_program(name = "bootstrap_xds_test")

test_program(name = "network_integration_test")

test_program(name = "listener_integration_test")

test_program(name = "bootstrap_http_combined_test")

test_program(name = "access_log_integration_test")

test_program(name = "formatter_integration_test")

test_program(name = "health_checker_integration_test")

test_program(name = "tracer_integration_test")

test_program(name = "upstream_http_tcp_bridge")

test_program(name = "cluster_specifier_integration_test")

test_program(name = "route_specifier_integration_test")

test_program(name = "route_specifier_shadow")

test_program(name = "cluster_integration_test")

test_program(name = "cluster_filter_state_test")

test_program(name = "cluster_dynamic_metadata_test")

test_program(name = "stat_sink_integration_test")

test_program(name = "transport_socket_integration_test")

test_program(name = "transport_socket_splice")

test_program(name = "early_header_mutation_integration_test")

test_program(name = "header_formatter_integration_test")

test_program(name = "config_validator_test")

test_program(name = "tls_certificate_selector_integration_test")

test_program(name = "resource_monitor_test")

test_program(name = "memory_tracking_integration_test")

# Its socket constants and sockaddr_in layout are Linux's.
test_program(
    name = "socket_interface_test",
    target_compatible_with = ["@platforms//os:linux"],
)

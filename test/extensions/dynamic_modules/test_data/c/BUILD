load("//test/extensions/dynamic_modules/test_data/c:test_data.bzl", "test_program")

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
    "//test/extensions/dynamic_modules/udp:__pkg__",
    "//test/extensions/formatter/dynamic_modules:__pkg__",
    "//test/extensions/health_checkers/dynamic_modules:__pkg__",
    "//test/extensions/http/early_header_mutation/dynamic_modules:__pkg__",
    "//test/extensions/http/header_formatters/dynamic_modules:__pkg__",
    "//test/extensions/load_balancing_policies/dynamic_modules:__pkg__",
    "//test/extensions/local_address_selectors/dynamic_modules:__pkg__",
    "//test/extensions/matching/http/dynamic_modules:__pkg__",
    "//test/extensions/matching/input_matchers/dynamic_modules:__pkg__",
    "//test/extensions/network/dns_resolver/hickory:__pkg__",
    "//test/extensions/network/socket_interface/dynamic_modules:__pkg__",
    "//test/extensions/resource_monitors/dynamic_modules:__pkg__",
    "//test/extensions/router/cluster_specifiers/dynamic_modules:__pkg__",
    "//test/extensions/router/route_specifiers/dynamic_modules:__pkg__",
    "//test/extensions/tracers/dynamic_modules:__pkg__",
    "//test/extensions/transport_sockets/dynamic_modules:__pkg__",
    "//test/extensions/transport_sockets/tls/cert_selectors/dynamic_modules:__pkg__",
    "//test/extensions/transport_sockets/tls/cert_validator/dynamic_modules:__pkg__",
    "//test/extensions/transport_sockets/tls/handshakers/dynamic_modules:__pkg__",
    "//test/extensions/upstreams/http/dynamic_modules:__pkg__",
])

test_program(name = "no_op")

test_program(name = "no_op_no_optional_abi")

test_program(name = "network_no_op")

test_program(name = "network_config_new_fail")

test_program(name = "network_filter_new_fail")

test_program(name = "network_stop_iteration")

test_program(name = "no_program_init")

test_program(name = "program_init_assert")

test_program(name = "program_init_count")

test_program(name = "program_init_fail")

test_program(name = "program_init_fail_once")

test_program(name = "program_memory_limit")

test_program(name = "program_memory_usage")

test_program(
    name = "program_memory_usage_untracked",
    src = "program_memory_usage.c",
    copts = ["-DPROGRAM_MEMORY_USAGE_STARTS_UNTRACKED"],
)

test_program(name = "abi_version_mismatch")

test_program(name = "no_http_config_new")

test_program(name = "http_filter_config_new_fail")

test_program(name = "http_filter_per_route_config_new_fail")

test_program(name = "no_http_filter_per_route_config_new")

test_program(name = "no_http_filter_per_route_config_destroy")

test_program(name = "http_per_route_config_destroy_callback")

test_program(name = "no_http_config_destroy")

test_program(name = "no_http_filter_new")

test_program(name = "no_http_filter_stream_complete")

test_program(name = "no_http_filter_destroy")

test_program(name = "no_http_filter_request_headers")

test_program(name = "no_http_filter_request_body")

test_program(name = "no_http_filter_request_trailers")

test_program(name = "no_http_filter_response_headers")

test_program(name = "no_http_filter_response_body")

test_program(name = "no_http_filter_response_trailers")

test_program(name = "http_disabled_hooks")

test_program(name = "program_global")

test_program(name = "program_child")

test_program(name = "listener_no_op")

test_program(name = "listener_config_new_fail")

test_program(name = "listener_filter_new_fail")

test_program(name = "listener_stop_iteration")

test_program(name = "udp_no_op")

test_program(name = "udp_null_config")

test_program(name = "udp_stop_iteration")

test_program(name = "udp_no_config_destroy")

test_program(name = "udp_no_filter_new")

test_program(name = "udp_no_on_data")

test_program(name = "udp_no_filter_destroy")

test_program(name = "bootstrap_no_op")

test_program(name = "bootstrap_optional_hooks")

test_program(name = "bootstrap_no_config_new")

test_program(name = "bootstrap_no_constructor")

test_program(name = "bootstrap_no_config_destroy")

test_program(name = "bootstrap_no_extension_new")

test_program(name = "bootstrap_no_server_initialized")

test_program(name = "bootstrap_no_worker_initialized")

test_program(name = "bootstrap_no_extension_destroy")

test_program(name = "bootstrap_extension_new_null")

test_program(name = "bootstrap_no_drain_started")

test_program(name = "bootstrap_no_shutdown")

test_program(name = "bootstrap_no_config_scheduled")

test_program(name = "bootstrap_no_http_callout_done")

test_program(name = "bootstrap_no_timer_fired")

test_program(name = "bootstrap_no_file_changed")

test_program(name = "bootstrap_no_admin_request")

test_program(name = "bootstrap_no_cluster_add_or_update")

test_program(name = "bootstrap_no_cluster_removal")

test_program(name = "bootstrap_no_listener_add_or_update")

test_program(name = "bootstrap_no_listener_removal")

test_program(name = "access_log_no_op")

test_program(name = "access_log_missing_config_new")

test_program(name = "access_log_missing_config_destroy")

test_program(name = "access_log_missing_logger_new")

test_program(name = "access_log_missing_logger_log")

test_program(name = "access_log_missing_logger_destroy")

test_program(name = "access_log_config_new_fail")

test_program(name = "formatter_no_op")

test_program(name = "formatter_missing_config_new")

test_program(name = "formatter_missing_config_destroy")

test_program(name = "formatter_missing_parse")

test_program(name = "formatter_missing_provider_destroy")

test_program(name = "formatter_missing_format")

test_program(name = "formatter_config_new_fail")

test_program(name = "early_header_mutation_no_op")

test_program(name = "early_header_mutation_missing_config_new")

test_program(name = "early_header_mutation_missing_config_destroy")

test_program(name = "early_header_mutation_missing_mutate")

test_program(name = "early_header_mutation_config_new_fail")

test_program(name = "early_header_mutation_rewrite")

test_program(name = "early_header_mutation_stop_chain")

test_program(name = "header_formatter_no_op")

test_program(name = "header_formatter_missing_config_new")

test_program(name = "header_formatter_missing_config_destroy")

test_program(name = "header_formatter_missing_new")

test_program(name = "header_formatter_missing_destroy")

test_program(name = "header_formatter_missing_process_key")

test_program(name = "header_formatter_missing_format")

test_program(name = "header_formatter_config_new_fail")

test_program(name = "header_formatter_new_fail")

test_program(name = "header_formatter_preserve_case")

test_program(name = "cluster_specifier_no_op")

test_program(name = "cluster_specifier_missing_config_new")

test_program(name = "cluster_specifier_missing_config_destroy")

test_program(name = "cluster_specifier_missing_select")

test_program(name = "cluster_specifier_config_new_fail")

test_program(name = "route_specifier_no_op")

test_program(name = "route_specifier_missing_config_new")

test_program(name = "route_specifier_missing_config_destroy")

test_program(name = "route_specifier_missing_on_route")

test_program(name = "route_specifier_config_new_fail")

test_program(name = "route_specifier_unknown_decision")

test_program(name = "route_specifier_unknown_status")

test_program(name = "route_specifier_continue_matching")

test_program(name = "route_specifier_select_template")

test_program(name = "route_specifier_override")

test_program(name = "route_specifier_rewrite_rule")

test_program(name = "route_specifier_built_route_cache")

test_program(name = "route_specifier_user_data")

test_program(name = "route_specifier_virtual_cluster")

test_program(name = "cluster_async_host_selection")

test_program(name = "cluster_no_op")

test_program(name = "cluster_null_lb")

test_program(name = "cluster_run_on_all_workers")

test_program(name = "cluster_init_in_hooks")

test_program(name = "cluster_config_new_fail")

test_program(name = "cluster_new_fail")

test_program(name = "lb_round_robin")

test_program(name = "lb_config_new_fail")

test_program(name = "lb_callbacks_test")

test_program(name = "lb_server_initialized_test")

test_program(name = "lb_server_initialized_no_schedule")

test_program(name = "lb_callout_timer")

test_program(name = "lb_integration_test")

test_program(name = "lb_new_fail")

test_program(name = "lb_no_choose_host")

test_program(name = "lb_invalid_host_index")

test_program(name = "lb_invalid_priority")

test_program(name = "local_address_selector")

test_program(name = "local_address_selector_missing_config_destroy")

test_program(name = "local_address_selector_missing_config_new")

test_program(name = "local_address_selector_missing_select")

test_program(name = "matcher_no_op")

test_program(name = "matcher_config_new_fail")

test_program(name = "matcher_missing_config_new")

test_program(name = "matcher_missing_match")

test_program(name = "matcher_missing_config_destroy")

test_program(name = "matcher_check_headers")

test_program(name = "matcher_error")

test_program(name = "matcher_string_input_echo")

test_program(name = "matcher_string_input_config_new_fail")

test_program(name = "matcher_string_input_missing_config_new")

test_program(name = "matcher_string_input_missing_config_destroy")

test_program(name = "matcher_string_input_missing_get")

test_program(name = "matcher_lifecycle_counter")

test_program(name = "cert_validator_no_op")

test_program(name = "cert_validator_accept_once")

test_program(name = "cert_validator_fail")

test_program(name = "cert_validator_config_new_fail")

test_program(name = "cert_validator_no_client_cert")

test_program(name = "cert_validator_not_validated")

test_program(name = "cert_validator_verify_mode")

test_program(name = "cert_validator_empty_digest")

test_program(name = "cert_validator_filter_state")

test_program(name = "tls_handshaker_no_op")

test_program(name = "tls_handshaker_bad_result")

test_program(name = "tls_handshaker_custom")

test_program(name = "tls_handshaker_handshake_only")

test_program(name = "tls_handshaker_manual")

test_program(name = "tls_handshaker_manual_fail")

test_program(name = "tls_handshaker_provides_certificates")

test_program(name = "tls_handshaker_configure_fail")

test_program(name = "tls_handshaker_config_new_fail")

test_program(name = "tls_handshaker_no_config_destroy")

test_program(name = "tls_handshaker_new_fail")

test_program(name = "tls_handshaker_new_without_destroy")

test_program(name = "tls_certificate_selector_by_server_name")

test_program(name = "tls_certificate_selector_dynamic")

test_program(name = "tls_certificate_selector_dynamic_without_hooks")

test_program(name = "tls_certificate_selector_missing_config_destroy")

test_program(name = "tls_certificate_selector_missing_destroy")

test_program(name = "tls_certificate_selector_missing_new")

test_program(name = "tls_certificate_selector_missing_select")

test_program(name = "tls_certificate_selector_new_fail")

test_program(name = "tls_certificate_selector_out_of_range")

test_program(name = "upstream_bridge_no_op")

test_program(name = "upstream_bridge_config_new_fail")

test_program(name = "upstream_bridge_new_fail")

test_program(name = "upstream_bridge_stop_and_buffer")

test_program(name = "upstream_bridge_end_stream")

test_program(name = "upstream_bridge_abi_edge_cases")

test_program(name = "upstream_bridge_headers_end_stream")

test_program(name = "upstream_bridge_headers_end_stream_no_body")

test_program(name = "upstream_bridge_terminal_response")

test_program(name = "upstream_bridge_retriable_response")

test_program(name = "upstream_bridge_send_after_end")

test_program(name = "tracer_no_op")

test_program(name = "tracer_no_op_no_reserve_tags")

test_program(name = "tracer_config_fail")

test_program(name = "tracer_with_values")

test_program(name = "stat_sink_no_op")

test_program(name = "stat_sink_config_new_fail")

test_program(name = "stat_sink_missing_config_new")

test_program(name = "stat_sink_missing_config_destroy")

test_program(name = "stat_sink_missing_flush")

test_program(name = "stat_sink_missing_histogram_complete")

test_program(name = "stat_sink_integration_test")

test_program(name = "dns_resolver_config_new_fail")

test_program(name = "dns_resolver_new_fail")

test_program(name = "health_checker_no_op")

test_program(name = "health_checker_missing_config_new")

test_program(name = "health_checker_missing_config_destroy")

test_program(name = "health_checker_missing_session_new")

test_program(name = "health_checker_missing_session_on_interval")

test_program(name = "health_checker_missing_session_destroy")

test_program(name = "health_checker_session_new_null")

test_program(name = "resource_monitor_no_op")

test_program(name = "resource_monitor_missing_config_new")

test_program(name = "resource_monitor_missing_config_destroy")

test_program(name = "resource_monitor_missing_update_resource_usage")

test_program(name = "resource_monitor_synchronous_feedback")

test_program(name = "resource_monitor_synchronous_feedback_missing_get_resource_usage")

test_program(name = "resource_monitor_synchronous_feedback_missing_load_accepted")

test_program(name = "socket_interface_test")

test_program(name = "socket_interface_creation_only")

test_program(name = "socket_interface_config_new_fail")

test_program(name = "socket_interface_missing_config_new")

test_program(name = "socket_interface_missing_config_destroy")

test_program(name = "socket_interface_missing_ip_family_supported")

test_program(name = "socket_interface_missing_socket")

test_program(name = "socket_interface_missing_socket_close")

test_program(name = "socket_interface_missing_socket_duplicate")

test_program(name = "socket_interface_missing_io_read")

test_program(
    name = "socket_interface_missing_io_shutdown",
    src = "socket_interface_test.c",
    copts = ["-DSOCKET_INTERFACE_TEST_WITHOUT_IO_SHUTDOWN"],
)

test_program(name = "socket_interface_missing_set_socket_handle")

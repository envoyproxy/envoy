#include "source/common/runtime/runtime_features.h"

#include "envoy/http/codec_runtime_overrides.h"

#include "source/common/runtime/breaking_changes_flags.h"
#include "source/common/singleton/const_singleton.h"

#include "absl/flags/commandlineflag.h"
#include "absl/flags/flag.h"
#include "absl/flags/reflection.h"
#include "absl/strings/match.h"
#include "absl/strings/str_replace.h"

#define RUNTIME_GUARD(name) ABSL_FLAG(bool, name, true, "");        // NOLINT
#define FALSE_RUNTIME_GUARD(name) ABSL_FLAG(bool, name, false, ""); // NOLINT

// Add additional features here to enable the new code paths by default.
//
// Per documentation in CONTRIBUTING.md is expected that new high risk code paths be guarded
// by runtime feature guards. If you add a guard of the form
// RUNTIME_GUARD(envoy_reloadable_features_my_feature_name)
// here you can guard code checking against "envoy.reloadable_features.my_feature_name".
// Please note the swap of envoy_reloadable_features_ to envoy.reloadable_features.!
//
// if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.my_feature_name")) {
//   [new code path]
// else {
//   [old_code_path]
// }
//
// Runtime features are true by default, so the new code path is exercised.
// To make a runtime feature false by default, use FALSE_RUNTIME_GUARD, and add
// a TODO to change it to true.
//
// If issues are found that require a runtime feature to be disabled, it should be reported
// ASAP by filing a bug on github. Overriding non-buggy code is strongly discouraged to avoid the
// problem of the bugs being found after the old code path has been removed.

// When enabled, which is the default, the ALTS transport socket's server-side handshakes talk to
// the ALTS handshaker service through Envoy's async gRPC client, so a worker thread never waits for
// the handshaker service. Disable to restore the previous blocking gRPC calls.
RUNTIME_GUARD(envoy_reloadable_features_alts_async_handshaker);
RUNTIME_GUARD(envoy_reloadable_features_async_host_selection);
RUNTIME_GUARD(envoy_reloadable_features_cache_parsed_tls_certificates);
RUNTIME_GUARD(envoy_reloadable_features_cares_dual_resolution_preserve_failure);
// A SotW CDS update removes only the clusters received through that CDS subscription, so it no
// longer removes the clusters added by ODCDS. Disable to remove every dynamic cluster not in the
// update.
RUNTIME_GUARD(envoy_reloadable_features_cds_sotw_track_resources);
RUNTIME_GUARD(envoy_reloadable_features_cel_message_serialize_text_format);
// A TCP client connection whose pre-bind socket options or bind failed no longer connects to the
// remote host before it closes, and a failed pre-bind socket option sets the failure reason.
// Disable to connect anyway, from a source address the kernel picks.
RUNTIME_GUARD(envoy_reloadable_features_client_connection_skip_connect_after_local_error);
RUNTIME_GUARD(envoy_reloadable_features_coalesce_formatter_accept_empty_values);
RUNTIME_GUARD(envoy_reloadable_features_coalesce_lb_rebuilds_on_batch_update);
RUNTIME_GUARD(envoy_reloadable_features_composite_cluster_skip_clusters_without_hosts);
RUNTIME_GUARD(envoy_reloadable_features_compressor_skip_empty_body);
RUNTIME_GUARD(envoy_reloadable_features_conn_pool_fix_reentrancy);
RUNTIME_GUARD(envoy_reloadable_features_conn_pool_grid_early_return_on_teardown);
RUNTIME_GUARD(envoy_reloadable_features_connectivity_grid_prevent_double_h2_scheduled);
RUNTIME_GUARD(envoy_reloadable_features_decouple_explicit_drain_pools_and_dns_refresh);
RUNTIME_GUARD(envoy_reloadable_features_default_client_tls_max_version_is_1_3);
RUNTIME_GUARD(envoy_reloadable_features_dfp_cluster_coalesce_host_updates);
RUNTIME_GUARD(envoy_reloadable_features_direct_local_reply_flush_saved_response_metadata);
RUNTIME_GUARD(envoy_reloadable_features_disallow_quic_client_udp_mmsg);
RUNTIME_GUARD(envoy_reloadable_features_disallow_redirect_prefix_rewrite_with_path_match_policy);
// When enabled, which is the default, an HTTP dynamic module's TLS connection string attribute,
// such as the peer certificate subject, reads as absent when its value is empty, as it already
// does for every other dynamic module category. Disable to restore the previous behavior, in which
// the attribute was reported present with an empty value.
RUNTIME_GUARD(envoy_reloadable_features_dynamic_modules_http_empty_ssl_attribute_absent);
// When enabled, which is the default, a load of a dynamic module that is already loaded runs its
// envoy_dynamic_module_on_program_init again if it failed before, for example on a module that
// do_not_close keeps loaded. Disable to restore the previous behavior, in which such a load skips
// the init function and uses the module without it.
RUNTIME_GUARD(envoy_reloadable_features_dynamic_modules_rerun_failed_program_init);
// When enabled, which is the default, dynamic modules are loaded with RTLD_NOW so that every
// referenced symbol is resolved at load time instead of lazily on first use. A module that
// references a symbol the main program does not provide then fails to load rather than crashing
// later when the symbol is first reached. Disable to restore the previous RTLD_LAZY behavior.
RUNTIME_GUARD(envoy_reloadable_features_dynamic_modules_rtld_now);
// When enabled, which is the default, an HTTP dynamic module's append of no data to a buffered body
// changes nothing, so it never turns a header-only request or response into one with an empty body.
// Disable to restore the previous behavior, in which such an append created an empty buffered body.
RUNTIME_GUARD(envoy_reloadable_features_dynamic_modules_skip_empty_buffered_append);
// When enabled, which is the default, a UDP listener dynamic module's send_datagram returns false
// when the listener's packet writer reports a failed or blocked send. Disable to restore the
// previous behavior, in which it returned true once the datagram reached the writer.
RUNTIME_GUARD(envoy_reloadable_features_dynamic_modules_udp_send_datagram_result);
// When enabled, the filter factory of an ECDS HTTP filter uses the stats prefix of its parent
// (e.g. "http.<stat_prefix>.") rather than "extension_config_discovery.<type>.<name>.".
RUNTIME_GUARD(envoy_reloadable_features_ecds_filter_use_parent_stats_prefix);
// When enabled, the first pick or preconnect after the slow start window ends rebuilds every
// priority of a round robin or least request balancer that built an EDF schedule during the window,
// so equal weights return to the unweighted pick and unequal weights get their full weights without
// waiting for a host update.
RUNTIME_GUARD(envoy_reloadable_features_edf_lb_refresh_after_slow_start);
RUNTIME_GUARD(envoy_reloadable_features_eds_reuse_unchanged_hosts);
// When enabled, per-priority host updates that arrive during a main-thread batch host update are
// posted to the worker threads as a single batched cross-thread update at the end of the batch,
// instead of one post per priority. Combined with
// `coalesce_lb_rebuilds_on_batch_update`, a thread-aware load balancer (e.g. ring hash, maglev)
// then also defers its factory rebuild (refresh()) to the single end-of-batch MemberUpdateCb, so
// the factory is rebuilt before the batched update is posted and a worker cannot snapshot a stale
// factory after a transient health-check flap.
RUNTIME_GUARD(envoy_reloadable_features_enable_batch_aware_update);
RUNTIME_GUARD(envoy_reloadable_features_enable_cel_response_path_matching);
RUNTIME_GUARD(envoy_reloadable_features_enable_new_dns_implementation);
// TODO(adisuissa): enable once the LRS server-self-ads support is fully
// implemented, and tested.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_enable_lrs_server_self_ads);
RUNTIME_GUARD(envoy_reloadable_features_enable_new_query_param_present_match_behavior);
RUNTIME_GUARD(envoy_reloadable_features_enable_send_rst_on_user_space_socket);
// Ignore the automated "remove this flag" issue: never remove this before 2027/10. Confirm with
// @yanjunxiang-google before removing.
RUNTIME_GUARD(envoy_reloadable_features_ext_proc_fail_close_spurious_resp);
RUNTIME_GUARD(envoy_reloadable_features_ext_proc_graceful_grpc_close);
// Ignore the automated "remove this flag" issue: do not remove this before
// envoy.reloadable_features.filter_manager_per_filter_buffer is removed, since it is
// still used when that flag is disabled.
RUNTIME_GUARD(envoy_reloadable_features_ext_proc_inject_data_with_state_update);
RUNTIME_GUARD(envoy_reloadable_features_ext_proc_not_send_empty_data_with_false_eos);
RUNTIME_GUARD(envoy_reloadable_features_ext_proc_report_client_creation_error);
RUNTIME_GUARD(envoy_reloadable_features_ext_proc_return_stop_iteration);
// Notify the connections of a draining filter chain (an in-place listener filter chain update or
// removal) with the configured Server::Options::drainStrategy() instead of always forcing
// DrainStrategy::Immediate.
RUNTIME_GUARD(envoy_reloadable_features_filter_chain_drain_uses_configured_strategy);
// Defer clean upstream resets until encoder filters have delivered the complete response, so
// asynchronous filters can drain buffered response data before stream teardown.
RUNTIME_GUARD(envoy_reloadable_features_filter_manager_defer_no_error_reset);
// When a filter drains the current data frame into the filter-manager buffer via
// addDecoded/EncodedData() and then returns Continue (e.g. a wasm filter resuming after buffering),
// forward that buffered data down the chain instead of the now-empty frame, so the frame is not
// lost. See https://github.com/envoyproxy/envoy/issues/46841
RUNTIME_GUARD(envoy_reloadable_features_filter_manager_forward_added_data_on_continue);
// Forward trailers from the filter holding them (the filter that added them, or a filter that
// stopped all iteration when they arrived) exactly once, once that filter iterates, so they reach
// every later filter, instead of dispatching them from the adding filter at the end of the data
// pass.
RUNTIME_GUARD(envoy_reloadable_features_filter_manager_forward_held_trailers);
// When resuming filter chain iteration, compute end_stream from whether the end of the stream has
// reached the resuming filter, instead of from the stream-level flag. When enabled,
// envoy.reloadable_features.ext_proc_inject_data_with_state_update is ignored.
// Also buffer the body data stopped at each filter in that filter's own buffer instead of the
// buffer shared by the whole stream. decodingBuffer()/encodingBuffer() then only return the data
// held by the calling filter.
// Disabled by default because out-of-tree extensions may read the body buffered by other filters
// through decodingBuffer()/encodingBuffer(), which no longer return it when this is enabled.
// TODO(wbpcode): flip to true once those extensions have had time to adapt.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_filter_manager_per_filter_buffer);
RUNTIME_GUARD(envoy_reloadable_features_fix_http3_early_data_timing);
RUNTIME_GUARD(envoy_reloadable_features_flush_clear_text_before_secure_transport);
RUNTIME_GUARD(envoy_reloadable_features_geoip_sanitize_geo_headers);
// When enabled, Envoy's async gRPC clients (EnvoyGrpc and GoogleGrpc) treat outgoing "-bin"
// metadata values in Http::HeaderMap as already Base64-encoded, matching the rest of Envoy.
// EnvoyGrpc sends them verbatim on the wire and GoogleGrpc Base64-decodes them before passing to
// libgrpc. Disable to restore the legacy behavior where EnvoyGrpc Base64-encodes "-bin" headers
// and GoogleGrpc passes them raw to libgrpc.
// See https://github.com/envoyproxy/envoy/issues/49627.
RUNTIME_GUARD(envoy_reloadable_features_grpc_async_client_base64_bin_headers_in_header_map);
// When enabled, a request is only treated as gRPC for the purpose of local replies if it uses the
// POST method, as the gRPC over HTTP/2 protocol requires. A GET or HEAD request that carries a gRPC
// content type then gets an ordinary HTTP local reply (e.g. 503) instead of a trailers-only 200.
// The gRPC HTTP/1.1 reverse bridge applies the same rule and does not bridge such requests.
// The value is latched when an HTTP connection manager is created.
// See https://github.com/envoyproxy/envoy/issues/48070.
RUNTIME_GUARD(envoy_reloadable_features_grpc_local_reply_requires_post);
RUNTIME_GUARD(envoy_reloadable_features_grpc_side_stream_flow_control);
RUNTIME_GUARD(envoy_reloadable_features_hide_transport_failure_reason_in_response_body);
RUNTIME_GUARD(envoy_reloadable_features_hot_restart_propagate_stat_tags);
RUNTIME_GUARD(envoy_reloadable_features_http1_allow_query_method);
RUNTIME_GUARD(envoy_reloadable_features_http1_skip_delayed_close_on_idle_drain);
RUNTIME_GUARD(envoy_reloadable_features_http1_synthesize_websocket_key);
RUNTIME_GUARD(envoy_reloadable_features_http2_deferred_reset_waits_for_end_stream);
RUNTIME_GUARD(envoy_reloadable_features_http2_discard_host_header);
RUNTIME_GUARD(envoy_reloadable_features_http2_exclude_upstream_local_resets_from_control_flood);
RUNTIME_GUARD(envoy_reloadable_features_http2_fix_goaway_loadshed_point);
RUNTIME_GUARD(envoy_reloadable_features_http2_flood_protection_active_streams);
RUNTIME_GUARD(envoy_reloadable_features_http2_include_cookies_in_limits);
RUNTIME_GUARD(envoy_reloadable_features_http2_mask_continuation_flags);
RUNTIME_GUARD(envoy_reloadable_features_http2_oghttp2_cap_data_frame_payload);
RUNTIME_GUARD(envoy_reloadable_features_http2_reject_frames_after_end_stream);
RUNTIME_GUARD(envoy_reloadable_features_http2_reject_pseudo_header_after_regular_header);
RUNTIME_GUARD(envoy_reloadable_features_http2_track_size_of_dropped_host_header);
RUNTIME_GUARD(envoy_reloadable_features_http2_trailers_after_exhausted_window);
RUNTIME_GUARD(envoy_reloadable_features_http3_fix_goaway_loadshed_point);
RUNTIME_GUARD(envoy_reloadable_features_http_inspector_fast_fail_invalid_method_bytes);
RUNTIME_GUARD(envoy_reloadable_features_http_inspector_use_balsa_parser);
RUNTIME_GUARD(envoy_reloadable_features_http_pause_generic_upgrade_request_body);
RUNTIME_GUARD(envoy_reloadable_features_http_preserve_rst_no_error);
// Delay deprecation and decommission until UHV is enabled.
RUNTIME_GUARD(envoy_reloadable_features_http_reject_path_with_fragment);
RUNTIME_GUARD(envoy_reloadable_features_incremental_health_transition);
// When an internal listener closes a connection, propagate its local close reason and upstream
// transport failure reason to the client side connection and surface them through HTTP/1 and
// HTTP/2 client codecs and the router on connection resets.
RUNTIME_GUARD(envoy_reloadable_features_internal_listener_propagate_close_details);
RUNTIME_GUARD(envoy_reloadable_features_ja3_filter_grease_supported_groups);
RUNTIME_GUARD(envoy_reloadable_features_ja4_alpn_hex_conversion_fix);
RUNTIME_GUARD(envoy_reloadable_features_ja4_filter_grease_signature_algorithms);
RUNTIME_GUARD(envoy_reloadable_features_json_formatter_omit_empty_values);
RUNTIME_GUARD(envoy_reloadable_features_jwt_authn_remove_query_param_in_place);
RUNTIME_GUARD(envoy_reloadable_features_jwt_authn_sanitize_payload_headers_filter_wide);
RUNTIME_GUARD(envoy_reloadable_features_jwt_authn_select_key_by_x5t);
// A SotW LDS update removes only the listeners received through LDS, so it no longer removes the
// listeners that other components add. Disable to remove every dynamic listener not in the
// update.
RUNTIME_GUARD(envoy_reloadable_features_lds_sotw_track_resources);
RUNTIME_GUARD(envoy_reloadable_features_limit_json_parser_nesting_depth);
RUNTIME_GUARD(envoy_reloadable_features_listener_filter_reentrant_continue_guard);
RUNTIME_GUARD(envoy_reloadable_features_listener_in_place_address_update);
RUNTIME_GUARD(envoy_reloadable_features_listener_socket_reuse_compares_v6only);
RUNTIME_GUARD(envoy_reloadable_features_local_ratelimit_local_cluster_preserve_one_request);
RUNTIME_GUARD(envoy_reloadable_features_local_ratelimit_shadow_mode_no_short_circuit);
RUNTIME_GUARD(envoy_reloadable_features_local_ratelimit_zero_cost_probe);
RUNTIME_GUARD(envoy_reloadable_features_match_headers_individually);
// When enabled, which is the default, HttpRequestQueryParamMatchInput returns AllDataAvailable
// (NoData()) instead of NotAvailable when request headers are present without a :path header
// (for example, HTTP/1 CONNECT requests), allowing matcher evaluation to continue to subsequent
// rules and on_no_match. Disable to restore the previous NotAvailable behavior.
RUNTIME_GUARD(envoy_reloadable_features_matching_query_params_input_missing_path);
RUNTIME_GUARD(envoy_reloadable_features_metadata_formatter_only_truncate_string);
RUNTIME_GUARD(envoy_reloadable_features_mobile_use_network_observer_registry);
RUNTIME_GUARD(envoy_reloadable_features_network_ext_proc_enforce_processing_mode);
// When enabled, a non-graceful admin drain (/drain_listeners without `graceful`) also starts a
// drain sequence and notifies the connections of the covered listeners that a drain has begun,
// instead of only stopping the listeners, and accepts `skip_exit` to drain without stopping them.
RUNTIME_GUARD(envoy_reloadable_features_non_graceful_drain_notifies_connections);
RUNTIME_GUARD(envoy_reloadable_features_oauth2_client_retries_respect_user_retry_on);
// OAuth2 filter cookie decryption: when true (the default), decrypt() accepts legacy CBC
// ciphertexts via the legacy AES-256-CBC fallback. When false, only "gcm."-prefixed ciphertexts
// decrypt; legacy CBC cookies are rejected and the affected users are redirected to the OAuth
// server to re-authenticate. The default is true so that GCM-emitting instances can still read
// CBC cookies issued by older instances during a rolling upgrade. While true, the CBC decrypt
// path is reachable and partially reopens CVE-2026-47775; operators should flip this flag to
// false once their cookie TTL has elapsed and no legacy cookies remain in circulation.
// TODO: flip the default to false and remove the flag once the migration window has elapsed.
RUNTIME_GUARD(envoy_reloadable_features_oauth2_legacy_cbc_decrypt_compat);
RUNTIME_GUARD(envoy_reloadable_features_oauth2_use_scheme_from_token_endpoint_uri);
RUNTIME_GUARD(envoy_reloadable_features_on_demand_vhds_no_recreate_stream);
RUNTIME_GUARD(envoy_reloadable_features_on_demand_vhds_require_route_match);
RUNTIME_GUARD(envoy_reloadable_features_orca_accept_unpadded_base64);
RUNTIME_GUARD(envoy_reloadable_features_orca_weight_manager_use_named_metrics_first);
// When enabled, outlier detection counts the streams that one upstream connection close resets with
// ConnectionTermination as one locally originated failure instead of one per stream. Disabled by
// default because success rate and failure percentage detection then lose the failures of the
// other streams, which count only as connect successes in split mode, and in split mode the connect
// success of any later stream to the host resets the consecutive count.
// TODO(#50203): replace the skipped reports with one that each detector counts in its own way,
// so that success rate and failure percentage detection count every stream a lost connection
// resets and in split mode a host whose every connection closes while carrying streams still
// reaches a consecutive local origin failure threshold above 1, then flip to true.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_outlier_detection_count_connection_termination_once);
RUNTIME_GUARD(envoy_reloadable_features_p384_default_ecdh_curves);
RUNTIME_GUARD(envoy_reloadable_features_pqc_default_ecdh_curves);
RUNTIME_GUARD(envoy_reloadable_features_preserve_downstream_keepalive);
RUNTIME_GUARD(envoy_reloadable_features_prometheus_stats_unsorted);
RUNTIME_GUARD(envoy_reloadable_features_propagate_downstream_rst_to_upstream);
RUNTIME_GUARD(envoy_reloadable_features_proxy_protocol_added_tlvs_format_string);
RUNTIME_GUARD(envoy_reloadable_features_proxy_protocol_remove_too_long_tlvs);
RUNTIME_GUARD(envoy_reloadable_features_quic_apply_tls_params);
// TODO(panting): Default to true after ssl fix.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_quic_enable_reset_ssl_after_handshake);
RUNTIME_GUARD(envoy_reloadable_features_quic_hot_restart_time_wait_before_forward);
RUNTIME_GUARD(envoy_reloadable_features_quic_mtls_resumption_disabled_by_default);
RUNTIME_GUARD(envoy_reloadable_features_quic_mtls_server_enabled);
RUNTIME_GUARD(envoy_reloadable_features_quic_report_zero_stream_limit_before_handshake);
// Ignore the automated "remove this flag" issue: we should keep this for 1 year. Confirm with
// @danzh2010 or @RyanTheOptimist before removing.
RUNTIME_GUARD(envoy_reloadable_features_quic_send_server_preferred_address_to_all_clients);
RUNTIME_GUARD(envoy_reloadable_features_quic_support_additional_ecdsa_curves);
RUNTIME_GUARD(envoy_reloadable_features_quic_tls_handshake_stats);
RUNTIME_GUARD(envoy_reloadable_features_quic_upstream_apply_tls_settings);
RUNTIME_GUARD(envoy_reloadable_features_quic_upstream_auto_host_sni);
RUNTIME_GUARD(envoy_reloadable_features_quic_upstream_client_certificates);
RUNTIME_GUARD(envoy_reloadable_features_quic_upstream_reads_fixed_number_packets);
RUNTIME_GUARD(envoy_reloadable_features_quic_validate_headers_only_content_length);
// Enables DEFAULT quota_mode echo validation in GrpcClientImpl (HTTP, network, and thrift).
RUNTIME_GUARD(envoy_reloadable_features_ratelimit_validate_default_quota_mode_echo);
RUNTIME_GUARD(envoy_reloadable_features_rbac_respect_ignore_path_parameters);
// When enabled, RDS updates reuse the deterministic serialized RouteConfiguration bytes computed
// during change detection instead of re-serializing, and skip deep-copying RouteConfiguration
// unless VHDS virtual hosts must be merged. Disable to restore the previous copy and
// re-serialization behavior.
RUNTIME_GUARD(envoy_reloadable_features_rds_reuse_serialized_route_config);
RUNTIME_GUARD(envoy_reloadable_features_re2_use_latin1_mode);
RUNTIME_GUARD(envoy_reloadable_features_release_idle_draining_filter_chains);
// Reports ECONNABORTED as a connection reset. On TLS sockets this takes effect only while
// ssl_socket_report_connection_reset is also true.
RUNTIME_GUARD(envoy_reloadable_features_report_connection_aborted_as_reset);
RUNTIME_GUARD(envoy_reloadable_features_report_load_for_non_zero_stats);
RUNTIME_GUARD(envoy_reloadable_features_response_headers_to_remove_on_1xx);
// On a cluster update, reuse the previous version's transport socket factory for each named
// transport_socket_matches entry whose transport_socket config is unchanged. Disable to build a
// new factory for every entry.
RUNTIME_GUARD(envoy_reloadable_features_reuse_unchanged_transport_socket_factories);
RUNTIME_GUARD(envoy_reloadable_features_router_refresh_transport_and_lb_on_retry);
RUNTIME_GUARD(envoy_reloadable_features_sanitize_html_stats_names);
RUNTIME_GUARD(envoy_reloadable_features_sanitize_upstream_stream_duration_header);
RUNTIME_GUARD(envoy_reloadable_features_scope_upstream_tls_session_cache_by_sni);
RUNTIME_GUARD(envoy_reloadable_features_shadow_policy_inherit_dynamic_metadata);
// Skip firing PrioritySetImpl member update callbacks when batchHostUpdate() performs no
// per-priority host updates. Disable to restore unconditional end-of-batch callbacks (for
// example, connection draining on unchanged EDS pushes with close_connections_on_host_set_change).
RUNTIME_GUARD(envoy_reloadable_features_skip_empty_batch_host_update_callbacks);
RUNTIME_GUARD(envoy_reloadable_features_skip_partition_original_dst_hosts);
RUNTIME_GUARD(envoy_reloadable_features_spiffe_validator_disable_resumption_for_dynamic_trust);
RUNTIME_GUARD(envoy_reloadable_features_spiffe_validator_reject_empty_trust_bundle);
RUNTIME_GUARD(envoy_reloadable_features_spiffe_validator_use_upstream_subject_alt_names);
// Among its effects, reports a lone queued ECONNRESET on a TLS socket as a connection reset, and
// a lone queued ECONNABORTED the same way while report_connection_aborted_as_reset is also true.
RUNTIME_GUARD(envoy_reloadable_features_ssl_socket_report_connection_reset);
RUNTIME_GUARD(envoy_reloadable_features_strip_dotdot_segments_with_parameters);
RUNTIME_GUARD(envoy_reloadable_features_strip_path_parameters_per_segment);
FALSE_RUNTIME_GUARD(envoy_reloadable_features_strip_upgrade_header_on_failed_websocket_upgrades);
RUNTIME_GUARD(envoy_reloadable_features_tap_honor_tap_enabled);
RUNTIME_GUARD(envoy_reloadable_features_tcp_tunnel_allow_upstream_half_close);
RUNTIME_GUARD(envoy_reloadable_features_tcp_upstream_no_error_reset_after_end_stream);
RUNTIME_GUARD(envoy_reloadable_features_test_feature_true);
RUNTIME_GUARD(envoy_reloadable_features_tls_certificate_stats_scope);
RUNTIME_GUARD(envoy_reloadable_features_tls_distinct_unnamed_certificate_names);
RUNTIME_GUARD(envoy_reloadable_features_tls_ecdsa_selection_check_supported_versions);
RUNTIME_GUARD(envoy_reloadable_features_tls_inspector_enforce_client_tls_version);
RUNTIME_GUARD(envoy_reloadable_features_tls_session_context_id_covers_client_validation);
RUNTIME_GUARD(envoy_reloadable_features_tls_sni_mapper_validate_hostname);
RUNTIME_GUARD(envoy_reloadable_features_udp_hot_restart_session_handoff);
RUNTIME_GUARD(envoy_reloadable_features_udp_send_zero_length_datagrams);
RUNTIME_GUARD(envoy_reloadable_features_udp_set_do_not_fragment);
RUNTIME_GUARD(envoy_reloadable_features_uhv_allow_malformed_url_encoding);
RUNTIME_GUARD(envoy_reloadable_features_unambiguous_tls_session_context_id);
RUNTIME_GUARD(envoy_reloadable_features_unified_mux);
RUNTIME_GUARD(envoy_reloadable_features_upstream_bind_config_fix_port_exhaustion);
// When enabled, local replies from upstream HTTP filters traverse upstream encoder filters and the
// router, where they can be retried. Downstream local_reply_config rules and downstream
// onLocalReply() callbacks do not run for them.
RUNTIME_GUARD(envoy_reloadable_features_upstream_filter_local_reply_via_upstream_filter_chain);
// When enabled, downstream and upstream watermarks propagate through UpstreamFilterManager to
// subscribed upstream HTTP filters, deferred downstream high watermarks flush after response
// selection in the router, and UpstreamCodecFilter exclusively owns upstream readDisable() calls
// and paused/resumed reading counters.
RUNTIME_GUARD(envoy_reloadable_features_upstream_filter_manager_watermark_propagation);
RUNTIME_GUARD(envoy_reloadable_features_upstream_http_filters_correct_stats_prefix);
RUNTIME_GUARD(envoy_reloadable_features_uri_template_mixed_variable_literals);
RUNTIME_GUARD(envoy_reloadable_features_use_canonical_suffix_for_quic_brokenness);
// Decide connection drain-close (HCM, TCP proxy, and the Mongo, Redis, Thrift and generic proxies)
// from the connection-level drain notification (Network::Connection::onDrain()) instead of by
// polling the listener DrainDecision. Latched per connection when the network filter is created.
RUNTIME_GUARD(envoy_reloadable_features_use_connection_event_drain);
RUNTIME_GUARD(envoy_reloadable_features_use_response_decoder_handle);
// Give the HTTP filters of the HTTP connection manager the 'http.<stat_prefix>.' scope of the
// connection manager as the stats prefix scope of their factory context, so that the stats prefix
// they read is empty, instead of passing that prefix as a string and relying on every filter to
// prepend it to its stat names itself.
RUNTIME_GUARD(envoy_reloadable_features_use_stats_prefix_scope_for_http_filter);
// When enabled, user-space sockets drain any pending received data before returning ECONNRESET
// after an abortive close from the peer. Disable to return ECONNRESET immediately.
RUNTIME_GUARD(envoy_reloadable_features_user_space_socket_read_pending_data_before_rst);
// When enabled, PreviousPrioritiesRetryPriorityFactory validates its config once at config-load
// time instead of downcasting and validating on every request on the data path. Disable to restore
// the legacy deferred validation behavior.
RUNTIME_GUARD(envoy_reloadable_features_validate_retry_priority_config_at_load);
// When an on-demand VHDS request asks for an alias the server has already answered (including
// with an empty resource meaning the virtual host doesn't exist), answer it from the published
// route configuration instead of sending another VHDS request and waiting for the response.
RUNTIME_GUARD(envoy_reloadable_features_vhds_answered_alias_cache);
RUNTIME_GUARD(envoy_reloadable_features_vhds_overrides_rds_virtual_hosts_with_same_name);
// Create a tracing span for the HTTP and gRPC calls made by Wasm filters.
RUNTIME_GUARD(envoy_reloadable_features_wasm_emit_client_span);
RUNTIME_GUARD(envoy_reloadable_features_xds_continue_on_watch_update_error);
RUNTIME_GUARD(envoy_reloadable_features_xds_failover_to_primary_enabled);
// When a never-notified SDS watch is added for a secret name that another watch on the same mux
// already subscribes to, replay the last delivered secret to the new watch instead of waiting for
// the server to resend it.
RUNTIME_GUARD(envoy_reloadable_features_xds_replay_cached_resources);
// This is only needed if sharing c-ares query cache across dns clusters.
// Disabled by default for now to prevent behavior changes.
FALSE_RUNTIME_GUARD(envoy_restart_features_shared_cares_dns_resolver);
RUNTIME_GUARD(envoy_reloadable_features_zipkin_preserve_b3_single_header_format);
RUNTIME_GUARD(envoy_reloadable_features_zstd_compressor_flush);
RUNTIME_GUARD(envoy_restart_features_defer_worker_routing_init);
// When true (and the stats config carries no custom tags extraction rules), the stats store uses
// the explicit-tags scope logic that propagates scope-level tags onto every stat instead of
// re-parsing the flat stat name. Evaluated once at startup, before the runtime loader exists, so
// it can ONLY be overridden by the static layers of the bootstrap `layered_runtime`; disk, admin
// and RTDS layers have no effect on it.
RUNTIME_GUARD(envoy_restart_features_enable_stats_explicit_tags);
RUNTIME_GUARD(envoy_restart_features_freeze_restart_features);
// When enabled, which is the default, the transport socket match counter of a cluster is named
// cluster.<name>.transport_socket.<match_name>.match_total, with the match name extracted as the
// envoy.transport_socket_match tag. Disable to restore the previous name,
// cluster.<name>.<match_name>.total_match_count.
RUNTIME_GUARD(envoy_restart_features_transport_socket_match_stats);
RUNTIME_GUARD(envoy_restart_features_worker_threads_watchdog_fix);
// The unified xDS mux tracks a subscription to every resource of a type as the "*" wildcard
// instead of an empty interest. Read when each unified xDS mux is created.
RUNTIME_GUARD(envoy_restart_features_xds_explicit_wildcard_interest);
// Delta xDS treats a non-xdstp "<prefix>/*" resource name as a single-level glob collection
// subscription. Read when each WatchMap and delta subscription state is created.
RUNTIME_GUARD(envoy_restart_features_xds_prefix_glob_subscription);
// Begin false flags. Most of them should come with a TODO to flip true.

// Opt in to reverse-tunnel listener drain handling and responder exclusion of draining nodes.
// TODO: flip to true after operators have validated the new drain behavior.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_reverse_tunnel_listener_drain);
// Sentinel and test flag.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_test_feature_false);
// Test flag.
FALSE_RUNTIME_GUARD(envoy_restart_features_test_feature);
FALSE_RUNTIME_GUARD(envoy_reloadable_features_srds_partial_acceptance);
// TODO: Flip to true after sufficient testing to enable formatter support for rate limit action
// descriptor_value fields by default.
FALSE_RUNTIME_GUARD(
    envoy_reloadable_features_enable_formatter_for_ratelimit_action_descriptor_value);
// OAuth2 filter cookie encryption: when true, encrypt() emits AES-256-GCM ciphertexts with a
// "gcm." marker; when false (the default), it emits the legacy AES-256-CBC format with no
// marker. The default is false so that newly upgraded instances stay wire-compatible with
// older instances during a rolling upgrade. Operators must flip this flag to true (cluster-wide,
// after the rollout is complete) to be protected against CVE-2026-47775.
// TODO: flip the default to true and remove the flag once the migration window has elapsed.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_oauth2_use_gcm_encryption);
// Used to track if runtime is initialized.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_runtime_initialized);
// TODO(alyssawilk, renjietang) figure out what to do with this for optimal defaults
#if defined(__ANDROID_API__)
ABSL_FLAG(bool, envoy_reloadable_features_always_use_v6, true, "");
#else
FALSE_RUNTIME_GUARD(envoy_reloadable_features_always_use_v6);
#endif
// TODO(vikaschoudhary16) flip this to true only after all the
// TcpProxy::Filter::HttpStreamDecoderFilterCallbacks are implemented or commented as unnecessary
FALSE_RUNTIME_GUARD(envoy_restart_features_upstream_http_filters_with_tcp_proxy);
// TODO(danzh) false deprecate it once QUICHE has its own enable/disable flag.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_quic_reject_all);
// TODO(doogie): Flip to true once QUIC session ticket support is stable.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_quic_session_ticket_support);
// TODO(#10646) change to true when UHV is sufficiently tested
// For more information about Universal Header Validation, please see
// https://github.com/envoyproxy/envoy/issues/10646
FALSE_RUNTIME_GUARD(envoy_reloadable_features_enable_universal_header_validator);
// TODO(alyssar) evaluate and either make this a config knob or remove.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_reresolve_null_addresses);
// TODO(alyssar) evaluate and either make this a config knob or remove.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_reresolve_if_no_connections);
// Restart flag because it controls SSL_CTX setup in OnNewSslCtx, which runs
// once per QUIC listener at init time.
FALSE_RUNTIME_GUARD(envoy_restart_features_quic_keylog_support);
// TODO(adisuissa): flip to true after this is out of alpha mode.
FALSE_RUNTIME_GUARD(envoy_restart_features_xds_failover_support);
// TODO(abeyad): evaluate and either make this a config knob or remove.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_dns_cache_set_ip_version_to_remove);
// TODO(fredyw): evaluate and either make this a config knob or remove.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_quic_no_tcp_delay);
// WebTransport over HTTP/3 is opt-in while it stabilizes. When disabled (the default), the QUIC
// client and server sessions advertise no WebTransport versions, so WebTransport is never
// negotiated (SupportsWebTransport() stays false).
FALSE_RUNTIME_GUARD(envoy_reloadable_features_quic_support_web_transport);
// TODO(danzh) re-enable it when the issue of preferring TCP over v6 rather than QUIC over v4 is
// fixed.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_http3_happy_eyeballs);
// TODO(abeyad): Evaluate and make this a config knob or remove.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_use_canonical_suffix_for_srtt);
// TODO(abeyad): Evaluate and make this a config knob or remove.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_use_canonical_suffix_for_initial_rtt_estimate);
// TODO(abeyad): Flip to true after prod testing. Advanced filtering applies to all IP reserved
// range addresses.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_mobile_ipv6_probe_advanced_filtering);
// TODO(botengyao): flip to true after canarying the feature internally without problems.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_connection_close_through_filter_manager);
// TODO(adisuissa): flip to true after all xDS types use the new subscription
// method, and this is tested extensively.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_xdstp_based_config_singleton_subscriptions);
// TODO(yanjunxiang-google): flip both flow control runtime flags to true after canarying
// the feature internally. To safely enable downstream flow control to push-back sidestream,
// both flags must be set to True simultaneously
FALSE_RUNTIME_GUARD(envoy_reloadable_features_async_client_downstream_flow_control2);
FALSE_RUNTIME_GUARD(envoy_reloadable_features_grpc_side_stream_flow_control_3);
// TODO(abeyad): Flip to true after prod testing.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_disable_quic_rx_queue_overflow_socket_options);
// TODO(abeyad): Flip to true after prod testing.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_disable_quic_ip_packet_info_socket_options);
// When enabled, the admin filter returns to the event loop between the chunks of a response.
// TODO(wbpcode): flip to true after prod testing.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_admin_filter_yield_between_chunks);

// A flag to set the maximum TLS version for google_grpc client to TLS1.2, when needed for
// compliance restrictions.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_google_grpc_disable_tls_13);

// TODO(jwendell): Flip to true to make gRPC timeout responses return DEADLINE_EXCEEDED
// instead of UNAVAILABLE.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_grpc_timeout_returns_deadline_exceeded);

FALSE_RUNTIME_GUARD(envoy_reloadable_features_getaddrinfo_no_ai_flags);

// Flag to remove legacy route formatter support in header parser
// Flip to true after two release periods.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_remove_legacy_route_formatter);

// Force a local reply from upstream envoy for reverse connections.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_reverse_conn_force_local_reply);
// RELEASE_ASSERT when upstream stream detects UAF of downstream response decoder instance.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_abort_when_accessing_dead_decoder);
// TODO(pradeepcrao): Create a config option to enable this instead after
// testing.
FALSE_RUNTIME_GUARD(envoy_restart_features_use_cached_grpc_client_for_xds);
// Runtime guard to revert back to old non-RFC-compliant CONNECT behavior without Host header.
// TODO(vinaykul): Drop this false-runtime-guard when deemed safe with RFC 9110 compliant CONNECT.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_http_11_proxy_connect_legacy_format);
// TODO(tsaarni): Flip to true after prod testing or remove.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_fixed_heap_use_allocated);
// Flip back to true once performance aligns with nghttp2 and
// https://github.com/envoyproxy/envoy/issues/40070 is resolved.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_http2_use_oghttp2);

FALSE_RUNTIME_GUARD(envoy_reloadable_features_least_request_lb_count_pending_requests);
// Skip visiting the hosts of clusters without load to report in the LRS client, and mark the
// host load updates that this relies on, see HostLoadUpdates in envoy/upstream/upstream.h.
// A restart feature, as the data plane, which marks the updates, and the LRS client, which skips
// the clusters without any, must agree. The cluster bookkeeping of the LRS client, which was
// reworked in #49353, is not guarded.
// TODO(pradeepcrao): Flip to true after prod testing.
FALSE_RUNTIME_GUARD(envoy_restart_features_lrs_skip_idle_clusters);
// When enabled, dynamic modules metrics will be registered as custom stat namespaces, causing
// the namespace prefix to be stripped from prometheus output and no envoy_ prefix added.
// This is the legacy behavior. When disabled which is the default, metrics appear with the
// standard envoy_ prefix followed by the namespace.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_dynamic_modules_strip_custom_stat_prefix);
// TODO(haoyuewang): Flip true after prod testing.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_quic_disable_data_read_immediately);
// TODO(yavlasov): Flip to true after prod testing.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_strict_chunk_parsing);

// Delay route selection in tcp_proxy until just before the upstream connection is established
FALSE_RUNTIME_GUARD(envoy_reloadable_features_tcp_proxy_delay_route_selection);

// Enable histograms of HTTP/2 header sizes, including cookie size.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_http2_record_histograms);

// TODO(stephenamar-db): remove in favor of CommonTlsContext.certificate_compression.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_tls_certificate_compression_brotli);

// When an on-demand cluster discovery asks for a cluster its config source has already answered
// as missing, answer the request immediately from that remembered answer instead of starting
// another discovery and waiting for the response or the discovery timeout.
// TODO(wbpcode): flip to true after deployments have had a few releases to adopt the behavior
// change.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_odcds_missing_cluster_cache);

// Selects TLS certificates by the type and size of their keys.
// TODO(ggreenway): flip to true once the order of key preference is configurable and QUIC passes
// the ClientHello to certificate selection. See https://github.com/envoyproxy/envoy/issues/49895.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_tls_certificate_key_preference);

// When enabled, Envoy Mobile restarts the DNS cache when the default network becomes available
// again.
FALSE_RUNTIME_GUARD(envoy_reloadable_features_mobile_restart_dns_cache_on_network_available);

// Block of non-boolean flags. Use of int flags is deprecated. Do not add more.
ABSL_FLAG(uint64_t, re2_max_program_size_error_level, 100, ""); // NOLINT
ABSL_FLAG(uint64_t, re2_max_program_size_warn_level,            // NOLINT
          std::numeric_limits<uint32_t>::max(), "");            // NOLINT

// Define all breaking changes flags as Envoy reloadable features.
#define ENABLED_BREAKING_CHANGE_TO_RUNTIME(name) RUNTIME_GUARD(envoy_reloadable_features_##name)
#define DISABLED_BREAKING_CHANGE_TO_RUNTIME(name)                                                  \
  FALSE_RUNTIME_GUARD(envoy_reloadable_features_##name)
ALL_BREAKING_CHANGES(ENABLED_BREAKING_CHANGE_TO_RUNTIME, DISABLED_BREAKING_CHANGE_TO_RUNTIME);

namespace Envoy {
namespace Runtime {
namespace {

std::string swapPrefix(std::string name) {
  return absl::StrReplaceAll(name, {{"envoy_", "envoy."}, {"features_", "features."}});
}

} // namespace

RuntimeFeatures::RuntimeFeatures() {
  absl::flat_hash_map<absl::string_view, absl::CommandLineFlag*> flags = absl::GetAllFlags();
  for (auto& it : flags) {
    absl::string_view name = it.second->Name();
    if ((!absl::StartsWith(name, "envoy_reloadable_features_") &&
         !absl::StartsWith(name, "envoy_restart_features_")) ||
        !it.second->TryGet<bool>().has_value()) {
      continue;
    }
    std::string envoy_name = swapPrefix(std::string(name));
    all_features_.emplace(envoy_name, it.second);
  }
}

absl::CommandLineFlag* RuntimeFeatures::getFlag(absl::string_view feature) const {
  auto it = all_features_.find(feature);
  if (it == all_features_.end()) {
    return nullptr;
  }
  return it->second;
}

bool hasRuntimePrefix(absl::string_view feature) {
  // Track Envoy reloadable and restart features, excluding synthetic QUIC flags
  // which are not tracked in the list below.
  return (absl::StartsWith(feature, "envoy.reloadable_features.") &&
          !absl::StartsWith(feature, "envoy.reloadable_features.FLAGS_envoy_quic")) ||
         absl::StartsWith(feature, "envoy.restart_features.");
}

bool isRuntimeFeature(absl::string_view feature) {
  return RuntimeFeaturesDefaults::get().getFlag(feature) != nullptr;
}

bool isRestartFeature(absl::string_view feature) {
  return absl::StartsWith(feature, "envoy.restart_features.") && isRuntimeFeature(feature);
}

bool isLegacyRuntimeFeature(absl::string_view feature) {
  return feature == Http::MaxRequestHeadersCountOverrideKey ||
         feature == Http::MaxResponseHeadersCountOverrideKey ||
         feature == Http::MaxRequestHeadersSizeOverrideKey ||
         feature == Http::MaxResponseHeadersSizeOverrideKey;
}

bool runtimeFeatureEnabled(absl::string_view feature) {
  return runtimeFeatureEnabled(RuntimeFeaturesDefaults::get().getFlag(feature), feature);
}

bool runtimeFeatureEnabled(absl::CommandLineFlag* flag, absl::string_view feature) {
  if (flag == nullptr) {
    IS_ENVOY_BUG(absl::StrCat("Unable to find runtime feature ", feature));
    return false;
  }
  // We validate in map creation that the flag is a boolean.
  return flag->TryGet<bool>().value();
}

uint64_t getInteger(absl::string_view feature, uint64_t default_value) {
  // DO NOT ADD MORE FLAGS HERE. This function deprecated.
  if (absl::StartsWith(feature, "re2.")) {
    if (feature == "re2.max_program_size.error_level") {
      return absl::GetFlag(FLAGS_re2_max_program_size_error_level);
    } else if (feature == "re2.max_program_size.warn_level") {
      return absl::GetFlag(FLAGS_re2_max_program_size_warn_level);
    }
  }
  IS_ENVOY_BUG(absl::StrCat("requested an unsupported integer ", feature));
  return default_value;
}

void markRuntimeInitialized() {
  maybeSetRuntimeGuard("envoy.reloadable_features.runtime_initialized", true);
}

bool isRuntimeInitialized() {
  return runtimeFeatureEnabled("envoy.reloadable_features.runtime_initialized");
}

void maybeSetRuntimeGuard(absl::string_view name, bool value) {
  absl::CommandLineFlag* flag = RuntimeFeaturesDefaults::get().getFlag(name);
  if (flag == nullptr) {
    IS_ENVOY_BUG(absl::StrCat("Unable to find runtime feature ", name));
    return;
  }
  std::string err;
  flag->ParseFrom(value ? "true" : "false", &err);
}

void maybeSetDeprecatedInts(absl::string_view name, uint32_t value) {
  if (!absl::StartsWith(name, "envoy.") && !absl::StartsWith(name, "re2.")) {
    return;
  }

  // DO NOT ADD MORE FLAGS HERE. This function deprecated.
  else if (name == "re2.max_program_size.error_level") {
    absl::SetFlag(&FLAGS_re2_max_program_size_error_level, value);
  } else if (name == "re2.max_program_size.warn_level") {
    absl::SetFlag(&FLAGS_re2_max_program_size_warn_level, value);
  }
}

} // namespace Runtime
} // namespace Envoy

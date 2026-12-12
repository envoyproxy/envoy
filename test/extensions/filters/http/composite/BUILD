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
    name = "filter_test",
    srcs = ["filter_test.cc"],
    extension_names = ["envoy.filters.http.composite"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/common:cleanup_lib",
        "//source/common/http:header_map_lib",
        "//source/common/http/matching:data_impl_lib",
        "//source/common/matcher:matcher_lib",
        "//source/extensions/filters/http/composite:config",
        "//source/extensions/filters/http/composite:filter_lib",
        "//source/extensions/filters/http/fault:config",
        "//source/extensions/filters/http/fault:fault_filter_lib",
        "//test/integration/filters:set_response_code_filter_lib",
        "//test/mocks/access_log:access_log_mocks",
        "//test/mocks/buffer:buffer_mocks",
        "//test/mocks/event:event_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:registry_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
    ],
)

envoy_extension_cc_test(
    name = "composite_filter_integration_test",
    size = "large",
    srcs = ["composite_filter_integration_test.cc"],
    extension_names = ["envoy.filters.http.composite"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    shard_count = 6,
    deps = [
        "//source/common/http:header_map_lib",
        "//source/extensions/filters/http/composite:config",
        "//source/extensions/filters/http/composite:filter_lib",
        "//source/extensions/filters/http/match_delegate:config",
        "//test/common/grpc:grpc_client_integration_lib",
        "//test/common/http:common_lib",
        "//test/integration:http_integration_lib",
        "//test/integration/filters:add_header_filter_config_lib",
        "//test/integration/filters:local_reply_during_encoding_filter_lib",
        "//test/integration/filters:server_factory_context_filter_config_proto_cc_proto",
        "//test/integration/filters:server_factory_context_filter_lib",
        "//test/integration/filters:set_response_code_filter_config_proto_cc_proto",
        "//test/integration/filters:set_response_code_filter_lib",
        "//test/integration/filters:stop_in_headers_continue_in_data_filter_lib",
        "//test/integration/filters:stop_iteration_and_continue",
        "//test/proto:helloworld_proto_cc_proto",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/common/matching/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/composite/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
        "@envoy_api//envoy/type/matcher/v3:pkg_cc_proto",
        "@xds//xds/type/matcher/v3:pkg_cc_proto",
    ],
)

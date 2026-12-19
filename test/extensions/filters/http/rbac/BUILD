load(
    "//bazel:envoy_build_system.bzl",
    "envoy_package",
    "envoy_proto_library",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_benchmark_test",
    "envoy_extension_cc_benchmark_binary",
    "envoy_extension_cc_fuzz_test",
    "envoy_extension_cc_mock",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    extension_names = ["envoy.filters.http.rbac"],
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
    tags = ["skip_on_windows"],
    deps = [
        "//source/extensions/filters/http/rbac:config",
        "//source/extensions/matching/network/common:inputs_lib",
        "//test/extensions/filters/common/rbac:extension_input_lib",
        "//test/mocks/server:factory_context_mocks",
        "@envoy_api//envoy/config/rbac/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/rbac/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "rbac_filter_test",
    srcs = ["rbac_filter_test.cc"],
    extension_names = ["envoy.filters.http.rbac"],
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
    tags = ["skip_on_windows"],
    deps = [
        "//source/extensions/common/matcher:ip_range_matcher_lib",
        "//source/extensions/common/matcher:matcher_lib",
        "//source/extensions/filters/common/rbac:utility_lib",
        "//source/extensions/filters/http/rbac:rbac_filter_lib",
        "//source/extensions/matching/http/cel_input:cel_input_lib",
        "//source/extensions/matching/input_matchers/cel_matcher:config",
        "//source/extensions/matching/input_matchers/ip:config",
        "//source/extensions/matching/network/common:inputs_lib",
        "//test/extensions/filters/common/rbac:engine_mocks",
        "//test/extensions/filters/common/rbac:extension_input_lib",
        "//test/extensions/filters/http/rbac:route_config_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/strings",
        "@envoy_api//envoy/config/rbac/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/rbac/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/matching/common_inputs/network/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/rbac/matchers/upstream_ip_port/v3:pkg_cc_proto",
        "@envoy_api//envoy/type/matcher/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_benchmark_binary(
    name = "rbac_filter_speed_test",
    srcs = ["rbac_filter_speed_test.cc"],
    extension_names = ["envoy.filters.http.rbac"],
    rbe_pool = {
        "build": "linux_x64_small",
        "link": "linux_x64_small",
    },
    deps = [
        "//source/common/http:header_map_lib",
        "//source/common/protobuf:message_validator_lib",
        "//source/common/router:config_lib",
        "//source/common/stream_info:stream_info_lib",
        "//source/extensions/filters/http/rbac:config",
        "//source/extensions/filters/http/rbac:rbac_filter_lib",
        "//test/common/stats:stat_test_utility_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:test_time_lib",
        "//test/test_common:utility_lib",
        "@benchmark",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/rbac/v3:pkg_cc_proto",
    ],
)

envoy_extension_benchmark_test(
    name = "rbac_filter_speed_test_benchmark_test",
    benchmark_binary = "rbac_filter_speed_test",
    extension_names = ["envoy.filters.http.rbac"],
)

envoy_extension_cc_test(
    name = "rbac_filter_integration_test",
    size = "large",
    srcs = ["rbac_filter_integration_test.cc"],
    extension_names = ["envoy.filters.http.rbac"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    shard_count = 3,
    tags = ["skip_on_windows"],
    deps = [
        "//source/common/runtime:runtime_features_lib",
        "//source/common/stats:thread_local_store_lib",
        "//source/extensions/clusters/dynamic_forward_proxy:cluster",
        "//source/extensions/common/matcher:ip_range_matcher_lib",
        "//source/extensions/common/matcher:matcher_lib",
        "//source/extensions/filters/http/dynamic_forward_proxy:config",
        "//source/extensions/filters/http/header_to_metadata:config",
        "//source/extensions/filters/http/rbac:config",
        "//source/extensions/filters/http/set_filter_state:config",
        "//source/extensions/key_value/file_based:config_lib",
        "//source/extensions/matching/http/cel_input:cel_input_lib",
        "//source/extensions/matching/input_matchers/cel_matcher:config",
        "//source/extensions/matching/input_matchers/ip:config",
        "//source/extensions/matching/network/common:inputs_lib",
        "//source/extensions/network/dns_resolver/getaddrinfo:config",
        "//test/config:utility_lib",
        "//test/integration:http_protocol_integration_lib",
        "@envoy_api//envoy/extensions/filters/http/rbac/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "string_functions_integration_test",
    size = "large",
    srcs = ["string_functions_integration_test.cc"],
    extension_names = [
        "envoy.filters.http.rbac",
        "envoy.bootstrap.cel",
    ],
    rbe_pool = "linux_x64_small",
    tags = ["skip_on_windows"],
    deps = [
        "//source/extensions/bootstrap/cel:config",
        "//source/extensions/filters/common/expr:evaluator_lib",
        "//source/extensions/filters/http/rbac:config",
        "//test/integration:http_protocol_integration_lib",
        "@envoy_api//envoy/extensions/filters/http/rbac/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_mock(
    name = "route_config_mocks",
    hdrs = ["mocks.h"],
    extension_names = ["envoy.filters.http.rbac"],
    tags = ["skip_on_windows"],
    deps = [
        "//source/extensions/filters/common/rbac:utility_lib",
        "//source/extensions/filters/http/rbac:rbac_filter_lib",
        "@envoy_api//envoy/extensions/filters/http/rbac/v3:pkg_cc_proto",
    ],
)

envoy_proto_library(
    name = "rbac_filter_fuzz_proto",
    srcs = ["rbac_filter_fuzz.proto"],
    deps = [
        "//test/fuzz:common_proto",
        "@envoy_api//envoy/extensions/filters/http/rbac/v3:pkg",
    ],
)

envoy_extension_cc_fuzz_test(
    name = "rbac_filter_fuzz_test",
    srcs = ["rbac_filter_fuzz_test.cc"],
    corpus = "rbac_filter_corpus",
    extension_names = ["envoy.filters.http.rbac"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "tsan": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
        "fuzz_coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_large",
        },
    },
    deps = [
        ":rbac_filter_fuzz_proto_cc_proto",
        "//source/common/buffer:buffer_lib",
        "//source/extensions/filters/http/rbac:rbac_filter_lib",
        "//test/extensions/filters/http/common/fuzz:http_filter_fuzzer_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "@envoy_api//envoy/extensions/filters/http/rbac/v3:pkg_cc_proto",
    ],
)

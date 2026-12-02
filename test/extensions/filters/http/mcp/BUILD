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
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_test(
    name = "mcp_filter_test",
    srcs = ["mcp_filter_test.cc"],
    extension_names = ["envoy.filters.http.mcp"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/extensions/filters/common/mcp:filter_state_lib",
        "//source/extensions/filters/http/mcp:mcp_filter_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/server:factory_context_mocks",
    ],
)

envoy_extension_cc_test(
    name = "mcp_json_parser_test",
    srcs = ["mcp_json_parser_test.cc"],
    extension_names = ["envoy.filters.http.mcp"],
    rbe_pool = {"coverage": {"link": "linux_x64_small"}},
    deps = [
        "//source/extensions/filters/http/mcp:mcp_json_parser_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/test_common:status_utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "mcp_filter_integration_test",
    srcs = ["mcp_filter_integration_test.cc"],
    extension_names = ["envoy.filters.http.mcp"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/common/protobuf:utility_lib",
        "//source/extensions/filters/http/mcp:config",
        "//test/integration:fake_access_log_lib",
        "//test/integration:http_integration_lib",
        "//test/test_common:registry_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/filters/http/mcp/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    extension_names = ["envoy.filters.http.mcp"],
    rbe_pool = {
        "default": {
            "build": "linux_x64_small",
            "test": "linux_x64_medium",
        },
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
            "test": "linux_x64_medium",
        },
    },
    deps = [
        "//source/extensions/filters/http/mcp:config",
        "//test/mocks/server:factory_context_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_benchmark_binary(
    name = "mcp_filter_benchmark",
    srcs = ["mcp_filter_benchmark.cc"],
    extension_names = ["envoy.filters.http.mcp"],
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/common/memory:stats_lib",
        "//source/extensions/filters/http/mcp:mcp_filter_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/strings",
        "@benchmark",
        "@envoy_api//envoy/extensions/filters/http/mcp/v3:pkg_cc_proto",
    ],
)

envoy_extension_benchmark_test(
    name = "mcp_filter_benchmark_test",
    benchmark_binary = "mcp_filter_benchmark",
    extension_names = ["envoy.filters.http.mcp"],
)

envoy_extension_cc_fuzz_test(
    name = "mcp_parser_fuzz_test",
    srcs = ["mcp_parser_fuzz_test.cc"],
    corpus = "mcp_parser_corpus",
    extension_names = ["envoy.filters.http.mcp"],
    deps = [
        "//source/extensions/filters/http/mcp:mcp_json_parser_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_proto_library(
    name = "mcp_filter_fuzz_proto",
    srcs = ["mcp_filter_fuzz.proto"],
    deps = [
        "//test/fuzz:common_proto",
        "@envoy_api//envoy/extensions/filters/http/mcp/v3:pkg",
    ],
)

envoy_extension_cc_fuzz_test(
    name = "mcp_filter_fuzz_test",
    srcs = ["mcp_filter_fuzz_test.cc"],
    corpus = "mcp_filter_corpus",
    extension_names = ["envoy.filters.http.mcp"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "fuzz_coverage": {"link": "linux_x64_small"},
    },
    deps = [
        ":mcp_filter_fuzz_proto_cc_proto",
        "//source/common/common:base64_lib",
        "//source/common/http:headers_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/common/stream_info:filter_state_lib",
        "//source/extensions/filters/http/mcp:mcp_filter_lib",
        "//test/extensions/filters/http/common/fuzz:http_filter_fuzzer_lib",
        "//test/fuzz:utility_lib",
        "//test/mocks/http:http_mocks",
        "//test/test_common:utility_lib",
        "@nlohmann_json//:json",
    ],
)

load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_test_library",
    "envoy_package",
    "envoy_proto_library",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_benchmark_test",
    "envoy_extension_cc_benchmark_binary",
    "envoy_extension_cc_fuzz_test",
    "envoy_extension_cc_test",
    "envoy_extension_cc_test_library",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_test_library(
    name = "http_filter_test_base_lib",
    hdrs = ["http_filter_test_base.h"],
    extension_names = ["envoy.filters.http.ext_authz"],
    deps = [
        "//envoy/common:optref_lib",
        "//envoy/http:filter_interface",
        "//envoy/http:metadata_interface",
        "//envoy/http:query_params_interface",
        "//envoy/network:address_interface",
        "//envoy/network:connection_interface",
        "//envoy/stats:scope_interface",
        "//envoy/stream_info:stream_info_interface",
        "//envoy/tracing:trace_driver_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/http:headers_lib",
        "//source/common/network:address_lib",
        "//source/common/protobuf",
        "//source/extensions/filters/common/ext_authz:ext_authz_interface",
        "//source/extensions/filters/http/ext_authz",
        "//test/extensions/filters/common/ext_authz:ext_authz_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:connection_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stats:stats_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/filters/http/ext_authz/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/auth/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "ext_authz_cache_test",
    srcs = ["ext_authz_cache_test.cc"],
    extension_names = ["envoy.filters.http.ext_authz"],
    deps = [
        ":http_filter_test_base_lib",
        "//envoy/registry",
        "//source/extensions/filters/http/ext_authz",
        "//source/extensions/filters/http/ext_authz:auth_cache_interface",
        "//test/mocks/grpc:grpc_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/test_common:registry_lib",
        "//test/test_common:status_utility_lib",
        "@envoy_api//envoy/extensions/filters/http/ext_authz/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "ext_authz_test",
    srcs = ["ext_authz_test.cc"],
    extension_names = ["envoy.filters.http.ext_authz"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "gcc": {"build": "linux_x64_large"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    shard_count = 4,
    deps = [
        ":http_filter_test_base_lib",
        "//envoy/http:codes_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/common:empty_string",
        "//source/common/http:context_lib",
        "//source/common/http:headers_lib",
        "//source/common/json:json_loader_lib",
        "//source/common/network:address_lib",
        "//source/common/protobuf:utility_lib",
        "//source/extensions/filters/common/ext_authz:ext_authz_grpc_lib",
        "//source/extensions/filters/http/ext_authz",
        "//test/extensions/filters/common/ext_authz:ext_authz_mocks",
        "//test/mocks/buffer:buffer_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/proto:helloworld_proto_cc_proto",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/ext_authz/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/auth/v3:pkg_cc_proto",
        "@envoy_api//envoy/type/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "ext_authz_filter_test",
    srcs = ["ext_authz_filter_test.cc"],
    extension_names = ["envoy.filters.http.ext_authz"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        ":http_filter_test_base_lib",
        "//envoy/http:codes_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/common:empty_string",
        "//source/common/http:context_lib",
        "//source/common/http:headers_lib",
        "//source/common/json:json_loader_lib",
        "//source/common/network:address_lib",
        "//source/common/protobuf:utility_lib",
        "//source/extensions/filters/common/ext_authz:ext_authz_grpc_lib",
        "//source/extensions/filters/http/ext_authz",
        "//test/extensions/filters/common/ext_authz:ext_authz_mocks",
        "//test/mocks/buffer:buffer_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/proto:helloworld_proto_cc_proto",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/ext_authz/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/auth/v3:pkg_cc_proto",
        "@envoy_api//envoy/type/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    extension_names = ["envoy.filters.http.ext_authz"],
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
        "//source/common/grpc:async_client_manager_lib",
        "//source/common/network:address_lib",
        "//source/common/thread_local:thread_local_lib",
        "//source/extensions/filters/http/ext_authz:config",
        "//test/mocks/server:factory_context_mocks",
        "//test/test_common:real_threads_test_helper_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "@envoy_api//envoy/config/bootstrap/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/ext_authz/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "ext_authz_cache_integration_test",
    srcs = ["ext_authz_cache_integration_test.cc"],
    extension_names = [
        "envoy.filters.http.ext_authz",
        "envoy.http.ext_authz.cache.local",
    ],
    rbe_pool = {"default": {"build": "linux_x64_small"}},
    deps = [
        "//source/extensions/filters/http/ext_authz:config",
        "//source/extensions/http/ext_authz/cache/local:config",
        "//test/common/grpc:grpc_client_integration_lib",
        "//test/integration:http_integration_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/bootstrap/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/ext_authz/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/auth/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "ext_authz_integration_test",
    srcs = ["ext_authz_integration_test.cc"],
    data = ["ext_authz.yaml"],
    extension_names = ["envoy.filters.http.ext_authz"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "cto": {"build": "default"},
        "openssl": {
            "build": "default",
            "link": "linux_x64_small",
        },
        "coverage": {
            "build": "default",
            "link": "linux_x64_large",
        },
        "tsan": {
            "build": "default",
            "link": "linux_x64_small",
        },
    },
    shard_count = 8,
    deps = [
        ":ext_authz_fuzz_proto_cc_proto",
        ":logging_test_filter_lib",
        "//source/common/config:well_known_names",
        "//source/extensions/clusters/dns:dns_cluster_lib",
        "//source/extensions/filters/http/ext_authz:config",
        "//source/extensions/filters/http/lua:config",
        "//source/extensions/filters/http/match_delegate:config",
        "//source/extensions/listener_managers/validation_listener_manager:validation_listener_manager_lib",
        "//source/extensions/matching/http/metadata_input:metadata_input_lib",
        "//source/extensions/matching/input_matchers/metadata:config",
        "//source/extensions/network/dns_resolver/getaddrinfo:config",
        "//source/server/config_validation:server_lib",
        "//test/integration:http_integration_lib",
        "//test/integration:utility_lib",
        "//test/mocks/server:options_mocks",
        "//test/test_common:file_system_for_test_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/bootstrap/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/listener/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/common/matching/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/common/matcher/action/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/ext_authz/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/matching/common_inputs/network/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/matching/input_matchers/metadata/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/auth/v3:pkg_cc_proto",
    ],
)

envoy_proto_library(
    name = "ext_authz_fuzz_proto",
    srcs = ["ext_authz_fuzz.proto"],
    deps = [
        "//test/fuzz:common_proto",
        "@envoy_api//envoy/config/core/v3:pkg",
        "@envoy_api//envoy/extensions/filters/http/ext_authz/v3:pkg",
        "@envoy_api//envoy/service/auth/v3:pkg",
    ],
)

envoy_extension_cc_fuzz_test(
    name = "ext_authz_grpc_fuzz_test",
    srcs = ["ext_authz_grpc_fuzz_test.cc"],
    corpus = "ext_authz_grpc_corpus",
    extension_names = ["envoy.filters.http.ext_authz"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "fuzz_coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        ":ext_authz_fuzz_lib",
        ":ext_authz_fuzz_proto_cc_proto",
        "//source/common/common:assert_lib",
        "//source/extensions/filters/common/ext_authz:ext_authz_grpc_lib",
        "//test/extensions/filters/common/ext_authz:ext_authz_test_common",
        "//test/extensions/filters/http/common/fuzz:http_filter_fuzzer_lib",
        "//test/mocks/grpc:grpc_mocks",
        "@envoy_api//envoy/extensions/filters/http/ext_authz/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/auth/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_fuzz_test(
    name = "ext_authz_http_fuzz_test",
    srcs = ["ext_authz_http_fuzz_test.cc"],
    corpus = "ext_authz_http_corpus",
    extension_names = ["envoy.filters.http.ext_authz"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "tsan": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
        "fuzz_coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        ":ext_authz_fuzz_lib",
        ":ext_authz_fuzz_proto_cc_proto",
        "//source/common/common:assert_lib",
        "//source/extensions/filters/common/ext_authz:ext_authz_http_lib",
        "//test/extensions/filters/common/ext_authz:ext_authz_test_common",
        "//test/extensions/filters/http/common/fuzz:http_filter_fuzzer_lib",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "@envoy_api//envoy/extensions/filters/http/ext_authz/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/auth/v3:pkg_cc_proto",
    ],
)

envoy_cc_test_library(
    name = "ext_authz_fuzz_lib",
    srcs = ["ext_authz_fuzz_lib.cc"],
    hdrs = ["ext_authz_fuzz_lib.h"],
    rbe_pool = {"build": "linux_x64_small"},
    deps = [
        ":ext_authz_fuzz_proto_cc_proto",
        "//source/common/http:context_lib",
        "//source/common/network:address_lib",
        "//source/extensions/filters/http/ext_authz",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
    ],
)

envoy_proto_library(
    name = "logging_test_filter_proto",
    srcs = ["logging_test_filter.proto"],
)

envoy_extension_cc_test_library(
    name = "logging_test_filter_lib",
    srcs = [
        "logging_test_filter.cc",
    ],
    extension_names = ["envoy.filters.http.ext_authz"],
    deps = [
        ":logging_test_filter_proto_cc_proto",
        "//envoy/http:filter_interface",
        "//envoy/registry",
        "//envoy/server:filter_config_interface",
        "//source/common/router:string_accessor_lib",
        "//source/extensions/filters/http/common:factory_base_lib",
        "//source/extensions/filters/http/common:pass_through_filter_lib",
        "//source/extensions/filters/http/ext_authz",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_benchmark_binary(
    name = "filter_speed_test",
    srcs = ["filter_speed_test.cc"],
    extension_names = ["envoy.filters.http.ext_authz"],
    rbe_pool = "linux_x64_small",
    deps = [
        "//source/common/network:address_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/filters/http/ext_authz",
        "//test/extensions/filters/common/ext_authz:ext_authz_mocks",
        "//test/mocks/grpc:grpc_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:connection_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:utility_lib",
        "@benchmark",
        "@envoy_api//envoy/extensions/filters/http/ext_authz/v3:pkg_cc_proto",
    ],
)

envoy_extension_benchmark_test(
    name = "filter_speed_test_benchmark_test",
    benchmark_binary = "filter_speed_test",
    extension_names = ["envoy.filters.http.ext_authz"],
    rbe_pool = "linux_x64_small",
)

load("@rules_pkg//pkg:mappings.bzl", "pkg_files")
load("@rules_pkg//pkg:pkg.bzl", "pkg_tar")
load("@rules_shell//shell:sh_binary.bzl", "sh_binary")
load(
    "//bazel:envoy_build_system.bzl",
    "envoy_benchmark_test",
    "envoy_cc_benchmark_binary",
    "envoy_cc_fuzz_test",
    "envoy_cc_test",
    "envoy_cc_test_binary",
    "envoy_cc_test_library",
    "envoy_package",
    "envoy_proto_library",
)
load("//test/common/router:corpus.bzl", "corpus_from_test_binary")

licenses(["notice"])  # Apache 2

envoy_package()

# Generated fuzz config corpus
#
# you can regenerate these with the following commands:
#
# rm -rf test/common/router/route_corpus/generated
# mkdir test/common/router/route_corpus/generated
# bazel build //test/common/router:corpus_from_config_impl
# tar xf bazel-bin/test/common/router/corpus_from_config_impl.tar.gz -C test/common/router/route_corpus/generated
# git add test/common/router/route_corpus/generated

envoy_cc_test(
    name = "config_impl_test",
    size = "large",
    rbe_pool = {
        "coverage": {"link": "linux_x64_small"},
        "tsan": {"link": "linux_x64_small"},
        "msan": {"test": "linux_x64_small"},
    },
    shard_count = 4,
    tags = ["skip_on_windows"],
    deps = [":config_impl_test_lib"],
)

envoy_cc_test_library(
    name = "config_impl_test_lib",
    srcs = ["config_impl_test.cc"],
    copts = [
        "-DUSE_CEL_PARSER",
    ],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "gcc": {"build": "linux_x64_large"},
    },
    tags = ["skip_on_windows"],
    deps = [
        ":route_fuzz_proto_cc_proto",
        "//envoy/common:hashable_interface",
        "//source/common/config:metadata_lib",
        "//source/common/formatter:formatter_extension_lib",
        "//source/common/http:header_map_lib",
        "//source/common/http:headers_lib",
        "//source/common/router:config_lib",
        "//source/common/router:string_accessor_lib",
        "//source/common/stats:allocator_lib",
        "//source/common/stats:thread_local_store_lib",
        "//source/common/stream_info:filter_state_lib",
        "//source/common/stream_info:upstream_address_lib",
        "//source/extensions/formatter/cel:config",
        "//test/extensions/filters/http/common:empty_http_filter_config_lib",
        "//test/fuzz:utility_lib",
        "//test/mocks/init:init_mocks",
        "//test/mocks/router:router_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/upstream:retry_priority_mocks",
        "//test/test_common:environment_lib",
        "//test/test_common:registry_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
        "@envoy_api//envoy/type/v3:pkg_cc_proto",
    ],
)

# envoy_cc_test_binary is generating mostly static binary regardless of config
envoy_cc_test_binary(
    name = "config_impl_test_static",
    tags = ["skip_on_windows"],
    deps = [
        ":config_impl_test_lib",
        "//test:main",
    ],
)

sh_binary(
    name = "corpus_from_config_impl_sh",
    srcs = ["corpus_from_config_impl.sh"],
    tags = ["skip_on_windows"],
)

corpus_from_test_binary(
    name = "corpus_from_config_impl_dir",
    testonly = 1,
    exec_properties = select({
        "//bazel:engflow_rbe_x86_64": {"Pool": "linux_x64_small"},
        "//conditions:default": {},
    }),
    script = ":corpus_from_config_impl_sh",
    tags = ["skip_on_windows"],
    # test_binary uses cfg = "target" (not "exec") to preserve host/target
    # distinction needed for oss-fuzz builds.
    test_binary = ":config_impl_test_static",
)

pkg_files(
    name = "corpus_from_config_impl_files",
    testonly = 1,
    srcs = [":corpus_from_config_impl_dir"],
    strip_prefix = "corpus_from_config_impl_dir",
    tags = ["skip_on_windows"],
)

pkg_tar(
    name = "corpus_from_config_impl",
    testonly = 1,
    srcs = [":corpus_from_config_impl_files"],
    extension = "tar.gz",
    tags = ["skip_on_windows"],
)

envoy_cc_test(
    name = "config_impl_integration_test",
    size = "large",
    srcs = [
        "config_impl_integration_test.cc",
    ],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/common/protobuf",
        "//source/common/router:config_lib",
        "//source/common/router:delegating_route_lib",
        "//test/integration:http_integration_lib",
        "//test/test_common:registry_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/endpoint/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "route_specifier_integration_test",
    size = "large",
    srcs = ["route_specifier_integration_test.cc"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        "//envoy/router:route_specifier_interface",
        "//source/common/common:macros",
        "//source/common/protobuf",
        "//source/common/router:delegating_route_lib",
        "//test/integration:http_integration_lib",
        "//test/test_common:registry_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
    ],
)

envoy_cc_benchmark_binary(
    name = "config_impl_headermap_benchmark_test",
    srcs = ["config_impl_headermap_benchmark_test.cc"],
    rbe_pool = {"build": "linux_x64_small"},
    deps = [
        "//source/common/http:header_map_lib",
        "//source/common/router:config_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:utility_lib",
        "@benchmark",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
    ],
)

envoy_proto_library(
    name = "header_parser_fuzz_proto",
    srcs = ["header_parser_fuzz.proto"],
    deps = [
        "//test/fuzz:common_proto",
        "@envoy_api//envoy/config/core/v3:pkg",
    ],
)

envoy_cc_fuzz_test(
    name = "header_parser_fuzz_test",
    srcs = ["header_parser_fuzz_test.cc"],
    corpus = "header_parser_corpus",
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "fuzz_coverage": {"link": "linux_x64_small"},
    },
    deps = [
        ":header_parser_fuzz_proto_cc_proto",
        "//source/common/http:header_map_lib",
        "//source/common/router:header_parser_lib",
        "//test/fuzz:utility_lib",
    ],
)

envoy_cc_test(
    name = "reset_header_parser_test",
    srcs = ["reset_header_parser_test.cc"],
    deps = [
        "//source/common/http:header_utility_lib",
        "//source/common/router:reset_header_parser_lib",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "rds_impl_test",
    srcs = ["rds_impl_test.cc"],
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
        "msan": {
            "build": "linux_x64_small",
            "test": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/config:worker_config_update_notifier_interface",
        "//source/common/config:utility_lib",
        "//source/common/http:rds_lib",
        "//source/common/json:json_loader_lib",
        "//source/common/router:rds_lib",
        "//source/server/admin:admin_lib",
        "//test/mocks/matcher:matcher_mocks",
        "//test/mocks/protobuf:protobuf_mocks",
        "//test/mocks/server:instance_mocks",
        "//test/mocks/thread_local:thread_local_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/admin/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/discovery/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "static_route_provider_impl_test",
    srcs = ["static_route_provider_impl_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/init:manager_lib",
        "//source/common/router:route_provider_manager_lib",
        "//test/mocks/config:config_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/init:init_mocks",
        "//test/mocks/server:instance_mocks",
        "//test/mocks/thread_local:thread_local_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/discovery/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "scoped_config_impl_test",
    srcs = ["scoped_config_impl_test.cc"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "coverage": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/common/router:scoped_config_lib",
        "//test/mocks/router:router_mocks",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/strings",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "scoped_rds_test",
    srcs = ["scoped_rds_test.cc"],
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
        "//envoy/config:subscription_interface",
        "//envoy/config:worker_config_update_notifier_interface",
        "//envoy/init:manager_interface",
        "//source/common/config:api_version_lib",
        "//source/common/config:null_grpc_mux_lib",
        "//source/common/config:utility_lib",
        "//source/common/http:message_lib",
        "//source/common/http:rds_lib",
        "//source/common/json:json_loader_lib",
        "//source/common/router:scoped_rds_lib",
        "//source/server/admin:admin_lib",
        "//test/mocks/config:config_mocks",
        "//test/mocks/init:init_mocks",
        "//test/mocks/matcher:matcher_mocks",
        "//test/mocks/protobuf:protobuf_mocks",
        "//test/mocks/router:router_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/strings",
        "@envoy_api//envoy/admin/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/discovery/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "vhds_test",
    srcs = ["vhds_test.cc"],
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
        "//source/common/config:utility_lib",
        "//source/common/protobuf",
        "//source/common/router:rds_lib",
        "//source/common/router:vhds_lib",
        "//source/server/admin:admin_lib",
        "//test/mocks/config:config_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/thread_local:thread_local_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/discovery/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "retry_policy_impl_test",
    srcs = ["retry_policy_impl_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/registry",
        "//envoy/router:retry_interface",
        "//envoy/upstream:retry_interface",
        "//source/common/config:utility_lib",
        "//source/common/protobuf:message_validator_lib",
        "//source/common/router:retry_policy_lib",
        "//test/mocks/router:router_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/upstream:retry_priority_mocks",
        "//test/test_common:registry_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "retry_state_impl_test",
    srcs = ["retry_state_impl_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/http:header_map_lib",
        "//source/common/router:reset_header_parser_lib",
        "//source/common/router:retry_state_lib",
        "//source/common/upstream:resource_manager_lib",
        "//test/common/http:common_lib",
        "//test/mocks/router:router_mocks",
        "//test/mocks/runtime:runtime_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/mocks/upstream:cluster_info_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
    ],
)

envoy_proto_library(
    name = "route_fuzz_proto",
    srcs = ["route_fuzz.proto"],
    deps = [
        "//test/fuzz:common_proto",
        "@envoy_api//envoy/config/route/v3:pkg",
    ],
)

filegroup(
    name = "route_corpus",
    testonly = 1,
    srcs = glob(["route_corpus/**"]),
)

envoy_cc_fuzz_test(
    name = "route_fuzz_test",
    size = "large",
    srcs = ["route_fuzz_test.cc"],
    corpus = ":route_corpus",
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "fuzz_coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        ":route_fuzz_proto_cc_proto",
        "//source/common/router:config_lib",
        "//test/fuzz:utility_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "router_ratelimit_test",
    srcs = ["router_ratelimit_test.cc"],
    copts = [
        "-DUSE_CEL_PARSER",
    ],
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
        "msan": {
            "build": "linux_x64_small",
            "test": "linux_x64_small",
        },
    },
    tags = ["skip_on_windows"],
    deps = [
        "//source/common/formatter:formatter_extension_lib",
        "//source/common/http:header_map_lib",
        "//source/common/protobuf:utility_lib",
        "//source/common/router:config_lib",
        "//source/common/router:router_ratelimit_lib",
        "//source/extensions/formatter/cel:config",
        "//test/mocks/http:http_mocks",
        "//test/mocks/ratelimit:ratelimit_mocks",
        "//test/mocks/router:router_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:registry_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
    ],
)

envoy_cc_benchmark_binary(
    name = "router_ratelimit_speed_test",
    srcs = ["router_ratelimit_speed_test.cc"],
    rbe_pool = {"build": "linux_x64_small"},
    deps = [
        "//source/common/router:router_ratelimit_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:utility_lib",
        "@benchmark",
    ],
)

envoy_benchmark_test(
    name = "router_ratelimit_speed_test_benchmark_test",
    benchmark_binary = "router_ratelimit_speed_test",
)

envoy_cc_test(
    name = "router_test",
    srcs = [
        # Split to avoid compiler OOM, especially on ASAN.
        "router_test.cc",
        "router_2_test.cc",
    ],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "gcc": {"build": "linux_x64_large"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
        "tsan": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
        "msan": {
            "build": "linux_x64_small",
            "test": "linux_x64_small",
        },
    },
    shard_count = 5,
    deps = [
        ":router_test_base_lib",
        "//envoy/grpc:status",
        "//envoy/http:conn_pool_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/http:context_lib",
        "//source/common/network:application_protocol_lib",
        "//source/common/network:utility_lib",
        "//source/common/protobuf",
        "//source/common/router:router_lib",
        "//source/common/stream_info:uint32_accessor_lib",
        "//source/common/upstream:upstream_includes",
        "//source/common/upstream:upstream_lib",
        "//source/extensions/upstreams/http/generic:config",
        "//source/extensions/upstreams/http/http:config",
        "//source/extensions/upstreams/http/tcp:config",
        "//test/common/http:common_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/router:router_mocks",
        "//test/mocks/runtime:runtime_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/mocks/upstream:host_mocks",
        "//test/mocks/upstream:thread_local_cluster_mocks",
        "//test/test_common:environment_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/common/mutation_rules/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/transport_sockets/tls/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/upstreams/http/generic/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/upstreams/http/http/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/upstreams/http/tcp/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/upstreams/tcp/generic/v3:pkg_cc_proto",
        "@envoy_api//envoy/type/v3:pkg_cc_proto",
    ],
)

envoy_cc_test_library(
    name = "router_test_base_lib",
    srcs = ["router_test_base.cc"],
    hdrs = ["router_test_base.h"],
    rbe_pool = {"build": "linux_x64_small"},
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/common/http:context_lib",
        "//source/common/network:application_protocol_lib",
        "//source/common/network:utility_lib",
        "//source/common/router:router_lib",
        "//source/common/stream_info:uint32_accessor_lib",
        "//source/common/upstream:upstream_includes",
        "//source/common/upstream:upstream_lib",
        "//source/extensions/upstreams/http/generic:config",
        "//source/extensions/upstreams/http/http:config",
        "//source/extensions/upstreams/http/tcp:config",
        "//test/common/http:common_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/router:router_mocks",
        "//test/mocks/runtime:runtime_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/mocks/upstream:host_mocks",
        "//test/mocks/upstream:thread_local_cluster_mocks",
        "//test/test_common:environment_lib",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_cc_test(
    name = "router_upstream_log_test",
    srcs = ["router_upstream_log_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/common/formatter:formatter_extension_lib",
        "//source/common/network:utility_lib",
        "//source/common/router:router_lib",
        "//source/common/upstream:upstream_includes",
        "//source/common/upstream:upstream_lib",
        "//source/extensions/access_loggers/file:config",
        "//source/extensions/upstreams/http/generic:config",
        "//test/common/http:common_lib",
        "//test/mocks/access_log:access_log_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/router:router_mocks",
        "//test/mocks/runtime:runtime_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/accesslog/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/router/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "router_upstream_filter_test",
    srcs = ["router_upstream_filter_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/common/common:base64_lib",
        "//source/common/http:filter_chain_helper_lib",
        "//source/common/network:utility_lib",
        "//source/common/router:config_lib",
        "//source/common/router:router_lib",
        "//source/common/router:upstream_codec_filter_lib",
        "//source/common/upstream:upstream_includes",
        "//source/common/upstream:upstream_lib",
        "//source/extensions/access_loggers/file:config",
        "//source/extensions/filters/http/common:pass_through_filter_lib",
        "//source/extensions/upstreams/http/generic:config",
        "//test/common/http:common_lib",
        "//test/integration/filters:add_header_filter_config_lib",
        "//test/integration/filters:test_filters_proto_cc_proto",
        "//test/mocks/event:event_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/router:router_mocks",
        "//test/mocks/runtime:runtime_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/test_common:registry_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/router/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/upstream_codec/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "router_outlier_detection_test",
    srcs = ["router_outlier_detection_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        ":router_test_base_lib",
        "//source/common/router:router_lib",
        "@envoy_api//envoy/extensions/filters/http/router/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "shadow_writer_impl_test",
    srcs = ["shadow_writer_impl_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "cto": {"build": "default"},
        "openssl": {"build": "default"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/http:headers_lib",
        "//source/common/http:message_lib",
        "//source/common/router:shadow_writer_lib",
        "//source/common/stats:isolated_store_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/tracing:tracing_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
    ],
)

envoy_cc_test(
    name = "header_formatter_test",
    srcs = ["header_formatter_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/config:metadata_lib",
        "//source/common/formatter:formatter_extension_lib",
        "//source/common/http:header_utility_lib",
        "//source/common/network:address_lib",
        "//source/common/router:header_parser_lib",
        "//source/common/router:string_accessor_lib",
        "//source/common/stream_info:filter_state_lib",
        "//test/common/formatter:command_extension_lib",
        "//test/common/stream_info:test_int_accessor_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/mocks/upstream:host_mocks",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:threadsafe_singleton_injector_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "string_accessor_impl_test",
    srcs = ["string_accessor_impl_test.cc"],
    deps = [
        "//source/common/router:string_accessor_lib",
    ],
)

envoy_cc_benchmark_binary(
    name = "upstream_request_benchmark",
    srcs = ["upstream_request_benchmark.cc"],
    rbe_pool = {"build": "linux_x64_small"},
    deps = [
        "//envoy/http:protocol_interface",
        "//source/common/event:libevent_lib",
        "//source/common/http:header_map_lib",
        "//source/common/http:status_lib",
        "//source/common/network:utility_lib",
        "//source/common/router:router_lib",
        "//source/common/router:upstream_codec_filter_lib",
        "//source/common/stream_info:stream_info_lib",
        "//source/common/tracing:null_span_lib",
        "//test/common/http:common_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/router:router_filter_interface",
        "//test/mocks/router:router_mocks",
        "//test/mocks/upstream:host_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:utility_lib",
        "@benchmark",
    ],
)

envoy_benchmark_test(
    name = "upstream_request_benchmark_test",
    benchmark_binary = "upstream_request_benchmark",
)

envoy_cc_test(
    name = "upstream_request_test",
    srcs = ["upstream_request_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/network:address_lib",
        "//source/common/router:router_lib",
        "//source/extensions/filters/http/common:pass_through_filter_lib",
        "//test/common/http:common_lib",
        "//test/common/memory:memory_test_utility_lib",
        "//test/mocks:common_lib",
        "//test/mocks/router:router_filter_interface",
        "//test/mocks/router:router_mocks",
        "//test/test_common:test_runtime_lib",
    ],
)

envoy_cc_test(
    name = "path_rewrite_utility_test",
    srcs = ["path_rewrite_utility_test.cc"],
    deps = [
        "//source/common/common:regex_lib",
        "//source/common/router:path_rewrite_utility_lib",
    ],
)

envoy_cc_test(
    name = "route_specifier_impl_test",
    srcs = ["route_specifier_impl_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/router:config_lib",
        "//source/common/router:delegating_route_lib",
        "//source/common/router:route_specifier_lib",
        "//test/mocks/router:router_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:registry_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "delegating_route_impl_test",
    srcs = ["delegating_route_impl_test.cc"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "coverage": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/common/router:config_lib",
        "//source/common/router:delegating_route_lib",
        "//test/mocks/router:router_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
    ],
)

envoy_proto_library(
    name = "router_fuzz_proto",
    srcs = ["router_fuzz.proto"],
    deps = [
        "//test/fuzz:common_proto",
        "@envoy_api//envoy/extensions/filters/http/router/v3:pkg",
    ],
)

envoy_cc_benchmark_binary(
    name = "config_impl_speed_test",
    srcs = ["config_impl_speed_test.cc"],
    rbe_pool = {"build": "linux_x64_small"},
    deps = [
        "//source/common/common:assert_lib",
        "//source/common/router:config_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:utility_lib",
        "@benchmark",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
    ],
)

envoy_benchmark_test(
    name = "config_impl_benchmark_test",
    benchmark_binary = "config_impl_speed_test",
)

envoy_cc_benchmark_binary(
    name = "header_formatter_speed_test",
    srcs = ["header_formatter_speed_test.cc"],
    deps = [
        "//source/common/formatter:formatter_extension_lib",
        "//source/common/router:router_lib",
        "//test/common/stream_info:test_util",
        "@benchmark",
    ],
)

envoy_benchmark_test(
    name = "header_formatter_benchmark_test",
    benchmark_binary = "header_formatter_speed_test",
)

envoy_cc_benchmark_binary(
    name = "scoped_config_speed_test",
    srcs = ["scoped_config_speed_test.cc"],
    rbe_pool = {"gcc": {"build": "linux_x64_small"}},
    deps = [
        "//source/common/router:scoped_config_lib",
        "//test/mocks/router:router_mocks",
        "//test/test_common:utility_lib",
        "@benchmark",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
    ],
)

envoy_benchmark_test(
    name = "scoped_config_benchmark_test",
    benchmark_binary = "scoped_config_speed_test",
)

envoy_cc_benchmark_binary(
    name = "scoped_rds_speed_test",
    srcs = ["scoped_rds_speed_test.cc"],
    rbe_pool = {"gcc": {"build": "linux_x64_small"}},
    deps = [
        "//source/common/common:assert_lib",
        "//source/common/router:scoped_config_lib",
        "//test/mocks/router:router_mocks",
        "//test/test_common:utility_lib",
        "@benchmark",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
    ],
)

envoy_benchmark_test(
    name = "scoped_rds_benchmark_test",
    benchmark_binary = "scoped_rds_speed_test",
)

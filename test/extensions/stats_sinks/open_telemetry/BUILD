load(
    "//bazel:envoy_build_system.bzl",
    "envoy_benchmark_test",
    "envoy_cc_benchmark_binary",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    extension_names = ["envoy.stat_sinks.open_telemetry"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/extensions/stat_sinks/open_telemetry:config",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/stat_sinks/open_telemetry/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "open_telemetry_impl_test",
    srcs = ["open_telemetry_impl_test.cc"],
    extension_names = ["envoy.stat_sinks.open_telemetry"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/stats:histogram_lib",
        "//source/extensions/stat_sinks/open_telemetry:config",
        "//source/extensions/stat_sinks/open_telemetry:open_telemetry_lib",
        "//test/mocks/grpc:grpc_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:logging_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/strings",
    ],
)

envoy_extension_cc_test(
    name = "open_telemetry_http_impl_test",
    srcs = ["open_telemetry_http_impl_test.cc"],
    extension_names = ["envoy.stat_sinks.open_telemetry"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/extensions/stat_sinks/open_telemetry:open_telemetry_http_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "open_telemetry_integration_test",
    srcs = ["open_telemetry_integration_test.cc"],
    extension_names = ["envoy.stat_sinks.open_telemetry"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/extensions/stat_sinks/open_telemetry:config",
        "//test/integration:http_integration_lib",
        "//test/test_common:test_runtime_lib",
        "@envoy_api//envoy/extensions/stat_sinks/open_telemetry/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "resource_conversion_integration_test",
    srcs = ["resource_conversion_integration_test.cc"],
    extension_names = [
        "envoy.access_loggers.stats",
        "envoy.formatter.metadata",
        "envoy.stat_sinks.open_telemetry",
    ],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/extensions/access_loggers/stats:config",
        "//source/extensions/formatter/metadata:config",
        "//source/extensions/stat_sinks/open_telemetry:config",
        "//test/integration:http_integration_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/access_loggers/stats/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/network/http_connection_manager/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/stat_sinks/open_telemetry/v3:pkg_cc_proto",
        "@opentelemetry-proto//:metrics_service_proto_cc",
    ],
)

envoy_cc_benchmark_binary(
    name = "open_telemetry_benchmark",
    srcs = [
        "open_telemetry_benchmark.cc",
    ],
    rbe_pool = {"build": "linux_x64_small"},
    deps = [
        "//envoy/stats:tag_interface",
        "//source/common/protobuf",
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/stat_sinks/open_telemetry:open_telemetry_lib",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stats:stats_mocks",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:inlined_vector",
        "@abseil-cpp//absl/strings",
        "@benchmark",
    ],
)

envoy_benchmark_test(
    name = "open_telemetry_benchmark_test",
    benchmark_binary = "open_telemetry_benchmark",
)

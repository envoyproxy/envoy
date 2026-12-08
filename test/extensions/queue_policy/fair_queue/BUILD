load(
    "//bazel:envoy_build_system.bzl",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_benchmark_test",
    "envoy_extension_cc_benchmark_binary",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_test(
    name = "fair_queue_policy_test",
    srcs = ["fair_queue_policy_test.cc"],
    extension_names = ["envoy.queue_policy.fair_queue"],
    deps = [
        "//envoy/registry",
        "//source/common/config:metadata_lib",
        "//source/common/conn_pool:conn_pool_base_lib",
        "//source/common/protobuf:message_validator_lib",
        "//source/common/protobuf:utility_lib",
        "//source/extensions/queue_policy/fair_queue:fair_queue_policy_lib",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/queue_policy/fair_queue/v3:pkg_cc_proto",
        "@envoy_api//envoy/type/metadata/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "fair_queue_policy_integration_test",
    size = "large",
    srcs = ["fair_queue_policy_integration_test.cc"],
    extension_names = [
        "envoy.filters.http.header_to_metadata",
        "envoy.queue_policy.fair_queue",
    ],
    rbe_pool = "6gig",
    deps = [
        "//source/extensions/filters/http/header_to_metadata:config",
        "//source/extensions/queue_policy/fair_queue:fair_queue_policy_lib",
        "//test/integration:http_integration_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/bootstrap/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/header_to_metadata/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/queue_policy/fair_queue/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_benchmark_binary(
    name = "fair_queue_policy_benchmark",
    srcs = ["fair_queue_policy_benchmark.cc"],
    extension_names = ["envoy.queue_policy.fair_queue"],
    rbe_pool = "linux_x64_small",
    deps = [
        "//source/common/config:metadata_lib",
        "//source/common/memory:stats_lib",
        "//source/extensions/queue_policy/fair_queue:fair_queue_policy_lib",
        "//test/mocks/stream_info:stream_info_mocks",
        "@abseil-cpp//absl/strings",
        "@benchmark",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/type/metadata/v3:pkg_cc_proto",
    ],
)

envoy_extension_benchmark_test(
    name = "fair_queue_policy_benchmark_test",
    benchmark_binary = "fair_queue_policy_benchmark",
    extension_names = ["envoy.queue_policy.fair_queue"],
)

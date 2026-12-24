load(
    "//bazel:envoy_build_system.bzl",
    "envoy_benchmark_test",
    "envoy_cc_benchmark_binary",
    "envoy_cc_test",
    "envoy_cc_test_library",
    "envoy_package",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_cc_test_library(
    name = "test_utility_lib",
    hdrs = ["test_utility.h"],
    deps = [
        "//source/common/matcher:matcher_lib",
        "//test/test_common:registry_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_cc_test(
    name = "list_matcher_test",
    srcs = ["list_matcher_test.cc"],
    deps = [
        ":test_utility_lib",
        "//source/common/matcher:list_matcher_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_cc_test(
    name = "exact_map_matcher_test",
    srcs = ["exact_map_matcher_test.cc"],
    deps = [
        ":test_utility_lib",
        "//source/common/matcher:exact_map_matcher_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "prefix_map_matcher_test",
    srcs = ["prefix_map_matcher_test.cc"],
    deps = [
        ":test_utility_lib",
        "//source/common/matcher:prefix_map_matcher_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
    ],
)

envoy_cc_benchmark_binary(
    name = "match_tree_speed_test",
    srcs = ["match_tree_speed_test.cc"],
    rbe_pool = {"gcc": {"build": "linux_x64_small"}},
    deps = [
        ":test_utility_lib",
        "//source/common/common:assert_lib",
        "//source/common/matcher:exact_map_matcher_lib",
        "//source/common/matcher:field_matcher_lib",
        "//source/common/matcher:list_matcher_lib",
        "//source/common/matcher:prefix_map_matcher_lib",
        "@abseil-cpp//absl/strings",
        "@benchmark",
    ],
)

envoy_benchmark_test(
    name = "match_tree_speed_test_benchmark_test",
    benchmark_binary = "match_tree_speed_test",
)

envoy_cc_test(
    name = "field_matcher_test",
    srcs = ["field_matcher_test.cc"],
    deps = [
        ":test_utility_lib",
        "//source/common/matcher:field_matcher_lib",
        "//source/common/matcher:matcher_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_cc_test(
    name = "value_input_matcher_test",
    srcs = ["value_input_matcher_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/matcher:value_input_matcher_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:utility_lib",
    ],
)

envoy_cc_test(
    name = "matcher_test",
    srcs = ["matcher_test.cc"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        ":test_utility_lib",
        "//source/common/matcher:matcher_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/matcher:matcher_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:registry_lib",
        "//test/test_common:test_runtime_lib",
        "@envoy_api//envoy/config/common/matcher/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@xds//xds/type/matcher/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "regex_replace_test",
    srcs = ["regex_replace_test.cc"],
    deps = [
        "//source/common/matcher:regex_replace_lib",
        "//test/test_common:status_utility_lib",
    ],
)

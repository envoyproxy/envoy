load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_test",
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
        "//source/extensions/common/matcher:matcher_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/common/matcher/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "ip_range_matcher_test",
    srcs = ["ip_range_matcher_test.cc"],
    extension_names = ["envoy.matching.custom_matchers.ip_range_matcher"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/matcher:matcher_lib",
        "//source/common/network:address_lib",
        "//source/common/network/matching:data_impl_lib",
        "//source/common/network/matching:inputs_lib",
        "//source/extensions/common/matcher:ip_range_matcher_lib",
        "//source/extensions/matching/network/application_protocol:config",
        "//test/common/matcher:test_utility_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/matcher:matcher_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:registry_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "domain_matcher_test",
    srcs = ["domain_matcher_test.cc"],
    extension_names = ["envoy.matching.custom_matchers.domain_matcher"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/matcher:matcher_lib",
        "//source/common/network:address_lib",
        "//source/common/network/matching:data_impl_lib",
        "//source/common/network/matching:inputs_lib",
        "//source/extensions/common/matcher:domain_matcher_lib",
        "//source/extensions/matching/network/application_protocol:config",
        "//test/common/matcher:test_utility_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/matcher:matcher_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:registry_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_benchmark_binary(
    name = "custom_matcher_speed_test",
    srcs = ["custom_matcher_speed_test.cc"],
    extension_names = [
        "envoy.matching.custom_matchers.domain_matcher",
        "envoy.matching.custom_matchers.ip_range_matcher",
    ],
    rbe_pool = {"gcc": {"build": "linux_x64_small"}},
    deps = [
        "//source/common/common:assert_lib",
        "//source/common/network:cidr_range_lib",
        "//source/common/network:lc_trie_lib",
        "//source/extensions/common/matcher:domain_matcher_lib",
        "//source/extensions/common/matcher:ip_range_matcher_lib",
        "//test/common/matcher:test_utility_lib",
        "@abseil-cpp//absl/strings",
        "@benchmark",
    ],
)

envoy_extension_benchmark_test(
    name = "custom_matcher_speed_test_benchmark_test",
    benchmark_binary = "custom_matcher_speed_test",
    extension_names = [
        "envoy.matching.custom_matchers.domain_matcher",
        "envoy.matching.custom_matchers.ip_range_matcher",
    ],
)

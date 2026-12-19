load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_test_library",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_benchmark_test",
    "envoy_extension_cc_benchmark_binary",
    "envoy_extension_cc_mock",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_test(
    name = "matchers_test",
    srcs = ["matchers_test.cc"],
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
        "//source/common/stream_info:filter_state_lib",
        "//source/extensions/filters/common/expr:evaluator_lib",
        "//source/extensions/filters/common/rbac:matchers_lib",
        "//source/extensions/filters/common/rbac/matchers:upstream_ip_port_lib",
        "//source/extensions/filters/common/rbac/principals/mtls_authenticated:config",
        "//test/mocks/network:network_mocks",
        "//test/mocks/router:router_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/rbac/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/route/v3:pkg_cc_proto",
        "@envoy_api//envoy/type/matcher/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "engine_impl_test",
    srcs = ["engine_impl_test.cc"],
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
        "//source/extensions/filters/common/rbac:engine_lib",
        "//source/extensions/filters/http/rbac:rbac_filter_lib",
        "//source/extensions/matching/network/common:inputs_lib",
        "//test/mocks/network:network_mocks",
        "//test/mocks/router:router_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/rbac/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/matching/common_inputs/network/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "utility_test",
    srcs = ["utility_test.cc"],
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
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/filters/common/rbac:utility_lib",
        "//source/extensions/filters/common/rbac/matchers:upstream_ip_port_lib",
        "//source/extensions/filters/common/rbac/principals/mtls_authenticated:config",
        "//source/extensions/filters/http/rbac:rbac_filter_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:logging_lib",
        "//test/test_common:registry_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/rbac/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/rbac/matchers/upstream_ip_port/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/rbac/principals/mtls_authenticated/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_mock(
    name = "engine_mocks",
    hdrs = ["mocks.h"],
    extension_names = ["envoy.filters.http.rbac"],
    tags = ["skip_on_windows"],
    deps = [
        "//source/extensions/filters/common/rbac:engine_lib",
        "@envoy_api//envoy/config/rbac/v3:pkg_cc_proto",
    ],
)

envoy_cc_test_library(
    name = "extension_input_lib",
    hdrs = ["extension_input.h"],
    deps = [
        "//envoy/http:filter_interface",
        "//envoy/matcher:matcher_interface",
        "//source/common/common:fmt_lib",
        "//source/common/protobuf",
        "//test/test_common:registry_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/strings",
        "@xds//xds/type/matcher/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_benchmark_binary(
    name = "authenticated_principal_index_speed_test",
    srcs = ["authenticated_principal_index_speed_test.cc"],
    extension_names = ["envoy.filters.http.rbac"],
    tags = ["skip_on_windows"],
    deps = [
        "//source/extensions/filters/common/rbac:matchers_lib",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:utility_lib",
        "@benchmark",
        "@envoy_api//envoy/config/rbac/v3:pkg_cc_proto",
    ],
)

envoy_extension_benchmark_test(
    name = "authenticated_principal_index_speed_test_benchmark_test",
    benchmark_binary = "authenticated_principal_index_speed_test",
    extension_names = ["envoy.filters.http.rbac"],
)

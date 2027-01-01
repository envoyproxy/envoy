load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_test",
    "envoy_package",
    "envoy_select_enable_http3",
)

licenses(["notice"])  # Apache 2

envoy_package()

filegroup(
    name = "filesystem_test_data",
    srcs = glob(["test_data/**"]),
)

envoy_cc_test(
    name = "breaking_changes_test",
    srcs = ["breaking_changes_test.cc"],
    rbe_pool = "linux_x64_small",
    deps = [
        "//envoy/runtime:extensible_runtime_interface",
        "//source/common/runtime:breaking_changes",
        "//source/common/runtime:runtime_features_lib",
        "//source/common/singleton:threadsafe_singleton",
        "//source/common/stream_info:filter_state_lib",
        "//test/mocks/runtime:runtime_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "@abseil-cpp//absl/flags:flag",
    ],
)

envoy_cc_test(
    name = "runtime_protos_test",
    srcs = ["runtime_protos_test.cc"],
    deps = [
        "//source/common/runtime:runtime_lib",
        "//test/mocks/runtime:runtime_mocks",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/type/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "runtime_impl_test",
    srcs = ["runtime_impl_test.cc"],
    data = glob(["test_data/**"]),
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/runtime:extensible_runtime_interface",
        "//source/common/config:runtime_utility_lib",
        "//source/common/runtime:extensible_runtime_lib",
        "//source/common/runtime:runtime_lib",
        "//source/common/singleton:threadsafe_singleton",
        "//source/common/stats:isolated_store_lib",
        "//test/common/stats:stat_test_utility_lib",
        "//test/mocks/event:event_mocks",
        "//test/mocks/filesystem:filesystem_mocks",
        "//test/mocks/init:init_mocks",
        "//test/mocks/local_info:local_info_mocks",
        "//test/mocks/network:network_mocks",
        "//test/mocks/protobuf:protobuf_mocks",
        "//test/mocks/runtime:runtime_mocks",
        "//test/mocks/server:server_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/mocks/thread_local:thread_local_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/test_common:environment_lib",
        "//test/test_common:file_system_for_test_lib",
        "//test/test_common:logging_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/bootstrap/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/discovery/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/runtime/v3:pkg_cc_proto",
        "@envoy_api//envoy/type/v3:pkg_cc_proto",
    ] + envoy_select_enable_http3([
        "//source/common/quic:envoy_quic_utils_lib",
    ]),
)

envoy_cc_test(
    name = "runtime_flag_override_test",
    srcs = ["runtime_flag_override_test.cc"],
    args = [
        "--envoy_reloadable_features_test_feature_false=true",
        "--envoy_reloadable_features_test_feature_true=false",
    ],
    coverage = False,
    deps = [
        "//source/common/runtime:runtime_lib",
    ],
)

envoy_cc_test(
    name = "runtime_flag_for_tests_test",
    srcs = ["runtime_flag_for_tests_test.cc"],
    args = [
        "--runtime-feature-override-for-tests=envoy.reloadable_features.test_feature_false",
        "--runtime-feature-disable-for-tests=envoy.reloadable_features.test_feature_true",
    ],
    coverage = False,
    deps = [
        "//source/common/runtime:runtime_lib",
    ],
)

envoy_cc_test(
    name = "runtime_flag_override_noop_test",
    srcs = ["runtime_flag_override_noop_test.cc"],
    args = [
        "--runtime-feature-override-for-tests=envoy.reloadable_features.test_feature_true",
        "--runtime-feature-disable-for-tests=envoy.reloadable_features.test_feature_false",
    ],
    coverage = False,
    deps = [
        "//source/common/runtime:runtime_lib",
    ],
)

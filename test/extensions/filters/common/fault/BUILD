load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_test",
    "envoy_package",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_cc_test(
    name = "fault_config_test",
    srcs = ["fault_config_test.cc"],
    deps = [
        "//source/extensions/filters/common/fault:fault_config_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/filters/common/fault/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "fault_evaluation_state_test",
    srcs = ["fault_evaluation_state_test.cc"],
    deps = [
        "//source/extensions/filters/common/fault:fault_evaluation_state_lib",
    ],
)

load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_extension",
    "envoy_extension_package",
)

licenses(["notice"])  # Apache 2

envoy_extension_package()

envoy_cc_extension(
    name = "config",
    srcs = ["config.cc"],
    hdrs = ["config.h"],
    deps = [
        "//envoy/matcher:matcher_interface",
        "//envoy/registry",
        "//envoy/server:factory_context_interface",
        "//source/common/protobuf:utility_lib",
        "//source/extensions/filters/common/expr:evaluator_lib",
        "//source/extensions/matching/input_matchers/cel_matcher:cel_matcher_lib",
        "@envoy_api//envoy/extensions/matching/input_matchers/cel/v3:pkg_cc_proto",
        "@xds//xds/type/v3:pkg_cc_proto",
    ],
)

load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_extension",
    "envoy_cc_library",
    "envoy_extension_package",
)

licenses(["notice"])  # Apache 2

envoy_extension_package()

envoy_cc_library(
    name = "header_mutation_lib",
    srcs = ["header_mutation.cc"],
    hdrs = ["header_mutation.h"],
    deps = [
        "//envoy/common:matchers_interface",
        "//envoy/server:filter_config_interface",
        "//source/common/common:matchers_lib",
        "//source/common/formatter:substitution_format_string_lib",
        "//source/common/http:header_map_lib",
        "//source/common/http:header_mutation_lib",
        "//source/common/protobuf:utility_lib",
        "//source/extensions/filters/http/common:pass_through_filter_lib",
        "@abseil-cpp//absl/strings",
        "@envoy_api//envoy/extensions/filters/http/header_mutation/v3:pkg_cc_proto",
    ],
)

envoy_cc_extension(
    name = "config",
    srcs = ["config.cc"],
    hdrs = ["config.h"],
    extra_visibility = [
        "//test/integration:__subpackages__",
    ],
    deps = [
        ":header_mutation_lib",
        "//envoy/registry",
        "//source/common/protobuf:utility_lib",
        "//source/extensions/filters/http/common:factory_base_lib",
        "//source/server:generic_factory_context_lib",
        "@envoy_api//envoy/extensions/filters/http/header_mutation/v3:pkg_cc_proto",
    ],
)

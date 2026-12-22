load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_library",
    "envoy_extension_package",
)

licenses(["notice"])  # Apache 2

envoy_extension_package()

envoy_cc_library(
    name = "fault_evaluation_state_lib",
    hdrs = ["fault_evaluation_state.h"],
    deps = [
        "//envoy/stream_info:filter_state_interface",
        "@abseil-cpp//absl/strings",
    ],
)

envoy_cc_library(
    name = "fault_config_lib",
    srcs = ["fault_config.cc"],
    hdrs = ["fault_config.h"],
    deps = [
        "//envoy/common:exception_lib",
        "//envoy/http:header_map_interface",
        "//source/common/http:codes_lib",
        "//source/common/http:headers_lib",
        "//source/common/protobuf:utility_lib",
        "//source/common/router:header_parser_lib",
        "@envoy_api//envoy/extensions/filters/common/fault/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/fault/v3:pkg_cc_proto",
        "@envoy_api//envoy/type/v3:pkg_cc_proto",
    ],
)

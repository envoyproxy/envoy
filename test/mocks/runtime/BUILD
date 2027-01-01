load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_mock",
    "envoy_package",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_cc_mock(
    name = "runtime_mocks",
    srcs = ["mocks.cc"],
    hdrs = ["mocks.h"],
    deps = [
        "//envoy/http:header_map_interface",
        "//envoy/network:listen_socket_interface",
        "//envoy/runtime:extensible_runtime_interface",
        "//envoy/runtime:runtime_interface",
        "//envoy/upstream:cluster_manager_interface",
        "//source/common/common:callback_impl_lib",
        "//test/mocks:common_lib",
        "//test/mocks/stats:stats_mocks",
        "@abseil-cpp//absl/strings",
        "@envoy_api//envoy/type/v3:pkg_cc_proto",
    ],
)

load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_test",
    "envoy_package",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_cc_test(
    name = "bpf_environment_test",
    srcs = ["bpf_environment_test.cc"],
    # Run by `ci/do_ci.sh bpf`.
    tags = ["manual"],
    target_compatible_with = ["@platforms//os:linux"],
    deps = [
        "//source/common/common:utility_lib",
        "@abseil-cpp//absl/cleanup",
    ],
)

load(
    "//bazel:envoy_build_system.bzl",
    "envoy_benchmark_test",
    "envoy_cc_benchmark_binary",
    "envoy_cc_test",
    "envoy_package",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_cc_test(
    name = "watcher_impl_test",
    srcs = ["watcher_impl_test.cc"],
    deps = [
        "//test/mocks/init:init_mocks",
    ],
)

envoy_cc_test(
    name = "target_impl_test",
    srcs = ["target_impl_test.cc"],
    deps = [
        "//test/mocks/init:init_mocks",
    ],
)

envoy_cc_test(
    name = "manager_impl_test",
    srcs = ["manager_impl_test.cc"],
    deps = [
        "//source/common/init:manager_lib",
        "//test/mocks/init:init_mocks",
    ],
)

envoy_cc_benchmark_binary(
    name = "manager_impl_benchmark",
    srcs = ["manager_impl_benchmark.cc"],
    deps = [
        "//source/common/init:manager_lib",
        "//source/common/init:target_lib",
        "//source/common/init:watcher_lib",
        "//source/common/memory:stats_lib",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:string_view",
        "@benchmark",
    ],
)

envoy_benchmark_test(
    name = "manager_impl_benchmark_test",
    benchmark_binary = "manager_impl_benchmark",
)

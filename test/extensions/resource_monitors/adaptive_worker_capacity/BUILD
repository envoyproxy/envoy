load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_test",
    "envoy_package",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_cc_test(
    name = "dynamic_token_bucket_test",
    srcs = ["dynamic_token_bucket_test.cc"],
    deps = [
        "//envoy/common:time_interface",
        "//source/extensions/resource_monitors/adaptive_worker_capacity:dynamic_token_bucket_lib",
        "//test/test_common:simulated_time_system_lib",
        "@abseil-cpp//absl/time",
    ],
)

envoy_cc_test(
    name = "worker_utilization_tracker_test",
    srcs = ["worker_utilization_tracker_test.cc"],
    deps = [
        "//source/extensions/resource_monitors/adaptive_worker_capacity:worker_utilization_tracker_lib",
        "//test/mocks/event:event_mocks",
        "//test/test_common:simulated_time_system_lib",
    ],
)

envoy_cc_test(
    name = "refill_rate_controller_test",
    srcs = ["refill_rate_controller_test.cc"],
    deps = [
        "//envoy/common:time_interface",
        "//source/extensions/resource_monitors/adaptive_worker_capacity:dynamic_token_bucket_lib",
        "//source/extensions/resource_monitors/adaptive_worker_capacity:refill_rate_controller_lib",
        "//source/extensions/resource_monitors/adaptive_worker_capacity:worker_utilization_tracker_lib",
        "//test/test_common:simulated_time_system_lib",
        "@abseil-cpp//absl/time",
    ],
)

envoy_cc_test(
    name = "adaptive_worker_capacity_monitor_test",
    srcs = ["adaptive_worker_capacity_monitor_test.cc"],
    deps = [
        "//envoy/common:time_interface",
        "//source/common/thread_local:thread_local_lib",
        "//source/extensions/resource_monitors/adaptive_worker_capacity:adaptive_worker_capacity_monitor_lib",
        "//source/extensions/resource_monitors/adaptive_worker_capacity:refill_rate_controller_lib",
        "//source/extensions/resource_monitors/adaptive_worker_capacity:worker_utilization_tracker_lib",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:thread_factory_for_test_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
    ],
)

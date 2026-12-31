load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_extension",
    "envoy_cc_library",
    "envoy_extension_package",
)

licenses(["notice"])  # Apache 2

envoy_extension_package()

envoy_cc_library(
    name = "dynamic_token_bucket_lib",
    srcs = ["dynamic_token_bucket.cc"],
    hdrs = ["dynamic_token_bucket.h"],
    deps = [
        "//envoy/common:time_interface",
        "//envoy/server:resource_monitor_interface",
        "//source/common/common:assert_lib",
        "@abseil-cpp//absl/time",
    ],
)

envoy_cc_library(
    name = "worker_utilization_tracker_lib",
    srcs = ["worker_utilization_tracker.cc"],
    hdrs = ["worker_utilization_tracker.h"],
    deps = [
        "//envoy/common:time_interface",
        "//envoy/event:dispatcher_interface",
        "//envoy/event:evwatch_interface",
        "//source/common/common:assert_lib",
    ],
)

envoy_cc_library(
    name = "refill_rate_controller_lib",
    srcs = ["refill_rate_controller.cc"],
    hdrs = ["refill_rate_controller.h"],
    deps = [
        ":dynamic_token_bucket_lib",
        ":worker_utilization_tracker_lib",
        "//envoy/common:time_interface",
        "//source/common/common:assert_lib",
        "@abseil-cpp//absl/time",
    ],
)

envoy_cc_library(
    name = "thread_local_worker_context_lib",
    srcs = ["thread_local_worker_context.cc"],
    hdrs = ["thread_local_worker_context.h"],
    deps = [
        ":dynamic_token_bucket_lib",
        ":refill_rate_controller_lib",
        ":worker_utilization_tracker_lib",
        "//envoy/common:time_interface",
        "//envoy/server:resource_monitor_interface",
        "//envoy/thread_local:thread_local_object",
        "@abseil-cpp//absl/base:nullability",
        "@abseil-cpp//absl/time",
    ],
)

envoy_cc_library(
    name = "adaptive_worker_capacity_monitor_lib",
    srcs = ["adaptive_worker_capacity_monitor.cc"],
    hdrs = ["adaptive_worker_capacity_monitor.h"],
    deps = [
        ":refill_rate_controller_lib",
        ":thread_local_worker_context_lib",
        ":worker_utilization_tracker_lib",
        "//envoy/common:optref_lib",
        "//envoy/event:dispatcher_interface",
        "//envoy/server:resource_monitor_interface",
        "//envoy/thread_local:thread_local_interface",
        "//source/common/common:assert_lib",
        "@abseil-cpp//absl/base:nullability",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/time",
    ],
)

envoy_cc_extension(
    name = "config",
    srcs = ["config.cc"],
    hdrs = ["config.h"],
    deps = [
        ":adaptive_worker_capacity_monitor_lib",
        ":refill_rate_controller_lib",
        "//envoy/registry",
        "//envoy/server:factory_context_interface",
        "//envoy/server:resource_monitor_config_interface",
        "//source/common/protobuf:utility_lib",
        "//source/extensions/resource_monitors/common:factory_base_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/time",
        "@envoy_api//envoy/extensions/resource_monitors/adaptive_worker_capacity/v3:pkg_cc_proto",
    ],
)

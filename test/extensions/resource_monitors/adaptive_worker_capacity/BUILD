load(
    "//bazel:envoy_build_system.bzl",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_test(
    name = "dynamic_token_bucket_test",
    srcs = ["dynamic_token_bucket_test.cc"],
    extension_names = ["envoy.resource_monitors.adaptive_worker_capacity"],
    deps = [
        "//envoy/common:time_interface",
        "//source/extensions/resource_monitors/adaptive_worker_capacity:dynamic_token_bucket_lib",
        "//test/test_common:simulated_time_system_lib",
        "@abseil-cpp//absl/time",
    ],
)

envoy_extension_cc_test(
    name = "worker_utilization_tracker_test",
    srcs = ["worker_utilization_tracker_test.cc"],
    extension_names = ["envoy.resource_monitors.adaptive_worker_capacity"],
    deps = [
        "//source/extensions/resource_monitors/adaptive_worker_capacity:worker_utilization_tracker_lib",
        "//test/mocks/event:event_mocks",
        "//test/test_common:simulated_time_system_lib",
    ],
)

envoy_extension_cc_test(
    name = "refill_rate_controller_test",
    srcs = ["refill_rate_controller_test.cc"],
    extension_names = ["envoy.resource_monitors.adaptive_worker_capacity"],
    deps = [
        "//envoy/common:time_interface",
        "//source/extensions/resource_monitors/adaptive_worker_capacity:dynamic_token_bucket_lib",
        "//source/extensions/resource_monitors/adaptive_worker_capacity:refill_rate_controller_lib",
        "//source/extensions/resource_monitors/adaptive_worker_capacity:worker_utilization_tracker_lib",
        "//test/test_common:simulated_time_system_lib",
        "@abseil-cpp//absl/time",
    ],
)

envoy_extension_cc_test(
    name = "adaptive_worker_capacity_monitor_test",
    srcs = ["adaptive_worker_capacity_monitor_test.cc"],
    extension_names = ["envoy.resource_monitors.adaptive_worker_capacity"],
    deps = [
        "//envoy/common:time_interface",
        "//source/common/event:libevent_lib",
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

envoy_extension_cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    extension_names = ["envoy.resource_monitors.adaptive_worker_capacity"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/api:os_sys_calls_interface",
        "//envoy/common:base_includes",
        "//envoy/common:time_interface",
        "//envoy/event:evwatch_interface",
        "//envoy/event:file_event_interface",
        "//envoy/registry",
        "//envoy/server:factory_context_interface",
        "//envoy/server:resource_monitor_config_interface",
        "//envoy/server:resource_monitor_interface",
        "//source/common/api:os_sys_calls_lib",
        "//source/common/event:libevent_lib",
        "//source/common/protobuf:message_validator_lib",
        "//source/common/thread_local:thread_local_lib",
        "//source/extensions/resource_monitors/adaptive_worker_capacity:adaptive_worker_capacity_monitor_lib",
        "//source/extensions/resource_monitors/adaptive_worker_capacity:config",
        "//source/server:resource_monitor_config_lib",
        "//test/mocks/event:event_mocks",
        "//test/mocks/runtime:runtime_mocks",
        "//test/mocks/server:options_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/status",
        "@envoy_api//envoy/extensions/resource_monitors/adaptive_worker_capacity/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "adaptive_worker_capacity_integration_test",
    size = "large",
    srcs = ["adaptive_worker_capacity_integration_test.cc"],
    extension_names = ["envoy.resource_monitors.adaptive_worker_capacity"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/extensions/resource_monitors/adaptive_worker_capacity:config",
        "//test/integration:http_integration_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/bootstrap/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/overload/v3:pkg_cc_proto",
    ],
)

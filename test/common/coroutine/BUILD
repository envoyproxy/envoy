load(
    "//bazel:envoy_build_system.bzl",
    "envoy_benchmark_test",
    "envoy_cc_benchmark_binary",
    "envoy_cc_test",
    "envoy_cc_test_library",
    "envoy_package",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_cc_test_library(
    name = "manual_executor_lib",
    hdrs = ["manual_executor.h"],
    deps = [
        "//source/common/common:assert_lib",
        "//source/common/coroutine:executor_lib",
        "@abseil-cpp//absl/functional:any_invocable",
    ],
)

# Core Task / cancellation / leaf / launch tests. These drive leaves manually and
# never create a real timer, so they avoid the dispatcher (and libevent).
envoy_cc_test(
    name = "coroutine_test",
    srcs = ["coroutine_test.cc"],
    deps = [
        ":manual_executor_lib",
        "//source/common/coroutine:backtrace_lib",
        "//source/common/coroutine:context_lib",
        "//source/common/coroutine:launch_lib",
        "//source/common/coroutine:leaf_awaitable_lib",
        "//source/common/coroutine:task_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/cleanup",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
    ],
)

# DispatcherExecutor + TimerAwaitable, exercised against a simulated-time
# dispatcher.
envoy_cc_test(
    name = "dispatcher_executor_test",
    srcs = ["dispatcher_executor_test.cc"],
    deps = [
        "//source/common/coroutine:dispatcher_executor_lib",
        "//source/common/coroutine:launch_lib",
        "//source/common/coroutine:leaf_awaitable_lib",
        "//source/common/coroutine:task_lib",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/status",
    ],
)

envoy_cc_test(
    name = "semaphore_test",
    srcs = ["semaphore_test.cc"],
    deps = [
        ":manual_executor_lib",
        "//source/common/coroutine:coroutine_lib",
        "//source/common/coroutine:semaphore_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
    ],
)

envoy_cc_test(
    name = "async_queue_test",
    srcs = ["async_queue_test.cc"],
    deps = [
        ":manual_executor_lib",
        "//source/common/coroutine:async_queue_lib",
        "//source/common/coroutine:coroutine_lib",
        "//source/common/coroutine:dispatcher_executor_lib",
        "//source/common/coroutine:leaf_awaitable_lib",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
    ],
)

# Fixtures shared by the HTTP client tests: a mock AsyncClient stream holder and a real
# AsyncClientImpl with a router.
envoy_cc_test_library(
    name = "http_client_test_common_lib",
    hdrs = ["http_client_test_common.h"],
    deps = [
        ":manual_executor_lib",
        "//source/common/buffer:buffer_lib",
        "//source/common/http:async_client_lib",
        "//source/common/http:context_lib",
        "//source/common/http:header_map_lib",
        "//source/common/router:context_lib",
        "//source/common/router:router_lib",
        "//source/common/stream_info:stream_info_lib",
        "//source/extensions/upstreams/http/generic:config",
        "//test/mocks/http:http_mocks",
        "//test/mocks/router:router_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stats:stats_mocks",
        "//test/mocks/upstream:cluster_manager_mocks",
        "//test/test_common:simulated_time_system_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "http_client_test",
    srcs = ["http_client_test.cc"],
    rbe_pool = {"gcc": {"build": "linux_x64_small"}},
    deps = [
        ":http_client_test_common_lib",
        "//source/common/buffer:buffer_lib",
        "//source/common/coroutine:http_client_lib",
        "//source/common/coroutine:http_client_utility_lib",
        "//source/common/coroutine:launch_lib",
        "//source/common/coroutine:status_macros_lib",
        "//source/common/coroutine:task_lib",
        "//source/common/http:header_map_lib",
        "//source/common/stream_info:stream_info_lib",
        "//test/mocks/http:http_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
    ],
)

envoy_cc_test(
    name = "http_client_utility_test",
    srcs = ["http_client_utility_test.cc"],
    rbe_pool = {"gcc": {"build": "linux_x64_small"}},
    deps = [
        ":http_client_test_common_lib",
        "//source/common/buffer:buffer_lib",
        "//source/common/coroutine:http_client_lib",
        "//source/common/coroutine:http_client_utility_lib",
        "//source/common/coroutine:launch_lib",
        "//source/common/http:header_map_lib",
        "//source/common/http:message_lib",
        "//test/mocks/http:http_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
    ],
)

# Echo-server micro-benchmark: a callback state machine vs. a coroutine body, both
# over a real dispatcher + IoHandle, driven by a shared blocking two-thread client.
envoy_cc_benchmark_binary(
    name = "perf_test",
    srcs = ["perf_test.cc"],
    deps = [
        "//envoy/api:api_interface",
        "//envoy/event:dispatcher_interface",
        "//envoy/event:file_event_interface",
        "//envoy/network:io_handle_interface",
        "//envoy/thread:thread_interface",
        "//source/common/api:os_sys_calls_lib",
        "//source/common/buffer:buffer_lib",
        "//source/common/common:assert_lib",
        "//source/common/coroutine:dispatcher_executor_lib",
        "//source/common/coroutine:launch_lib",
        "//source/common/coroutine:leaf_awaitable_lib",
        "//source/common/coroutine:task_lib",
        "//source/common/network:default_socket_interface_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@benchmark",
    ],
)

envoy_benchmark_test(
    name = "perf_test_benchmark_test",
    benchmark_binary = "perf_test",
)

load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_mock",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_cc_mock(
    name = "user_space_mocks",
    hdrs = ["user_space_mocks.h"],
    deps = [
        "//source/extensions/io_socket/user_space:io_handle_lib",
        "//test/mocks/network:io_handle_mocks",
        "@abseil-cpp//absl/strings",
    ],
)

envoy_extension_cc_test(
    name = "file_event_impl_test",
    srcs = ["file_event_impl_test.cc"],
    extension_names = ["envoy.io_socket.user_space"],
    deps = [
        "//envoy/event:file_event_interface",
        "//source/common/event:dispatcher_includes",
        "//source/common/event:dispatcher_lib",
        "//source/extensions/io_socket/user_space:file_event_lib",
        "//source/extensions/io_socket/user_space:io_handle_lib",
        "//test/mocks:common_lib",
        "//test/test_common:environment_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "io_handle_impl_test",
    srcs = ["io_handle_impl_test.cc"],
    extension_names = ["envoy.io_socket.user_space"],
    deps = [
        ":user_space_mocks",
        "//source/common/common:utility_lib",
        "//source/common/network:address_lib",
        "//source/common/stream_info:filter_state_lib",
        "//source/extensions/io_socket/user_space:io_handle_impl_lib",
        "//test/mocks/event:event_mocks",
        "//test/test_common:logging_lib",
        "//test/test_common:test_runtime_lib",
    ],
)

envoy_extension_cc_test(
    name = "connection_compatibility_test",
    srcs = ["connection_compatibility_test.cc"],
    extension_names = ["envoy.io_socket.user_space"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "coverage": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/common/common:utility_lib",
        "//source/common/event:dispatcher_includes",
        "//source/common/network:address_lib",
        "//source/common/network:connection_lib",
        "//source/common/network:listen_socket_lib",
        "//source/extensions/io_socket/user_space:io_handle_impl_lib",
        "//test/mocks/event:event_mocks",
        "//test/mocks/network:network_mocks",
        "//test/test_common:network_utility_lib",
        "//test/test_common:test_runtime_lib",
    ],
)

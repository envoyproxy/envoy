load("@rules_python//python:defs.bzl", "py_binary")
load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_extension",
    "envoy_cc_library",
    "envoy_extension_package",
    "envoy_select_enable_http3",
)
load(":bpf_object.bzl", "bpf_object")

licenses(["notice"])  # Apache 2

envoy_extension_package()

bpf_object(
    name = "route_bpf_obj",
    src = "route.bpf.c",
    out = "route.bpf.o",
    hdrs = ["routing_config.h"],
    tags = ["skip_on_windows"],
    target_compatible_with = ["@platforms//os:linux"],
    deps = ["@libbpf//:bpf"],
)

py_binary(
    name = "embed_bpf_object",
    srcs = ["embed_bpf_object.py"],
)

genrule(
    name = "route_bpf_embed",
    srcs = [":route_bpf_obj"],
    outs = ["route_bpf_embedded.h"],
    cmd = "$(location :embed_bpf_object) $< $@",
    tags = ["skip_on_windows"],
    target_compatible_with = ["@platforms//os:linux"],
    tools = [":embed_bpf_object"],
)

envoy_cc_library(
    name = "scoped_fd_lib",
    srcs = ["scoped_fd.cc"],
    hdrs = ["scoped_fd.h"],
    tags = ["skip_on_windows"],
    deps = [
        "//envoy/common:base_includes",
        "//source/common/api:os_sys_calls_lib",
    ],
)

envoy_cc_library(
    name = "bpf_lib",
    srcs = ["bpf.cc"],
    hdrs = ["bpf.h"],
    tags = ["skip_on_windows"],
    deps = [
        ":scoped_fd_lib",
        "//envoy/common:base_includes",
        "//envoy/common:exception_lib",
        "//source/common/api:os_sys_calls_lib",
        "//source/common/common:cleanup_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/types:span",
    ] + select({
        "//bazel:linux": ["//bazel/deps:libbpf"],
        "//conditions:default": [],
    }),
)

envoy_cc_library(
    name = "listener_generation_lib",
    srcs = envoy_select_enable_http3(["listener_generation.cc"]) + select({
        "//bazel:linux": ["route_bpf_embedded.h"],
        "//conditions:default": [],
    }),
    hdrs = envoy_select_enable_http3([
        "listener_generation.h",
        "routing_config.h",
    ]),
    external_deps = ["ssl"],
    tags = ["skip_on_windows"],
    deps = envoy_select_enable_http3([
        ":bpf_lib",
        ":scoped_fd_lib",
        "//envoy/common:exception_lib",
        "//envoy/network:address_interface",
        "//source/common/api:os_sys_calls_lib",
        "//source/common/common:assert_lib",
        "//source/common/common:minimal_logger_lib",
        "//source/common/common:safe_memcpy_lib",
        "//source/common/network:socket_option_lib",
        "//source/common/quic:envoy_quic_connection_id_generator_factory_interface",
        "@abseil-cpp//absl/base",
        "@abseil-cpp//absl/strings",
        "@quiche//:quic_core_connection_id_generator_interface_lib",
        "@quiche//:quic_core_crypto_random_lib",
    ]),
)

envoy_cc_extension(
    name = "listener_generation_config",
    srcs = envoy_select_enable_http3(["config.cc"]),
    hdrs = envoy_select_enable_http3(["config.h"]),
    tags = ["skip_on_windows"],
    deps = envoy_select_enable_http3([
        ":bpf_lib",
        ":listener_generation_lib",
        "//envoy/common:exception_lib",
        "//envoy/registry",
        "//envoy/server:hot_restart_interface",
        "//envoy/server:options_interface",
        "//source/common/api:os_sys_calls_lib",
        "//source/common/common:utility_lib",
        "//source/common/protobuf:utility_lib",
        "//source/common/quic:envoy_quic_connection_id_generator_factory_interface",
        "@envoy_api//envoy/extensions/quic/connection_id_generator/listener_generation/v3:pkg_cc_proto",
    ]),
)

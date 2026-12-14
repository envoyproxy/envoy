load("@base_pip3//:requirements.bzl", "requirement")
load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_test_binary",
    "envoy_package",
    "envoy_py_test",
    "envoy_select_enable_http3",
)
load("//source/extensions/quic/connection_id_generator/listener_generation:bpf_object.bzl", "bpf_object")
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_benchmark_test",
    "envoy_extension_cc_benchmark_binary",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_test(
    name = "listener_generation_test",
    srcs = envoy_select_enable_http3(["listener_generation_test.cc"]),
    extension_names = ["envoy.quic.connection_id_generator.listener_generation"],
    external_deps = ["ssl"],
    rbe_pool = "6gig",
    tags = ["skip_on_windows"],
    deps = envoy_select_enable_http3([
        "//source/common/buffer:buffer_lib",
        "//source/common/common:safe_memcpy_lib",
        "//source/common/network:address_lib",
        "//source/extensions/quic/connection_id_generator/listener_generation:bpf_lib",
        "//source/extensions/quic/connection_id_generator/listener_generation:listener_generation_lib",
        "//test/mocks/api:api_mocks",
        "//test/mocks/network:network_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:threadsafe_singleton_injector_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/strings",
        "@quiche//:quic_test_tools_mock_random_lib",
        "@quiche//:quic_test_tools_test_utils_lib",
    ]),
)

envoy_extension_cc_test(
    name = "config_test",
    srcs = envoy_select_enable_http3(["config_test.cc"]),
    extension_names = ["envoy.quic.connection_id_generator.listener_generation"],
    rbe_pool = "6gig",
    tags = ["skip_on_windows"],
    deps = envoy_select_enable_http3([
        "//source/common/network:address_lib",
        "//source/extensions/quic/connection_id_generator/listener_generation:listener_generation_config",
        "//source/extensions/quic/connection_id_generator/listener_generation:listener_generation_lib",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:factory_context_mocks",
        "//test/test_common:environment_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/quic/connection_id_generator/listener_generation/v3:pkg_cc_proto",
    ]),
)

envoy_extension_cc_benchmark_binary(
    name = "listener_generation_speed_test",
    srcs = envoy_select_enable_http3(["listener_generation_speed_test.cc"]),
    extension_names = ["envoy.quic.connection_id_generator.listener_generation"],
    external_deps = ["ssl"],
    rbe_pool = {"build": "linux_x64_small"},
    tags = ["skip_on_windows"],
    deps = envoy_select_enable_http3([
        "//source/common/buffer:buffer_lib",
        "//source/common/common:assert_lib",
        "//source/common/quic:envoy_deterministic_connection_id_generator_lib",
        "//source/extensions/quic/connection_id_generator/listener_generation:listener_generation_lib",
        "@benchmark",
        "@quiche//:quic_core_crypto_random_lib",
    ]),
)

envoy_extension_benchmark_test(
    name = "listener_generation_speed_test_benchmark_test",
    benchmark_binary = "listener_generation_speed_test",
    extension_names = ["envoy.quic.connection_id_generator.listener_generation"],
    tags = ["skip_on_windows"],
)

envoy_extension_cc_test(
    name = "route_bpf_test",
    srcs = envoy_select_enable_http3(["route_bpf_test.cc"]),
    data = ["//source/extensions/quic/connection_id_generator/listener_generation:route_bpf_obj"],
    extension_names = ["envoy.quic.connection_id_generator.listener_generation"],
    tags = [
        "manual",
        "no-sandbox",
        "skip_on_windows",
    ],
    target_compatible_with = ["@platforms//os:linux"],
    deps = envoy_select_enable_http3([
        "//envoy/common:base_includes",
        "//source/extensions/quic/connection_id_generator/listener_generation:bpf_lib",
        "//source/extensions/quic/connection_id_generator/listener_generation:listener_generation_lib",
        "//source/extensions/quic/connection_id_generator/listener_generation:scoped_fd_lib",
        "//test/test_common:environment_lib",
        "//test/test_common:status_utility_lib",
    ]),
)

bpf_object(
    name = "select_timing_bpf_obj",
    src = "select_timing.bpf.c",
    out = "select_timing.bpf.o",
    tags = ["skip_on_windows"],
    target_compatible_with = ["@platforms//os:linux"],
    deps = ["@libbpf//:bpf"],
)

genrule(
    name = "select_timing_bpf_embed",
    srcs = [":select_timing_bpf_obj"],
    outs = ["select_timing_bpf_embedded.h"],
    cmd = "$(location //source/extensions/quic/connection_id_generator/listener_generation:embed_bpf_object) $< $@",
    tags = ["skip_on_windows"],
    target_compatible_with = ["@platforms//os:linux"],
    tools = ["//source/extensions/quic/connection_id_generator/listener_generation:embed_bpf_object"],
)

envoy_extension_cc_benchmark_binary(
    name = "route_bpf_speed_test",
    srcs = envoy_select_enable_http3([
        "route_bpf_speed_test.cc",
        "select_timing_bpf_embedded.h",
        "//source/extensions/quic/connection_id_generator/listener_generation:route_bpf_embedded.h",
    ]),
    extension_names = ["envoy.quic.connection_id_generator.listener_generation"],
    external_deps = ["ssl"],
    rbe_pool = {"build": "linux_x64_small"},
    tags = [
        "manual",
        "no-sandbox",
        "skip_on_windows",
    ],
    deps = envoy_select_enable_http3([
        "//bazel/deps:libbpf",
        "//envoy/common:exception_lib",
        "//source/common/common:assert_lib",
        "//source/common/common:utility_lib",
        "//source/common/quic:envoy_deterministic_connection_id_generator_lib",
        "//source/extensions/quic/connection_id_generator/listener_generation:bpf_lib",
        "//source/extensions/quic/connection_id_generator/listener_generation:listener_generation_lib",
        "//test/mocks/network:network_mocks",
        "//test/test_common:network_utility_lib",
        "@abseil-cpp//absl/strings",
        "@benchmark",
    ]),
)

envoy_extension_benchmark_test(
    name = "route_bpf_speed_test_benchmark_test",
    benchmark_binary = "route_bpf_speed_test",
    extension_names = ["envoy.quic.connection_id_generator.listener_generation"],
    tags = [
        "manual",
        "no-sandbox",
        "skip_on_windows",
    ],
    target_compatible_with = ["@platforms//os:linux"],
)

envoy_cc_test_binary(
    name = "envoy_main",
    srcs = ["envoy_main.cc"],
    rbe_pool = "linux_x64_small",
    tags = ["manual"],
    deps = [
        "//source/exe:envoy_main_common_with_core_extensions_lib",
        "//source/exe:platform_impl_lib",
        "//source/extensions/clusters/static:static_cluster_lib",
        "//source/extensions/config_subscription/filesystem:filesystem_subscription_lib",
        "//source/extensions/config_subscription/grpc:grpc_subscription_lib",
        "//source/extensions/quic/connection_id_generator/listener_generation:listener_generation_config",
        "//source/extensions/transport_sockets/tls:config",
    ],
)

envoy_py_test(
    name = "listener_generation_e2e_test",
    srcs = ["listener_generation_e2e_test.py"],
    args = [
        "--envoy-binary=$(location :envoy_main)",
        "--server-cert=$(location //test/config/integration/certs:servercert.pem)",
        "--server-key=$(location //test/config/integration/certs:serverkey.pem)",
    ],
    data = [
        ":envoy_main",
        "//test/config/integration/certs:servercert.pem",
        "//test/config/integration/certs:serverkey.pem",
    ],
    main = "listener_generation_e2e_test.py",
    tags = [
        "manual",
        "no-sandbox",
        "nocoverage",
        "skip_on_windows",
    ],
    target_compatible_with = ["@platforms//os:linux"] + select({
        "//bazel:disable_http3": ["@platforms//:incompatible"],
        "//conditions:default": [],
    }) + select({
        "//bazel:disable_hot_restart_or_admin": ["@platforms//:incompatible"],
        "//conditions:default": [],
    }),
    deps = [
        requirement("aiohttp"),
        requirement("aioquic"),
    ],
)

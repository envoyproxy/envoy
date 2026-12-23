load("@rules_go//go:def.bzl", "go_library", "go_test")
load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_library",
    "envoy_extension_package",
)

licenses(["notice"])  # Apache 2

envoy_extension_package()

envoy_cc_library(
    name = "dynamic_modules_lib",
    srcs = [
        "background_fetch_manager.cc",
        "dynamic_module_stats.cc",
        "dynamic_modules.cc",
        "module_registry.cc",
        "program_init_state.cc",
    ] + select({
        "//bazel:windows_x86_64": ["win32/dynamic_modules.cc"],
        "//conditions:default": ["posix/dynamic_modules.cc"],
    }),
    hdrs = [
        "background_fetch_manager.h",
        "dynamic_module_stats.h",
        "dynamic_modules.h",
        "module_registry.h",
        "program_init_state.h",
    ],
    external_deps = ["ssl"],
    deps = [
        "//envoy/common:exception_lib",
        "//envoy/common:optref_lib",
        "//envoy/event:dispatcher_interface",
        "//envoy/event:timer_interface",
        "//envoy/init:manager_interface",
        "//envoy/server:factory_context_interface",
        "//envoy/singleton:instance_interface",
        "//envoy/singleton:manager_interface",
        "//envoy/stats:stats_interface",
        "//source/common/common:assert_lib",
        "//source/common/common:hex_lib",
        "//source/common/common:logger_lib",
        "//source/common/common:macros",
        "//source/common/common:thread_lib",
        "//source/common/common:utility_lib",
        "//source/common/config:remote_data_fetcher_lib",
        "//source/common/protobuf:utility_lib",
        "//source/common/runtime:runtime_features_lib",
        "//source/common/stats:utility_lib",
        "//source/extensions/common/wasm:remote_async_datasource_lib",
        "//source/extensions/dynamic_modules/abi",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/types:span",
        "@envoy_api//envoy/config/bootstrap/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/dynamic_modules/v3:pkg_cc_proto",
    ],
)

envoy_cc_library(
    name = "metric_registry",
    hdrs = ["metric_registry.h"],
    deps = [
        "//envoy/common:optref_lib",
        "//envoy/stats:stats_interface",
        "//source/common/common:assert_lib",
        "//source/common/stats:symbol_table_lib",
        "//source/common/stats:utility_lib",
        "@abseil-cpp//absl/types:variant",
    ],
)

envoy_cc_library(
    name = "scheduler_lib",
    hdrs = ["scheduler.h"],
    deps = [
        "//envoy/event:dispatcher_interface",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/synchronization",
    ],
)

envoy_cc_library(
    name = "abi_context_accessors_lib",
    srcs = ["abi_context_accessors.cc"],
    hdrs = [
        "abi_context_accessors.h",
        "abi_conversions.h",
    ],
    deps = [
        "//envoy/common:optref_lib",
        "//envoy/formatter:http_formatter_context_interface",
        "//envoy/http:header_map_interface",
        "//envoy/registry",
        "//envoy/stream_info:stream_info_interface",
        "//source/common/common:minimal_logger_lib",
        "//source/common/config:metadata_lib",
        "//source/common/grpc:common_lib",
        "//source/common/http:header_map_lib",
        "//source/common/http:utility_lib",
        "//source/common/protobuf",
        "//source/common/router:string_accessor_lib",
        "//source/extensions/dynamic_modules/abi",
        "@abseil-cpp//absl/strings",
    ],
)

envoy_cc_library(
    name = "abi_impl",
    srcs = ["abi_impl.cc"],
    deps = [
        ":dynamic_modules_lib",
        "//envoy/local_info:local_info_interface",
        "//envoy/runtime:runtime_interface",
        "//envoy/server:factory_context_interface",
        "//envoy/server/overload:load_shed_point_interface",
        "//source/common/common:assert_lib",
        "//source/common/common:logger_lib",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/synchronization",
    ],
    alwayslink = True,
)

go_library(
    name = "go_sdk_shared",
    srcs = [
        "sdk/go/shared/bootstrap.go",
        "sdk/go/shared/bootstrap_api.go",
        "sdk/go/shared/cluster.go",
        "sdk/go/shared/cluster_api.go",
        "sdk/go/shared/common.go",
        "sdk/go/shared/early_header_mutation.go",
        "sdk/go/shared/early_header_mutation_api.go",
        "sdk/go/shared/header_formatter.go",
        "sdk/go/shared/header_formatter_api.go",
        "sdk/go/shared/headers.go",
        "sdk/go/shared/http.go",
        "sdk/go/shared/http_api.go",
        "sdk/go/shared/listener_api.go",
        "sdk/go/shared/listener_base.go",
        "sdk/go/shared/network_api.go",
        "sdk/go/shared/network_base.go",
        "sdk/go/shared/stats_sink.go",
        "sdk/go/shared/stats_sink_api.go",
        "sdk/go/shared/tracer.go",
        "sdk/go/shared/tracer_api.go",
        "sdk/go/shared/types.go",
        "sdk/go/shared/udp_listener_api.go",
        "sdk/go/shared/udp_listener_base.go",
    ],
    cgo = True,
    importpath = "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/shared",
    visibility = ["//visibility:public"],
)

go_library(
    name = "go_sdk",
    srcs = ["sdk/go/sdk.go"],
    cgo = True,
    importpath = "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go",
    visibility = ["//visibility:public"],
    deps = [
        "//source/extensions/dynamic_modules:go_sdk_shared",
    ],
)

go_library(
    name = "go_sdk_internal_buffer",
    srcs = ["sdk/go/internal/buffer/buffer.go"],
    importpath = "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/internal/buffer",
    visibility = ["//visibility:public"],
)

go_library(
    name = "go_sdk_internal_recovery",
    srcs = ["sdk/go/internal/recovery/recovery.go"],
    importpath = "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/internal/recovery",
    visibility = ["//visibility:public"],
)

go_test(
    name = "go_sdk_internal_recovery_test",
    srcs = ["sdk/go/internal/recovery/recovery_test.go"],
    embed = [":go_sdk_internal_recovery"],
)

go_library(
    name = "go_sdk_internal_scheduler",
    srcs = ["sdk/go/internal/scheduler/scheduler.go"],
    importpath = "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/internal/scheduler",
    visibility = ["//test/extensions/dynamic_modules:__pkg__"],
)

exports_files(
    [
        "sdk/go/internal/scheduler/scheduler_test.go",
        "sdk/go/memory/memory_test.go",
        "sdk/go/shared/headers_test.go",
        "sdk/go/shared/types_test.go",
    ],
    visibility = ["//test/extensions/dynamic_modules:__pkg__"],
)

go_library(
    name = "go_sdk_abi",
    srcs = [
        "sdk/go/abi/bootstrap.go",
        "sdk/go/abi/cluster.go",
        "sdk/go/abi/common.go",
        "sdk/go/abi/early_header_mutation.go",
        "sdk/go/abi/handle.go",
        "sdk/go/abi/header_formatter.go",
        "sdk/go/abi/internal.go",
        "sdk/go/abi/listener.go",
        "sdk/go/abi/network.go",
        "sdk/go/abi/panic_barrier.go",
        "sdk/go/abi/tracer.go",
        "sdk/go/abi/udp_listener.go",
        "//source/extensions/dynamic_modules/abi:abi.h",
    ],
    cgo = True,
    clinkopts = select({
        "//bazel:darwin_any": [
            "-Wl,-undefined,dynamic_lookup",
        ],
        "//conditions:default": [],
    }),
    importpath = "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/abi",
    visibility = ["//visibility:public"],
    deps = [
        "//source/extensions/dynamic_modules:go_sdk",
        "//source/extensions/dynamic_modules:go_sdk_internal_buffer",
        "//source/extensions/dynamic_modules:go_sdk_internal_recovery",
        "//source/extensions/dynamic_modules:go_sdk_internal_scheduler",
        "//source/extensions/dynamic_modules:go_sdk_shared",
    ],
)

go_library(
    name = "go_sdk_memory",
    srcs = [
        "sdk/go/memory/memory.go",
        "//source/extensions/dynamic_modules/abi:abi.h",
    ],
    cgo = True,
    importpath = "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/memory",
    visibility = ["//visibility:public"],
    deps = ["//source/extensions/dynamic_modules:go_sdk_internal_recovery"],
)

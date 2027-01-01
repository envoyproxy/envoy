load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_extension",
    "envoy_cc_library",
    "envoy_extension_package",
)

licenses(["notice"])  # Apache 2

envoy_extension_package()

envoy_cc_library(
    name = "filter_config_lib",
    srcs = ["filter_config.cc"],
    hdrs = ["filter_config.h"],
    deps = [
        "//envoy/event:dispatcher_thread_deletable",
        "//envoy/secret:secret_manager_interface",
        "//envoy/secret:secret_provider_interface",
        "//envoy/server/overload:load_shed_point_interface",
        "//envoy/thread_local:thread_local_interface",
        "//source/common/common:minimal_logger_lib",
        "//source/common/common:thread_lib",
        "//source/common/protobuf:utility_lib",
        "//source/common/secret:secret_provider_impl_lib",
        "//source/extensions/dynamic_modules:dynamic_modules_lib",
        "//source/extensions/dynamic_modules:metric_registry",
        "//source/extensions/dynamic_modules:scheduler_lib",
        "//source/extensions/filters/http/common:pass_through_filter_lib",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
    ],
)

envoy_cc_library(
    name = "filter_lib",
    srcs = ["filter.cc"],
    hdrs = ["filter.h"],
    deps = [
        ":filter_config_lib",
        "//envoy/event:dispatcher_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/event:deferred_task",
        "//source/common/tracing:null_span_lib",
        "//source/extensions/dynamic_modules:scheduler_lib",
        "//source/extensions/filters/http/common:pass_through_filter_lib",
    ],
)

envoy_cc_library(
    name = "factory_lib",
    srcs = ["factory.cc"],
    hdrs = ["factory.h"],
    deps = [
        ":abi_impl",
        ":filter_config_lib",
        ":filter_lib",
        "//envoy/server/overload:load_shed_point_interface",
        "//source/extensions/dynamic_modules:dynamic_modules_lib",
        "//source/extensions/filters/http/common:factory_base_lib",
        "@abseil-cpp//absl/strings",
        "@envoy_api//envoy/extensions/filters/http/dynamic_modules/v3:pkg_cc_proto",
    ],
)

envoy_cc_extension(
    name = "factory_registration",
    srcs = ["factory_registration.cc"],
    deps = [
        ":factory_lib",
    ],
)

envoy_cc_library(
    name = "abi_impl",
    srcs = ["abi_impl.cc"],
    deps = [
        ":filter_lib",
        "//envoy/registry",
        "//source/common/http:utility_lib",
        "//source/common/network:upstream_socket_options_filter_state_lib",
        "//source/common/router:string_accessor_lib",
        "//source/common/runtime:runtime_features_lib",
        "//source/common/stats:utility_lib",
        "//source/common/tracing:null_span_lib",
        "//source/common/tracing:tracer_lib",
        "//source/extensions/dynamic_modules:abi_context_accessors_lib",
        "//source/extensions/dynamic_modules:abi_impl",
        "//source/extensions/dynamic_modules:dynamic_modules_lib",
        "//source/extensions/filters/http/common:pass_through_filter_lib",
        "@abseil-cpp//absl/base:core_headers",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
    ],
    alwayslink = True,
)

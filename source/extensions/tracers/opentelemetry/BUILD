load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_extension",
    "envoy_cc_library",
    "envoy_extension_package",
)

licenses(["notice"])  # Apache 2

# Trace driver for OpenTelemetry: https://opentelemetry.io/

envoy_extension_package()

envoy_cc_extension(
    name = "config",
    srcs = ["config.cc"],
    hdrs = ["config.h"],
    deps = [
        ":opentelemetry_tracer_lib",
        "//source/extensions/tracers/common:factory_base_lib",
        "@envoy_api//envoy/config/trace/v3:pkg_cc_proto",
    ],
)

envoy_cc_library(
    name = "opentelemetry_tracer_lib",
    srcs = [
        "b3_span_context.cc",
        "opentelemetry_tracer_impl.cc",
        "tracer.cc",
    ],
    hdrs = [
        "b3_span_context.h",
        "opentelemetry_tracer_impl.h",
        "tracer.h",
    ],
    copts = [
        # Make sure that headers included from opentelemetry-api use Abseil from Envoy
        # https://github.com/open-telemetry/opentelemetry-cpp/blob/v1.14.0/api/BUILD#L32
        "-DHAVE_ABSEIL",
    ],
    deps = [
        ":span_context_lib",
        ":trace_exporter",
        "//envoy/thread_local:thread_local_interface",
        "//envoy/tracing:trace_context_interface",
        "//source/common/config:utility_lib",
        "//source/common/grpc:common_lib",
        "//source/common/http:http_service_headers_lib",
        "//source/common/singleton:const_singleton",
        "//source/common/tracing:http_tracer_lib",
        "//source/common/tracing:trace_context_lib",
        "//source/common/tracing:tracer_config_lib",
        "//source/common/tracing:tracer_lib",
        "//source/common/tracing:tracing_validation_lib",
        "//source/extensions/tracers/common:factory_base_lib",
        "//source/extensions/tracers/opentelemetry/resource_detectors:resource_detector_lib",
        "//source/extensions/tracers/opentelemetry/samplers:sampler_lib",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:string_view",
        "@envoy_api//envoy/config/trace/v3:pkg_cc_proto",
        "@opentelemetry-cpp//api",
        "@opentelemetry-proto//:trace_proto_cc",
        "@opentelemetry-proto//:trace_service_proto_cc",
    ],
)

envoy_cc_library(
    name = "span_context_lib",
    srcs = [
        "span_context_extractor.cc",
    ],
    hdrs = [
        "span_context.h",
        "span_context_extractor.h",
    ],
    deps = [
        "//envoy/common:exception_lib",
        "//envoy/tracing:tracer_interface",
        "//source/common/common:statusor_lib",
        "//source/common/http:header_map_lib",
        "//source/common/tracing:trace_context_lib",
        "//source/common/tracing:tracing_validation_lib",
        "@abseil-cpp//absl/status:statusor",
    ],
)

envoy_cc_library(
    name = "trace_exporter",
    srcs = [
        "grpc_trace_exporter.cc",
        "http_trace_exporter.cc",
        "otlp_utils.cc",
    ],
    hdrs = [
        "grpc_trace_exporter.h",
        "http_trace_exporter.h",
        "otlp_utils.h",
        "trace_exporter.h",
    ],
    deps = [
        "//envoy/config:typed_config_interface",
        "//envoy/grpc:async_client_manager_interface",
        "//envoy/server:factory_context_interface",
        "//envoy/server:tracer_config_interface",
        "//envoy/upstream:cluster_manager_interface",
        "//source/common/grpc:typed_async_client_lib",
        "//source/common/http:async_client_utility_lib",
        "//source/common/http:header_map_lib",
        "//source/common/http:http_service_headers_lib",
        "//source/common/http:message_lib",
        "//source/common/http:utility_lib",
        "//source/common/protobuf",
        "//source/common/tracing:trace_context_lib",
        "//source/common/version:version_lib",
        "//source/server:generic_factory_context_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@opentelemetry-cpp//api",
        "@opentelemetry-proto//:trace_proto_cc",
        "@opentelemetry-proto//:trace_service_proto_cc",
    ],
)

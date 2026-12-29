load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_extension",
    "envoy_cc_library",
    "envoy_extension_package",
)

licenses(["notice"])  # Apache 2

envoy_extension_package()

envoy_cc_library(
    name = "local_cache_lib",
    srcs = ["local_cache.cc"],
    hdrs = ["local_cache.h"],
    deps = [
        "//envoy/common:time_interface",
        "//envoy/http:header_map_interface",
        "//envoy/network:connection_interface",
        "//envoy/ssl:connection_interface",
        "//envoy/stats:stats_interface",
        "//envoy/stats:stats_macros",
        "//source/common/common:safe_memcpy_lib",
        "//source/common/crypto:utility_lib",
        "//source/common/http:utility_lib",
        "//source/common/protobuf:utility_lib",
        "//source/extensions/filters/common/ext_authz:ext_authz_interface",
        "//source/extensions/filters/http/ext_authz",
        "//source/extensions/filters/http/ext_authz:auth_cache_interface",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/synchronization",
        "@envoy_api//envoy/extensions/http/ext_authz/cache/local/v3:pkg_cc_proto",
    ],
)

envoy_cc_extension(
    name = "config",
    srcs = ["config.cc"],
    hdrs = ["config.h"],
    deps = [
        ":local_cache_lib",
        "//envoy/registry",
        "//source/common/http:headers_lib",
        "//source/common/protobuf:utility_lib",
        "//source/extensions/filters/http/ext_authz:auth_cache_interface",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/strings",
        "@envoy_api//envoy/extensions/http/ext_authz/cache/local/v3:pkg_cc_proto",
    ],
)

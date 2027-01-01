load("@protobuf//bazel:cc_proto_library.bzl", "cc_proto_library")
load("@protobuf//bazel:proto_library.bzl", "proto_library")
load("@rules_cc//cc:defs.bzl", "cc_library")
load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_library",
    "envoy_extension_package",
)

licenses(["notice"])  # Apache 2

envoy_extension_package()

envoy_cc_library(
    name = "envoy_null_vm_wasm_api",
    hdrs = [
        "envoy_null_vm_wasm_api.h",
        "envoy_proxy_wasm_api.h",
    ],
    deps = [
        "@proxy-wasm-cpp-sdk//:api_lib",
        "@proxy-wasm-cpp-sdk//:common_lib",
    ],
    alwayslink = 1,
)

envoy_cc_library(
    name = "envoy_null_plugin",
    hdrs = [
        "envoy_null_plugin.h",
        "envoy_proxy_wasm_api.h",
    ],
    deps = [
        ":declare_property_cc_proto",
        ":decrypt_cc_proto",
        ":encrypt_cc_proto",
        ":set_envoy_filter_state_cc_proto",
        ":sign_cc_proto",
        ":verify_signature_cc_proto",
        "//source/common/grpc:async_client_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
    ],
    alwayslink = 1,
)

# NB: this target is compiled to Wasm. Hence the generic rule.
cc_library(
    name = "envoy_proxy_wasm_api_lib",
    srcs = ["envoy_proxy_wasm_api.cc"],
    hdrs = ["envoy_proxy_wasm_api.h"],
    tags = ["manual"],
    deps = [
        ":declare_property_cc_proto",
        ":decrypt_cc_proto",
        ":encrypt_cc_proto",
        ":node_subset_cc_proto",
        ":set_envoy_filter_state_cc_proto",
        ":sign_cc_proto",
        ":verify_signature_cc_proto",
        "@proxy-wasm-cpp-sdk//:proxy_wasm_intrinsics",
    ],
    alwayslink = 1,
)

filegroup(
    name = "envoy_proxy_wasm_api_js",
    srcs = ["envoy_proxy_wasm_api.js"],
    visibility = ["//visibility:public"],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
proto_library(
    name = "declare_property_proto",
    srcs = ["declare_property.proto"],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
cc_proto_library(
    name = "declare_property_cc_proto",
    deps = [":declare_property_proto"],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
proto_library(
    name = "verify_signature_proto",
    srcs = ["verify_signature.proto"],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
cc_proto_library(
    name = "verify_signature_cc_proto",
    deps = [":verify_signature_proto"],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
proto_library(
    name = "node_subset_proto",
    srcs = ["node_subset.proto"],
    deps = [
        "@protobuf//:struct_proto",
    ],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
cc_proto_library(
    name = "node_subset_cc_proto",
    deps = [
        ":node_subset_proto",
        # "@protobuf//:protoc_lib",
    ],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
proto_library(
    name = "set_envoy_filter_state_proto",
    srcs = ["set_envoy_filter_state.proto"],
    deps = [
        "declare_property_proto",
    ],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
cc_proto_library(
    name = "set_envoy_filter_state_cc_proto",
    deps = [":set_envoy_filter_state_proto"],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
proto_library(
    name = "sign_proto",
    srcs = ["sign.proto"],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
cc_proto_library(
    name = "sign_cc_proto",
    deps = [":sign_proto"],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
proto_library(
    name = "encrypt_proto",
    srcs = ["encrypt.proto"],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
cc_proto_library(
    name = "encrypt_cc_proto",
    deps = [":encrypt_proto"],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
proto_library(
    name = "decrypt_proto",
    srcs = ["decrypt.proto"],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
cc_proto_library(
    name = "decrypt_cc_proto",
    deps = [":decrypt_proto"],
)

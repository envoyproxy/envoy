load("@protobuf//bazel:cc_proto_library.bzl", "cc_proto_library")
load("@protobuf//bazel:proto_library.bzl", "proto_library")
load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_test_library",
    "envoy_package",
)
load("//bazel:envoy_select.bzl", "envoy_select_wasm_v8_bool")
load("//bazel/wasm:wasm.bzl", "envoy_wasm_cc_binary", "wasm_rust_binary")

licenses(["notice"])  # Apache 2

envoy_package()

wasm_rust_binary(
    name = "async_call_rust.wasm",
    srcs = ["async_call_rust.rs"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = [
        "@proxy-wasm-rust-sdk//:proxy_wasm",
        "@proxy-wasm-rust-sdk//bazel/cargo/remote:log",
    ],
)

wasm_rust_binary(
    name = "body_rust.wasm",
    srcs = ["body_rust.rs"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = [
        "@proxy-wasm-rust-sdk//:proxy_wasm",
        "@proxy-wasm-rust-sdk//bazel/cargo/remote:log",
    ],
)

wasm_rust_binary(
    name = "close_stream_rust.wasm",
    srcs = ["close_stream_rust.rs"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = [
        "@proxy-wasm-rust-sdk//:proxy_wasm",
        "@proxy-wasm-rust-sdk//bazel/cargo/remote:log",
    ],
)

wasm_rust_binary(
    name = "deferred_data_rust.wasm",
    srcs = ["deferred_data_rust.rs"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = [
        "@proxy-wasm-rust-sdk//:proxy_wasm",
    ],
)

wasm_rust_binary(
    name = "grpc_call_rust.wasm",
    srcs = ["grpc_call_rust.rs"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = [
        "@cu//:protobuf",
        "@proxy-wasm-rust-sdk//:proxy_wasm",
        "@proxy-wasm-rust-sdk//bazel/cargo/remote:log",
    ],
)

wasm_rust_binary(
    name = "grpc_stream_rust.wasm",
    srcs = ["grpc_stream_rust.rs"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = [
        "@cu//:protobuf",
        "@proxy-wasm-rust-sdk//:proxy_wasm",
        "@proxy-wasm-rust-sdk//bazel/cargo/remote:log",
    ],
)

wasm_rust_binary(
    name = "headers_rust.wasm",
    srcs = ["headers_rust.rs"],
    precompile = envoy_select_wasm_v8_bool(),
    wasi = True,
    deps = [
        "@proxy-wasm-rust-sdk//:proxy_wasm",
        "@proxy-wasm-rust-sdk//bazel/cargo/remote:log",
    ],
)

wasm_rust_binary(
    name = "metadata_rust.wasm",
    srcs = ["metadata_rust.rs"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = [
        "@proxy-wasm-rust-sdk//:proxy_wasm",
        "@proxy-wasm-rust-sdk//bazel/cargo/remote:log",
    ],
)

wasm_rust_binary(
    name = "panic_rust.wasm",
    srcs = ["panic_rust.rs"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = [
        "@proxy-wasm-rust-sdk//:proxy_wasm",
        "@proxy-wasm-rust-sdk//bazel/cargo/remote:log",
    ],
)

wasm_rust_binary(
    name = "resume_call_rust.wasm",
    srcs = ["resume_call_rust.rs"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = [
        "@proxy-wasm-rust-sdk//:proxy_wasm",
        "@proxy-wasm-rust-sdk//bazel/cargo/remote:log",
    ],
)

wasm_rust_binary(
    name = "shared_data_rust.wasm",
    srcs = ["shared_data_rust.rs"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = [
        "@proxy-wasm-rust-sdk//:proxy_wasm",
        "@proxy-wasm-rust-sdk//bazel/cargo/remote:log",
    ],
)

wasm_rust_binary(
    name = "shared_queue_rust.wasm",
    srcs = ["shared_queue_rust.rs"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = [
        "@proxy-wasm-rust-sdk//:proxy_wasm",
        "@proxy-wasm-rust-sdk//bazel/cargo/remote:log",
    ],
)

envoy_cc_test_library(
    name = "test_cpp_plugin",
    srcs = [
        "test_async_call_cpp.cc",
        "test_body_cpp.cc",
        "test_close_stream_cpp.cc",
        "test_cpp.cc",
        "test_cpp_null_plugin.cc",
        "test_grpc_call_cpp.cc",
        "test_grpc_stream_cpp.cc",
        "test_resume_call_cpp.cc",
        "test_shared_data_cpp.cc",
        "test_shared_queue_cpp.cc",
    ],
    copts = ["-DNULL_PLUGIN=1"],
    deps = [
        ":test_cc_proto",
        "//source/common/common:assert_lib",
        "//source/common/common:c_smart_ptr_lib",
        "//source/extensions/common/wasm:wasm_hdr",
        "//source/extensions/common/wasm:wasm_lib",
        "//source/extensions/common/wasm/ext:decrypt_cc_proto",
        "//source/extensions/common/wasm/ext:encrypt_cc_proto",
        "//source/extensions/common/wasm/ext:envoy_null_plugin",
        "//source/extensions/common/wasm/ext:sign_cc_proto",
        "@abseil-cpp//absl/container:node_hash_map",
        "@proxy-wasm-cpp-sdk//contrib:contrib_lib",
    ],
)

envoy_wasm_cc_binary(
    name = "headers_cpp.wasm",
    srcs = ["test_cpp.cc"],
    copts = ["-DWASM_TEST_CPP_HEADERS_ONLY=1"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = ["@proxy-wasm-cpp-sdk//contrib:contrib_lib"],
)

envoy_wasm_cc_binary(
    name = "headers_cpp_source.wasm",
    srcs = ["test_cpp.cc"],
    copts = ["-DWASM_TEST_CPP_HEADERS_ONLY=1"],
    deps = ["@proxy-wasm-cpp-sdk//contrib:contrib_lib"],
    # Deliberately NOT precompiled: from-source V8 canary.
)

envoy_wasm_cc_binary(
    name = "advanced_cpp.wasm",
    srcs = ["test_cpp.cc"],
    precompile = envoy_select_wasm_v8_bool(),
    protobuf = "lite",
    deps = [
        ":test_cc_proto",
        "//source/extensions/common/wasm/ext:declare_property_cc_proto",
        "//source/extensions/common/wasm/ext:decrypt_cc_proto",
        "//source/extensions/common/wasm/ext:encrypt_cc_proto",
        "//source/extensions/common/wasm/ext:envoy_proxy_wasm_api_lib",
        "//source/extensions/common/wasm/ext:sign_cc_proto",
        "//source/extensions/common/wasm/ext:verify_signature_cc_proto",
        "@proxy-wasm-cpp-sdk//contrib:contrib_lib",
    ],
)

envoy_wasm_cc_binary(
    name = "body_cpp.wasm",
    srcs = ["test_body_cpp.cc"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = ["@proxy-wasm-cpp-sdk//contrib:contrib_lib"],
)

envoy_wasm_cc_binary(
    name = "async_call_cpp.wasm",
    srcs = ["test_async_call_cpp.cc"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = ["@proxy-wasm-cpp-sdk//contrib:contrib_lib"],
)

envoy_wasm_cc_binary(
    name = "resume_call_cpp.wasm",
    srcs = ["test_resume_call_cpp.cc"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = ["@proxy-wasm-cpp-sdk//contrib:contrib_lib"],
)

envoy_wasm_cc_binary(
    name = "close_stream_cpp.wasm",
    srcs = ["test_close_stream_cpp.cc"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = ["@proxy-wasm-cpp-sdk//contrib:contrib_lib"],
)

envoy_wasm_cc_binary(
    name = "grpc_call_cpp.wasm",
    srcs = ["test_grpc_call_cpp.cc"],
    precompile = envoy_select_wasm_v8_bool(),
    protobuf = "lite",
    deps = [
        ":test_cc_proto",
        "@proxy-wasm-cpp-sdk//contrib:contrib_lib",
    ],
)

envoy_wasm_cc_binary(
    name = "grpc_stream_cpp.wasm",
    srcs = ["test_grpc_stream_cpp.cc"],
    precompile = envoy_select_wasm_v8_bool(),
    protobuf = "lite",
    deps = [
        ":test_cc_proto",
        "@proxy-wasm-cpp-sdk//contrib:contrib_lib",
    ],
)

envoy_wasm_cc_binary(
    name = "shared_data_cpp.wasm",
    srcs = ["test_shared_data_cpp.cc"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = ["@proxy-wasm-cpp-sdk//contrib:contrib_lib"],
)

envoy_wasm_cc_binary(
    name = "shared_queue_cpp.wasm",
    srcs = ["test_shared_queue_cpp.cc"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = ["@proxy-wasm-cpp-sdk//contrib:contrib_lib"],
)

envoy_wasm_cc_binary(
    name = "panic_cpp.wasm",
    srcs = ["test_panic_cpp.cc"],
    precompile = envoy_select_wasm_v8_bool(),
    deps = ["@proxy-wasm-cpp-sdk//contrib:contrib_lib"],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
proto_library(
    name = "test_proto",
    srcs = ["test.proto"],
    deps = [
        "@protobuf//:any_proto",
        "@protobuf//:timestamp_proto",
    ],
)

# NB: this target is compiled both to native code and to Wasm. Hence the generic rule.
cc_proto_library(
    name = "test_cc_proto",
    deps = [":test_proto"],
)

load("@rules_go//go:def.bzl", "go_test")
load(
    "@rules_rust//rust:defs.bzl",
    "rust_clippy",
    "rust_doc_test",
    "rust_test",
)
load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_dyn_module_test",
    "envoy_cc_test",
    "envoy_cc_test_library",
    "envoy_package",
    "envoy_sh_test",
)
load(":abi_exports.bzl", "abi_exports_test_bin")

licenses(["notice"])  # Apache 2

envoy_package()

envoy_cc_dyn_module_test(
    name = "dynamic_modules_test",
    srcs = ["dynamic_modules_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:abi_version_mismatch",
        "//test/extensions/dynamic_modules/test_data/c:no_op",
        "//test/extensions/dynamic_modules/test_data/c:no_program_init",
        "//test/extensions/dynamic_modules/test_data/c:program_child",
        "//test/extensions/dynamic_modules/test_data/c:program_global",
        "//test/extensions/dynamic_modules/test_data/c:program_init_assert",
        "//test/extensions/dynamic_modules/test_data/c:program_init_count",
        "//test/extensions/dynamic_modules/test_data/c:program_init_fail",
        "//test/extensions/dynamic_modules/test_data/c:program_init_fail_once",
        "//test/extensions/dynamic_modules/test_data/c:program_memory_limit",
        "//test/extensions/dynamic_modules/test_data/c:program_memory_usage",
        "//test/extensions/dynamic_modules/test_data/c:program_memory_usage_untracked",
        "//test/extensions/dynamic_modules/test_data/rust:abi_version_mismatch",
        "//test/extensions/dynamic_modules/test_data/rust:no_op",
        "//test/extensions/dynamic_modules/test_data/rust:no_program_init",
        "//test/extensions/dynamic_modules/test_data/rust:program_init_fail",
    ],
    # This is to test dlopen with the current working directory (rundir in Bazel).
    env = {"LD_LIBRARY_PATH": "."},
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        ":util",
        "//source/common/buffer:buffer_lib",
        "//source/common/common:hex_lib",
        "//source/common/crypto:utility_lib",
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/dynamic_modules:abi_impl",
        "//source/extensions/dynamic_modules:dynamic_modules_lib",
        "//source/extensions/dynamic_modules/abi",
        "//test/extensions/dynamic_modules/test_data/c:matcher_no_op_static",
        "//test/extensions/dynamic_modules/test_data/c:program_init_fail_static",
        "//test/extensions/dynamic_modules/test_data/c:program_memory_limit_static",
        "//test/extensions/dynamic_modules/test_data/c:program_memory_usage_static",
        "//test/extensions/dynamic_modules/test_data/rust:listener_no_op_static",
        "//test/extensions/dynamic_modules/test_data/rust:no_op_static",
        "//test/mocks/event:event_mocks",
        "//test/mocks/init:init_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:environment_lib",
        "//test/test_common:logging_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:test_runtime_lib",
        "//test/test_common:thread_factory_for_test_lib",
        "//test/test_common:utility_lib",
        "@abseil-cpp//absl/strings",
        "@envoy_api//envoy/extensions/dynamic_modules/v3:pkg_cc_proto",
    ],
)

envoy_cc_test(
    name = "abi_context_accessors_test",
    srcs = ["abi_context_accessors_test.cc"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "coverage": {"link": "linux_x64_small"},
    },
    deps = [
        "//envoy/registry",
        "//source/common/router:string_accessor_lib",
        "//source/common/stream_info:filter_state_lib",
        "//source/extensions/dynamic_modules:abi_context_accessors_lib",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:logging_lib",
    ],
)

envoy_cc_test(
    name = "abi_impl_test",
    srcs = ["abi_impl_test.cc"],
    # ~780 cases, most of them death tests that each re-exec the binary: ~13 minutes serially
    # under asan on a single-core worker.
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "gcc": {"build": "linux_x64_large"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    shard_count = 8,
    deps = [
        "//source/common/common:minimal_logger_lib",
        "//source/extensions/dynamic_modules:abi_impl",
        "//test/mocks/server:overload_manager_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:utility_lib",
    ],
)

envoy_cc_test(
    name = "worker_runtime_test",
    srcs = ["worker_runtime_test.cc"],
    deps = [
        "//source/extensions/dynamic_modules:dynamic_modules_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:utility_lib",
    ],
)

envoy_cc_test(
    name = "metric_registry_test",
    srcs = ["metric_registry_test.cc"],
    deps = [
        "//source/common/stats:isolated_store_lib",
        "//source/extensions/dynamic_modules:metric_registry",
    ],
)

envoy_cc_test_library(
    name = "util",
    srcs = ["util.cc"],
    hdrs = ["util.h"],
    deps = [
        "//source/common/stats:utility_lib",
        "//source/extensions/dynamic_modules:dynamic_modules_lib",
        "//test/test_common:environment_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_cc_test_library(
    name = "pending_task_lib",
    hdrs = ["pending_task.h"],
    deps = [
        "//source/extensions/dynamic_modules:dynamic_modules_lib",
        "//test/test_common:status_utility_lib",
    ],
)

# We have targets for the tests of SDK itself here so that //test/... will be able to run them.
go_test(
    name = "go_sdk_scheduler_test",
    srcs = ["//source/extensions/dynamic_modules:sdk/go/internal/scheduler/scheduler_test.go"],
    embed = ["//source/extensions/dynamic_modules:go_sdk_internal_scheduler"],
    tags = ["nocoverage"],
)

go_test(
    name = "go_sdk_shared_test",
    srcs = [
        "//source/extensions/dynamic_modules:sdk/go/shared/headers_test.go",
        "//source/extensions/dynamic_modules:sdk/go/shared/types_test.go",
    ],
    embed = ["//source/extensions/dynamic_modules:go_sdk_shared"],
    tags = ["nocoverage"],
)

rust_test(
    name = "rust_sdk_test",
    crate = "//source/extensions/dynamic_modules/sdk/rust:envoy_proxy_dynamic_modules_rust_sdk_mock",
    tags = [
        # It is a known issue that TSAN detectes a false positive in the test runner of Rust toolchain:
        # https://github.com/rust-lang/rust/issues/39608
        # To avoid this issue, we need to use nightly and pass RUSTFLAGS="-Zsanitizer=thread" to this target only
        # when we run the test with TSAN: https://github.com/rust-lang/rust/commit/4b91729df22015bd412f6fc0fa397785d1e2159c
        # However, that causes symbol conflicts between the sanitizer built by Rust and the one built by Bazel.
        # Moreover, we also need to rebuild the Rust std-lib with the cargo option "-Zbuild-std", but that is
        # not supported by the rules_rust yet: https://github.com/bazelbuild/rules_rust/issues/2068
        # So, we disable TSAN for now. In contrast, ASAN works without any issue.
        "no_tsan",
        "nocoverage",
    ],
)

rust_doc_test(
    name = "rust_sdk_doc_test",
    crate = "//source/extensions/dynamic_modules/sdk/rust:envoy_proxy_dynamic_modules_rust_sdk_mock",
    tags = [
        "no_san",
        "nocoverage",
    ],
)

rust_clippy(
    name = "rust_sdk_clippy",
    tags = ["nocoverage"],
    deps = [
        "//source/extensions/dynamic_modules/sdk/rust:envoy_proxy_dynamic_modules_rust_sdk",
        "//source/extensions/dynamic_modules/sdk/rust:rust_runtime",
    ],
)

# abi_exports_test runs against envoy-static (which links every registered extension and
# exports the symbols in bazel/exported_symbols.txt via --dynamic-list), with translation units
# that define callbacks built with -fvisibility=hidden.
abi_exports_test_bin(
    name = "abi_exports_test_bin",
    bin = "//source/exe:envoy-static",
    target_compatible_with = ["@platforms//os:linux"],
)

envoy_sh_test(
    name = "abi_exports_test",
    srcs = ["abi_exports_test.sh"],
    coverage = False,
    data = [
        ":abi_exports_test_bin",
        "//bazel:exported_symbols_windows.def",
        "@llvm_toolchain_llvm//:readelf",
    ],
    env = {
        "ABI_EXPORTS_TEST_BIN": "$(rootpath :abi_exports_test_bin)",
        "CALLBACK_DEF": "$(rootpath //bazel:exported_symbols_windows.def)",
        "READELF": "$(rootpath @llvm_toolchain_llvm//:readelf)",
    },
    tags = ["manual"],
    target_compatible_with = ["@platforms//os:linux"],
)

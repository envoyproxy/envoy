load("@bazel_skylib//lib:selects.bzl", "selects")
load("@bazel_skylib//rules:common_settings.bzl", "bool_flag")
load("@envoy_toolshed//:utils.bzl", "json_merge")
load("@rules_cc//cc:defs.bzl", "cc_library")
load("@rules_java//toolchains:default_java_toolchain.bzl", "default_java_toolchain")
load("@rules_python//python:defs.bzl", "py_test")
load("@rules_shell//shell:sh_library.bzl", "sh_library")
load("//bazel:envoy_build_system.bzl", "envoy_package")
load(":deprecated_features.bzl", "check_removed_defines", "check_removed_fips_define")

licenses(["notice"])  # Apache 2

envoy_package()

# Envoy has no first-class Java, but protobuf's Java tooling still needs a hermetic JDK and a
# javabuilder workaround while https://github.com/protocolbuffers/protobuf/issues/20760 is open.
# MODULE.bazel registers this compile toolchain plus the runtime toolchains below so downstream
# bzlmod consumers get the same hermetic Java setup without copying .bazelrc flags.
default_java_toolchain(
    name = "envoy_java_toolchain",
    java_runtime = "@rules_java//toolchains:remotejdk_25",
    javabuilder_jvm_opts = ["--sun-misc-unsafe-memory-access=allow"],
    # protobuf-java's UnsafeUtil uses sun.misc.Unsafe memory accessors that JDK 23+ marks
    # forRemoval (JEP 471). Compile-time counterpart of
    # --sun-misc-unsafe-memory-access=allow above; remove once protobuf migrates off Unsafe.
    misc = ["-Xlint:-removal"],
    source_version = "11",
    target_version = "11",
)

# Hermetic default Java runtime. Registered from MODULE.bazel so that consumers of @envoy do not
# need to set --java_runtime_version / --tool_java_runtime_version. The
# @rules_java//toolchains:remotejdk_25 target is a java_runtime_version_alias that resolves its
# runtime via toolchain resolution, so these wrappers must point at the concrete per-platform
# @remotejdk25_*//:jdk targets to avoid a self-cycle through runtime toolchain resolution.
_JDK_PLATFORMS = {
    "linux": [
        "@platforms//os:linux",
        "@platforms//cpu:x86_64",
    ],
    "linux_aarch64": [
        "@platforms//os:linux",
        "@platforms//cpu:aarch64",
    ],
    "linux_ppc64le": [
        "@platforms//os:linux",
        "@platforms//cpu:ppc64le",
    ],
    "linux_s390x": [
        "@platforms//os:linux",
        "@platforms//cpu:s390x",
    ],
    "macos": [
        "@platforms//os:macos",
        "@platforms//cpu:x86_64",
    ],
    "macos_aarch64": [
        "@platforms//os:macos",
        "@platforms//cpu:aarch64",
    ],
    "win": [
        "@platforms//os:windows",
        "@platforms//cpu:x86_64",
    ],
    "win_arm64": [
        "@platforms//os:windows",
        "@platforms//cpu:aarch64",
    ],
}

[
    toolchain(
        name = "envoy_java_runtime_toolchain_" + suffix,
        target_compatible_with = constraints,
        toolchain = "@remotejdk25_%s//:jdk" % suffix,
        toolchain_type = "@bazel_tools//tools/jdk:runtime_toolchain_type",
    )
    for suffix, constraints in _JDK_PLATFORMS.items()
]

[
    toolchain(
        name = "envoy_java_bootstrap_runtime_toolchain_" + suffix,
        target_compatible_with = constraints,
        toolchain = "@remotejdk25_%s//:jdk" % suffix,
        toolchain_type = "@bazel_tools//tools/jdk:bootstrap_runtime_toolchain_type",
    )
    for suffix, constraints in _JDK_PLATFORMS.items()
]

exports_files([
    "gen_sh_test_runner.sh",
    "sh_test_wrapper.sh",
    "test_for_benchmark_wrapper.sh",
    "deps.yaml",
    "gazelle.patch",
    "googleapis.patch",
    "rules_go.patch",
    "exported_symbols.txt",
    "exported_symbols_apple.txt",
])

sh_library(
    name = "volatile_env",
    srcs = ["volatile_env.sh"],
)

# Stamp derived from tree hash + dirty status if `BAZEL_VOLATILE_DIRTY`
# is set, otherwise the git commit
genrule(
    name = "volatile-scm-hash",
    outs = ["volatile-scm-hash.txt"],
    cmd = """
    grep BUILD_SCM_HASH bazel-out/volatile-status.txt > $@
    """,
    stamp = 1,
    tags = ["no-remote-exec"],
)

genrule(
    name = "gnu_build_id",
    outs = ["gnu_build_id.ldscript"],
    cmd = """
      echo --build-id=0x$$(
          grep -E "^BUILD_SCM_REVISION" bazel-out/volatile-status.txt \
        | sed 's/^BUILD_SCM_REVISION //') \
        > $@
    """,
    # Undocumented attr to depend on workspace status files.
    # https://github.com/bazelbuild/bazel/issues/4942
    stamp = 1,
    # A one-line file from the stamp, so new with every commit: locally, rather than queued for
    # remote execution on the critical path of every stamped link.
    tags = ["no-remote-exec"],
)

# For macOS, which doesn't have GNU ld's `--build-id` flag.
genrule(
    name = "raw_build_id",
    outs = ["raw_build_id.ldscript"],
    cmd = """
      grep -E "^BUILD_SCM_REVISION" bazel-out/volatile-status.txt \
    | sed 's/^BUILD_SCM_REVISION //' \
    | tr -d '\\n' \\
    > $@
    """,
    # Undocumented attr to depend on workspace status files.
    # https://github.com/bazelbuild/bazel/issues/4942
    stamp = 1,
    # A one-line file from the stamp, so new with every commit: locally, rather than queued for
    # remote execution on the critical path of every stamped link.
    tags = ["no-remote-exec"],
)

# For Windows, which must list each exported symbol individually.
genrule(
    name = "exported_symbols_windows",
    srcs = ["//source/extensions/dynamic_modules/abi:abi.h"],
    outs = ["exported_symbols_windows.def"],
    cmd = "$(location //tools/windows:gen_dynamic_modules_exports) $(location //source/extensions/dynamic_modules/abi:abi.h) $@",
    tools = ["//tools/windows:gen_dynamic_modules_exports"],
)

bool_flag(
    name = "shared_unwind",
    build_setting_default = False,
)

config_setting(
    name = "shared_unwind_enabled",
    flag_values = {":shared_unwind": "True"},
)

selects.config_setting_group(
    name = "linux_x86_64_shared_unwind",
    match_all = [
        ":shared_unwind_enabled",
        ":linux_x86_64",
    ],
)

# By default, Linux builds use the toolchain's libunwind.a, selected by -unwindlib=libunwind
# in MODULE.bazel's extra_link_flags. Clang reuses -static-libgcc to link the unwinder
# statically even when it is LLVM libunwind, not libgcc; the misleading name is intentional.
# --//bazel:shared_unwind=true (set by build:asan in .bazelrc) disables that unwinder with
# -unwindlib=none and uses @unwind_libs//:libunwind from envoy_toolshed's unwind_extension
# instead, on Linux x86_64 only because unwind_libs only ships x86_64.
# ASAN's dlsym(RTLD_NEXT) lookup cannot see a static unwinder, risking mixed LLVM/libgcc_s
# unwinders and broken Rust dynamic-module panics.
# The toolshed build supports our sysroot's older glibc; LLVM's shipped .so requires newer glibc.
# See https://github.com/envoyproxy/toolshed/blob/bazel-v0.5.6/bazel/compile/README.md#L88-L99
# With -unwindlib=none clang has nothing to apply the toolchain's -static-libgcc to and warns
# "argument unused during compilation" on every link, so that warning is silenced here.
cc_library(
    name = "static_stdlib",
    linkopts = select({
        ":linux_x86_64_shared_unwind": [
            "-unwindlib=none",
            "-Wno-unused-command-line-argument",
        ],
        ":linux": ["-static-libgcc"],
        "//conditions:default": [],
    }),
    deps = select({
        ":linux_x86_64_shared_unwind": ["@unwind_libs//:libunwind"],
        "//conditions:default": [],
    }),
)

bool_flag(
    name = "enable_sockmap",
    build_setting_default = False,
)

config_setting(
    name = "sockmap_enabled",
    constraint_values = [
        "@platforms//os:linux",
    ],
    flag_values = {
        ":enable_sockmap": "True",
    },
)

config_setting(
    name = "windows_opt_build",
    constraint_values = [
        "@platforms//cpu:x86_64",
        "@platforms//os:windows",
    ],
    values = {"compilation_mode": "opt"},
)

config_setting(
    name = "windows_dbg_build",
    constraint_values = [
        "@platforms//cpu:x86_64",
        "@platforms//os:windows",
    ],
    values = {"compilation_mode": "dbg"},
)

config_setting(
    name = "windows_fastbuild_build",
    constraint_values = [
        "@platforms//cpu:x86_64",
        "@platforms//os:windows",
    ],
    values = {"compilation_mode": "fastbuild"},
)

config_setting(
    name = "clang_cl_build",
    constraint_values = [
        "@platforms//cpu:x86_64",
        "@platforms//os:windows",
    ],
    values = {"define": "clang_cl=1"},
)

config_setting(
    name = "clang_cl_opt_build",
    constraint_values = [
        "@platforms//cpu:x86_64",
        "@platforms//os:windows",
    ],
    values = {
        "define": "clang_cl=1",
        "compilation_mode": "opt",
    },
)

config_setting(
    name = "clang_cl_dbg_build",
    constraint_values = [
        "@platforms//cpu:x86_64",
        "@platforms//os:windows",
    ],
    values = {
        "define": "clang_cl=1",
        "compilation_mode": "dbg",
    },
)

config_setting(
    name = "clang_cl_fastbuild_build",
    constraint_values = [
        "@platforms//cpu:x86_64",
        "@platforms//os:windows",
    ],
    values = {
        "define": "clang_cl=1",
        "compilation_mode": "fastbuild",
    },
)

config_setting(
    name = "opt_build",
    values = {"compilation_mode": "opt"},
)

config_setting(
    name = "fastbuild_build",
    values = {"compilation_mode": "fastbuild"},
)

config_setting(
    name = "dbg_build",
    values = {"compilation_mode": "dbg"},
)

config_setting(
    name = "no_debug_info",
    values = {"define": "no_debug_info=1"},
)

config_setting(
    name = "asan_build",
    values = {"define": "ENVOY_CONFIG_ASAN=1"},
)

config_setting(
    name = "tsan_build",
    values = {"define": "ENVOY_CONFIG_TSAN=1"},
)

config_setting(
    name = "msan_build",
    values = {"define": "ENVOY_CONFIG_MSAN=1"},
)

config_setting(
    name = "coverage_build",
    values = {"define": "ENVOY_CONFIG_COVERAGE=1"},
)

config_setting(
    name = "compile_time_options_build",
    values = {"define": "ENVOY_CONFIG_COMPILE_TIME_OPTIONS=1"},
)

config_setting(
    name = "fuzz_coverage_build",
    values = {"define": "ENVOY_CONFIG_FUZZ_COVERAGE=1"},
)

config_setting(
    name = "openssl_build",
    flag_values = {":openssl": "True"},
)

config_setting(
    name = "clang_build",
    flag_values = {
        "@bazel_tools//tools/cpp:compiler": "clang",
    },
)

config_setting(
    name = "clang_pch_build",
    values = {"define": "ENVOY_CLANG_PCH=1"},
)

config_setting(
    name = "gcc_requested",
    flag_values = {":use_gcc": "true"},
)

bool_flag(
    name = "use_gcc",
    build_setting_default = False,
)

config_setting(
    name = "gcc_build",
    flag_values = {
        "@bazel_tools//tools/cpp:compiler": "gcc",
    },
)

config_setting(
    name = "dynamic_link_tests",
    values = {
        "define": "dynamic_link_tests=true",
    },
)

config_setting(
    name = "disable_tcmalloc_by_define",
    values = {"define": "tcmalloc=disabled"},
)

bool_flag(
    name = "use_system_allocator",
    build_setting_default = False,
)

config_setting(
    name = "system_allocator_enabled",
    flag_values = {":use_system_allocator": "True"},
)

selects.config_setting_group(
    name = "disable_tcmalloc",
    match_any = [
        ":disable_tcmalloc_by_define",
        ":system_allocator_enabled",
    ],
)

config_setting(
    name = "debug_tcmalloc",
    values = {"define": "tcmalloc=debug"},
)

config_setting(
    name = "gperftools_tcmalloc",
    values = {"define": "tcmalloc=gperftools"},
)

bool_flag(
    name = "jemalloc",
    build_setting_default = False,
)

bool_flag(
    name = "deprecated_repo_arg_allowed",
    build_setting_default = True,
)

config_setting(
    name = "deprecated_repo_arg_is_allowed",
    flag_values = {":deprecated_repo_arg_allowed": "True"},
)

config_setting(
    name = "jemalloc_enabled",
    flag_values = {":jemalloc": "True"},
)

config_setting(
    name = "disable_signal_trace",
    values = {"define": "signal_trace=disabled"},
)

config_setting(
    name = "disable_library_autolink",
    values = {"define": "library_autolink=disabled"},
)

config_setting(
    name = "disable_object_dump_on_signal_trace",
    values = {"define": "object_dump_on_signal_trace=disabled"},
)

config_setting(
    name = "disable_deprecated_features",
    values = {"define": "deprecated_features=disabled"},
)

selects.config_setting_group(
    name = "disable_hot_restart_or_admin",
    match_any = [
        "//bazel:disable_hot_restart",
        "//bazel:disable_admin_functionality",
    ],
)

bool_flag(
    name = "http3",
    build_setting_default = True,
    # TODO(keith): make private again https://github.com/bazelbuild/bazel-skylib/issues/404
    # visibility = ["//visibility:private"],
)

config_setting(
    name = "disable_http3_setting",
    flag_values = {
        ":http3": "False",
    },
    # TODO(keith): make private again https://github.com/bazelbuild/bazel-skylib/issues/404
    # visibility = ["//visibility:private"],
)

selects.config_setting_group(
    name = "disable_http3",
    match_any = [
        ":disable_http3_setting",
    ],
)

selects.config_setting_group(
    name = "disable_http3_on_linux_ppc",
    match_all = [
        ":disable_http3",
        ":linux_ppc",
    ],
)

selects.config_setting_group(
    name = "disable_http3_on_linux_ppc64le",
    match_all = [
        ":disable_http3",
        ":linux_ppc64le",
    ],
)

selects.config_setting_group(
    name = "disable_http3_on_linux_x86_64",
    match_all = [
        ":disable_http3",
        ":linux_x86_64",
    ],
)

selects.config_setting_group(
    name = "disable_http3_on_not_x86_ppc",
    match_all = [
        ":disable_http3",
        ":not_x86_ppc",
    ],
)

selects.config_setting_group(
    name = "disable_http3_on_windows_x86_64",
    match_all = [
        ":disable_http3",
        ":windows_x86_64",
    ],
)

bool_flag(
    name = "enabled",
    build_setting_default = True,
    visibility = ["//visibility:private"],
)

bool_flag(
    name = "disabled",
    build_setting_default = False,
    visibility = ["//visibility:private"],
)

# Alias equal to "not(":disable_http3")" (if "not()" existed).
alias(
    name = "enable_http3_setting",
    actual = select({
        ":disable_http3": ":disabled",
        "//conditions:default": ":enabled",
    }),
)

config_setting(
    name = "enable_http3",
    flag_values = {":enable_http3_setting": "True"},
)

selects.config_setting_group(
    name = "http3_enabled_and_linux",
    match_all = [
        "//bazel:linux",
        "//bazel:enable_http3",
    ],
)

selects.config_setting_group(
    name = "enable_http3_on_linux_ppc",
    match_all = [
        ":enable_http3",
        ":linux_ppc",
    ],
)

selects.config_setting_group(
    name = "enable_http3_on_linux_ppc64le",
    match_all = [
        ":enable_http3",
        ":linux_ppc64le",
    ],
)

selects.config_setting_group(
    name = "enable_http3_on_windows_x86_64",
    match_all = [
        ":enable_http3",
        ":windows_x86_64",
    ],
)

config_setting(
    name = "disable_admin_html",
    values = {"define": "admin_html=disabled"},
)

config_setting(
    name = "disable_static_extension_registration",
    values = {"define": "static_extension_registration=disabled"},
)

config_setting(
    name = "disable_envoy_mobile_xds",
    values = {"define": "envoy_mobile_xds=disabled"},
)

config_setting(
    name = "disable_yaml",
    values = {"define": "envoy_yaml=disabled"},
)

# The goal here is to allow Envoy to build with this option but it is not yet
# complete.  See https://github.com/envoyproxy/envoy/issues/27412
config_setting(
    name = "disable_exceptions",
    values = {"define": "envoy_exceptions=disabled"},
)

config_setting(
    name = "disable_full_protos",
    values = {"define": "envoy_full_protos=disabled"},
)

config_setting(
    name = "disable_envoy_mobile_listener",
    values = {"define": "envoy_mobile_listener=disabled"},
)

config_setting(
    name = "disable_http_datagrams",
    values = {"define": "envoy_enable_http_datagrams=disabled"},
)

config_setting(
    name = "disable_logging",
    values = {"define": "enable_logging=disabled"},
)

config_setting(
    name = "disable_admin_functionality",
    values = {"define": "admin_functionality=disabled"},
)

config_setting(
    name = "disable_hot_restart_setting",
    values = {"define": "hot_restart=disabled"},
    # TODO(keith): make private again https://github.com/bazelbuild/bazel-skylib/issues/404
    # visibility = ["//visibility:private"],
)

selects.config_setting_group(
    name = "disable_hot_restart",
    match_any = [
        ":apple",
        ":disable_hot_restart_setting",
    ],
)

config_setting(
    name = "disable_nghttp2",
    values = {"define": "nghttp2=disabled"},
)

config_setting(
    name = "disable_google_grpc",
    values = {"define": "google_grpc=disabled"},
)

config_setting(
    name = "enable_path_normalization_by_default",
    values = {"define": "path_normalization_by_default=true"},
)

config_setting(
    name = "enable_exported_symbols",
    values = {"define": "exported_symbols=enabled"},
)

config_setting(
    name = "enable_log_debug_assert_in_release",
    values = {"define": "log_debug_assert_in_release=enabled"},
)

config_setting(
    name = "enable_log_fast_debug_assert_in_release",
    values = {"define": "log_fast_debug_assert_in_release=enabled"},
)

config_setting(
    name = "disable_known_issue_asserts",
    values = {"define": "disable_known_issue_asserts=true"},
)

config_setting(
    name = "enable_perf_annotation",
    values = {"define": "perf_annotation=enabled"},
)

bool_flag(
    name = "execution_context",
    build_setting_default = False,
)

config_setting(
    name = "enable_execution_context_flag",
    flag_values = {":execution_context": "True"},
)

config_setting(
    name = "enable_execution_context_define",
    values = {"define": "execution_context=enabled"},
)

selects.config_setting_group(
    name = "enable_execution_context",
    match_any = [
        ":enable_execution_context_flag",
        ":enable_execution_context_define",
    ],
)

config_setting(
    name = "enable_perf_tracing",
    values = {"define": "perf_tracing=enabled"},
)

# SSL library selection using label_flag and bool_flag
label_flag(
    name = "ssl",
    build_setting_default = "@boringssl//:ssl",
)

label_flag(
    name = "crypto",
    build_setting_default = "@boringssl//:crypto",
)

label_flag(
    name = "test_main",
    build_setting_default = "//test:main",
    visibility = ["//visibility:public"],
)

label_flag(
    name = "test_pch",
    build_setting_default = "//test:test_pch",
    visibility = ["//visibility:public"],
)

# Use prebuilt artifacts for dependencies that offer them (currently wee8). Set to False to
# build every such dependency from source, e.g. in environments that disallow prebuilt
# artifacts: --//bazel:use_prebuilt_libs=False
# Toolchain components (compiler, sysroot, libc++/libunwind runtimes) are not covered.
bool_flag(
    name = "use_prebuilt_libs",
    build_setting_default = True,
)

config_setting(
    name = "prebuilt_libs_disabled",
    flag_values = {":use_prebuilt_libs": "False"},
)

selects.config_setting_group(
    name = "wee8_source_build",
    match_any = [
        ":prebuilt_libs_disabled",
        ":asan_build",
        ":msan_build",
        ":tsan_build",
    ],
)

# wee8 engine: envoy_toolshed prebuilt by default, source when :use_prebuilt_libs is False
# or for configs the prebuilt is incompatible with (sanitizers need instrumented deps).
# envoy_toolshed itself falls back to source on unsupported platforms.
alias(
    name = "wee8_engine",
    actual = select({
        ":wee8_source_build": "@proxy-wasm-cpp-host//bazel:wee8_no_pointer_compression",
        "//conditions:default": "@envoy_toolshed//v8:wee8",
    }),
    visibility = ["//visibility:public"],
)

bool_flag(
    name = "fips",
    build_setting_default = False,
)

bool_flag(
    name = "openssl",
    build_setting_default = False,
)

config_setting(
    name = "fips_build",
    flag_values = {":fips": "True"},
)

config_setting(
    name = "using_boringssl",
    flag_values = {":ssl": "@boringssl//:ssl"},
)

config_setting(
    name = "using_boringssl_fips",
    flag_values = {":ssl": "@boringssl-fips//:ssl"},
)

config_setting(
    name = "using_openssl",
    flag_values = {":openssl": "True"},
)

# Convenience grouping for any FIPS SSL library
selects.config_setting_group(
    name = "using_fips_ssl",
    match_any = [
        ":using_boringssl_fips",
    ],
)

check_removed_fips_define(
    name = "check_removed_fips_define",
    build_setting_default = "",
    visibility = ["//visibility:public"],
)

check_removed_defines(
    name = "check_removed_defines",
    build_setting_default = "",
    visibility = ["//visibility:public"],
)

label_flag(
    name = "zlib",
    build_setting_default = "@zlib-ng",
)

# Wasm engine config settings. The single source of truth for engine selection
# is @proxy-wasm-cpp-host//bazel:engine (a string_flag defined in that repo).
# Use --@proxy-wasm-cpp-host//bazel:engine=<value> to select the engine.
config_setting(
    name = "wasm_v8",
    flag_values = {"@proxy-wasm-cpp-host//bazel:engine": "v8"},
)

config_setting(
    name = "wasm_wamr",
    flag_values = {"@proxy-wasm-cpp-host//bazel:engine": "wamr"},
)

config_setting(
    name = "wasm_wasmtime",
    flag_values = {"@proxy-wasm-cpp-host//bazel:engine": "wasmtime"},
)

config_setting(
    name = "wasm_disabled",
    flag_values = {"@proxy-wasm-cpp-host//bazel:engine": "disabled"},
)

# This config setting enables Universal Header Validator and disables
# HTTP header compliance checks in codecs.
# This setting is temporary to transition header validation into UHV without
# impacting production builds of Envoy.
# This setting is enabled for the bazel.compile_time_options CI target.
config_setting(
    name = "uhv_enabled",
    values = {"define": "uhv=enabled"},
)

config_setting(
    name = "linux_x86_64",
    constraint_values = [
        "@platforms//cpu:x86_64",
        "@platforms//os:linux",
    ],
)

config_setting(
    name = "linux_aarch64",
    constraint_values = [
        "@platforms//cpu:aarch64",
        "@platforms//os:linux",
    ],
)

selects.config_setting_group(
    name = "linux_x86_64_gcc",
    match_all = [
        ":gcc_build",
        ":linux_x86_64",
    ],
)

config_setting(
    name = "linux_ppc",
    constraint_values = [
        "@platforms//cpu:ppc",
        "@platforms//os:linux",
    ],
)

config_setting(
    name = "linux_ppc64le",
    constraint_values = [
        "@platforms//cpu:ppc64le",
        "@platforms//os:linux",
    ],
)

config_setting(
    name = "linux_s390x",
    constraint_values = [
        "@platforms//cpu:s390x",
        "@platforms//os:linux",
    ],
)

config_setting(
    name = "linux_mips64",
    constraint_values = [
        "@platforms//cpu:mips64",
        "@platforms//os:linux",
    ],
)

config_setting(
    name = "linux",
    constraint_values = [
        "@platforms//os:linux",
    ],
)

config_setting(
    name = "windows_x86_64",
    constraint_values = [
        "@platforms//cpu:x86_64",
        "@platforms//os:windows",
    ],
)

# Configuration settings to make doing selects for Apple vs non-Apple platforms
# easier. More details: https://docs.bazel.build/versions/master/configurable-attributes.html#config_settingaliasing
config_setting(
    name = "darwin",
    constraint_values = [
        "@platforms//os:macos",
    ],
)

config_setting(
    name = "darwin_x86_64",
    constraint_values = [
        "@platforms//cpu:x86_64",
        "@platforms//os:macos",
    ],
)

config_setting(
    name = "darwin_arm64",
    constraint_values = [
        "@platforms//cpu:arm64",
        "@platforms//os:macos",
    ],
)

config_setting(
    name = "ios_i386",
    constraint_values = [
        "@platforms//cpu:x86_32",
        "@platforms//os:ios",
    ],
)

config_setting(
    name = "ios_x86_64",
    constraint_values = [
        "@apple_support//constraints:simulator",
        "@platforms//cpu:x86_64",
        "@platforms//os:ios",
    ],
)

config_setting(
    name = "ios_armv7",
    constraint_values = [
        "@apple_support//constraints:device",
        "@platforms//cpu:armv7",
        "@platforms//os:ios",
    ],
)

# armv7s has no platforms constraint, so this matches the same platforms as `ios_armv7`.
config_setting(
    name = "ios_armv7s",
    constraint_values = [
        "@apple_support//constraints:device",
        "@platforms//cpu:armv7",
        "@platforms//os:ios",
    ],
)

config_setting(
    name = "ios_arm64",
    constraint_values = [
        "@apple_support//constraints:device",
        "@platforms//cpu:arm64",
        "@platforms//os:ios",
    ],
)

config_setting(
    name = "ios_sim_arm64",
    constraint_values = [
        "@apple_support//constraints:simulator",
        "@platforms//cpu:arm64",
        "@platforms//os:ios",
    ],
)

config_setting(
    name = "ios_arm64e",
    constraint_values = [
        "@apple_support//constraints:device",
        "@platforms//cpu:arm64e",
        "@platforms//os:ios",
    ],
)

config_setting(
    name = "manual_stamp",
    values = {"define": "manual_stamp=manual_stamp"},
)

config_setting(
    name = "android",
    constraint_values = [
        "@platforms//os:android",
    ],
)

selects.config_setting_group(
    name = "android_opt",
    match_all = [
        ":opt_build",
        ":android",
    ],
)

config_setting(
    name = "android_logger",
    values = {"define": "logger=android"},
)

config_setting(
    name = "android_system_helper",
    values = {"define": "system-helper=android"},
)

config_setting(
    name = "libfuzzer_coverage",
    define_values = {
        "FUZZING_ENGINE": "libfuzzer",
        "ENVOY_CONFIG_COVERAGE": "1",
    },
)

config_setting(
    name = "libfuzzer",
    define_values = {"FUZZING_ENGINE": "libfuzzer"},
)

config_setting(
    name = "oss_fuzz",
    define_values = {"FUZZING_ENGINE": "oss-fuzz"},
)

alias(
    name = "fuzzing_engine",
    actual = select({
        ":libfuzzer": "@rules_fuzzing//fuzzing/engines:libfuzzer",
        ":oss_fuzz": "@rules_fuzzing_oss_fuzz//:oss_fuzz_engine",
        "//conditions:default": "//test/fuzz:fuzz_runner_engine",
    }),
)

config_setting(
    name = "engflow_rbe",
    define_values = {"engflow_rbe": "true"},
)

# Set by `ci/do_ci.sh release.multiarch`, which builds both arches from an x64 host: on EngFlow,
# their actions run on x86_64 workers, whichever arch they target.
bool_flag(
    name = "multiarch",
    build_setting_default = False,
)

config_setting(
    name = "multiarch_build",
    flag_values = {":multiarch": "true"},
)

selects.config_setting_group(
    name = "engflow_rbe_linux_x86_64",
    match_all = [
        ":engflow_rbe",
        ":linux_x86_64",
    ],
)

selects.config_setting_group(
    name = "engflow_rbe_multiarch",
    match_all = [
        ":engflow_rbe",
        ":multiarch_build",
    ],
)

# EngFlow builds whose actions run on x86_64 workers, which is what the `linux_x64_*` pools are
# pinned for (`envoy_exec_properties`): x64 builds, and both arches of a multiarch one. A native
# arm64 build keeps its platform's arm pool.
selects.config_setting_group(
    name = "engflow_rbe_x86_64",
    match_any = [
        ":engflow_rbe_linux_x86_64",
        ":engflow_rbe_multiarch",
    ],
)

selects.config_setting_group(
    name = "engflow_rbe_x86_64_asan",
    match_all = [
        ":engflow_rbe_x86_64",
        ":asan_build",
    ],
)

selects.config_setting_group(
    name = "engflow_rbe_x86_64_compile_time_options",
    match_all = [
        ":engflow_rbe_x86_64",
        ":compile_time_options_build",
    ],
)

selects.config_setting_group(
    name = "engflow_rbe_x86_64_coverage",
    match_all = [
        ":engflow_rbe_x86_64",
        ":coverage_build",
    ],
)

selects.config_setting_group(
    name = "engflow_rbe_x86_64_fuzz_coverage",
    match_all = [
        ":engflow_rbe_x86_64",
        ":fuzz_coverage_build",
    ],
)

selects.config_setting_group(
    name = "engflow_rbe_x86_64_gcc",
    match_all = [
        ":engflow_rbe_x86_64",
        ":gcc_build",
    ],
)

selects.config_setting_group(
    name = "engflow_rbe_x86_64_msan",
    match_all = [
        ":engflow_rbe_x86_64",
        ":msan_build",
    ],
)

selects.config_setting_group(
    name = "engflow_rbe_x86_64_openssl",
    match_all = [
        ":engflow_rbe_x86_64",
        ":openssl_build",
    ],
)

selects.config_setting_group(
    name = "engflow_rbe_x86_64_tsan",
    match_all = [
        ":engflow_rbe_x86_64",
        ":tsan_build",
    ],
)

selects.config_setting_group(
    name = "engflow_rbe_aarch64",
    match_all = [
        ":engflow_rbe",
        ":linux_aarch64",
    ],
)

selects.config_setting_group(
    name = "apple",
    match_any = [
        ":darwin",
        ":darwin_arm64",
        ":darwin_x86_64",
        ":ios_arm64",
        ":ios_arm64e",
        ":ios_armv7",
        ":ios_armv7s",
        ":ios_i386",
        ":ios_sim_arm64",
        ":ios_x86_64",
    ],
)

selects.config_setting_group(
    name = "darwin_any",
    match_any = [
        ":darwin",
        ":darwin_arm64",
        ":darwin_x86_64",
    ],
)

selects.config_setting_group(
    name = "apple_dbg",
    match_all = [
        ":apple",
        ":dbg_build",
    ],
)

selects.config_setting_group(
    name = "apple_opt",
    match_all = [
        ":opt_build",
        ":apple",
    ],
)

selects.config_setting_group(
    name = "apple_fastbuild",
    match_all = [
        ":apple",
        ":fastbuild_build",
    ],
)

selects.config_setting_group(
    name = "apple_non_opt",
    match_any = [
        ":apple_dbg",
        ":apple_fastbuild",
    ],
)

selects.config_setting_group(
    name = "x86",
    match_any = [
        ":darwin_x86_64",
        ":ios_x86_64",
        ":linux_x86_64",
        ":windows_x86_64",
    ],
)

selects.config_setting_group(
    name = "not_x86_ppc",
    match_any = [
        ":darwin_arm64",
        ":ios_arm64",
        ":ios_arm64e",
        ":ios_armv7",
        ":ios_armv7s",
        ":ios_i386",
        ":ios_sim_arm64",
        ":linux_aarch64",
        ":linux_mips64",
        ":linux_s390x",
    ],
)

selects.config_setting_group(
    name = "not_ppc",
    match_any = [
        ":not_x86_ppc",
        ":x86",
    ],
)

selects.config_setting_group(
    name = "not_x86",
    match_any = [
        ":darwin_arm64",
        ":ios_arm64",
        ":ios_arm64e",
        ":ios_armv7",
        ":ios_armv7s",
        ":ios_i386",
        ":ios_sim_arm64",
        ":linux_aarch64",
        ":linux_mips64",
        ":linux_ppc",
        ":linux_ppc64le",
        ":linux_s390x",
    ],
)

selects.config_setting_group(
    name = "not_x86_or_wasm_disabled",
    match_any = [
        ":not_x86",
        ":wasm_disabled",
    ],
)

alias(
    name = "windows",
    actual = "@bazel_tools//src/conditions:windows",
)

json_merge(
    name = "all_repository_locations",
    srcs = [
        "@envoy_mod_graph//:deps.json",
    ],
    filter = """
    .
    | .[0] as $modules
    | .[1] as $metadata1
    | .[2] as $metadata2
    | ($metadata1 * $metadata2) as $metadata
    | def module_source($dep):
        if $modules[$dep] then
          ($modules[$dep] + {module_name: $dep})
        elif ($dep | startswith("com_google_")) and $modules[$dep | sub("^com_google_"; "")] then
          (($dep | sub("^com_google_"; "")) as $m | $modules[$m] + {module_name: $m})
        elif $modules[$dep | gsub("_"; "-")] then
          ($dep | gsub("_"; "-")) as $m | $modules[$m] + {module_name: $m}
        elif ($metadata[$dep].apparent_name // null) as $a | $a and $modules[$a] then
          ($metadata[$dep].apparent_name) as $m | $modules[$m] + {module_name: $m}
        else null end;
      def dependency_source($dep):
        module_source($dep);
      $metadata
      | keys
      | reduce .[] as $k ({};
          (dependency_source($k)) as $source
          | if $source then
              . + {($k): (
                ($source + ($metadata[$k] // {}))
                | .version as $ver
                | if .license_url and $ver then
                    .license_url |= (
                      gsub("{version}"; $ver)
                      | gsub("{dash_version}"; ($ver | gsub("[.]"; "-")))
                      | gsub("{underscore_version}"; ($ver | gsub("[.]"; "_")))
                    )
                  else . end
              )}
            else . + {($k): $metadata[$k]}
            end
        )
    """,
    visibility = ["//visibility:public"],
    yaml_srcs = [
        ":deps.yaml",
        "@envoy_api//bazel:deps.yaml",
    ],
)

py_test(
    name = "all_repository_locations_test",
    srcs = ["all_repository_locations_test.py"],
    args = ["$(location :all_repository_locations)"],
    data = [":all_repository_locations"],
)

# A dependency required by python protobuf
# Envoy does not have any C++ code that includes python.h so this dummy
# target is enough. However if such code is added in the future when this
# should be changed to alias "@system_python//:python_headers"
cc_library(
    name = "python_headers",
    visibility = ["//visibility:public"],
)

cc_library(
    name = "tcmalloc_all_libs",
    visibility = ["//visibility:public"],
    deps = selects.with_or({
        ("//bazel:linux_x86_64", "//bazel:linux_aarch64"): [
            "@tcmalloc//tcmalloc",
            "@tcmalloc//tcmalloc:profile_marshaler",
            "@tcmalloc//tcmalloc:malloc_extension",
        ],
        "//conditions:default": ["//bazel/external:gperftools"],
    }),
)

cc_library(
    name = "tcmalloc_lib",
    visibility = ["//visibility:public"],
    deps = selects.with_or({
        (
            "//bazel:linux_x86_64",
            "//bazel:linux_aarch64",
        ): ["@tcmalloc//tcmalloc"],
        "//conditions:default": ["//bazel/external:gperftools"],
    }),
)

bool_flag(
    name = "enable_liburing",
    build_setting_default = True,
)

config_setting(
    name = "liburing_enabled",
    constraint_values = [
        "@platforms//os:linux",
    ],
    flag_values = {
        ":enable_liburing": "True",
    },
)

# The C++ standard library is derived from the compiler: clang and Apple builds use libc++,
# gcc uses libstdc++. Other combinations (e.g. clang + libstdc++) are not supported; if you
# need one you must provide your own cc_toolchain.
alias(
    name = "libstdc++_enabled",
    actual = ":gcc_build",
)

selects.config_setting_group(
    name = "libc++_enabled",
    match_any = [
        ":apple",
        ":clang_build",
    ],
)

# Back-compat for existing //bazel:force_libcpp label references.
alias(
    name = "force_libcpp",
    actual = ":libc++_enabled",
)

alias(
    name = "cpp_runfiles",
    actual = "@bazel_tools//tools/cpp/runfiles",
)

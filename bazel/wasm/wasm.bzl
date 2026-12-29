load("@proxy-wasm-cpp-sdk//bazel:defs.bzl", "proxy_wasm_cc_binary")
load("@rules_rust//rust:defs.bzl", "rust_shared_library")

def _wasm_rust_transition_impl(settings, attr):
    return {
        "//command_line_option:platforms": "@rules_rust//rust/platform:wasm",
        "@proxy-wasm-cpp-host//bazel:engine": settings["@proxy-wasm-cpp-host//bazel:engine"],
    }

def _wasi_rust_transition_impl(settings, attr):
    return {
        "//command_line_option:platforms": "@rules_rust//rust/platform:wasi",
        "@proxy-wasm-cpp-host//bazel:engine": settings["@proxy-wasm-cpp-host//bazel:engine"],
    }

wasm_rust_transition = transition(
    implementation = _wasm_rust_transition_impl,
    inputs = ["@proxy-wasm-cpp-host//bazel:engine"],
    outputs = [
        "//command_line_option:platforms",
        "@proxy-wasm-cpp-host//bazel:engine",
    ],
)

wasi_rust_transition = transition(
    implementation = _wasi_rust_transition_impl,
    inputs = ["@proxy-wasm-cpp-host//bazel:engine"],
    outputs = [
        "//command_line_option:platforms",
        "@proxy-wasm-cpp-host//bazel:engine",
    ],
)

def _wasm_binary_impl(ctx):
    out = ctx.actions.declare_file(ctx.label.name)
    executable = ctx.executable._compile_tool if ctx.attr.precompile else "cp"
    ctx.actions.run(
        executable = executable,
        arguments = [ctx.files.binary[0].path, out.path],
        outputs = [out],
        inputs = ctx.files.binary,
    )
    return [DefaultInfo(files = depset([out]), runfiles = ctx.runfiles([out]))]

def _wasm_attrs(transition):
    return {
        "binary": attr.label(mandatory = True, cfg = transition),
        "precompile": attr.bool(default = False),
        # This is deliberately in target configuration to avoid compiling v8 twice.
        "_compile_tool": attr.label(default = Label("//test/tools/wee8_compile:wee8_compile_tool"), executable = True, cfg = "target"),
        "_allowlist_function_transition": attr.label(default = "@bazel_tools//tools/allowlists/function_transition_allowlist"),
    }

wasm_rust_binary_rule = rule(
    implementation = _wasm_binary_impl,
    attrs = _wasm_attrs(wasm_rust_transition),
)

wasi_rust_binary_rule = rule(
    implementation = _wasm_binary_impl,
    attrs = _wasm_attrs(wasi_rust_transition),
)

wasm_cc_binary_rule = rule(
    implementation = _wasm_binary_impl,
    attrs = {
        "binary": attr.label(mandatory = True),
        "precompile": attr.bool(default = False),
        # This is deliberately in target configuration to avoid compiling v8 twice.
        "_compile_tool": attr.label(default = Label("//test/tools/wee8_compile:wee8_compile_tool"), executable = True, cfg = "target"),
    },
)

def envoy_wasm_cc_binary(name, additional_linker_inputs = [], linkopts = [], tags = [], precompile = False, **kwargs):
    wasm_name = "_wasm_" + name.replace(".", "_")
    api_js = Label("//source/extensions/common/wasm/ext:envoy_proxy_wasm_api_js")
    proxy_wasm_cc_binary(
        name = wasm_name,
        additional_linker_inputs = additional_linker_inputs + [
            api_js,
        ],
        linkopts = linkopts + [
            "--js-library=$(location %s)" % str(api_js),
        ],
        tags = tags + ["manual"],
        **kwargs,
    )

    wasm_kwargs = {
        "name": name,
        "binary": ":" + wasm_name,
        "precompile": precompile,
        "tags": tags + ["manual"],
    }

    # Only consumer-relevant common attributes are propagated to the wrapper target.
    for key in ["visibility", "testonly", "compatible_with", "target_compatible_with"]:
        if key in kwargs:
            wasm_kwargs[key] = kwargs[key]
    wasm_cc_binary_rule(**wasm_kwargs)

def wasm_rust_binary(name, tags = [], wasi = False, precompile = False, **kwargs):
    wasm_name = "_wasm_" + name.replace(".", "_")
    kwargs.setdefault("visibility", ["//visibility:public"])

    rust_shared_library(
        name = wasm_name,
        edition = "2018",
        tags = ["manual"],
        **kwargs,
    )

    bin_rule = wasm_rust_binary_rule
    if wasi:
        bin_rule = wasi_rust_binary_rule

    bin_rule(
        name = name,
        precompile = precompile,
        binary = ":" + wasm_name,
        tags = tags + ["manual"],
    )

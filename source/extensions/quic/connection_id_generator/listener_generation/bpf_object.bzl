"""Compiles a BPF C program into an object file loadable by libbpf."""

load("@rules_cc//cc/common:cc_info.bzl", "CcInfo")

def _bpf_object_impl(ctx):
    compilation_contexts = [dep[CcInfo].compilation_context for dep in ctx.attr.deps]

    args = ctx.actions.args()
    args.add_all(["-target", "bpf", "-O2", "-g", "-ffreestanding", "-nostdinc"])
    args.add("-I", ctx.file.src.dirname)
    for compilation_context in compilation_contexts:
        args.add_all(compilation_context.includes, before_each = "-I")
        args.add_all(compilation_context.quote_includes, before_each = "-I")
        args.add_all(compilation_context.system_includes, before_each = "-I")

    # The kernel UAPI headers that libbpf's linux/bpf.h includes (linux/types.h, asm/types.h), from
    # the sysroot of the C++ toolchain. After the deps, so that libbpf's newer UAPI headers win.
    sysroot_include = "/".join([p for p in [
        ctx.attr.sysroot_headers.label.workspace_root,
        ctx.attr.sysroot_headers.label.package,
        "usr/include",
    ] if p])
    args.add("-isystem", sysroot_include)
    for header in ctx.files.sysroot_headers:
        if header.path.endswith("-linux-gnu/asm/types.h"):
            args.add("-isystem", header.dirname.removesuffix("/asm"))

    args.add("-c", ctx.file.src)
    args.add("-o", ctx.outputs.out)

    ctx.actions.run(
        executable = ctx.executable._clang,
        arguments = [args],
        inputs = depset(
            [ctx.file.src] + ctx.files.hdrs + ctx.files.sysroot_headers,
            transitive = [compilation_context.headers for compilation_context in compilation_contexts],
        ),
        outputs = [ctx.outputs.out],
        mnemonic = "BpfCompile",
        progress_message = "Compiling BPF program %{input}",
    )
    return [DefaultInfo(files = depset([ctx.outputs.out]))]

_bpf_object = rule(
    implementation = _bpf_object_impl,
    attrs = {
        "src": attr.label(allow_single_file = [".c"], mandatory = True),
        "hdrs": attr.label_list(allow_files = [".h"]),
        "deps": attr.label_list(providers = [CcInfo]),
        "out": attr.output(mandatory = True),
        "_clang": attr.label(
            default = "@llvm_toolchain_llvm//:bin/clang",
            executable = True,
            allow_single_file = True,
            cfg = "exec",
        ),
        "sysroot_headers": attr.label(allow_files = True, mandatory = True),
    },
)

def bpf_object(**kwargs):
    _bpf_object(
        sysroot_headers = select({
            Label("//bazel:linux_aarch64"): Label("@sysroot_linux_arm64//sysroot:headers"),
            "//conditions:default": Label("@sysroot_linux_amd64//sysroot:headers"),
        }),
        **kwargs,
    )

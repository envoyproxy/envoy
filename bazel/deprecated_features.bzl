"""Rules for detecting and failing on deprecated build flags."""

def _check_removed_fips_define_impl(ctx):
    """Check if the deprecated --define boringssl=fips is set"""
    if ctx.var.get("boringssl") == "fips":
        fail("""
================================================================================
ERROR: --define boringssl=fips is deprecated and no longer supported.

Please use one of the new config options instead:

  For BoringSSL FIPS (Linux x86_64 only):
    bazel build --config=boringssl-fips //source/exe:envoy-static

See bazel/SSL.md for more details.
================================================================================
""")
    return []

check_removed_fips_define = rule(
    implementation = _check_removed_fips_define_impl,
    build_setting = config.string(flag = True),
)

# define name -> (replacement, docs)
_REMOVED_DEFINES = {
    "engine": ("--@proxy-wasm-cpp-host//bazel:engine=<engine>", "bazel/README.md"),
    "wasm": (
        "--@proxy-wasm-cpp-host//bazel:engine=<engine> (eg =disabled, =v8, =wasmtime)",
        "bazel/README.md",
    ),
    "sockmap": (
        "--//bazel:enable_sockmap=True",
        "docs/root/configuration/other_features/sockmap.rst",
    ),
}

def _check_removed_defines_impl(ctx):
    """Check if any removed --define flag is set"""
    for name, guidance in _REMOVED_DEFINES.items():
        replacement, docs = guidance
        if name in ctx.var:
            fail("""
================================================================================
ERROR: --define {name}={value} is no longer supported and has no effect.

Please use the following instead:

  {replacement}

See {docs} for more details.
================================================================================
""".format(name = name, replacement = replacement, docs = docs, value = ctx.var[name]))
    return []

check_removed_defines = rule(
    implementation = _check_removed_defines_impl,
    build_setting = config.string(flag = True),
)

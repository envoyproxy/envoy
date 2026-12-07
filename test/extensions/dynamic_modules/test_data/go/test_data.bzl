load("@rules_go//go:def.bzl", "go_binary")

# Builds a Go shared library for Envoy's dynamic module tests.
def test_program(name, extra_srcs = [], gotags = []):
    go_binary(
        name = name,
        srcs = ["{}/{}.go".format(name, name)] + extra_srcs,
        out = "lib{}.so".format(name),
        cgo = True,
        gotags = gotags,
        linkmode = "c-shared",
        # Keep the build ID redacted (rules_go's default before 0.65.0): a content-hashed
        # build ID is rewritten into the ELF post-link, which is non-reproducible, busts the
        # cache on every change, and desyncs coverage of the instrumented c-shared module.
        gc_linkopts = ["-buildid=redacted"],
        visibility = ["//visibility:public"],
        deps = [
            "@envoy//source/extensions/dynamic_modules:go_sdk",
            "@envoy//source/extensions/dynamic_modules:go_sdk_shared",
            "@envoy//source/extensions/dynamic_modules:go_sdk_abi",
        ],
    )

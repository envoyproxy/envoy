load(
    "//bazel:envoy_build_system.bzl",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    extension_names = ["envoy.tls.certificate_selectors.default"],
    deps = [
        "//envoy/registry",
        "//envoy/ssl:handshaker_interface",
        "//source/common/tls:server_context_lib",
        "//source/extensions/transport_sockets/tls/cert_selectors/default_selector:config",
    ],
)

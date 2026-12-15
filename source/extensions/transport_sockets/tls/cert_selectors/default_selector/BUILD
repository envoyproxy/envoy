load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_extension",
    "envoy_extension_package",
)

licenses(["notice"])  # Apache 2

# Registers the config factory of the default TLS certificate selector, whose code is in
# //source/common/tls, so that the selector can be configured. It's built into the TLS transport
# socket.

envoy_extension_package()

envoy_cc_extension(
    name = "config",
    srcs = ["config.cc"],
    # Core TLS and QUIC tests configure the default selector.
    extra_visibility = [
        "//test/common/quic:__subpackages__",
        "//test/common/tls:__subpackages__",
    ],
    deps = [
        "//envoy/registry",
        "//envoy/ssl:handshaker_interface",
        "//source/common/tls:server_context_lib",
    ],
)

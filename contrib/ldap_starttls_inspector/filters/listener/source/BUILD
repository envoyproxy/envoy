load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_contrib_extension",
    "envoy_cc_library",
    "envoy_contrib_package",
)

licenses(["notice"])  # Apache 2

envoy_contrib_package()

# LDAP StartTLS inspector listener filter.
# Answers the LDAP v3 StartTLS ExtendedRequest so the TLS handshake can be routed on SNI.

envoy_cc_library(
    name = "ldap_message_parser_lib",
    srcs = ["ldap_message_parser.cc"],
    hdrs = ["ldap_message_parser.h"],
    deps = [
        "@abseil-cpp//absl/strings",
    ],
)

envoy_cc_library(
    name = "ldap_starttls_inspector_lib",
    srcs = ["ldap_starttls_inspector.cc"],
    hdrs = ["ldap_starttls_inspector.h"],
    deps = [
        ":ldap_message_parser_lib",
        "//envoy/event:timer_interface",
        "//envoy/network:filter_interface",
        "//envoy/network:listen_socket_interface",
        "//envoy/stats:stats_interface",
        "//envoy/stats:stats_macros",
        "//source/common/buffer:buffer_lib",
        "//source/common/common:assert_lib",
        "//source/common/common:logger_lib",
        "//source/common/protobuf:utility_lib",
        "@envoy_api//contrib/envoy/extensions/filters/listener/ldap_starttls_inspector/v3alpha:pkg_cc_proto",
    ],
)

envoy_cc_contrib_extension(
    name = "config",
    srcs = ["config.cc"],
    hdrs = ["config.h"],
    deps = [
        ":ldap_starttls_inspector_lib",
        "//envoy/registry",
        "//envoy/server:filter_config_interface",
        "//source/common/protobuf:message_validator_lib",
        "@envoy_api//contrib/envoy/extensions/filters/listener/ldap_starttls_inspector/v3alpha:pkg_cc_proto",
    ],
)

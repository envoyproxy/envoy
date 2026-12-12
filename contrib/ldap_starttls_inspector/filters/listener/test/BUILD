load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_test",
    "envoy_contrib_package",
)

licenses(["notice"])  # Apache 2

envoy_contrib_package()

envoy_cc_test(
    name = "ldap_message_parser_test",
    srcs = ["ldap_message_parser_test.cc"],
    deps = [
        "//contrib/ldap_starttls_inspector/filters/listener/source:ldap_message_parser_lib",
    ],
)

envoy_cc_test(
    name = "ldap_starttls_inspector_test",
    srcs = ["ldap_starttls_inspector_test.cc"],
    deps = [
        "//contrib/ldap_starttls_inspector/filters/listener/source:ldap_starttls_inspector_lib",
        "//source/common/buffer:buffer_lib",
        "//source/common/network:io_socket_error_lib",
        "//source/common/stats:isolated_store_lib",
        "//test/mocks/event:event_mocks",
        "//test/mocks/network:network_mocks",
        "//test/test_common:utility_lib",
        "@envoy_api//contrib/envoy/extensions/filters/listener/ldap_starttls_inspector/v3alpha:pkg_cc_proto",
    ],
)

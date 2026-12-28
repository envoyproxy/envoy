load("@envoy//bazel:envoy_build_system.bzl", "envoy_mobile_package")
load("//bazel:envoy_mobile_cc_test.bzl", "envoy_cc_test_with_engine_builder")

licenses(["notice"])  # Apache 2

envoy_mobile_package()

envoy_cc_test_with_engine_builder(
    name = "engine_common_test",
    srcs = ["engine_common_test.cc"],
    deps = [
        "//library/common:engine_common_lib",
        "@envoy_build_config//:extension_registry",
    ],
)

envoy_cc_test_with_engine_builder(
    name = "internal_engine_test",
    srcs = ["internal_engine_test.cc"],
    deps = [
        "//library/common:internal_engine_lib_no_stamp",
        "//library/common/bridge:utility_lib",
        "//library/common/http:header_utility_lib",
        "//library/common/types:c_types_lib",
        "//test/common/integration:test_server_lib",
        "//test/common/mocks/common:common_mocks",
        "//test/common/mocks/dns:mock_dns_resolver_lib",
        "//test/common/mocks/event:event_mocks",
        "@envoy//source/common/api:os_sys_calls_lib",
        "@envoy//test/common/http:common_lib",
        "@envoy//test/mocks/thread:thread_mocks",
        "@envoy//test/test_common:registry_lib",
        "@envoy//test/test_common:threadsafe_singleton_injector_lib",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/buffer/v3:pkg_cc_proto",
        "@envoy_build_config//:test_extensions",
    ],
)

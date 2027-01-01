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
    name = "local_cache_test",
    srcs = ["local_cache_test.cc"],
    extension_names = ["envoy.http.ext_authz.cache.local"],
    deps = [
        "//envoy/registry",
        "//source/extensions/filters/http/ext_authz",
        "//source/extensions/http/ext_authz/cache/local:config",
        "//source/extensions/http/ext_authz/cache/local:local_cache_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/network:connection_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/ssl:ssl_mocks",
        "//test/test_common:simulated_time_system_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/filters/http/ext_authz/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/http/ext_authz/cache/local/v3:pkg_cc_proto",
    ],
)

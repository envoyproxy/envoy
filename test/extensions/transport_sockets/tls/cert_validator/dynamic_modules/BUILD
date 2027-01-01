load(
    "//bazel:envoy_build_system.bzl",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_cc_dyn_module_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_dyn_module_test(
    name = "dynamic_modules_cert_validator_test",
    srcs = ["dynamic_modules_cert_validator_test.cc"],
    data = [
        "//test/common/tls/test_data:certs",
        "//test/extensions/dynamic_modules/test_data/c:cert_validator_config_new_fail",
        "//test/extensions/dynamic_modules/test_data/c:cert_validator_empty_digest",
        "//test/extensions/dynamic_modules/test_data/c:cert_validator_fail",
        "//test/extensions/dynamic_modules/test_data/c:cert_validator_filter_state",
        "//test/extensions/dynamic_modules/test_data/c:cert_validator_no_client_cert",
        "//test/extensions/dynamic_modules/test_data/c:cert_validator_no_op",
        "//test/extensions/dynamic_modules/test_data/c:cert_validator_not_validated",
        "//test/extensions/dynamic_modules/test_data/c:cert_validator_verify_mode",
        "//test/extensions/dynamic_modules/test_data/c:no_op",
    ],
    extension_names = ["envoy.tls.cert_validator.dynamic_modules"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/common/common:hex_lib",
        "//source/common/crypto:utility_lib",
        "//source/common/router:string_accessor_lib",
        "//source/extensions/transport_sockets/tls/cert_validator/dynamic_modules:config",
        "//test/common/tls:ssl_test_utils",
        "//test/common/tls/cert_validator:test_common",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/network:network_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:environment_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/transport_sockets/tls/cert_validator/dynamic_modules/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_dyn_module_test(
    name = "dynamic_modules_cert_validator_integration_test",
    size = "large",
    srcs = ["dynamic_modules_cert_validator_integration_test.cc"],
    data = [
        "//test/common/tls/test_data:certs",
        "//test/config/integration/certs",
        "//test/extensions/dynamic_modules/test_data/c:cert_validator_accept_once",
        "//test/extensions/dynamic_modules/test_data/c:cert_validator_verify_mode",
    ],
    extension_names = ["envoy.tls.cert_validator.dynamic_modules"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
    },
    tags = ["skip_on_windows"],
    deps = [
        "//source/common/tls:context_lib",
        "//source/extensions/transport_sockets/tls/cert_validator/dynamic_modules:config",
        "//test/config:utility_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/integration:http_integration_lib",
        "//test/test_common:environment_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/config/bootstrap/v3:pkg_cc_proto",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/transport_sockets/tls/v3:pkg_cc_proto",
    ],
)

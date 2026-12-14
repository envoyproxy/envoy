load("//test/extensions/dynamic_modules/test_data/cpp:test_data.bzl", "test_program")

licenses(["notice"])  # Apache 2

test_program(name = "early_header_mutation_integration_test")

test_program(name = "header_formatter_integration_test")

test_program(name = "http")

test_program(name = "http_integration_test")

test_program(name = "listener_integration_test")

test_program(
    name = "memory_tracking_integration_test",
    deps = ["//source/extensions/dynamic_modules/sdk/cpp:memory_tracking"],
)

test_program(name = "network_integration_test")

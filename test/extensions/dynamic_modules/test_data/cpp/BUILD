load("//test/extensions/dynamic_modules/test_data/cpp:test_data.bzl", "test_program")

licenses(["notice"])  # Apache 2

PENDING_TASK_SRCS = [
    "pending_task.cc",
    "pending_task.h",
]

test_program(name = "early_header_mutation_integration_test")

test_program(name = "header_formatter_integration_test")

test_program(
    name = "http",
    extra_srcs = PENDING_TASK_SRCS,
)

test_program(name = "http_integration_test")

test_program(
    name = "listener_integration_test",
    extra_srcs = PENDING_TASK_SRCS,
)

test_program(
    name = "network_integration_test",
    extra_srcs = PENDING_TASK_SRCS,
)

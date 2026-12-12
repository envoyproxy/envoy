load("@base_pip3//:requirements.bzl", "requirement")
load("@rules_python//python:defs.bzl", "py_binary", "py_test")

licenses(["notice"])  # Apache 2

exports_files([
    "extensions_schema.yaml",
])

py_binary(
    name = "security_profile",
    srcs = ["security_profile.py"],
    deps = [requirement("pyyaml")],
)

py_test(
    name = "security_profile_test",
    srcs = [
        "security_profile.py",
        "security_profile_test.py",
    ],
    deps = [requirement("pyyaml")],
)

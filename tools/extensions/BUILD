load("@aspect_bazel_lib//lib:jq.bzl", "jq")
load("@aspect_bazel_lib//lib:yq.bzl", "yq")
load("@bazel_skylib//rules:build_test.bzl", "build_test")
load("@bazel_skylib//rules:diff_test.bzl", "diff_test")
load("@envoy_toolshed//:macros.bzl", "json_data")
load("//source/extensions:all_extensions.bzl", "CONFIGURED_EXTENSIONS")

licenses(["notice"])  # Apache 2

exports_files([
    "extensions_schema.yaml",
])

json_data(
    name = "configured_extensions",
    data = CONFIGURED_EXTENSIONS,
)

yq(
    name = "contrib_metadata",
    srcs = ["//contrib:extensions_metadata.yaml"],
    outs = ["contrib_metadata.json"],
    args = ["-o=json"],
)

yq(
    name = "core_metadata",
    srcs = ["//source/extensions:extensions_metadata.yaml"],
    outs = ["core_metadata.json"],
    args = ["-o=json"],
)

jq(
    name = "security_profile",
    srcs = [
        ":configured_extensions",
        ":contrib_metadata",
        ":core_metadata",
    ],
    out = "security_profile.json",
    args = ["--slurp"],
    filter_file = "security_profile.jq",
)

build_test(
    name = "security_profile_build_test",
    targets = [":security_profile"],
)

jq(
    name = "test_report",
    testonly = True,
    srcs = ["testdata/profile_inputs.json"],
    out = "test_report.json",
    args = ["--binary"],
    filter_file = "security_profile.jq",
)

diff_test(
    name = "security_profile_test",
    file1 = "testdata/expected_report.json",
    file2 = ":test_report",
)

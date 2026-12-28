load("@aspect_bazel_lib//lib:jq.bzl", "jq")
load("@aspect_bazel_lib//lib:yq.bzl", "yq")
load("@bazel_skylib//lib:dicts.bzl", "dicts")
load("@bazel_skylib//rules:build_test.bzl", "build_test")
load("@bazel_skylib//rules:diff_test.bzl", "diff_test")
load("@envoy_toolshed//:macros.bzl", "json_data")
load("//contrib:contrib_build_config.bzl", "CONTRIB_EXTENSIONS")
load("//source/extensions:all_extensions.bzl", "CONFIGURED_EXTENSIONS")

licenses(["notice"])  # Apache 2

exports_files([
    "extensions_schema.yaml",
])

json_data(
    name = "configured_extensions",
    data = CONFIGURED_EXTENSIONS,
)

json_data(
    name = "configured_extensions_contrib",
    data = dicts.add(CONFIGURED_EXTENSIONS, CONTRIB_EXTENSIONS),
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

jq(
    name = "security_profile_contrib",
    srcs = [
        ":configured_extensions_contrib",
        ":contrib_metadata",
        ":core_metadata",
    ],
    out = "security_profile_contrib.json",
    args = ["--slurp"],
    filter_file = "security_profile.jq",
)

build_test(
    name = "security_profile_build_test",
    targets = [
        ":security_profile",
        ":security_profile_contrib",
    ],
)

jq(
    name = "test_report",
    testonly = True,
    srcs = [
        "testdata/configured_extensions.json",
        "testdata/contrib_metadata.json",
        "testdata/core_metadata.json",
    ],
    out = "test_report.json",
    args = [
        "--slurp",
        "--binary",
    ],
    filter_file = "security_profile.jq",
)

diff_test(
    name = "security_profile_test",
    file1 = "testdata/expected_report.json",
    file2 = ":test_report",
)

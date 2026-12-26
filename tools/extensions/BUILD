load("@aspect_bazel_lib//lib:jq.bzl", "jq")
load("@aspect_bazel_lib//lib:yq.bzl", "yq")
load("@bazel_skylib//lib:dicts.bzl", "dicts")
load("@bazel_skylib//rules:build_test.bzl", "build_test")
load("@bazel_skylib//rules:diff_test.bzl", "diff_test")
load("@envoy_toolshed//:macros.bzl", "json_data")
load("//contrib:contrib_build_config.bzl", "CONTRIB_EXTENSIONS")
load("//source/extensions:all_extensions.bzl", "CONFIGURED_EXTENSIONS", "REQUIRED_EXTENSIONS")
load("//source/extensions:extensions_build_config.bzl", "EXTENSIONS")

licenses(["notice"])  # Apache 2

exports_files([
    "extensions_schema.yaml",
])

# Use the checked-in labels even when @envoy_build_config is overridden.
json_data(
    name = "extension_catalog",
    data = dicts.add(REQUIRED_EXTENSIONS, EXTENSIONS, CONTRIB_EXTENSIONS),
)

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

# security_profile.jq reads metadata and the catalog before the selected maps.
_CORE_INPUTS = [
    ":contrib_metadata",
    ":core_metadata",
    ":extension_catalog",
] + [":configured_extensions"]

# Keep both labels when an override and a contrib extension share a name.
_CONTRIB_INPUTS = _CORE_INPUTS + [":configured_extensions_contrib"]

_TRUSTED_UPSTREAM = [
    "--slurp",
    "--argjson",
    "trusted_upstream",
    "true",
]

_UNTRUSTED_UPSTREAM = [
    "--slurp",
    "--argjson",
    "trusted_upstream",
    "false",
]

[
    jq(
        name = report,
        srcs = inputs,
        out = report + ".json",
        args = profile,
        filter_file = "security_profile.jq",
    )
    for report, inputs, profile in [
        ("security_profile", _CORE_INPUTS, _TRUSTED_UPSTREAM),
        ("security_profile_contrib", _CONTRIB_INPUTS, _TRUSTED_UPSTREAM),
        ("security_profile_untrusted_upstream", _CORE_INPUTS, _UNTRUSTED_UPSTREAM),
        ("security_profile_contrib_untrusted_upstream", _CONTRIB_INPUTS, _UNTRUSTED_UPSTREAM),
    ]
]

build_test(
    name = "security_profile_build_test",
    targets = [
        ":security_profile",
        ":security_profile_contrib",
        ":security_profile_contrib_untrusted_upstream",
        ":security_profile_untrusted_upstream",
    ],
)

_TEST_INPUTS = [
    "testdata/contrib_metadata.json",
    "testdata/core_metadata.json",
    "testdata/extension_catalog.json",
] + [
    "testdata/configured_extensions.json",
    "testdata/contrib_extensions.json",
]

jq(
    name = "test_report",
    testonly = True,
    srcs = _TEST_INPUTS,
    out = "test_report.json",
    args = _TRUSTED_UPSTREAM + ["--binary"],
    filter_file = "security_profile.jq",
)

diff_test(
    name = "security_profile_test",
    file1 = "testdata/expected_report.json",
    file2 = ":test_report",
)

jq(
    name = "test_report_untrusted_upstream",
    testonly = True,
    srcs = _TEST_INPUTS,
    out = "test_report_untrusted_upstream.json",
    args = _UNTRUSTED_UPSTREAM + ["--binary"],
    filter_file = "security_profile.jq",
)

diff_test(
    name = "security_profile_untrusted_upstream_test",
    file1 = "testdata/expected_report_untrusted_upstream.json",
    file2 = ":test_report_untrusted_upstream",
)

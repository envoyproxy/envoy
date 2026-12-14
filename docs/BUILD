load("@bazel_skylib//rules:common_settings.bzl", "bool_flag", "string_flag")
load("@docs_pip3//:requirements.bzl", "requirement")
load("@envoy//bazel:envoy_rbe.bzl", "envoy_exec_properties")
load("@envoy_toolshed//dependency:macros.bzl", "module_deps_json", "module_updater")
load("@envoy_toolshed//sphinx:sphinx.bzl", "sphinx_generated_sources", "sphinx_html", "sphinx_sources", "sphinx_sources_tar")

licenses(["notice"])  # Apache 2

# Emit `foo` rather than `foo.html` links. Off by default so PR previews,
# local builds and anything rendered straight from a file/object store keep
# working. envoy-website turns it on and serves `/foo` from `foo.html`.
bool_flag(
    name = "pretty_links",
    build_setting_default = False,
    visibility = ["//visibility:public"],
)

string_flag(
    name = "sphinx_args",
    build_setting_default = "",
    visibility = ["//visibility:public"],
)

string_flag(
    name = "build_sha",
    build_setting_default = "",
    visibility = ["//visibility:public"],
)

string_flag(
    name = "docs_tag",
    build_setting_default = "",
    visibility = ["//visibility:public"],
)

config_setting(
    name = "with_pretty_links",
    flag_values = {":pretty_links": "True"},
)

_LINK_SUFFIX_ENV = select({
    ":with_pretty_links": {"ENVOY_DOCS_LINK_SUFFIX": ""},
    "//conditions:default": {},
})

exports_files([
    ".bazelrc",
    "MODULE.bazel",
    "MODULE.bazel.lock",
    "v2_mapping.json",
    "empty_extensions.json",
    "redirects.txt",
])

module_deps_json(
    name = "module_deps",
    lockfile = "//:MODULE.bazel.lock",
    module_file = "//:MODULE.bazel",
)

module_updater(
    name = "update_module",
    bazelrc = "@envoy//:.bazelrc",
    dependencies = ":module_deps",
    module_file = "//:MODULE.bazel",
)

filegroup(
    name = "configs",
    srcs = glob(
        ["root/**/*.yaml"],
        exclude = [
            "root/_configs/go/*",
            "root/**/envoy-dynamic-cds-demo.yaml",
            "root/**/envoy-dynamic-lds-demo.yaml",
            "root/**/envoy-dynamic-filesystem-demo.yaml",
            "root/operations/_include/traffic_tapping_*.yaml",
            "root/configuration/http/http_filters/_include/checksum_filter.yaml",
            "root/configuration/http/http_filters/_include/client_cert_filter.yaml",
            "root/configuration/http/http_filters/_include/ai-protocol-manager-token-usage-cel.yaml",
            "root/configuration/http/http_filters/_include/dns-cache-circuit-breaker.yaml",
            "root/configuration/http/http_filters/_include/geoip-filter.yaml",
            "root/configuration/listeners/network_filters/_include/geoip-network-filter.yaml",
            "root/configuration/http/http_filters/_include/http-cache-configuration-fs.yaml",
            "root/configuration/http/http_filters/_include/http-cache-v2-configuration-fs.yaml",
            "root/configuration/other_features/_include/hyperscan_matcher.yaml",
            "root/configuration/other_features/_include/hyperscan_matcher_multiple.yaml",
            "root/configuration/other_features/_include/hyperscan_regex_engine.yaml",
            "root/configuration/other_features/_include/qatzip.yaml",
            "root/configuration/other_features/_include/qatzstd.yaml",
            "root/intro/arch_overview/security/_include/ssl.yaml",
            "root/configuration/listeners/network_filters/_include/generic_proxy_filter.yaml",
            "root/configuration/overview/_include/xds_api/oauth-sds-example.yaml",
            "root/configuration/security/_include/sds-source-example.yaml",
            "root/configuration/http/http_filters/_include/ip-tagging-filter.yaml",
            "root/api-v3/config/contrib/load_balancing_policies/peak_ewma/_include/peak-ewma.yaml",
            "root/configuration/http/http_filters/_include/language-filter-french.yaml",
            "root/configuration/http/http_filters/_include/language-filter.yaml",
            "root/configuration/listeners/listener_filters/_include/postgres-inspector-dynamic-forward-proxy.yaml",
            "root/configuration/listeners/listener_filters/_include/postgres-inspector-ssl.yaml",
            "root/configuration/listeners/listener_filters/_include/postgres-inspector.yaml",
            "root/configuration/listeners/network_filters/_include/geoip-network-filter-client-ip.yaml",
            "root/configuration/listeners/network_filters/_include/kafka-broker-filter-api-keys.yaml",
            "root/configuration/listeners/network_filters/_include/kafka-broker-filter-mutation.yaml",
            "root/configuration/listeners/network_filters/_include/kafka-broker-filter.yaml",
            "root/configuration/listeners/network_filters/_include/kafka-mesh-filter.yaml",
            "root/configuration/listeners/network_filters/_include/mysql-proxy-filter-rbac.yaml",
            "root/configuration/listeners/network_filters/_include/mysql-proxy-filter.yaml",
            "root/configuration/listeners/network_filters/_include/postgres-proxy-filter-rbac.yaml",
            "root/configuration/listeners/network_filters/_include/postgres-proxy-filter.yaml",
            "root/configuration/observability/stat_sinks/_include/kafka-stat-sink.yaml",
            "root/configuration/other_features/_include/istio-hbone.yaml",
            "root/configuration/security/_include/secret-xds-certificate-rotation-poll.yaml",
            "root/configuration/security/_include/secret-xds-certificate-rotation.yaml",
            "root/configuration/http/http_filters/_include/priority-load-shed-filter.yaml",
            "root/configuration/listeners/udp_filters/_include/udp-proxy-gso.yaml",
            "root/configuration/other_features/_include/sockmap-socket-interface.yaml",
            "root/configuration/http/http_filters/_include/filter-chain-filter-hybrid.yaml",
            "root/configuration/http/http_filters/_include/filter-chain-filter-multiple.yaml",
            "root/configuration/http/http_filters/_include/jwt-authn-extract-only-rbac.yaml",
            "root/configuration/http/http_filters/_include/mcp-filter.yaml",
            "root/configuration/http/http_filters/_include/rate-limit-quota-filter-configuration.yaml",
            "root/configuration/http/http_filters/_include/rate-limit-quota-filter-grpc-status.yaml",
            "root/configuration/http/http_filters/_include/upstream-rbac-filter.yaml",
            "root/configuration/listeners/listener_filters/_include/proxy-protocol-filter-state.yaml",
            "root/configuration/listeners/network_filters/_include/rbac-filter-tcp-proxy.yaml",
            "root/configuration/operations/overload_manager/_include/container_cpu_utilization_monitor_overload.yaml",
            "root/configuration/operations/overload_manager/_include/cpu_utilization_monitor_overload.yaml",
            # Validating a dynamic module filter loads its module, which the docs do not ship.
            "root/configuration/operations/overload_manager/_include/overload-manager-dynamic-module-load-shed-point.yaml",
            "root/intro/arch_overview/security/_include/rbac-condition.yaml",
        ],
    ) + select({
        "@envoy//bazel:windows_x86_64": [],
        "//conditions:default": [
            "root/configuration/http/http_filters/_include/ai-protocol-manager-token-usage-cel.yaml",
            "root/configuration/http/http_filters/_include/dns-cache-circuit-breaker.yaml",
            "root/configuration/http/http_filters/_include/filter-chain-filter-hybrid.yaml",
            "root/configuration/http/http_filters/_include/filter-chain-filter-multiple.yaml",
            "root/configuration/http/http_filters/_include/jwt-authn-extract-only-rbac.yaml",
            "root/configuration/http/http_filters/_include/mcp-filter.yaml",
            "root/configuration/http/http_filters/_include/rate-limit-quota-filter-configuration.yaml",
            "root/configuration/http/http_filters/_include/rate-limit-quota-filter-grpc-status.yaml",
            "root/configuration/http/http_filters/_include/upstream-rbac-filter.yaml",
            "root/configuration/listeners/listener_filters/_include/proxy-protocol-filter-state.yaml",
            "root/configuration/listeners/network_filters/_include/rbac-filter-tcp-proxy.yaml",
            "root/configuration/operations/overload_manager/_include/container_cpu_utilization_monitor_overload.yaml",
            "root/configuration/operations/overload_manager/_include/cpu_utilization_monitor_overload.yaml",
            "root/intro/arch_overview/security/_include/rbac-condition.yaml",
            "root/intro/arch_overview/security/_include/ssl.yaml",
        ],
    }) + select({
        # The GSO writer is only there with QUIC, on Linux.
        "@envoy//bazel:http3_enabled_and_linux": [
            "root/configuration/listeners/udp_filters/_include/udp-proxy-gso.yaml",
        ],
        "//conditions:default": [],
    }) + select({
        # The sockmap socket interface is only there on Linux.
        "@envoy//bazel:linux": [
            "root/configuration/other_features/_include/sockmap-socket-interface.yaml",
        ],
        "//conditions:default": [],
    }),
    visibility = ["//visibility:public"],
)

filegroup(
    name = "contrib_configs",
    srcs = [
        "root/api-v3/config/contrib/load_balancing_policies/peak_ewma/_include/peak-ewma.yaml",
        "root/configuration/http/http_filters/_include/checksum_filter.yaml",
        "root/configuration/http/http_filters/_include/client_cert_filter.yaml",
        "root/configuration/http/http_filters/_include/language-filter.yaml",
        "root/configuration/http/http_filters/_include/language-filter-french.yaml",
        "root/configuration/listeners/listener_filters/_include/postgres-inspector.yaml",
        "root/configuration/listeners/listener_filters/_include/postgres-inspector-dynamic-forward-proxy.yaml",
        "root/configuration/listeners/listener_filters/_include/postgres-inspector-ssl.yaml",
        "root/configuration/listeners/network_filters/_include/generic_proxy_filter.yaml",
        "root/configuration/listeners/network_filters/_include/kafka-broker-filter.yaml",
        "root/configuration/listeners/network_filters/_include/kafka-broker-filter-api-keys.yaml",
        "root/configuration/listeners/network_filters/_include/kafka-broker-filter-mutation.yaml",
        "root/configuration/listeners/network_filters/_include/kafka-mesh-filter.yaml",
        "root/configuration/listeners/network_filters/_include/mysql-proxy-filter.yaml",
        "root/configuration/listeners/network_filters/_include/mysql-proxy-filter-rbac.yaml",
        "root/configuration/listeners/network_filters/_include/postgres-proxy-filter.yaml",
        "root/configuration/listeners/network_filters/_include/postgres-proxy-filter-rbac.yaml",
        "root/configuration/observability/stat_sinks/_include/kafka-stat-sink.yaml",
        "root/configuration/other_features/_include/istio-hbone.yaml",
    ] + select({
        "@envoy//bazel:windows_x86_64": [],
        "//conditions:default": glob(["root/_configs/go/*.yaml"]),
    }),
    visibility = ["//visibility:public"],
)

filegroup(
    name = "proto_examples",
    srcs = glob(["root/**/*.pb"]),
    visibility = ["//visibility:public"],
)

sphinx_generated_sources(
    name = "extensions_security_rst",
    srcs = [
        "@envoy//contrib:extensions_metadata.yaml",
        "@envoy//source/extensions:extensions_metadata.yaml",
    ],
    args = [
        "$(location @envoy//source/extensions:extensions_metadata.yaml)",
        "$(location @envoy//contrib:extensions_metadata.yaml)",
    ],
    tool = "//tools:generate_extensions_security_rst",
)

sphinx_generated_sources(
    name = "external_deps_rst",
    srcs = ["@envoy//bazel:all_repository_locations"],
    args = ["$(location @envoy//bazel:all_repository_locations)"],
    tool = "//tools:generate_external_deps_rst",
)

sphinx_generated_sources(
    name = "empty_protos_rst",
    srcs = [":empty_extensions.json"],
    args = ["$(location :empty_extensions.json)"],
    tool = "//tools/protodoc:generate_empty",
)

sphinx_generated_sources(
    name = "version_histories",
    srcs = [
        ":versions.yaml",
        "@envoy//:VERSION.txt",
        "@envoy//changelogs",
        "@envoy//changelogs:changelogs.yaml",
    ],
    args = [
        "--version_file=$(location @envoy//:VERSION.txt)",
        "--versions=$(location :versions.yaml)",
    ],
    prefix = "version_history",
    tool = "//tools:generate_version_histories",
)

sphinx_sources(
    name = "sphinx_base",
    srcs = [
        ":conf.py",
        ":redirects.txt",
        ":versions.yaml",
    ],
)

sphinx_sources(
    name = "sphinx_root",
    srcs = glob([
        "root/**/*.css",
        "root/**/*.html",
        "root/**/*.ico",
        "root/**/*.jpeg",
        "root/**/*.jpg",
        "root/**/*.js",
        "root/**/*.json",
        "root/**/*.pb",
        "root/**/*.png",
        "root/**/*.proto",
        "root/**/*.rst",
        "root/**/*.svg",
        "root/**/*.yaml",
    ]) + ["root/_pygments/style.py"],
    strip_prefix = "root",
)

sphinx_sources(
    name = "sphinx_inventories",
    srcs = glob(["inventories/**/*.inv"]),
)

sphinx_sources(
    name = "repo_configs",
    srcs = ["@envoy//configs:files"],
    prefix = "_configs/repo",
    strip_prefix = "/configs",
)

sphinx_sources(
    name = "rst_files",
    deps = [
        ":empty_protos_rst",
        ":extensions_security_rst",
        ":external_deps_rst",
        ":repo_configs",
        ":sphinx_base",
        ":sphinx_inventories",
        ":sphinx_root",
        ":version_histories",
        "//tools/protodoc:api_v3_protodoc",
        "@envoy-examples//_docs:sources",
    ],
)

# The docs build does not use this: it is for consumers of the rst.
sphinx_sources_tar(
    name = "rst",
    srcs = [":rst_files"],
    out = "rst.tar.gz",
)

# Sphinx builds in parallel (`-j auto`), which needs more than the single core (and 3GiB) of an
# action on the default pool.
SPHINX_EXEC_PROPERTIES = envoy_exec_properties(
    rbe_pool = "linux_x64_large",
    test = False,
)

# Sphinx, and the theme and the extensions that `conf.py` uses.
SPHINX_DEPS = [
    "@envoy_toolshed//sphinx/ext:yaml_include",
    requirement("pyyaml"),
    requirement("sphinx"),
    requirement("sphinx-copybutton"),
    requirement("sphinx-rtd-theme"),
    requirement("sphinx-tabs"),
    requirement("sphinxcontrib-httpdomain"),
    requirement("sphinxcontrib-jquery"),
    requirement("sphinxext-rediraffe"),
]

sphinx_html(
    name = "html_release",
    srcs = [":rst_files"],
    out = "html_release.tar.gz",
    # Build sha/tag may be supplied with --@envoy-docs//:build_sha=<sha> and
    # --@envoy-docs//:docs_tag=<tag>. When unset, stamped builds fall back to workspace status
    # (ENVOY_BUILD_SCM_REVISION), BUILD_DOCS_SHA, and BUILD_DOCS_TAG environment variables.
    build_sha = ":build_sha",
    docs_tag = ":docs_tag",
    env = _LINK_SUFFIX_ENV,
    exec_properties = SPHINX_EXEC_PROPERTIES,
    sphinx_args_flag = ":sphinx_args",
    stamp = 1,
    version_file = "@envoy//:VERSION.txt",
    visibility = ["//visibility:public"],
    deps = SPHINX_DEPS,
)

# No git stamping, speeds up local dev switching branches
sphinx_html(
    name = "html",
    srcs = [":rst_files"],
    out = "html.tar.gz",
    build_sha = ":build_sha",
    docs_tag = ":docs_tag",
    env = _LINK_SUFFIX_ENV,
    exec_properties = SPHINX_EXEC_PROPERTIES,
    sphinx_args_flag = ":sphinx_args",
    version_file = "@envoy//:VERSION.txt",
    visibility = ["//visibility:public"],
    deps = SPHINX_DEPS,
)

alias(
    name = "envoy-docs",
    actual = ":html_release",
    visibility = ["//visibility:public"],
)

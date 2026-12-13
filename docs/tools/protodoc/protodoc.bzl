load("@envoy//tools/api_proto_plugin:plugin.bzl", "api_proto_plugin_aspect", "api_proto_plugin_impl")
load("@envoy_toolshed//sphinx:sphinx.bzl", "sphinx_sources_info")
load("@protobuf//bazel/common:proto_info.bzl", "ProtoInfo")

ProtodocInfo = provider(
    doc = "The protos to document for a target.",
    fields = {
        "protos": "Paths (from the root of their repo) of the protos that the target directly depends on.",
    },
)

# Where the docs go for the protos under each path.
_API_ROOTS = [
    ("envoy/", "api-v3"),
    ("contrib/envoy/", "api-v3"),
    ("xds/", "xds"),
]

def _proto_path(proto):
    """The path of a proto from the root of its repo."""
    path = proto.short_path
    if "/_virtual_imports/" in path:
        return path.split("/_virtual_imports/")[1].split("/", 1)[1]
    if path.startswith("../"):
        return path.split("/", 2)[2]
    return path

def _protodoc_impl(target, ctx):
    protos = [
        _proto_path(proto)
        for dep in getattr(ctx.rule.attr, "deps", [])
        if ProtoInfo in dep
        for proto in dep[ProtoInfo].direct_sources
    ]
    return api_proto_plugin_impl(target, ctx, "rst", "protodoc", [".rst"]) + [
        ProtodocInfo(protos = protos),
    ]

# Bazel aspect (https://docs.bazel.build/versions/master/starlark/aspects.html)
# that can be invoked from the CLI to produce docs via //tools/protodoc for
# proto_library targets. Example use:
#
#   bazel build //api --aspects tools/protodoc/protodoc.bzl%protodoc_aspect \
#       --output_groups=rst
#
# The aspect builds the transitive docs, so any .proto in the dependency graph
# get docs created.
protodoc_aspect = api_proto_plugin_aspect(Label("//tools/protodoc"), _protodoc_impl)

def _docs_path(rst, protos):
    """The path in the docs of the rst for a proto, if it is one to document."""

    # The path of the rst is `<package of the proto_library>/<its name>/<path of the proto>.rst`:
    # the `proto_library`s of the API are all named `pkg`.
    for prefix, root in _API_ROOTS:
        marker = "pkg/" + prefix
        if marker not in rst.path:
            continue
        path = rst.path.split(marker)[1]

        # Only the protos of the API, not the ones that they depend on.
        if (prefix + path) not in protos:
            return None
        return "%s/%s" % (root, path)
    return None

def _protodoc_rule_impl(ctx):
    sources = {}
    for dep in ctx.attr.deps:
        protos = {"%s.rst" % proto: True for proto in dep[ProtodocInfo].protos}
        for rst in dep[OutputGroupInfo].rst.to_list():
            envoy_api = (
                rst.short_path.startswith("../envoy_api") or
                rst.short_path.startswith("../xds")
            )
            if not envoy_api:
                continue
            path = _docs_path(rst, protos)
            if path:
                sources[path] = rst

    info = sphinx_sources_info(sources = sources)
    return [
        DefaultInfo(files = info.files),
        info,
    ]

protodoc_rule = rule(
    implementation = _protodoc_rule_impl,
    doc = """The API docs: the rst that protodoc generates for the protos that `deps` depend on directly.

Protos without anything to document have an empty rst, which Sphinx is told to ignore (see
`conf.py`).
""",
    attrs = {
        "deps": attr.label_list(aspects = [protodoc_aspect]),
    },
)

"""Generate an opt-in extension build config from Envoy's checked-in metadata."""

import argparse
import ast
import json
from pathlib import Path

import yaml

PROFILES = {
    "both": {"robust_to_untrusted_downstream_and_upstream", "data_plane_agnostic"},
    "downstream": {
        "robust_to_untrusted_downstream_and_upstream",
        "robust_to_untrusted_downstream",
        "data_plane_agnostic",
    },
}


def required_extensions(source):
    """Read the core targets that envoy_all_extensions adds independently."""
    assignments = [
        node.value
        for node in ast.parse(source).body
        if isinstance(node, ast.Assign)
        and len(node.targets) == 1
        and isinstance(node.targets[0], ast.Name)
        and node.targets[0].id == "_required_extensions"
    ]
    if len(assignments) != 1 or not isinstance(assignments[0], ast.Dict):
        raise ValueError("Expected one literal _required_extensions dictionary")
    required = ast.literal_eval(assignments[0])
    if len(required) != len(assignments[0].keys):
        raise ValueError("Duplicate required extension entries")
    return required


def generate(config, metadata, profile, required):
    """Filter literal EXTENSIONS entries without executing the build file."""
    allowed = PROFILES[profile]
    if not isinstance(metadata, dict):
        raise TypeError("Expected an extension metadata mapping")
    statements = ast.parse(config).body
    for statement in statements:
        if (
            not isinstance(statement, ast.Assign)
            or len(statement.targets) != 1
            or not isinstance(statement.targets[0], ast.Name)
        ):
            raise ValueError("Expected simple assignments in the build config")
        ast.literal_eval(statement.value)
    assignments = [s.value for s in statements if s.targets[0].id == "EXTENSIONS"]
    if len(assignments) != 1 or not isinstance(assignments[0], ast.Dict):
        raise ValueError("Expected one literal EXTENSIONS dictionary")
    mapping = assignments[0]
    extensions = ast.literal_eval(mapping)
    if len(extensions) != len(mapping.keys) or not extensions:
        raise ValueError("Empty or duplicate extension entries")

    # Several names can register factories through the same Bazel target.
    # Exclude the entire target if any associated name is unsuitable.
    excluded = set()
    for name, target in [*extensions.items(), *required.items()]:
        if not isinstance(name, str) or not isinstance(target, str):
            raise TypeError("Expected string extension names and labels")
        info = metadata.get(name)
        if not isinstance(info, dict) or info.get("security_posture") not in allowed:
            excluded.add(target)
    for name, target in required.items():
        if target in excluded:
            raise ValueError(
                f"Required extension {name} is incompatible with {profile}"
            )
    selected = {k: v for k, v in extensions.items() if v not in excluded}
    if not selected:
        raise ValueError("No extensions match this profile")
    original = ast.get_source_segment(config, mapping)
    entries = [
        f"    {json.dumps(name)}: {json.dumps(target)},"
        for name, target in sorted(selected.items())
    ]
    return config.replace(original, "\n".join(["{", *entries, "}"]), 1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--profile", choices=PROFILES, required=True)
    parser.add_argument("source", type=Path, help="Envoy source/extensions directory")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        content = generate(
            (args.source / "extensions_build_config.bzl").read_text(encoding="utf-8"),
            yaml.safe_load(
                (args.source / "extensions_metadata.yaml").read_text(encoding="utf-8")
            ),
            args.profile,
            required_extensions(
                (args.source / "all_extensions.bzl").read_text(encoding="utf-8")
            ),
        )
    except (ValueError, TypeError, SyntaxError, yaml.YAMLError) as error:
        parser.error(str(error))
    with args.output.open("x", encoding="utf-8", newline="\n") as output:
        output.write(content)


if __name__ == "__main__":
    main()

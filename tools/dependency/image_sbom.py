#!/usr/bin/env python3
"""Attach whole-image CycloneDX SBOMs to published OCI image manifests.

The release workflow has already pushed the images when this runs.  This tool
resolves each tag to its platform-specific manifest, checks that the manifest
has the same config and layers as the local OCI layout, and only then asks
cosign to attest a Syft SBOM to the resolved digest.
"""

import argparse
import copy
import hashlib
import json
import os
import pathlib
import re
import subprocess
import sys
from dataclasses import dataclass
from typing import Any, Dict, List, Optional, Sequence, Tuple


IMAGE_MEDIA_TYPES = {
    "application/vnd.oci.image.manifest.v1+json",
    "application/vnd.docker.distribution.manifest.v2+json",
}
ALLOWED_REGISTRIES = {"docker.io", "ghcr.io"}
ALLOWED_ARCHITECTURES = {"amd64", "arm64"}
DIGEST_RE = re.compile(r"^sha256:([0-9a-f]{64})$")
REPOSITORY_PART_RE = re.compile(r"^[a-z0-9]+(?:[._-][a-z0-9]+)*$")
TAG_RE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.-]{0,127}$")


class ImageSbomError(RuntimeError):
    """An input, registry, or tool failure that should stop publication."""


@dataclass(frozen=True)
class LocalImage:
    layout: pathlib.Path
    digest: str
    manifest: Dict[str, Any]

    @property
    def key(self) -> str:
        return "%s@%s" % (self.layout, self.digest)


@dataclass(frozen=True)
class RemoteImage:
    reference: str
    digest: str
    manifest: Dict[str, Any]


@dataclass(frozen=True)
class Attachment:
    local: LocalImage
    remote: RemoteImage
    registry: str
    architecture: str


def _object(raw: bytes, description: str) -> Dict[str, Any]:
    try:
        value = json.loads(raw)
    except (TypeError, ValueError) as error:
        raise ImageSbomError("invalid JSON in %s: %s" % (description, error))
    if not isinstance(value, dict):
        raise ImageSbomError("%s must contain a JSON object" % description)
    return value


def _digest(value: Any, description: str) -> str:
    if not isinstance(value, str) or not DIGEST_RE.fullmatch(value):
        raise ImageSbomError("invalid %s digest: %r" % (description, value))
    return value


def _architecture(value: Any) -> str:
    aliases = {"x86_64": "amd64", "aarch64": "arm64"}
    if not isinstance(value, str):
        raise ImageSbomError("image architecture must be a string")
    value = aliases.get(value, value)
    if value not in ALLOWED_ARCHITECTURES:
        raise ImageSbomError("unsupported image architecture: %r" % value)
    return value


def _repository_part(value: Any, description: str) -> str:
    if not isinstance(value, str) or not REPOSITORY_PART_RE.fullmatch(value):
        raise ImageSbomError("invalid %s: %r" % (description, value))
    return value


def _tag(value: Any, description: str = "image tag") -> str:
    if not isinstance(value, str) or not TAG_RE.fullmatch(value):
        raise ImageSbomError("invalid %s: %r" % (description, value))
    return value


def _content_signature(manifest: Dict[str, Any], description: str) -> Tuple[str, Tuple[str, ...]]:
    try:
        config = _digest(manifest["config"]["digest"], "%s config" % description)
        layers = tuple(
            _digest(layer["digest"], "%s layer" % description)
            for layer in manifest["layers"]
        )
    except (KeyError, TypeError) as error:
        raise ImageSbomError("%s is not an image manifest: %s" % (description, error))
    if not isinstance(manifest.get("layers"), list):
        raise ImageSbomError("%s has no layer list" % description)
    return config, layers


def read_local_image(layout: pathlib.Path) -> LocalImage:
    """Read and authenticate the single image manifest in an OCI layout."""
    try:
        index = _object((layout / "index.json").read_bytes(), str(layout / "index.json"))
    except OSError as error:
        raise ImageSbomError("cannot read OCI layout %s: %s" % (layout, error))
    descriptors = index.get("manifests")
    if not isinstance(descriptors, list) or len(descriptors) != 1:
        raise ImageSbomError("expected one image in OCI layout %s" % layout)
    descriptor = descriptors[0]
    if not isinstance(descriptor, dict) or descriptor.get("mediaType") not in IMAGE_MEDIA_TYPES:
        raise ImageSbomError("OCI layout %s does not contain one image manifest" % layout)
    digest = _digest(descriptor.get("digest"), "local image")
    algorithm, encoded = digest.split(":", 1)
    blob = layout / "blobs" / algorithm / encoded
    try:
        raw = blob.read_bytes()
    except OSError as error:
        raise ImageSbomError("cannot read local image manifest %s: %s" % (blob, error))
    if hashlib.sha256(raw).hexdigest() != encoded:
        raise ImageSbomError("local image manifest digest does not match %s" % blob)
    manifest = _object(raw, str(blob))
    _content_signature(manifest, str(blob))
    return LocalImage(layout=layout, digest=digest, manifest=manifest)


def parse_config(value: Any) -> Dict[str, Any]:
    """Parse and strictly validate the collector's manifest configuration."""
    if isinstance(value, str):
        value = _object(value.encode(), "manifest configuration")
    if not isinstance(value, dict) or not isinstance(value.get("manifests"), list):
        raise ImageSbomError("manifest configuration must contain a manifests list")
    manifests = []
    for index, item in enumerate(value["manifests"]):
        description = "manifest %d" % index
        if not isinstance(item, dict):
            raise ImageSbomError("%s must be an object" % description)
        registry = item.get("registry")
        if not isinstance(registry, str):
            raise ImageSbomError("%s has no registry" % description)
        registry = registry.rstrip("/")
        parts = registry.split("/")
        if len(parts) < 2 or parts[0] not in ALLOWED_REGISTRIES:
            raise ImageSbomError("%s has an unsupported registry: %r" % (description, registry))
        for part in parts[1:]:
            _repository_part(part, "%s registry" % description)
        name = _repository_part(item.get("name"), "%s name" % description)
        tag = _tag(item.get("tag"), "%s tag" % description)
        architectures = item.get("architectures")
        if not isinstance(architectures, list) or not architectures:
            raise ImageSbomError("%s must have architectures" % description)
        architectures = [_architecture(arch) for arch in architectures]
        if len(set(architectures)) != len(architectures):
            raise ImageSbomError("%s has duplicate architectures" % description)
        pattern = item.get("artifact-pattern")
        if not isinstance(pattern, str) or not pattern or pattern.startswith("/"):
            raise ImageSbomError("%s has an invalid artifact-pattern" % description)
        if any(part in ("", ".", "..") for part in pattern.split("/")):
            raise ImageSbomError("%s has an unsafe artifact-pattern" % description)
        placeholders = re.findall(r"\{([^{}]+)\}", pattern)
        if "arch" not in placeholders:
            raise ImageSbomError("%s artifact-pattern must contain {arch}" % description)
        if any(placeholder not in {"arch", "name", "tag"} for placeholder in placeholders):
            raise ImageSbomError("%s has an unknown artifact-pattern placeholder" % description)
        additional = item.get("additional-tags", [])
        if not isinstance(additional, list):
            raise ImageSbomError("%s additional-tags must be a list" % description)
        additional = [_tag(tag, "%s additional tag" % description) for tag in additional]
        manifests.append({
            "registry": registry,
            "name": name,
            "tag": tag,
            "architectures": architectures,
            "artifact-pattern": pattern,
            "additional-tags": additional,
        })
    if not manifests:
        raise ImageSbomError("manifest configuration has no manifests")
    return {"manifests": manifests}


def local_layout(config: Dict[str, Any], architecture: str, oci_dir: pathlib.Path) -> pathlib.Path:
    pattern = config["artifact-pattern"]
    filename = (pattern
                .replace("{arch}", architecture)
                .replace("{name}", config["name"])
                .replace("{tag}", config["tag"]))
    # The collector extracts each archive by its basename.
    basename = filename.rsplit("/", 1)[-1]
    if not basename.endswith(".tar") or basename in {"", ".tar"}:
        raise ImageSbomError("artifact-pattern does not produce an OCI tar file: %s" % filename)
    layout = oci_dir / basename[:-4]
    if not layout.is_dir():
        raise ImageSbomError("extracted OCI layout does not exist: %s" % layout)
    return layout


class Attacher:
    """Resolve, validate, generate, and attach image SBOMs."""

    def __init__(
        self,
        work_dir: pathlib.Path,
        oci_dir: pathlib.Path,
        environment: Optional[Dict[str, str]] = None,
        runner: Any = None,
        syft: str = "syft",
        cosign: str = "cosign",
        skopeo: str = "skopeo",
    ) -> None:
        self.work_dir = work_dir
        self.oci_dir = oci_dir
        self.environment = dict(os.environ if environment is None else environment)
        self.runner = runner or subprocess.run
        self.syft = syft
        self.cosign = cosign
        self.skopeo = skopeo
        self.work_dir.mkdir(parents=True, exist_ok=True)

    def _run(self, arguments: Sequence[str], capture: bool = False) -> bytes:
        kwargs: Dict[str, Any] = {"check": False}
        if capture:
            kwargs.update(stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            result = self.runner(list(arguments), **kwargs)
        except OSError as error:
            raise ImageSbomError("cannot execute %s: %s" % (arguments[0], error))
        if result.returncode != 0:
            detail = ""
            if capture and result.stderr:
                detail = ": %s" % result.stderr.decode(errors="replace").strip()
            display = list(arguments)
            if "--registry-password" in display:
                display[display.index("--registry-password") + 1] = "<redacted>"
            raise ImageSbomError("command failed (%d): %s%s" % (
                result.returncode, " ".join(display), detail))
        return result.stdout if capture else b""

    def _inspect_raw(self, reference: str) -> Tuple[Dict[str, Any], bytes]:
        raw = self._run([self.skopeo, "inspect", "--raw", "docker://" + reference], capture=True)
        return _object(raw, reference), raw

    def _resolve_remote(self, repository: str, tag: str, architecture: str) -> RemoteImage:
        tag_reference = "%s:%s" % (repository, tag)
        document, raw = self._inspect_raw(tag_reference)
        if "manifests" in document:
            descriptors = document["manifests"]
            if not isinstance(descriptors, list):
                raise ImageSbomError("invalid image index for %s" % tag_reference)
            matches = []
            for descriptor in descriptors:
                if not isinstance(descriptor, dict):
                    continue
                platform = descriptor.get("platform") or {}
                if (descriptor.get("mediaType") in IMAGE_MEDIA_TYPES
                        and platform.get("architecture") == architecture
                        and platform.get("os", "linux") == "linux"):
                    matches.append(descriptor)
            if len(matches) != 1:
                raise ImageSbomError(
                    "expected one %s image in %s, found %d" %
                    (architecture, tag_reference, len(matches)))
            digest = _digest(matches[0].get("digest"), "pushed image")
            reference = "%s@%s" % (repository, digest)
            manifest, _ = self._inspect_raw(reference)
            if "manifests" in manifest:
                raise ImageSbomError("nested image index at %s" % reference)
            _content_signature(manifest, reference)
            return RemoteImage(reference=reference, digest=digest, manifest=manifest)

        # A single-platform tag has no index descriptor to resolve.  Skopeo's
        # normal inspection supplies the registry digest and platform.
        inspection = _object(
            self._run([self.skopeo, "inspect", "docker://" + tag_reference], capture=True),
            tag_reference,
        )
        if _architecture(inspection.get("Architecture")) != architecture:
            raise ImageSbomError("unexpected platform for %s" % tag_reference)
        digest = _digest(inspection.get("Digest") or "sha256:" + hashlib.sha256(raw).hexdigest(),
                         "pushed image")
        _content_signature(document, tag_reference)
        return RemoteImage(reference="%s@%s" % (repository, digest), digest=digest, manifest=document)

    def _credentials(self, registry: str) -> Tuple[str, str]:
        host = registry.split("/", 1)[0]
        if host == "docker.io":
            username = self.environment.get("DOCKERHUB_USERNAME", "")
            password = self.environment.get("DOCKERHUB_PASSWORD", "")
        elif host == "ghcr.io":
            username = self.environment.get("GHCR_USERNAME", "")
            password = self.environment.get("GHCR_TOKEN", "")
        else:
            raise ImageSbomError("unsupported registry: %s" % host)
        if not username or not password:
            raise ImageSbomError("missing registry credentials for %s" % host)
        return username, password

    def _plan(self, config: Dict[str, Any]) -> List[Attachment]:
        plan: List[Attachment] = []
        seen = set()
        local_images: Dict[pathlib.Path, LocalImage] = {}
        for manifest in config["manifests"]:
            repository = "%s/%s" % (manifest["registry"], manifest["name"])
            tags = [manifest["tag"]] + manifest["additional-tags"]
            for tag in tags:
                for architecture in manifest["architectures"]:
                    layout = local_layout(manifest, architecture, self.oci_dir)
                    if layout not in local_images:
                        local_images[layout] = read_local_image(layout)
                    local = local_images[layout]
                    remote = self._resolve_remote(repository, tag, architecture)
                    local_signature = _content_signature(local.manifest, str(layout))
                    remote_signature = _content_signature(remote.manifest, remote.reference)
                    if local_signature != remote_signature:
                        raise ImageSbomError(
                            "refusing to attach an SBOM to %s: local config/layers do not match "
                            "the pushed image (tag %s, architecture %s)" %
                            (remote.reference, tag, architecture))
                    key = (repository, remote.digest)
                    if key in seen:
                        continue
                    seen.add(key)
                    plan.append(Attachment(
                        local=local,
                        remote=remote,
                        registry=manifest["registry"],
                        architecture=architecture,
                    ))
        return plan

    def _base_sbom(self, local: LocalImage) -> Dict[str, Any]:
        output = self.work_dir / ("base-%s.json" % hashlib.sha256(local.key.encode()).hexdigest()[:16])
        self._run([
            self.syft,
            "scan",
            "oci-dir:%s" % local.layout,
            "-o",
            "cyclonedx-json=%s" % output,
        ])
        try:
            sbom = _object(output.read_bytes(), str(output))
        except OSError as error:
            raise ImageSbomError("Syft did not write %s: %s" % (output, error))
        if sbom.get("bomFormat") != "CycloneDX" or not sbom.get("components"):
            raise ImageSbomError("Syft did not produce a non-empty CycloneDX SBOM for %s" % local.layout)
        return sbom

    def _target_sbom(
        self,
        base: Dict[str, Any],
        attachment: Attachment,
        output: pathlib.Path,
    ) -> None:
        sbom = copy.deepcopy(base)
        metadata = sbom.setdefault("metadata", {})
        if not isinstance(metadata, dict):
            raise ImageSbomError("Syft metadata is not an object")
        properties = metadata.get("properties", [])
        if not isinstance(properties, list):
            raise ImageSbomError("Syft metadata properties is not a list")
        reserved = {
            "envoy:architecture",
            "envoy:image-digest",
            "envoy:image-reference",
            "envoy:sbom-scope",
            "envoy:source-manifest-digest",
        }
        properties = [prop for prop in properties
                      if not isinstance(prop, dict) or prop.get("name") not in reserved]
        properties.extend([
            {"name": "envoy:architecture", "value": attachment.architecture},
            {"name": "envoy:image-digest", "value": attachment.remote.digest},
            {"name": "envoy:image-reference", "value": attachment.remote.reference},
            {"name": "envoy:sbom-scope", "value": "whole-image"},
            {"name": "envoy:source-manifest-digest", "value": attachment.local.digest},
        ])
        metadata["properties"] = properties
        output.write_text(json.dumps(sbom, indent=2, sort_keys=True) + "\n")

    def run(self, value: Any) -> None:
        config = parse_config(value)
        # Resolve and validate everything before generating or writing any
        # attestation.  A moved tag must not result in a partial SBOM update.
        plan = self._plan(config)
        for registry in {attachment.registry for attachment in plan}:
            self._credentials(registry)
        bases: Dict[str, Dict[str, Any]] = {}
        for index, attachment in enumerate(plan):
            if attachment.local.key not in bases:
                bases[attachment.local.key] = self._base_sbom(attachment.local)
            output = self.work_dir / ("attestation-%04d.json" % index)
            self._target_sbom(bases[attachment.local.key], attachment, output)
            username, password = self._credentials(attachment.registry)
            self._run([
                self.cosign,
                "attest",
                "--type",
                "cyclonedx",
                "--predicate",
                str(output),
                "--yes",
                "--oidc-provider",
                "github-actions",
                "--timeout",
                "10m",
                "--registry-username",
                username,
                "--registry-password",
                password,
                attachment.remote.reference,
            ])
            print("attached whole-image SBOM to %s" % attachment.remote.reference)


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", required=True, help="JSON manifest configuration")
    parser.add_argument("--oci-dir", required=True, type=pathlib.Path)
    parser.add_argument("--work-dir", required=True, type=pathlib.Path)
    parser.add_argument("--syft", default="syft")
    parser.add_argument("--cosign", default="cosign")
    parser.add_argument("--skopeo", default="skopeo")
    args = parser.parse_args(argv)
    try:
        Attacher(
            work_dir=args.work_dir,
            oci_dir=args.oci_dir,
            syft=args.syft,
            cosign=args.cosign,
            skopeo=args.skopeo,
        ).run(args.config)
    except (ImageSbomError, OSError, ValueError) as error:
        print("image SBOM: %s" % error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

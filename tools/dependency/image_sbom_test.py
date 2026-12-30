#!/usr/bin/env python3
"""Tests for the release image SBOM attachment helper."""

import hashlib
import json
import pathlib
import subprocess
import tempfile
import unittest

import image_sbom


MANIFEST_MEDIA_TYPE = "application/vnd.oci.image.manifest.v1+json"
INDEX_MEDIA_TYPE = "application/vnd.oci.image.index.v1+json"
CONFIG_MEDIA_TYPE = "application/vnd.oci.image.config.v1+json"
LAYER_MEDIA_TYPE = "application/vnd.oci.image.layer.v1.tar+gzip"


def _json_bytes(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode()


def _digest(raw):
    return "sha256:" + hashlib.sha256(raw).hexdigest()


def _write_blob(layout, raw):
    digest = _digest(raw)
    algorithm, encoded = digest.split(":", 1)
    path = layout / "blobs" / algorithm / encoded
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(raw)
    return digest, len(raw)


def make_layout(root, name, architecture):
    """Make a small, valid single-image OCI layout and return its metadata."""
    layout = root / name
    layout.mkdir(parents=True)
    layer = _json_bytes({"architecture": architecture, "payload": name})
    layer_digest, layer_size = _write_blob(layout, layer)
    config = _json_bytes({
        "architecture": architecture,
        "os": "linux",
        "rootfs": {"type": "layers", "diff_ids": [layer_digest]},
    })
    config_digest, config_size = _write_blob(layout, config)
    manifest = {
        "schemaVersion": 2,
        "mediaType": MANIFEST_MEDIA_TYPE,
        "config": {
            "mediaType": CONFIG_MEDIA_TYPE,
            "digest": config_digest,
            "size": config_size,
        },
        "layers": [{
            "mediaType": LAYER_MEDIA_TYPE,
            "digest": layer_digest,
            "size": layer_size,
        }],
    }
    manifest_raw = _json_bytes(manifest)
    manifest_digest, manifest_size = _write_blob(layout, manifest_raw)
    index = {
        "schemaVersion": 2,
        "mediaType": INDEX_MEDIA_TYPE,
        "manifests": [{
            "mediaType": MANIFEST_MEDIA_TYPE,
            "digest": manifest_digest,
            "size": manifest_size,
            "platform": {"os": "linux", "architecture": architecture},
        }],
    }
    (layout / "index.json").write_bytes(_json_bytes(index))
    (layout / "oci-layout").write_text('{"imageLayoutVersion":"1.0.0"}\n')
    return {
        "layout": layout,
        "manifest": manifest,
        "manifest_raw": manifest_raw,
        "digest": manifest_digest,
        "size": manifest_size,
        "architecture": architecture,
    }


def make_index(images):
    return {
        "schemaVersion": 2,
        "mediaType": INDEX_MEDIA_TYPE,
        "manifests": [{
            "mediaType": MANIFEST_MEDIA_TYPE,
            "digest": image["digest"],
            "size": image["size"],
            "platform": {"os": "linux", "architecture": image["architecture"]},
        } for image in images],
    }


class FakeRunner:
    """Fake skopeo, Syft, and cosign commands used by the integration test."""

    def __init__(self, indexes, manifests):
        self.indexes = indexes
        self.manifests = manifests
        self.syft_calls = []
        self.cosign_calls = []

    def __call__(self, arguments, **kwargs):
        del kwargs
        command = arguments[0]
        if command == "skopeo":
            reference = arguments[-1].removeprefix("docker://")
            if reference in self.indexes:
                document = self.indexes[reference]
            elif reference in self.manifests:
                document = self.manifests[reference]
            else:
                return subprocess.CompletedProcess(arguments, 1, stdout=b"", stderr=b"unknown ref")
            return subprocess.CompletedProcess(
                arguments, 0, stdout=_json_bytes(document), stderr=b"")
        if command == "syft":
            self.syft_calls.append(arguments)
            output = next(arg.split("=", 1)[1] for arg in arguments
                          if arg.startswith("cyclonedx-json="))
            pathlib.Path(output).write_text(json.dumps({
                "bomFormat": "CycloneDX",
                "specVersion": "1.5",
                "metadata": {"component": {"bom-ref": "local"}},
                "components": [{"name": "os-package", "version": "1"}],
            }))
            return subprocess.CompletedProcess(arguments, 0, stdout=b"", stderr=b"")
        if command == "cosign":
            self.cosign_calls.append(arguments)
            return subprocess.CompletedProcess(arguments, 0, stdout=b"", stderr=b"")
        raise AssertionError("unexpected command: %s" % arguments)


class ImageSbomTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.temporary.name)
        self.oci_dir = self.root / "oci"
        self.work_dir = self.root / "work"
        self.oci_dir.mkdir()
        self.images = {
            architecture: make_layout(self.oci_dir, "envoy.%s" % architecture, architecture)
            for architecture in ("amd64", "arm64")
        }
        self.environment = {
            "DOCKERHUB_USERNAME": "docker-user",
            "DOCKERHUB_PASSWORD": "docker-password",
            "GHCR_USERNAME": "ghcr-user",
            "GHCR_TOKEN": "ghcr-password",
        }

    def tearDown(self):
        self.temporary.cleanup()

    def _config(self, registries=("docker.io/envoyproxy", "ghcr.io/envoyproxy")):
        return {"manifests": [{
            "registry": registry,
            "name": "envoy",
            "tag": "v1.2.3",
            "additional-tags": ["latest"],
            "architectures": ["amd64", "arm64"],
            "artifact-pattern": "envoy.{arch}.tar",
        } for registry in registries]}

    def _remote(self, config, mutate=None):
        indexes = {}
        manifests = {}
        for manifest in config["manifests"]:
            repository = "%s/%s" % (manifest["registry"], manifest["name"])
            index = make_index(list(self.images.values()))
            for tag in [manifest["tag"]] + manifest["additional-tags"]:
                indexes["%s:%s" % (repository, tag)] = index
            for image in self.images.values():
                remote_manifest = image["manifest"]
                if mutate:
                    remote_manifest = mutate(image, remote_manifest)
                raw = _json_bytes(remote_manifest)
                digest = _digest(raw)
                # The index must point at the actual remote manifest.  This is
                # also what lets the mismatch test change only the content.
                for descriptor in index["manifests"]:
                    if descriptor["platform"]["architecture"] == image["architecture"]:
                        descriptor["digest"] = digest
                        descriptor["size"] = len(raw)
                manifests["%s@%s" % (repository, digest)] = remote_manifest
        return indexes, manifests

    def test_attaches_whole_image_sboms_to_each_child_digest(self):
        config = self._config()
        indexes, manifests = self._remote(config)
        runner = FakeRunner(indexes, manifests)
        attacher = image_sbom.Attacher(
            work_dir=self.work_dir,
            oci_dir=self.oci_dir,
            environment=self.environment,
            runner=runner,
        )

        attacher.run(json.dumps(config))

        self.assertEqual(2, len(runner.syft_calls))
        self.assertEqual(4, len(runner.cosign_calls))
        expected = {
            "%s/%s@%s" % (manifest["registry"], manifest["name"], image["digest"])
            for manifest in config["manifests"]
            for image in self.images.values()
        }
        actual = {call[-1] for call in runner.cosign_calls}
        self.assertEqual(expected, actual)
        for call in runner.cosign_calls:
            self.assertNotIn(":latest", call[-1])
            self.assertNotIn(":v1.2.3", call[-1])
            predicate = pathlib.Path(call[call.index("--predicate") + 1])
            sbom = json.loads(predicate.read_text())
            properties = {prop["name"]: prop["value"]
                          for prop in sbom["metadata"]["properties"]}
            self.assertEqual("whole-image", properties["envoy:sbom-scope"])
            self.assertEqual(call[-1].split("@", 1)[1], properties["envoy:image-digest"])
            self.assertEqual(call[-1], properties["envoy:image-reference"])
            # Preserve Syft's root component and dependency references; the
            # attestation subject and Envoy properties carry the digest binding.
            self.assertEqual("local", sbom["metadata"]["component"]["bom-ref"])

    def test_mismatched_pushed_content_writes_nothing(self):
        config = self._config(registries=("docker.io/envoyproxy",))
        config["manifests"][0]["additional-tags"] = []
        config["manifests"][0]["architectures"] = ["amd64"]

        def mutate(image, manifest):
            if image["architecture"] != "amd64":
                return manifest
            changed = json.loads(json.dumps(manifest))
            changed["layers"][0]["digest"] = "sha256:" + "0" * 64
            return changed

        indexes, manifests = self._remote(config, mutate=mutate)
        runner = FakeRunner(indexes, manifests)
        attacher = image_sbom.Attacher(
            work_dir=self.work_dir,
            oci_dir=self.oci_dir,
            environment=self.environment,
            runner=runner,
        )
        with self.assertRaisesRegex(image_sbom.ImageSbomError, "do not match"):
            attacher.run(json.dumps(config))
        self.assertEqual([], runner.syft_calls)
        self.assertEqual([], runner.cosign_calls)

    def test_password_is_redacted_from_command_errors(self):
        def fail(arguments, **kwargs):
            del kwargs
            return subprocess.CompletedProcess(arguments, 1, stdout=b"", stderr=b"failed")

        attacher = image_sbom.Attacher(
            work_dir=self.work_dir,
            oci_dir=self.oci_dir,
            environment=self.environment,
            runner=fail,
        )
        with self.assertRaises(image_sbom.ImageSbomError) as raised:
            attacher._run(["cosign", "--registry-password", "secret", "example"])
        self.assertNotIn("secret", str(raised.exception))
        self.assertIn("<redacted>", str(raised.exception))

    def test_config_rejects_unsafe_destinations_and_patterns(self):
        config = self._config(registries=("example.com/envoyproxy",))
        with self.assertRaisesRegex(image_sbom.ImageSbomError, "unsupported registry"):
            image_sbom.parse_config(config)
        config = self._config(registries=("docker.io/envoyproxy",))
        config["manifests"][0]["artifact-pattern"] = "envoy.tar"
        with self.assertRaisesRegex(image_sbom.ImageSbomError, "must contain"):
            image_sbom.parse_config(config)


if __name__ == "__main__":
    unittest.main()

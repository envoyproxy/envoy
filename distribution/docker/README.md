# Envoy container images

The Envoy container images are built with Bazel (rules_oci), from the release binaries.

## Files

- `BUILD` - The images: `envoy`, `envoy-debug`, `envoy-contrib`, `envoy-contrib-debug`,
  `envoy-distroless`, `envoy-contrib-distroless` and `envoy-tools`
- `ca_certificates.bzl` - The CA certificates configuration of the Ubuntu based images
- `docker-entrypoint.sh` - Entrypoint script for the Ubuntu based images

The base images are pinned by digest in `MODULE.bazel` (`oci.pull`), and updated by the
`release-images` task of the dependency workflow (`ci/dependency/release_images.sh`).

## SBOMs

Published release images have a whole-image CycloneDX SBOM attached as a cosign
`cyclonedx` attestation to each platform-specific image digest. Unlike the SBOM in the
GitHub release binary bundle, this SBOM describes the complete image, including its base
OS packages. Attestations are digest-bound: moving a tag does not move an SBOM to a
rebuilt image.

## Usage

Build the images, each as an OCI tarball, for the host's architecture:

```bash
./ci/do_ci.sh release.containers
```

The release build (`./ci/do_ci.sh release.publish`, or `release.multiarch` for both architectures)
builds them too, with the packages.

Envoy release container images now include a whole-image CycloneDX SBOM as a
cosign ``cyclonedx`` attestation on each platform-specific image digest. The
SBOM includes the base OS packages and is distinct from the release binary SBOM.

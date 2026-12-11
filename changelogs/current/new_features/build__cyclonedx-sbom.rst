Envoy releases now include a `CycloneDX <https://cyclonedx.org>`_ SBOM,
``envoy-<version>.cdx.json``, of the dependencies that are built into the release binary. It is in
the signed checksums of the release. It does not include what comes from the toolchain, or the
dependencies of the contrib extensions.

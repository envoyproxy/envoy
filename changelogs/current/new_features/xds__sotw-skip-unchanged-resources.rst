Added the runtime guard ``envoy.reloadable_features.sotw_skip_unchanged_resources`` (disabled by default).
When enabled on the unified state-of-the-world gRPC mux (``envoy.reloadable_features.unified_mux``),
unchanged resources whose inner ``Any`` payload bytes match the last accepted resource skip
protobuf decoding and downstream update work (including ``EdsResourcesCacheImpl`` copies and
``EdsClusterImpl`` rebuilds, which only receive fingerprints from this path), while preserving
fresh outer ``discovery.v3.Resource`` metadata, TTLs, and subscription stats. Skipping is disabled
when ``reuse_unchanged_resources``, ``xds_resources_delegate``, an active ``xds_config_tracker``
that does not opt in via ``supportsUnchangedResources()``, custom config validators,
non-deterministic decoders (such as LDS), or EDS ``drop_overloads`` policies are in use. Skipped
resources are not re-validated on subsequent identical pushes.

Added the runtime guard ``envoy.reloadable_features.sotw_skip_unchanged_resources`` (disabled by default).
When enabled, state-of-the-world xDS subscriptions skip protobuf decoding and downstream update work
(including ``EdsResourcesCacheImpl`` copies and ``EdsClusterImpl`` rebuilds) for unchanged resources whose
inner ``Any`` payload bytes match the last accepted resource, while preserving fresh outer
``discovery.v3.Resource`` metadata and TTLs.

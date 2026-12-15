Added :ref:`reuse_unchanged_resources
<envoy_v3_api_field_config.core.v3.ApiConfigSource.reuse_unchanged_resources>` to ``ApiConfigSource``.
When set, state-of-the-world gRPC subscriptions reuse the decoded form of a resource whose serialized
bytes are identical to the previous accepted response instead of unpacking and validating it again.
This lowers main thread time for control planes that re-send unchanged resources on every update, at
the cost of memory for the retained bytes and decoded copies. Listeners, delta xDS and the legacy gRPC
mux (``envoy.reloadable_features.unified_mux`` off) are unaffected.
The ``control_plane.resource_reuse_hit`` and ``control_plane.resource_reuse_miss`` counters show how
many decodes were reused.

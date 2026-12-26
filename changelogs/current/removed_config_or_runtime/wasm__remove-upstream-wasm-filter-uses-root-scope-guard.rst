Removed the runtime guard ``envoy.reloadable_features.upstream_wasm_filter_uses_root_scope`` and
the legacy code path it guarded. Upstream HTTP Wasm filter stats now always use the server-wide
root stats scope instead of the cluster stats scope.

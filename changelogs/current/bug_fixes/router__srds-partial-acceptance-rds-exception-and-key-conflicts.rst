Fixed two bugs when ``envoy.reloadable_features.srds_partial_acceptance`` is enabled in
Scoped RDS (SRDS): caught ``EnvoyException`` thrown while constructing dynamic RDS route
config providers so valid sibling scopes in the same push are still applied, and rejected
sibling scopes whose keys collide with existing scopes that failed validation (including
transitive key-handoff chains) so the scope-to-key mapping remains consistent across main
and worker threads. Also fixed worker ``ScopedConfigImpl`` and main-thread key-map updates
so key swaps and key handoffs within a single SRDS batch do not erase newly inserted keys.

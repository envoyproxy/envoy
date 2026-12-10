Filter chains that a listener update or filter chain discovery removes are now released once no
worker has a connection left on them, instead of always being held for the drain time. Removals
that also stop listener addresses keep the full drain time. This behavior can be reverted by
setting the runtime guard ``envoy.reloadable_features.release_idle_draining_filter_chains`` to
``false``.

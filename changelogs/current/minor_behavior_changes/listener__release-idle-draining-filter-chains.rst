On TCP listeners with a drain time over 1 s, filter chains that a listener update or filter chain
discovery removes are now released once no worker has a connection left on any of the filter chains
the same update removed, instead of always being held for the drain time. A ``tcp_proxy`` upstream
flush still running after its client closed now ends when its filter chain is released rather than
at the end of the drain time. Removals that also stop listener addresses keep the full drain time.
This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.release_idle_draining_filter_chains`` to ``false``.

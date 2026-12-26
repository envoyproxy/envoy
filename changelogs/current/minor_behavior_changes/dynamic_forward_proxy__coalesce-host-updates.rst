The dynamic forward proxy cluster now publishes host additions and removals from DNS results once
per main thread event loop pass instead of once per DNS result, so a cluster that resolves many new
hostnames at a high rate does far fewer full host set rebuilds on the main thread. Host selection
by the cluster's load balancer reads the cluster's host map, which is still updated immediately.
Membership stats and the workers' host set view may lag by at most one event loop pass, and
``membership_change`` and ``cluster_manager.cluster_updated`` count once per publish rather than
once per DNS result. Connection pools of a removed host are drained when the pending publish runs.
A drain that reaches a worker before the pending publish, such as Envoy Mobile's on a network
change, and a strict override host pick miss hosts added since the last publish, and updating or
removing the cluster cancels the pending publish, so pools to those hosts close only on idle
timeout. Clusters with outlier detection or health checking keep publishing once per DNS result.
When DNS moves a published host onto the address of a host whose removal is still pending, the
pending updates publish at once, so that address lookups can find the moved host after the next
update, unless a pending add at that address takes it first.
This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.dfp_cluster_coalesce_host_updates`` to ``false``.

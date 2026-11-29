Added experimental early termination of drained hot restart parents with only TCP listeners,
enabled with ``envoy.reloadable_features.hot_restart_terminate_drained_parent`` (disabled by default).
The child terminates the parent after merging a stats response confirming that all acceptors are
closed and no pending or active connections remain. Other parents retain the existing shutdown timeout.

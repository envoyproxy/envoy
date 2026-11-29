Added experimental early termination of drained hot restart parents with only TCP listeners,
enabled with ``envoy.reloadable_features.hot_restart_terminate_drained_parent`` (disabled by default).
The child terminates the parent after merging a stats response confirming that all acceptors are
closed, no pending or active connections remain, and TCP upstream flushes have completed.
Other parents retain the existing shutdown timeout.

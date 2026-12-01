Added experimental early termination of drained TCP, UDP proxy, and HTTP/3 hot restart parents,
enabled with ``envoy.reloadable_features.hot_restart_terminate_drained_parent`` (disabled by default).
Termination follows a stats response confirming that connections, sessions, and pending forwarding
have drained. Unsupported listeners and UDP filters retain the existing shutdown timeout.

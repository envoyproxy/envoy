Fixed a crash on shutdown when xDS failover is configured, and Envoy is shut down with a stream to the
primary xDS source open, after a failure to connect to the primary and before the primary responded. The
stream to the failover source is no longer established from the callback that observes the failure of
the stream to the primary.

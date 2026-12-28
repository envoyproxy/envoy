The ``peak_ewma`` load balancer now takes its round-trip time (RTT) samples from the router, and
from TCP proxy tunnels when the ``envoy.restart_features.upstream_http_filters_with_tcp_proxy``
runtime flag is on, for each attempt of an upstream HTTP request that gets final response headers.
Samples now run from when the whole request was sent instead of its first byte, so a slow upload no
longer counts against the host. They also include retried attempts and are no longer truncated to
whole milliseconds. A configuration that sets ``max_samples_per_host`` to 0 is now rejected.

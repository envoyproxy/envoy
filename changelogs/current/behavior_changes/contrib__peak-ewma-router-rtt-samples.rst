Removed the ``envoy.filters.http.peak_ewma`` HTTP filter. A configuration that names it as required
no longer loads, so remove it from the HTTP filter chain. Marking it ``is_optional`` keeps an xDS
configuration loading across the upgrade, while a YAML or JSON configuration also has to drop its
``typed_config``, whose type no longer exists. The ``peak_ewma`` load balancer now takes
its round-trip time (RTT) samples from the router, which reports the attempts of upstream HTTP
requests to each host. Samples now run from when the whole request was sent instead of its first
byte, so a slow upload no longer counts against the host. They include retried attempts and
attempts that end without response headers after the whole request was sent, such as on a timeout,
a reset or a client cancel, and are no longer truncated to whole milliseconds. A configuration that
sets ``max_samples_per_host`` to 0, which crashed on the first sample when the filter was
configured, is now rejected. The policy
records samples only as a cluster's own load balancing policy, while as the child of another
policy, such as subset, override host, host allowlist or load-aware locality, it now records none.

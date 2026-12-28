Removed the ``envoy.filters.http.peak_ewma`` HTTP filter, since the ``peak_ewma`` load balancer no
longer needs it. A configuration that names it as required no longer loads. Mark it ``is_optional``
in an xDS configuration, upgrade the binary and then remove it, since an older binary records no
samples without it. A YAML or JSON configuration names the filter's type, which no longer exists, so
it drops the filter in the same rollout as the binary.

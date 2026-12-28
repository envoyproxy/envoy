Removed the ``envoy.filters.http.peak_ewma`` HTTP filter, since the ``peak_ewma`` load balancer no
longer needs it. A configuration that names it as required no longer loads, so remove it from the
HTTP filter chain. Marking it ``is_optional`` keeps an xDS configuration that lists it in the HTTP
filter chain loading across the upgrade, while a YAML or JSON configuration also has to drop its
``typed_config``, whose type no longer exists. Upgrade the binary before removing the filter from
the configuration, since an older binary records no samples without it.

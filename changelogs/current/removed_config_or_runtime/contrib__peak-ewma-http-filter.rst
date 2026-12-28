Removed the ``envoy.filters.http.peak_ewma`` HTTP filter, since the ``peak_ewma`` load balancer no
longer needs it. A configuration that names it as required no longer loads. To keep one
configuration loading on both an older and a new binary, mark the filter ``is_optional``, and in a
YAML or JSON configuration wrap its ``typed_config`` in an ``xds.type.v3.TypedStruct`` whose
``type_url`` names the filter's type, since a bare ``@type`` of a type that no longer exists fails
to parse. Remove the filter only once no older binary can run the configuration, since an older
binary records no samples without it. A filter delivered through filter config discovery cannot be
skipped this way, so move it to an inline ``typed_config`` first or drop it in the same rollout as
the binary.

Fixed a per-route ext_authz HTTP service override of a filter-level gRPC service with no
:ref:`allowed_headers <envoy_v3_api_field_extensions.filters.http.ext_authz.v3.ExtAuthz.allowed_headers>`
being sent every request header. It now receives only the default HTTP authorization request
headers (``Host``, ``Method``, ``Path``, ``Content-Length`` and ``Authorization``), as documented
for HTTP authorization servers. This change is guarded by the runtime guard
``envoy.reloadable_features.ext_authz_per_route_http_default_allowed_headers``.

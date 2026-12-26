Fixed a per-route ext_authz service override of a different type than the filter-level service
using the request header allowlist of the filter-level service type. A per-route HTTP service
override of a filter-level gRPC service with no
:ref:`allowed_headers <envoy_v3_api_field_extensions.filters.http.ext_authz.v3.ExtAuthz.allowed_headers>`
was sent every request header, and now receives only the default HTTP authorization request headers
(``Host``, ``Method``, ``Path``, ``Content-Length`` and ``Authorization``). A per-route gRPC service
override of a filter-level HTTP service was sent only those default headers plus ``allowed_headers``,
and now receives every request header, or only the headers matching ``allowed_headers`` when it is
set. Both now follow the documented behavior for their own service type. This change is guarded by
the runtime guard ``envoy.reloadable_features.ext_authz_per_route_service_type_allowed_headers``.

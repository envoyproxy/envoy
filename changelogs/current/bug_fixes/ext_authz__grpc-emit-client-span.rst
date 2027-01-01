Fixed :ref:`emit_client_span <envoy_v3_api_field_extensions.filters.http.ext_authz.v3.ExtAuthz.emit_client_span>`
having no effect on the span of gRPC authorization requests. Setting it to ``false`` now stops the span of the gRPC
authorization request from being exported.

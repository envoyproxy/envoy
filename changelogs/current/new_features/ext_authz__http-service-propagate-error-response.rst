Added :ref:`propagate_error_response
<envoy_v3_api_field_extensions.filters.http.ext_authz.v3.HttpService.propagate_error_response>` to
the HTTP ``ext_authz`` service. When set to ``true``, a ``5xx`` response that the authorization
server sent reaches the client with its status code, its body and the headers that
:ref:`allowed_client_headers
<envoy_v3_api_field_extensions.filters.http.ext_authz.v3.AuthorizationResponse.allowed_client_headers>`
selects, instead of :ref:`status_on_error
<envoy_v3_api_field_extensions.filters.http.ext_authz.v3.ExtAuthz.status_on_error>` with an empty
body, as the gRPC service already does for an error response. The headers that
``dynamic_metadata_from_headers`` selects are emitted as dynamic metadata. A timeout or a
connection failure still gets ``status_on_error``, and the check still counts as an error, so
``failure_mode_allow`` still allows the request.

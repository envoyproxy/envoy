.. _config_http_filters_ext_authz:

External Authorization
======================
* External authorization :ref:`architecture overview <arch_overview_ext_authz>`
* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.http.ext_authz.v3.ExtAuthz``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.http.ext_authz.v3.ExtAuthz>`

The external authorization filter calls an external gRPC or HTTP service to determine whether an incoming
HTTP request is authorized. If the request is unauthorized, Envoy returns a ``403 (Forbidden)`` response.
It is also possible to send additional custom metadata to the authorization service, and to propagate metadata
returned by the authorization service to the upstream or downstream. See the :ref:`HTTP filter API
<envoy_v3_api_msg_extensions.filters.http.ext_authz.v3.ExtAuthz>` for details.

The content of the request passed to the authorization service is specified by
:ref:`CheckRequest <envoy_v3_api_msg_service.auth.v3.CheckRequest>`.

.. _config_http_filters_ext_authz_http_configuration:

This HTTP filter can be configured to use a gRPC or HTTP service as follows. See the
:ref:`HTTP filter API <envoy_v3_api_msg_extensions.filters.http.ext_authz.v3.ExtAuthz>` for all configuration options.

.. _config_http_filters_ext_authz_security_considerations:

Security Considerations
-----------------------

.. attention::

   **Route cache clearing risk**: When using per-route ext_authz configuration, subsequent filters
   in the filter chain may clear the route cache, potentially leading to privilege escalation
   vulnerabilities where requests bypass authorization checks.

   For more information about this security risk, including affected filters and general
   mitigation strategies, see :ref:`Filter route mutation security considerations
   <arch_overview_http_filters_route_mutation>`.

   The risk is particularly important for External Authorization because it often handles authentication and
   authorization decisions that directly impact access control. When the route cache is cleared after the
   ext_authz filter has run, a request may be rerouted to endpoints with different authorization requirements,
   bypassing those checks entirely.

   **Example vulnerable configuration**:

   .. code-block:: yaml

      http_filters:
      - name: envoy.filters.http.ext_authz
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.ext_authz.v3.ExtAuthz
          # ... ext_authz config ...
      - name: envoy.filters.http.lua
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.lua.v3.Lua
          inline_code: |
            function envoy_on_request(request_handle)
              -- This clears the route cache after ext_authz has run.
              request_handle:clearRouteCache()
              -- The request may now match a different route with different authorization requirements.
            end

   In this example, if the initial route had the ext_authz filter disabled but the recomputed route match
   (after cache clearing) requires authorization, the request bypasses the authorization check entirely.

Configuration Examples
----------------------

A sample filter configuration for a gRPC authorization server:

.. yamlinclude:: _include/ext-authz-grpc-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.ext_authz]

.. yamlinclude:: _include/ext-authz-grpc-filter.yaml
    :path: static_resources.clusters[name=ext-authz]

.. note::

  One feature of this filter is sending the HTTP request body to the configured gRPC
  authorization server as part of the :ref:`check request
  <envoy_v3_api_msg_service.auth.v3.CheckRequest>`.

  A sample configuration is as follows:

  .. yamlinclude:: _include/ext-authz-grpc-body-filter.yaml
      :path:
         static_resources.listeners[name=listener_0]
         filter_chains[0]
         filters[name=envoy.filters.network.http_connection_manager]
         typed_config.http_filters[name=envoy.filters.http.ext_authz]

  By default, the :ref:`check request <envoy_v3_api_msg_service.auth.v3.CheckRequest>` carries the HTTP
  request body as a UTF-8 string in :ref:`body
  <envoy_v3_api_field_service.auth.v3.AttributeContext.HttpRequest.body>`. To send the request body as
  raw bytes, set :ref:`pack_as_bytes
  <envoy_v3_api_field_extensions.filters.http.ext_authz.v3.BufferSettings.pack_as_bytes>` to ``true``.
  In that case, :ref:`raw_body
  <envoy_v3_api_field_service.auth.v3.AttributeContext.HttpRequest.raw_body>` is set and :ref:`body
  <envoy_v3_api_field_service.auth.v3.AttributeContext.HttpRequest.body>` is empty.

  Request body buffering via :ref:`with_request_body
  <envoy_v3_api_field_extensions.filters.http.ext_authz.v3.ExtAuthz.with_request_body>` is intended
  only for standard HTTP request bodies. For WebSocket upgrade requests (HTTP/1.1
  ``Connection: upgrade`` with ``Upgrade: websocket``, or HTTP/2 and HTTP/3 extended ``CONNECT`` with
  ``:protocol = websocket``), request body buffering is skipped and the authorization check is sent
  immediately upon receiving request headers with an empty body and without
  ``x-envoy-auth-partial-body``, even if downstream data follows on the stream. For routes that accept
  ``CONNECT``, non-WebSocket extended ``CONNECT``, or non-WebSocket ``Upgrade`` tunnels, disable
  request body buffering via :ref:`disable_request_body_buffering
  <envoy_v3_api_field_extensions.filters.http.ext_authz.v3.CheckSettings.disable_request_body_buffering>`
  so the filter does not wait to buffer tunnel stream data before sending the authorization check.

A sample filter configuration for a raw HTTP authorization server:

.. yamlinclude:: _include/ext-authz-http-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.ext_authz]

.. yamlinclude:: _include/ext-authz-http-filter.yaml
    :path: static_resources.clusters[name=ext-authz]

Per-Route Configuration
-----------------------

.. yamlinclude:: _include/ext-authz-routes-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.route_config

A sample virtual host and route filter configuration.
In this example, we add additional context on the virtual host and disable the filter for ``/static``-prefixed routes.

Conditional Filter Activation with Dynamic Metadata
----------------------------------------------------

When you need to conditionally invoke the ext_authz filter based on dynamic metadata set by a preceding
filter (such as a Lua filter), it is recommended to use :ref:`ExtensionWithMatcher
<envoy_v3_api_msg_extensions.common.matching.v3.ExtensionWithMatcher>` rather than the
:ref:`filter_enabled_metadata <envoy_v3_api_field_extensions.filters.http.ext_authz.v3.ExtAuthz.filter_enabled_metadata>`
field.

The key differences are:

* **ExtensionWithMatcher**: Evaluates matching conditions before filter instantiation. The filter is only
  created and invoked when the matcher determines it should run. This is the recommended approach for
  metadata-based conditional invocation.

* **filter_enabled_metadata**: Only evaluated after the filter is instantiated. If the filter is marked with
  ``disabled: true`` in the HttpFilter configuration, it will not be instantiated and ``filter_enabled_metadata``
  will have no effect.

The following example demonstrates using ExtensionWithMatcher to conditionally invoke ext_authz based on
dynamic metadata set by a Lua filter:

.. yamlinclude:: _include/ext-authz-extension-with-matcher.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters
    :emphasize:
       [name=envoy.filters.http.lua]
       [name=ext-authz-with-matcher]

In this configuration:

* The Lua filter examines the request path and sets dynamic metadata (``envoy.filters.http.ext_authz.require_auth``)
  to indicate whether authorization is required.
* The ExtensionWithMatcher uses :ref:`DynamicMetadataInput
  <envoy_v3_api_msg_extensions.matching.common_inputs.network.v3.DynamicMetadataInput>` to read this metadata.
* When ``require_auth`` is ``true``, the ext_authz filter is invoked.
* When ``require_auth`` is ``false``, the :ref:`SkipFilter
  <envoy_v3_api_msg_extensions.filters.common.matcher.action.v3.SkipFilter>` action causes the filter to be skipped.

This pattern provides clean separation between the decision logic (in the Lua filter) and the authorization
enforcement (in ext_authz), while ensuring the ext_authz filter is only instantiated and invoked when needed.

Statistics
----------
.. _config_http_filters_ext_authz_stats:

The HTTP filter outputs statistics in the ``cluster.<route target cluster>.ext_authz.`` namespace.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  ok, Counter, Total responses from the authorization service that allowed the request.
  error, Counter, Total errors contacting the external service.
  denied, Counter, Total responses from the authorization service that denied the request.
  disabled, Counter, Total requests that were allowed without calling the external service because the filter is disabled.
  failure_mode_allowed, Counter, "Total error responses that were allowed through because :ref:`failure_mode_allow
  <envoy_v3_api_field_extensions.filters.http.ext_authz.v3.ExtAuthz.failure_mode_allow>` is set to ``true``."
  invalid, Counter, Total responses rejected due to invalid header or query parameter mutations.
  omitted_response_headers, Counter, "Total responses for which ext_authz rejected any number of
  headers due to the header map constraints."
  request_header_limits_reached, Counter, "Total requests for which ext_authz sent a local reply
  because it couldn't apply all header mutations"
  response_header_limits_reached, Counter, "Total responses for which ext_authz sent a local reply
  because it couldn't apply all header mutations"

Caching Decisions
-----------------
.. _config_http_filters_ext_authz_cache:

.. attention::

  Caching is a work in progress and may change in incompatible ways.

The filter can cache the decisions of the authorization service with the :ref:`cache
<envoy_v3_api_field_extensions.filters.http.ext_authz.v3.ExtAuthz.cache>` extension. A cached
decision is applied without calling the authorization service, including its header mutations,
dynamic metadata and, for a denied request, its local reply.

The :ref:`local cache <envoy_v3_api_msg_extensions.http.ext_authz.cache.local.v3.LocalCache>` keeps
the decisions in memory, shared by all worker threads. It builds the cache key from the configured
:ref:`key_headers <envoy_v3_api_field_extensions.http.ext_authz.cache.local.v3.LocalCache.key_headers>`
and :ref:`key_query_params
<envoy_v3_api_field_extensions.http.ext_authz.cache.local.v3.LocalCache.key_query_params>`, the
context extensions, the metadata context and, if :ref:`include_peer_certificate
<envoy_v3_api_field_extensions.filters.http.ext_authz.v3.ExtAuthz.include_peer_certificate>` is set,
the client certificate. On a cache miss, the check request only contains these attributes, so that
the authorization service cannot base a cached decision on anything that is not part of the key. If
the authorization service decides on other request data, such as the path or the method, add it to
the key. The addresses, principals and TLS session of the connection are not sent either; the
destination labels are, since they are the same for every request. Key headers are only sent if
``allowed_headers`` and ``disallowed_headers`` allow them, but they are always part of the key.
Headers the authorization service needs but does not decide on can be sent with literal values with
:ref:`miss_request_headers
<envoy_v3_api_field_extensions.http.ext_authz.cache.local.v3.LocalCache.miss_request_headers>`.
With a cache, the headers the client adds to every check request (``headers_to_add`` of the
``http_service`` and ``initial_metadata`` of the ``grpc_service``) must have literal values:
substitutions such as ``%REQ(...)%`` are rejected. With an ``http_service``, the ``:method``, ``:path`` and ``:authority`` headers that are still
missing are sent with default values: ``GET``, ``/`` (with ``path_prefix`` or ``path_override``
applied) and the host of the service's ``server_uri``. Unless ``:path`` is a key header, the key
query parameters are added to the query of the ``:path`` that is sent. A ``path_override`` replaces
the whole path, so the key query parameters are then not sent to the ``http_service``.

.. code-block:: yaml

  http_filters:
  - name: envoy.filters.http.ext_authz
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.ext_authz.v3.ExtAuthz
      grpc_service:
        envoy_grpc:
          cluster_name: ext-authz
      cache:
        name: envoy.http.ext_authz.cache.local
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.http.ext_authz.cache.local.v3.LocalCache
          ttl: 30s
          max_entries: 10000
          key_headers: ["authorization"]

The local cache is bypassed when none of the key headers or key query parameters has a non-empty
value, for example a request without an ``Authorization`` header when it is the only key header.
The filter then sends its usual check request and the decision is not cached, so requests without
credentials never share a decision. It is also bypassed when a key query parameter appears more than
once, since the upstream may use any of its values. The cache is not used for routes that override
the authorization service with a per-route ``grpc_service`` or ``http_service``, or that set a
per-route ``with_request_body``: the request body is not part of the key. For the same reason, a
cache can't be configured together with the filter's ``with_request_body``.

Errors and responses the filter rejects are never cached. With an ``http_service``, any status
other than 200 or 5xx is a denial, so a ``429`` is cached like a ``403``: use ``ALLOW_ONLY`` if the
authorization service can deny requests only temporarily.

A cached decision does not update the ``cluster.<route target cluster>.ext_authz.`` statistics.
The local cache outputs statistics in the
``http.<stat_prefix>.ext_authz.[<ext_authz stat_prefix>.]cache.`` namespace, where ``stat_prefix`` is
the prefix of the HTTP connection manager:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  hit, Counter, Total requests whose decision was found in the cache.
  miss, Counter, Total requests whose decision was not in the cache.
  insert, Counter, Total decisions stored in the cache.
  evicted, Counter, Total decisions removed from the cache to make room for new ones.
  expired, Counter, Total decisions found expired and removed from the cache.
  bypass, Counter, "Total requests not looked up because no key header or query parameter had a value, or a key query parameter was repeated."

Dynamic Metadata
----------------
.. _config_http_filters_ext_authz_dynamic_metadata:

The External Authorization filter supports emitting dynamic metadata as an opaque ``google.protobuf.Struct``.

When using a gRPC authorization server, dynamic metadata will be emitted only when the :ref:`CheckResponse
<envoy_v3_api_msg_service.auth.v3.CheckResponse>` contains a non-empty :ref:`dynamic_metadata
<envoy_v3_api_field_service.auth.v3.CheckResponse.dynamic_metadata>` field.

When using an HTTP authorization server, dynamic metadata will be emitted only when there are response headers
from the authorization server that match the configured
:ref:`dynamic_metadata_from_headers <envoy_v3_api_field_extensions.filters.http.ext_authz.v3.AuthorizationResponse.dynamic_metadata_from_headers>`,
if set. For every response header that matches, the filter will emit dynamic metadata whose key is the name of the matched header and whose value is the value of the matched header.

Both the HTTP and gRPC external authorization filters support a dynamic metadata field called ``ext_authz_duration`` which records the time it takes to complete an authorization request in milliseconds.
This field will not be populated if the request does not complete.

Runtime
-------
The fraction of requests for which the filter is enabled can be configured via the :ref:`runtime_key
<envoy_v3_api_field_config.core.v3.RuntimeFractionalPercent.runtime_key>` value of the :ref:`filter_enabled
<envoy_v3_api_field_extensions.filters.http.ext_authz.v3.ExtAuthz.filter_enabled>` field.

Tracing
-------
The ext_authz span keeps the sampling status of the parent span, i.e. in the tracing backend we will either see both the parent span and the child ext_authz span, or none of them.

Logging
-------
When :ref:`emit_filter_state_stats <envoy_v3_api_field_extensions.filters.http.ext_authz.v3.ExtAuthz.emit_filter_state_stats>` is set to ``true``,
the ext_authz filter exposes fields ``latency_us``, ``bytesSent`` and ``bytesReceived`` for use in CEL and logging.

.. note::

  The ``bytesSent`` and ``bytesReceived`` fields are populated only when using the Envoy gRPC client type.

* ``filter_state["envoy.filters.http.ext_authz"].latency_us``
* ``%FILTER_STATE(envoy.filters.http.ext_authz:FIELD:latency_us)%``
* ``%FILTER_STATE(envoy.filters.http.ext_authz:FIELD:bytesSent)%``
* ``%FILTER_STATE(envoy.filters.http.ext_authz:FIELD:bytesReceived)%``

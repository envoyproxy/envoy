.. _config_http_filters_mcp:

Model Context Protocol (MCP)
============================

The MCP HTTP filter enables native Model Context Protocol support within Envoy.

* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.http.mcp.v3.Mcp``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.http.mcp.v3.Mcp>`

.. attention::

   The MCP filter is actively under development.

This filter allows Envoy to function as an MCP gateway, enabling two deployment patterns:

Pass-Through MCP Gateway
~~~~~~~~~~~~~~~~~~~~~~~~

Envoy's primary role is a Policy Enforcement Point (PEP) for policies defined in either HTTP or MCP formats.

* It supports Streamable-HTTP transport.
* Service selection is handled via standard *virtual host (vhost) / route configuration* or through a *dynamic forwarding proxy*.

Aggregating MCP mode
~~~~~~~~~~~~~~~~~~~~

.. attention::

   This functionality is pending with the multi-route filter.

Envoy functions as a unified aggregating MCP server.

* It combines the capabilities, tools, and resources of multiple backend MCP servers and presents them to clients as a single logical MCP server.
* It supports Streamable-HTTP transport.

Key Capabilities
~~~~~~~~~~~~~~~~

Within these patterns, the filter facilitates three essential functions:

* **MCP Policy Enforcement**: Extracts MCP attributes to enforce fine-grained access control using either RBAC or an external authorization service.
* **MCP Observability**: Extracts MCP attributes to populate dynamic metadata, which is then consumed by access logs or tracers for enhanced monitoring and debugging.
* **MCP Multiplexing and Aggregation**: Acts as a unified endpoint that aggregates tools and resources originating from multiple backend services (Feature *Pending*).

MCP Request Headers
~~~~~~~~~~~~~~~~~~~

For requests that use MCP protocol version ``2026-07-28``, the filter reads the ``Mcp-Method`` and
``Mcp-Name`` request headers. Depending on
:ref:`attribute_source <envoy_v3_api_field_extensions.filters.http.mcp.v3.Mcp.attribute_source>`,
the filter compares them with the request body or uses them in place of it.

The filter does not use a header that is malformed. A header is malformed when it:

* Appears more than once in the request.
* Is not valid UTF-8.
* Is an ``Mcp-Name`` Base64 value (``=?base64?...?=``) that cannot be decoded, or that decodes to
  bytes that are not valid UTF-8.

When :ref:`traffic_mode <envoy_v3_api_field_extensions.filters.http.mcp.v3.Mcp.traffic_mode>` is
``REJECT_NO_MCP``, a request with a malformed header is rejected with a ``400`` response that
carries the MCP ``HeaderMismatch`` (``-32020``) JSON-RPC error. In ``PASS_THROUGH`` mode the
request is not rejected: the filter increments the ``header_mismatch`` counter, ignores the
malformed header (and ``Mcp-Name`` when ``Mcp-Method`` is malformed), and falls back to parsing the
request body when that header attribute is needed.

MCP Policy Enforcement Examples
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

A common usage of the MCP filter is to enforce policies based on MCP payload attributes. The filter parses MCP JSON_RPC messages and populates
the dynamic metadata, which subsequent filters in the chain can use for decision-making.

This enables scenarios such as:

* **Per-route Policy**: Applying specific RBAC rules for different routes or MCP methods.
* **Egress Traffic Control**: Using the filter with a dynamic forward proxy to secure outbound traffic for AI agents.

Integration with RBAC
---------------------

To apply RBAC rules based on MCP attributes, place the MCP filter before the RBAC filter in the HTTP connection manager chain:

.. yamlinclude:: _include/mcp-filter.yaml
    :context: 3
    :path:
       static_resources.listeners[0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.mcp]

The RBAC filter is then configured with a per-route policy to match against the metadata extracted by the MCP filter:

.. yamlinclude:: _include/mcp-filter.yaml
    :path:
       static_resources.listeners[0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=agentic-net-gateway-vh-10001-*]
       routes[name=default-httproute-local-mcp-rule0-match0]
       route.weighted_clusters.clusters[name=default-local-mcp-backend]
       typed_per_filter_config."envoy.filters.http.rbac".rbac.rules.policies.allow-users-to-call-safe-tools
    :emphasize: permissions[0].and_rules.rules[1]

Integration with External Authorization
---------------------------------------

The MCP filter can also function alongside the ``ext_authz`` filter. By default, the MCP filter exports metadata under the ``envoy.filters.http.mcp`` namespace. An external authorization service can evaluate this metadata to approve or deny requests.

.. yamlinclude:: _include/mcp-filter.yaml
    :start-at: # Example: ext_authz filter can consume MCP metadata
    :end-at: #       - envoy.filters.http.mcp

Full Example
------------

A complete example configuration is available for download: :download:`mcp-filter.yaml <_include/mcp-filter.yaml>`
